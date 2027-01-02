#include "rs_live.h"
#include "rs_resource_store.h"

#if SCENEWIRE_DEV_PATHS
#include "rs_latency_probe.h"
#endif

#include "rs_platform.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#include "report.h"
#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_publish.h"
#include "rs_records.h"
#include "rs_rigid3d.h"
#include "rs_ws.h"
#include "rs_payload_rest.h"
#include "rs_live_internal.h"

namespace grc {
namespace rs2 {

void Hub::set_rigid3d_generation(std::uint64_t generation) {
  sync();
  rigid3d_generation_ = generation;
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (!c.rigid3d) continue;
    c.stale.reset();
    c.stale_held.reset();
  }
}

bool Hub::eligible_world(const Conn &c, const rs::Captured &snapshot) const {
  const auto &world = snapshot.rigid3d;
  if (!world || world->version != c.rigid3d || world->generation != rigid3d_generation_ ||
      snapshot.state.frame < c.hello_frame || !snapshot.state.failures.empty()) return false;
  // A world that names its bodies was checked against one payload limit, which must be the session's.
  const Session &session = c.state == State::AwaitHello ? template_ : c.session;
  return world->version == 1 || world->max_payload_bytes == session.resources.max_payload_bytes;
}

void Hub::begin_presentation_change() {
  sync();
  presentation_changing_ = true;
}

void Hub::set_session_template(Session session, std::uint64_t frame) {
  sync();
  frame_ = frame;
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    // AwaitHello has not received a session, even if its hello has already been accepted.
    if (c.state == State::Streaming) host_close(c, 4000, "presentation");
  }
  template_ = std::move(session);
  presentation_changing_ = false;
}

void Hub::sync() {
  if (former_ == nullptr) {
    return;
  }
  std::vector<std::unique_ptr<Job>> done = former_->take();
  if (done.empty()) {
    return;
  }
  for (auto &job : done) {
    complete(*job);
  }
  done.clear();  // the memo's snapshots and the jobs' inputs are released here, on this thread
  forming_.clear();
#if SCENEWIRE_DEV_PATHS
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.log != nullptr) {
      std::fflush(c.log);
    }
  }
#endif
}

#if SCENEWIRE_DEV_PATHS
void Hub::log_frame(Conn &c, std::uint64_t frame, std::uint64_t now_ns, bool credit_before,
                    const std::string &sent_json) {
  const std::uint64_t queued = sample_queued_bytes(c);
  Line line;
  line.num("frame", frame)
      .num("t_us", now_ns / 1000)
      .str("state", c.state == State::AwaitHello ? "await-hello"
                    : c.state == State::Streaming ? "streaming"
                                                  : "closed")
      .boolean("credit", credit_before);
  if (!c.window.empty()) {
    line.num("in_flight", c.window.back());
  } else {
    line.null("in_flight");
  }
  if (c.window_slots > 1) {
    // G7q: every seq holding a slot, oldest first (window >= 2 connections only).
    std::string list;
    for (const std::uint64_t seq : c.window) {
      list += (list.empty() ? "" : ",") + std::to_string(seq);
    }
    line.raw("in_flight_seqs", "[" + list + "]");
  }
  line.boolean("pending", c.pending);
  if (c.pending) {
    line.num("pending_since", c.pending_since_frame);
  } else {
    line.null("pending_since");
  }
  line.num("coalesced", c.s.coalesced)
      .num("queued_bytes", queued)
      .raw("sent", sent_json);
  log_line(c, line.take());
}
#endif

namespace {
// render-stream.md "Session record": what a session of rigid3d version 1 or 3 requires of the
// host's window.
bool rigid3d_window(const Session &s) {
  const std::array<std::int32_t, 2> size{640, 360};
  const ViewportInfo &v = s.viewport;
  return v.logical_size == size && v.presentation_size == size && v.host_window_size == size &&
         v.stretch.mode == StretchMode::Disabled && s.content_scale_factor == 1.0f &&
         s.host_visible_rect == Rect4{0, 0, 640, 360} && s.root_canvas_xform == kIdentityXform &&
         s.host_final_xform == kIdentityXform && s.clear_color == Color4{0, 0, 0, 1};
}
}  // namespace

void Hub::on_frame(std::uint64_t frame, std::uint64_t now_ns, const rs::Captured *snapshot,
                   std::uint64_t epoch, std::uint64_t snapshot_ns) {
  on_frame_shared(frame, now_ns,
                  snapshot == nullptr ? nullptr : std::make_shared<const rs::Captured>(*snapshot),
                  epoch, snapshot_ns);
}

