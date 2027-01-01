#include "rs_live.h"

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
#include "rs_ws.h"
#include "rs_payload_rest.h"
#include "rs_live_internal.h"
#include "rs_texture_source.h"

namespace grc {
namespace rs2 {

namespace {

std::size_t stage_index(AckStage stage) { return static_cast<std::size_t>(stage); }

}  // namespace

const char *to_wire(AckStage stage) {
  switch (stage) {
    case AckStage::Received:
      return "received";
    case AckStage::Applied:
      return "applied";
    case AckStage::Submitted:
      return "submitted";
  }
  return "received";
}

Hub::Hub(LiveTransport *transport, LiveConfig config, Session session_template)
    : transport_(transport),
      config_(std::move(config)),
      template_(std::move(session_template)),
      memo_(std::make_unique<Memo>()) {
  if (config_.formation == Formation::Thread) {
    former_ = std::make_unique<Former>(this);
  }
}

Hub::~Hub() {
  former_.reset();  // HC5: runs what is queued, then joins the encode thread
  if (preview_viewers_ != 0) rs::set_preview_page_sizes(0);
  batch_.clear();
#if SCENEWIRE_DEV_PATHS
  for (auto &entry : conns_) {
    close_files(*entry.second);
  }
#endif
}

Hub::Conn *Hub::find(std::uint32_t conn_id) {
  const auto it = conns_.find(conn_id);
  return it == conns_.end() ? nullptr : it->second.get();
}

#if SCENEWIRE_DEV_PATHS
void Hub::flush_taps() {
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.tap != nullptr) {
      std::fflush(c.tap);
    }
    if (c.log != nullptr) {
      std::fflush(c.log);
    }
  }
}

void Hub::close_files(Conn &c, bool keep_log) {
  if (c.tap != nullptr) {
    // HC5: only after a sync (no job of this connection outstanding), or at destruction.
    if (c.form != nullptr) {
      c.form->tap = nullptr;
    }
    std::fclose(c.tap);
    c.tap = nullptr;
  }
  if (!keep_log && c.log != nullptr) {
    std::fclose(c.log);
    c.log = nullptr;
  }
}

#endif
namespace {
// Whether a hello's comma-separated capability list has `token`.
bool lists(std::string_view list, std::string_view token) {
  while (!list.empty()) {
    const auto comma = list.find(',');
    if (list.substr(0, comma) == token) return true;
    if (comma == std::string_view::npos) break;
    list.remove_prefix(comma + 1);
  }
  return false;
}
}  // namespace

void Hub::set_basis_demand(Conn &c, rs::BasisDemand demand) {
  if (c.basis_demand == demand) return;
  c.basis_demand = demand;
  rs::BasisDemand united;
  for (const auto &entry : conns_) united.unite(entry.second->basis_demand);
  if (united == basis_demand_) return;
  basis_demand_ = united;
  if (!finished_ && basis_demand_observer_) basis_demand_observer_(basis_demand_);
}

void Hub::set_decoded_demand(Conn &c, const rs::DecodedDemand &demand) {
  if (c.decoded_demand == demand) return;
  c.decoded_demand = demand;
  const auto previous = std::exchange(decoded_demand_, {});
  for (const auto &entry : conns_) decoded_demand_.unite(entry.second->decoded_demand);
  if (!finished_ && decoded_demand_observer_ && previous != decoded_demand_) {
    decoded_demand_observer_(decoded_demand_);
  }
}

void Hub::update_preview_page_sizes(const Conn *leaving) {
  std::uint64_t sizes = 0;
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (&c == leaving || c.state == State::Closed || !c.loading_previews) continue;
    const auto page = c.loading_previews->page;
    if (page >= 1 && page <= 64) sizes |= std::uint64_t(1) << (page - 1);
  }
  rs::set_preview_page_sizes(sizes);
}

void Hub::release_closed(Conn &c) {
  set_basis_demand(c, {});
  set_decoded_demand(c, {});
  c.echo.reset();  // render-stream.md "Input echo": freed on disconnect or session replacement
  if (c.flipbook_grant_epoch) flipbooks_.leave(c.s.connection);
  if (c.loading_previews) {
    --preview_viewers_;
    ++preview_demand_epoch_;
    c.preview_demand_base.reset();
    c.preview_hint_table = nullptr;
    c.preview_hints.clear();
    c.preview_inputs = {};
    preview_retained_stale_ = true;
    update_preview_page_sizes(&c);
  }
  if (c.meta_grant != nullptr) {
    ++item_meta_version_;  // TAG1: the union may shrink to nothing
  }
  // P3-SP: a closed connection pins nothing and carries nothing any more.
  c.keep_carried.reset();
  c.base.reset();
  c.window_payloads.clear();
  c.stale.reset();
  c.stale_held.reset();
  if (c.rigid3d) {
    c.form->last_tx.reset();
    c.form->spare_out.reset();
  }
}

