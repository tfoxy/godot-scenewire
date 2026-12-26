#include "rs_platform.h"
#include "rs_dev_paths.h"
#include "rs_texture_preview_producer.h"
#include "rs_detach_release.h"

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
#include "calib.h"
#include "calib_live.h"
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
#include "rs_payload_rest.h"
#include "rs_publish.h"
#include "rs_resource_log.h"
#include "rs_hints.h"
#include "rs_resource_store.h"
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

std::vector<std::string> comma_names(const std::string &text) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (!text.empty() && start <= text.size()) {
    std::size_t comma = text.find(',', start);
    if (comma == std::string::npos) {
      comma = text.size();
    }
    out.push_back(text.substr(start, comma - start));
    start = comma + 1;
  }
  return out;
}

}  // namespace

namespace entry_impl {

#if SCENEWIRE_DEV_PATHS
// --- the texture hook log (G2a) ----------------------------------------------

// Appends whatever the hooks logged since the last call to
// evidence/resources.jsonl. Main thread (frame callback, stream end).
//
// Always drains (take_lines()), even when the file is not open (GRC_HOOK_LOG=off, or it failed
// to open). Since HC1 the log formats no line while no file is open, so that drain is empty; it
// stays as the one place the buffer is emptied (counters.json and the mirror read from the hooks
// directly, not from this file, Q3d).
void resources_drain() {
  const std::string lines = rs::resource_log().take_lines();
  if (lines.empty() || g_stream.resources_file == nullptr) {
    return;
  }
  if (std::fwrite(lines.data(), 1, lines.size(), g_stream.resources_file) != lines.size() ||
      std::fflush(g_stream.resources_file) != 0) {
    log_line("resources: write failed: " + g_stream.resources_path);
  }
}
#endif

// Starts the log for a stream that just opened: GRC_RESOURCE_* were validated
// by the caller; the root viewport RID marks root-viewport filter calls.
void resources_start(uint64_t root_viewport_rid) {
#if SCENEWIRE_DEV_PATHS
  // GRC_HOOK_LOG=off (Q3d, G6r): the file is never opened, so resources.jsonl gets no per-call
  // lines; resources_drain() above still drains (and discards) the hooks' own buffer every
  // frame. The hooks themselves still run (payload copies, the mirror update, counters.json) --
  // only this file's content is skipped.
  if (g_state.evidence_ready && g_stream.hook_log_on) {
    g_stream.resources_path = path_join(g_state.evidence_dir, "resources.jsonl");
    g_stream.resources_file = grc::rs::open_file(g_stream.resources_path, "w");
    if (g_stream.resources_file == nullptr) {
      log_line("resources: cannot open " + g_stream.resources_path);
    }
  }
  // HC1: no open file means nobody reads the lines (resources_drain() discards them): the log
  // keeps its registries but formats nothing.
  rs::resource_log().start(monotonic_ns(), root_viewport_rid, g_stream.resources_file != nullptr);
#else
  // The resource registry and its admission lifetime are needed without a file writer.
  rs::resource_log().start(monotonic_ns(), root_viewport_rid, false);
#endif
}

// GRC_ITEM_META (the grant), GRC_ITEM_META_BUDGET_US (default 2000 per frame),
// GRC_ITEM_META_SABOTAGE (in-shared | skip-full | id-off-by-one: formation; before-ready:
// resolution) and the file sinks' request GRC_ITEM_META_FILE (fields, comma list),
// GRC_ITEM_META_FILE_GROUPS and GRC_ITEM_META_FILE_KEYS (names, comma lists). Read once, at arm.
void item_meta_configure() {
  if (g_meta.configured) {
    return;
  }
  g_meta.configured = true;
  std::string why;
#if SCENEWIRE_DEV_PATHS
  const std::string sabotage = env_string("GRC_ITEM_META_SABOTAGE");
#else
  const std::string sabotage;  // test-only sabotage, absent from release builds
#endif
  if (!rs::item_meta::parse_grant_env(env_string("GRC_ITEM_META"), &g_meta.grant, &why)) {
    g_meta.config_ok = false;
  } else if (!env_positive("GRC_ITEM_META_BUDGET_US", 2000, &g_meta.budget_us)) {
    g_meta.config_ok = false;
    why = "GRC_ITEM_META_BUDGET_US is not a positive number of microseconds";
  } else if (!env_non_negative("GRC_ITEM_META_SWEEP", 64, &g_meta.sweep)) {
    // Controls whose mouse_filter is re-read a frame.
    g_meta.config_ok = false;
    why = "GRC_ITEM_META_SWEEP is not a non-negative number of Controls";
#if SCENEWIRE_DEV_PATHS
  } else if (!sabotage.empty() && sabotage != "in-shared" && sabotage != "skip-full" &&
             sabotage != "id-off-by-one" && sabotage != "before-ready" &&
             sabotage != "restamp-skip" && sabotage != "raw-filter" &&
             sabotage != "instance-of-root" && sabotage != "leak-connections" &&
             sabotage != "v2-at-13" && sabotage != "no-reentry") {
    g_meta.config_ok = false;
    why = "GRC_ITEM_META_SABOTAGE \"" + sabotage +
          "\" is not in-shared, skip-full, id-off-by-one, before-ready, restamp-skip, raw-filter, "
          "instance-of-root, leak-connections, v2-at-13 or no-reentry";
#endif
  }
  rs::item_meta::Request file;
  file.fields = comma_names(env_string("GRC_ITEM_META_FILE"));
  file.groups = comma_names(env_string("GRC_ITEM_META_FILE_GROUPS"));
  file.meta_keys = comma_names(env_string("GRC_ITEM_META_FILE_KEYS"));
  if (g_meta.config_ok && !file.empty()) {
    const std::string problem = rs::item_meta::request_problem(file, true);
    if (!problem.empty()) {
      g_meta.config_ok = false;
      why = "GRC_ITEM_META_FILE: " + problem;
    } else {
      g_meta.file = rs::item_meta::grant_for(g_meta.grant, file);
    }
  }
  if (!g_meta.config_ok) {
    g_meta.config_error = why;
    g_meta.grant = 0;
    g_meta.file = rs::item_meta::Request();
    log_line("item_meta: refused (" + why + ")");
    return;
  }
  g_meta.sabotage = sabotage;
  rs::tag_set_no_reentry(sabotage == "no-reentry");
  g_meta.host.configure(g_meta.budget_us, sabotage == "before-ready");
  rs::item_meta::Host::V2Options v2;
  v2.sweep = g_meta.sweep;
  v2.restamp_skip = sabotage == "restamp-skip";
  v2.raw_filter = sabotage == "raw-filter";
  v2.instance_of_root = sabotage == "instance-of-root";
  v2.leak_connections = sabotage == "leak-connections";
  g_meta.host.configure_v2(v2);
#if SCENEWIRE_DEV_PATHS
  const std::string log_path = env_string("GRC_ITEM_META_LOG");
  if (g_meta.grant != 0 && !log_path.empty()) {
    std::FILE *log = grc::rs::open_file(log_path, "w");
    g_meta.log = log;
    if (log == nullptr) {
      log_line("item_meta: cannot open GRC_ITEM_META_LOG " + log_path);
    }
    g_meta.host.set_log(log);
  }
#endif
  if (g_meta.grant != 0) {
    log_line("item_meta: grant " + rs::item_meta::grant_env_string(g_meta.grant) +
             " budget_us " + std::to_string(g_meta.budget_us) +
             ((g_meta.grant & rs::item_meta::kMouseFilter) != 0
                  ? " sweep " + std::to_string(g_meta.sweep)
                  : std::string()) +
             (g_meta.file.empty() ? std::string()
                                  : " file " + rs::item_meta::grant_json(g_meta.file)) +
             (sabotage.empty() ? std::string() : " (sabotage " + sabotage + ")"));
  }
}

// --- render-stream.md "Resource hint and unhint records" ------------------------------------------------------
//
// One pass per armed frame callback, on the main thread, before the frame's snapshot is sent:
// the sources (a create's payload now at rest, a warm body now at rest) join the table; entries
// whose texture was freed or changed leave it; the budget walk runs over the last published
// state; the file sinks' records are queued behind their next transaction (their payloads stored
// now); and the hinted bodies are pinned for HTTP before the hub's connections get theirs.

void hints_start() {
  const bool inline_only = g_stream.policy.inline_max_bytes >= g_stream.policy.max_payload_bytes;
  const bool integrator = g_hints.mode == rs::ResourceHintMode::Integrator;
  g_hints.on = !inline_only && (g_hints.mode == rs::ResourceHintMode::On ||
                               (integrator && !g_hints.paths.index.empty()));
  g_hints.inline_max = g_stream.policy.inline_max_bytes;
  g_hints.table.configure(g_hints.budget);
  rs::mirror_instance().set_hint_watch(g_hints.on);
  if (!g_hints.on) {
    return;
  }
#if SCENEWIRE_DEV_PATHS
  if (g_state.evidence_ready) {
    const std::string path = path_join(g_state.evidence_dir, "hints.jsonl");
    g_hints.log = grc::rs::open_file(path, "w");
    if (g_hints.log == nullptr) {
      log_line("hints: cannot open " + path);
    }
  }
#endif
  log_line(std::string(integrator ? "hints: integrator budget=" : "hints: on budget=") +
           std::to_string(g_hints.budget) +
           (g_hints.sabotage == rs::hints::Sabotage::None
                ? std::string()
                : std::string(" (sabotage ") + rs::hints::sabotage_name(g_hints.sabotage) + ")"));
}

}  // namespace entry_impl