void Hub::on_frame_shared(std::uint64_t frame, std::uint64_t now_ns,
                          std::shared_ptr<const rs::Captured> snapshot, std::uint64_t epoch,
                          std::uint64_t snapshot_ns) {
  if (finished_) {
    return;
  }
  sync();  // HC5: the previous callback's jobs, completed before anything here reads a connection
  frame_ = frame;
  backlog_sent_frames_ = 0;
  if (presentation_changing_) return;
  // Built for the first connection that needs it, then shared, so those connections also share bases
  // and formed transactions.
  std::shared_ptr<const rs::Captured> plain[2];
  const auto view_for = [&](const Conn &c, bool flipbook) -> const std::shared_ptr<const rs::Captured> & {
    const auto &source = flipbook ? snapshot->flipbook_view : snapshot;
    if (source == nullptr || c.astc || !c.hello_received || !astc_host()) return source;
    auto &view = plain[flipbook];
    if (view == nullptr) {
      auto &projector = passthrough_views_[flipbook];
      if (projector == nullptr) projector = std::make_unique<rs::PassthroughView>();
      view = projector->project(source);
    }
    return view;
  };
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.state == State::Closed) {
      continue;
    }
    if (c.echo != nullptr) {
      expire_input_echo(c, now_ns);
      if (!c.echo->ready_sent) {
        // render-stream.md "Input echo": one ready record per activated run, consuming no
        // credit, ahead of anything else this callback sends the connection.
        Job &job = batch_job(c);
        if (!job.has_tx) {
          job.frame = frame;
          job.now_ns = now_ns;
          job.max_message_bytes = c.s.max_message_bytes;
        }
        job.echo_ready = std::make_shared<const std::vector<std::uint8_t>>(
            encode_input_echo_ready(c.s.stream_id, c.echo->run));
        c.echo->ready_sent = true;
      }
    }
    if (c.rigid3d) {
      if (transport_->host_closing(c.id)) continue;
      if (c.state == State::AwaitHello && c.rigid3d != 4 && !rigid3d_window(template_)) {
        protocol_error(c, "rigid3d requires a plain 640x360 window and opaque black clear", frame,
                       now_ns);
        continue;
      }
      // Versions 3 and 4 send every body out of band. With an inline threshold above 0 the session
      // would carry resource records, which its receiver refuses.
      if (c.state == State::AwaitHello && c.rigid3d >= 3 &&
          (template_.resources.fetch != Fetch::Http || template_.resources.auth != Auth::Bearer ||
           template_.resources.inline_max_bytes != 0)) {
        protocol_error(c, "rigid3d " + std::to_string(c.rigid3d) +
                              " requires HTTP resources, bearer auth and no inline payloads",
                       frame, now_ns);
        continue;
      }
      // A null snapshot still participates in credit and coalescing. A
      // held value must belong to this registration and this connection.
      if (!rigid3d_generation_ || (snapshot && !eligible_world(c, *snapshot))) continue;
    }
    // A held snapshot may predate this viewer's grant. Wait for its original capture
    // timestamp before sending either a granted session or any associated transaction.
    if (snapshot != nullptr &&
        ((c.client_tweens && snapshot->tweens == nullptr) ||
         (c.flipbook_grant_epoch && (!snapshot->flipbook_time_us ||
                                    snapshot->flipbook_grant_epoch < c.flipbook_grant_epoch)))) {
      continue;
    }
    // Likewise a snapshot taken before this viewer's demand: its entries do not say which decoded
    // bodies the viewer must not fetch.
    if (snapshot != nullptr && c.astc && !snapshot->generated_demand.covers(c.basis_demand)) {
      continue;
    }
    const bool flipbook = c.flipbook_grant_epoch && snapshot && snapshot->flipbook_view;
    // No state and no hint, which a callback without a snapshot can send too.
    if (c.whole_bodies && c.hello_received && whole_bodies_ready_ && !whole_bodies_ready_()) {
      continue;
    }
    const auto &target = view_for(c, flipbook);
    c.period_ns = c.next_period(now_ns);
    c.callback_seen = true;
    c.callback_ns = now_ns;
    if (c.state == State::Streaming && c.window_slots > 2) {
      c.credit = c.has_credit();
    }
#if SCENEWIRE_DEV_PATHS
    const bool credit_before = c.credit;