void Hub::host_close(Conn &c, std::uint16_t code, const std::string &reason) {
  if (c.state == State::Closed) {
    return;
  }
  transport_->close(c.id, code, reason);
  tweens_.leave(c.s.connection);
  c.state = State::Closed;
  release_closed(c);
  c.s.close_code = code;
  c.s.closed_by = "host";
  c.s.close_reason = reason;
#if SCENEWIRE_DEV_PATHS
  log_line(c, Line()
                  .num("frame", frame_)
                  .num("t_us", monotonic_ns() / 1000)
                  .str("event", "close")
                  .num("code", code)
                  .str("reason", reason)
                  .str("closed_by", "host")
                  .take());
#endif
#if SCENEWIRE_DEV_PATHS
  // Text already queued by the socket can still require a closing trace.
  close_files(c, c.rigid3d != 0);
#endif
  if (observer_) observer_(ConnEvent{ConnEvent::Left, c.s.connection, c.s.version,
      "", "", code, reason.empty() ? "closed-" + std::to_string(code) : reason});
}

void Hub::protocol_error(Conn &c, const std::string &detail, std::uint64_t frame,
                         std::uint64_t t_ns) {
  error_close(c, "protocol", detail, 1002, frame, t_ns);
}

void Hub::error_close(Conn &c, const std::string &reason, const std::string &detail,
                      std::uint16_t code, [[maybe_unused]] std::uint64_t frame,
                      [[maybe_unused]] std::uint64_t t_ns) {
  transport_->send_text(c.id, encode_error(reason, detail));
  c.s.error_sent = reason;
#if SCENEWIRE_DEV_PATHS
  log_line(c, Line()
                  .num("frame", frame)
                  .num("t_us", t_ns / 1000)
                  .str("event", "error")
                  .str("reason", reason)
                  .str("detail", detail)
                  .take());
#endif
  // The close reason repeats the error's reason: a Godot client may never read a text message
  // that arrives together with the close frame (memory godot-websocketpeer-drops-msgs-with-close).
  host_close(c, code, reason);
}

void Hub::close_flipbook_viewers(std::uint64_t frame) {
  sync();
  for (auto &entry : conns_) {
    auto &c = *entry.second;
    if (c.state != State::Closed && c.flipbook_grant_epoch) {
      error_close(c, "resource-budget-exceeded", "flip-book textures exceed the retained resource budget",
                  1011, frame, monotonic_ns());
    }
  }
}

