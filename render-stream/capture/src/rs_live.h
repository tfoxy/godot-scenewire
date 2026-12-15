// Live delivery (render-stream/2): per-connection
// credit-based delivery over a WebSocket transport, the receiver control-message parser, the
// per-connection live log and tap, and the live summary
// (protocol/render-stream-2.md "Live transport").
//
// Resources (inline or over HTTP): every live connection declares the
// configured policy (the caller's session template): payloads of at most `inline_max_bytes` go
// in band as `resource` records -- before a transaction goes out, each `ok` image hash of its
// snapshot that this connection has not carried yet and that is small enough is sent as one
// resource record per binary message, in the same credit window, in table (id) order; a resource
// record larger than the message cap is `message-too-large` like a transaction; a resync keeps
// what the connection already carried, a new connection carries everything again -- and every
// larger payload is fetched by the receiver over HTTP (`fetch: "http"`) from the same listener.
// `carried` is never pruned: render-stream-2.md's resource-duplicate rule ("each hash at most
// once" per stream) makes that a correctness requirement, not an oversight (confirmed the hard
// way: a hash that recurs, such as a mesh surface's periodic pose, must
// never be carried a second time), so a long-running connection's set holds one entry per
// distinct hash it has ever sent, for its whole life. Since P3-SP every connection's set lives in
// one host-wide CarriedIndex (rs_carried.h: one compact entry per hash, a bit per connection).
//
// render-stream/11 (W11b, render-stream-11.md "Resource retention: the carried set"): a /11
// connection keeps no carried set. Its records before a target T are inline(T) \ inline(B), B the
// last snapshot it sent (rs2_diff.h records_before: property L2), a function of (B, T) alone, so
// connections in lockstep share the record list and its encodes like the transaction itself. The
// host-wide CarriedIndex serves /6-/10 connections only. Dynamic mesh surfaces travel inside the
// transaction (`mesh_u8`) and take no record.
//
// Shared publication: the published snapshot is held once
// (shared_ptr) by every connection whose base or pending target it is, never copied per
// connection. Within one frame callback, connections that send the same transaction (the same
// base snapshot, the same target, the same version) share its diff and encode: the first one forms
// it, the others re-stamp only the meta's leading seq/frame/encoding/base_seq, so every connection
// still gets exactly the bytes it would get alone. Inline resource records are encoded once per
// hash per callback, and each target's payload hashes are looked up once.
// The hub does not serve HTTP itself: it reports what each connection pins (the payloads of its
// base, the last transaction sent on it; base_payloads()) so the caller's ServedResources
// (rs_resource_store.h) keeps them servable until the next transaction, and it attributes every
// GET the server answered to the connection streaming at the time (on_http_get).
//
// Engine-free and transport-agnostic: the Hub drives an abstract LiveTransport (production:
// ServerTransport over grc::live::Server, rs_ws.h; tests: a fake), and takes snapshots that the
// caller already formed (entry.cpp: the publisher's one published copy per frame). Everything
// here runs on the main thread, at the frame callback; nothing blocks on a socket (the transport
// only enqueues).
//
// Delivery, per connection (Q4 "Per-connection state", "Frame callback"):
//   await-hello  nothing is sent before the receiver's `hello`; at the first frame callback after
//                it, the magic + session record (one message) and seq 1 (full) go out.
//                No hello within the hello timeout -> error `hello-timeout`, close 1002.
//   streaming    one transaction in flight at most: a transaction is formed and sent only at a
//                frame callback that holds credit, as a patch against the last one sent (or full
//                after a resync). Credit returns when an `ack` with the declared credit stage and
//                the in-flight seq arrives, or a `resync` for the in-flight seq (which also makes
//                the next transaction full). Other acks feed timing only. Without credit, a
//                mirror change since the last send marks the connection `pending` and counts one
//                `coalesced` callback; the pending target is the mirror itself, never a queued
//                copy, so obsolete targets are never serialized. At most one target is pending
//                per connection (`pending` is a flag, not a queue); the frame and time it became
//                pending are kept, so the log and the summary carry the oldest pending target's
//                age (G1d). When credit returns, the next transaction is formed from the
//                newest state at that callback.
//   closed       after a close from either side; nothing more is sent or logged.
// A transaction larger than min(hello.inbound_buffer_bytes, max_message_bytes) is the error
// `message-too-large` and close 1009. A malformed or out-of-order control message is the error
// `protocol` and close 1002 (the close reason repeats the error's reason, since a Godot client may
// never read a text message that arrives together with the close frame). At finish (shutdown or
// disarm) every streaming connection gets its end record whether or not it holds credit; the
// receiver closes after reading it, and close_open() closes whatever is left with 1000.
//
// Rate control: GRC_PUBLISH_FPS configures LiveConfig::
// publish_period_ns (0 = uncapped, today's behaviour: a transaction at every frame callback that
// holds credit). With a target, connection c publishes at tick k, due at t0 + k*P (P = the
// period, t0 the connection's first send). A due tick without credit stays due (never advances
// the schedule) and is counted in ticks_credit_blocked; a due tick with credit sends and advances
// the schedule to the next tick after "now" (skipping any missed ticks -- never bursting to catch
// up); a callback with credit but no tick due counts as frames_rate_idle and sends nothing. File
// sinks are untouched by this: they are a separate Publisher (entry.cpp), not a Hub connection.
//
// Multi-connection admission (D13, G6r): GRC_LIVE_MAX_CONNECTIONS (entry.cpp, ServerConfig::
// max_clients) is the actual admission limit -- a connection beyond it never reaches the Hub (the
// transport refuses the WebSocket upgrade with 503). The Hub already keeps every connection's
// delivery state independently (conns_, a map), so nothing here changes for N > 1 connections
// except GET attribution (on_http_get): with more than one connection open, a resource GET is
// not attributable to a specific receiver (D13 "HTTP GETs are counted per host, not attributed"),
// so it is counted at the host level only (the caller's ServingSummary) and no connection's
// summary or live log gains a line for it.
//
// Sabotages handled here:
//   drop-message    the first transaction formed at a frame >= the sabotage frame is encoded,
//                   logged and written to the tap but not sent, and its credit is restored at
//                   once, so the next transaction reaches the receiver with a seq gap. (The
//                   contract says "at exactly that frame"; a transaction is only formed at a
//                   frame that holds credit, so "exactly" would make the sabotage depend on the
//                   credit phase.)
//   ignore-credit   from the sabotage frame on, a transaction is formed and sent at every
//                   frame callback while streaming, credit or not: several in flight at once.
//   stale-coalesce  from the sabotage frame on, the first missed target (the snapshot of
//                   the first callback that coalesced since the last send) is kept, and when
//                   credit returns that copy is sent instead of the newest state, labelled with
//                   the current frame. The next transaction patches from it to the newest state.
//                   At window w >= 2 (G7q) a send made while that stale send still holds its slot
//                   repeats the stale copy (labelled stale_from too), so a receiver that folds
//                   them into one apply still draws the stale state, as at window 1; the next
//                   send after its credit patches to the newest state.
//   window-overrun  (G7q, a listener sabotage: entry.cpp, LiveConfig::window_overrun_frame) from
//                   the sabotage frame on, a connection whose window is full still sends at every
//                   due tick past w_eff (rate control still applies, unlike ignore-credit).
//                   Each such send counts in sent_without_credit; once the grant is full it
//                   takes the newest window slot from the oldest seq.
//
// Files, when a tap directory is configured (GRC_LIVE_TAP_DIR):
//   stream-<connection>.rs2   the exact bytes of every binary message formed for that connection
//                             (sent, or dropped by the sabotage), in order: a valid stream.
//   live-<connection>.jsonl   one line per frame callback while the connection exists, plus
//                             event lines (open, hello, ack, resync, close, error, resource and,
//                             since G2c2, http-get).
// render-stream/7: every connection speaks the version
// its WebSocket subprotocol chose (LiveEvent::subprotocol): `render-stream.7` makes it a /7
// connection, anything else the template's version (/6 in production). Its version drives its
// session record (magic, protocol string, `publication.credit_window`), the protocol its hello must
// announce, and the hello's shape (parse_control). One published snapshot per frame still serves
// every connection; records past the session are byte-identical between /6 and /7. On a /7
// connection:
//   - token: when LiveConfig::auth_token is set (a `resources.auth: "bearer"` session; the
//     upgrade itself is not bearer-checked at /7, rs_ws.h), a hello whose `token` is null or
//     differs (constant time) is the error `unauthorized` and close 1008 with reason
//     `unauthorized`; nothing was sent before it and nothing is after. The hello line of the live
//     log carries every hello key except `token`, plus `token_ok`. The token-ignored sabotage
//     (LiveConfig::token_ignored) skips the refusal; `token_ok` still records the comparison.
//   - window: the host grants w = min(credit_window, LiveConfig::credit_window_max,
//     kHostCreditWindow) and declares it as the session's `publication.credit_window`.
//     GRC_LIVE_CREDIT_WINDOW_MAX defaults to 8; below /18 hellos still ask at most 2.
//   - window w (G7q; render-stream-7.md "Credit with window w"): up to w sent transactions hold a
//     window slot each; a callback below the effective window (and, under rate control, due) sends.
//     At /18 the effective window is ceil(srtt / host period) + 1, clamped to [min(2,w),w].
//     Both measurements use EWMA alpha 1/8. Before a credit RTT sample it is min(2,w).
//     Each transaction is still a patch against the last one sent, so a receiver applies them in
//     order, possibly several in one frame. Each slot returns on its own seq's credit-stage ack
//     (acks are per seq, as at window 1), or on a resync for it, which also frees every later
//     slot (the receiver ignores patches until the full transaction the resync forces; the live
//     log's resync line lists them as `discarded`). Pins cover every in-flight transaction's
//     payloads (base_payloads), not only the last sent's. A windowed connection's frame lines
//     add `in_flight_seqs` (every slot, oldest first; `in_flight` stays the newest). Window 1 is
//     byte for byte the delivery above (test/rs_live_window_test.cpp's pinned transcripts).
// A /6 connection is byte for byte what it was before G7n.
//
// Formation: the frame callback
// decides everything that is frame-paired (which connections send, the target, the base, seq and
// frame, credit, the window, rate ticks, pins, the below-/11 carried marks) and queues one job per
// sending connection. A job forms what that decision implies -- the /11 record plan, the resource
// records, the transaction (make_full / make_patch, encode_transaction, or a re-stamp of a
// lockstep connection's bytes), the live coding (zstd) -- and hands every message to the
// transport in the hub's order: the session message (a connection's first), its resource records,
// then its transaction. The jobs of one callback run in submission order, so the P3-SP memo is
// the job runner's: a second lockstep connection's job finds the first one's bytes. Published
// states are immutable (HC4a/HC4b), so a job reads its base and target without a lock; it touches
// no hub state but the memo and its connection's FormState (the coding prefix and, W13b, the
// /13 predictor), and reports what it did (counters, live-log lines, a too-large
// error) in the job itself. The frame callback's thread completes the jobs (`sync()`, at every
// later entry point: the next event, frame, finish, GET or summary), applying the counters and
// writing the live log in the order a synchronous hub would have written it. LiveConfig::
// formation chooses where jobs run: Inline (at the end of the frame callback, on its thread: the
// tests' default) or Thread (one encode thread: entry.cpp's default, GRC_HC_FORMATION=inline
// selects Inline). The wire is byte-identical either way; only when the bytes leave differs.
#ifndef GRC_RS_LIVE_H
#define GRC_RS_LIVE_H

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <string>
#include <vector>