#endif
    if (c.state == State::AwaitHello) {
      if (c.hello_received) {
        if (snapshot == nullptr) {
          continue;  // the caller did not provide one; try at the next callback
        }
        c.session = template_;
        c.session.client_tweens = c.client_tweens;
        c.session.input_echo = c.input_echo;
        c.session.rigid3d = c.rigid3d;
        c.session.loading_previews = c.loading_previews;
        c.session.client_flipbooks = c.flipbook_grant_epoch != 0;
        c.session.version = c.version;
        if (astc_host() && !c.astc) {
          c.session.resources.texture_delivery = {"passthrough", false, ""};
        }
        c.session.publication.credit_window = static_cast<std::int32_t>(c.s.credit_window);
        c.session.stream.stream_id = c.s.stream_id;
        c.session.stream.has_connection = true;
        c.session.stream.connection = c.s.connection;
        c.session.stream.transport = Transport::Websocket;
        c.session.stream.encoding = Encoding::Patch;
        // a live connection declares
        // GRC_PUBLISH_FPS; uncapped is every-frame/null, as every file sink.
        if (config_.publish_period_ns == 0) {
          c.session.publication.mode = PublicationMode::EveryFrame;
          c.session.publication.has_target_fps = false;
          c.session.publication.target_fps = 0;
        } else {
          c.session.publication.mode = PublicationMode::Rate;
          c.session.publication.has_target_fps = true;
          c.session.publication.target_fps = static_cast<std::int32_t>(config_.publish_target_fps);
        }
        const std::uint64_t t0 = monotonic_ns();
        const std::vector<std::uint8_t> session_bytes = encode_session(c.session);
        const std::uint64_t t1 = monotonic_ns();
        std::vector<std::uint8_t> message = magic(c.session.version);
        message.insert(message.end(), session_bytes.begin(), session_bytes.end());
        if (message.size() > c.s.max_message_bytes) {
          const std::string detail = "the session message is " + std::to_string(message.size()) +
                                     " bytes, the cap is " +
                                     std::to_string(c.s.max_message_bytes);
          transport_->send_text(c.id, encode_error("message-too-large", detail));
          c.s.error_sent = "message-too-large";
          host_close(c, 1009, "message-too-large");
          continue;
        }
        // HC5: the session message is the first thing the connection's first job sends (coded
        // too, W11t), ahead of seq 1's records.
        c.form->coding = c.coding;
        batch_job(c).session = std::make_shared<const std::vector<std::uint8_t>>(std::move(message));
        c.stats.bytes_total += c.job->session->size();  // the magic counts
        c.stats.max_record_bytes =
            std::max<std::uint64_t>(c.stats.max_record_bytes, session_bytes.size());
        c.stats.encode_ns_total = saturating_add(c.stats.encode_ns_total, t1 - t0);
        c.state = State::Streaming;
        if (config_.keep_carried) {
          // W11b sabotage keep-carried: /10's lifelong set on a /11 connection.
          InlinePolicy policy;
          policy.inline_max_bytes = template_.resources.inline_max_bytes;
          c.keep_carried = std::make_unique<RecordPlanner>(c.version, policy, true);
        }
        ++c.s.frames_offered;
        send_transaction(c, target, frame, now_ns, epoch, snapshot_ns, true, now_ns);
        // G6r: this very first send starts the connection's rate schedule (its tick 0); it is
        // never itself rate-gated (there is nothing to compare "due" against until now).
        advance_schedule(c, now_ns);
      } else if (now_ns > c.opened_ns &&
                 (now_ns - c.opened_ns) / 1000000 > config_.hello_timeout_ms) {
        const std::string detail =
            "no hello within " + std::to_string(config_.hello_timeout_ms) + " ms";
        transport_->send_text(c.id, encode_error("hello-timeout", detail));
        c.s.error_sent = "hello-timeout";
#if SCENEWIRE_DEV_PATHS
        log_line(c, Line()
                        .num("frame", frame)
                        .num("t_us", now_ns / 1000)
                        .str("event", "error")
                        .str("reason", "hello-timeout")
                        .str("detail", detail)
                        .take());
#endif
        host_close(c, 1002, "hello-timeout");
        continue;
      }
    } else if (c.state == State::Streaming) {
      ++c.s.frames_offered;
      const bool ignore_credit =
          !c.rigid3d && config_.ignore_credit_frame != 0 && frame >= config_.ignore_credit_frame;
      const bool rate_limited = config_.publish_period_ns != 0;
      // window-overrun: past w_eff, still rate-limited (unlike ignore-credit).
      const bool overrun =
          !c.rigid3d && config_.window_overrun_frame != 0 && frame >= config_.window_overrun_frame;
      // G6r Q3c: ignore-credit's whole point is a send at every callback, credit or not, so it
      // bypasses pacing too, not only credit. With no explicit period,
      // tick_due() is always true and the rate counters below stay 0.
      const bool due = ignore_credit || tick_due(c, now_ns);
      // Remember a due publication blocked with new content until the next window change.
      if (c.window_slots > 2 && !c.credit && due && epoch != c.epoch_sent) {
        c.credit_limited = true;
      }
      if (c.credit && c.stale != nullptr) {
        // stale-coalesce: the first missed target goes out instead of the newest state.
        if (due) {
          if (rate_limited) {
            ++c.s.ticks_due;
          }
          const std::shared_ptr<const rs::Captured> stale = std::move(c.stale);
          const std::uint64_t stale_capture_ns = c.stale_ns;
          c.stale.reset();
          const std::uint64_t sent_before = c.s.sent;
          send_transaction(c, stale, frame, now_ns, epoch, snapshot_ns, false, stale_capture_ns,
                           c.stale_frame);
          advance_schedule(c, now_ns);
          if (rate_limited && c.s.sent > sent_before) {
            ++c.s.ticks_sent;
          }
          if (c.window_slots > 1 && c.s.sent > sent_before && !c.window.empty()) {
            c.stale_held = stale;
            c.stale_held_seq = c.window.back();
            c.stale_held_frame = c.stale_frame;
            c.stale_held_ns = stale_capture_ns;
          }
        } else {
          ++c.s.frames_rate_idle;
        }
      } else if (c.credit || ignore_credit || overrun) {
        if (due) {
          if (rate_limited) {
            ++c.s.ticks_due;
          }
          if (snapshot == nullptr) {
            continue;
          }
          if (c.stale_held != nullptr &&
              std::find(c.window.begin(), c.window.end(), c.stale_held_seq) == c.window.end()) {
            c.stale_held.reset();  // its seq was credited (or resynced): drawn on its own
          }
          const std::uint64_t sent_before = c.s.sent;
          if (c.stale_held != nullptr) {
            // G7q stale-coalesce at window >= 2: repeat the stale target while it is in flight.
            const std::shared_ptr<const rs::Captured> held = c.stale_held;
            send_transaction(c, held, frame, now_ns, epoch, snapshot_ns, false, c.stale_held_ns,
                             c.stale_held_frame);
          } else {
            send_transaction(c, target, frame, now_ns, epoch, snapshot_ns, false, now_ns);
          }
          advance_schedule(c, now_ns);
          if (rate_limited && c.s.sent > sent_before) {
            ++c.s.ticks_sent;
          }
        } else {
          ++c.s.frames_rate_idle;
        }
      } else {
        // No credit (and not ignore-credit): a due tick with no credit is counted independently
        // of whether the mirror actually changed since the last send (Q3c: "callbacks where a
        // tick was due without credit").
        if (rate_limited && due) {
          ++c.s.ticks_due;
          ++c.s.ticks_credit_blocked;
        }
        if (epoch != c.epoch_sent) {
          // The mirror moved since the last send: the one pending target (the mirror itself) is
          // replaced by this callback's state; nothing is serialized.
          if (!c.pending) {
            c.pending_since_frame = frame;
            c.pending_since_ns = now_ns;
            ++c.s.pending_episodes;
          }
          c.pending = true;
          c.s.max_pending = 1;
          ++c.s.coalesced;
          note_pending_age(c, frame, now_ns);
          if (config_.stale_coalesce_frame != 0 && frame >= config_.stale_coalesce_frame &&
              c.stale == nullptr && snapshot != nullptr) {
            c.stale = target;
            c.stale_ns = now_ns;
            c.stale_frame = frame;
          }
        }
      }
    }
    if (c.state == State::Closed) {
      continue;  // closed by an error above (logged there)
    }
    if (hints_ != nullptr && c.state == State::Streaming &&
        c.s.sent > 0) {
      // render-stream.md "Resource hint and unhint records": after the connection's first transaction,
      // at most kPerFrame records a callback, behind this callback's transaction. The unhints ahead
      // of it (withdraw_hints) count towards them.
      const std::size_t withdrawn = c.job != nullptr ? c.job->withdrawals.size() : 0;
      rs::hints::Diff d;
      rs::hints::diff(*hints_, &c.hint_sent, frame, hint_sabotage_,
                      rs::hints::kPerFrame - std::min(withdrawn, rs::hints::kPerFrame), &d,
                      {c.astc || !astc_host(), c.basis_demand,
                       c.base != nullptr ? &c.base->state.textures : nullptr});
      if (!d.records.empty()) {
        Job &job = batch_job(c);
        if (!job.has_tx) {
          job.frame = frame;
          job.now_ns = now_ns;
          job.max_message_bytes = c.s.max_message_bytes;
        }
        job.hints = std::move(d.records);
        unhints_sent_ += d.unhinted.size();
        hints_sent_ += d.hinted.size();
#if SCENEWIRE_DEV_PATHS
        for (const std::string &hash : d.unhinted) {
          HintEvent e;
          e.connection = c.s.connection;
          e.frame = frame;
          e.unhint = true;
          e.hash = hash;
          hint_events_.push_back(std::move(e));
        }
        for (const rs::hints::Entry *entry : d.hinted) {
          HintEvent e;
          e.connection = c.s.connection;
          e.frame = frame;
          e.hash = entry->hint.hash;
          e.cause = entry->hint.cause;
          e.priority = entry->hint.priority;
          hint_events_.push_back(std::move(e));
        }
#endif
      }
    }
    if (c.loading_previews && c.state == State::Streaming && c.s.sent > 0) {
      queue_previews(c, frame, now_ns);
    }
    if (c.job != nullptr && c.job->has_tx) {
      // HC5: the frame line names the transaction's bytes; it is written when the job completes
      // (complete(): unless the job ended the connection with message-too-large).
      c.job->frame_line = true;
#if SCENEWIRE_DEV_PATHS
      c.job->credit_before = credit_before;
#endif
    } else {
#if SCENEWIRE_DEV_PATHS
      log_frame(c, frame, now_ns, credit_before, "null");
#else
      sample_queued_bytes(c);
#endif
    }
  }
  if (snapshot != nullptr) {
    for (std::size_t i = 0; i < 2; ++i) {
      if (plain[i] == nullptr) passthrough_views_[i].reset();  // nobody needs it: drop its tables
    }
  }
  if (!previews_.empty()) prune_previews(snapshot.get());
  submit_batch();