namespace {

#if SCENEWIRE_DEV_PATHS
// One evidence line: {"frame","sink","op","hash"[,"cause","priority"]}; `sink` is "file" or
// "live:<connection>".
void hints_log(uint64_t frame, const std::string &sink, bool unhint, const std::string &hash,
               rs2::HintCause cause, uint64_t priority) {
  if (g_hints.log == nullptr) {
    return;
  }
  std::string line = "{\"frame\":" + std::to_string(frame) + ",\"sink\":\"" + sink +
                     "\",\"op\":\"" + (unhint ? "unhint" : "hint") + "\",\"hash\":\"" + hash +
                     "\"";
  if (!unhint) {
    line += std::string(",\"cause\":\"") + rs2::to_wire(cause) +
            "\",\"priority\":" + std::to_string(priority);
  }
  line += "}\n";
  std::fwrite(line.data(), 1, line.size(), g_hints.log);
  // A gate probe tails the file while the host runs (a GET for every hint as it goes out).
  std::fflush(g_hints.log);
}

void hints_drain_live() {
  if (g_live.hub == nullptr) {
    return;
  }
  for (const rs2::Hub::HintEvent &e : g_live.hub->take_hint_events()) {
    hints_log(e.frame, "live:" + std::to_string(e.connection), e.unhint, e.hash, e.cause,
              e.priority);
  }
}
#endif

bool hints_registry_path(uint64_t rid, rs::RegistryTextureRecord *record) {
  return rs::registry_on() && rs::registry_texture(rid, record) && record->path != nullptr;
}

// The registry path of `rid` while the texture is pristine, or none.
bool hints_path(uint64_t rid, std::string *out) {
  rs::RegistryTextureRecord record;
  if (!hints_registry_path(rid, &record) ||
      !rs::hints::keep_path(record.edited, g_hints.sabotage)) {
    return false;
  }
  *out = rs::decode_string(record.path.get());
  return !out->empty();
}

// Whether the table took the hint.
bool hints_add(const rs2::TextureEntry &entry, uint64_t rid, rs2::HintCause cause,
               rs::PayloadPtr body, std::vector<std::pair<std::string, rs::PayloadPtr>> bodies,
               const rs::GeneratedHold &hold, std::uint64_t version, const rs::hints::SourceCandidate *integrator = nullptr) {
  if (!entry.has_hash || !entry.has_format || entry.payload_bytes <= g_hints.inline_max) {
    ++g_hints.skipped_inline;  // inline payloads are never hinted
    return false;
  }
  rs::hints::Source source;
  source.hint.hash = entry.hash;
  source.hint.format = entry.format;
  source.hint.has_source_format = entry.has_source_format;
  source.hint.source_format = entry.source_format;
  source.hint.width = entry.width;
  source.hint.height = entry.height;
  source.hint.mipmaps = entry.mipmaps;
  source.hint.payload_bytes = entry.payload_bytes;
  source.hint.variants = entry.variants;
  if (integrator != nullptr) {
    source.hint.has_path = true;
    source.hint.path = integrator->path;
    source.origin = integrator->origin;
  } else {
    source.hint.has_path = hints_path(rid, &source.hint.path);
    source.origin = cause;
  }
  source.hint.cause = cause;
  source.rid = rid;
  source.body = std::move(body);
  source.variant_bodies = std::move(bodies);
  source.hold = hold;
  source.version = version;
  if (!g_hints.table.add(std::move(source), g_hints.sabotage)) {
    return false;
  }
  ++g_hints.added;
  return true;
}

// The file sinks' records for this frame, queued behind their next transaction, and every newly
// hinted payload (and variant payload) written to the store now.
void hints_file(uint64_t frame) {
  if (g_stream.publisher == nullptr || g_stream.store == nullptr) {
    return;
  }
  rs::hints::Diff d;
  rs::hints::diff(g_hints.table, &g_hints.file_sent, frame, g_hints.sabotage,
                  rs::hints::kPerFrame, &d);
  if (d.records.empty()) {
    return;
  }
#if SCENEWIRE_DEV_PATHS
  // Counted and logged as the files get them: a publication drops and adds records of its own.
  g_stream.publisher->set_hint_events(
      [](uint64_t at, const std::string &hash, const rs2::ResourceHint *hint) {
        ++(hint != nullptr ? g_hints.file_hints : g_hints.file_unhints);
        hints_log(at, "file", hint == nullptr, hash,
                  hint != nullptr ? hint->cause : rs2::HintCause::Create,
                  hint != nullptr ? hint->priority : 0);
      });
#endif
  g_stream.publisher->add_hint_records(std::move(d), frame,
      [](rs::ResourceStore::Put put, const std::string &error) {
        if (put == rs::ResourceStore::Put::Stored) {
          ++g_hints.store_writes;
        } else if (put == rs::ResourceStore::Put::Failed) {
          ++g_hints.store_failures;
          log_line("hints: store write failed: " + error);
        }
      });
}

void hints_add_warm(rs::WarmHint &warm, rs2::HintCause cause,
                    const rs::hints::SourceCandidate *integrator = nullptr) {
  std::vector<std::pair<std::string, rs::PayloadPtr>> bodies;
  const rs2::TextureEntry entry = rs::Mirror::ok_image_entry(warm.copy, &bodies);
  const rs::GeneratedHold hold = rs::mirror_instance().hint_hold(warm.copy);
  if (hints_add(entry, warm.rid, cause, warm.body, std::move(bodies), hold, 0, integrator) && hold) {
    rs::mirror_instance().add_warm_image(warm.copy, std::move(warm.body));
  }
}

void hints_add_integrator(std::vector<rs::Mirror::HintSource> &created,
                          std::vector<rs::WarmHint> &warm) {
  std::vector<rs::hints::SourceCandidate> candidates;
  candidates.reserve(created.size() + warm.size());
  const auto add_candidate = [&candidates](uint64_t rid, rs2::HintCause origin) {
    rs::RegistryTextureRecord record;
    rs::hints::SourceCandidate source{rid, {}, false, origin};
    if (hints_registry_path(rid, &record)) {
      source.path = rs::decode_string(record.path.get());
      source.edited = record.edited;
    }
    candidates.push_back(std::move(source));
  };
  for (const auto &s : created) add_candidate(s.rid, rs2::HintCause::Create);
  for (const auto &s : warm) add_candidate(s.rid, rs2::HintCause::Warm);
  // The table keeps its next priority across frames, even if a later frame brings a path
  // earlier in the list. Only sources ready in this frame are ordered by the list.
  for (const auto &selected : rs::hints::select_sources(g_hints.mode, g_hints.paths, candidates,
                                                       g_hints.integrator_seen)) {
    ++g_hints.sources_integrator;
    const auto &candidate = candidates[selected.source_index];
    if (candidate.origin == rs2::HintCause::Create) {
      auto &s = created[selected.source_index];
      hints_add(s.entry, candidate.rid, selected.cause, std::move(s.body),
                std::move(s.variant_bodies), s.hold, s.entry.version, &candidate);
    } else {
      hints_add_warm(warm[selected.source_index - created.size()], selected.cause, &candidate);
    }
  }
}

}  // namespace