#include "rs13_predict.h"
#include "rs2_snapshot.h"
#include "rs_captured.h"
#include "rs_flipbooks.h"
#include "rs_texture_preview_demand.h"
#include "rs_carried.h"
#include "rs_hints.h"
#include "rs_dev_paths.h"
#if SCENEWIRE_DEV_PATHS
#include "rs_histogram.h"
#endif
#include "rs_item_meta.h"
#include "rs_live_coding.h"

namespace grc {

namespace live {
class Server;
struct Event;
}  // namespace live

namespace rs2 {

// ----------------------------------------------------------------------------- control messages

enum class AckStage : std::uint8_t { Received, Applied, Submitted };
const char *to_wire(AckStage stage);

enum class ControlType : std::uint8_t { Hello, Ack, Resync, Error };

// One parsed control message (render-stream-1.md "Live transport", unchanged at /2 except for the
// hello's protocol string). Only the fields of `type`
// are meaningful.
struct ControlMessage {
  ControlType type = ControlType::Hello;
  // hello
  std::string protocol;
  std::string receiver;
  AckStage credit_stage = AckStage::Submitted;  // received is never a valid credit stage
  std::uint64_t inbound_buffer_bytes = 0;
  // hello, /7 only (render-stream-7.md "Hello"). Parsing only -- no Hub
  // behaviour reads these yet.
  std::string receiver_kind;  // "native" | "web-export" | "gsw-canvas"
  std::uint64_t credit_window = 1;
  bool has_token = false;  // false -> the hello's "token" was null
  std::string token;       // 64 lowercase hex when has_token
  bool has_manifest_sha256 = false;
  std::string manifest_sha256;  // 64 lowercase hex when has_manifest_sha256
  std::uint64_t presentation_backing_w = 0;
  std::uint64_t presentation_backing_h = 0;
  std::uint64_t presentation_css_w = 0;
  std::uint64_t presentation_css_h = 0;
  std::uint64_t dpr_milli = 0;
  // hello, /9 only (render-stream-9.md "Hello"): comma lists matching ^[a-z0-9]+(,[a-z0-9]+)*$,
  // at most 96 chars. Parsing only -- no Hub behaviour reads them
  // until a delivery increment does.
  std::string texture_encodings;
  std::string gpu_formats;
  // hello, /11 only, optional (W11t, render-stream-11.md "As built (W11t)"): the live codings the
  // receiver decodes, in its preference order (^[a-z0-9-]+(,[a-z0-9-]+)*$, <= 96 chars). Absent:
  // none, so the connection stays uncoded.
  bool has_live_coding = false;
  std::string live_coding;
  // hello, /13 only, optional: the identity the viewer
  // asks for. Absent: not asked (the hello is byte for byte a no-extension client's).
  bool client_tweens = false;
  std::optional<PreviewGrant> loading_previews;
  bool client_flipbooks = false;
  bool has_item_meta = false;
  rs::item_meta::Request item_meta;
  // ack, resync
  std::string stream_id;
  std::uint64_t seq = 0;
  // ack
  AckStage stage = AckStage::Received;
  std::uint64_t t_us = 0;
  // resync, error
  std::string reason;
  // error
  std::string detail;
};

// Parses one control message: a flat JSON object (no nesting, no arrays, no booleans, no null,
// no floats), whose keys -- in any order, each exactly once -- are exactly the documented keys of
// its `type`; numbers are non-negative integers <= 2^53 - 1. Whitespace between tokens is
// allowed. `stream_id` is 32 lowercase hex; `seq` >= 1; `credit_stage` is submitted or applied;
// `stage` is received, applied or submitted. Accepts the host's own `error` too (so the golden
// error message parses), although the host treats one arriving from a receiver as a protocol
// error. Returns false with *error set on anything else.
// `version` (G4e2) selects the hello protocol a receiver must announce: "render-stream/2" (the
// default, golden-2's control vectors), "render-stream/3" (render-stream-3.md "Live transport")
// or "render-stream/4" (render-stream-4.md "Live transport").
// At ProtocolVersion::V7 (and V8, whose live transport is /7's) the hello has nine more keys (render-stream-7.md "Hello"):
// `receiver_kind`, `credit_window`, `token`, `manifest_sha256` and five presentation
// integers; `token`/`manifest_sha256` may be JSON `null`, the only place this parser accepts it.
// ID3: `v2_at_13` is the sabotage that accepts item_meta v2's fields below /14.
bool parse_control(const std::string &text, ControlMessage *out, std::string *error,
                   ProtocolVersion version = ProtocolVersion::V2, bool v2_at_13 = false);

// {"type":"error","reason":<reason>,"detail":<detail>}, compact, keys in that order.
std::string encode_error(const std::string &reason, const std::string &detail);

// ----------------------------------------------------------------------------- transport

// What the Hub needs from a WebSocket server. Every call must return without blocking.
class LiveTransport {
 public:
  virtual ~LiveTransport() = default;
  virtual bool send_binary(std::uint32_t conn, std::vector<std::uint8_t> message) = 0;
  virtual bool send_text(std::uint32_t conn, std::string message) = 0;
  virtual void close(std::uint32_t conn, std::uint16_t code, std::string reason) = 0;
  // Bytes enqueued and not yet written to the socket, and the connection's high-water mark.
  virtual std::uint64_t queued_bytes(std::uint32_t conn) const = 0;
  virtual std::uint64_t max_queued_bytes(std::uint32_t conn) const = 0;
};

// grc::live::Server (rs_ws.h) as a transport on its own. The capture's production transport is
// the CarrierSet (rs_carrier_set.h, CAR1), whose `ws` carrier is this server; this adapter remains
// for test hosts (rs_live_host).
class ServerTransport : public LiveTransport {
 public:
  explicit ServerTransport(live::Server *server) : server_(server) {}
  bool send_binary(std::uint32_t conn, std::vector<std::uint8_t> message) override;
  bool send_text(std::uint32_t conn, std::string message) override;
  void close(std::uint32_t conn, std::uint16_t code, std::string reason) override;
  std::uint64_t queued_bytes(std::uint32_t conn) const override;
  std::uint64_t max_queued_bytes(std::uint32_t conn) const override;