#if SCENEWIRE_DEV_PATHS
  // HC5: the live logs are flushed here (and at each sync), the taps by the jobs' batch end.
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.log != nullptr) {
      std::fflush(c.log);
    }
  }
#endif
}

void Hub::finish(EndReason reason, std::uint64_t frame, [[maybe_unused]] std::uint64_t now_ns) {
  if (finished_) {
    return;
  }
  sync();
  frame_ = frame;
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.state == State::Closed) {
      continue;
    }
    if (c.state == State::Streaming) {
      End end;
      end.transactions = c.s.transactions;
      end.reason = reason;
      end.stats = c.stats;
      const std::vector<std::uint8_t> bytes = encode_end(end);
      std::shared_ptr<const std::vector<std::uint8_t>> wire;
      if (c.coding != rs::live_coding::Coding::Off) {
        wire = coded_plain(&c.s.coded_shared, &c.s.coding_ns, bytes, "");
      }
      deliver(c, bytes, true, wire.get());
      c.s.end_sent = true;
#if SCENEWIRE_DEV_PATHS
      log_line(c, Line()
                      .num("frame", frame)
                      .num("t_us", now_ns / 1000)
                      .str("event", "end")
                      .str("reason", to_wire(reason))
                      .num("transactions", end.transactions)
                      .num("bytes", bytes.size())
                      .take());
#endif
    }
    c.s.max_queued_bytes = std::max(c.s.max_queued_bytes, transport_->max_queued_bytes(c.id));
    if (c.state == State::AwaitHello) {
      host_close(c, 1000, to_wire(reason));  // nothing to read: close at once
    }
  }
  finished_ = true;
  finish_reason_ = to_wire(reason);
  if (basis_demand_observer_ && basis_demand_.any()) basis_demand_observer_({});
  // Nothing is learned after this; new payloads are made at once.
  if (decoded_demand_observer_ && decoded_demand_.viewers) decoded_demand_observer_({});
#if SCENEWIRE_DEV_PATHS
  flush_taps();
#endif
}

Hub::HoldView Hub::hold_view(std::uint64_t from, std::uint64_t now_ns) const {
  HoldView v;
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (c.state != State::Streaming || c.s.end_sent || c.acked_frame >= from) {
      continue;
    }
    ++v.lagging;
    const bool blocked = now_ns != 0 && c.window_slots > 2
                             ? !c.has_credit()
                             : !c.credit;
    if (blocked) {
      ++v.blocked;
    }
  }
  return v;
}

std::size_t Hub::open_connections() const {
  std::size_t open = 0;
  for (const auto &entry : conns_) {
    if (entry.second->state != State::Closed) {
      ++open;
    }
  }
  return open;
}