void Hub::on_event(const LiveEvent &event, std::uint64_t frame) {
  sync();
  frame_ = frame;
  if (finished_ && event.kind == LiveEvent::Opened) {
    // A connection that arrives after finish is closed at once and not tracked. Text and Closed
    // events still count during the linger. Ordinary late acks still feed timing.
    transport_->close(event.conn, 1000, finish_reason_);
    return;
  }
  switch (event.kind) {
    case LiveEvent::Opened: {
      // A consumer carrier can report an open without a WebSocket upgrade.
      if (event.subprotocol != kSubprotocolV24) {
        transport_->close(event.conn, 1002, "missing subprotocol");
        return;
      }
      auto conn = std::make_unique<Conn>();
      Conn &c = *conn;
      c.id = event.conn;
      c.s.connection = next_connection_++;
      c.s.stream_id = generate_id();
      c.opened_ns = event.t_ns;
      c.whole_bodies = !event.carrier.empty() && event.carrier != "ws";
      c.websocket = event.carrier == "ws";
      c.version = ProtocolVersion::V24;
      c.s.version = kProtocolVersionNumber;
      c.s.origin = event.origin;
#if SCENEWIRE_DEV_PATHS
      if (!config_.tap_dir.empty() && make_directories(config_.tap_dir)) {
        const std::string n = std::to_string(c.s.connection);
        c.tap = grc::rs::open_file(path_join(config_.tap_dir, "stream-" + n + ".rs24"), "wb");
        c.log = grc::rs::open_file(path_join(config_.tap_dir, "live-" + n + ".jsonl"), "wb");
        // P3-SP: the stream copy is one frame's messages per flush (flush_taps), so a buffer
        // that holds them keeps it to about one write per frame.
        if (c.tap != nullptr) {
          std::setvbuf(c.tap, nullptr, _IOFBF, 1u << 20);
        }
      }
#endif
      c.form = std::make_unique<FormState>();
      c.form->id = c.id;
#if SCENEWIRE_DEV_PATHS
      c.form->tap = c.tap;
#endif
      if (Conn *previous = find(event.conn); previous != nullptr && previous->state != State::Closed) {
        // The carrier handle already names the replacement. Retire the old session locally.
        tweens_.leave(previous->s.connection);
        release_closed(*previous);
#if SCENEWIRE_DEV_PATHS
        close_files(*previous);
#endif
      }
      conns_[event.conn] = std::move(conn);
      if (observer_) observer_(ConnEvent{ConnEvent::Connected, c.s.connection, c.s.version,
          event.carrier, event.origin, 0, ""});
#if SCENEWIRE_DEV_PATHS
      Line open;
      open.num("frame", frame)
          .num("t_us", event.t_ns / 1000)
          .str("event", "open")
          .num("connection", c.s.connection)
          .str("stream_id", c.s.stream_id)
          .num("version", c.s.version);
      if (event.origin.empty()) {
        open.null("origin");
      } else {
        open.str("origin", event.origin);
      }
      if (!event.carrier.empty()) {
        open.str("carrier", event.carrier);
      }
      log_line(c, open.take());
#endif
      return;
    }
    case LiveEvent::Text: {
      Conn *c = find(event.conn);
      if (c == nullptr || (c->state == State::Closed && !c->rigid3d)) return;
      handle_text(*c, event, frame);
      return;
    }
    case LiveEvent::Closed: {
      Conn *c = find(event.conn);
      if (c == nullptr || c->state == State::Closed) {
#if SCENEWIRE_DEV_PATHS
        if (c && c->rigid3d) close_files(*c);
#endif
        return;  // already closed by the host (host_close logged it)
      }
      tweens_.leave(c->s.connection);
      c->state = State::Closed;
      release_closed(*c);
      c->s.close_code = event.code;
      c->s.closed_by = c->rigid3d && transport_->host_closing(c->id) ? "host" : "receiver";
      c->s.close_reason = event.reason;
#if SCENEWIRE_DEV_PATHS
      log_line(*c, Line()
                       .num("frame", frame)
                       .num("t_us", event.t_ns / 1000)
                       .str("event", "close")
                       .num("code", event.code)
                       .str("reason", event.reason)
                       .str("closed_by", c->s.closed_by)
                       .take());
#endif
#if SCENEWIRE_DEV_PATHS
      close_files(*c);
#endif
      if (observer_) observer_(ConnEvent{ConnEvent::Left, c->s.connection, c->s.version,
          "", "", event.code, event.reason.empty() ? "closed-" + std::to_string(event.code) : event.reason});
      return;
    }
  }
}