 private:
  live::Server *server_;
};

// ----------------------------------------------------------------------------- hub

// The largest /18 credit window. Older hellos remain limited to 1..2.
// GRC_LIVE_CREDIT_WINDOW_MAX caps the grant (default 8); a hello asking 1 is still granted 1.
inline constexpr std::uint64_t kHostCreditWindow = 8;

// The subprotocol that makes a connection /7 (render-stream-7.md "Live transport").
inline constexpr const char *kSubprotocolV7 = "render-stream.7";
// The subprotocol that makes a connection /8 (render-stream-8.md "Live transport"):
// /7's live transport with /8's session and tables. Opt-in; no receiver offers it by default.
inline constexpr const char *kSubprotocolV8 = "render-stream.8";
// The subprotocol that makes a connection /9 (render-stream-9.md "Live transport"):
// /8's live transport with /9's hello keys `texture_encodings` and
// `gpu_formats`. Opt-in (GRC_STREAM_VERSION=9); no receiver offers it yet.
inline constexpr const char *kSubprotocolV9 = "render-stream.9";
// The subprotocol that makes a connection /10 (render-stream-10.md "Live transport"): /9's live
// transport and hello with /10's session and items. Opt-in (GRC_STREAM_VERSION=10).
inline constexpr const char *kSubprotocolV10 = "render-stream.10";
// The subprotocol that makes a connection /11 (render-stream-11.md "Live transport"): /10's live
// transport and hello under render-stream/11, with /11's carried-set rules, dynamic mesh surfaces
// and stable content_version. Opt-in (GRC_STREAM_VERSION=11).
inline constexpr const char *kSubprotocolV11 = "render-stream.11";
// PM5 (render-stream-12.md): /11's live transport under render-stream/12.
inline constexpr const char *kSubprotocolV12 = "render-stream.12";
// W13b (render-stream-13.md "As built (W13b)"): /12's live transport under render-stream/13, the
// predicted blocks coded per connection (FormState's rs13::Predictor). Opt-in
// (GRC_STREAM_VERSION=13).
inline constexpr const char *kSubprotocolV13 = "render-stream.13";
// ID3 (render-stream-14.md): /13's live transport under render-stream/14 (item_meta v2).
inline constexpr const char *kSubprotocolV14 = "render-stream.14";
// render-stream-15.md: /14's live transport under render-stream/15 (resource hints, size
// override). Opt-in (GRC_STREAM_VERSION=15).
inline constexpr const char *kSubprotocolV15 = "render-stream.15";
// VS2 (render-stream-16.md "Who speaks /16"): /15's live transport under render-stream/16
// (viewport surfaces). Opt-in (GRC_STREAM_VERSION=16), listed alone.
inline constexpr const char *kSubprotocolV16 = "render-stream.16";
inline constexpr const char *kSubprotocolV17 = "render-stream.17";
// /18 retains /16 grammar and widens only the credit-window range.
inline constexpr const char *kSubprotocolV20 = "render-stream.20";
inline constexpr const char *kSubprotocolV21 = "render-stream.21";
inline constexpr const char *kSubprotocolV22 = "render-stream.22";
inline constexpr const char *kSubprotocolV23 = "render-stream.23";
inline constexpr const char *kSubprotocolV24 = "render-stream.24";
inline constexpr const char *kSubprotocolV19 = "render-stream.19";
inline constexpr const char *kSubprotocolV18 = "render-stream.18";

// HC5: where a frame callback's formation jobs run (rs_live.h header, "Formation").
enum class Formation : std::uint8_t { Inline, Thread };

// The formation a default-constructed LiveConfig gets (Inline unless set). The test binaries set
// Thread to run every hub test through the encode thread (with formation_wait).
Formation default_formation();
bool default_formation_wait();
void set_default_formation(Formation formation, bool wait);

struct LiveConfig {
  std::uint64_t max_message_bytes = 16u << 20;  // GRC_LIVE_MAX_MESSAGE_BYTES
  std::uint64_t hello_timeout_ms = 5000;        // GRC_LIVE_HELLO_TIMEOUT_MS
  std::string tap_dir;                          // GRC_LIVE_TAP_DIR; empty: no tap, no log
  // GRC_PUBLISH_FPS (D8, Q3c, G6r): 0 = uncapped (every frame callback that holds credit, today's
  // behaviour, byte for byte); otherwise the steady-clock period between ticks, 1e9 / target_fps
  // ns (target_fps 1..240). Live connections only -- a Publisher file sink never rate-limits.
  std::uint64_t publish_period_ns = 0;
  std::uint64_t publish_target_fps = 0;  // 0 when uncapped; reported in the summary only
  // Sabotage frames; 0 disables each.
  std::uint64_t drop_message_frame = 0;
  std::uint64_t ignore_credit_frame = 0;   // G1d
  std::uint64_t stale_coalesce_frame = 0;  // G1d
  // W11b (render-stream-11.md "Sabotage kinds"): `keep-carried` -- a /11 connection keeps /10's
  // lifelong carried set (rs2_diff.h RecordPlanner), so a hash that returns is never re-carried.
  bool keep_carried = false;
  // PM1 (render-stream-11.md "As built (PM1)" rule 11): `perturb-instance` -- from this frame on,
  // a /11 connection's encoder adds 1.0 to the first multimesh buffer float it writes (0: off).
  std::uint64_t perturb_instance_frame = 0;
  std::uint64_t perturb_seed_frame = 0;  // PM5: sabotage perturb-seed's frame (0: off)
  std::uint64_t window_overrun_frame = 0;  // G7q (a listener sabotage, rs_live.h header)
  // W11t (render-stream-11.md "As built (W11t)"): GRC_LIVE_CODING, the coding a /11 connection
  // gets when its hello offers it (rs_live_coding.h negotiate). Off by default here so that a
  // Hub built without it (the tests that predate W11t) never codes; entry.cpp sets zstd-base.
  rs::live_coding::Coding live_coding = rs::live_coding::Coding::Off;
  // W11t listener sabotage coding-wrong-prefix: from this frame on, the first based transaction
  // whose frame decodes differently against its true base is coded against that base plus one
  // byte, under the true base_seq (0 disables).
  std::uint64_t coding_wrong_prefix_frame = 0;
  // W13b listener sabotage predict-stale (render-stream-13.md "Sabotages"): from this frame on,
  // the first /13 patch is predicted from H2 as if it were H1 (rs13::Predictor::predict_stale),
  // once per host (0 disables). The receiver fails predict-check and resyncs (reason coding).
  std::uint64_t predict_stale_frame = 0;
  // W13r listener sabotages zr-overrun / zr-short-run: with predict_stale_frame, that first patch
  // carries the writer sabotage's tokens (rs13::Predictor::zr_overrun, zr_short_run) instead of a
  // stale prediction. The receiver fails zr-length / zr-noncanonical and resyncs (reason coding).
  rs13::ZrSabotage predict_zr = rs13::ZrSabotage::None;
  // GRC_ITEM_META, the operator's grant (item_meta::k*
  // bits; 0: nobody gets identities, whatever a hello asks). `item_meta_sabotage` is
  // GRC_ITEM_META_SABOTAGE's formation half: in-shared, skip-full or id-off-by-one.
  std::uint32_t item_meta_grant = 0;
  std::string item_meta_sabotage;
  // GRC_LIVE_CREDIT_WINDOW_MAX (1..8, default 8); every grant is also capped at
  // kHostCreditWindow.
  std::uint64_t credit_window_max = kHostCreditWindow;
  // G7n: the session's bearer token (GRC_LIVE_AUTH=token), checked against a /7 hello's `token`;
  // empty: no session auth, a /7 hello's token is not checked (`token_ok` null).
  std::string auth_token;
  bool token_ignored = false;  // G7n sabotage token-ignored: a wrong /7 token is not refused.
  // HC5: the formation jobs' thread. `formation_wait` (tests) makes each frame callback wait for
  // its own jobs and complete them before it returns, so a test reads the transport at once.
  Formation formation = default_formation();
  bool formation_wait = default_formation_wait();
  // HC5 sabotage `reorder` (GRC_HC_SABOTAGE=reorder, a test knob, never on the wire): from this
  // frame on, a job sends its transaction before its resource records (0: off).
  std::uint64_t reorder_frame = 0;
};

// One connection's transport-level event, as the caller drains it from the server. `t_ns` is
// steady_clock nanoseconds when the I/O thread observed it.
struct LiveEvent {
  enum Kind { Opened, Text, Closed } kind = Opened;
  std::uint32_t conn = 0;
  std::string text;
  std::uint16_t code = 0;
  std::string reason;
  std::uint64_t t_ns = 0;
  // Opened only (G7n): the subprotocol the upgrade chose ("" in tests that predate G7n: the
  // template's version) and the upgrade's Origin ("" when it carried none).
  std::string subprotocol;
  std::string origin;
  // Opened only: the carrier's name ("ws", ...), logged on the
  // connection's `open` line; "" (tests, a bare Server) logs no `carrier` key.
  std::string carrier;
};
LiveEvent to_live_event(const live::Event &event);

// min / median / p95 / max of a sample set, in microseconds; count 0 means empty.
struct LatencyStats {
  std::uint64_t count = 0;
  std::uint64_t min = 0;
  std::uint64_t median = 0;
  std::uint64_t p95 = 0;
  std::uint64_t max = 0;
};
LatencyStats latency_stats(std::vector<std::uint64_t> samples_us);

// The per-connection summary (report `live.connections[]`, plus the delivery
// counters gate 1c reports).
struct ConnectionSummary {
  std::uint32_t connection = 0;
  std::string stream_id;  // assigned when the connection opens
  std::string receiver;
  std::string credit_stage;  // "" until the hello
  std::uint64_t inbound_buffer_bytes = 0;
  // `version`: the connection's protocol (2..7, from its
  // subprotocol). The rest come from a /7 hello and stay unset ("" / has_hello7 false) on a /6
  // connection or before the hello: receiver_kind, the requested and granted credit window,
  // manifest_sha256 ("" for null), the five presentation integers. `credit_window` is the grant
  // (1 on every /6 connection: one transaction in flight). `origin` is the upgrade's Origin ("" =
  // none). `token_checked`/`token_ok`: whether a token was checked (a bearer session) and the
  // result; a /6 connection on a bearer session passed the upgrade's bearer check, so it is
  // checked and ok. `preflights`: CORS preflights answered while this connection was the only
  // one open (attributed as GETs are, on_http_get).
  std::uint32_t version = 0;
  bool has_hello7 = false;
  std::string receiver_kind;
  std::uint64_t credit_window_requested = 0;
  std::uint64_t credit_window = 1;
  std::string manifest_sha256;
  std::uint64_t presentation_backing_w = 0;
  std::uint64_t presentation_backing_h = 0;
  std::uint64_t presentation_css_w = 0;
  std::uint64_t presentation_css_h = 0;
  std::uint64_t dpr_milli = 0;
  std::string texture_encodings;  // /9 hello; empty otherwise
  std::string gpu_formats;
  std::string origin;
  bool token_checked = false;
  bool token_ok = false;
  std::uint64_t preflights = 0;
  std::uint64_t max_message_bytes = 0;
  std::uint64_t frames_offered = 0;  // frame callbacks while streaming (each offers a target)
  std::uint64_t transactions = 0;    // formed: sent + dropped
  std::uint64_t sent = 0;
  std::uint64_t dropped = 0;
  std::uint64_t full = 0;
  std::uint64_t patch = 0;
  std::uint64_t coalesced = 0;
  // Pending targets (G1d): at most one per connection at any time (`max_pending` is 0 or 1); how
  // many times a target became pending, and the oldest a pending target got before a send
  // replaced it, in host frames and in microseconds of the frame callback's clock.
  std::uint64_t max_pending = 0;
  std::uint64_t pending_episodes = 0;
  std::uint64_t max_pending_frames = 0;
  std::uint64_t max_pending_age_us = 0;
  // Sabotage evidence (G1d): sends made without credit (ignore-credit) and stale copies sent
  // (stale-coalesce). Both stay 0 without the sabotage.
  std::uint64_t sent_without_credit = 0;
  std::uint64_t stale_sent = 0;
  std::uint64_t w_eff = 1;  // current effective credit window
  std::uint64_t srtt_us = 0;  // EWMA of host-clock credit RTT, 0 before the first sample
  std::uint64_t max_in_flight = 0;  // sent seqs whose credit-stage ack had not arrived
  std::uint64_t max_queued_bytes = 0;
  // Rate-control counters; 0 without an explicit publication rate.
  std::uint64_t ticks_due = 0;             // callbacks where the schedule had a tick due
  std::uint64_t ticks_sent = 0;             // due ticks that sent (a subset of `sent`)
  std::uint64_t ticks_credit_blocked = 0;   // due ticks with no credit
  std::uint64_t frames_rate_idle = 0;       // callbacks with credit but no tick due yet
  std::uint64_t max_message_sent = 0;  // the largest binary message formed (magic + session incl.)
  std::uint64_t resyncs = 0;
  std::uint64_t acks[3] = {0, 0, 0};  // received, applied, submitted
  std::uint64_t acks_ignored = 0;     // stale seq or foreign stream_id
  std::uint64_t credits = 0;          // credit returns (acks at the credit stage + resyncs)
  std::uint64_t bytes_sent = 0;       // binary message bytes handed to the transport
  std::uint64_t resource_records = 0;  // G2b2: inline resource records sent (payloads carried)
  std::uint64_t resource_bytes = 0;    // G2b2: their payload bytes
  // the connection's carried-hash set's CURRENT size
  // (not accumulated -- Hub::summaries() fills this fresh from Conn::carried each call), for the
  // perf timeline's first-third/last-third residency comparison.
  std::uint64_t carried_size = 0;
  // P3-SP: transactions this connection sent re-stamped from another connection's encode of the
  // same transaction in the same frame callback (0 for a lone connection).
  std::uint64_t shared_sends = 0;
  // W11t (/11 connections; the summary's `live_coding` object): the hello's offer, the coding
  // the host chose, the coded messages (and how many had a base prefix or came from another
  // connection's encode of the same (base, target) messages in the callback), their uncoded and
  // wire bytes, and the encode time. `wrong_prefix_seq` is the coding-wrong-prefix sabotage's seq.
  bool has_live_coding = false;
  std::string live_coding_offer;
  std::string live_coding = "off";
  std::uint64_t coded_messages = 0;
  std::uint64_t coded_prefixed = 0;
  std::uint64_t coded_shared = 0;
  std::uint64_t coded_input_bytes = 0;
  std::uint64_t coded_wire_bytes = 0;
  std::uint64_t coding_ns = 0;
  std::uint64_t wrong_prefix_seq = 0;
  // W13b (/13 connections; the summary's `predict` object): transactions whose /13 coding this
  // connection formed itself, those it re-stamped from a lockstep connection's coding in the
  // same callback (equal predictor history, equal /12 transaction), the /12 and /13 message bytes
  // of its transactions, the coding time, and the predict-stale sabotage's seq.
  std::uint64_t predict_formed = 0;
  std::uint64_t predict_shared = 0;
  std::uint64_t predict_plain_bytes = 0;
  std::uint64_t predict_bytes = 0;
  std::uint64_t predict_ns = 0;
  std::uint64_t predict_stale_seq = 0;
  // W13f: the connection's predictor history storage (rs13::ReuseStats): states refilled in place
  // and states allocated, over the transactions it formed itself.
  std::uint64_t predict_states_reused = 0;
  std::uint64_t predict_states_made = 0;
  // TAG1 (/13 connections whose hello asked; the summary's `item_meta` object): the request, the
  // grant (empty: refused), the records sent (full, delta), their bytes and rows, the records a
  // lockstep connection's formation gave it, and the deltas skipped as empty.
  bool has_item_meta = false;
  rs::item_meta::Request item_meta_request;
  rs::item_meta::Request item_meta_grant;
  std::uint64_t item_meta_full = 0;
  std::uint64_t item_meta_delta = 0;
  std::uint64_t item_meta_bytes = 0;
  std::uint64_t item_meta_rows = 0;
  std::uint64_t item_meta_shared = 0;
  // G2c2: resource GETs answered while this connection was the one streaming (on_http_get), the
  // bytes of the 200 bodies, and how many were not 200.
  std::uint64_t http_gets = 0;
  std::uint64_t http_bytes = 0;
  std::uint64_t http_errors = 0;
  bool end_sent = false;
  std::int64_t close_code = -1;  // -1: still open
  std::string closed_by;         // "host" | "receiver" | ""
  std::string close_reason;
  std::string error_sent;  // the reason of the one error message sent, if any
  // Host-side ack latency per stage: from the send of a seq to the I/O thread's receipt of that
  // seq's ack; and the credit round trip (send -> credit-returning message).
  LatencyStats ack_latency_us[3];
  LatencyStats credit_rtt_us;
  // Host frames between a send and the frame callback that consumed its credit.
  LatencyStats credit_rtt_frames;
  // G6c: running totals of the two above (count, sum of microseconds, sum of host frames), so a
  // per-second timeline gives the mean credit round trip of any window.
  std::uint64_t credit_rtt_count = 0;
  std::uint64_t credit_rtt_sum_us = 0;
  std::uint64_t credit_rtt_frames_sum = 0;
};

// The live host's HTTP serving totals (G2c2), for the summary's `resources` object: every GET
// the server answered (attributed or not), and the ServedResources totals.
struct ServingSummary {
  std::uint64_t http_gets = 0;
  std::uint64_t http_bytes = 0;
  // G8kz: the bytes that crossed the wire for the same 200s, the coding the host prefers
  // ("off", "zstd" or "gzip": GRC_HTTP_ENCODING's first entry), GETs per coding, and the
  // ServedResources coded-body totals.
  std::uint64_t http_coded_bytes = 0;
  std::string http_encoding = "off";
  // Every coding offered, most preferred first (GRC_HTTP_ENCODING as parsed; empty: off),
  // and the sibling bodies made for the second one (rs_payload_rest.h "Sibling coding"), the
  // requests for one that got the identity (misses), and the GETs that followed its encode.
  std::vector<std::string> http_codings;
  std::uint64_t siblings_made = 0;
  std::uint64_t sibling_misses = 0;
  std::uint64_t sibling_streamed = 0;  // GETs answered by following an encode in progress
  std::uint64_t http_gets_zstd = 0;
  std::uint64_t http_gets_gzip = 0;
  // TDR: the at-rest coding ("identity", "zstd", "gzip"), and the GETs (and carrier requests)
  // that took the identity of a coded body: inflated on the serving thread.
  std::string at_rest = "identity";
  std::uint64_t identity_inflates = 0;
  std::uint64_t identity_inflate_bytes = 0;
  std::uint64_t identity_inflate_ns = 0;
  std::uint64_t http_errors = 0;
  std::uint64_t preflights = 0;       // G7n: OPTIONS answered 204 (not counted in http_gets)
  std::uint64_t origin_rejected = 0;  // G7n: 403s for a foreign Origin, every route
  std::uint64_t pinned = 0;
  std::uint64_t retired = 0;
  std::uint64_t retired_unpinned = 0;
  std::uint64_t retained_max = 0;
  std::uint64_t retained_bytes_max = 0;
  std::uint64_t retained_end = 0;
  std::uint64_t retained_bytes_end = 0;
  std::uint64_t budget_bytes = 0;
  std::string dropped_hash;
  std::string corrupted_hash;
};

// Connection lifecycle notifications run on the hub's main thread. Observers must only queue
// owned data: they must not re-enter the hub, emit engine signals or acquire another lock.
struct ConnEvent {
  enum Kind { Connected, Left } kind = Connected;
  std::uint32_t connection = 0;
  std::uint32_t version = 0;
  std::string carrier;
  std::string origin;
  std::uint16_t code = 0;
  std::string reason;
};

class Hub {
 public:
  // `session_template` is the session every connection's stream starts with; the hub fills
  // `stream` (fresh stream_id, connection n, transport websocket, encoding patch).
  Hub(LiveTransport *transport, LiveConfig config, Session session_template);
  ~Hub();
  void set_observer(std::function<void(const ConnEvent &)> observer) {
    observer_ = std::move(observer);
  }
  Hub(const Hub &) = delete;
  Hub &operator=(const Hub &) = delete;

