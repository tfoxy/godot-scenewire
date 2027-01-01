#include "rs_platform.h"
#include "rs_dev_paths.h"
#include "rs_texture_preview_producer.h"
#include "rs_detach_release.h"
#include "rs_once_budget.h"

#include <sstream>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <unordered_set>
#include <vector>

#include "audio_driver_probe.h"
#include "audio_driver_sample.h"
#include "rs_audio_assets.h"
#include "rs_audio_cue.h"
#include "calib.h"
#include "calib_live.h"
#include "abi.h"
#include "hooks.h"
#include "iface.h"
#include "report.h"
#include "rs_adopt.h"
#include "rs_canvas_texture_shim.h"
#include "rs_particles_shim.h"
#include "rs_registry.h"
#include "rs_canvas_texture_resolver.h"
#include "rs_gate8_policy.h"
#include "rs_texture_basis.h"
#include "rs_texture_delivery.h"
#if SCENEWIRE_DEV_PATHS
#include "rs_histogram.h"
#endif
#include "rs_carrier_ext.h"
#include "rs_carrier_gd.h"
#include "rs_capture_gd.h"
#include "rs_tweens_host.h"
#include "rs_flipbooks_host.h"
#include "rs_carrier_set.h"
#include "rs_net_module.h"
#include "rs_expose.h"
#include "rs_live.h"
#include "rs2_diff.h"
#include "rs_mirror.h"
#include "rs_payload_recipe.h"
#include "rs_payload_rest.h"
#include "rs_publish.h"
#include "rs_resource_log.h"
#include "rs_hints.h"
#include "rs_resource_store.h"
#include "rs_rigid3d_materials.h"
#include "rs_root_query.h"
#include "rs_shader_clock.h"
#include "rs_standby.h"
#include "rs_setting.h"
#include "rs_texture_cache.h"
#include "rs_texture_decode.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"
#include "rs_evict.h"
#include "rs_hold.h"
#include "rs_item_meta_host.h"
#include "rs_track_caps.h"
#include "rs_tracks.h"
#include "rs_tracks_gd.h"
#include "rs_ws.h"
#include "vtable.h"
#include "pe_image.h"
#include "rs_identity_event.h"
#include "entry_internal.h"