void Hub::handle_text(Conn &c, const LiveEvent &event, std::uint64_t frame) {
  ControlMessage message;
  std::string error;
  if (!parse_control(event.text, &message, &error, c.version,
                     config_.item_meta_sabotage == "v2-at-13", config_.rigid3d)) {
    if (c.rigid3d && (finished_ || c.state == State::Closed || transport_->host_closing(c.id))) return;
    protocol_error(c, "bad control message: " + error, frame, event.t_ns);
    return;
  }
  // The socket may have begun closing since it queued this message. Check
  // at dispatch, before even validating the sequence against the window.
  const bool closing = c.rigid3d &&
      (finished_ || c.state == State::Closed || transport_->host_closing(c.id));
  if (closing && message.type != ControlType::Ack && message.type != ControlType::Resync) return;
  switch (message.type) {
    case ControlType::Error:
      protocol_error(c, "a receiver sent an error message", frame, event.t_ns);
      return;
    case ControlType::InputEcho:
      handle_input_echo(c, message, event, frame);
      return;
    case ControlType::Hello: {
      if (c.hello_received) {
        protocol_error(c, "second hello", frame, event.t_ns);
        return;
      }
      if (message.rigid3d && !c.websocket) {
        protocol_error(c, "rigid3d requires the built-in WebSocket carrier", frame, event.t_ns);
        return;
      }
      c.credit_stage = message.credit_stage;
      c.s.receiver = message.receiver;
      c.s.credit_stage = to_wire(message.credit_stage);
      c.s.inbound_buffer_bytes = message.inbound_buffer_bytes;
      c.s.max_message_bytes = std::min(message.inbound_buffer_bytes, config_.max_message_bytes);
#if SCENEWIRE_DEV_PATHS
      Line hello;
      hello.num("frame", frame)
          .num("t_us", event.t_ns / 1000)
          .str("event", "hello")
          .str("receiver", message.receiver)
          .str("credit_stage", c.s.credit_stage)
          .num("inbound_buffer_bytes", message.inbound_buffer_bytes)
          .num("max_message_bytes", c.s.max_message_bytes);
#endif
      bool refuse = false;
      // render-stream.md "Hello": record every key but `token`.
      c.s.has_hello7 = true;
      c.s.receiver_kind = message.receiver_kind;
      c.s.credit_window_requested = message.credit_window;
      c.s.credit_window =
          std::min({message.credit_window, config_.credit_window_max, kHostCreditWindow});
      c.window_slots = c.s.credit_window;
      c.s.manifest_sha256 = message.has_manifest_sha256 ? message.manifest_sha256 : "";
      c.s.presentation_backing_w = message.presentation_backing_w;
      c.s.presentation_backing_h = message.presentation_backing_h;
      c.s.presentation_css_w = message.presentation_css_w;
      c.s.presentation_css_h = message.presentation_css_h;
      c.s.dpr_milli = message.dpr_milli;
      c.s.texture_encodings = message.texture_encodings;
      c.s.gpu_formats = message.gpu_formats;
      if (!config_.auth_token.empty()) {
        // D3: compared in constant time, as the G2e upgrade check is.
        c.s.token_checked = true;
        c.s.token_ok =
            message.has_token && live::constant_time_equals(message.token, config_.auth_token);
        refuse = !c.s.token_ok && !config_.token_ignored;
      }
#if SCENEWIRE_DEV_PATHS
      hello.str("protocol", message.protocol)
          .str("receiver_kind", message.receiver_kind)
          .num("credit_window", message.credit_window)
          .num("credit_window_granted", c.s.credit_window);
      if (message.has_manifest_sha256) {
        hello.str("manifest_sha256", message.manifest_sha256);
      } else {
        hello.null("manifest_sha256");
      }
      hello.num("presentation_backing_w", message.presentation_backing_w)
          .num("presentation_backing_h", message.presentation_backing_h)
          .num("presentation_css_w", message.presentation_css_w)
          .num("presentation_css_h", message.presentation_css_h)
          .num("dpr_milli", message.dpr_milli);
      hello.str("texture_encodings", message.texture_encodings)
          .str("gpu_formats", message.gpu_formats);
      if (c.s.token_checked) {
        hello.boolean("token_ok", c.s.token_ok);
      } else {
        hello.null("token_ok");
      }
#endif
      // W11t: the receiver offers, the host chooses (rs_live_coding.h negotiate).
      c.s.has_live_coding = message.has_live_coding;
      c.s.live_coding_offer = message.live_coding;
      c.coding = message.has_live_coding
                     ? rs::live_coding::negotiate(config_.live_coding, message.live_coding)
                     : rs::live_coding::Coding::Off;
      c.s.live_coding = rs::live_coding::to_token(c.coding);
#if SCENEWIRE_DEV_PATHS
      if (message.has_live_coding) {
        hello.str("live_coding", message.live_coding);
      } else {
        hello.null("live_coding");
      }
      hello.str("live_coding_chosen", c.s.live_coding);
#endif
      if (message.has_item_meta) {
        // the operator's grant caps what is asked; an
        // empty grant is a refusal (the viewer's fulls then arrive with no record before them).
        c.s.has_item_meta = true;
        c.s.item_meta_request = message.item_meta;
        c.s.item_meta_grant = rs::item_meta::grant_for(config_.item_meta_grant, message.item_meta);
        if (!c.s.item_meta_grant.empty()) {
          c.meta_grant = std::make_shared<const rs::item_meta::Request>(c.s.item_meta_grant);
          ++item_meta_version_;
        }
#if SCENEWIRE_DEV_PATHS
        hello.str("item_meta", rs::item_meta::grant_json(message.item_meta))
            .str("item_meta_grant", c.meta_grant != nullptr
                                        ? rs::item_meta::grant_json(c.s.item_meta_grant)
                                        : std::string("refused"));
#endif
      }
#if SCENEWIRE_DEV_PATHS
      log_line(c, hello.take());
#endif
      if (refuse) {
        // D3: nothing was sent before the hello, and nothing is sent after the refusal.
        error_close(c, "unauthorized",
                    message.has_token ? "the hello's token is wrong" : "the hello has no token",
                    1008, frame, event.t_ns);
        return;
      }
      if (config_.canvas2d && message.canvas2d != config_.canvas2d) {
        error_close(c, "canvas2d-required", "this host's streams need the canvas2d offer", 1008,
                    frame, event.t_ns);
        return;
      }
      if (astc_host()) {
        // The session of a viewer that offers no ASTC is a passthrough one, and it wants no encode.
        c.astc = lists(message.texture_encodings, "astc") && lists(message.gpu_formats, "astc");
        if (c.astc) {
          set_basis_demand(c, rs::BasisDemand::from_hello(message.texture_encodings, message.gpu_formats,
                                                         message.receiver_kind, "astc"));
        }
      } else {
        set_basis_demand(c, rs::BasisDemand::from_hello(message.texture_encodings, message.gpu_formats,
                                                       message.receiver_kind));
      }
      set_decoded_demand(c, rs::DecodedDemand::from_hello(message.texture_encodings, message.gpu_formats,
                                                          message.receiver_kind));
      c.client_tweens = message.client_tweens;
      c.input_echo = message.input_echo;
      c.loading_previews = message.loading_previews;
      if (message.client_flipbooks) c.flipbook_grant_epoch = flipbooks_.grant(c.s.connection);
      if (c.loading_previews) { ++preview_viewers_; ++preview_demand_epoch_; update_preview_page_sizes(nullptr); }
      if (c.client_tweens) tweens_.grant(c.s.connection, c.version);
      c.rigid3d = message.rigid3d;
      c.hello_frame = frame;
      c.hello_received = true;
      c.credit = true;  // the hello is the credit for the session and seq 1
      return;
    }
    case ControlType::Ack:
    case ControlType::Resync: {
      const bool is_ack = message.type == ControlType::Ack;
      if (!closing && c.state != State::Streaming) {
        protocol_error(c, std::string(is_ack ? "ack" : "resync") + " before the stream started",
                       frame, event.t_ns);
        return;
      }
      if (!closing && message.seq >= c.next_seq) {
        protocol_error(c,
                       std::string(is_ack ? "ack" : "resync") + " for seq " +
                           std::to_string(message.seq) + ", never formed (next seq " +
                           std::to_string(c.next_seq) + ")",
                       frame, event.t_ns);
        return;
      }
      std::string ignored;
#if SCENEWIRE_DEV_PATHS
      bool credited = false;
      std::vector<std::uint64_t> discarded;  // G7q: the later slots a resync freed
#endif
      const auto sent = c.sent_at.find(message.seq);
      if (closing) {
        ignored = "closing";
      } else if (message.stream_id != c.s.stream_id) {
        ignored = "stream-id";
      } else {
        const bool credit_message =
            !is_ack || message.stage == c.credit_stage;  // a resync always answers the credit
        if (is_ack) {
          ++c.s.acks[stage_index(message.stage)];
          if (sent != c.sent_at.end() &&
              (message.stage == AckStage::Applied || message.stage == AckStage::Submitted)) {
            c.acked_frame = std::max(c.acked_frame, sent->second.frame);
          }
          if (c.echo != nullptr &&
              (message.stage == AckStage::Applied || message.stage == AckStage::Submitted)) {
            // render-stream.md "Input echo": the receiver applied a transaction carrying these
            // tags (submitted follows applied), so they are not repeated.
            auto &entries = c.echo->entries;
            entries.erase(std::remove_if(entries.begin(), entries.end(),
                                         [&](const InputEcho::Entry &entry) {
                                           return entry.carried_seq != 0 &&
                                                  entry.carried_seq <= message.seq;
                                         }),
                          entries.end());
          }
          if (sent != c.sent_at.end()) {
            const unsigned bit = 1u << stage_index(message.stage);
            if ((sent->second.acked & bit) == 0) {
              sent->second.acked |= bit;
#if SCENEWIRE_DEV_PATHS
              c.latency[stage_index(message.stage)].push_back(
                  (event.t_ns - std::min(event.t_ns, sent->second.ns)) / 1000);
              // Q3d staleness_us[applied|submitted] (G6r): the host-clock age of what the
              // receiver just applied or submitted, from when its snapshot was captured (not
              // merely when it was sent -- a stale-coalesce send's capture can be far earlier).
              if (message.stage == AckStage::Applied || message.stage == AckStage::Submitted) {
                staleness_hist_[stage_index(message.stage)].add(
                    (event.t_ns - std::min(event.t_ns, sent->second.capture_ns)) / 1000);
              }
#endif
            }
          }
        }
        if (credit_message) {
          // Any credit-stage answer settles its own seq, so `uncredited` (max_in_flight) counts
          // the seqs still outstanding even when ignore-credit put several in flight; only a seq
          // holding a window slot returns credit (G7q: one slot per seq, window w).
          c.uncredited.erase(message.seq);
          const auto slot = std::find(c.window.begin(), c.window.end(), message.seq);
          if (slot != c.window.end()) {
#if SCENEWIRE_DEV_PATHS
            credited = true;
#endif
            if (is_ack) {
              c.window.erase(slot);
            } else {
              // G7q (render-stream.md "Control and credit"): a resync for any in-flight seq
              // makes the next send full, and the receiver ignores every later in-flight patch
              // until then, so their slots return with it (never at window 1: nothing is later).
              for (auto later = slot + 1; later != c.window.end(); ++later) {
                c.uncredited.erase(*later);
                c.window_payloads.erase(*later);
#if SCENEWIRE_DEV_PATHS
                discarded.push_back(*later);
#endif
              }
              c.window.erase(slot, c.window.end());
            }
            c.window_payloads.erase(message.seq);
            ++c.s.credits;
            if (!is_ack) {
              c.resync = true;
              if (c.client_tweens) tweens_.resync(c.s.connection);
              ++c.s.resyncs;
            }
            if (sent != c.sent_at.end()) {
              const std::uint64_t rtt_us =
                  (event.t_ns - std::min(event.t_ns, sent->second.ns)) / 1000;
              const double sample =
                  static_cast<double>(event.t_ns - std::min(event.t_ns, sent->second.ns));
              c.srtt_ns = c.has_rtt ? c.srtt_ns + (sample - c.srtt_ns) / 8 : sample;
              c.has_rtt = true;
              c.update_window_estimates(is_ack && sent->second.patch, sent->second.isolated_patch,
                                        event.t_ns, sample);
              c.credit_rtt.push_back(rtt_us);
#if SCENEWIRE_DEV_PATHS
              c.credit_frames.push_back(frame - std::min(frame, sent->second.frame));
              // Q3d credit_rtt_us[stage] (G6r): keyed by this connection's own credit stage (a
              // resync answers the credit too, with no ack `stage` of its own to key by).
              credit_rtt_hist_[stage_index(c.credit_stage)].add(rtt_us);
#endif
            }
            c.credit = c.has_credit();
          } else {
            ignored = "stale";
          }
        }
        // P3-SP: a seq every stage has answered is never timed again; its entry goes (the map
        // grew by one entry per transaction for the connection's life).
        if (sent != c.sent_at.end() && sent->second.acked == 7u) {
          c.sent_at.erase(sent);
        }
      }
      if (!ignored.empty()) {
        ++c.s.acks_ignored;
      }
#if SCENEWIRE_DEV_PATHS
      Line line;
      line.num("frame", frame)
          .num("t_us", event.t_ns / 1000)
          .str("event", is_ack || closing ? "ack" : "resync")
          .num("seq", message.seq)
          .str("stream_id", message.stream_id);
      if (is_ack) {
        line.str("stage", to_wire(message.stage)).num("receiver_t_us", message.t_us);
      } else {
        line.str("reason", message.reason);
      }
      line.boolean("credited", credited);
      if (!discarded.empty()) {
        std::string list;
        for (const std::uint64_t seq : discarded) {
          list += (list.empty() ? "" : ",") + std::to_string(seq);
        }
        line.raw("discarded", "[" + list + "]");
      }
      if (ignored.empty()) {
        line.null("ignored");
      } else {
        line.str("ignored", ignored);
      }
      log_line(c, line.take());
#endif
      return;
    }
  }
}