  // Feeds one transport event, at frame callback `frame` (the caller drains every event first,
  // then calls on_frame for the same callback).
  void on_event(const LiveEvent &event, std::uint64_t frame);

  // HC5: waits for every formation job queued so far and completes them (their counters, live-log
  // lines and errors), in submission order. Every entry point that reads or writes connection
  // state calls it first; entry.cpp also calls it at the top of each frame callback.
  void sync();

  // Hold frame publication and new sessions until the root has finished relayout.
  void begin_presentation_change();
  const Session &session_template() const { return template_; }
  void set_session_template(Session session, std::uint64_t frame);

  // True when on_frame needs a snapshot at callback `frame`/`now_ns`: a connection holds a
  // received hello, or is streaming with credit and (under rate control, G6r) a tick due at
  // `now_ns` (or, under the G1d sabotages, would send without credit or keep a stale copy).
  // `now_ns` is unused when every connection is uncapped (GRC_PUBLISH_FPS=uncapped, the default).
  bool wants_snapshot(std::uint64_t frame, std::uint64_t now_ns) const;

  // HC1: true while a connection has sent its hello or is streaming -- somebody who reads the
  // stream. A connection still awaiting its hello is not a viewer (it names no resource yet).
  rs::tweens::Host &tweens() { return tweens_; }
  const rs::tweens::Host &tweens() const { return tweens_; }
  // Main-thread handoff after publication. No lookup or encode without a granted viewer.
  static constexpr std::size_t kPreviewBytesPerFrame = 64 * 1024;
  static constexpr std::size_t kPreviewRegionsPerHash = 256;
  std::vector<PreviewGrant> preview_grants() const;
  std::size_t retained_preview_count() const;
  bool has_preview_viewer() const;
  bool has_flipbook_viewer() const { return flipbooks_.on(); }
  rs::flipbooks::Host &flipbooks() { return flipbooks_; }
  // Tag distinct producer reductions with their granted maximum; zero serves any fitting grant.
  bool offer_preview(const std::string &hash, PreviewRegion region, std::uint32_t width, std::uint32_t height,
                     const std::vector<std::uint8_t> &rgba, std::uint32_t granted_size = 0);
  using PreviewCounters = rs::PreviewCounters;
  // Read only, main-thread demand from already published connection state. The epoch changes
  // on publication, grant, departure, and outbox handoff; ungranted callbacks cost one branch.
  std::uint64_t preview_demand_epoch() const { return preview_demand_epoch_; }
  const rs::PreviewDemand &preview_demand();
  PreviewCounters &preview_counters() { return preview_counters_; }
  bool has_viewer() const;
  std::size_t viewer_count() const;