void Hub::close_open(std::uint64_t frame) {
  sync();
  frame_ = frame;
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.state != State::Closed) {
      c.s.max_queued_bytes = std::max(c.s.max_queued_bytes, transport_->max_queued_bytes(c.id));
      host_close(c, 1000, finish_reason_.empty() ? std::string("shutdown") : finish_reason_);
    }
  }
}

std::vector<ConnectionSummary> Hub::summaries(bool distributions) const {
  std::vector<ConnectionSummary> out;
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    ConnectionSummary s = c.s;
    s.carried_size = c.carried_count;
    s.w_eff = c.effective_window();
    s.srtt_us = static_cast<std::uint64_t>(c.srtt_ns / 1000);
    if (distributions) s.credit_rtt_us = latency_stats(c.credit_rtt);
#if SCENEWIRE_DEV_PATHS
    if (distributions) {
      for (std::size_t i = 0; i < 3; ++i) {
        s.ack_latency_us[i] = latency_stats(c.latency[i]);
      }
      s.credit_rtt_frames = latency_stats(c.credit_frames);
    }
    s.credit_rtt_count = c.credit_rtt.size();
    for (const std::uint64_t v : c.credit_rtt) s.credit_rtt_sum_us += v;
    for (const std::uint64_t v : c.credit_frames) s.credit_rtt_frames_sum += v;
#endif
    out.push_back(std::move(s));
  }
  std::sort(out.begin(), out.end(), [](const ConnectionSummary &a, const ConnectionSummary &b) {
    return a.connection < b.connection;
  });
  return out;
}

#if SCENEWIRE_DEV_PATHS
namespace {

void write_latency(JsonWriter *json, const std::string &name, const LatencyStats &stats) {
  json->key(name);
  if (stats.count == 0) {
    json->null();
    return;
  }
  json->object_begin();
  json->field("count", static_cast<int64_t>(stats.count));
  json->field("min", static_cast<int64_t>(stats.min));
  json->field("median", static_cast<int64_t>(stats.median));
  json->field("p95", static_cast<int64_t>(stats.p95));
  json->field("max", static_cast<int64_t>(stats.max));
  json->object_end();
}

}  // namespace
#endif

namespace {

// Connections in lockstep share one snapshot.
void push_unique(std::vector<const rs::Captured *> &out, const rs::Captured *capture) {
  if (capture != nullptr && std::find(out.begin(), out.end(), capture) == out.end()) {
    out.push_back(capture);
  }
}

std::vector<const rs::PayloadMap *> raw_maps(const std::vector<const rs::Captured *> &captures) {
  std::vector<const rs::PayloadMap *> out;
  out.reserve(captures.size());
  for (const rs::Captured *capture : captures) {
    out.push_back(&capture->payloads);
  }
  return out;
}

std::vector<rs::PayloadMap> serving_maps(const std::vector<const rs::Captured *> &captures) {
  std::vector<rs::PayloadMap> out;
  out.reserve(captures.size());
  for (const rs::Captured *capture : captures) {
    out.push_back(capture->serving_payloads());
  }
  return out;
}

}  // namespace

bool publication_fits(const rs::Captured &current, const rs::Captured *previous, const Hub *hub,
                      const rs::ServedResources *served, std::uint64_t limit,
                      std::uint64_t &bytes, std::string *shadow_failure,
                      const std::vector<const rs::Captured *> *once) {
  std::vector<const rs::PayloadMap *> retained = {&current.payloads};
  if (previous) retained.push_back(&previous->payloads);
  if (hub) {
    const auto outstanding = hub->outstanding_payloads();
    retained.insert(retained.end(), outstanding.begin(), outstanding.end());
  }
  if (once) for (const auto *drawing : *once) retained.push_back(&drawing->payloads);
  bytes = rs::payload_union_bytes(retained);
  if (shadow_failure && shadow_failure->empty()) {
    const auto full = rs::payload_union_bytes_full(retained);
    if (bytes != full) {
      *shadow_failure = "budget: the retained union's bytes (" + std::to_string(bytes) +
                        ") differ from the full walk's (" + std::to_string(full) + ")";
    }
  }
  if (served) {
    // Put the serving view first for chunk sharing. The raw maps still suppress
    // double-counting backing that an older publication served.
    const auto view = current.serving_payloads();
    if (!view.same(current.payloads)) retained.insert(retained.begin(), &view);
    bytes += served->retained_bytes_beyond(retained);
    bytes += served->materialized_bytes();
  }
  std::vector<const rs::Captured *> held;
  if (hub) held = hub->held_snapshots();
  held.push_back(previous);
  held.push_back(&current);
  if (once) held.insert(held.end(), once->begin(), once->end());
  bytes += rs::keyed_snapshot_bytes(held);
  return bytes <= limit;
}