namespace entry_impl {

void hints_frame(uint64_t frame) {
  if (!g_hints.on) {
    return;
  }
#if SCENEWIRE_DEV_PATHS
  hints_drain_live();  // the previous callback's live hints, dated with their own frame
#endif
  // Sources: a create's payload at rest, a warm body at rest (zero copies, decodes or hashes).
  {
    const bool integrator = g_hints.mode == rs::ResourceHintMode::Integrator;
    std::vector<rs::Mirror::HintSource> created;
    rs::mirror_instance().poll_hint_sources(&created);
    if (!integrator) {
      for (auto &s : created) {
        ++g_hints.sources_create;
        hints_add(s.entry, s.rid, rs2::HintCause::Create, std::move(s.body),
                  std::move(s.variant_bodies), s.hold, s.entry.version);
      }
    }
    std::vector<rs::WarmHint> warm;
    if (rs::adopt_resources_active()) {
      rs::adopt_warm_hint_sources(&g_hints.warm_cursor, &warm);
      // Warm order: RIDs grow with creation, so the oldest texture is hinted first.
      std::sort(warm.begin(), warm.end(),
                [](const rs::WarmHint &a, const rs::WarmHint &b) { return a.rid < b.rid; });
    }
    if (integrator) {
      hints_add_integrator(created, warm);
    } else {
      for (auto &w : warm) {
        ++g_hints.sources_warm;
        hints_add_warm(w, rs2::HintCause::Warm);
      }
    }
  }
  // Leavers: a freed texture, or one whose content changed (its old hash is unhinted).
  {
    std::vector<std::pair<std::string, bool>> gone;  // (hash, freed)
    std::string now;
    for (const rs::hints::Entry *entry : g_hints.table.live()) {
      if (entry->rid == 0) {
        continue;  // hint-unknown-hash's entry stays for the session
      }
      const int state = rs::mirror_instance().texture_hash(entry->rid, &now);
      if (state == 1) {
        if (now != entry->hint.hash) {
          gone.emplace_back(entry->hint.hash, false);
        }
      } else if (state == 2) {
        gone.emplace_back(entry->hint.hash, false);
      } else if (entry->origin == rs2::HintCause::Create || !rs::adopt_warm_alive(entry->rid)) {
        gone.emplace_back(entry->hint.hash, entry->origin == rs2::HintCause::Create ||
                                                !rs::registry_lookup(entry->rid, nullptr));
      }
    }
    for (const auto &g : gone) {
      if (g_hints.table.remove(g.first)) {
        rs::mirror_instance().forget_warm_image(g.first);
        ++(g.second ? g_hints.removed_freed : g_hints.removed_changed);
      }
    }
  }
  // Held hints whose texture settled an ASTC variant, with it or for good without it, and hints whose
  // texture now has a new version of the same content.
  for (const rs::hints::Entry *entry : g_hints.table.live()) {
    rs::Mirror::HintSource now;
    if (rs::mirror_instance().hint_moved(entry->rid, entry->hint.hash, entry->version, entry->hold, &now)) {
      g_hints.table.refresh(entry->hint.hash, now.entry.version, now.hold, std::move(now.entry.variants),
                            std::move(now.variant_bodies));
    }
  }
  g_hints.budget_drops += g_hints.refresh.walk(
      &g_hints.table, [](const std::string &hash) { return g_hints.in_state.count(hash) != 0; },
      g_hints.in_state_revision, rs::sibling_held_bytes, rs::sibling_generation());
  g_hints.table_peak = std::max<uint64_t>(g_hints.table_peak, g_hints.table.size());
  g_hints.admitted_bytes_max = std::max(g_hints.admitted_bytes_max, g_hints.table.admitted_bytes());
  hints_file(frame);
  // Pins: every hinted body is servable before the hub sends this callback's hints, and stays so
  // until its unhint went out on every connection that hinted it.
  std::vector<const rs::hints::Sent *> sinks;
  if (g_live.hub != nullptr && g_live.served != nullptr && !g_live.stopped) {
    g_live.hub->set_hints(&g_hints.table, g_hints.sabotage);
    g_live.hub->hint_sinks(&sinks);
    std::map<std::string, rs::PayloadPtr> pins;
    // Pins exist only while a /15 viewer is open. Handing over the pins `served` already has would
    // change nothing: it queues siblings for new hashes only.
    if (g_hints.refresh.pins(g_hints.table, sinks, g_live.served.get(), &pins)) {
      g_hints.pinned_max = std::max<uint64_t>(g_hints.pinned_max, pins.size());
      g_live.served->set_hinted(std::move(pins));
    }
  }
  sinks.push_back(&g_hints.file_sent);
  g_hints.table.collect([&sinks](const std::string &hash) {
    for (const rs::hints::Sent *sink : sinks) {
      if (sink->contains(hash)) {
        return true;
      }
    }
    return false;
  });
}

}  // namespace entry_impl