  // true while an open connection speaks a version below /11, whose
  // mesh tables name every surface by its SHA-256 (a /11 host then hashes its dynamic surfaces
  // too). Counted from the connection's open, before its hello, so the snapshot of its first
  // transaction already has them.
  bool has_connection_below_v11() const;

  // the union of what the open, granted connections ask
  // (empty: nobody, so the capture resolves nothing), and a counter that moves whenever it may
  // have changed, so the frame callback's check is one compare.
  std::uint64_t item_meta_version() const { return item_meta_version_; }
  rs::item_meta::Request item_meta_union() const;
  // The frame's identities, handed to the formation side with the callback's first job.
  void item_meta_batch(std::shared_ptr<const rs::item_meta::Batch> batch) {
    meta_batches_.push_back(std::move(batch));
  }

  // render-stream-15.md "Resource hints": the host's hint table, read by every frame callback for
  // the /15 connections that have had their first transaction (null: no hints). The table and the
  // sabotage belong to the caller's thread and must outlive the hub's use of them.
  void set_hints(const rs::hints::Table *table, rs::hints::Sabotage sabotage) {
    hints_ = table;
    hint_sabotage_ = sabotage;
  }
  // The hinted sets of the open /15 connections (the hint pins, rs::hints::pinned()).
  void hint_sinks(std::vector<const rs::hints::Sent *> *out) const;
  // One hint the last frame callbacks sent, for the evidence log (drained by the caller).
#if SCENEWIRE_DEV_PATHS
  struct HintEvent {
    std::uint32_t connection = 0;
    std::uint64_t frame = 0;
    bool unhint = false;
    std::string hash;
    rs2::HintCause cause = rs2::HintCause::Create;
    std::uint64_t priority = 0;
  };
  std::vector<HintEvent> take_hint_events() { return std::move(hint_events_); }
#endif
  std::uint64_t hints_sent() const { return hints_sent_; }
  std::uint64_t unhints_sent() const { return unhints_sent_; }