bool publication_fits_after_once(const rs::Captured &current, const rs::Captured *previous,
                                 const Hub *hub, const rs::ServedResources *served,
                                 std::uint64_t limit, std::uint64_t &bytes,
                                 std::uint64_t generation,
                                 const std::vector<const rs::Captured *> *once) {
  auto held = hub ? hub->held_snapshots() : std::vector<const rs::Captured *>{};
  if (previous) push_unique(held, previous);
  const auto dropped = [&](const rs::Captured *c) {
    return c != &current && c->once_budget_extra && c->once_budget_extra->generation < generation &&
           (!once || std::find(once->begin(), once->end(), c) == once->end());
  };
  auto outstanding = hub ? hub->outstanding_payloads() : std::vector<const rs::PayloadMap *>{};
  if (previous) outstanding.insert(outstanding.begin(), &previous->payloads);
  std::vector<rs::PayloadMap> filtered;
  filtered.reserve(outstanding.size());
  std::vector<const rs::PayloadMap *> known{&current.payloads};
  std::set<std::string> excluded;
  for (const auto *map : outstanding) {
    const auto it = std::find_if(held.begin(), held.end(), [&](const auto *c) {
      return &c->payloads == map && dropped(c);
    });
    if (it == held.end()) {
      known.push_back(map);
      continue;
    }
    auto &without_copy = filtered.emplace_back(*map);
    for (const auto &[hash, _] : (*it)->once_budget_extra->hashes) {
      if (without_copy.erase(hash)) excluded.insert(hash);
    }
    known.push_back(&without_copy);
  }
  if (once) for (const auto *drawing : *once) known.push_back(&drawing->payloads);
  bytes = rs::payload_union_bytes(known);
  // A body also named by an ordinary publication (or a new drawing) still
  // counts, even if a discarded copy happened to name the same content.
  std::erase_if(excluded, [&](const auto &hash) {
    return std::any_of(known.begin(), known.end(), [&](const auto *map) { return map->count(hash); });
  });
  if (served) {
    const auto view = current.serving_payloads();
    if (!view.same(current.payloads)) known.insert(known.begin(), &view);
    bytes += served->budget_bytes_excluding(known, excluded);
  }
  push_unique(held, &current);
  if (once) for (const auto *drawing : *once) push_unique(held, drawing);
  for (const auto *c : held) {
    bytes += c->keyed_bytes;
    if (dropped(c)) bytes -= std::min(c->keyed_bytes, c->once_budget_extra->keyed_bytes);
  }
  return bytes <= limit;
}

void Hub::collect_base_captures(std::vector<const rs::Captured *> &out) const {
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (c.state != State::Closed && c.has_base && c.base != nullptr) {
      push_unique(out, c.base.get());
      // Every other in-flight transaction at window >= 2.
      for (const auto &held : c.window_payloads) {
        push_unique(out, held.second.get());
      }
    }
  }
}

void Hub::collect_held_captures(std::vector<const rs::Captured *> &out) const {
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (c.state != State::Closed) {
      push_unique(out, c.stale.get());
    }
  }
}

std::vector<const rs::PayloadMap *> Hub::base_payloads() const {
  std::vector<const rs::Captured *> captures;
  collect_base_captures(captures);
  return raw_maps(captures);
}

std::vector<const rs::PayloadMap *> Hub::held_payloads() const {
  std::vector<const rs::Captured *> captures;
  collect_held_captures(captures);
  return raw_maps(captures);
}

std::vector<const rs::PayloadMap *> Hub::outstanding_payloads() const {
  std::vector<const rs::Captured *> captures;
  collect_base_captures(captures);
  collect_held_captures(captures);
  // A stale replay can also have a reference outside the window after a credit.
  for (const auto &entry : conns_) {
    if (entry.second->state != State::Closed) {
      push_unique(captures, entry.second->stale_held.get());
    }
  }
  return raw_maps(captures);
}

std::vector<const rs::Captured *> Hub::held_snapshots() const {
  std::vector<const rs::Captured *> out;
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (c.state == State::Closed) {
      continue;  // release_closed() dropped them
    }
    push_unique(out, c.base.get());
    for (const auto &held : c.window_payloads) {
      push_unique(out, held.second.get());
    }
    push_unique(out, c.stale.get());
    push_unique(out, c.stale_held.get());
    push_unique(out, c.preview_demand_base.get());
  }
  // A job may be the last holder of a base its connection has already replaced.
  for (const auto &held : forming_) {
    push_unique(out, held.get());
  }
  return out;
}

std::vector<rs::PayloadMap> Hub::outstanding_serving_payloads() const {
  std::vector<const rs::Captured *> captures;
  collect_base_captures(captures);
  // A pending stale snapshot can send on a callback without a new publication.
  collect_held_captures(captures);
  return serving_maps(captures);
}

std::vector<rs::PayloadMap> Hub::held_serving_payloads() const {
  std::vector<const rs::Captured *> captures;
  collect_held_captures(captures);
  return serving_maps(captures);
}