namespace {

// The stream's end: nothing more is hinted, and nothing stays pinned for a hint (no unhint
// records are needed at the end of a stream).
void hints_report_integrator_missing() {
  if (g_hints.mode != rs::ResourceHintMode::Integrator || g_hints.integrator_reported) return;
  g_hints.integrator_reported = true;
  auto &missing = g_hints.integrator_missing;
  missing.resize(g_hints.paths.index.size());
  for (const auto &[path, index] : g_hints.paths.index) {
    if (!g_hints.integrator_seen[index]) missing[index] = path;
  }
  missing.erase(std::remove(missing.begin(), missing.end(), std::string()), missing.end());
  JsonWriter json;
  json.array_begin();
  for (const auto &path : missing) json.string(path);
  json.array_end();
  std::string list = json.take();
  list.erase(std::remove(list.begin(), list.end(), '\n'), list.end());
  log_line("hints: integrator_missing=" + list);
}

}  // namespace

namespace entry_impl {

void hints_finish() {
  hints_report_integrator_missing();
  if (!g_hints.on) {
    return;
  }
#if SCENEWIRE_DEV_PATHS
  hints_drain_live();
#endif
  g_hints.table.clear();
  g_hints.table.collect([](const std::string &) { return false; });
  if (g_live.hub != nullptr) {
    g_live.hub->set_hints(nullptr, rs::hints::Sabotage::None);
  }
  if (g_live.served != nullptr) {
    g_live.served->set_hinted({});
  }
  rs::mirror_instance().set_hint_watch(false);
  g_hints.warm_cursor = rs::WarmHintCursor();
  g_hints.set_in_state(rs::PayloadMap());
  g_hints.refresh = rs::hints::Refresh();  // the pins above were dropped behind its back
#if SCENEWIRE_DEV_PATHS
  if (g_hints.log != nullptr) {
    std::fclose(g_hints.log);
    g_hints.log = nullptr;
  }
#endif
}

}  // namespace entry_impl

}  // namespace grc