  // One frame callback. `snapshot` is the published state for `frame` (required when
  // wants_snapshot() was true; may be null otherwise); `epoch` the mirror's mutation epoch read
  // before it was copied; `snapshot_ns` its copy time (added to each sending stream's stats).
  void on_frame(std::uint64_t frame, std::uint64_t now_ns, const rs::Captured *snapshot,
                std::uint64_t epoch, std::uint64_t snapshot_ns);
  // P3-SP: the same, with the published snapshot shared rather than copied (the capture's path:
  // the hub keeps it as every sending connection's base without a per-connection copy).
  void on_frame_shared(std::uint64_t frame, std::uint64_t now_ns,
                       std::shared_ptr<const rs::Captured> snapshot, std::uint64_t epoch,
                       std::uint64_t snapshot_ns);

  // Shutdown / disarm: the end record to every streaming connection, credit or not. It does NOT
  // close them: Godot's WebSocketPeer drops every message that arrives in the same poll() as a
  // close frame (wsl_peer.cpp: get_available_packet_count() is 0 once the state is not OPEN, and
  // a clean close clears in_buffer), so a close right behind the end record would hide it. The
  // caller lingers (feeding Closed events) until the receivers close after reading their end
  // record, then close_open() closes the rest with 1000. A connection still awaiting its hello is
  // closed at once. Only the first call does anything; afterwards only Closed events are taken.
  void finish(EndReason reason, std::uint64_t frame, std::uint64_t now_ns);
  // Connections not closed yet.
  std::size_t open_connections() const;
  // LF1 (the window hold, entry.cpp GRC_LIVE_HOLD_WINDOWS): of the streaming connections, those
  // whose newest applied or submitted ack names a host frame before `from` (`lagging`), and how
  // many of those have no free credit slot (`blocked`). With now_ns, preview the next callback's
  // adaptive window: a long hold can lower it before that callback publishes.
  struct HoldView {
    std::size_t lagging = 0;
    std::size_t blocked = 0;
  };
  HoldView hold_view(std::uint64_t from, std::uint64_t now_ns = 0) const;
  // LF1 (the recovery hold, entry.cpp GRC_LIVE_HOLD_RECOVERY_FRAMES): the longest pending episode,
  // in host frames, that a send of the last frame callback ended (0: no send ended one).
  std::uint64_t backlog_sent_frames() const { return backlog_sent_frames_; }
  // Closes every connection still open with 1000 and the finish reason (the end of the linger).
  void close_open(std::uint64_t frame);