void Hub::handle_input_echo(Conn &c, const ControlMessage &message, const LiveEvent &event,
                            std::uint64_t frame) {
  if (!c.input_echo) {
    protocol_error(c, "input_echo without its grant", frame, event.t_ns);
    return;
  }
  if (c.state != State::Streaming) {
    protocol_error(c, "input_echo before the stream started", frame, event.t_ns);
    return;
  }
  // The control belongs to the connection it arrived on: another stream's ID changes nothing.
  const char *ignored = nullptr;
  if (message.stream_id != c.s.stream_id) {
    ignored = "stream-id";
  } else if (message.run == 0) {
    c.echo.reset();
  } else if (message.run == c.echo_last_run) {
    ignored = "stale";  // the active run again, or a stopped run reused: no second ready
  } else {
    // A new positive run replaces the previous run and its tags.
    c.echo = std::make_unique<InputEcho>();
    c.echo->run = message.run;
    c.echo_last_run = message.run;
  }
#if SCENEWIRE_DEV_PATHS
  Line line;
  line.num("frame", frame)
      .num("t_us", event.t_ns / 1000)
      .str("event", "input_echo")
      .num("run", message.run);
  if (ignored == nullptr) {
    line.null("ignored");
  } else {
    line.str("ignored", ignored);
  }
  log_line(c, line.take());
#else
  (void)ignored;
#endif
}