#if SCENEWIRE_DEV_PATHS
std::string Hub::summary_json(const ServingSummary *resources) const {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-live-summary/1"));
  json.key("client_tweens").object_begin();
  for (const auto &field : tweens_.state()) {
    if (const auto *n = std::get_if<std::int64_t>(&field.second.data)) {
      json.field(field.first, *n);
    } else if (const auto *drops = std::get_if<rs::capture::Value::Object>(&field.second.data)) {
      json.key(field.first).object_begin();
      for (const auto &reason : *drops) {
        json.field(reason.first, std::get<std::int64_t>(reason.second.data));
      }
      json.object_end();
    }
  }
  json.object_end();
  json.key("loading_previews").object_begin();
  json.field("computed", static_cast<std::int64_t>(preview_counters_.computed));
  json.field("cache_hits", static_cast<std::int64_t>(preview_counters_.cache_hits));
  json.field("records_sent", static_cast<std::int64_t>(preview_counters_.records_sent));
  json.field("bytes_sent", static_cast<std::int64_t>(preview_counters_.bytes_sent));
  json.field("stale_dropped", static_cast<std::int64_t>(preview_counters_.stale_dropped));
  json.key("compute_us").array_begin();
  for (auto us : preview_counters_.compute_us) json.integer(static_cast<std::int64_t>(us));
  json.array_end();
  json.object_end();
  json.key("client_flipbooks").object_begin();
  for (const auto &field : flipbooks_.state()) {
    if (const auto *n = std::get_if<std::int64_t>(&field.second.data)) {
      json.field(field.first, *n);
    } else if (const auto *drops = std::get_if<rs::capture::Value::Object>(&field.second.data)) {
      json.key(field.first).object_begin();
      for (const auto &reason : *drops) {
        json.field(reason.first, std::get<std::int64_t>(reason.second.data));
      }
      json.object_end();
    }
  }
  json.object_end();
  json.key("connections").array_begin();
  for (const ConnectionSummary &s : summaries()) {
    json.object_begin();
    json.field("connection", static_cast<int64_t>(s.connection));
    json.field_or_null("stream_id", s.stream_id);
    json.field_or_null("receiver", s.receiver);
    json.field_or_null("credit_stage", s.credit_stage);
    // the connection's version and its /7 hello.
    json.field("version", static_cast<int64_t>(s.version));
    json.field_or_null("receiver_kind", s.receiver_kind);
    json.field("credit_window", static_cast<int64_t>(s.credit_window));
    if (s.has_hello7) {
      json.field("credit_window_requested", static_cast<int64_t>(s.credit_window_requested));
    } else {
      json.field_null("credit_window_requested");
    }
    json.field_or_null("manifest_sha256", s.manifest_sha256);
    const char *const presentation_keys[] = {"presentation_backing_w", "presentation_backing_h",
                                             "presentation_css_w", "presentation_css_h",
                                             "dpr_milli"};
    const std::uint64_t presentation_values[] = {s.presentation_backing_w,
                                                 s.presentation_backing_h, s.presentation_css_w,
                                                 s.presentation_css_h, s.dpr_milli};
    for (std::size_t i = 0; i < 5; ++i) {
      if (s.has_hello7) {
        json.field(presentation_keys[i], static_cast<int64_t>(presentation_values[i]));
      } else {
        json.field_null(presentation_keys[i]);
      }
    }
    json.field_or_null("origin", s.origin);
    json.field_or_null("texture_encodings", s.texture_encodings);
    json.field_or_null("gpu_formats", s.gpu_formats);
    // W11t: the live coding.
    json.key("live_coding").object_begin();
    if (s.has_live_coding) {
      json.field("offered", s.live_coding_offer);
    } else {
      json.field_null("offered");
    }
    json.field("coding", s.live_coding);
    json.field("messages", static_cast<int64_t>(s.coded_messages));
    json.field("prefixed", static_cast<int64_t>(s.coded_prefixed));
    json.field("shared", static_cast<int64_t>(s.coded_shared));
    json.field("input_bytes", static_cast<int64_t>(s.coded_input_bytes));
    json.field("wire_bytes", static_cast<int64_t>(s.coded_wire_bytes));
    json.field("encode_us", static_cast<int64_t>(s.coding_ns / 1000));
    if (s.wrong_prefix_seq != 0) {
      json.field("wrong_prefix_seq", static_cast<int64_t>(s.wrong_prefix_seq));
    } else {
      json.field_null("wrong_prefix_seq");
    }
    json.object_end();
    // W13b: the predicted blocks' coding.
    json.key("predict").object_begin();
    json.field("formed", static_cast<int64_t>(s.predict_formed));
    json.field("shared", static_cast<int64_t>(s.predict_shared));
    json.field("plain_bytes", static_cast<int64_t>(s.predict_plain_bytes));
    json.field("bytes", static_cast<int64_t>(s.predict_bytes));
    json.field("encode_us", static_cast<int64_t>(s.predict_ns / 1000));
    json.field("states_reused", static_cast<int64_t>(s.predict_states_reused));  // W13f
    json.field("states_made", static_cast<int64_t>(s.predict_states_made));
    if (s.predict_stale_seq != 0) {
      json.field("stale_seq", static_cast<int64_t>(s.predict_stale_seq));
    } else {
      json.field_null("stale_seq");
    }
    json.object_end();
    if (s.has_item_meta) {
      // The hello's request, the grant
      // (null: refused) and the records this connection got.
      json.field("item_meta_request", rs::item_meta::grant_json(s.item_meta_request));
      if (s.item_meta_grant.empty()) {
        json.field_null("item_meta_grant");
      } else {
        json.field("item_meta_grant", rs::item_meta::grant_json(s.item_meta_grant));
      }
      json.key("item_meta").object_begin();
      json.field("full", static_cast<int64_t>(s.item_meta_full));
      json.field("delta", static_cast<int64_t>(s.item_meta_delta));
      json.field("bytes", static_cast<int64_t>(s.item_meta_bytes));
      json.field("rows", static_cast<int64_t>(s.item_meta_rows));
      json.field("shared", static_cast<int64_t>(s.item_meta_shared));
      json.object_end();
    }
    if (s.token_checked) {
      json.field("token_ok", s.token_ok);
    } else {
      json.field_null("token_ok");
    }
    json.field("preflights", static_cast<int64_t>(s.preflights));
    json.field("inbound_buffer_bytes", static_cast<int64_t>(s.inbound_buffer_bytes));
    json.field("max_message_bytes", static_cast<int64_t>(s.max_message_bytes));
    json.field("frames_offered", static_cast<int64_t>(s.frames_offered));
    json.field("transactions", static_cast<int64_t>(s.transactions));
    json.field("sent", static_cast<int64_t>(s.sent));
    json.field("dropped", static_cast<int64_t>(s.dropped));
    json.field("full", static_cast<int64_t>(s.full));
    json.field("patch", static_cast<int64_t>(s.patch));
    json.field("coalesced", static_cast<int64_t>(s.coalesced));
    json.field("max_pending", static_cast<int64_t>(s.max_pending));
    json.field("pending_episodes", static_cast<int64_t>(s.pending_episodes));
    json.field("max_pending_frames", static_cast<int64_t>(s.max_pending_frames));
    json.field("max_pending_age_us", static_cast<int64_t>(s.max_pending_age_us));
    json.field("sent_without_credit", static_cast<int64_t>(s.sent_without_credit));
    json.field("stale_sent", static_cast<int64_t>(s.stale_sent));
    json.field("w_eff", static_cast<int64_t>(s.w_eff));
    json.field("srtt_us", static_cast<int64_t>(s.srtt_us));
    json.field("max_in_flight", static_cast<int64_t>(s.max_in_flight));
    json.field("ticks_due", static_cast<int64_t>(s.ticks_due));
    json.field("ticks_sent", static_cast<int64_t>(s.ticks_sent));
    json.field("ticks_credit_blocked", static_cast<int64_t>(s.ticks_credit_blocked));
    json.field("frames_rate_idle", static_cast<int64_t>(s.frames_rate_idle));
    json.field("max_queued_bytes", static_cast<int64_t>(s.max_queued_bytes));
    json.field("max_message_sent", static_cast<int64_t>(s.max_message_sent));
    json.field("bytes_sent", static_cast<int64_t>(s.bytes_sent));
    json.field("resource_records", static_cast<int64_t>(s.resource_records));
    json.field("resource_bytes", static_cast<int64_t>(s.resource_bytes));
    json.field("http_gets", static_cast<int64_t>(s.http_gets));
    json.field("http_bytes", static_cast<int64_t>(s.http_bytes));
    json.field("http_errors", static_cast<int64_t>(s.http_errors));
    json.field("resyncs", static_cast<int64_t>(s.resyncs));
    json.field("credits", static_cast<int64_t>(s.credits));
    json.key("acks").object_begin();
    json.field("received", static_cast<int64_t>(s.acks[0]));
    json.field("applied", static_cast<int64_t>(s.acks[1]));
    json.field("submitted", static_cast<int64_t>(s.acks[2]));
    json.object_end();
    json.field("acks_ignored", static_cast<int64_t>(s.acks_ignored));
    json.field("end_sent", s.end_sent);
    if (s.close_code < 0) {
      json.field_null("close_code");
    } else {
      json.field("close_code", static_cast<int64_t>(s.close_code));
    }
    json.field_or_null("closed_by", s.closed_by);
    json.field_or_null("close_reason", s.close_reason);
    json.field_or_null("error_sent", s.error_sent);
    json.key("ack_latency_us").object_begin();
    write_latency(&json, "received", s.ack_latency_us[0]);
    write_latency(&json, "applied", s.ack_latency_us[1]);
    write_latency(&json, "submitted", s.ack_latency_us[2]);
    json.object_end();
    write_latency(&json, "credit_rtt_us", s.credit_rtt_us);
    write_latency(&json, "credit_rtt_frames", s.credit_rtt_frames);
    json.object_end();
  }
  json.array_end();
  // G6r (D8): the host's rate configuration, in evidence form -- the same value every /6
  // connection's session declares as `publication` since G6b; GRC_PUBLISH_FPS=uncapped (the
  // default) is "every-frame"/null, matching a file sink's declared publication exactly.
  json.key("publication").object_begin();
  json.field("mode", config_.publish_period_ns == 0 ? std::string("every-frame")
                                                     : std::string("rate"));
  if (config_.publish_period_ns == 0) {
    json.field_null("target_fps");
  } else {
    json.field("target_fps", static_cast<int64_t>(config_.publish_target_fps));
  }
  json.object_end();
  if (resources != nullptr) {
    json.key("resources").object_begin();
    json.field("http_gets", static_cast<int64_t>(resources->http_gets));
    json.field("http_bytes", static_cast<int64_t>(resources->http_bytes));
    json.field("http_coded_bytes", static_cast<int64_t>(resources->http_coded_bytes));
    json.field("http_encoding", resources->http_encoding);
    json.key("http_codings").array_begin();
    for (const std::string &coding : resources->http_codings) json.string(coding);
    json.array_end();
    json.field("siblings_made", static_cast<int64_t>(resources->siblings_made));
    json.field("sibling_misses", static_cast<int64_t>(resources->sibling_misses));
    json.field("sibling_streamed", static_cast<int64_t>(resources->sibling_streamed));
    json.field("http_gets_zstd", static_cast<int64_t>(resources->http_gets_zstd));
    json.field("http_gets_gzip", static_cast<int64_t>(resources->http_gets_gzip));
    json.field("at_rest", resources->at_rest);
    json.field("identity_inflates", static_cast<int64_t>(resources->identity_inflates));
    json.field("identity_inflate_bytes", static_cast<int64_t>(resources->identity_inflate_bytes));
    json.field("identity_inflate_ns", static_cast<int64_t>(resources->identity_inflate_ns));
    json.field("http_errors", static_cast<int64_t>(resources->http_errors));
    json.field("preflights", static_cast<int64_t>(resources->preflights));
    json.field("origin_rejected", static_cast<int64_t>(resources->origin_rejected));
    json.field("pinned", static_cast<int64_t>(resources->pinned));
    json.field("retired", static_cast<int64_t>(resources->retired));
    json.field("retired_unpinned", static_cast<int64_t>(resources->retired_unpinned));
    json.field("retained_max", static_cast<int64_t>(resources->retained_max));
    json.field("retained_bytes_max", static_cast<int64_t>(resources->retained_bytes_max));
    json.field("retained_end", static_cast<int64_t>(resources->retained_end));
    json.field("retained_bytes_end", static_cast<int64_t>(resources->retained_bytes_end));
    json.field("budget_bytes", static_cast<int64_t>(resources->budget_bytes));
    json.field_or_null("dropped_hash", resources->dropped_hash);
    json.field_or_null("corrupted_hash", resources->corrupted_hash);
    json.object_end();
  }
  json.object_end();
  return json.take();
}

#endif

}  // namespace rs2
}  // namespace grc