namespace grc {

namespace {

void live_close_async_begin();

#if SCENEWIRE_DEV_PATHS
// At arm: starts the clocks perf.json's deltas and perf-timeline.jsonl's seconds are measured
// against.
void perf_arm() {
  g_perf.arm_ns = monotonic_ns();
  g_perf.last_frame_ns = 0;
  g_perf.timeline_last_second = -1;
  g_perf.main_thread_clock.arm();
}
#endif

}  // namespace

namespace entry_impl {

void note_root_clear_color(const rs2::Color4 &color) {
  if (!rs::mirror_instance().set_root_clear_color(color) && !g_stream.root_nonfinite_logged) {
    g_stream.root_nonfinite_logged = true;
    log_line("canvas2d: the clear colour has a component that is not finite; sending 0 for it");
  }
}

void read_root_clear_color() {
  if (g_stream.clear_color_getter == nullptr) return;
  using Getter = Color (*)(void *);
  const Color color =
      reinterpret_cast<Getter>(g_stream.clear_color_getter)(g_state.facts.singleton);
  note_root_clear_color({color.r, color.g, color.b, color.a});
}

void rebase_mirror_viewport(const rs::RootInfo &root) {
  rs::mirror_instance().set_snap_2d(root.snap_2d_transforms, root.snap_2d_vertices);
  rs::mirror_instance().set_global_canvas_reference(root.final_transform);
}

}  // namespace entry_impl

namespace {

// Blocking teardown retains the carrier index order and the original evidence order.
void live_close_and_stop() {
  if (g_live.hub == nullptr || g_live.stopped) {
    return;
  }
  live_close_begin();
  if (g_live.carriers != nullptr) {
    g_live.carriers->stop();  // ws: the 2-second flush budget
  }
  live_close_finish();
}

// One linger step: drain closes; stop once every receiver closed or the
// linger ran out. `blocking` waits here (shutdown); otherwise the next frame
// callback continues (disarm).
void live_linger(bool blocking) {
  if (!g_live.ending || g_live.stopped || g_live.closing) {
    return;
  }
  for (;;) {
    // CAR6: script carriers get the end records (and the hub's closes) while the linger waits,
    // with no frame callback in between when blocking.
    live::gd_carriers_flush();
    live::gd_tracks_flush();  // TRK2: and track receivers their closed signals
    live_drain(g_state.frames_total);
    if (g_live.hub->open_connections() == 0 || monotonic_ns() >= g_live.linger_deadline_ns) {
      if (g_live.close_async) live_close_async_begin();
      else live_close_and_stop();
      return;
    }
    if (!blocking) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

}  // namespace

namespace entry_impl {

// Ends live delivery: the end record to every streaming connection
// (rs2::Hub::finish), then the linger.
void live_finish(rs2::EndReason reason, bool blocking) {
  if (g_live.hub == nullptr || g_live.ending || g_live.stopped) {
    return;
  }
  live_drain(g_state.frames_total);
  grc::audio::cue_credential_clear();  // a finished stream serves no track
  if (g_live.tracks != nullptr) {
    // TRK1 (T13): tracks end with live, at once, and never hold the linger open.
    g_live.tracks->close_all(1001, "stream-ended");
#if SCENEWIRE_DEV_PATHS
    refresh_live_tracks();
#endif
  }
  g_live.hub->finish(reason, g_state.frames_total, monotonic_ns());
  g_live.ending = true;
  g_live.linger_deadline_ns = monotonic_ns() + g_live.linger_ns;
  live_linger(blocking);
}

}  // namespace entry_impl

namespace {

// The whole end on the calling thread (shutdown, unload, a self-ended stream, a failed arm).
// Only the first call while the stream is open does anything.
void stream_finish(rs2::EndReason reason) {
  if (!stream_finish_main(reason) || g_stream.publisher == nullptr) {
    return;
  }
  stream_sinks_end(reason);
  stream_finish_after_sinks(reason);
}

// GRC_LIVE_AWAIT_HELLO_MS=<ms>
// holds the host's whole timeline -- this frame callback, so the main loop, the fixture's frame
// counter and every capture frame stamp -- at the first armed publish until a receiver's hello has
// arrived, or for at most <ms>. Off (unset) by default, so a real-time host is byte for byte what
// it was; the fast-frame correctness legs set it so a receiver's start-up costs no host frames and
// a faster-than-real-time host cannot run its join window out before the receiver connects. Only
// the first hold of a run waits: a reconnect or a second receiver joins a running timeline.
struct LiveAwaitHello {
  bool checked = false;
  uint64_t timeout_ms = 0;
};

LiveAwaitHello g_live_await;

// GRC_LIVE_AWAIT_HELLOS=N (default 1, a test knob beside GRC_LIVE_AWAIT_HELLO_MS) holds
// the frame until N viewers' hellos were accepted, so viewers started together share their first
// frame (and so number their transactions alike).
uint64_t g_live_await_hellos = 1;

bool live_any_hello() {
  return g_live.hub->viewer_count() >= g_live_await_hellos;
}

void live_await_first_hello(uint64_t frame) {
  if (g_live_await.checked) {
    return;
  }
  g_live_await.checked = true;
  if (g_live.hub == nullptr || g_live.carriers == nullptr || g_live.stopped) {
    return;
  }
  if (!env_positive("GRC_LIVE_AWAIT_HELLO_MS", 0, &g_live_await.timeout_ms)) {
    log_line("live: await-hello: ignoring an invalid GRC_LIVE_AWAIT_HELLO_MS (a positive ms)");
    return;
  }
  if (!env_positive("GRC_LIVE_AWAIT_HELLOS", 1, &g_live_await_hellos)) {
    g_live_await_hellos = 1;
  }
  if (g_live_await.timeout_ms == 0 || live_any_hello()) {
    return;
  }
  const uint64_t start_ns = monotonic_ns();
  const uint64_t deadline_ns = start_ns + g_live_await.timeout_ms * 1000000ull;
  bool hello = false;
  while (!hello && monotonic_ns() < deadline_ns) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    live_drain(frame);
    hello = live_any_hello();
  }
  log_line("live: await-hello: held frame " + std::to_string(frame) + " for " +
           std::to_string((monotonic_ns() - start_ns) / 1000000ull) + " ms, " +
           (hello ? std::string("a hello arrived") : std::string("timed out")));
}

bool live_hold_on() {
  live_hold_config();
  return g_live.hub != nullptr && g_live.carriers != nullptr && !g_live.stopped && !g_live.ending;
}

// The latest `from` of the windows whose last frame is `frame` (a quit window `q-q` beside a shot
// window ending at q wins: q itself must be applied), or 0 when none ends there.
uint64_t live_hold_from(uint64_t frame) {
  if (!live_hold_on()) {
    return 0;
  }
  uint64_t from = 0;
  for (const auto &w : g_live_hold.windows) {
    if (w.second == frame) {
      from = std::max<uint64_t>(from, std::max<uint64_t>(w.first, 1));
    }
  }
  return from;
}

// After the publish of `frame`: the frame every receiver must have applied before the timeline
// goes on -- the window's `from` when `frame` ends one, `frame` itself when this callback sent a
// stall's recovery (GRC_LIVE_HOLD_RECOVERY_FRAMES) -- or 0 for no hold.
uint64_t live_hold_after_publish(uint64_t frame) {
  if (!live_hold_on()) {
    return 0;
  }
  if (g_live_hold.recovery_frames != 0 &&
      g_live.hub->backlog_sent_frames() >= g_live_hold.recovery_frames) {
    return frame;
  }
  return live_hold_from(frame);
}

// HC1 test knob (see stream_publish): GRC_HC_SABOTAGE=pin-late, read at the first publish.
bool g_hc_pin_late = false;

unsigned g_hc_pin_late_frames = 0;

// after the snapshot (so a new item's `published` says
// whether this snapshot carries it), the union the granted viewers ask, then the items created
// since the watermark, within the budget, handed to the hub's formation side.
void item_meta_frame(uint64_t frame) {
  const uint64_t version = g_live.hub != nullptr ? g_live.hub->item_meta_version() : 0;
  if (version != g_meta.hub_version) {
    g_meta.hub_version = version;
    rs::item_meta::Request want =
        g_live.hub != nullptr ? g_live.hub->item_meta_union() : rs::item_meta::Request();
    const bool file = g_stream.publisher != nullptr && g_stream.publisher->item_meta_on();
    if (file) {
      // The file sinks' request joins the viewers' union.
      const std::uint32_t fields = want.field_bits() | g_meta.file.field_bits();
      want.fields.clear();
      for (int i = 0; i < rs::item_meta::kFieldCount; ++i) {
        if ((fields & rs::item_meta::field_bit(i)) != 0) {
          want.fields.push_back(rs::item_meta::kFieldNames[i]);
        }
      }
      for (const std::string &g : g_meta.file.groups) {
        if (std::find(want.groups.begin(), want.groups.end(), g) == want.groups.end()) {
          want.groups.push_back(g);
        }
      }
      for (const std::string &k : g_meta.file.meta_keys) {
        if (std::find(want.meta_keys.begin(), want.meta_keys.end(), k) == want.meta_keys.end()) {
          want.meta_keys.push_back(k);
        }
      }
    }
    g_meta.host.set_union(want, frame);
    g_meta.on = g_meta.host.on();
  }
  if (!g_meta.on) {
    return;
  }
  std::shared_ptr<const rs::item_meta::Batch> batch = g_meta.host.pass(rs::mirror_instance(), frame);
  if (batch == nullptr) {
    return;
  }
  if (g_live.hub != nullptr) {
    g_live.hub->item_meta_batch(batch);
  }
  if (g_stream.publisher != nullptr && g_stream.publisher->item_meta_on()) {
    g_stream.publisher->item_meta_batch(batch);
  }
}

void stream_publish(uint64_t frame) {
  if (g_stream.status != "open") {
    return;
  }
  if (g_presentation.pending) {
    // Keep processing carrier events during relayout without capturing intermediate geometry.
#if SCENEWIRE_DEV_PATHS
    resources_drain();
#endif
    live_drain(frame);
    return;
  }
  ++g_api_arm.published;
  static const bool hc_knob = [] {
    const char *v = GRC_TEST_SWITCH("GRC_HC_SABOTAGE");
    g_hc_pin_late = v != nullptr && std::string(v) == "pin-late";
    return true;
  }();
  (void)hc_knob;
  if (g_stream.spurious_frame != 0 && frame == g_stream.spurious_frame) {
    // spurious-texture-update: a version bump with identical bytes, and
    // its own hook-log line marked "sabotage":true, so the log and the stream still agree.
    const uint64_t rid = rs::mirror_instance().spurious_texture_update(frame);
#if SCENEWIRE_DEV_PATHS
    if (rid != 0) {
      rs::TapContext ctx;
      ctx.frame = frame;
      ctx.t_ns = monotonic_ns();
      ctx.main_thread = true;
      rs::resource_log().spurious_update(ctx, rid);
    }
#endif
    log_line("stream: spurious-texture-update at frame " + std::to_string(frame) + " rid=" +
             std::to_string(rid));
  }
#if SCENEWIRE_DEV_PATHS
  resources_drain();
#endif
  live_drain(frame);
  live_await_first_hello(frame);  // GRT3: off unless GRC_LIVE_AWAIT_HELLO_MS
  if (const uint64_t hold_from = live_hold_from(frame)) {  // LF1: off unless GRC_LIVE_HOLD_WINDOWS
    live_hold_phase(frame, hold_from, true, frame);
  }
  // G6r: one steady-clock read shared by the due-tick check below and, when a snapshot is taken,
  // by the hub's own on_frame() timing -- the quarter-period slack in tick_due() absorbs the few
  // nanoseconds this function otherwise takes before the snapshot would have been copied.
  const uint64_t now_ns = monotonic_ns();
  const bool live_wants = g_live.hub != nullptr && g_live.hub->wants_snapshot(frame, now_ns);
  // Preview demand names only bodies already published by the hub. Completion never changes
  // the mirror epoch or delays a drawable transaction.
  if (g_live.hub && (g_live.hub->has_preview_viewer() || g_live.previews)) {
    if (!g_live.previews) g_live.previews = std::make_unique<rs::TexturePreviewProducer>(&rs::texture_cache());
    g_live.previews->service_previews(frame, g_live.hub->preview_demand_epoch(),
        []() -> const rs::PreviewDemand & { return g_live.hub->preview_demand(); },
        [](rs::PreviewSource &s) { return rs::mirror_instance().preview_current(s.id, s.rid, s.version, s.hash, &s.version); },
        [](const rs::PreviewKey &k, const rs::TexturePreview &p) {
          return g_live.hub->offer_preview(k.hash, k.region, p.width, p.height, p.rgba, k.size);
        }, &g_live.hub->preview_counters(), [](const std::string &line) { log_line(line); },
        g_live.hub->preview_publication_epoch());
  }
  // G8ku (D6): start the lazy encodes this frame's state admits and attach the finished ones,
  // before the epoch is read, so an attached variant is this callback's mutation. Under
  // GRC_TEXTURE_ENCODE_WAIT_FRAME finished encodes wait for that frame, which waits for them all.
  if (g_stream.basis) {
    const uint64_t wait_frame = g_stream.basis_config.wait_frame;
    const std::size_t attached = rs::mirror_instance().service_basis(
        wait_frame == 0 || frame >= wait_frame, wait_frame != 0 && frame == wait_frame);
    if (!g_stream.basis_prepare_rids.empty()) {
      std::erase_if(g_stream.basis_prepare_rids, [](std::int64_t rid) {
        const auto result = rs::mirror_instance().basis_prepare_result(static_cast<std::uint64_t>(rid));
        if (result == rs::BasisResult::Pending) return false;
        texture_prepare_emit(rid, result);
        return true;
      });
    }
    if (attached != 0 && wait_frame != 0 && frame == wait_frame) {
      log_line("stream: attached " + std::to_string(attached) + " " +
               rs::generated_codec_name(g_stream.basis_config.codec) + " variants at frame " +
               std::to_string(frame));
    }
  }
  if (g_stream.workers_started && g_stream.workers.publish_pending) {
    rs::mirror_instance().service_pending();  // G8kf: a finished worker's texture returns as ok
  }
  // P3-TM: this iteration's shader time (a mirror change only while a TIME reader exists).
  rs::mirror_instance().set_shader_time(rs::shader_clock().total);
  read_root_clear_color();  // canvas2d; off, one branch
  if (g_rearm.canvas2d) {
    // Before the epoch is read, so that a global's change counts in this frame's.
    rs::mirror_instance().service_globals();
    hooks_log_global_verdicts();
  }
  hints_frame(frame);  // off, one branch
  uint64_t epoch = rs::mirror_epoch();
  // With a live server the served set holds the current state's payloads, pinned
  // before a transaction naming them goes out. only while somebody
  // reads the stream. A listener with no connection that has sent a hello takes no snapshot of
  // its own (a file sink's still runs), and the first hello's callback is a viewer callback, so
  // its snapshot is pinned before that connection's first transaction is sent, exactly as when
  // every callback snapshotted. Payloads an earlier viewer left in the served set stay servable
  // (in-flight GETs of a viewer that just dropped) until the next viewer's retire() replaces them.
  const bool serving = g_live.hub != nullptr && g_live.served != nullptr && !g_live.stopped &&
                       g_live.hub->has_viewer();
  if (g_live.hub && g_live.hub->tweens().on()) {
    g_live.hub->tweens().observe_materials(rs::tweens::ticks_usec(),rs::tweens::resolve_material);
  }
  if (g_live.hub && !g_live.hub->has_flipbook_viewer() && g_live.hub->flipbooks().needs_binding()) {
    g_live.hub->flipbooks().bind_pending(rs::tweens::ticks_usec(), rs::flipbooks::resolve_target);
  }
  const bool idle = g_stream.publisher == nullptr && !live_wants && !serving;
  bool once_due = false;
  const bool once_tracked = rs::mirror_instance().once_viewports_tracked();
  if (once_tracked) {
    once_due = g_stream.once_hold.prepare(rs::mirror_instance().once_viewports());
    rs::mirror_instance().once_inputs(g_stream.once_hold.particles(), g_stream.once_hold.reads_time());
  }
  const auto idle_frame = [&]() {
    // Credit and publish pacing must not move an omitted start to the next send.
    if (g_live.hub && g_live.hub->tweens().on()) {
      g_live.hub->tweens().announce_frame(rs::tweens::ticks_usec());
    }
#if SCENEWIRE_DEV_PATHS
    multimesh_states_log();
    particles_states_log();  // PM1: a free's last state, even without a snapshot
#endif
    if (g_live.hub != nullptr) {
      g_live.hub->on_frame(frame, monotonic_ns(), nullptr, epoch, 0);
    }
  };
  if (idle && !once_due) {
    idle_frame();
    return;
  }
  // File-only capture needs the backing but has no HTTP consumer. Keep the index for
  // queued snapshots that may be published later and for full-walk comparisons.
  const bool serving_index = g_live.hub != nullptr || g_stream.workers_started || g_hc_shadow;
#if SCENEWIRE_DEV_PATHS
  rs::mirror_set_payload_readers(rs::resource_log().wants_lines(), serving_index);
#else
  rs::mirror_set_payload_readers(false, serving_index);
#endif
  const bool adopt_holds = rs::adopt_stage_holds_publish();
  if (adopt_holds && !once_due) {
    // The existing pending-delivery hold: an incomplete adoption never enters HoldBack, so
    // worker completion or teardown cannot publish an older snapshot with unknown textures.
    if (g_live.hub) g_live.hub->on_frame(frame, monotonic_ns(), nullptr, epoch, 0);
    return;
  }
  const auto map_refs = [](const std::vector<rs::PayloadMap> &maps) {
    std::vector<const rs::PayloadMap *> refs;
    refs.reserve(maps.size());
    for (const auto &map : maps) {
      refs.push_back(&map);
    }
    return refs;
  };
  const auto retire = [&](const rs::Captured &current, uint64_t at,
                          std::vector<rs::ServeEvent> *events) {
    const auto outstanding = g_live.hub->outstanding_serving_payloads();
    g_live.served->retire(current.serving_payloads(), map_refs(outstanding), at, events);
  };
#if SCENEWIRE_DEV_PATHS
  const auto log_serve_events = [&](const std::vector<rs::ServeEvent> &events) {
    rs::TapContext ctx;
    ctx.frame = frame;
    ctx.t_ns = monotonic_ns();
    ctx.main_thread = true;
    for (const rs::ServeEvent &e : events) {
      rs::resource_log().serve_event(ctx, e.op, e.hash, e.bytes, e.reason, 0, -1, e.sabotage);
    }
  };
#endif
  const uint64_t t0 = monotonic_ns();
  std::optional<rs::Mirror::OnceIds> once_ids;
  if (once_tracked) once_ids.emplace(g_stream.once_hold.reservation_counts());
  rs::Captured snapshot = rs::mirror_snapshot(0, frame, once_tracked, adopt_holds,
                                             once_ids ? &*once_ids : nullptr);
  if (g_rearm.canvas2d) {
    hooks_log_global_verdicts();  // a global changed since service_globals()
  }
  bool private_rigid = false;
  if (g_rearm.rigid3d && !adopt_holds) {
    rs::rigid3d::attach_world(snapshot, g_stream.rigid3d.world);
    // Both counters advance monotonically within an arm. Camera-only updates
    // must mark the same pending target as changes to the canvas.
    epoch += g_stream.rigid3d.version;
    if (!snapshot.rigid3d || !snapshot.state.failures.empty()) {
      // This is a completed attempt. Do not sample or publish a partial picture.
      g_live.hub->on_frame(frame, monotonic_ns(), nullptr, epoch, 0);
      if (rigid3d_named_world(g_rearm.rigid3d) && serving) {
        // No picture is sent from here, for a missing view or for a capture failure, which
        // lasts for the whole arm. The retire after a publication is therefore not reached:
        // keep exactly what a sent or pending picture names. The current map is left empty
        // because retire() serves all it is given, and this snapshot holds bodies that no
        // picture names and that the budget check below has not seen.
        const auto outstanding = g_live.hub->outstanding_serving_payloads();
        std::vector<rs::ServeEvent> *serve_events = nullptr;
#if SCENEWIRE_DEV_PATHS
        std::vector<rs::ServeEvent> events;
        if (rs::resource_log().wants_lines()) serve_events = &events;
#endif
        g_live.served->retire(rs::PayloadMap{}, map_refs(outstanding), frame, serve_events);
#if SCENEWIRE_DEV_PATHS
        log_serve_events(events);
#endif
      }
      cap::gd_capture_emit({"capture_refused", {cap::Value::Object{
          {"session_id", g_api_arm.session_id}, {"frame", std::int64_t(frame)},
          {"reason", snapshot.rigid3d ? "capture-failure" : "rigid3d-invalid-view"}}}});
      if (!once_due) return;
      private_rigid = true;
    }
  }
  // Only rewrite the outgoing item table. All resources, payloads and names
  // still belong to the normal snapshot and follow its publication hold-back.
  g_stream.static_textures.project(g_stream.shader_policy, snapshot.state,
                                   rs::flipbooks::resolve_static_texture);
  if (once_tracked) {
    bool resolved = false;
    std::string error;
    const bool moved = g_stream.once_hold.project(snapshot,
        [&](rs::OnceTable table) { return once_ids->allocate(table); },
        [&](rs::Captured &drawing) {
          if (error.empty()) rs::resolve_once_captured(drawing, resolved, &error);
        });
    once_ids->finish();
    if (!error.empty()) {
      log_line("stream: " + error + " at frame " + std::to_string(frame));
      g_stream.reason = error;
      stream_finish(rs2::EndReason::Shutdown);
      return;
    }
    rs::mirror_instance().once_inputs(g_stream.once_hold.particles(), g_stream.once_hold.reads_time());
    if (resolved || moved) rs::mirror_instance().once_changed();
    epoch = rs::mirror_epoch() + (g_rearm.rigid3d ? g_stream.rigid3d.version : 0);
    if (idle || adopt_holds || private_rigid) {
      const auto retained = g_stream.once_hold.retained();
      std::vector<const rs::PayloadMap *> maps;
      for (const auto *drawing : retained) maps.push_back(&drawing->payloads);
      g_stream.once_held_bytes = std::max(g_stream.once_held_bytes,
          rs::payload_union_bytes(maps) + rs::keyed_snapshot_bytes(retained));
      uint64_t retained_bytes = 0;
      if (!rs2::publication_fits(snapshot, nullptr, g_live.hub.get(), nullptr,
                                 g_stream.budget_bytes, retained_bytes, nullptr, &retained)) {
        log_line("stream: once-held resource budget exceeded at frame " + std::to_string(frame));
        g_stream.once_hold.give_up();
        rs::mirror_instance().once_inputs({}, false);
        rs::mirror_instance().once_changed();
        epoch = rs::mirror_epoch();
        g_stream.holdback.clear();
      }
      if (adopt_holds) {
        if (g_live.hub) g_live.hub->on_frame(frame, monotonic_ns(), nullptr, epoch, 0);
      } else if (!private_rigid) {
        idle_frame();
      }
      return;
    }
  }
  uint64_t snapshot_ns = monotonic_ns() - t0;
  // Sample the same main-thread state as the picture, before texture workers
  // can delay its publication. A consumer must only read here.
  if (g_api_arm.capture_frames && (live_wants || serving) &&
      g_api->phase() == cap::State::Armed) {
    if (g_rearm.rigid3d) g_stream.rigid3d.sampling = true;
    cap::gd_capture_emit({"capture_sample", {cap::Value::Object{
        {"session_id", g_api_arm.session_id}, {"frame", std::int64_t(frame)}}}});
    if (g_rearm.rigid3d) g_stream.rigid3d.sampling = false;
  }
  if (g_live.hub && g_live.hub->tweens().on()) {
    snapshot.tweens = std::make_shared<const rs::tweens::Frame>(
        g_live.hub->tweens().snapshot(rs::tweens::ticks_usec(),rs::tweens::resolve_node,rs::tweens::resolve_material,
                                     [&snapshot](std::uint32_t id) { return snapshot.state.items.find(id) != nullptr; }));
  }
  if (g_live.hub && g_live.hub->has_flipbook_viewer()) {
    snapshot.flipbook_time_us = snapshot.tweens ? snapshot.tweens->t_us : rs::tweens::ticks_usec();
    auto &flipbooks = g_live.hub->flipbooks();
    snapshot.flipbook_grant_epoch = flipbooks.grant_epoch();
    snapshot.flipbooks = flipbooks.sample(snapshot, *snapshot.flipbook_time_us,
                                         rs::flipbooks::texture_id, rs::flipbooks::read_image,
                                         rs::flipbooks::source_alive);
  }
  if (g_meta.grant != 0) {
    item_meta_frame(frame);  // TAG1: off, one branch; on, the frame's new items
  }
  if (g_hc_shadow) {
    // HC4a: the shadow oracle found the persistent tables and the full walk apart (HC4b: or the
    // budget's or serving's walks over the payload maps' differences, at an earlier callback).
    std::string mismatch = rs::mirror_instance().hc_shadow_failure();
    if (mismatch.empty() && !g_hc_shadow_budget.empty()) {
      mismatch = g_hc_shadow_budget;
    }
    if (!mismatch.empty()) {
      log_line("stream: hc-shadow-mismatch at frame " + std::to_string(frame) + ": " + mismatch);
      g_stream.reason = "hc-shadow-mismatch: " + mismatch;
      stream_finish(rs2::EndReason::Shutdown);
      return;
    }
  }
#if SCENEWIRE_DEV_PATHS
  multimesh_states_log();
  particles_states_log();  // PM1 rule 12: this frame's `state` lines
  if (g_state.evidence_ready) {
    g_perf.snapshot_us.add(snapshot_ns / 1000);  // Q3d snapshot_us (G6r)
  }
#endif
  // the publication hold-back. A snapshot naming a texture
  // whose worker has not delivered its hash is held; the newest ready one is published, stamped
  // with its own frame for the file sinks, and the live hub gets it as this callback's state.
  uint64_t publish_frame = frame;
  uint64_t publish_epoch = epoch;
  if (g_stream.workers_started) {
    rs::HeldSnapshot offered;
    offered.snapshot = std::move(snapshot);
    offered.frame = frame;
    offered.epoch = epoch;
    offered.snapshot_ns = snapshot_ns;
    rs::HeldSnapshot ready;
    bool publish = false;
    std::string error;
    if (!g_stream.holdback.offer(std::move(offered), frame,
                                 g_stream.workers.fault_publish_before_ready, &ready, &publish,
                                 &error)) {
      log_line("stream: " + error + " at frame " + std::to_string(frame));
      g_stream.reason = error;
      stream_finish(rs2::EndReason::Shutdown);
      return;
    }
    if (!publish) {
      if (g_live.hub != nullptr) {
        g_live.hub->on_frame(frame, monotonic_ns(), nullptr, epoch, 0);
      }
      return;
    }
    snapshot = std::move(ready.snapshot);
    publish_frame = ready.frame;
    publish_epoch = ready.epoch;
    snapshot_ns = ready.snapshot_ns;
  }
#if SCENEWIRE_DEV_PATHS
  if (g_rearm.rigid3d_delay_frames && live_wants) {
    // Hold the first ready picture intact. Later samples still run and the
    // latest state remains in the mirror and registration for the next slot.
    auto &view = g_stream.rigid3d;
    if (!view.delayed) {
      view.delay_start = frame;
      view.delayed = std::make_unique<rs::HeldSnapshot>(
          rs::HeldSnapshot{std::move(snapshot), publish_frame, publish_epoch, snapshot_ns});
    }
    if (frame - view.delay_start < g_rearm.rigid3d_delay_frames) {
      g_live.hub->on_frame(frame, monotonic_ns(), nullptr, epoch, 0);
      return;
    }
    snapshot = std::move(view.delayed->snapshot);
    publish_frame = view.delayed->frame;
    publish_epoch = view.delayed->epoch;
    snapshot_ns = view.delayed->snapshot_ns;
    view.delayed.reset();
  }
#endif
  if (snapshot.once_unprojected) {
    std::string error;
    if (!rs::prepare_once_budget(snapshot, g_stream.workers.fault_publish_before_ready, error)) {
      g_stream.reason = error;
      stream_finish(rs2::EndReason::Shutdown);
      return;
    }
  }
  if (g_live.hub && g_live.hub->has_flipbook_viewer()) {
    snapshot.flipbook_view = g_live.hub->flipbooks().project(snapshot);
  }
  // Account for raw backing in the capture and outstanding states, plus distinct HTTP bodies
  // retained from previous publications.
  {
    uint64_t retained_bytes = 0;
    std::vector<const rs::Captured *> drawings;
    if (once_tracked) {
      drawings = g_stream.once_hold.retained();
      g_stream.once_held_bytes = std::max(g_stream.once_held_bytes, std::max(rs::once_retained_bytes(drawings), rs::once_published_bytes(snapshot)));
    }
    const auto *previous = g_stream.publisher ? g_stream.publisher->last_published() : nullptr;
    const auto fits = [&](const rs::Captured &current) {
      const auto *retained = drawings.empty() ? nullptr : &drawings;
      if (rs2::publication_fits(current, previous, g_live.hub.get(), serving ? g_live.served.get() : nullptr,
                               g_stream.budget_bytes, retained_bytes,
                               g_hc_shadow ? &g_hc_shadow_budget : nullptr, retained)) return true;
      if (!g_stream.once_hold.budget_generation()) return false;
      if (serving) retire(current, publish_frame, nullptr);
      return rs2::publication_fits_after_once(
          current, previous, g_live.hub.get(), serving ? g_live.served.get() : nullptr,
          g_stream.budget_bytes, retained_bytes, g_stream.once_hold.budget_generation(), retained);
    };
    const auto &current = snapshot.flipbook_view ? *snapshot.flipbook_view : snapshot;
    bool accepted = fits(current);
    if (!accepted && serving && g_live.served_flipbook_extras) {
      const bool publishing_extras = snapshot.flipbook_view && snapshot.flipbooks &&
                                     !snapshot.flipbooks->extras.empty();
      if (!publishing_extras) {
        retire(current, publish_frame, nullptr);
        accepted = fits(current);
      }
    }
    if (!accepted && snapshot.flipbook_view) {
      // Supplemental textures must not cause the ordinary stream to hit the shared budget.
      g_live.hub->close_flipbook_viewers(publish_frame);
      snapshot.flipbook_view.reset();
      snapshot.flipbooks.reset();
      if (serving) {
        retire(snapshot, publish_frame, nullptr);
        g_live.served_flipbook_extras = false;
      }
      accepted = fits(snapshot);
    }
    if (!accepted && (!drawings.empty() || snapshot.once_unprojected)) {
      log_line("stream: once-held resource budget exceeded at frame " + std::to_string(frame));
      accepted = rs::restore_once_budget(snapshot, g_stream.once_hold, previous, g_live.hub.get(),
          serving ? g_live.served.get() : nullptr, g_stream.budget_bytes, publish_frame, retained_bytes);
      rs::mirror_instance().once_inputs({}, false);
      rs::mirror_instance().once_changed();
      publish_epoch = rs::mirror_epoch();
      drawings.clear();
      g_stream.holdback.clear();
    }
    snapshot.once_unprojected.reset();
    snapshot.once_pending.clear();
    snapshot.once_pending_maps.clear();
    snapshot.once_pending_lights.clear();
    if (snapshot.flipbook_view && snapshot.flipbook_view->once_unprojected) {
      auto view = std::make_shared<rs::Captured>(*snapshot.flipbook_view);
      view->once_unprojected.reset();
      view->once_pending.clear();
      view->once_pending_maps.clear();
      view->once_pending_lights.clear();
      snapshot.flipbook_view = std::move(view);
    }
    g_stream.retained_bytes_max = std::max(g_stream.retained_bytes_max, retained_bytes);
    if (!accepted) {
      log_line("stream: resource-budget-exceeded at frame " + std::to_string(frame) + ": " +
               std::to_string(retained_bytes) + " > " + std::to_string(g_stream.budget_bytes));
      g_stream.reason = "resource-budget-exceeded: " + std::to_string(retained_bytes) +
                        " bytes retained, the budget is " + std::to_string(g_stream.budget_bytes);
      stream_finish(rs2::EndReason::Shutdown);
      return;
    }
  }
  const rs::Captured *published = &snapshot;
  if (g_stream.publisher != nullptr) {
    if (!g_stream.publisher->publish(std::move(snapshot), publish_frame, snapshot_ns)) {
      const std::string error = g_stream.publisher->error();
      log_line("stream: write failed at frame " + std::to_string(frame) +
               (error.empty() ? std::string() : " (" + error + ")"));
      g_stream.reason = error.empty() ? std::string("transaction write failed") : error;
      stream_finish(rs2::EndReason::Shutdown);
      return;
    }
    published = g_stream.publisher->last_published();
  } else {
    snapshot.state.frame = publish_frame;
  }
  if (g_stream.gate8.adopt && rs::adopt_stage_stats().arm_to_first_publish_us == 0) {
    rs::adopt_stage_published();
    rs::mirror_instance().set_recover(
        true, g_stream.adopt_fault != rs::AdoptFault::HoldOffSkipRepublish);
  }
  if (g_hints.on) {
    g_hints.set_in_state(published->payloads);  // the next budget walk's captured state
  }
  if (g_live.hub != nullptr) {
    // P3-SP: the hub holds the published snapshot shared (every connection's base is this one
    // object, never a per-connection copy): moved in when there is no file sink, copied once when
    // the publisher keeps its own.
    std::shared_ptr<const rs::Captured> shared;
    if (live_wants) {
      if (g_stream.publisher == nullptr) {
        shared = std::make_shared<const rs::Captured>(std::move(snapshot));
      } else {
        shared = g_stream.publisher->last_published_shared();  // HC5: no copy
      }
      published = shared.get();
    }
#if SCENEWIRE_DEV_PATHS
    std::vector<rs::ServeEvent> events;
    // SERVED-MAP: a serve event is only a hook-log line, and building one spells its key back out.
    // With the log off (GRC_HOOK_LOG=off, HC1) nothing would read the events, so none is built.
    std::vector<rs::ServeEvent> *const serve_events =
        rs::resource_log().wants_lines() ? &events : nullptr;
#else
    constexpr std::vector<rs::ServeEvent> *serve_events = nullptr;
#endif
    // HC1 sabotage `pin-late` (env GRC_HC_SABOTAGE, a test knob, never declared on the wire): the
    // first hello's snapshot is not pinned before the send -- no pin, no retire for the first 30
    // callbacks with a viewer -- so the first transaction names payloads that answer 404.
    const bool pin_late = serving && g_hc_pin_late && g_hc_pin_late_frames++ < 30;
    if (serving && !pin_late) {
      // wrong-hash (G2b2/G2c2): the store corrupted its copy at this publish; serve the same.
      if (g_stream.store != nullptr && !g_stream.store->corrupted_hash().empty()) {
        g_live.served->corrupt(g_stream.store->corrupted_hash());
      }
      // Phase 1: everything the hub may send now is servable before it goes out.
      const auto held = g_live.hub->held_serving_payloads();
      auto sendable = map_refs(held);
      const auto &current = published->flipbook_view ? *published->flipbook_view : *published;
      const auto payloads = current.serving_payloads();
      if (published->flipbook_view && published->flipbooks && !published->flipbooks->extras.empty()) {
        g_live.served_flipbook_extras = true;
      }
      sendable.insert(sendable.begin(), &payloads);
      g_live.served->pin(sendable, frame, serve_events);
    }
    g_live.hub->on_frame_shared(frame, monotonic_ns(), shared, publish_epoch, snapshot_ns);
    if (serving && !pin_late) {
      // Phase 2: keep current and outstanding resources, including pending stale targets.
      const bool retire_extras = g_live.served_flipbook_extras && !g_live.hub->has_flipbook_viewer();
      const auto &current = !retire_extras && published->flipbook_view
          ? *published->flipbook_view : *published;
      retire(current, frame, serve_events);
      if (retire_extras) g_live.served_flipbook_extras = false;
      if (g_hc_shadow && g_hc_shadow_budget.empty()) {
        g_hc_shadow_budget = g_live.served->shadow_failure();  // HC4b: serving's own oracle
      }
#if SCENEWIRE_DEV_PATHS
      log_serve_events(events);
#endif
    }
  }
}

void do_disarm(const char *phase);

void swap_cycle_armed();

void api_arm_rollback(const std::string &reason) {
  grc::audio::cue_credential_clear();
  live::gd_tracks_builtin_discard_pending();
  const bool opened = g_stream.status == "open";
  stream_finish(rs2::EndReason::Disarm);
  if (!opened) {
    // Startup can begin resource work before a sink opens; stream_finish only closes open streams.
    workers_finish();
    encoders_finish();
    if (rs::adopt_resources_active()) {
      rs::adopt_warm_finish();
#if SCENEWIRE_DEV_PATHS
      emit("warm.json", rs::adopt_warm_json(g_rearm.arm_index, g_state.frames_total));
      emit("refusals.json", rs::adopt_refusals_json(g_rearm.arm_index, g_state.frames_total));
      emit("canvas-texture-resolver.json", rs::canvas_texture_resolver_json());
#endif
      rs::adopt_reload_finish();
#if SCENEWIRE_DEV_PATHS
      emit("reload.json", rs::adopt_reload_json(g_rearm.arm_index, g_state.frames_total));
#endif
      rs::adopt_resources_end();
    }
    rs::mirror_enable(false);
  }
  // LS3: a failed arm is torn down as a disarm is (Q3), on the main thread: a carrier that did
  // start is stopped here (an error path, never the swap's), then everything is released.
  g_live.close_async = false;
  live_linger(true);
  if (g_live.hub == nullptr && g_live.carriers != nullptr) {
    g_live.carriers->stop();  // started carriers with no hub (the arm failed before it)
  }
  do_disarm("api");
  inflight_ready(true);
  arm_release();
  g_state.evidence_dir = g_rearm.evidence_root;
  g_state.standby = true;
  decide("standby", "arm-failed: " + reason);
  g_api->arm_failed(reason);
  if (g_swap.on) {
    log_line("swap-cycle: the arm failed (" + reason + "); the cycle stops");
    g_swap.on = false;
  }
}

// LS3: every arm starts from the state a capture that never armed has, but for the per-load
// fields: the stream and live structs are rebuilt for a re-arm, each arm k >= 2 gets its own
// evidence directory and recordings, and the one-shot flags of the frame path are cleared.
bool arm_prepare() {
  g_rearm.release_recorded = false;
  grc::audio::cue_credential_clear();  // nothing of an earlier arm is served to this one
  const uint64_t k = g_rearm.arm_index;
  g_state.evidence_dir = g_rearm.evidence_root;
  if (k >= 2) {
    Stream stream;
    g_stream = std::move(stream);
    Live live;
    live.listen = g_live.listen;
    live.net_module = g_live.net_module;  // loaded once, never unloaded (D8)
    g_live = std::move(live);
    if (g_state.evidence_ready) {
      g_state.evidence_dir = path_join(g_rearm.evidence_root, "arm-" + std::to_string(k));
      if (!make_directories(g_state.evidence_dir)) {
        log_line("cannot create evidence directory " + g_state.evidence_dir);
        return false;
      }
    }
#if SCENEWIRE_DEV_PATHS
    g_perf.frame_interval_us = Histogram();
    g_perf.frame_callback_us = Histogram();
    g_perf.snapshot_us = Histogram();
#endif
  }
  const std::string suffix = k >= 2 ? ".arm-" + std::to_string(k) : std::string();
  g_stream.path = g_rearm.stream_out.empty() ? std::string() : g_rearm.stream_out + suffix;
  g_stream.patch_path = g_rearm.patch_out.empty() ? std::string() : g_rearm.patch_out + suffix;
  g_state.frames_armed = 0;
  g_state.disarmed = false;
  g_state.disarm_frame = -1;
  g_api_arm.published = 0;
  g_live_await = LiveAwaitHello();
  g_live_await_hellos = 1;
  g_live_hold = LiveHold();
  g_meta.hub_version = ~uint64_t{0};
  g_hc_pin_late_frames = 0;
  g_rearm.window_id = 0;
  g_rearm.min_recorded = false;
  g_rearm.min_written = false;
  g_rearm.min_restore = "none";
  // PM5: the predraw pump follows the arm (the callable is made once, the connection per arm).
  if (g_state.pump && !g_state.pump_connected) {
    std::string why;
    g_state.pump_connected = rs::predraw_pump_connect(&why);
    log_line(g_state.pump_connected ? std::string("predraw pump: connected")
                                    : "predraw pump: " + why);
  }
  return true;
}

}  // namespace

namespace entry_impl {

void arm_now(const char *source) {
  const bool api = std::string(source) == "api";
  const uint64_t start_ns = monotonic_ns();
  g_api_arm.frame = g_state.frames_total;
  if (!api) {
    g_api->arm_point();
    g_api_arm.capture_frames = false;
  }
  if (!g_state.shadow.publish(ShadowVtable::Table::Armed)) {
    log_line("arm: the singleton's vptr is not ours to replace");
    if (api) api_arm_rollback("vtable-replaced");
    else refuse("arm-failed");
    return;
  }
  g_state.armed = true;
  g_rearm.arm_index = g_api->arm_count();
  if (!arm_prepare()) {
    api_arm_rollback("evidence-dir");
    return;
  }
#if SCENEWIRE_DEV_PATHS
  perf_arm();
#endif
  stream_start();
  // API clients need a usable ws descriptor even when another carrier started successfully.
  const bool api_listener_ready = !api ||
      (g_live.carriers != nullptr && g_live.carriers->started(live::kCarrierWs) &&
       g_live.port > 0);
  const bool ok = g_stream.status == "open" &&
                  (g_live.listen.empty() || (g_live.status == "listening" && api_listener_ready));
  if (api && !ok) {
    api_arm_rollback(api_arm_failure());
    return;
  }
  // An arm that comes up ended serves no track credential, before `armed` / `stream_ended` queue.
  if (!ok) grc::audio::cue_credential_clear();
#if SCENEWIRE_DEV_PATHS
  if (g_state.evidence_ready) {
    touch_file(path_join(g_state.evidence_dir, "armed.marker"));
  }
#endif
  decide("armed", std::string());
  g_api_arm.ms = double(monotonic_ns() - start_ns) / 1e6;
  g_api->armed(api_arm_info(), !api || g_api_fault != "api-early-armed");
  if (!ok) g_api->stream_ended(api_arm_failure());
  if (g_swap.on) swap_cycle_armed();
}

}  // namespace entry_impl

namespace {

void api_arm_point() {
  g_state.api_pending_arm = false;
  g_state.standby = false;
  auto settings = g_api->arm_point();
  g_api_arm.capture_frames = settings.contains("GRC_CAPTURE_FRAMES");
  rs::settings_install(std::move(settings));
  arm_now("api");
}

void do_disarm(const char *phase) {
  if (disarm_hooks(phase)) {
    disarm_evidence();
  }
}

// Only the built-in carrier joins leave main. Consumer stops may emit script signals.
void live_close_async_begin() {
  live_close_begin();
  if (g_live.carriers != nullptr) g_live.carriers->stop_consumers();
  g_live.closing = true;
#if SCENEWIRE_DEV_PATHS
  g_api_teardown.callback_phase = "carrier-stop";
#endif
  g_api_teardown.carrier_pending = true;
  g_api_teardown.carriers.run([] {
    if (g_live.carriers != nullptr) g_live.carriers->stop_builtin();
  }, g_api_fault == "disarm-joins-on-main");
}

void api_disarm_post() {
  g_api_teardown.active = false;
#if SCENEWIRE_DEV_PATHS
  g_api_teardown.last_frame = g_state.frames_total;
#endif
  g_live.close_async = false;
  g_state.standby = true;
  g_api->disarmed(g_api_arm.published);
#if SCENEWIRE_DEV_PATHS
  api_evidence();
#endif
  g_state.evidence_dir = g_rearm.evidence_root;  // standby's evidence is the load's
  if (g_swap.on) {
    ++g_swap.done;
    g_swap.requested = false;
    g_swap.idle_phase = true;
    g_swap.phase_frame = g_state.frames_total;
#if SCENEWIRE_DEV_PATHS
    g_swap.phase_cpu_mark = g_perf.main_thread_clock.mark();
    g_swap.phase_callback_ns = 0;
    g_swap.phase_callbacks = 0;
#endif
  }
}

bool teardown_ready(cap::TeardownThread &thread, bool blocking) {
  if (!thread.done() && !blocking) return false;
  thread.join();
  return true;
}

}  // namespace

namespace entry_impl {

// LS3: the disarm, one step at a time (D1): the texture pool, the encode pool, the stream's end on
// main, the file sinks, the evidence, the linger and the carriers, then the release and
// `disarmed`. Each join runs on a teardown thread and is polled once a frame callback;
// `blocking` (shutdown, unload) runs them inline instead.
void api_teardown_advance(bool blocking) {
  ApiTeardown &t = g_api_teardown;
  const bool inline_joins = blocking || g_api_fault == "disarm-joins-on-main";
  for (;;) {
    switch (t.step) {
    case TeardownStep::Idle:
      return;
    case TeardownStep::Workers:
      if (!t.pool_pending && g_stream.workers_started) {
#if SCENEWIRE_DEV_PATHS
        t.callback_phase = "pool-wait";
#endif
        t.pool_pending = true;
        rs::adopt_warm_cancel();
        rs::set_recipe_submit({});  // as workers_finish()
        t.pool.run([] { rs::texture_worker_pool().stop(); }, inline_joins);
      }
      if (t.pool_pending) {
        if (!teardown_ready(t.pool, blocking)) return;
        t.pool_pending = false;
        workers_finish();  // the held snapshot, published now that every job is done
      }
      t.step = TeardownStep::Encoders;
      continue;
    case TeardownStep::Encoders:
      // The gate closes before the test, so no request can start the pool behind it.
      if (!t.encoders_pending && g_stream.status == "open") siblings_close_begin();
      if (!t.encoders_pending && (g_stream.basis || siblings_started() || g_live.previews) && g_stream.status == "open") {
#if SCENEWIRE_DEV_PATHS
        t.callback_phase = "encode-wait";
#endif
        t.encoders_dropped = encoders_finish_begin();
        t.encoders_pending = true;
        t.pool.run([] { encoders_finish_wait(); }, inline_joins);
      }
      if (t.encoders_pending) {
        if (!teardown_ready(t.pool, blocking)) return;
        t.encoders_pending = false;
        encoders_finish_end(t.encoders_dropped);  // stream_finish_main's own call is then a no-op
      }
      t.step = TeardownStep::Finish;
      continue;
    case TeardownStep::Finish:
#if SCENEWIRE_DEV_PATHS
      t.callback_phase = "stream-finish";
#endif
      if (stream_finish_main(rs2::EndReason::Disarm) && g_stream.publisher != nullptr) {
        g_stream.status = "closing";
        t.sinks_pending = true;
        t.sinks.run([] { stream_sinks_end(rs2::EndReason::Disarm); }, inline_joins);
      }
      t.step = TeardownStep::Sinks;
      continue;
    case TeardownStep::Sinks:
      if (t.sinks_pending) {
#if SCENEWIRE_DEV_PATHS
        t.callback_phase = "sinks-wait";
#endif
        if (!teardown_ready(t.sinks, blocking)) return;
        t.sinks_pending = false;
        stream_finish_after_sinks(rs2::EndReason::Disarm);
      }
      disarm_evidence();
      t.evidence_done = true;
      t.step = TeardownStep::Linger;
      continue;
    case TeardownStep::Linger:
      if (t.carrier_pending) {
        if (!teardown_ready(t.carriers, blocking)) return;
        t.carrier_pending = false;
#if SCENEWIRE_DEV_PATHS
        t.callback_phase = "close-finish";
#endif
        live_close_finish();
      }
      if (g_live.hub != nullptr && !g_live.stopped) {
        if (!g_live.ending && !g_live.closing) {
          live_finish(rs2::EndReason::Disarm, false);  // a stream that ended by itself: the linger
        }
        if (!blocking) return;  // on_frame's live_linger advances it, then the carriers' join
        g_live.close_async = false;
        live_linger(true);
        continue;
      }
      t.step = TeardownStep::Release;
      continue;
    case TeardownStep::Release:
#if SCENEWIRE_DEV_PATHS
      t.callback_phase = "inflight-wait";
#endif
      if (!inflight_ready(blocking)) return;
#if SCENEWIRE_DEV_PATHS
      t.callback_phase = "release";
#endif
      arm_release();
      t.step = TeardownStep::Idle;
      api_disarm_post();
      return;
    }
  }
}

}  // namespace entry_impl

namespace {

void api_disarm_poll() {
  if (!g_api_teardown.active) return;
  api_teardown_advance(false);
}

// Shutdown/unload cannot leave a worker owning extension code or an engine Image.
void api_teardown_finish_blocking() {
  g_live.close_async = false;
  if (!g_api_teardown.active) return;
  api_teardown_advance(true);
}

void swap_cycle_phase(bool idle) {
  g_swap.idle_phase = idle;
  g_swap.phase_frame = g_state.frames_total;
#if SCENEWIRE_DEV_PATHS
  g_swap.phase_cpu_mark = g_perf.main_thread_clock.mark();
  g_swap.phase_callback_ns = 0;
  g_swap.phase_callbacks = 0;
#endif
}

void swap_cycle_armed() {
  g_swap.requested = false;
  swap_cycle_phase(false);
}

// End of every frame callback while GRC_SWAP_CYCLE runs (standby included).
void swap_cycle_frame([[maybe_unused]] uint64_t frame_start_ns) {
  if (g_state.frames_total == g_swap.phase_frame) {
#if SCENEWIRE_DEV_PATHS
    // The callback the phase began in (an arm, or a disarm's release) is not the phase's: its
    // CPU and callback windows open at its end.
    g_swap.phase_cpu_mark = g_perf.main_thread_clock.mark();
    g_swap.phase_callback_ns = 0;
    g_swap.phase_callbacks = 0;
#endif
    return;
  }
#if SCENEWIRE_DEV_PATHS
  g_swap.phase_callback_ns += monotonic_ns() - frame_start_ns;
  ++g_swap.phase_callbacks;
#endif
  if (g_swap.requested) return;
  const uint64_t in_phase = g_state.frames_total - g_swap.phase_frame;
  if (g_swap.idle_phase) {
    if (in_phase < g_swap.idle) return;
#if SCENEWIRE_DEV_PATHS
    swap_cycle_sample("idle");
#endif
    if (g_swap.done >= g_swap.cycles) {
      g_swap.on = false;  // every cycle ran; the capture stays in standby
      log_line("swap-cycle: " + std::to_string(g_swap.done) + " cycles done at frame " +
               std::to_string(g_state.frames_total));
      return;
    }
    if (g_swap.control) {
      swap_cycle_phase(false);
      return;
    }
    // Test driver only: a leg with no viewer after arm 1 can override that arm's hello wait.
    cap::Value::Object options;
    const char *hello_ms = grc::rs::env("GRC_SWAP_CYCLE_REARM_AWAIT_HELLO_MS");
    if (hello_ms != nullptr) options.emplace("GRC_LIVE_AWAIT_HELLO_MS", std::string(hello_ms));
    const cap::Value code = api_invoke("arm", options);
    if (std::get<std::int64_t>(code.data) == 0) {
      g_swap.requested = true;
    } else {
      log_line("swap-cycle: arm refused (" + g_api->last_refusal() + "); the cycle stops");
      g_swap.on = false;
    }
    return;
  }
  if (in_phase < g_swap.armed) return;
#if SCENEWIRE_DEV_PATHS
  swap_cycle_sample("armed");
#endif
  if (g_swap.control) {
    ++g_swap.done;
    swap_cycle_phase(true);
    return;
  }
  const cap::Value code =
      api_invoke("disarm", {{"reason", std::string("swap-cycle")}, {"linger_ms", std::int64_t(0)}});
  if (std::get<std::int64_t>(code.data) == 0) {
    g_swap.requested = true;
  } else {
    log_line("swap-cycle: disarm refused (" + g_api->last_refusal() + "); the cycle stops");
    g_swap.on = false;
  }
}

#if SCENEWIRE_DEV_PATHS
void api_callback_record(uint64_t start_ns) {
  if (g_api_teardown.first_frame == 0 ||
      (g_api_teardown.last_frame != 0 && g_state.frames_total > g_api_teardown.last_frame)) return;
  const uint64_t us = (monotonic_ns() - start_ns) / 1000;
  ++g_api_teardown.callbacks;
  g_api_teardown.max_callback_us = std::max(g_api_teardown.max_callback_us, us);
  g_api_teardown.top.push_back({g_state.frames_total, us, g_api_teardown.callback_phase});
  std::stable_sort(g_api_teardown.top.begin(), g_api_teardown.top.end(),
                   [](const auto &a, const auto &b) { return a.us > b.us; });
  if (g_api_teardown.top.size() > 8) g_api_teardown.top.resize(8);
}
#endif

}  // namespace

namespace entry_impl {

bool attachment_detach_free() {
  // No new thunk may touch attachment data, even if its vptr was fetched before restoration.
  hooks_attachment_close();
  grc::audio::cue_credential_clear();
  if (g_state.shadow.built() && !g_state.shadow.publish(ShadowVtable::Table::Lean)) return false;
  if (g_state.pump_connected) {
    rs::predraw_pump_disconnect();
    g_state.pump_connected = false;
  }
  while (!hooks_attachment_drained()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  api_teardown_finish_blocking();
  stream_finish(rs2::EndReason::Disarm);
  rs::adopt_materials_attachment_end();
  rs::adopt_census_detach();
  rs::canvas_texture_resolver_detach();
  rs::adopt_warm_cancel();
  rs::texture_worker_pool().stop();
  encoders_finish();
  rs::adopt_resources_end();  // also disconnect a failed arm's node-map signals
  resources_finish();
  hints_finish();
  g_live.close_async = false;
  live_linger(true);
  if (g_live.carriers != nullptr) g_live.carriers->stop();
  arm_release();
  for (auto &r : live::carrier_registry().close()) r.vtable.destroy(r.vtable.self);
  rs::registry_configure(true, rs::RegistryFault::None, rs::kRegistryDefaultCap, true);
  rs::registry_names_release();
  rs::hold_set_active(false);
  rs::canvas_texture_shim().configure(rs::CanvasTextureShimMode::Off, g_state.display_server);
  rs::particles_shim().configure(rs::ParticlesShimMode::Off);
  hooks_release_placeholder_drop();
  hooks_reset_texture_cache_notes();
  hooks_attachment_release();
#if SCENEWIRE_DEV_PATHS
  g_meta.host.set_log(nullptr);
  if (g_meta.log != nullptr) std::fclose(g_meta.log);
  g_meta.log = nullptr;
  g_meta = ItemMetaState();
  perf_finish();
#endif
  attachment_callbacks(false);
  return true;
}

}  // namespace entry_impl

namespace {

void api_presentation_point(std::uint64_t frame) {
  if (!g_presentation.pending || g_api->disarm_pending() ||
      g_api->phase() != cap::State::Armed) return;
  const PresentationRequest request = *g_presentation.pending;
  // A request can come from frame_pre_draw after Godot has flushed deferred layout work.
  // Wait for the next process iteration's capture callback in that case too.
  if (frame <= request.capture_frame ||
      (request.process_frame >= 0 && rs::root_process_frame() == request.process_frame)) return;
  g_presentation.pending.reset();

  const rs::RootInfo root = rs::root_query_run();
  if (!root.ok) {
    log_line("presentation: root query failed (" + root.failed_step + ")");
    g_stream.reason = "root-query-failed: " + root.failed_step;
    stream_finish(rs2::EndReason::Shutdown);
    return;
  }
  const RootSizePolicy policy = g_presentation.policy;
  const auto size = policy == RootSizePolicy::Presentation
      ? request.size : std::array<std::int32_t, 2>{root.logical_size[0], root.logical_size[1]};
  if (policy == RootSizePolicy::Presentation && root.content_scale_mode == 0 &&
      (size[0] != root.logical_size[0] || size[1] != root.logical_size[1])) {
    g_stream.reason = "root-size-invalid: presentation differs from logical size under disabled stretch";
    log_line("presentation: " + g_stream.reason);
    stream_finish(rs2::EndReason::Shutdown);
    return;
  }
  const rs2::HostSizeStatus host_status = rs::host_size_status(root, size.data());
  rs::mirror_set_root(root.viewport_rid, root.canvas_rid, root.canvas_xform);
  rs::mirror_set_degenerate_host_size(host_status != rs2::HostSizeStatus::Match);
  rebase_mirror_viewport(root);
  // Held captures and the hint budget's cached payload set belong to the old geometry.
  g_stream.holdback.clear();
  g_hints.set_in_state(rs::PayloadMap());
  g_presentation.size = size;
  g_api_arm.root_size = size_text(size.data());
  if (g_live.hub) {
    rs2::Session session = g_live.hub->session_template();
    g_api_arm.session_id = rs2::generate_id();
    session.session_id = g_api_arm.session_id;
    fill_capture_session_viewport(session, root, policy, size.data(), host_status);
    g_live.hub->set_session_template(std::move(session), frame);
  }
  g_api->presentation_changed(g_api_arm.root_size, g_api_arm.session_id);
}

void emit_hold([[maybe_unused]] bool final) {
  const auto gen = rs::registry_hold_generation();
  const auto stats = rs::registry_hold_stats();
#if SCENEWIRE_DEV_PATHS
  std::vector<rs::HoldRecord> records;
  rs::registry_hold_records(&records, rs::kHoldRecordCap);
  const auto omitted = stats.live.entries > records.size() ? stats.live.entries - records.size() : 0;
  rs::HoldRings rings;
  rs::registry_hold_rings(&rings);
  emit_load("hold.json", rs::hold_json(stats, records, omitted, final, g_state.frames_total,
                                    g_state.hold_state, g_state.hold_reason, g_state.hold_fault, rings));
#endif
  g_state.hold_written = true;
  g_state.hold_last_write = g_state.frames_total;
  g_state.hold_written_gen = gen;
  std::uint64_t skipped = 0, dropped = 0;
  for (const auto n : stats.skipped) skipped += n;
  for (const auto n : stats.dropped) dropped += n;
  log_line("hold: live=" + std::to_string(stats.live.entries) +
           " bytes=" + std::to_string(stats.live.bytes) +
           " taken=" + std::to_string(stats.taken.total) +
           " skipped=" + std::to_string(skipped) + " dropped=" + std::to_string(dropped));
}

void hold_frame() {
  if (rs::registry_hold_generation() == g_state.hold_written_gen ||
      (g_state.hold_written &&
       g_state.frames_total - g_state.hold_last_write < rs::kHoldEvidenceEveryFrames)) return;
  emit_hold(false);
}

void evict_frame() {
  const auto drained = rs::adopt_evict_drain(rs::kEvictDrainPerFrame, g_state.frames_total);
  if (drained.released == 0 || (g_state.evict_written &&
      g_state.frames_total - g_state.evict_last_write < rs::kEvictEvidenceEveryFrames)) return;
  auto &evict = rs::evict_stats();
  evict.queue = rs::evict_queue().counts();
#if SCENEWIRE_DEV_PATHS
  emit_load("evict.json", rs::evict_json(evict, false, g_state.frames_total, read_rss_bytes(),
                                       rs::anon_reading()));
#endif
  g_state.evict_written = true;
  g_state.evict_last_write = g_state.frames_total;
  log_line("evict: released=" + std::to_string(evict.released) +
           " bytes=" + std::to_string(evict.released_bytes) +
           " pending=" + std::to_string(evict.queue.pending) +
           " parked=" + std::to_string(evict.queue.parked) +
           " drain_us_max=" + std::to_string(evict.drain_us_max));
}

}  // namespace

namespace entry_impl {

namespace {
uint64_t frame_begin(bool before_draw) {
  audio::sample_frame();
  rs::collect_private_heap_when_due();
#if SCENEWIRE_DEV_PATHS
  const uint64_t frame_start_ns = monotonic_ns();
#else
  constexpr uint64_t frame_start_ns = 0;
#endif
  // P3-TM: the host's shader time follows every iteration from the first, armed or not.
  if (!rs::shader_clock_tick(before_draw) && !g_state.shader_clock_logged) {
    g_state.shader_clock_logged = true;
    log_line("shader-clock: unavailable (" + rs::shader_clock().unavailable + ")");
  }
#if SCENEWIRE_DEV_PATHS
  // frame_interval_us: measured only while armed, from one armed callback to the
  // next -- the unarmed/validate-mode callbacks before arming are not part of any measured arm
  // (the `unarmed` arm is "no extension at all", so this code does not even run for it).
  if (g_state.armed && g_state.evidence_ready) {
    if (g_perf.last_frame_ns != 0) {
      g_perf.frame_interval_us.add((frame_start_ns - g_perf.last_frame_ns) / 1000);
    }
    g_perf.last_frame_ns = frame_start_ns;
  }
#endif
  return frame_start_ns;
}

void frame_registry() {
  // LAR0: a registry timeline row for the calls this iteration carried (label frames_total, set
  // by the previous callback's hooks_set_frame), when any changed it. Off: one relaxed load.
  if (rs::registry_on()) {
#if SCENEWIRE_DEV_PATHS
    rs::registry_frame(g_state.frames_total);
#endif
    if (rs::hold_active()) hold_frame();
  }
  if (rs::evict_pending()) evict_frame();
}

void standby_frame(uint64_t frame_start_ns) {
  // a standby callback runs the shader clock, the registry's row
  // and the carriers' flush, plus a census slice until complete (then one relaxed load): no attempt, no
  // linger, no live or track work (no hub exists to feed a track receiver before an arm).
  rs::adopt_census_frame(g_stream.adopt_frame_budget_us);
  hooks_set_frame(g_state.frames_total + 1);
  live::gd_carriers_flush();
  api_flush();
  if (g_swap.on) swap_cycle_frame(frame_start_ns);
}

void frame_linger() {
#if SCENEWIRE_DEV_PATHS
  g_api_teardown.callback_phase = g_api_teardown.pool_pending ? "pool-wait" :
      g_api_teardown.carrier_pending ? "carrier-wait" : "linger";
#endif
  live_linger(false);  // after a disarm: the receivers' closes, then the server stop
}

void frame_drain() {
  if (g_state.armed && g_stream.gate8.adopt) {
    // the queues this iteration's hooked calls filled drain
    // now, dated this frame, before the transaction is formed: off-main references, then G8m's
    // material and shader references, then PM5's process-material keying.
    rs::adopt_frame_drain();
    if (rs::adopt_warm_poll()) {
#if SCENEWIRE_DEV_PATHS
      emit("warm.json", rs::adopt_warm_json(g_rearm.arm_index, g_state.frames_total));
#endif
      const auto warm = rs::adopt_warm_stats();
      log_line("warm: complete ms=" + std::to_string(*warm.arm_to_warm_complete_ms) +
               " cache_bytes=" + std::to_string(warm.warm_cache_bytes) +
               " completed=" + std::to_string(warm.completed) + " promoted=" + std::to_string(warm.promoted));
    }
  } else if (g_state.armed && rs::mirror_instance().has_pending_ppm()) {
    rs::adopt_particles_resolve();
  }
  if (g_state.armed && g_state.pump_connected) {
    // PM5 (GRC_PREDRAW_PUMP=1): before the snapshot, frame_pre_draw when the engine did not emit
    // it this iteration; the listeners' calls are stamped with this frame.
    if (rs::predraw_pump_frame()) {
      ++g_state.pump_fired;
    } else {
      ++g_state.pump_skipped;
    }
  }
  hooks_set_frame(g_state.frames_total + 1);
}

void frame_publish(uint64_t frame) {
  // Resolve the node route after adoption and the drain, before taking this snapshot.
  if (g_viewports.stream_live && g_stream.status == "open") {
    ++g_viewports.node_route_calls;
    // The node route and its re-resolution carry the published frame's stamp.
    hooks_set_log_frame(frame);
    g_viewports.node_route_bound += rs::resolve_unresolved_proxies(frame);
    hooks_set_log_frame(0);
  }
  api_presentation_point(frame);
  stream_publish(frame);
  if (g_stream.status == "closed" && g_api->phase() == cap::State::Armed) {
    g_api->stream_ended(g_stream.reason);
  }
  if (const uint64_t hold_from = live_hold_after_publish(frame)) {  // LF1: the window's apply
    const bool quit_window = live_hold_from(frame) == frame;  // a `q-q` window: the last frame
    live_hold_phase(frame, hold_from, false, quit_window ? frame : frame + 1);
  }
}

void frame_disarm() {
  if (g_state.armed) {
    if (g_state.disarm_after_frames >= 0 &&
        static_cast<int64_t>(g_state.frames_armed) >= g_state.disarm_after_frames) {
      if (!g_api->disarm_pending()) g_api->schedule_disarm({"frame", 1500});
      api_disarm_point("frame");
    }
  }
  if (g_api->disarm_pending()) api_disarm_point("api");
  api_disarm_poll();
}

void frame_flush(uint64_t frame_start_ns, [[maybe_unused]] bool armed_at_start) {
#if SCENEWIRE_DEV_PATHS
  if (armed_at_start && g_state.evidence_ready) {
    const uint64_t now_ns = monotonic_ns();
    g_perf.frame_callback_us.add((now_ns - frame_start_ns) / 1000);  // Q3d frame_callback_us
    perf_timeline_tick(now_ns);
  }
  api_callback_record(frame_start_ns);
#endif
  // CAR6 (rs_carrier_gd.h): the hub's calls to script carriers this iteration, delivered as
  // signals now, outside every hub call. One relaxed load when no RenderStreamCarrier registered.
  live::gd_carriers_flush();
  // TRK2 (rs_tracks_gd.h): the track hub's calls to RenderStreamTrack receivers, the same way. An
  // input receiver's parse_input_event() here is applied at the next iteration's flush, before
  // its process step. One relaxed load when no receiver was ever bound.
  live::gd_tracks_flush();
  api_flush();
  if (g_swap.on) swap_cycle_frame(frame_start_ns);
}

void frame_arm();
}  // namespace

void on_frame() {
  const auto frame_start_ns = frame_begin(false);
  ++g_state.frames_total;
  if (g_state.identity_pending) return;
  frame_registry();
  if (g_state.standby && !g_state.api_pending_arm) {
    standby_frame(frame_start_ns);
    return;
  }
  frame_linger();
  frame_drain();
  // A deferred arm saw none of the calls made before this callback.
  const bool armed_at_start = g_state.armed;
  frame_arm();
  if (armed_at_start) frame_publish(g_state.frames_total);
  if (g_state.armed) ++g_state.frames_armed;
  frame_disarm();
  frame_flush(frame_start_ns, armed_at_start);
}

namespace {
void frame_arm() {
  if (!g_state.decided) {
    attempt("frame");
  } else if (g_state.api_pending_arm) {
    api_arm_point();
  }
}

bool frame_limit_reached() {
  return g_state.disarm_after_frames >= 0 &&
         static_cast<int64_t>(g_state.frames_armed) >= g_state.disarm_after_frames;
}

// SceneTree's process_frame opens an iteration. Each outermost draw closes one, also a force_draw
// made before process_frame or beside the engine's own draw, so no drawn state is left out. While
// the host does not draw, the engine's sync closes one for the viewers (on_after_sync). Any other
// iteration without a draw is closed by the next process_frame, and publishes nothing.
void finish_iteration(bool publish) {
  g_state.draw_pending = false;
  ++g_state.frames_total;
  frame_registry();
  frame_drain();
  if (!g_state.armed) return;
  // The disarm waits for the next request point, so a further draw before it is over the limit.
  const bool full = frame_limit_reached();
  if (!publish || full) {
    live_drain(g_state.frames_total);
    if (full) return;
  } else {
#if SCENEWIRE_DEV_PATHS
    if (!g_stream.publish_before_draw)
#endif
      frame_publish(g_state.frames_total);
  }
  ++g_state.frames_armed;  // the next request point compares it with the disarm threshold
}
}  // namespace

void on_process_frame() {
  if (!g_frame_registered || std::this_thread::get_id() != g_api_main) return;
  if (g_state.draw_pending) finish_iteration(false);
  g_state.draw_pending = true;
  g_state.drew_before = g_state.drew;
  g_state.drew = false;
  const auto frame_start_ns = frame_begin(true);
  if (g_state.standby && !g_state.api_pending_arm) {
    standby_frame(frame_start_ns);
    return;
  }
  frame_linger();
  const bool armed_at_start = g_state.armed;
  frame_arm();
  frame_disarm();
  frame_flush(frame_start_ns, armed_at_start);
}

#if SCENEWIRE_DEV_PATHS
void on_before_draw() {
  // Leave the iteration open so frame_post_draw still observes the previous frame.
  if (!g_root_finalized && g_state.armed && g_stream.publish_before_draw && !frame_limit_reached())
    frame_publish(g_state.frames_total + 1);
}
#endif

void on_after_draw() {
  // The pump runs only because the host does not draw, so a draw that its handler forces does not
  // make it a drawing host: the finished iteration still goes out after sync.
  if (!rs::predraw_pump_emitting()) g_state.drew = true;
  if (!g_root_finalized) finish_iteration(true);
}

namespace {
bool in_physics_step() {
  static EngineLookup<GDExtensionMethodBindPtr> lookup;
  const auto bind =
      lookup.get([] { return method_bind("Engine", "is_in_physics_frame", 36873697LL); });
  bool inside = false;
  return bind && call_value_getter(bind, singleton_object("Engine"), &inside, sizeof(inside)) &&
         inside;
}
}  // namespace

// The state is complete here: the frame's processing and deferred calls are done, and the next
// physics step has not moved anything. Whether a draw follows is not known yet, so the iteration
// before decides. When drawing resumes, that iteration therefore publishes here and at its draw.
void on_after_sync() {
  if (g_state.drew || g_state.drew_before) return;  // a drawing host stops here
  if (g_root_finalized || !g_state.armed || !g_live.hub || g_live.stopped ||
      !g_live.hub->has_viewer()) {
    return;
  }
  // A script can call force_sync() anywhere. In a physics step it would show moved bodies with
  // the values the last frame computed for the old ones.
  if (in_physics_step()) return;
  finish_iteration(true);
}

void on_shutdown() {
  // The root is exiting or already gone. Block engine calls before releasing anything.
  g_root_finalized = true;
  g_identity_digest.shutdown();
  forget_engine_lookups();
  log_line("shutdown: root-finalized");
  audio::shutdown();
  g_api->shutdown([] {
    api_teardown_finish_blocking();
    stream_finish(rs2::EndReason::Shutdown);
    rs::adopt_warm_cancel();
    rs::texture_worker_pool().stop();  // G8kw: also when the stream never opened after the pool ran
    live_linger(true);  // a linger still running after a disarm ends here
    do_disarm("shutdown");
#if SCENEWIRE_DEV_PATHS
    emit_load("counters.json", hooks_counters_json(g_state.frames_total, g_state.frames_armed));
    emit_registry();
    if (rs::texture_cache().enabled()) {
      emit("texture-cache.json", hooks_texture_cache_json());  // G8kc
    }
    emit_canvas_texture_shim();
    emit_headless_texture_release();
#endif
    if (g_state.htr_mode == rs::TextureReleaseMode::Always) {
      auto &evict = rs::evict_stats();
      evict.queue = rs::evict_queue().counts();
#if SCENEWIRE_DEV_PATHS
      emit_load("evict.json", rs::evict_json(evict, true, g_state.frames_total, read_rss_bytes(),
                                           rs::anon_reading()));
#endif
      log_line("evict: released=" + std::to_string(evict.released) +
               " bytes=" + std::to_string(evict.released_bytes) +
               " pending=" + std::to_string(evict.queue.pending) +
               " parked=" + std::to_string(evict.queue.parked) +
               " drain_us_max=" + std::to_string(evict.drain_us_max));
    }
    if (g_state.hold_configured) emit_hold(true);
#if SCENEWIRE_DEV_PATHS
    emit_load("result.json", result_json());
#endif
    rearm_kept_release();
    log_line("shutdown: frames_total=" + std::to_string(g_state.frames_total) +
             " frames_armed=" + std::to_string(g_state.frames_armed) + " intercepted=" +
             std::to_string(hooks_total_calls()));
    return attachment_detach();
  });
}

void deinitialize(void * /*userdata*/, GDExtensionInitializationLevel level) {
  if (level != GDEXTENSION_INITIALIZATION_SCENE) {
    return;
  }
  if (g_iface.object_callbacks && !g_root_finalized) {
    void *loop = nullptr;
    if (!call_object_getter(method_bind("Engine", "get_main_loop", 1016888095LL),
                            singleton_object("Engine"), &loop) || !loop) {
      g_root_finalized = true;
      forget_engine_lookups();
    }
  }
  g_identity_digest.shutdown();
  g_identity_event.clear();
  audio::shutdown();
  g_api->shutdown([] {
    api_teardown_finish_blocking();
    // The shutdown callback normally gets here first; this is the backstop for an
    // unload that happens without it.
    stream_finish(rs2::EndReason::Shutdown);
    rs::adopt_warm_cancel();
    rs::texture_worker_pool().stop();  // G8kw: no worker (or engine Image) outlives the extension
    live_linger(true);
    do_disarm("deinitialize");
    rearm_kept_release();
    rs::registry_names_release();  // LS0: the parameter names' StringName keepalives go before the engine does
    rs::registry_holds_release();
    hooks_release_placeholder_drop();  // HTR
    // CAR6: a capture that never armed still owns its registrations; each gets its one destroy().
    for (live::RegisteredCarrier &r : live::carrier_registry().close()) {
      r.vtable.destroy(r.vtable.self);
    }
    return attachment_detach();
  });
  hooks_attachment_close();
  hooks_lean_close();
  if (g_state.shadow.built()) g_state.shadow.publish(ShadowVtable::Table::Engine);
  while (!hooks_attachment_drained()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  while (!hooks_lean_drained()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  rs::adopt_materials_attachment_end();
  rs::adopt_process_reset();
  rs::registry_configure(false, rs::RegistryFault::None);
#if SCENEWIRE_DEV_PATHS
  api_evidence();
#endif
  rs::adopt_set_callback_target(nullptr);
  if (g_iface.object_callbacks) {
    log_line("shutdown: suppressed_late_signals=" +
             std::to_string(cap::gd_capture_suppressed_signals()));
  }
  cap::gd_capture_unregister();
  live::gd_carrier_class_unregister();
  live::gd_track_class_unregister();
}

}  // namespace entry_impl

}  // namespace grc