void Hub::expire_input_echo(Conn &c, std::uint64_t now_ns) {
  auto &entries = c.echo->entries;
  while (!entries.empty() && now_ns > entries.front().marked_ns &&
         now_ns - entries.front().marked_ns > kInputEchoRetainNs) {
    entries.pop_front();
  }
}

void Hub::mark_input_applied(const std::string &stream_id, std::uint64_t run, std::uint64_t seq,
                             bool verified, std::uint64_t now_ns) {
  if (run == 0 || seq == 0 || seq > kMaxInteger) {
    return;
  }
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.state != State::Streaming || c.echo == nullptr || c.s.stream_id != stream_id) {
      continue;
    }
    if (c.echo->run != run) {
      return;  // a stale run
    }
    expire_input_echo(c, now_ns);
    auto &entries = c.echo->entries;
    for (const InputEcho::Entry &held : entries) {
      if (held.seq == seq) {
        return;  // delivered IDs are distinct
      }
    }
    if (entries.size() >= kInputEchoMaxIds) {
      entries.pop_front();
    }
    InputEcho::Entry added;
    added.seq = seq;
    added.verified = verified;
    added.after_frame = frame_;
    added.marked_ns = now_ns;
    entries.push_back(added);
    return;
  }
}

Hub::InputEchoView Hub::input_echo_view(std::uint32_t conn_id) const {
  InputEchoView view;
  const auto it = conns_.find(conn_id);
  if (it == conns_.end() || it->second->echo == nullptr) {
    return view;
  }
  const InputEcho &echo = *it->second->echo;
  view.allocated = true;
  view.run = echo.run;
  view.ids = echo.entries.size();
  view.ready_sent = echo.ready_sent;
  return view;
}