  std::vector<ConnectionSummary> summaries() const;
  // render-stream-live-summary/1: {"schema", "connections":[...]} (pretty-printed).
  // `resources`, when given, is written as the summary's `resources` object (G2c2: the host's
  // serving totals, entry.cpp). `publication` (G6r) is always written: {"mode", "target_fps"}
  // from the hub's own LiveConfig (evidence form; not itself a wire field until G6b).
  std::string summary_json(const ServingSummary *resources = nullptr) const;
  std::size_t connections() const { return conns_.size(); }

#if SCENEWIRE_DEV_PATHS
  // Cross-connection histograms for perf.json: the diff and encode costs measured in
  // send_transaction(), and the credit round trip and host-clock staleness (index 1 = applied,
  // index 2 = submitted; index 0 is never populated -- received is never a credit stage).
  const Histogram &diff_histogram() const { return diff_hist_; }
  const Histogram &encode_histogram() const { return encode_hist_; }
  const Histogram &enqueue_histogram() const { return enqueue_hist_; }
  const Histogram &credit_rtt_histogram(AckStage stage) const {
    return credit_rtt_hist_[static_cast<std::size_t>(stage)];
  }
  const Histogram &staleness_histogram(AckStage stage) const {
    return staleness_hist_[static_cast<std::size_t>(stage)];
  }
#endif

  // Pins: the payloads of the last transaction sent on every connection
  // that is not closed (its base), and of every stale-coalesce copy a connection may still send.
  std::vector<const rs::PayloadMap *> base_payloads() const;
  std::vector<const rs::PayloadMap *> held_payloads() const;
  void close_flipbook_viewers(std::uint64_t frame);
  // G2c2: one resource GET the server answered. It is attributed to the connection streaming at
  // the time (one receiver at a time), counted in its summary and logged as an `http-get` event
  // line in its live log. Returns that connection's number, or 0 when none was streaming.
  // `preflight` (G7n): an OPTIONS preflight instead, counted in `preflights` (never `http_gets`)
  // and logged as a `preflight` event line.
  std::uint32_t on_http_get(const std::string &hash, std::uint16_t status, std::uint64_t bytes,
                            std::uint64_t t_ns, std::uint64_t frame, bool preflight = false);

 private:
  enum class State : std::uint8_t { AwaitHello, Streaming, Closed };
  struct Conn;

  Conn *find(std::uint32_t conn_id);
  void handle_text(Conn &c, const LiveEvent &event, std::uint64_t frame);
  void protocol_error(Conn &c, const std::string &detail, std::uint64_t frame, std::uint64_t t_ns);
  // G7n: error `reason` with `detail`, logged, then close `code` with `reason` as its reason.
  void error_close(Conn &c, const std::string &reason, const std::string &detail,
                   std::uint16_t code, std::uint64_t frame, std::uint64_t t_ns);
  void host_close(Conn &c, std::uint16_t code, const std::string &reason);
  void release_closed(Conn &c);
#if SCENEWIRE_DEV_PATHS
  // P3-SP: every open tap and live log, flushed at the end of each frame callback and of finish().
  void flush_taps();
#endif
  // `message` is the uncoded message (what the tap holds); on a coded connection (W11t) `wire` is
  // what is sent instead.
  bool deliver(Conn &c, const std::vector<std::uint8_t> &message, bool send,
               const std::vector<std::uint8_t> *wire = nullptr);
  // W11t: a coded connection's wire bytes for a non-transaction message (memoized by `memo_key`
  // when not empty: a /11 record's hash) and for a transaction (memoized per callback by its
  // uncoded base and target messages and their seqs). Null when the coder failed.
  // HC5: `coded_shared` and `coding_ns` are the caller's counters (a job's, or a connection's).
  std::shared_ptr<const std::vector<std::uint8_t>> coded_plain(
      std::uint64_t *coded_shared, std::uint64_t *coding_ns,
      const std::vector<std::uint8_t> &message, const std::string &memo_key);
  // Decides the next transaction (or, under drop-message, a tapped-only one) and queues its
  // formation in this callback's job for the connection (HC5); the connection's state advances
  // at once. The live log's `sent` object is written when the job completes.
  // `stale_from` (stale-coalesce) is the frame the snapshot was taken at, 0 otherwise.
  // `capture_ns` (G6r Q3c "Staleness") is the frame callback's time the snapshot was captured at
  // -- `now_ns` for a fresh send, or the earlier time it was set aside for a stale-coalesce send.
  void send_transaction(Conn &c, const std::shared_ptr<const rs::Captured> &snapshot,
                        std::uint64_t frame, std::uint64_t now_ns, std::uint64_t epoch,
                        std::uint64_t snapshot_ns, bool first, std::uint64_t capture_ns,
                        std::uint64_t stale_from = 0);
  void note_pending_age(Conn &c, std::uint64_t frame, std::uint64_t now_ns);
  inline std::uint64_t sample_queued_bytes(Conn &c);
#if SCENEWIRE_DEV_PATHS
  void log_frame(Conn &c, std::uint64_t frame, std::uint64_t now_ns, bool credit_before,
                 const std::string &sent_json);
#endif
#if SCENEWIRE_DEV_PATHS
  inline void log_line(Conn &c, const std::string &line);
#endif
  void close_files(Conn &c);