bool Hub::wants_snapshot(std::uint64_t frame, std::uint64_t now_ns) const {
  if (presentation_changing_) return false;
  const bool ignore_credit =
      config_.ignore_credit_frame != 0 && frame >= config_.ignore_credit_frame;
  const bool stale_coalesce =
      config_.stale_coalesce_frame != 0 && frame >= config_.stale_coalesce_frame;
  const bool overrun =
      config_.window_overrun_frame != 0 && frame >= config_.window_overrun_frame;
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (c.state == State::AwaitHello && c.hello_received) {
      return true;
    }
    if (c.state != State::Streaming) {
      continue;
    }
    // G6r: under rate control, credit alone is not enough -- a tick must also be due. The
    // stale-coalesce clause is unaffected by pacing: it needs a snapshot to keep as the pending
    // target the moment one is missing, independent of whether a send would currently be due.
    // Use the same credit decision as publication, including an active RTT drain.
    const bool credit = c.window_slots > 2
                            ? c.has_credit()
                            : c.credit;
    if ((credit || ignore_credit || overrun) && (ignore_credit || tick_due(c, now_ns))) {
      return true;
    }
    if (stale_coalesce && c.stale == nullptr) {
      return true;
    }
  }
  return false;
}

bool Hub::has_viewer() const {
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (c.state == State::Streaming || (c.state == State::AwaitHello && c.hello_received)) {
      return true;
    }
  }
  return false;
}

std::size_t Hub::viewer_count() const {
  std::size_t count = 0;
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (c.state == State::Streaming || (c.state == State::AwaitHello && c.hello_received)) {
      ++count;
    }
  }
  return count;
}

rs::item_meta::Request Hub::item_meta_union() const {
  rs::item_meta::Request out;
  std::uint32_t fields = 0;
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    if (c.state == State::Closed || c.meta_grant == nullptr) {
      continue;
    }
    fields |= c.meta_grant->field_bits();
    for (const auto *pair : {&c.meta_grant->groups, &c.meta_grant->meta_keys}) {
      std::vector<std::string> &into = pair == &c.meta_grant->groups ? out.groups : out.meta_keys;
      for (const std::string &name : *pair) {
        if (std::find(into.begin(), into.end(), name) == into.end()) {
          into.push_back(name);
        }
      }
    }
  }
  for (int i = 0; i < rs::item_meta::kFieldCount; ++i) {
    if ((fields & rs::item_meta::field_bit(i)) != 0) {
      out.fields.push_back(rs::item_meta::kFieldNames[i]);
    }
  }
  return out;
}

void Hub::note_pending_age(Conn &c, std::uint64_t frame, std::uint64_t now_ns) {
  c.s.max_pending_frames =
      std::max(c.s.max_pending_frames, frame - std::min(frame, c.pending_since_frame));
  c.s.max_pending_age_us = std::max(
      c.s.max_pending_age_us, (now_ns - std::min(now_ns, c.pending_since_ns)) / 1000);
}

bool Hub::deliver(Conn &c, const std::vector<std::uint8_t> &message, bool send,
                  const std::vector<std::uint8_t> *wire) {
#if SCENEWIRE_DEV_PATHS
  if (c.tap != nullptr) {
    // P3-SP: flushed once per frame callback (flush_taps), not per message. W11t: the tap holds
    // the uncoded message, so it stays a valid stream on a coded connection.
    std::fwrite(message.data(), 1, message.size(), c.tap);
  }
#endif
  c.s.max_message_sent = std::max<std::uint64_t>(c.s.max_message_sent, message.size());
  if (!send) {
    return true;
  }
  const std::vector<std::uint8_t> &out = wire != nullptr ? *wire : message;
  if (wire != nullptr) {
    ++c.s.coded_messages;
    c.s.coded_input_bytes += message.size();
    c.s.coded_wire_bytes += wire->size();
  }
  c.s.bytes_sent += out.size();
#if SCENEWIRE_DEV_PATHS
  const std::uint64_t t0 = monotonic_ns();
  const bool ok = transport_->send_binary(c.id, out);
  enqueue_hist_.add((monotonic_ns() - t0) / 1000);  // Q3d enqueue_us (G6r)
  return ok;
#else
  return transport_->send_binary(c.id, out);
#endif
}

void Hub::advance_schedule(Conn &c, std::uint64_t now_ns) {
  if (config_.publish_period_ns == 0) {
    return;
  }
  if (!c.schedule_started) {
    c.schedule_started = true;
    c.t0_ns = now_ns;
    c.next_due_ns = now_ns + config_.publish_period_ns;
    return;
  }
  // The next due tick is the first multiple-of-P step strictly after `now`, anchored at the old
  // next_due_ns (on the current period's grid) rather than recomputed from scratch
  // against raw `now`. Anchoring at next_due_ns (not `now`) matters when a send fires slightly
  // *early*, inside tick_due()'s slack window: `now` can then be a hair before next_due_ns, and
  // a naive "t0 + (floor((now - t0)/P) + 1)*P" recomputation floors back down to the tick just
  // serviced instead of advancing past it, double-firing on the very next callback. Anchoring at
  // next_due_ns sidesteps that: when `now` is still before it (the early/on-time case), one
  // period is simply added; when `now` is at or past it (credit blocked for a while, the late
  // case), the step jumps straight to the first tick after `now`, skipping every missed one in
  // between -- "never burst" (Q3c).
  std::uint64_t steps = 1;
  if (now_ns >= c.next_due_ns) {
    steps = (now_ns - c.next_due_ns) / config_.publish_period_ns + 1;
  }
  c.next_due_ns += steps * config_.publish_period_ns;
}

Hub::Job &Hub::batch_job(Conn &c) {
  if (c.job == nullptr) {
    auto job = std::make_unique<Job>();
    job->conn = &c;
    job->form = c.form.get();
    batch_.push_back(std::move(job));
    c.job = batch_.back().get();
  }
  return *c.job;
}

std::uint32_t Hub::on_http_get([[maybe_unused]] const std::string &hash, std::uint16_t status,
                              std::uint64_t bytes, [[maybe_unused]] std::uint64_t t_ns,
                              [[maybe_unused]] std::uint64_t frame, bool preflight) {
  sync();
  // With one receiver, the GET is its own (max_clients 1, today's default). With more than one
  // open connection (GRC_LIVE_MAX_CONNECTIONS > 1, G6r/D13), which receiver asked for it is
  // ambiguous, so it is counted at the host level only (the caller's ServingSummary) and no
  // connection's summary or live log gains a line for it.
  Conn *streaming = nullptr;
  std::size_t open = 0;
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.state != State::Closed) {
      ++open;
      if (streaming == nullptr || c.s.connection > streaming->s.connection) {
        streaming = &c;
      }
    }
  }
  if (streaming == nullptr || open > 1) {
    return 0;
  }
  Conn &c = *streaming;
  if (preflight) {
    ++c.s.preflights;
  } else {
    ++c.s.http_gets;
    if (status == 200) {
      c.s.http_bytes += bytes;
    } else {
      ++c.s.http_errors;
    }
  }
#if SCENEWIRE_DEV_PATHS
  log_line(c, Line()
                  .num("frame", frame)
                  .num("t_us", t_ns / 1000)
                  .str("event", preflight ? "preflight" : "http-get")
                  .str("hash", hash)
                  .num("status", status)
                  .num("bytes", bytes)
                  .take());
#endif
  return c.s.connection;
}

}  // namespace rs2
}  // namespace grc