  // Returns true when `now_ns` is at or past a connection's next due tick (G6r); always true
  // with no explicit period or /18 draw cap, or before its schedule has
  // started (its very first send, right after the hello, is never rate-gated).
  inline bool tick_due(const Conn &c, std::uint64_t now_ns) const;
  // Starts (first send) or advances (every later send) a connection's schedule after it sends at
  // `now_ns`. An uncapped connection only records its last publication time.
  void advance_schedule(Conn &c, std::uint64_t now_ns);

  // P3-SP: one frame callback's shared work. HC5: the formation memo is the job runner's.
  struct FormState;  // HC5: a connection's state on the formation side (the coding prefix)
  struct Job;        // HC5: one connection's formation for one frame callback
  struct Memo;       // HC5: the formation memo of one frame callback (P3-SP, W11b, W11t)
  struct Counters;   // HC5: what a job adds to its connection's summary and end stats
  class Former;      // HC5: the encode thread
  Job &batch_job(Conn &c);
  void submit_batch();
  void run_job(Job &job);
  void complete(Job &job);
  bool form_deliver(Job &job, const std::vector<std::uint8_t> &message, bool send,
                    const std::vector<std::uint8_t> *wire);
  std::shared_ptr<const std::vector<std::uint8_t>> form_coded_tx(
      Job &job, const std::shared_ptr<const std::vector<std::uint8_t>> &message);
  // W13b: the /13 message of `plain` (the /12 transaction) on the job's connection: re-stamped
  // from a lockstep connection's coding in this callback, or coded by its predictor. W13p:
  // `predict` is the transaction's typed meta keys (rs13::predict_meta()), so the predictor does
  // not re-read the meta JSON (nullptr: it does).
  std::shared_ptr<const std::vector<std::uint8_t>> form_predicted(
      Job &job, const std::shared_ptr<const std::vector<std::uint8_t>> &plain,
      const rs13::PredictMeta *predict);
  struct TargetRefs;  // a target's payload refs and their CarriedIndex ids
  struct SharedTx;    // an encoded transaction other connections may re-stamp
  struct V11Records;  // W11b: the /11 records before a target, for one (base, target) pair
  struct CodedTx;     // W11t: a coded transaction, for one (base, target) message pair
  struct PredictedTx;  // W13b: a /13 transaction, for one /12 transaction and predictor history
  const TargetRefs &target_refs(const std::shared_ptr<const rs::Captured> &target);
  // PM5: `lower` (a /11 connection of a /12 host) plans on the /11 view of both states.
  const V11Records &v11_records(const std::shared_ptr<const rs::Captured> &base,
                                const std::shared_ptr<const rs::Captured> &target,
                                bool lower = false);

  rs::tweens::Host tweens_;
  rs::flipbooks::Host flipbooks_;
  LiveTransport *transport_;
  LiveConfig config_;
  std::function<void(const ConnEvent &)> observer_;
  Session template_;
#if SCENEWIRE_DEV_PATHS
  Histogram diff_hist_;
  Histogram encode_hist_;
  Histogram enqueue_hist_;
  Histogram credit_rtt_hist_[3];
  Histogram staleness_hist_[3];
#endif
  std::map<std::uint32_t, std::unique_ptr<Conn>> conns_;  // by transport connection id
  std::uint32_t next_connection_ = 1;
  bool drop_done_ = false;
  bool finished_ = false;
  bool presentation_changing_ = false;
  std::uint64_t backlog_sent_frames_ = 0;  // LF1: backlog_sent_frames()
  std::string finish_reason_;
  std::uint64_t frame_ = 0;  // the frame callback being processed (for log lines)
  CarriedIndex carried_;     // P3-SP: every connection's carried hashes
  std::vector<std::unique_ptr<TargetRefs>> frame_targets_;  // the callback's (below /11, main)
  // HC5: the formation side. `memo_` (Memo: P3-SP's shared transactions and below-/11 record
  // encodes, W11b's record plans and /11 record encodes, W11t's coded messages) and
  // `wrong_prefix_done_` belong to whichever thread runs the jobs; `batch_` is the jobs this
  // frame callback is building; `former_` is the encode thread (Formation::Thread only).
  std::unique_ptr<Memo> memo_;
  bool wrong_prefix_done_ = false;
  bool predict_stale_done_ = false;  // W13b: predict-stale acted (once per host)
  // render-stream-15.md: the job's hint and unhint records, after its transaction (or alone).
  void form_hints(Job &job);
  void queue_previews(Conn &c, std::uint64_t frame, std::uint64_t now_ns);
  void form_previews(Job &job);
  using PreviewKey = rs::PreviewKey;
  // Size selects the granted producer result; wire width/height may be smaller.
  struct PreviewValue {
    std::uint32_t width = 0, height = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> bytes;
  };
  std::map<std::string, std::map<PreviewKey, PreviewValue>> previews_;
  std::set<std::string> preview_prune_;
  void prune_previews(const rs::Captured *snapshot);
  PreviewCounters preview_counters_;
  std::size_t preview_viewers_ = 0;
  std::uint64_t preview_demand_epoch_ = 0, preview_demand_cached_epoch_ = ~std::uint64_t(0);
  rs::PreviewDemand preview_demand_;
  const rs::hints::Table *hints_ = nullptr;
  rs::hints::Sabotage hint_sabotage_ = rs::hints::Sabotage::None;
#if SCENEWIRE_DEV_PATHS
  std::vector<HintEvent> hint_events_;
#endif
  std::uint64_t hints_sent_ = 0;
  std::uint64_t unhints_sent_ = 0;
  // TAG1: the job's item_meta record (null when a delta would be empty), and its coded bytes.
  void form_item_meta(Job &job, bool full, std::shared_ptr<const std::vector<std::uint8_t>> *record,
                      std::shared_ptr<const std::vector<std::uint8_t>> *wire);
  // TAG1: the main thread's union counter and the batches not yet handed to a job; the formation
  // side's identity store and per-grant string tables (the job runner's).
  std::uint64_t item_meta_version_ = 0;
  std::vector<std::shared_ptr<const rs::item_meta::Batch>> meta_batches_;
  rs::item_meta::Store meta_store_;
  std::map<std::string, std::unique_ptr<rs::item_meta::GrantTable>> meta_tables_;
  std::vector<std::unique_ptr<Job>> batch_;
  std::unique_ptr<Former> former_;
};

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS_LIVE_H
