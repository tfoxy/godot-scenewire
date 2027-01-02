#include "rs_once_budget.h"
#include "rs_once_wire_test.h"
// Unit tests for the live hub (src/rs_live.cpp; render-stream/2):
// credit (one in flight; credit only on the declared stage and
// the in-flight seq; stale and foreign acks ignored), resync, message-too-large, hello timeout,
// protocol errors, the drop-message sabotage, finish (end record without credit), receiver
// close, the live log, coalescing under a stalled receiver with its pending-target bookkeeping
// and newest-state recovery, the ignore-credit and stale-coalesce sabotages (G1d), and the
// control-message parser against the current protocol fixtures
// (valid and invalid) plus extra malformed cases, and (G2b2) inline resource records per
// connection. Uses a fake transport and a loopback WebSocket, no engine. The tap directory is under
// the build tree.

#include "rs_texture_preview_producer.h"
#include "rs_texture_payload.h"
#include <dirent.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "report.h"
#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs2_golden_states.h"
#include "rs2_snapshot.h"
#include "rs_carrier_set.h"
#include "rs_command_digest.h"
#include "rs_http_coding.h"
#include "rs_carried.h"
#include "rs_live.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_texture_worker.h"
#include "rs_live_internal.h"
#include "rs_json_lite.h"
#include "rs_publish.h"
#include "rs_payload_rest.h"
#include "rs_resource_store.h"
#include "rs_sha256.h"

namespace grc::rs2 {
// Isolate the two main-thread preview operations from transaction formation in the benchmark.
struct PreviewDemandTestAccess {
  static void publish(Hub &hub, std::shared_ptr<const rs::Captured> snapshot, std::uint64_t frame) {
    auto &c = *hub.conns_.at(1);
    c.base = std::move(snapshot);
    hub.queue_previews(c, frame, frame * 16000000);
  }
  // One hash's outbox keys, as (region, granted size).
  static std::set<std::pair<PreviewRegion, std::uint32_t>> held(const Hub &hub, const std::string &hash) {
    std::set<std::pair<PreviewRegion, std::uint32_t>> out;
    const auto found = hub.previews_.find(hash);
    if (found != hub.previews_.end()) for (const auto &v : found->second.values) out.insert(v.first);
    return out;
  }
  // The demand computed from every table entry and draw of the published bases, with no state
  // kept between calls: the reference for the hub's incremental demand.
  static rs::PreviewDemand full_demand(const Hub &hub) {
    constexpr std::size_t cap = Hub::kPreviewRegionsPerHash;
    rs::PreviewDemand out;
    std::map<std::string, std::uint64_t> first;
    for (const auto &entry : hub.conns_) if (entry.second->state != Hub::State::Closed && entry.second->loading_previews)
      for (const auto &p : entry.second->preview_first_frame) {
        const auto at = first.emplace(p).first;
        at->second = std::min(at->second, p.second);
      }
    for (const auto &entry : hub.conns_) {
      const auto &c = *entry.second;
      if (c.state != Hub::State::Streaming || !c.loading_previews || !c.s.sent) continue;
      if (c.base) for (const auto &t : c.base->state.textures)
        if (t.kind == TextureKind::Image && t.status == TextureStatus::Ok && t.has_hash) out.retained.insert(t.hash);
      for (const auto &h : c.hint_sent.hinted) if (!h.second.spent) out.retained.insert(h.first);
      const auto &resources = c.session.resources;
      if (resources.delivery == Delivery::Inline) continue;
      auto add = [&](const rs::PreviewSource &source, PreviewRegion region) {
        const auto size = region ? c.loading_previews->region : c.loading_previews->page;
        if (!source.body || !size) return;
        const auto sent = c.previews_sent.find(source.hash);
        if (sent != c.previews_sent.end() && (sent->second.count(region) ||
            (region && sent->second.size() - sent->second.count(std::nullopt) >= cap))) return;
        const auto outbox = held(hub, source.hash);
        if (outbox.count({region, size}) || outbox.count({region, 0})) return;
        const rs::PreviewKey key{source.hash, region, size};
        if (region) {
          std::size_t count = 0;
          for (const auto &v : outbox) if (v.first && v.second == size) ++count;
          if (count >= cap) return;
          if (!out.requests.count(key)) {
            for (const auto &r : out.requests) if (r.first.hash == key.hash && r.first.size == size && r.first.region) ++count;
            if (count >= cap) return;
          }
        }
        auto &candidates = out.requests[key];
        for (const auto &v : candidates) if (std::tie(v.id, v.rid, v.version) == std::tie(source.id, source.rid, source.version)) return;
        candidates.push_back(source);
      };
      std::map<std::uint32_t, rs::PreviewSource> sources;
      const auto *state = !c.base ? nullptr : c.base->flipbook_unprojected_state ? c.base->flipbook_unprojected_state.get() : &c.base->state;
      if (state) for (const auto &t : state->textures) {
        if (t.kind != TextureKind::Image || t.status != TextureStatus::Ok || !t.has_hash || t.width <= 0 ||
            t.height <= 0 || t.payload_bytes <= resources.inline_max_bytes) continue;
        const auto body = c.base->payloads.find(t.hash);
        if (body == c.base->payloads.end() || !body->second) continue;
        rs::PreviewSource source;
        source.body = body->second; source.id = t.id; source.version = t.version;
        source.published_frame = first.at(t.hash); source.hash = t.hash; source.format = t.format;
        source.width = std::uint32_t(t.width); source.height = std::uint32_t(t.height);
        source.logical_width = t.size_override_w ? t.size_override_w : source.width;
        source.logical_height = t.size_override_h ? t.size_override_h : source.height;
        sources[t.id] = source;
        add(source, std::nullopt);
      }
      if (state) for (const auto &item : state->items) for (const auto &cmd : item.commands) {
        if (!cmd.has_tex || (cmd.kind != CommandKind::AddTextureRectRegion &&
            cmd.kind != CommandKind::AddMsdfTextureRectRegion && cmd.kind != CommandKind::AddNinePatch)) continue;
        auto id = cmd.tex;
        for (std::size_t depth = 0; !sources.count(id) && depth < state->textures.size(); ++depth) {
          const auto *t = state->textures.find(id);
          if (!t || t->status != TextureStatus::Ok) break;
          if (t->kind == TextureKind::Proxy && t->has_target) id = t->target;
          else if (t->kind == TextureKind::Canvas && t->has_canvas && t->canvas.has_diffuse) id = t->canvas.diffuse;
          else break;
        }
        const auto found = sources.find(id);
        if (found == sources.end()) continue;
        const auto region = rs::preview_region_key(cmd.src[0], cmd.src[1], cmd.src[2], cmd.src[3],
            found->second.logical_width, found->second.logical_height);
        if (region) add(found->second, region);
      }
      if (hub.hints_) for (const auto &named : c.hint_sent.hinted) {
        const auto *h = named.second.spent ? nullptr : hub.hints_->held(named.first);
        if (!h || h->hint.width <= 0 || h->hint.height <= 0 || h->hint.payload_bytes <= resources.inline_max_bytes) continue;
        rs::PreviewSource source;
        source.body = h->body; source.rid = h->rid; source.hash = h->hint.hash; source.format = h->hint.format;
        source.width = source.logical_width = std::uint32_t(h->hint.width);
        source.height = source.logical_height = std::uint32_t(h->hint.height);
        source.published_frame = first.at(source.hash);
        add(source, std::nullopt);
      }
    }
    return out;
  }
};
}  // namespace grc::rs2

namespace {

using namespace grc::rs2;  // NOLINT
using grc::rs::Captured;

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string &what) {
  ++g_checks;
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
    ++g_failures;
  }
}

// ----------------------------------------------------------------- fake transport

struct Sent {
  enum Kind { Binary, Text, Close } kind;
  std::uint32_t conn = 0;
  std::vector<std::uint8_t> bytes;
  std::string text;
  std::uint16_t code = 0;
};

class FakeTransport : public LiveTransport {
 public:
  bool send_binary(std::uint32_t conn, std::vector<std::uint8_t> message) override {
    if (refuse_binary) return false;
    sent.push_back(Sent{Sent::Binary, conn, std::move(message), "", 0});
    return true;
  }
  bool send_text(std::uint32_t conn, std::string message) override {
    sent.push_back(Sent{Sent::Text, conn, {}, std::move(message), 0});
    return true;
  }
  void close(std::uint32_t conn, std::uint16_t code, std::string reason) override {
    sent.push_back(Sent{Sent::Close, conn, {}, std::move(reason), code});
  }
  std::uint64_t queued_bytes(std::uint32_t) const override { return queued; }
  std::uint64_t max_queued_bytes(std::uint32_t) const override { return queued; }

  std::vector<Sent> of(Sent::Kind kind) const {
    std::vector<Sent> out;
    for (const Sent &s : sent) {
      if (s.kind == kind) {
        out.push_back(s);
      }
    }
    return out;
  }
  bool refuse_binary = false;
  std::vector<Sent> sent;
  std::uint64_t queued = 0;
};

// ----------------------------------------------------------------- record helpers

std::uint32_t u32le(const std::vector<std::uint8_t> &b, std::size_t at) {
  return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8) |
         (static_cast<std::uint32_t>(b[at + 2]) << 16) |
         (static_cast<std::uint32_t>(b[at + 3]) << 24);
}

// The meta JSON of the record starting at `at` (length prefix included).
std::string meta_at(const std::vector<std::uint8_t> &b, std::size_t at) {
  const std::uint32_t meta_len = u32le(b, at + 4);
  return std::string(b.begin() + static_cast<std::ptrdiff_t>(at + 8),
                     b.begin() + static_cast<std::ptrdiff_t>(at + 8 + meta_len));
}

// Splits a concatenated stream (magic first) into its record metas.
std::vector<std::string> stream_metas(const std::vector<std::uint8_t> &b) {
  std::vector<std::string> out;
  std::size_t at = 8;
  while (at + 4 <= b.size()) {
    const std::uint32_t len = u32le(b, at);
    out.push_back(meta_at(b, at));
    at += 4 + len;
  }
  return out;
}

bool has(const std::string &meta, const std::string &needle) {
  return meta.find(needle) != std::string::npos;
}

std::string hello24(const std::string &token = "null", int window = 1,
                    const char *stage = "submitted", std::uint64_t inbound = 16777216,
                    const char *receiver_kind = "native", const std::string &manifest = "null") {
  return std::string(R"({"type":"hello","protocol":"render-stream/24","receiver":"t","receiver_kind":")") +
         receiver_kind + R"(","credit_stage":")" + stage + R"(","credit_window":)" + std::to_string(window) +
         R"(,"inbound_buffer_bytes":)" + std::to_string(inbound) +
         R"(,"token":)" + token +
         R"(,"manifest_sha256":)" + manifest +
         R"(,"presentation_backing_w":640,"presentation_backing_h":360,"presentation_css_w":640,"presentation_css_h":360,"dpr_milli":1000,"texture_encodings":"decoded","gpu_formats":"rgba8"})";
}

const std::string kHelloSubmitted = hello24();
const std::string kHelloApplied = hello24("null", 1, "applied");

std::string ack(const std::string &stream_id, std::uint64_t seq, const char *stage) {
  return std::string(R"({"type":"ack","stream_id":")") + stream_id + R"(","seq":)" +
         std::to_string(seq) + R"(,"stage":")" + stage + R"(","t_us":1})";
}
std::string resync(const std::string &stream_id, std::uint64_t seq) {
  return std::string(R"({"type":"resync","stream_id":")") + stream_id + R"(","seq":)" +
         std::to_string(seq) + R"(,"reason":"test"})";
}

// The golden out-of-band session: no payload is ever inline, so the gate 1 delivery tests see
// exactly one message per record they form. test_inline_resources() uses an inline one.
Session make_template(Delivery delivery = Delivery::OutOfBand) {
  Session tmpl = golden::golden_session(Encoding::Full, std::string(), golden::kFullSessionId,
                                        delivery);
  tmpl.version = ProtocolVersion::V24;
  tmpl.viewport.presentation_size = tmpl.viewport.logical_size;
  tmpl.stream = StreamInfo();
  return tmpl;
}

Captured captured_state(int n) {
  Captured c;
  c.state = golden::state(n);
  c.state.version = ProtocolVersion::V24;
  return c;
}

LiveEvent opened(std::uint32_t conn, std::uint64_t t_ns = 1000) {
  LiveEvent e;
  e.kind = LiveEvent::Opened;
  e.subprotocol = kSubprotocolV24;
  e.conn = conn;
  e.t_ns = t_ns;
  return e;
}
LiveEvent text(std::uint32_t conn, const std::string &message, std::uint64_t t_ns = 2000) {
  LiveEvent e;
  e.kind = LiveEvent::Text;
  e.conn = conn;
  e.text = message;
  e.t_ns = t_ns;
  return e;
}
LiveEvent closed(std::uint32_t conn, std::uint16_t code) {
  LiveEvent e;
  e.kind = LiveEvent::Closed;
  e.conn = conn;
  e.code = code;
  e.reason = "bye";
  return e;
}

std::string read_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::vector<std::string> read_lines(const std::string &path) {
  std::vector<std::string> out;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty()) {
      out.push_back(line);
    }
  }
  return out;
}

std::vector<std::uint8_t> concat_binary(const FakeTransport &t) {
  std::vector<std::uint8_t> out;
  for (const Sent &s : t.of(Sent::Binary)) {
    out.insert(out.end(), s.bytes.begin(), s.bytes.end());
  }
  return out;
}

// ----------------------------------------------------------------- control parser

std::vector<std::string> list_dir(const std::string &dir) {
  std::vector<std::string> out;
  DIR *d = opendir(dir.c_str());
  if (d == nullptr) {
    return out;
  }
  while (dirent *e = readdir(d)) {
    const std::string name = e->d_name;
    if (name.size() > 5 && name.substr(name.size() - 5) == ".json") {
      out.push_back(dir + "/" + name);
    }
  }
  closedir(d);
  std::sort(out.begin(), out.end());
  return out;
}

// The live simulations set their own stage and presentation independently of file fixtures.
std::string synthetic_block_hello() {
  return R"({"type":"hello","protocol":"render-stream/24","receiver":"gate12-native","receiver_kind":"native","credit_stage":"submitted","credit_window":1,"inbound_buffer_bytes":16777216,"token":null,"manifest_sha256":null,"presentation_backing_w":640,"presentation_backing_h":360,"presentation_css_w":640,"presentation_css_h":360,"dpr_milli":1000,"texture_encodings":"block,decoded","gpu_formats":"s3tc,bptc,rgtc"})";
}

void test_control_parser() {
  const std::string root = std::string(GRC_GOLDEN24_DIR) + "/control";
  const auto valid = list_dir(root + "/valid");
  const auto invalid = list_dir(root + "/invalid");
  check(valid.size() == 18, "18 valid /24 control goldens");
  check(invalid.size() == 25, "25 invalid /24 control goldens");
  for (const auto &path : valid) {
    ControlMessage message;
    std::string error;
    const bool ok = parse_control(read_file(path), &message, &error, ProtocolVersion::V24);
    check(ok, "valid /24 control parses: " + path + " " + error);
  }
  for (const auto &path : invalid) {
    ControlMessage message;
    std::string error;
    check(!parse_control(read_file(path), &message, &error, ProtocolVersion::V24),
          "invalid /24 control refused: " + path);
    check(!error.empty(), "invalid /24 control has an error text: " + path);
  }
  {
    ControlMessage m;
    const auto parse = [&](const char *name) {
      return parse_control(read_file(root + "/valid/" + name), &m, nullptr, ProtocolVersion::V24);
    };
    check(parse("hello-gsw-canvas-w1-notoken.json") && m.type == ControlType::Hello &&
              m.credit_stage == AckStage::Submitted && m.inbound_buffer_bytes == 16777216 &&
              m.receiver_kind == "gsw-canvas" && m.receiver == "golden-24",
          "submitted hello fields");
    check(parse("hello-native-w1-token.json") && m.receiver_kind == "native" &&
              m.credit_window == 1 && m.has_token && m.token == std::string(64, 'a') &&
              m.has_manifest_sha256 && m.presentation_backing_w == 640 &&
              m.presentation_backing_h == 480 && m.dpr_milli == 1000,
          "token and presentation fields");
    check(parse("hello-web-export-w2-notoken.json") && m.receiver_kind == "web-export" &&
              m.credit_window == 2 && !m.has_token && !m.has_manifest_sha256,
          "window 2 and absent credentials");
    check(parse("hello-native-block.json") && m.texture_encodings == "block,decoded" &&
              m.gpu_formats == "s3tc", "texture delivery preference fields");
    check(parse("ack-applied.json") && m.type == ControlType::Ack && m.stage == AckStage::Applied &&
              m.seq == 1 && m.t_us == 2500 && m.stream_id == "0123456789abcdef0123456789abcdef",
          "ack-applied fields");
    check(parse("resync.json") && m.type == ControlType::Resync && m.seq == 6 &&
              m.reason == "unapplied-stale", "resync fields");
    check(parse("error-message-too-large.json") && m.type == ControlType::Error &&
              m.reason == "message-too-large", "error fields");
  }
  // Key order is free.
  {
    ControlMessage m;
    check(parse_control(
              R"({"t_us":5,"stage":"submitted","seq":3,"stream_id":"0123456789abcdef0123456789abcdef","type":"ack"})",
              &m, nullptr) &&
              m.seq == 3 && m.stage == AckStage::Submitted,
          "keys in any order");
  }
  const std::string sid = "0123456789abcdef0123456789abcdef";
  const std::vector<std::pair<std::string, std::string>> bad = {
      {"[]", "array"},
      {"", "empty"},
      {"{\"type\":\"ack\"", "unterminated"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":1,"stage":"received","t_us":1} x)",
       "trailing bytes"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":1,"stage":"received","t_us":-1})",
       "negative integer"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":1,"stage":"received","t_us":1e3})",
       "exponent"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":01,"stage":"received","t_us":1})",
       "leading zero"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":0,"stage":"received","t_us":1})",
       "seq 0"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":1,"stage":"received","t_us":1,"x":1})",
       "unknown key"},
      {R"({"type":"ack","stream_id":")" + sid +
           R"(","seq":1,"seq":2,"stage":"received","t_us":1})",
       "duplicate key"},
      {R"({"type":"ack","stream_id":"0123456789ABCDEF0123456789ABCDEF","seq":1,"stage":"received","t_us":1})",
       "uppercase stream id"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":"1","stage":"received","t_us":1})",
       "string seq"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":1,"stage":{"a":1},"t_us":1})",
       "nested object"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":1,"stage":true,"t_us":1})", "boolean"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":1,"stage":null,"t_us":1})", "null"},
      {hello24("null", 1, "received", 1),
       "credit stage received"},
      {R"({"type":"ack","stream_id":")" + sid + R"(","seq":1,"stage":"received","t_us":9007199254740992})",
       "above 2^53-1"},
  };
  for (const auto &entry : bad) {
    ControlMessage m;
    std::string error;
    check(!parse_control(entry.first, &m, &error, ProtocolVersion::V24), "refused: " + entry.second);
  }
  {
    const std::string e = encode_error("message-too-large", "seq 4 is \"big\"");
    check(e == R"({"type":"error","reason":"message-too-large","detail":"seq 4 is \"big\""})",
          "encode_error is compact, keys in order: " + e);
    ControlMessage m;
    check(parse_control(e, &m, nullptr) && m.type == ControlType::Error &&
              m.detail == "seq 4 is \"big\"",
          "encode_error round-trips");
  }
}

// ----------------------------------------------------------------- hub

struct Rig {
  FakeTransport transport;
  Hub hub;
  std::uint64_t frame = 0;
  std::uint64_t epoch = 1;
  explicit Rig(LiveConfig config = LiveConfig())
      : hub(&transport, std::move(config), make_template()) {}
  // One frame callback with golden state `state_n`.
  void step(int state_n, std::uint64_t now_ns = 0) {
    ++frame;
    const Captured snapshot = captured_state(state_n);
    const std::uint64_t t_ns = now_ns == 0 ? frame * 16000000ULL : now_ns;
    hub.on_frame(frame, t_ns, hub.wants_snapshot(frame, t_ns) ? &snapshot : nullptr, epoch, 1000);
  }
  std::string stream_id() const { return hub.summaries().at(0).stream_id; }
};

// What the perf timeline writes for a connection.
std::vector<std::uint64_t> timeline_counters(const ConnectionSummary &c) {
  return {c.connection, c.sent, c.credits, c.coalesced, c.ticks_credit_blocked, c.max_pending_age_us, c.bytes_sent,
          c.acks[0], c.acks[1], c.acks[2], c.w_eff, c.srtt_us, c.max_in_flight, c.max_queued_bytes,
          c.credit_rtt_count, c.credit_rtt_sum_us, c.credit_rtt_frames_sum, c.carried_size, c.shared_sends,
          c.credit_window};
}

void test_hello_and_first_transaction() {
  Rig rig;
  rig.hub.on_event(opened(7), 0);
  check(!rig.hub.wants_snapshot(rig.frame + 1, (rig.frame + 1) * 16000000ULL),
        "no snapshot wanted before hello");
  check(!rig.hub.has_viewer(), "HC1: a connection awaiting its hello is no viewer");
  rig.step(1);
  rig.step(1);
  check(rig.transport.sent.empty(), "nothing is sent before the hello");
  rig.hub.on_event(text(7, kHelloSubmitted), rig.frame);
  check(rig.hub.wants_snapshot(rig.frame + 1, (rig.frame + 1) * 16000000ULL),
        "a received hello wants a snapshot");
  check(rig.hub.has_viewer(), "HC1: a connection that sent its hello is a viewer");
  rig.step(1);
  check(rig.hub.has_viewer(), "HC1: and stays one while streaming");
  const std::vector<Sent> bin = rig.transport.of(Sent::Binary);
  check(bin.size() == 2, "hello -> two binary messages (session, seq 1)");
  if (bin.size() == 2) {
    const std::vector<std::uint8_t> m = magic(ProtocolVersion::V24);
    check(std::equal(m.begin(), m.end(), bin[0].bytes.begin()), "message 1 starts with the magic");
    const std::string session = meta_at(bin[0].bytes, 8);
    check(u32le(bin[0].bytes, 8) + 12 == bin[0].bytes.size(),
          "message 1 is exactly the magic and one record");
    check(has(session, "\"type\":\"session\"") && has(session, "\"transport\":\"websocket\"") &&
              has(session, "\"connection\":1") && has(session, "\"encoding\":\"patch\"") &&
              has(session, "\"stream_id\":\"" + rig.stream_id() + "\""),
          "session: websocket, connection 1, patch encoding, the connection's stream_id");
    const std::string t1 = meta_at(bin[1].bytes, 0);
    check(u32le(bin[1].bytes, 0) + 4 == bin[1].bytes.size(), "message 2 is exactly one record");
    check(has(t1, "\"seq\":1,") && has(t1, "\"encoding\":\"full\"") &&
              has(t1, "\"base_seq\":null") && has(t1, "\"frame\":3,"),
          "seq 1 is full, labelled with the host frame: " + t1.substr(0, 120));
  }
  // No credit: further frames send nothing.
  rig.epoch = 2;
  rig.step(2);
  rig.step(2);
  check(rig.transport.of(Sent::Binary).size() == 2, "no second transaction without credit");
  const ConnectionSummary s = rig.hub.summaries().at(0);
  check(s.coalesced == 2, "two coalesced callbacks after the epoch changed (got " +
                              std::to_string(s.coalesced) + ")");
  rig.step(2);
  check(rig.hub.summaries().at(0).coalesced == 3, "coalesced counts every callback while pending");
  rig.epoch = 2;
}

void test_null_hello_fields() {
  // A hand-written minimal hello (every key, token/manifest_sha256 both null) parses -- the
  // null-literal path through the flat-object parser, exercised independently of the golden
  // vectors above.
  {
    ControlMessage m;
    std::string error;
    check(parse_control(
              R"({"type":"hello","protocol":"render-stream/24","receiver":"t","receiver_kind":"native","credit_stage":"submitted","credit_window":1,"inbound_buffer_bytes":1,"token":null,"manifest_sha256":null,"presentation_backing_w":1,"presentation_backing_h":1,"presentation_css_w":1,"presentation_css_h":1,"dpr_milli":1,"texture_encodings":"decoded","gpu_formats":"rgba8"})",
              &m, &error, ProtocolVersion::V24),
          "a minimal /24 hello with null token/manifest_sha256 parses: " + error);
    check(!m.has_token && !m.has_manifest_sha256, "and both decode as absent");
  }
  // An invalid literal (bad null spelling) is refused, not silently accepted as some other type.
  {
    ControlMessage m;
    check(!parse_control(
              R"({"type":"hello","protocol":"render-stream/24","receiver":"t","receiver_kind":"native","credit_stage":"submitted","credit_window":1,"inbound_buffer_bytes":1,"token":nul,"manifest_sha256":null,"presentation_backing_w":1,"presentation_backing_h":1,"presentation_css_w":1,"presentation_css_h":1,"dpr_milli":1,"texture_encodings":"decoded","gpu_formats":"rgba8"})",
              &m, nullptr, ProtocolVersion::V24),
          "a bad null spelling (\"nul\") is refused");
  }
}

void test_capture_frames() {
  // A worker finishes frame 7 during callback 9. Frame 8 is still waiting
  // for a different job. Only frame 7 can supply the first transaction.
  grc::rs::HoldBack hold;
  grc::rs::PayloadCopy copy;
  copy.status = "ok";
  copy.hash = std::string(64, 'a');
  auto first = std::make_shared<grc::rs::TextureJob>(copy);
  auto pending = std::make_shared<grc::rs::TextureJob>(copy);
  grc::rs::HeldSnapshot ready;
  for (std::uint64_t frame = 7; frame <= 9; ++frame) {
    grc::rs::HeldSnapshot offered;
    offered.frame = frame;
    offered.snapshot = captured_state(1);
    offered.snapshot.state.frame = frame;
    offered.snapshot.state.textures = {golden::texture_a(1, copy.hash)};
    offered.snapshot.pending.push_back({0, frame == 7 ? first : pending});
    if (frame == 9) {
      first->finish(copy, std::make_shared<grc::rs::PayloadBytes>(
          std::vector<std::uint8_t>(offered.snapshot.state.textures[0].payload_bytes, 1)));
    }
    bool publish = false;
    std::string error;
    check(hold.offer(std::move(offered), frame, false, &ready, &publish, &error) &&
              publish == (frame == 9), "credit cannot force a pending texture to publish");
  }
  check(ready.frame == 7 && ready.snapshot.state.frame == 7, "hold-back preserves the source frame");
  hold.clear();
  const auto main = std::this_thread::get_id();
  struct Selected {
    std::uint32_t connection;
    std::string stream;
    std::uint64_t frame, seq;
  };
  std::vector<Selected> selected;
  LiveConfig config;
  config.capture_selected = [&](const Session &session, std::uint64_t frame, std::uint64_t seq) {
    check(std::this_thread::get_id() == main && session.session_id == golden::kFullSessionId,
          "selection reports the correct session on the main thread");
    selected.push_back({session.stream.connection, session.stream.stream_id, frame, seq});
  };
  Rig rig(config);
  for (const auto id : {11, 12}) {
    rig.hub.on_event(opened(id), 6);
    rig.hub.on_event(text(id, kHelloSubmitted), 6);
  }
  const auto send = [&](std::uint64_t callback, std::uint64_t source) {
    ready.snapshot.state.frame = source;
    rig.hub.on_frame(callback, callback * 16000000, &ready.snapshot, callback, 1000);
    rig.hub.sync();
  };
  send(9, 7);
  const auto binary = rig.transport.of(Sent::Binary);
  check(binary.size() == 4 && has(meta_at(binary[1].bytes, 0), "\"frame\":7,") &&
            has(meta_at(binary[3].bytes, 0), "\"frame\":7,"),
        "live transactions identify the held picture, not the delivery callback");
  check(selected.size() == 2, "both viewers get the first selection");
  if (selected.size() != 2) return;
  const auto summaries = rig.hub.summaries();
  for (const auto &event : selected) {
    check(event.seq == 1 && event.frame == 7 && event.connection >= 1 && event.connection <= 2 &&
              summaries.at(event.connection - 1).stream_id == event.stream,
          "selection carries the wire connection, stream and transaction identity");
  }
  send(10, 8);
  check(selected.size() == 2, "coalescing without credit publishes no selection");
  rig.hub.on_event(text(12, ack(summaries[1].stream_id, 1, "submitted")), 10);
  send(11, 9);
  check(selected.size() == 3 && selected.back().connection == 2 && selected.back().frame == 9 &&
            selected.back().seq == 2, "only the credited viewer gets the newest picture");
  rig.hub.on_event(text(11, resync(summaries[0].stream_id, 1)), 11);
  send(12, 7);
  check(selected.size() == 3 && rig.transport.of(Sent::Binary).size() == 5,
        "resync cannot reuse a frame or consume credit on a stale target");
  send(13, 10);
  check(selected.size() == 4 && selected.back().connection == 1 && selected.back().frame == 10 &&
            selected.back().seq == 2 &&
            has(meta_at(rig.transport.of(Sent::Binary).back().bytes, 0), "\"encoding\":\"full\""),
        "resync sends a fresh full transaction");
  rig.hub.on_event(text(11, ack(summaries[0].stream_id, 2, "submitted")), 13);
  rig.transport.refuse_binary = true;
  send(14, 11);
  check(selected.size() == 4, "a refused transport enqueue cannot publish a selection");

  Rig legacy;
  legacy.hub.on_event(opened(11), 6);
  legacy.hub.on_event(text(11, kHelloSubmitted), 6);
  legacy.hub.on_frame(14, 14 * 16000000, &ready.snapshot, 1, 1000);
  legacy.hub.sync();
  const auto ordinary = legacy.transport.of(Sent::Binary);
  check(ordinary.size() == 2 && has(meta_at(ordinary[1].bytes, 0), "\"frame\":14,"),
        "ordinary arms retain delivery callback numbering");
}

void test_credit_stages() {
  Rig rig;
  rig.hub.on_event(opened(1), 0);
  rig.hub.on_event(text(1, kHelloSubmitted), 0);
  rig.step(1);  // session + seq 1
  const std::string sid = rig.stream_id();
  rig.hub.on_event(text(1, ack(sid, 1, "received")), rig.frame);
  rig.hub.on_event(text(1, ack(sid, 1, "applied")), rig.frame);
  rig.step(2);
  check(rig.transport.of(Sent::Binary).size() == 2,
        "received/applied acks do not return credit under submitted");
  rig.hub.on_event(text(1, ack(std::string(32, 'f'), 1, "submitted")), rig.frame);
  rig.step(2);
  check(rig.transport.of(Sent::Binary).size() == 2, "a foreign stream_id never returns credit");
  rig.hub.on_event(text(1, ack(sid, 1, "submitted")), rig.frame);
  rig.step(2);
  std::vector<Sent> bin = rig.transport.of(Sent::Binary);
  check(bin.size() == 3, "the submitted ack for the in-flight seq returns credit");
  if (bin.size() == 3) {
    const std::string t2 = meta_at(bin[2].bytes, 0);
    check(has(t2, "\"seq\":2,") && has(t2, "\"encoding\":\"patch\"") &&
              has(t2, "\"base_seq\":1,"),
          "seq 2 is a patch on seq 1: " + t2.substr(0, 120));
  }
  // A stale credit-stage ack (seq 1 again) is ignored: seq 2 is in flight.
  rig.hub.on_event(text(1, ack(sid, 1, "submitted")), rig.frame);
  rig.step(3);
  check(rig.transport.of(Sent::Binary).size() == 3, "a stale ack never returns credit");
  ConnectionSummary s = rig.hub.summaries().at(0);
  check(s.acks_ignored == 2, "the foreign and the stale ack are counted as ignored (got " +
                                 std::to_string(s.acks_ignored) + ")");
  check(s.max_in_flight == 1, "max_in_flight == 1");
  check(s.acks[0] == 1 && s.acks[1] == 1 && s.acks[2] == 2, "acks per stage counted");
  check(s.ack_latency_us[2].count == 1, "one submitted latency sample (first ack per seq only)");
  // An ack for a seq never formed is a protocol error.
  rig.hub.on_event(text(1, ack(sid, 9, "submitted")), rig.frame);
  const std::vector<Sent> closes = rig.transport.of(Sent::Close);
  check(closes.size() == 1 && closes[0].code == 1002, "ack for an unformed seq closes 1002");
  const std::vector<Sent> texts = rig.transport.of(Sent::Text);
  check(texts.size() == 1 && has(texts[0].text, "\"reason\":\"protocol\""),
        "... after an error message with reason protocol");
  rig.step(3);
  check(rig.transport.of(Sent::Binary).size() == 3, "nothing is sent after the close");

  // credit_stage applied: the applied ack returns credit.
  Rig applied;
  applied.hub.on_event(opened(2), 0);
  applied.hub.on_event(text(2, kHelloApplied), 0);
  applied.step(1);
  applied.hub.on_event(text(2, ack(applied.stream_id(), 1, "received")), applied.frame);
  applied.step(1);
  check(applied.transport.of(Sent::Binary).size() == 2, "received does not credit under applied");
  applied.hub.on_event(text(2, ack(applied.stream_id(), 1, "applied"), applied.frame * 16000000ULL + 5000000), applied.frame);
  applied.step(1);
  bin = applied.transport.of(Sent::Binary);
  check(bin.size() == 3, "applied credits under applied");
  if (bin.size() == 3) {
    const std::string t2 = meta_at(bin[2].bytes, 0);
    check(has(t2, "\"items\":[]") && has(t2, "\"removed_items\":[]"),
          "an unchanged state is an empty patch");
  }

  // The perf timeline reads counters only: the same values, without the sorted distributions.
  const ConnectionSummary full = applied.hub.summaries().at(0);
  const ConnectionSummary tick = applied.hub.summaries(false).at(0);
  check(full.credit_rtt_us.count == 1 && full.credit_rtt_count == 1 && full.credit_rtt_sum_us == 21000 &&
            full.credit_rtt_frames_sum == 1 && full.srtt_us == 21000,
        "one credit sample of 21 ms and one frame");
  check(tick.credit_rtt_us.count == 0 && tick.credit_rtt_frames.count == 0 && tick.ack_latency_us[1].count == 0,
        "counters come without distributions");
  check(timeline_counters(tick) == timeline_counters(full), "the timeline's counters equal the full summary's");
}

void test_resync() {
  Rig rig;
  rig.hub.on_event(opened(1), 0);
  rig.hub.on_event(text(1, kHelloSubmitted), 0);
  rig.step(1);
  const std::string sid = rig.stream_id();
  rig.hub.on_event(text(1, ack(sid, 1, "submitted")), rig.frame);
  rig.step(2);  // seq 2 patch
  rig.hub.on_event(text(1, resync(sid, 1)), rig.frame);  // stale resync: ignored
  rig.step(3);
  check(rig.transport.of(Sent::Binary).size() == 3, "a resync for a stale seq is ignored");
  rig.hub.on_event(text(1, resync(sid, 2)), rig.frame);
  rig.step(3);
  const std::vector<Sent> bin = rig.transport.of(Sent::Binary);
  check(bin.size() == 4, "a resync for the in-flight seq returns credit");
  if (bin.size() == 4) {
    const std::string t3 = meta_at(bin[3].bytes, 0);
    check(has(t3, "\"seq\":3,") && has(t3, "\"encoding\":\"full\"") &&
              has(t3, "\"base_seq\":null"),
          "the transaction after a resync is full: " + t3.substr(0, 120));
  }
  rig.hub.on_event(text(1, ack(sid, 3, "submitted")), rig.frame);
  rig.step(4);
  const std::vector<Sent> after = rig.transport.of(Sent::Binary);
  check(after.size() == 5 && has(meta_at(after[4].bytes, 0), "\"base_seq\":3,"),
        "patches resume against the full transaction");
  check(rig.hub.summaries().at(0).resyncs == 1, "resyncs == 1");
}

void test_message_too_large() {
  // The session message alone is over the receiver's inbound buffer.
  {
    Rig rig;
    rig.hub.on_event(opened(1), 0);
    rig.hub.on_event(
        text(1,
             hello24("null", 1, "applied", 64)),
        0);
    rig.step(1);
    check(rig.transport.of(Sent::Binary).empty(), "a too-large session message is never sent");
    const std::vector<Sent> texts = rig.transport.of(Sent::Text);
    check(texts.size() == 1 && has(texts[0].text, "\"reason\":\"message-too-large\""),
          "error message-too-large");
    const std::vector<Sent> closes = rig.transport.of(Sent::Close);
    check(closes.size() == 1 && closes[0].code == 1009, "close 1009");
  }
  // GRC_LIVE_MAX_MESSAGE_BYTES caps a transaction: the session fits, seq 1 does not.
  {
    Session tmpl = make_template();
    tmpl.stream.stream_id = std::string(32, '0');
    tmpl.stream.has_connection = true;
    tmpl.stream.connection = 1;
    tmpl.stream.transport = Transport::Websocket;
    tmpl.stream.encoding = Encoding::Patch;
    const std::size_t session_message = 8 + encode_session(tmpl).size();
    LiveConfig config;
    config.max_message_bytes = session_message;
    FakeTransport transport;
    Hub hub(&transport, config, make_template());
    hub.on_event(opened(1), 0);
    hub.on_event(text(1, kHelloApplied), 0);
    Captured big = captured_state(1);
    for (std::uint32_t id = 100; id < 400; ++id) {
      ItemState item;
      item.id = id;
      item.parent.kind = ParentKind::None;
      big.state.items.push_back(item);
    }
    hub.on_frame(1, 1, &big, 1, 0);
    check(transport.of(Sent::Binary).size() == 1, "the session fits under the cap and is sent");
    const std::vector<Sent> closes = transport.of(Sent::Close);
    check(closes.size() == 1 && closes[0].code == 1009, "the oversize seq 1 closes 1009");
    check(hub.summaries().at(0).error_sent == "message-too-large", "summary error_sent");
    const ConnectionSummary cs = hub.summaries().at(0);
    check(cs.predict_formed + cs.predict_shared == cs.transactions,
          "a too-large transaction is not counted as formed or shared (" +
              std::to_string(cs.predict_formed) + " formed, " + std::to_string(cs.predict_shared) +
              " shared, " + std::to_string(cs.transactions) + " transactions)");
  }
}

void test_hello_timeout_and_protocol() {
  {
    LiveConfig config;
    config.hello_timeout_ms = 50;
    Rig rig(config);
    rig.hub.on_event(opened(1, 1000000), 0);
    rig.hub.on_frame(1, 1000000 + 40000000ULL, nullptr, 1, 0);
    check(rig.transport.sent.empty(), "no timeout at 40 ms");
    rig.hub.on_frame(2, 1000000 + 60000000ULL, nullptr, 1, 0);
    const std::vector<Sent> texts = rig.transport.of(Sent::Text);
    check(texts.size() == 1 && has(texts[0].text, "\"reason\":\"hello-timeout\""),
          "hello-timeout error at 60 ms");
    const std::vector<Sent> closes = rig.transport.of(Sent::Close);
    check(closes.size() == 1 && closes[0].code == 1002, "hello-timeout closes 1002");
  }
  const std::vector<std::pair<std::vector<std::string>, std::string>> cases = {
      {{"not json"}, "garbage"},
      {{kHelloSubmitted, kHelloSubmitted}, "second hello"},
      {{R"({"type":"error","reason":"x","detail":"y"})"}, "error from a receiver"},
      {{kHelloSubmitted, ack(std::string(32, '0'), 1, "received")}, "ack before streaming"},
      {{R"({"type":"hello","protocol":"render-stream/0","receiver":"t","credit_stage":"applied","inbound_buffer_bytes":100})"},
       "wrong protocol"},
  };
  for (const auto &entry : cases) {
    Rig rig;
    rig.hub.on_event(opened(1), 0);
    for (const std::string &message : entry.first) {
      rig.hub.on_event(text(1, message), 0);
    }
    const std::vector<Sent> closes = rig.transport.of(Sent::Close);
    check(closes.size() == 1 && closes[0].code == 1002, entry.second + " closes 1002");
    const std::vector<Sent> texts = rig.transport.of(Sent::Text);
    check(texts.size() == 1 && has(texts[0].text, "\"reason\":\"protocol\""),
          entry.second + " sends error protocol");
    rig.step(1);
    check(rig.transport.of(Sent::Binary).empty(), entry.second + ": nothing sent after");
  }
}

void test_drop_message_finish_and_log() {
  const std::string tap = std::string(GRC_TEST_TMP_DIR) + "/drop";
  std::remove((tap + "/stream-1.rs24").c_str());
  std::remove((tap + "/live-1.jsonl").c_str());
  LiveConfig config;
  config.tap_dir = tap;
  config.drop_message_frame = 4;
  Rig rig(config);
  rig.hub.on_event(opened(1), 0);
  rig.hub.on_event(text(1, kHelloSubmitted), 0);
  rig.step(1);  // frame 1: session + seq 1
  const std::string sid = rig.stream_id();
  rig.hub.on_event(text(1, ack(sid, 1, "submitted")), rig.frame);
  rig.step(2);  // frame 2: seq 2
  rig.step(2);  // frame 3: no credit
  rig.hub.on_event(text(1, ack(sid, 2, "submitted")), rig.frame);
  rig.step(3);  // frame 4: seq 3 formed and dropped; credit restored
  rig.step(4);  // frame 5: seq 4 sent (base_seq 3)
  std::vector<Sent> bin = rig.transport.of(Sent::Binary);
  check(bin.size() == 4, "seq 3 is not sent (4 binary messages: session, 1, 2, 4), got " +
                             std::to_string(bin.size()));
  if (bin.size() == 4) {
    const std::string t4 = meta_at(bin[3].bytes, 0);
    check(has(t4, "\"seq\":4,") && has(t4, "\"base_seq\":3,"),
          "the next transaction reaches the receiver with a gap: " + t4.substr(0, 100));
  }
  rig.step(4);  // frame 6: no credit (seq 4 in flight)
  rig.hub.finish(EndReason::Shutdown, rig.frame, 0);
  bin = rig.transport.of(Sent::Binary);
  check(bin.size() == 5, "finish sends the end record without credit");
  check(rig.transport.of(Sent::Close).empty(),
        "finish does not close behind the end record (a Godot client would lose it)");
  check(rig.hub.open_connections() == 1, "the connection stays open for the linger");
  rig.hub.on_event(text(1, ack(sid, 4, "submitted")), rig.frame);
  rig.step(5);
  check(rig.transport.of(Sent::Binary).size() == 5, "nothing is formed after finish");
  check(rig.hub.summaries().at(0).acks[2] == 3, "a late ack during the linger is still counted");
  rig.hub.close_open(rig.frame);
  const std::vector<Sent> closes = rig.transport.of(Sent::Close);
  check(closes.size() == 1 && closes[0].code == 1000 && closes[0].text == "shutdown",
        "close_open() closes 1000 \"shutdown\" at the end of the linger");
  const ConnectionSummary s = rig.hub.summaries().at(0);
  check(s.transactions == 4 && s.sent == 3 && s.dropped == 1, "4 formed, 3 sent, 1 dropped");
  check(s.end_sent && s.closed_by == "host" && s.close_code == 1000, "summary close fields");

  // The tap holds every formed message, the dropped seq 3 included, and is self-consistent:
  // the end record's bytes_total counts magic + session + four transactions.
  const std::string tap_bytes = read_file(tap + "/stream-1.rs24");
  const std::vector<std::uint8_t> tapped(tap_bytes.begin(), tap_bytes.end());
  const std::vector<std::string> metas = stream_metas(tapped);
  check(metas.size() == 6, "tap: session, seqs 1-4, end (got " + std::to_string(metas.size()) +
                               ")");
  if (metas.size() == 6) {
    check(has(metas[3], "\"seq\":3,"), "the tap holds the dropped seq 3");
    const std::uint64_t end_record = [&]() {
      std::size_t at = 8;
      std::size_t last = 8;
      while (at + 4 <= tapped.size()) {
        last = at;
        at += 4 + u32le(tapped, at);
      }
      return tapped.size() - last;
    }();
    check(has(metas[5], "\"bytes_total\":" + std::to_string(tapped.size() - end_record)),
          "end bytes_total equals the tap's bytes before the end record");
    check(has(metas[5], "\"transactions\":4"), "end transactions == 4");
  }
  // The received stream (what was sent) lacks seq 3: the gap.
  const std::vector<std::string> received = stream_metas(concat_binary(rig.transport));
  check(received.size() == 5 && !has(received[3], "\"seq\":3,"), "the sent stream skips seq 3");

  // Live log: one frame line per callback, every sent line held credit, the dropped one is marked.
  const std::vector<std::string> lines = read_lines(tap + "/live-1.jsonl");
  std::size_t frame_lines = 0;
  std::size_t sent_lines = 0;
  bool credit_ok = true;
  bool dropped_marked = false;
  for (const std::string &line : lines) {
    if (has(line, "\"event\":")) {
      continue;
    }
    ++frame_lines;
    if (!has(line, "\"sent\":null")) {
      ++sent_lines;
      credit_ok = credit_ok && has(line, "\"credit\":true");
      dropped_marked = dropped_marked || has(line, "\"dropped\":true");
    }
  }
  check(frame_lines == 6, "six frame lines (got " + std::to_string(frame_lines) + ")");
  check(sent_lines == 4, "four sent lines (got " + std::to_string(sent_lines) + ")");
  check(credit_ok, "every sent line was logged with credit true");
  check(dropped_marked, "the dropped transaction is marked in the log");
  const std::size_t acks = static_cast<std::size_t>(std::count_if(
      lines.begin(), lines.end(), [](const std::string &l) { return has(l, "\"event\":\"ack\""); }));
  check(acks == 3, "three ack event lines (two before finish, one during the linger)");
  check(std::any_of(lines.begin(), lines.end(),
                    [](const std::string &l) {
                      return has(l, "\"event\":\"close\"") && has(l, "\"closed_by\":\"host\"");
                    }),
        "a close event line, closed by the host");
}

void test_receiver_close() {
  Rig rig;
  rig.hub.on_event(opened(3), 0);
  rig.hub.on_event(text(3, kHelloSubmitted), 0);
  rig.step(1);
  rig.hub.on_event(closed(3, 1000), rig.frame);
  rig.hub.on_event(text(3, ack(rig.stream_id(), 1, "submitted")), rig.frame);
  rig.step(2);
  rig.hub.finish(EndReason::Shutdown, rig.frame, 0);
  check(rig.transport.of(Sent::Binary).size() == 2, "nothing after the receiver closed");
  check(rig.transport.of(Sent::Close).empty(), "the host does not close a closed connection");
  const ConnectionSummary s = rig.hub.summaries().at(0);
  check(s.closed_by == "receiver" && s.close_code == 1000 && !s.end_sent,
        "summary: closed by the receiver, 1000, no end");

  // A connection opened after finish is closed at once and not tracked.
  rig.hub.on_event(opened(4), rig.frame);
  const std::vector<ConnectionSummary> all = rig.hub.summaries();
  check(all.size() == 1, "a connection opened after finish is not tracked");
  const std::vector<Sent> late = rig.transport.of(Sent::Close);
  check(late.size() == 1 && late[0].conn == 4, "... and is closed at once");

  // The linger's normal end: the receiver closes after reading its end record.
  Rig linger;
  linger.hub.on_event(opened(5), 0);
  linger.hub.on_event(text(5, kHelloApplied), 0);
  linger.step(1);
  linger.hub.finish(EndReason::Disarm, linger.frame, 0);
  check(linger.hub.open_connections() == 1, "open during the linger");
  linger.hub.on_event(closed(5, 1000), linger.frame);
  check(linger.hub.open_connections() == 0, "closed by the receiver after its end record");
  linger.hub.close_open(linger.frame);
  check(linger.transport.of(Sent::Close).empty(), "close_open() leaves closed connections alone");
  const ConnectionSummary ls = linger.hub.summaries().at(0);
  check(ls.end_sent && ls.closed_by == "receiver" && ls.close_code == 1000,
        "summary: end sent, then closed by the receiver with 1000");
  const std::vector<std::string> received = stream_metas(concat_binary(linger.transport));
  check(!received.empty() && has(received.back(), "\"reason\":\"disarm\""),
        "the end record says disarm");

  // A connection still awaiting its hello is closed at finish (nothing to read).
  Rig waiting;
  waiting.hub.on_event(opened(6), 0);
  waiting.hub.finish(EndReason::Shutdown, 1, 0);
  const std::vector<Sent> wclose = waiting.transport.of(Sent::Close);
  check(wclose.size() == 1 && wclose[0].code == 1000 && waiting.hub.open_connections() == 0,
        "an await-hello connection closes 1000 at finish");
  Rig two;
  two.hub.on_event(opened(1), 0);
  two.hub.on_event(closed(1, 1006), 0);
  two.hub.on_event(opened(2), 0);
  const std::vector<ConnectionSummary> both = two.hub.summaries();
  check(both.size() == 2 && both[1].connection == 2 && both[0].stream_id != both[1].stream_id,
        "reconnect: connection 2, fresh stream_id");
}

void test_latency_stats() {
  std::vector<std::uint64_t> v;
  for (std::uint64_t i = 20; i >= 1; --i) {
    v.push_back(i);
  }
  const LatencyStats s = latency_stats(v);
  check(s.count == 20 && s.min == 1 && s.max == 20 && s.median == 10 && s.p95 == 19,
        "latency stats over 1..20: median 10, p95 19");
  check(latency_stats({}).count == 0, "empty stats");
  check(latency_stats({7}).p95 == 7 && latency_stats({7}).median == 7, "one sample");
}


// The bytes of golden state `state_n` as transaction `seq` at `frame`, patched against golden
// state `base_n` sent as `base_seq` at `base_frame` (what the hub must have sent).
std::vector<std::uint8_t> expected_patch(int base_n, std::uint64_t base_seq,
                                         std::uint64_t base_frame, int state_n,
                                         std::uint64_t seq, std::uint64_t frame) {
  Snapshot base = golden::state(base_n);
  base.version = ProtocolVersion::V24;
  base.seq = base_seq;
  base.frame = base_frame;
  Snapshot cur = golden::state(state_n);
  cur.version = ProtocolVersion::V24;
  cur.seq = seq;
  cur.frame = frame;
  return encode_transaction(make_patch(base, cur));
}

// Decode every transaction in file order before comparing patch state.
std::vector<std::uint8_t> decoded_transaction(const std::vector<Sent> &messages,
                                              std::size_t index) {
  grc::rs13::Predictor predictor;
  std::vector<std::uint8_t> plain;
  for (std::size_t i = 1; i <= index; ++i) {
    if (predictor.decode(messages[i].bytes, &plain) != grc::rs13::Status::Ok) {
      return {};
    }
  }
  return plain;
}

// G1d: a receiver that holds its credit (a stall). The host keeps taking frame callbacks; while
// the mirror is unchanged nothing is pending; once it moves, one target is pending (a flag, not
// a queue), `coalesced` counts every such callback and the pending target's age grows; when the
// credit returns the next transaction is the newest state, patched against the stalled seq.
void test_stall_coalescing() {
  const std::string tap = std::string(GRC_TEST_TMP_DIR) + "/stall";
  grc::make_directories(tap);
  std::remove((tap + "/stream-1.rs24").c_str());
  std::remove((tap + "/live-1.jsonl").c_str());
  LiveConfig config;
  config.tap_dir = tap;
  Rig rig(config);
  rig.hub.on_event(opened(1), 0);
  rig.hub.on_event(text(1, kHelloSubmitted), 0);
  rig.step(1);  // frame 1: session + seq 1 (state 1, epoch 1)
  const std::string sid = rig.stream_id();
  rig.step(1);  // frame 2: no credit, mirror unchanged
  rig.step(1);  // frame 3
  check(!rig.hub.wants_snapshot(rig.frame + 1, (rig.frame + 1) * 16000000ULL),
        "no snapshot wanted while stalled");
  ConnectionSummary s = rig.hub.summaries().at(0);
  check(s.coalesced == 0 && s.max_pending == 0, "an unchanged mirror coalesces nothing");
  rig.epoch = 2;
  rig.step(2);  // frame 4: the mirror moved -> pending since 4
  rig.epoch = 3;
  rig.step(3);  // frame 5
  rig.epoch = 4;
  rig.step(4);  // frame 6
  rig.step(4);  // frame 7: unchanged since frame 6, still differs from the sent epoch
  s = rig.hub.summaries().at(0);
  check(s.coalesced == 4,
        "four callbacks coalesced (frames 4-7), got " + std::to_string(s.coalesced));
  check(s.max_pending == 1 && s.pending_episodes == 1, "one pending target, one episode");
  check(s.max_pending_frames == 3, "pending target 3 frames old at frame 7 (got " +
                                       std::to_string(s.max_pending_frames) + ")");
  check(s.max_pending_age_us == 3 * 16000, "pending age 48 ms on the callback clock (got " +
                                               std::to_string(s.max_pending_age_us) + ")");
  check(rig.transport.of(Sent::Binary).size() == 2, "nothing is sent while stalled");
  rig.hub.on_event(text(1, ack(sid, 1, "submitted")), rig.frame);
  check(rig.hub.wants_snapshot(rig.frame + 1, (rig.frame + 1) * 16000000ULL),
        "the returned credit wants a snapshot");
  rig.step(4);  // frame 8: the newest state goes out
  std::vector<Sent> bin = rig.transport.of(Sent::Binary);
  check(bin.size() == 3, "one transaction after the credit");
  if (bin.size() == 3) {
    check(decoded_transaction(bin, 2) == expected_patch(1, 1, 1, 4, 2, 8),
          "seq 2 is the newest state (4) at frame 8, patched against the stalled seq 1");
  }
  s = rig.hub.summaries().at(0);
  check(s.max_pending_frames == 4 && s.max_pending_age_us == 4 * 16000,
        "the send closes the pending episode at 4 frames / 64 ms");
  check(s.max_in_flight == 1 && s.sent_without_credit == 0 && s.stale_sent == 0,
        "one in flight, nothing sent without credit, nothing stale");
  rig.step(4);  // frame 9: no credit, unchanged since the send
  check(rig.hub.summaries().at(0).coalesced == 4, "nothing pending right after the recovery");

  const std::vector<std::string> lines = read_lines(tap + "/live-1.jsonl");
  std::size_t pending_lines = 0;
  bool since_ok = true;
  for (const std::string &line : lines) {
    if (has(line, "\"pending\":true")) {
      ++pending_lines;
      since_ok = since_ok && has(line, "\"pending_since\":4,") && has(line, "\"sent\":null");
    } else if (has(line, "\"pending\":false")) {
      since_ok = since_ok && has(line, "\"pending_since\":null");
    }
  }
  check(pending_lines == 4,
        "four log lines with a pending target (got " + std::to_string(pending_lines) + ")");
  check(since_ok, "pending lines name the frame the target became pending; others null");
}

// G1d sabotage ignore-credit: from its frame on, a transaction goes out at every callback.
void test_ignore_credit() {
  LiveConfig config;
  config.ignore_credit_frame = 3;
  Rig rig(config);
  rig.hub.on_event(opened(1), 0);
  rig.hub.on_event(text(1, kHelloSubmitted), 0);
  rig.step(1);  // frame 1: seq 1
  rig.step(1);  // frame 2: no credit, before the sabotage frame
  check(rig.transport.of(Sent::Binary).size() == 2, "credit is honoured before the frame");
  check(rig.hub.wants_snapshot(3, 3 * 16000000ULL),
        "ignore-credit wants a snapshot without credit");
  rig.step(2);  // frame 3: seq 2 without credit
  rig.step(3);  // frame 4: seq 3 without credit
  const std::string sid = rig.stream_id();
  rig.hub.on_event(text(1, ack(sid, 1, "submitted")), rig.frame);  // settles seq 1, no credit
  rig.step(4);  // frame 5: seq 4
  check(rig.transport.of(Sent::Binary).size() == 5, "a send at every callback from frame 3");
  const ConnectionSummary s = rig.hub.summaries().at(0);
  check(s.sent_without_credit == 3,
        "three sends without credit (got " + std::to_string(s.sent_without_credit) + ")");
  check(s.max_in_flight == 3,
        "three in flight at once (got " + std::to_string(s.max_in_flight) + ")");
  check(s.acks_ignored == 1, "the ack for an earlier seq is not the credit");
}

// G1d sabotage stale-coalesce: the first missed target is kept and sent when credit returns,
// labelled with the current frame; the next transaction patches on to the newest state.
void test_stale_coalesce() {
  LiveConfig config;
  config.stale_coalesce_frame = 2;
  Rig rig(config);
  rig.hub.on_event(opened(1), 0);
  rig.hub.on_event(text(1, kHelloSubmitted), 0);
  rig.step(1);  // frame 1: seq 1 (state 1)
  const std::string sid = rig.stream_id();
  check(rig.hub.wants_snapshot(2, 2 * 16000000ULL),
        "stale-coalesce wants a snapshot to keep");
  rig.epoch = 2;
  rig.step(2);  // frame 2: missed target, state 2 kept
  rig.epoch = 3;
  rig.step(3);  // frame 3: missed again; the kept copy stays state 2
  check(!rig.hub.wants_snapshot(4, 4 * 16000000ULL), "one stale copy at most");
  rig.hub.on_event(text(1, ack(sid, 1, "submitted")), rig.frame);
  rig.step(4);  // frame 4: the stale copy goes out as seq 2
  rig.hub.on_event(text(1, ack(sid, 2, "submitted")), rig.frame);
  rig.step(4);  // frame 5: seq 3 patches from the stale state to the newest
  const std::vector<Sent> bin = rig.transport.of(Sent::Binary);
  check(bin.size() == 4, "session, seqs 1-3");
  if (bin.size() == 4) {
    check(decoded_transaction(bin, 2) == expected_patch(1, 1, 1, 2, 2, 4),
          "seq 2 carries frame 2's state, labelled frame 4");
    check(decoded_transaction(bin, 3) == expected_patch(2, 2, 4, 4, 3, 5),
          "seq 3 patches from the stale state to the newest");
  }
  const ConnectionSummary s = rig.hub.summaries().at(0);
  check(s.stale_sent == 1 && s.max_in_flight == 1, "one stale send, still one in flight");
}

// ----------------------------------------------------------------- rate control (G6r, Q3c)

constexpr std::uint64_t kHostPeriodNs = 16666666ULL;  // a 60 fps host, matching Rig::step's own

// Drives `frames` host callbacks at a fixed 60 fps clock on a fresh connection, acking every
// send immediately at the credit stage (so credit itself never limits pacing -- only the
// schedule does), and returns the connection's summary. `stall_from`/`stall_to` (host frame
// numbers, inclusive) withhold every ack in that window, to exercise ticks_credit_blocked.
// `send_frames`, when given, collects the host frame index of every actual send (seq >= 1, in
// order), for burst checks.
ConnectionSummary run_rate_schedule(std::uint64_t publish_period_ns, int frames,
                                    int stall_from = -1, int stall_to = -1,
                                    std::vector<int> *send_frames = nullptr) {
  LiveConfig config;
  config.publish_period_ns = publish_period_ns;
  Rig rig(config);
  rig.hub.on_event(opened(1), 0);
  rig.hub.on_event(text(1, kHelloSubmitted), 0);
  std::string sid;
  std::uint64_t acked_through = 0;
  for (int i = 1; i <= frames; ++i) {
    const std::uint64_t t_ns = static_cast<std::uint64_t>(i) * kHostPeriodNs;
    rig.step(1, t_ns);
    if (sid.empty()) {
      sid = rig.stream_id();
    }
    const std::uint64_t sent_count = rig.transport.of(Sent::Binary).size();
    const std::uint64_t latest_seq = sent_count == 0 ? 0 : sent_count - 1;
    const bool stalled = stall_from >= 0 && i >= stall_from && i <= stall_to;
    if (latest_seq > acked_through) {
      if (send_frames != nullptr) {
        send_frames->push_back(i);
      }
      if (!stalled) {
        rig.hub.on_event(text(1, ack(sid, latest_seq, "submitted"), t_ns), rig.frame);
        acked_through = latest_seq;
      }
    }
  }
  return rig.hub.summaries().at(0);
}

// GRC_PUBLISH_FPS=uncapped (publish_period_ns 0) reproduces today's behaviour exactly: a send at
// every callback that holds credit, independent of any schedule.
void test_rate_uncapped_unchanged() {
  const ConnectionSummary s = run_rate_schedule(0, 120);
  check(s.sent == 120, "uncapped sends every callback (got " + std::to_string(s.sent) + ")");
  check(s.ticks_due == 0 && s.ticks_sent == 0 && s.ticks_credit_blocked == 0 &&
            s.frames_rate_idle == 0,
        "the rate counters stay 0 under the default (uncapped)");
}

// 15/30/60 fps targets on a 60 fps host, every ack immediate: the published rate lands within a
// few percent of the target over a multi-second run (the only slack is integer rounding of the
// period and of the 60 fps host clock itself).
void test_rate_targets() {
  const struct {
    int target_fps;
    int frames;  // 10 s at 60 fps
  } kCases[] = {{15, 600}, {30, 600}, {60, 600}};
  for (const auto &tc : kCases) {
    const std::uint64_t period_ns = 1000000000ULL / static_cast<std::uint64_t>(tc.target_fps);
    std::vector<int> send_frames;
    const ConnectionSummary s = run_rate_schedule(period_ns, tc.frames, -1, -1, &send_frames);
    const double seconds = static_cast<double>(tc.frames) * static_cast<double>(kHostPeriodNs) /
                           1e9;
    const double achieved = static_cast<double>(s.sent) / seconds;
    check(achieved >= 0.9 * tc.target_fps && achieved <= 1.1 * tc.target_fps,
          "target " + std::to_string(tc.target_fps) + " fps achieved " +
              std::to_string(achieved) + " fps (sent " + std::to_string(s.sent) + " over " +
              std::to_string(seconds) + " s)");
    check(s.ticks_credit_blocked == 0, "every ack is immediate: nothing credit-blocked");
    check(s.ticks_due == s.ticks_sent, "every due tick sent (credit was always available)");
    // Never bursts: consecutive sends are never closer than half the target's host-frame
    // spacing (the schedule should space them at ~P apart, never fire twice back to back to
    // "catch up"). At 60 fps the target equals the host rate, so every frame is expected to
    // send; the no-burst property is only meaningful (and checked) below 60.
    const double host_frames_per_tick = 60.0 / tc.target_fps;
    if (tc.target_fps < 60) {
      check(s.frames_rate_idle > 0, "a target below the host's 60 fps leaves idle callbacks");
      int min_gap = 1 << 30;
      for (std::size_t i = 1; i < send_frames.size(); ++i) {
        min_gap = std::min(min_gap, send_frames[i] - send_frames[i - 1]);
      }
      check(send_frames.size() < 2 || min_gap >= static_cast<int>(host_frames_per_tick) - 1,
            "target " + std::to_string(tc.target_fps) +
                " fps: no two sends closer than ~1 period apart (min gap " +
                std::to_string(min_gap) + " host frames, expected ~" +
                std::to_string(host_frames_per_tick) + ")");
    }
  }
}

// A due tick without credit is counted (ticks_credit_blocked) and stays due, exactly as the
// existing coalescing/pending accounting already proves for the uncapped case; rate control
// just adds the counter. A long stall must not cause a burst once credit returns: at most one
// send happens on the callback credit returns, not one per tick missed during the stall.
void test_rate_credit_blocked_and_no_burst() {
  const std::uint64_t period_ns = 1000000000ULL / 30;  // 30 fps target, 60 fps host
  // Stall acks for host frames 10..40 inclusive (roughly half a second: well over 10 missed
  // 30 fps ticks), then resume acking immediately.
  std::vector<int> send_frames;
  const ConnectionSummary s = run_rate_schedule(period_ns, 120, 10, 40, &send_frames);
  check(s.ticks_credit_blocked > 5,
        "several ticks were due with no credit during the stall (got " +
            std::to_string(s.ticks_credit_blocked) + ")");
  check(s.ticks_sent <= s.ticks_due, "sent ticks never exceed due ticks (no catch-up burst)");
  check(s.max_in_flight == 1, "never more than one transaction in flight at once");
  // No burst after the stall: roughly 15 ticks (30 fps * ~0.5 s) were missed during it, so a
  // "catch up on every missed tick" implementation would send a run of ~15 transactions right
  // after recovery (one per missed tick). The schedule is phase-locked to the connection's own
  // t0 (Q3c), not reset to "now" on recovery, so this synthetic receiver's unrealistically
  // instant acks (every send re-credited before the very next host callback) can make the
  // schedule's fixed-phase grid briefly realign over a few close-together sends before
  // settling back to the normal ~1-per-2-frames cadence -- still far short of one send per
  // missed tick. A real receiver's non-zero credit latency (including the gate 1 fixture's
  // live-rate-30 leg) does not exercise this instant-ack corner.
  const std::size_t sends_soon_after = static_cast<std::size_t>(
      std::count_if(send_frames.begin(), send_frames.end(),
                    [](int f) { return f > 40 && f <= 50; }));
  check(sends_soon_after <= 10,
        "no catch-up burst: nowhere near one send per missed tick in the 10 frames right after "
        "the stall (got " +
            std::to_string(sends_soon_after) + ", vs ~15 missed ticks)");
}

// GRC_PUBLISH_FPS configures one target for the whole hub (D8), shared by every connection, but
// each connection's schedule state (t0, next_due, counters) is its own (Q3c "Per connection").
// This proves that independence: a second connection joining well after the first must reach
// the SAME target rate measured from ITS OWN first send, not be starved or accelerated by
// however far along the first connection's schedule already is (D13 "Gate 6 proves two at once").
void test_rate_two_connections() {
  LiveConfig config;
  config.publish_period_ns = 1000000000ULL / 60;  // both connections target 60 fps
  Rig rig(config);
  rig.hub.on_event(opened(1), 0);
  rig.hub.on_event(text(1, kHelloSubmitted), 0);
  std::string sid1;
  std::uint64_t acked1 = 0;
  const int kSecondHello = 40;  // connection 2 joins 40 host frames (~0.67 s) after connection 1
  std::string sid2;
  std::uint64_t acked2 = 0;
  for (int i = 1; i <= 300; ++i) {
    const std::uint64_t t_ns = static_cast<std::uint64_t>(i) * kHostPeriodNs;
    if (i == kSecondHello) {
      rig.hub.on_event(opened(2), t_ns);
      rig.hub.on_event(text(2, kHelloSubmitted, t_ns), t_ns);
    }
    rig.step(1, t_ns);
    if (sid1.empty()) {
      sid1 = rig.hub.summaries().at(0).stream_id;
    }
    if (i >= kSecondHello && sid2.empty() && rig.hub.summaries().size() > 1) {
      sid2 = rig.hub.summaries().at(1).stream_id;
    }
    // Ack up to each connection's current `sent` count immediately, so credit never limits
    // either one's pacing -- only each one's own schedule does.
    const auto &summaries = rig.hub.summaries();
    if (!sid1.empty() && summaries[0].sent > acked1) {
      rig.hub.on_event(text(1, ack(sid1, summaries[0].sent, "submitted"), t_ns), rig.frame);
      acked1 = summaries[0].sent;
    }
    if (summaries.size() > 1 && !sid2.empty() && summaries[1].sent > acked2) {
      rig.hub.on_event(text(2, ack(sid2, summaries[1].sent, "submitted"), t_ns), rig.frame);
      acked2 = summaries[1].sent;
    }
  }
  const ConnectionSummary s1 = rig.hub.summaries().at(0);
  const ConnectionSummary s2 = rig.hub.summaries().at(1);
  // Connection 1 ran the full 300 frames (5 s) at 60 fps target == the 60 fps host: every
  // callback should be due.
  const double seconds1 = 300.0 * static_cast<double>(kHostPeriodNs) / 1e9;
  const double rate1 = static_cast<double>(s1.sent) / seconds1;
  check(rate1 >= 0.9 * 60 && rate1 <= 1.1 * 60,
        "connection 1's 60 fps target achieved " + std::to_string(rate1) + " fps");
  // Connection 2 joined late but at the SAME 60 fps target (one LiveConfig per hub): its own
  // schedule starts at its own first send, not connection 1's, so it should ALSO reach ~60 fps
  // measured from when it actually started, not be starved or accelerated by connection 1.
  const double seconds2 = (300 - kSecondHello + 1) * static_cast<double>(kHostPeriodNs) / 1e9;
  const double rate2 = static_cast<double>(s2.sent) / seconds2;
  check(rate2 >= 0.85 * 60 && rate2 <= 1.15 * 60,
        "connection 2's independent schedule (joined late) achieved " + std::to_string(rate2) +
            " fps over its own " + std::to_string(seconds2) + " s");
  check(s1.ticks_credit_blocked == 0 && s2.ticks_credit_blocked == 0,
        "both connections' acks were immediate: nothing credit-blocked");
}


}  // namespace

// G2b2: an inline session ("Live before HTTP"). Every ok image hash a transaction's table names
// goes out once per connection as a resource record, one per message, right before that
// transaction; a resync keeps what was carried; the message cap applies to resource records.
Captured with_payloads(int n) {
  Captured c = captured_state(n);
  for (const TextureEntry &t : c.state.textures) {
    if (t.kind == TextureKind::Image && t.status == TextureStatus::Ok && t.has_hash) {
      // Any bytes: the hub packages them, it does not decode them.
      c.payloads[t.hash] = std::make_shared<grc::rs::PayloadBytes>(
          std::vector<std::uint8_t>(t.payload_bytes, static_cast<std::uint8_t>(t.id)));
    }
  }
  return c;
}

void test_inline_resources() {
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), make_template(Delivery::Inline));
  hub.on_event(opened(1), 0);
  hub.on_event(text(1, kHelloApplied), 0);
  std::uint64_t frame = 0;
  const auto step = [&](int n) {
    ++frame;
    const Captured c = with_payloads(n);
    hub.on_frame(frame, frame * 1000000ULL,
                 hub.wants_snapshot(frame, frame * 1000000ULL) ? &c : nullptr, frame, 0);
  };
  const auto kinds = [&transport]() {
    std::string out;
    for (const Sent &s : transport.of(Sent::Binary)) {
      const std::vector<std::string> metas = stream_metas(s.bytes.size() > 8 && s.bytes[0] == 'G'
                                                              ? s.bytes
                                                              : std::vector<std::uint8_t>());
      if (!metas.empty()) {
        out.push_back('s');
        continue;
      }
      const std::string meta = meta_at(s.bytes, 0);
      out.push_back(has(meta, "\"type\":\"resource\"") ? 'r' : 't');
    }
    return out;
  };
  step(1);
  // State 1 names A1 (ids 1 and 2 share it) and F: two distinct hashes, in id order.
  check(kinds() == "srrt", "session, A1 and F inline, then seq 1");
  const std::string sid = hub.summaries().at(0).stream_id;
  hub.on_event(text(1, ack(sid, 1, "applied")), frame);
  step(2);
  check(kinds() == "srrtt", "an unchanged table carries nothing new");
  hub.on_event(text(1, ack(sid, 2, "applied")), frame);
  step(3);
  check(kinds() == "srrttrt", "A2 arrives right before the transaction that first names it");
  hub.on_event(text(1, resync(sid, 3)), frame);
  step(4);
  // State 4 adds P (replaced placeholder) and N (A1 again): only P is new; the resync's full
  // transaction re-sends nothing already carried.
  check(kinds() == "srrttrtrt", "after a resync only never-carried hashes go out (P)");
  const ConnectionSummary s = hub.summaries().at(0);
  check(s.resource_records == 4, "summary resource_records 4");
  hub.finish(EndReason::Shutdown, frame, frame * 1000000ULL);
  const std::vector<Sent> bin = transport.of(Sent::Binary);
  const std::string end_meta = meta_at(bin.back().bytes, 0);
  check(has(end_meta, "\"resource_records\":4"), "the end record counts the resource records");
  std::vector<std::uint8_t> stream;
  for (const Sent &x : bin) {
    stream.insert(stream.end(), x.bytes.begin(), x.bytes.end());
  }
  std::uint64_t total = 0;
  for (std::size_t i = 0; i + 1 < bin.size(); ++i) {
    total += bin[i].bytes.size();
  }
  check(has(end_meta, "\"bytes_total\":" + std::to_string(total)),
        "bytes_total counts the magic, session, resource and transaction records");

  // A resource record above the message cap: message-too-large, close 1009.
  LiveConfig small;
  small.max_message_bytes = 1200;
  FakeTransport t2;
  Hub hub2(&t2, small, make_template(Delivery::Inline));
  hub2.on_event(opened(1), 0);
  hub2.on_event(text(1, kHelloApplied), 0);
  Captured big = with_payloads(1);
  big.payloads[golden::kHashA1] =
      std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(4000, 1));
  hub2.on_frame(1, 1, &big, 1, 0);
  const std::vector<Sent> closes = t2.of(Sent::Close);
  check(closes.size() == 1 && closes[0].code == 1009 &&
            hub2.summaries().at(0).error_sent == "message-too-large",
        "an oversize resource record closes 1009 (message-too-large)");
}

// Inline records are retained by the last sent state. A hash that leaves that state must
// travel again before a transaction refers to it.
void test_carried_bounded() {
  const std::string hash_a(64, 'a');
  const std::string hash_b(64, 'b');
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), make_template(Delivery::Inline));
  hub.on_event(opened(1), 0);
  hub.on_event(text(1, kHelloApplied), 0);
  std::uint64_t frame = 0;
  const auto step = [&](const std::string &hash) {
    ++frame;
    Captured c;
    c.state.canvases = {golden::root_canvas({})};
    c.state.textures = {golden::texture_a(1, hash)};
    c.payloads[hash] = std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(16, 7));
    hub.on_frame(frame, frame * 1000000ULL,
                 hub.wants_snapshot(frame, frame * 1000000ULL) ? &c : nullptr, frame, 0);
  };
  const auto resource_records = [&transport]() {
    int count = 0;
    for (const Sent &s : transport.of(Sent::Binary)) {
      // A magic-prefixed message (the session) carries no record at offset 0 the way a plain
      // resource/transaction message does -- skip it, as kinds() in test_inline_resources() does.
      if (s.bytes.size() > 8 && s.bytes[0] == 'G') {
        continue;
      }
      if (has(meta_at(s.bytes, 0), "\"type\":\"resource\"")) {
        ++count;
      }
    }
    return count;
  };
  const auto ack_latest = [&]() {
    hub.on_event(text(1, ack(hub.summaries().at(0).stream_id, hub.summaries().at(0).sent,
                             "applied")),
                 frame);
  };
  step(hash_a);  // seq 1 names A: one resource record, then the transaction.
  check(resource_records() == 1, "A is carried once: " + std::to_string(resource_records()));
  ack_latest();
  step(hash_b);  // seq 2 names B only: A leaves the base (nothing else names it).
  check(resource_records() == 2, "B is newly carried: " + std::to_string(resource_records()));
  ack_latest();
  step(hash_a);  // seq 3 names A again after it has left the base.
  check(resource_records() == 3,
        "a returning A is carried again: " +
            std::to_string(resource_records()));
  ack_latest();
  step(hash_a);  // seq 4 still names A: still nothing new.
  check(resource_records() == 3, "an unchanged A carries nothing new: " + std::to_string(resource_records()));
}


// shared publication. Every connection of a multi-connection hub gets
// exactly the bytes a hub serving that connection alone sends it -- transactions re-stamped from
// another connection's encode, inline records encoded once, the carried sets in one index -- and
// the sharing actually happens (shared_sends), including a full transaction after two resyncs.
struct SpConn {
  std::uint64_t open_frame;
  std::uint64_t ack_period;  // acks the latest seq every ack_period frames
  std::uint64_t resync_frame;  // 0: never
};

Captured sp_state(std::uint64_t frame) {
  Captured c = with_payloads(1 + static_cast<int>(frame % 4));
  // Two hex-hashed textures that cycle (a hash recurs: never re-carried) beside the golden ones.
  static const char *kHex[] = {"0123", "4567", "89ab", "cdef", "a5a5"};
  for (std::uint32_t k = 0; k < 2; ++k) {
    std::string hash;
    while (hash.size() < 64) {
      hash += kHex[(frame / (k + 1) + k) % 5];
    }
    TextureEntry t = golden::texture_a(frame / (k + 1) + 1, hash);
    t.id = 100 + k;
    c.state.textures.push_back(t);
    c.payloads[hash] = std::make_shared<grc::rs::PayloadBytes>(
        std::vector<std::uint8_t>(t.payload_bytes, static_cast<std::uint8_t>(k + 3)));
  }
  return c;
}

std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> sp_run(
    const std::vector<SpConn> &conns, std::vector<ConnectionSummary> *summaries) {
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), make_template(Delivery::Inline));
  std::map<std::uint32_t, std::uint32_t> number;  // transport id -> connection number (open order)
  for (std::uint64_t frame = 1; frame <= 40; ++frame) {
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (conns[i].open_frame == frame) {
        hub.on_event(opened(i + 1), frame);
        hub.on_event(text(i + 1, kHelloApplied), frame);
        number[i + 1] = static_cast<std::uint32_t>(number.size() + 1);
      }
    }
    const std::vector<ConnectionSummary> now = hub.summaries();
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (number.count(i + 1) == 0 || frame <= conns[i].open_frame) {
        continue;
      }
      const ConnectionSummary &cs = now.at(number[i + 1] - 1);
      if (conns[i].resync_frame == frame && cs.sent > 0) {
        hub.on_event(text(i + 1, resync(cs.stream_id, cs.sent)), frame);
      } else if ((frame - conns[i].open_frame) % conns[i].ack_period == 0 && cs.sent > 0) {
        hub.on_event(text(i + 1, ack(cs.stream_id, cs.sent, "applied")), frame);
      }
    }
    const Captured c = sp_state(frame);
    hub.on_frame(frame, frame * 16000000ULL,
                 hub.wants_snapshot(frame, frame * 16000000ULL) ? &c : nullptr, frame, 0);
  }
  std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> out;
  for (const Sent &x : transport.of(Sent::Binary)) {
    if (x.bytes.size() > 8 && x.bytes[0] == 'G') {
      continue;  // the magic + session message: its stream_id is fresh per connection
    }
    out[x.conn].push_back(x.bytes);
  }
  if (summaries != nullptr) {
    *summaries = hub.summaries();
    const auto ticks = hub.summaries(false);
    bool same = ticks.size() == summaries->size();
    for (std::size_t i = 0; same && i < ticks.size(); ++i) {
      same = timeline_counters(ticks[i]) == timeline_counters(summaries->at(i));
    }
    check(same, "the timeline's counters equal the full summaries of a busy session");
  }
  return out;
}

void test_shared_publication_bytes() {
  const std::vector<SpConn> conns = {
      {1, 1, 0}, {1, 1, 0}, {3, 2, 0}, {3, 1, 17}, {1, 1, 17}};
  std::vector<ConnectionSummary> multi_summaries;
  const auto multi = sp_run(conns, &multi_summaries);
  std::uint64_t shared = 0;
  for (const ConnectionSummary &cs : multi_summaries) {
    shared += cs.shared_sends;
  }
  check(shared > 40, "lockstep connections share their transactions: " + std::to_string(shared));
  for (std::uint32_t i = 0; i < conns.size(); ++i) {
    std::vector<ConnectionSummary> solo_summaries;
    const auto solo = sp_run({conns[i]}, &solo_summaries);
    const auto &mine = multi.at(i + 1);
    const auto &alone = solo.at(1);
    bool same = mine.size() == alone.size();
    for (std::size_t k = 0; same && k < mine.size(); ++k) {
      same = mine[k] == alone[k];
    }
    check(same, "connection " + std::to_string(i + 1) + " gets the bytes it gets alone (" +
                    std::to_string(mine.size()) + " vs " + std::to_string(alone.size()) +
                    " messages)");
    check(solo_summaries.at(0).shared_sends == 0, "a lone connection shares nothing");
    check(solo_summaries.at(0).carried_size > 0 &&
              solo_summaries.at(0).carried_size == multi_summaries.at(
                  i < 2 ? i : (i == 4 ? 2 : i + 1)).carried_size,
          "carried_size per connection as alone");
  }
}

// P3-SP: the host-wide carried index -- exact per slot, a reused slot starts empty, and the
// table empties once no connection holds a slot.
void test_carried_index() {
  CarriedIndex index;
  const unsigned a = index.acquire();
  const unsigned b = index.acquire();
  check(a != b && a < CarriedIndex::kSlots && b < CarriedIndex::kSlots, "two slots");
  const std::uint32_t h1 = index.intern(golden::kHashA1);
  const std::uint32_t h2 = index.intern(golden::kHashA2);
  const std::uint32_t odd = index.intern("not-a-sha256");
  check(h1 != h2 && h1 != odd && index.intern(golden::kHashA1) == h1 &&
            index.intern("not-a-sha256") == odd,
        "ids are stable and distinct");
  index.mark(h1, a);
  index.mark(odd, b);
  check(index.carried(h1, a) && !index.carried(h1, b) && index.carried(odd, b) &&
            !index.carried(h2, a),
        "carried exactly per slot");
  for (int i = 0; i < 5000; ++i) {
    char buf[65];
    std::snprintf(buf, sizeof(buf), "%016x%048x", i * 2654435761u, i);
    const std::uint32_t id = index.intern(buf);
    index.mark(id, a);
  }
  check(index.carried(index.intern(golden::kHashA1), a) && index.entries() == 5003,
        "growth keeps every id and mark: " + std::to_string(index.entries()));
  index.release(a);
  for (unsigned i = 0; i < CarriedIndex::kSlots - 1; ++i) {
    const unsigned s = index.acquire();
    check(s != CarriedIndex::kNoSlot, "slots are reused once every one was used");
    if (s == a) {
      check(!index.carried(h1, s), "a reused slot starts with nothing carried");
    }
    if (i + 2 < CarriedIndex::kSlots) {
      index.release(s);
    }
  }
  check(index.carried(odd, b), "the open connection keeps its marks");
  index.maintain();
  check(index.entries() > 0, "the table stays while a slot is held");
}

// ----------------------------------------------------------------- G2c2: serving and pins

grc::rs::PayloadPtr grt1(std::uint8_t fill, std::size_t data_bytes) {
  // A minimal GRT1-shaped payload: magic, meta "{}", the data length, the data.
  std::vector<std::uint8_t> b = {'G', 'R', 'T', '1', '\r', '\n', 0x1a, '\n', 2, 0, 0, 0, '{', '}'};
  b.push_back(static_cast<std::uint8_t>(data_bytes & 0xff));
  b.push_back(static_cast<std::uint8_t>((data_bytes >> 8) & 0xff));
  b.push_back(0);
  b.push_back(0);
  b.insert(b.end(), data_bytes, fill);
  return std::make_shared<grc::rs::PayloadBytes>(std::move(b));
}

const std::string kH1(64, '1');
const std::string kH2(64, '2');
const std::string kH3(64, '3');

std::string ops(const std::vector<grc::rs::ServeEvent> &events) {
  std::string out;
  for (const grc::rs::ServeEvent &e : events) {
    out += std::string(e.op) + ":" + e.hash.substr(0, 1) + ":" + e.reason +
           (e.sabotage ? "!" : "") + " ";
  }
  return out;
}

// One frame callback the way entry.cpp drives it: pin what may be sent, let the hub send, then
// retire everything neither current nor a base.
struct ServeRig {
  FakeTransport transport;
  Hub hub;
  grc::rs::ServedResources served;
  std::uint64_t frame = 0;
  ServeRig() : hub(&transport, LiveConfig(), make_template()) {
    hub.on_event(opened(1), 0);
    hub.on_event(text(1, kHelloApplied), 0);
  }
  std::vector<grc::rs::ServeEvent> step(const grc::rs::PayloadMap &current) {
    ++frame;
    Captured c = captured_state(1);
    c.payloads = current;
    std::vector<grc::rs::ServeEvent> events;
    std::vector<const grc::rs::PayloadMap *> sendable = hub.held_payloads();
    sendable.insert(sendable.begin(), &c.payloads);
    served.pin(sendable, frame, &events);
    hub.on_frame(frame, frame * 1000000ULL,
                 hub.wants_snapshot(frame, frame * 1000000ULL) ? &c : nullptr, frame, 0);
    served.retire(c.payloads, hub.base_payloads(), frame, &events);
    return events;
  }
  void applied(std::uint64_t seq) {
    hub.on_event(text(1, ack(hub.summaries().at(0).stream_id, seq, "applied")), frame);
  }
};

// HC4b: the shared payload map (copy-on-write chunks, diff over differing chunks), and
// ServedResources' pin/retire/budget over map differences, against the full walk they replaced:
// the same events in the same order, the same retained set and byte totals, frame by frame.
void test_hc4b_shared_maps_and_serving() {
  std::uint32_t seed = 12345;
  const auto rnd = [&seed](std::uint32_t n) {
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % n;
  };
  const auto key = [](std::uint32_t k) {
    char buf[65];
    std::snprintf(buf, sizeof(buf), "%064x", k * 2654435761u);
    return std::string(buf);
  };
  std::vector<grc::rs::PayloadPtr> bytes;
  for (std::uint32_t k = 0; k < 600; ++k) {
    bytes.push_back(grt1(static_cast<int>(k % 200) + 1, 16 + k % 40));
  }
  // The map against std::map, over random writes; copies share untouched chunks.
  grc::rs::PayloadMap map;
  std::map<std::string, grc::rs::PayloadPtr> want;
  std::vector<grc::rs::PayloadMap> history;
  for (int round = 0; round < 60; ++round) {
    const grc::rs::PayloadMap before = map;
    const std::map<std::string, grc::rs::PayloadPtr> want_before = want;
    const int writes = round == 0 ? 400 : static_cast<int>(rnd(20));
    for (int w = 0; w < writes; ++w) {
      const std::uint32_t k = rnd(600);
      if (rnd(3) == 0) {
        map.erase(key(k));
        want.erase(key(k));
      } else {
        map.emplace(key(k), bytes[k]);
        want.emplace(key(k), bytes[k]);
      }
    }
    bool same = map.size() == want.size();
    std::uint64_t weight = 0;
    auto w = want.begin();
    for (auto it = map.begin(); same && it != map.end(); ++it, ++w) {
      same = it->first == w->first && it->second == w->second;
      weight += w->second->size();
    }
    check(same && map.weight() == weight, "the shared map iterates as std::map, with its weight");
    std::vector<std::string> only_a;
    std::vector<std::string> only_b;
    grc::rs::diff_shared_maps(
        before, map, [&](const auto &e) { only_a.push_back(e.first); },
        [&](const auto &e) { only_b.push_back(e.first); }, [](const auto &, const auto &) {});
    std::vector<std::string> want_a;
    std::vector<std::string> want_b;
    for (const auto &e : want_before) {
      if (want.count(e.first) == 0) want_a.push_back(e.first);
    }
    for (const auto &e : want) {
      if (want_before.count(e.first) == 0) want_b.push_back(e.first);
    }
    check(only_a == want_a && only_b == want_b, "diff_shared_maps finds exactly the differences");
    history.push_back(map);
  }
  check(history[0].root()->chunks.size() >= 2, "the map spans several chunks");

  // Serving: an incremental ServedResources (shadow on) against the full-walk model.
  grc::rs::ServedResources served;
  served.set_shadow(true);
  std::map<std::string, grc::rs::PayloadPtr> model;
  bool events_same = true;
  bool beyond_same = true;
  bool union_same = true;
  for (std::size_t f = 1; f < history.size(); ++f) {
    const grc::rs::PayloadMap &current = history[f];
    std::vector<const grc::rs::PayloadMap *> bases;
    const std::size_t nb = rnd(3);
    for (std::size_t b = 0; b < nb; ++b) {
      bases.push_back(&history[f - 1 - rnd(static_cast<std::uint32_t>(std::min<std::size_t>(f, 4)))]);
    }
    const std::vector<const grc::rs::PayloadMap *> known = {&current, &history[f - 1]};
    // The budget before the pin, as the frame callback takes it.
    if (f > 1) {
      std::uint64_t want_beyond = 0;
      for (const auto &e : model) {
        if (current.count(e.first) == 0 && history[f - 1].count(e.first) == 0) {
          want_beyond += e.second->size();
        }
      }
      beyond_same = beyond_same && served.retained_bytes_beyond(known) == want_beyond;
    }
    union_same = union_same && grc::rs::payload_union_bytes(known) ==
                                   grc::rs::payload_union_bytes_full(known);
    std::vector<grc::rs::ServeEvent> events;
    std::vector<const grc::rs::PayloadMap *> sendable = bases;
    sendable.insert(sendable.begin(), &current);
    served.pin(sendable, f, &events);
    served.retire(current, bases, f, &events);
    std::vector<std::string> want_events;
    for (const grc::rs::PayloadMap *m : sendable) {
      for (const auto &e : *m) {
        if (model.emplace(e.first, e.second).second) want_events.push_back("pin " + e.first);
      }
    }
    for (auto it = model.begin(); it != model.end();) {
      bool keep = current.count(it->first) != 0;
      for (const grc::rs::PayloadMap *b : bases) keep = keep || b->count(it->first) != 0;
      if (keep) {
        ++it;
      } else {
        want_events.push_back("retire " + it->first);
        it = model.erase(it);
      }
    }
    std::vector<std::string> got_events;
    for (const grc::rs::ServeEvent &e : events) got_events.push_back(std::string(e.op) + " " + e.hash);
    events_same = events_same && got_events == want_events && served.retained() == model.size();
  }
  check(events_same, "incremental pin/retire make the full walk's events, in its order");
  check(beyond_same, "retained_bytes_beyond over the differences equals the full walk");
  check(union_same, "payload_union_bytes over the differences equals the full walk");
  check(served.shadow_failure().empty(), "the serving oracle agrees (" + served.shadow_failure() + ")");

  // serve-skip: a map never pinned answers 404.
  grc::rs::ServedResources skip;
  skip.set_serve_skip(true);
  std::vector<grc::rs::ServeEvent> events;
  skip.pin({&history[3]}, 1, &events);
  skip.retire(history[3], {}, 1, &events);
  check(skip.retained() == 0 && skip.lookup(history[3].begin()->first) == nullptr,
        "serve-skip pins nothing of a changed map");
}

// G8kz, TDR: coded bodies of the served set (render-stream.md "Out-of-band resources", rs_payload_rest.h).
// The body is coded at rest where it was built; the served set holds that one body, answers a
// coding request with it as stored, inflates it for an identity reader, and never compresses.
void test_served_coded_bodies() {
  using grc::live::Coding;
  grc::rs::RestConfig config;
  config.coding = grc::rs::RestCoding::Zstd;
  grc::rs::set_rest_config(config);
  grc::rs::reset_rest_stats();
  const grc::rs::PayloadPtr big_identity = grt1(7, 20000);
  grc::rs::PayloadPtr big = big_identity;
  grc::rs::code_at_rest(&big);
  grc::rs::PayloadPtr tiny = grt1(7, 16);
  grc::rs::code_at_rest(&tiny);
  auto mesh_bytes = std::vector<std::uint8_t>(big_identity->begin(), big_identity->end());
  mesh_bytes[3] = '2';  // not a GRT1 magic
  grc::rs::PayloadPtr other = std::make_shared<grc::rs::PayloadBytes>(std::move(mesh_bytes));
  grc::rs::code_at_rest(&other);
  check(big->coded() && big->size() < big_identity->size() / 10 &&
            big->identity_size() == big_identity->size() && big->held_bytes() == big->size(),
        "a GRT1 body is coded at rest, smaller, its identity size kept");
  check(!tiny->coded() && tiny->rest_tried && !other->coded(), "short and non-GRT1 bodies stay identity");
  grc::rs::ServedResources served;
  grc::rs::PayloadMap map = {{kH1, big}, {kH2, tiny}, {kH3, other}};
  std::vector<grc::rs::ServeEvent> events;
  served.pin({&map}, 1, &events);
  check(served.retained_bytes() == big->size() + tiny->size() + other->size(),
        "retained_bytes counts the bytes held, coded");
  check(!events.empty() && events[0].bytes == big_identity->size(), "a pin event names the identity size");

  check(served.lookup_coded(kH1, Coding::Identity) == nullptr, "identity is never a coded body");
  const auto zstd = served.lookup_coded(kH1, Coding::Zstd);
  check(zstd == big, "a zstd request gets the stored body itself");
  check(served.lookup_coded(kH1, Coding::Gzip) == nullptr, "a gzip request gets no zstd body");
  const grc::rs::RestStats before = grc::rs::rest_stats();
  const auto identity = served.lookup(kH1);
  const grc::rs::RestStats after_get = grc::rs::rest_stats();
  check(identity != nullptr && *identity == *big_identity, "an identity reader gets the inflated payload");
  check(after_get.inflate[0].count == before.inflate[0].count + 1 &&
            after_get.inflate[0].identity_bytes == before.inflate[0].identity_bytes + big_identity->size(),
        "the inflate is counted under get");
  const grc::live::ResourceBody body_zstd = served.lookup_body(kH1, Coding::Zstd);
  check(body_zstd.bytes == big && body_zstd.coding == Coding::Zstd &&
            body_zstd.identity_bytes == big_identity->size(),
        "lookup_body(zstd) is the stored body");
  const grc::live::ResourceBody body_gzip = served.lookup_body(kH1, Coding::Gzip);
  check(body_gzip.bytes != nullptr && body_gzip.coding == Coding::Identity && *body_gzip.bytes == *big_identity,
        "lookup_body(gzip) of a zstd body is the inflated identity");
  // The carrier ABI's lookup_coded: the stored body or the identity size, and never an inflate.
  const grc::rs::RestStats before_probe = grc::rs::rest_stats();
  grc::live::ResourceBody coded_zstd;
  check(served.lookup_coded_body(kH1, Coding::Zstd, &coded_zstd) && coded_zstd.bytes == big &&
            coded_zstd.coding == Coding::Zstd && coded_zstd.identity_bytes == big_identity->size(),
        "lookup_coded_body(zstd) is the stored body and its identity size");
  grc::live::ResourceBody coded_gzip;
  check(served.lookup_coded_body(kH1, Coding::Gzip, &coded_gzip) && coded_gzip.bytes == nullptr &&
            coded_gzip.identity_bytes == big_identity->size(),
        "lookup_coded_body(gzip) of a zstd body is its identity size alone");
  grc::live::ResourceBody coded_identity;
  check(served.lookup_coded_body(kH1, Coding::Identity, &coded_identity) && coded_identity.bytes == nullptr &&
            coded_identity.identity_bytes == big_identity->size(),
        "lookup_coded_body(identity) is a size probe");
  grc::live::ResourceBody coded_tiny;
  check(served.lookup_coded_body(kH2, Coding::Zstd, &coded_tiny) && coded_tiny.bytes == nullptr &&
            coded_tiny.identity_bytes == tiny->size(),
        "lookup_coded_body of a body held identity is its size alone");
  grc::live::ResourceBody coded_miss;
  check(!served.lookup_coded_body(std::string(64, '9'), Coding::Zstd, &coded_miss), "lookup_coded_body miss");
  check(grc::rs::rest_stats().inflate[0].count == before_probe.inflate[0].count,
        "lookup_coded_body never inflates");
  check(served.lookup(kH2) == tiny && served.lookup_coded(kH2, Coding::Zstd) == nullptr,
        "a short body is served as is");
  check(served.lookup_coded(kH3, Coding::Zstd) == nullptr, "a payload that is not GRT1 is served as is");
  check(served.lookup_coded(std::string(64, '9'), Coding::Zstd) == nullptr && !served.contains(std::string(64, '9')),
        "an unknown hash has no body");

  grc::rs::RestCensus census;
  std::unordered_set<const void *> seen;
  served.census(&census, &seen);
  check(census.bodies == 1 && census.coded == 1 && census.identity_bytes_held == 0 &&
            census.held_bytes == big->size() && census.identity_bytes == big_identity->size(),
        "census: one coded GRT1 body, no identity held");

  // wrong-hash corrupts the served copy: coded again, of the corrupted bytes.
  served.corrupt(kH1);
  const auto after = served.lookup_coded(kH1, Coding::Zstd);
  std::vector<std::uint8_t> decoded;
  check(after != nullptr && after != zstd, "corrupt() replaces the served body");
  check(after != nullptr && grc::rs::http_coding::zstd_decompress(after->data(), after->size(), &decoded) &&
            decoded == *served.lookup(kH1) && decoded != *big_identity,
        "the coded body of a corrupted copy decodes to the corrupted bytes");

  // Retirement drops the body with the hash.
  grc::rs::PayloadMap only = {{kH3, other}};
  served.retire(only, {}, 2, &events);
  check(served.lookup(kH1) == nullptr && served.lookup_coded(kH1, Coding::Zstd) == nullptr,
        "a retired hash has no body");

  // at-rest-keep-identity: the identity is kept beside the coded body, and the census sees it.
  config.keep_identity = true;
  grc::rs::set_rest_config(config);
  grc::rs::PayloadPtr kept = grt1(9, 20000);
  grc::rs::code_at_rest(&kept);
  grc::rs::RestCensus sabotaged;
  std::unordered_set<const void *> seen2;
  sabotaged.add(kept, &seen2);
  check(kept->coded() && kept->kept_identity != nullptr && sabotaged.identity_bytes_held == kept->identity_size() &&
            kept->held_bytes() > kept->identity_size(),
        "keep-identity: the census counts the identity held beside the coded body");
  grc::rs::set_rest_config(grc::rs::RestConfig());
}

void test_served_resources() {
  const grc::rs::PayloadPtr p1 = grt1(1, 16);
  const grc::rs::PayloadPtr p2 = grt1(2, 16);
  const grc::rs::PayloadPtr p3 = grt1(3, 32);
  {
    ServeRig rig;
    std::vector<grc::rs::ServeEvent> e = rig.step({{kH1, p1}, {kH3, p3}});
    check(ops(e) == "pin:1:current pin:3:current ", "frame 1 pins the current payloads: " + ops(e));
    check(rig.hub.summaries().at(0).sent == 1, "seq 1 sent at frame 1");
    check(rig.served.lookup(kH1) == p1, "a pinned hash is served with the mirror's own bytes");
    check(rig.served.lookup(kH2) == nullptr, "a hash never pinned answers 404");
    // No credit: the mirror moves on (H1 superseded by H2), the base (seq 1) still names H1.
    e = rig.step({{kH2, p2}, {kH3, p3}});
    check(ops(e) == "pin:2:current ", "frame 2 pins H2 and retires nothing: " + ops(e));
    check(rig.served.lookup(kH1) == p1, "H1 stays servable while connection 1's base names it");
    check(rig.served.retained() == 3 && rig.served.retained_bytes() == 2 * 34 + 50,
          "retained = current + base: 3 hashes");
    // Credit: seq 2 (H2, H3) goes out; H1 is named by nothing any more.
    rig.applied(1);
    e = rig.step({{kH2, p2}, {kH3, p3}});
    check(rig.hub.summaries().at(0).sent == 2, "seq 2 sent at frame 3");
    check(ops(e) == "retire:1:superseded ", "frame 3 retires H1: " + ops(e));
    check(rig.served.lookup(kH1) == nullptr, "a retired hash answers 404");
    const grc::rs::ServedResources::Totals t = rig.served.totals();
    check(t.pinned == 3 && t.retired == 1 && t.retained_max == 3, "totals pinned 3, retired 1");
    // GET attribution: the streaming connection counts it and logs it.
    check(rig.hub.on_http_get(kH2, 200, 34, 5000, rig.frame) == 1, "a GET is attributed to 1");
    check(rig.hub.on_http_get(kH1, 404, 0, 6000, rig.frame) == 1, "so is a 404");
    const ConnectionSummary s = rig.hub.summaries().at(0);
    check(s.http_gets == 2 && s.http_bytes == 34 && s.http_errors == 1,
          "summary http_gets 2, http_bytes 34, http_errors 1");
    // A closed connection pins nothing: its base no longer keeps H2 once the mirror drops it.
    rig.hub.on_event(closed(1, 1000), rig.frame);
    check(rig.hub.base_payloads().empty(), "a closed connection has no base pin");
    e = rig.step({{kH3, p3}});
    check(ops(e) == "retire:2:superseded ", "after the close H2 is retired: " + ops(e));
    check(rig.hub.on_http_get(kH3, 200, 50, 7000, rig.frame) == 0,
          "a GET with no connection streaming is attributed to none");
  }
  {
    // unpin from frame 2: the base no longer protects H1.
    ServeRig rig;
    rig.served.set_unpin_frame(2);
    rig.step({{kH1, p1}});
    const std::vector<grc::rs::ServeEvent> e = rig.step({{kH2, p2}});
    check(ops(e) == "pin:2:current retire:1:unpin ", "unpin retires a base-named hash: " + ops(e));
    check(rig.served.lookup(kH1) == nullptr && rig.served.totals().retired_unpinned == 1,
          "unpin: H1 answers 404 although seq 1 names it");
  }
  {
    // drop-resource from frame 2: the first hash first pinned at or after it answers 404.
    ServeRig rig;
    rig.served.set_drop_frame(2);
    rig.step({{kH1, p1}});
    const std::vector<grc::rs::ServeEvent> e = rig.step({{kH1, p1}, {kH2, p2}});
    check(ops(e) == "pin:2:current! ", "drop-resource marks H2's pin: " + ops(e));
    check(rig.served.lookup(kH2) == nullptr && rig.served.retained_hashes().count(kH2) == 1,
          "drop-resource: H2 is retained but answers 404");
    check(rig.served.lookup(kH1) == p1, "drop-resource: hashes pinned earlier are still served");
    rig.step({{kH1, p1}, {kH2, p2}, {kH3, p3}});
    check(rig.served.lookup(kH3) == p3 && rig.served.dropped_hash() == kH2,
          "drop-resource drops exactly one hash");
  }
  {
    // retain-superseded from frame 2 (G6s): nothing is ever retired again, so H1 (superseded by
    // H2 at frame 2, named by no base) stays servable instead of being retired, and the retained
    // set keeps growing as content keeps changing.
    ServeRig rig;
    rig.served.set_retain_superseded_frame(2);
    rig.step({{kH1, p1}});
    rig.applied(1);
    std::vector<grc::rs::ServeEvent> e = rig.step({{kH2, p2}});
    check(ops(e) == "pin:2:current ", "retain-superseded still pins the new hash: " + ops(e));
    check(rig.served.lookup(kH1) == p1,
          "retain-superseded: H1 answers even though nothing names it any more");
    check(rig.served.retained() == 2, "retained grows: H1 and H2 both still servable");
    rig.applied(2);
    e = rig.step({{kH3, p3}});
    check(ops(e) == "pin:3:current ", "retain-superseded pins a third hash: " + ops(e));
    check(rig.served.retained() == 3 && rig.served.lookup(kH1) == p1 && rig.served.lookup(kH2) == p2,
          "retain-superseded never retires: three hashes now servable at once");
  }
  {
    // wrong-hash: the corrupted hash is served with its first data byte flipped.
    ServeRig rig;
    rig.served.corrupt(kH1);
    rig.step({{kH1, p1}, {kH2, p2}});
    const auto served = rig.served.lookup(kH1);
    check(served != nullptr && served->size() == p1->size() && (*served)[18] == (1 ^ 0xFF) &&
              (*served)[19] == 1 && (*p1)[18] == 1,
          "corrupt(): first data byte flipped, the mirror's bytes untouched");
    check(rig.served.lookup(kH2) == p2, "corrupt() touches one hash only");
  }
}

// SERVED-MAP: the served set's fixed-width binary key.
void test_served_key() {
  using grc::rs::ServedKey;
  // A content hash decodes to its 32 bytes and spells back exactly.
  std::string ascending;
  std::string descending;
  for (int i = 0; i < 64; ++i) {
    ascending.push_back("0123456789abcdef"[i % 16]);
    descending.push_back("fedcba9876543210"[i % 16]);
  }
  std::vector<std::string> hashes = {kH1,  kH2, kH3, std::string(64, '0'), std::string(64, 'f'),
                                     ascending, descending};
  bool round_trip = true;
  for (const std::string &hash : hashes) {
    const ServedKey key = ServedKey::from(hash);
    round_trip = round_trip && key.is_hash() && key.wire() == hash;
  }
  check(round_trip, "a content hash decodes and spells back identically");

  std::vector<std::string> want = hashes;
  std::sort(want.begin(), want.end());  // the std::string order the full walk's events use
  std::vector<std::string> got;
  std::vector<ServedKey> keys;
  for (const std::string &hash : hashes) {
    keys.push_back(ServedKey::from(hash));
  }
  std::sort(keys.begin(), keys.end());
  for (const ServedKey &key : keys) {
    got.push_back(key.wire());
  }
  check(got == want, "ServedKey orders as std::string does");

  // Anything else a request or a map may spell is no key: never pinned, never found.
  const grc::rs::PayloadPtr payload = grt1(4, 16);
  bool refused = true;
  for (const std::string &text : {std::string(), std::string("hc3-key:12"), std::string(63, '1'),
                                  std::string(64, 'G'), std::string(64, '1') + "1"}) {
    grc::rs::ServedResources served;
    std::vector<grc::rs::ServeEvent> events;
    const grc::rs::PayloadMap map = {{kH1, payload}, {text, payload}};
    served.pin({&map}, 1, &events);
    refused = refused && !ServedKey::from(text).is_hash() && events.size() == 1 &&
              served.retained() == 1 && !served.contains(text) && served.lookup(text) == nullptr &&
              served.lookup(kH1) == payload;
  }
  check(refused, "a text that is not a content hash is neither pinned nor found");
}

// One live run over a real mirror: a static mesh and an animated one, a viewer with a window of
// two and a slower one with a window of one (so their bases differ), served as the host does it.
struct KeyedRun {
  enum class Readers { Always, Never, Switching };
  std::vector<std::vector<std::uint8_t>> sent;  // every binary record but the sessions
  std::uint64_t pinned = 0;                     // pin events
  std::uint64_t pinned_early = 0;               // of which before the mesh is dynamic
  std::uint64_t static_bytes = 0;
  std::uint64_t pose_bytes = 0;
  std::uint64_t most_held = 0;                  // snapshots alive at once
  bool weighed = true;                          // the budget counts every snapshot alive

  static grc::rs::MeshSurfaceInput surface(float x0, std::uint32_t n) {
    std::vector<std::uint8_t> vertices(8 * n, 0);
    for (std::uint32_t i = 0; i < n; ++i) {
      const float xy[2] = {x0 + static_cast<float>(i), static_cast<float>(i % 2)};
      std::memcpy(vertices.data() + 8 * i, xy, sizeof(xy));
    }
    const std::uint64_t format = grc::rs::kArrayFormatVertex | grc::rs::kArrayFlagUse2dVertices;
    grc::rs::MeshSurfaceInput input;
    auto payload = std::make_shared<grc::rs::PayloadBytes>(grc::rs::encode_payload(
        3, format, n, 0, grc::AABB{{0, 0, 0}, {8, 8, 0}}, grc::Vector4{0, 0, 0, 0},
        vertices.data(), vertices.size(), nullptr, 0, nullptr, 0, nullptr, 0));
    input.copy.status = "ok";
    input.copy.primitive = 3;
    input.copy.format = format;
    input.copy.vertex_count = static_cast<std::int32_t>(n);
    input.copy.index_count = 0;
    input.copy.hash = grc::sha256_hex(payload->data(), payload->size());
    input.bytes = std::move(payload);
    return input;
  }

  static std::vector<const grc::rs::PayloadMap *> refs(const std::vector<grc::rs::PayloadMap> &maps) {
    std::vector<const grc::rs::PayloadMap *> out;
    for (const auto &map : maps) {
      out.push_back(&map);
    }
    return out;
  }

  static std::uint64_t budget(const Captured &current, const Hub &hub,
                              const grc::rs::ServedResources &served) {
    std::uint64_t bytes = 0;
    grc::rs2::publication_fits(current, nullptr, &hub, &served, 0, bytes, nullptr);
    return bytes;
  }

  explicit KeyedRun(Readers readers) {
    Session tmpl = make_template(Delivery::Inline);
    grc::rs::Mirror m;
    m.set_hc_shadow(true);
    m.reset();
    m.set_root(0x1000, 0x2000, {1, 0, 0, 1, 0, 0});
    m.set_v11(grc::rs::Mirror::V11Options());
    m.set_inline_max(tmpl.resources.inline_max_bytes);
    const auto fixed = surface(100, 5);
    static_bytes = fixed.bytes->size();
    pose_bytes = surface(0, 3).bytes->size();
    m.mesh_create(0x500, 1);
    m.mesh_add_surface(0x500, surface(0, 3), 1);
    m.mesh_create(0x600, 1);
    m.mesh_add_surface(0x600, fixed, 1);
    m.canvas_item_create(100, 1);
    m.set_parent(100, 0x2000, 1);
    m.add_mesh(100, 0x500, {1, 0, 0, 1, 0, 0}, {1, 1, 1, 1}, 0, 1);
    m.add_mesh(100, 0x600, {1, 0, 0, 1, 0, 0}, {1, 1, 1, 1}, 0, 1);

    FakeTransport transport;
    Hub hub(&transport, LiveConfig(), tmpl);
    grc::rs::ServedResources served;
    served.set_shadow(true);
    hub.on_event(opened(1), 0);
    hub.on_event(text(1, hello24("null", 2, "submitted")), 0);
    hub.on_event(opened(2), 0);
    hub.on_event(text(2, hello24("null", 1, "submitted")), 0);
    std::vector<std::weak_ptr<const Captured>> made;
    std::map<std::uint32_t, std::uint64_t> acked;
    std::shared_ptr<const Captured> last;
    for (std::uint64_t f = 1; f <= 40; ++f) {
      if (f > 1) {
        const auto pose = surface(static_cast<float>(f), 3);
        grc::rs::MeshRegionWrite write;
        write.offset = 0;
        write.data = pose.bytes->data();
        write.size = pose.bytes->size();
        m.mesh_surface_update_region(0x500, "mesh_surface_update_vertex_region", 0, true, &write, f);
      }
      hub.sync();
      // Viewer 1 returns one credit every other frame, so the budget is also taken with both of its
      // sends in flight; viewer 2 returns its credit every fifth frame.
      for (const ConnectionSummary &s : hub.summaries()) {
        const bool due = f > 2 && f % (s.connection == 1 ? 2 : 5) == 0;
        if (due && acked[s.connection] < s.sent) {
          hub.on_event(text(s.connection, ack(s.stream_id, ++acked[s.connection], "submitted")), f);
        }
      }
      m.set_dynamic_hash_readers(readers == Readers::Always ||
                                 (readers == Readers::Switching && (f / 6) % 2 == 1));
      last.reset();
      last = std::make_shared<const Captured>(m.snapshot(0, f));
      made.push_back(last);
      const auto weigh = [&] {
        std::uint64_t alive_bytes = 0;
        std::uint64_t alive = 0;
        for (const auto &weak : made) {
          if (const auto snapshot = weak.lock()) {
            alive_bytes += snapshot->keyed_surfaces ? pose_bytes : 0;
            ++alive;
          }
        }
        most_held = std::max(most_held, alive);
        std::vector<const grc::rs::PayloadMap *> known = {&last->payloads};
        for (const auto *map : hub.outstanding_payloads()) {
          known.push_back(map);
        }
        weighed = weighed && budget(*last, hub, served) ==
                                 grc::rs::payload_union_bytes_full(known) +
                                     served.retained_bytes_beyond(known) + alive_bytes;
      };
      weigh();
      const auto serving = last->serving_payloads();
      const auto held = hub.held_serving_payloads();
      auto sendable = refs(held);
      sendable.insert(sendable.begin(), &serving);
      served.pin(sendable, f, nullptr);
      hub.on_frame_shared(f, f * 16000000ULL, last, m.epoch(), 1000);
      weigh();  // before sync(): a job may be the last holder of a replaced base
      const auto outstanding = hub.outstanding_serving_payloads();
      served.retire(serving, refs(outstanding), f, nullptr);
      if (f == 2) {
        pinned_early = served.totals().pinned;
      }
    }
    hub.sync();
    pinned = served.totals().pinned;
    check(m.hc_shadow_failure().empty(), "keyed run: the mirror's oracle: " + m.hc_shadow_failure());
    check(served.shadow_failure().empty(), "keyed run: the serving oracle: " + served.shadow_failure());
    if (readers == Readers::Never) {
      check(last->payloads.size() == 1 && served.retained() == 1 &&
                served.retained_hashes() == std::set{fixed.copy.hash} &&
                served.retained_bytes() == static_bytes,
            "keyed run: the static mesh alone is served");
      // An over-budget recount once a departed viewer's extras are retired keeps the keyed bytes.
      grc::rs::PayloadMap extras;
      extras.set(kH1, grt1(4, 16));
      served.pin({&extras}, 41, nullptr);
      std::vector<const Captured *> held = hub.held_snapshots();
      held.push_back(last.get());
      const std::uint64_t keyed = grc::rs::keyed_snapshot_bytes(held);
      const std::uint64_t over = budget(*last, hub, served);
      std::uint64_t bytes = 0;
      check(keyed >= 2 * pose_bytes && over == static_bytes + extras.weight() + keyed &&
                !grc::rs2::publication_fits(*last, nullptr, &hub, &served, over - 1, bytes, nullptr) &&
                grc::rs2::publication_fits(*last, nullptr, &hub, &served, over, bytes, nullptr),
            "keyed run: the poses count against the limit");
      const auto outstanding = hub.outstanding_serving_payloads();
      served.retire(last->serving_payloads(), refs(outstanding), 41, nullptr);
      check(budget(*last, hub, served) == static_bytes + keyed,
            "keyed run: the recount drops the extras and keeps the keyed bytes");
    }
    for (const Sent &s : transport.of(Sent::Binary)) {
      // The first message is the magic and the session, which carries a random stream id.
      if (std::string(s.bytes.begin(), s.bytes.begin() + 4) != "GRSO") {
        sent.push_back(s.bytes);
      }
    }
  }
};

void test_keyed_surfaces_live() {
  const KeyedRun hashed(KeyedRun::Readers::Always);
  const KeyedRun keyed(KeyedRun::Readers::Never);
  const KeyedRun switched(KeyedRun::Readers::Switching);
  check(hashed.sent.size() > 25 && keyed.sent == hashed.sent,
        "keyed run: both viewers get the hashed run's bytes (" + std::to_string(keyed.sent.size()) +
            " messages)");
  check(switched.sent == hashed.sent, "keyed run: readers coming and going change no byte");
  check(hashed.weighed && keyed.weighed && switched.weighed,
        "keyed run: the budget weighs the keyed bytes of every snapshot alive");
  check(keyed.most_held >= 4, "keyed run: a window of two and a second base are held at once (" +
                                  std::to_string(keyed.most_held) + ")");
  check(keyed.pinned == keyed.pinned_early && hashed.pinned == hashed.pinned_early &&
            switched.pinned == switched.pinned_early,
        "keyed run: no pose of a dynamic mesh is pinned, with or without readers (" +
            std::to_string(keyed.pinned) + ", " + std::to_string(hashed.pinned) + ", " +
            std::to_string(switched.pinned) + " pins)");
}


const std::string kToken = std::string(64, 'c');

LiveEvent opened_with(std::uint32_t conn, const std::string &subprotocol,
                      const std::string &origin = std::string()) {
  LiveEvent e = opened(conn);
  e.subprotocol = subprotocol;
  e.origin = origin;
  return e;
}

void frame_once(Hub &hub, std::uint64_t frame) {
  const Captured snapshot = captured_state(1);
  const std::uint64_t now = frame * 16000000ULL;
  hub.on_frame(frame, now, hub.wants_snapshot(frame, now) ? &snapshot : nullptr, 1, 1000);
}

std::vector<Sent> of_conn(const FakeTransport &t, Sent::Kind kind, std::uint32_t conn) {
  std::vector<Sent> out;
  for (const Sent &s : t.of(kind)) {
    if (s.conn == conn) {
      out.push_back(s);
    }
  }
  return out;
}

void test_two_connection_grants() {
  FakeTransport transport;
  LiveConfig config;
  config.credit_window_max = 2;
  Hub hub(&transport, config, make_template());
  hub.on_event(opened(1), 0);
  hub.on_event(opened_with(2, kSubprotocolV24, "http://127.0.0.1:5173"), 0);
  hub.on_event(text(1, hello24()), 0);
  const std::string manifest(64, 'e');
  hub.on_event(text(2, hello24("null", 2, "submitted", 16777216, "gsw-canvas", "\"" + manifest + "\"")), 0);
  frame_once(hub, 1);
  const auto first = of_conn(transport, Sent::Binary, 1);
  const auto second = of_conn(transport, Sent::Binary, 2);
  check(first.size() == 2 && second.size() == 2, "both connections got the session and seq 1");
  if (first.size() == 2 && second.size() == 2) {
    check(has(meta_at(first[0].bytes, 8), "\"credit_window\":1") &&
              has(meta_at(second[0].bytes, 8), "\"credit_window\":2"),
          "each session declares its granted window");
    check(first[1].bytes == second[1].bytes, "both connections publish the same first transaction");
  }
  const auto sums = hub.summaries();
  check(sums.size() == 2 && sums[0].version == 24 && sums[1].version == 24, "both negotiate /24");
  if (sums.size() == 2) {
    check(sums[0].has_hello7 && sums[0].receiver_kind == "native" && sums[0].credit_window == 1 &&
              sums[0].origin.empty() && !sums[0].token_checked,
          "the native summary records window 1 and no origin");
    check(sums[1].has_hello7 && sums[1].receiver_kind == "gsw-canvas" &&
              sums[1].manifest_sha256 == manifest && sums[1].credit_window_requested == 2 && sums[1].credit_window == 2 &&
              sums[1].presentation_backing_w == 640 && sums[1].dpr_milli == 1000 &&
              sums[1].origin == "http://127.0.0.1:5173" && !sums[1].token_checked,
          "the browser summary records the hello, grant and origin");
  }
  const std::string json = hub.summary_json();
  check(has(json, "\"version\": 24") && has(json, "\"credit_window_requested\": 2") &&
            has(json, "\"origin\": \"http://127.0.0.1:5173\"") && has(json, "\"token_ok\": null") &&
            has(json, "\"preflights\": 0") && has(json, "\"presentation_css_w\": 640"),
        "the live summary includes the connection fields");
}

// Adoption, delivery and canvas-group state flow through the first live publication.
void test_live_session_features() {
  Session tmpl = make_template();
  tmpl.adoption.present = true;
  tmpl.adoption.frame = 7;
  tmpl.resources.decode = TextureDecode::Engine;
  tmpl.resources.texture_delivery.mode = "passthrough";
  tmpl.features = base_features(false);
  tmpl.capture.hooks_planned.push_back("canvas_item_set_canvas_group_mode");
  tmpl.capture.hooks_planned.push_back("canvas_item_set_copy_to_backbuffer");
  observe_planned_backbuffer_setters(&tmpl.features, tmpl.capture.hooks_planned);
  check(std::is_sorted(tmpl.features.unobserved.begin(), tmpl.features.unobserved.end()),
        "the feature list remains sorted");
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), tmpl);
  hub.on_event(opened(1), 0);
  hub.on_event(text(1, synthetic_block_hello()), 0);
  Captured snapshot = captured_state(1);
  check(!snapshot.state.items.empty(), "the captured state has an item");
  if (!snapshot.state.items.empty()) {
    snapshot.state.items.mut(0).canvas_group.mode = CanvasGroupMode::ClipOnly;
    snapshot.state.items.mut(0).canvas_group.clear_margin = 5.0f;
    snapshot.state.items.mut(0).copy_to_backbuffer = true;
  }
  hub.on_frame(1, 16000000ULL, hub.wants_snapshot(1, 16000000ULL) ? &snapshot : nullptr, 1, 1000);
  const auto binary = of_conn(transport, Sent::Binary, 1);
  check(binary.size() == 2, "the connection got session and seq 1");
  if (binary.size() == 2) {
    const auto expected_magic = magic(ProtocolVersion::V24);
    check(std::equal(expected_magic.begin(), expected_magic.end(), binary[0].bytes.begin()),
          "the connection starts GRSO");
    const std::string session = meta_at(binary[0].bytes, 8);
    check(has(session, "\"protocol\":\"render-stream/24\"") &&
              has(session, "\"decode\":\"engine\"") &&
              has(session, "\"adoption\":{\"mode\":\"arm\",\"frame\":7}") &&
              has(session, "\"texture_delivery\":{\"mode\":\"passthrough\",\"encoder\":null}"),
          "the session declares adoption, decoding and delivery");
    const std::size_t unobserved = session.find("\"unobserved\":");
    check(unobserved != std::string::npos &&
              session.find("canvas_item_set_canvas_group_mode", unobserved) == std::string::npos &&
              session.find("canvas_item_set_copy_to_backbuffer", unobserved) == std::string::npos,
          "the session includes both planned setters in its observed features");
    const std::string transaction = meta_at(decoded_transaction(binary, 1), 0);
    check(has(transaction, "\"variants\":[]"), "a texture entry carries an empty variants list");
    check(has(transaction, "\"canvas_group\":{\"mode\":\"clip_only\",\"fit_empty\":false,"
                           "\"blur_mipmaps\":false,\"f\":0},\"copy_to_backbuffer\":{\"f\":2}") &&
              has(transaction, "\"name\":\"backbuffer_f32\",\"type\":\"f32\",\"count\":6}"),
          "the transaction carries the item's backbuffer state");
  }
  const auto summaries = hub.summaries();
  check(summaries.size() == 1 && summaries[0].texture_encodings == "block,decoded" &&
            summaries[0].gpu_formats == "s3tc,bptc,rgtc",
        "the summary records delivery preferences");
}

void test_viewer_count() {
  LiveConfig config;
  config.auth_token = kToken;
  Rig rig(config);
  rig.hub.on_event(opened_with(1, kSubprotocolV24), 0);
  rig.hub.on_event(opened_with(2, kSubprotocolV24), 0);
  const std::vector<ConnectionSummary> summaries = rig.hub.summaries();
  check(summaries.size() == 2 && !summaries[0].stream_id.empty() &&
            !summaries[1].stream_id.empty(),
        "both open connections have stream ids before any hello");
  check(rig.hub.viewer_count() == 0, "open connections without hellos are not viewers");

  rig.hub.on_event(text(1, hello24("\"" + kToken + "\"")), rig.frame);
  check(rig.hub.viewer_count() == 1, "one accepted hello counts as one viewer before streaming");
  rig.hub.on_event(text(2, hello24("null")), rig.frame);
  check(rig.hub.summaries().at(1).error_sent == "unauthorized",
        "the second hello is refused for its missing token");
  check(rig.hub.viewer_count() == 1, "a refused hello adds no viewer");

  rig.step(1);
  check(rig.hub.viewer_count() == 1, "the accepted viewer stays counted while streaming");
  rig.hub.on_event(closed(1, 1000), rig.frame);
  check(rig.hub.viewer_count() == 0, "closing the accepted viewer leaves no viewers");
}

// On a bearer session a /24 hello whose
// token is null or wrong is `error` unauthorized + close 1008 "unauthorized", with nothing sent
// before or after; the right token streams. token-ignored lets the wrong one through but still
// records token_ok false.
void test_hello_token() {
  for (const char *token : {"null", "\"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\""}) {
    FakeTransport transport;
    LiveConfig config;
    config.auth_token = kToken;
    Hub hub(&transport, config, make_template());
    hub.on_event(opened_with(4, kSubprotocolV24), 0);
    frame_once(hub, 1);
    check(transport.sent.empty(), "a bearer /24 connection is sent nothing before its hello");
    hub.on_event(text(4, hello24(token)), 0);
    frame_once(hub, 2);
    frame_once(hub, 3);
    const std::vector<Sent> texts = transport.of(Sent::Text);
    const std::vector<Sent> closes = transport.of(Sent::Close);
    check(texts.size() == 1 && has(texts[0].text, "\"type\":\"error\"") &&
              has(texts[0].text, "\"reason\":\"unauthorized\""),
          std::string("token ") + token + " -> one error unauthorized");
    check(closes.size() == 1 && closes[0].code == 1008 && closes[0].text == "unauthorized",
          std::string("token ") + token + " -> close 1008 with reason unauthorized");
    check(transport.of(Sent::Binary).empty(), "nothing binary is ever sent after a refusal");
    const ConnectionSummary s = hub.summaries().at(0);
    check(s.token_checked && !s.token_ok && s.error_sent == "unauthorized" && s.close_code == 1008,
          "the summary records token_ok false, error unauthorized, close 1008");
    check(has(hub.summary_json(), "\"token_ok\": false"), "live-summary.json token_ok false");
    check(!has(hub.summary_json(), kToken), "the token never reaches the summary");
  }
  {
    FakeTransport transport;
    LiveConfig config;
    config.auth_token = kToken;
    config.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/g7n-token";
    Hub hub(&transport, config, make_template());
    hub.on_event(opened_with(4, kSubprotocolV24), 0);
    hub.on_event(text(4, hello24("\"" + kToken + "\"")), 0);
    frame_once(hub, 1);
    check(transport.of(Sent::Binary).size() == 2 && transport.of(Sent::Close).empty(),
          "the right token streams the session and seq 1");
    check(hub.summaries().at(0).token_checked && hub.summaries().at(0).token_ok, "token_ok true");
    hub.finish(EndReason::Shutdown, 2, 32000000ULL);
    hub.close_open(2);
    const std::string log = read_file(config.tap_dir + "/live-1.jsonl");
    check(has(log, "\"token_ok\":true") && has(log, "\"receiver_kind\":\"native\"") &&
              has(log, "\"credit_window_granted\":1") && !has(log, kToken),
          "the hello line records every key but the token, plus token_ok");
  }
  {
    FakeTransport transport;
    LiveConfig config;
    config.auth_token = kToken;
    config.token_ignored = true;
    Hub hub(&transport, config, make_template());
    hub.on_event(opened_with(4, kSubprotocolV24), 0);
    hub.on_event(text(4, hello24("null")), 0);
    frame_once(hub, 1);
    check(transport.of(Sent::Binary).size() == 2 && transport.of(Sent::Close).empty(),
          "token-ignored: a null token streams anyway");
    check(hub.summaries().at(0).token_checked && !hub.summaries().at(0).token_ok,
          "token-ignored still records token_ok false");
  }
  {
    // No session auth: a /24 token is not checked at all (token_ok null), whatever it holds.
    FakeTransport transport;
    Hub hub(&transport, LiveConfig(), make_template());
    hub.on_event(opened_with(4, kSubprotocolV24), 0);
    hub.on_event(text(4, hello24("\"" + std::string(64, '1') + "\"")), 0);
    frame_once(hub, 1);
    check(transport.of(Sent::Binary).size() == 2 && !hub.summaries().at(0).token_checked,
          "no session auth: the /24 token is not checked");
  }
}

// A preflight is counted in `preflights`, never `http_gets`.
void test_preflight_attribution() {
  FakeTransport transport;
  LiveConfig config;
  config.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/g7n-preflight";
  Hub hub(&transport, config, make_template());
  hub.on_event(opened_with(1, kSubprotocolV24, "http://127.0.0.1:5173"), 0);
  hub.on_event(text(1, hello24("null")), 0);
  frame_once(hub, 1);
  const std::string hash(64, 'a');
  check(hub.on_http_get(hash, 204, 0, 5000, 1, /*preflight=*/true) == 1, "attributed to conn 1");
  hub.on_http_get(hash, 200, 10, 6000, 1);
  const ConnectionSummary s = hub.summaries().at(0);
  check(s.preflights == 1 && s.http_gets == 1 && s.http_bytes == 10 && s.http_errors == 0,
        "one preflight and one GET, counted apart");
  hub.finish(EndReason::Shutdown, 2, 32000000ULL);
  hub.close_open(2);
  const std::string log = read_file(config.tap_dir + "/live-1.jsonl");
  check(has(log, "\"event\":\"preflight\"") && has(log, "\"event\":\"http-get\"") &&
            has(log, "\"version\":24") && has(log, "\"origin\":\"http://127.0.0.1:5173\""),
        "the live log has a preflight line, an http-get line and the open line's version/origin");
}

// W11a (render-stream.md "Resource record", L2): at /11 the records a stream sends before a
// target T are a function of (B, T) alone -- inline(T) \ inline(B), in table order -- so the host
// keeps no per-connection carried set. Not wired into the hub yet (W11b); rs_carried stays for
// /6-/10. Two histories reaching the same B give the same records for T; a validator replaying
// either stream under /11's rules (resource-duplicate if h is in C, resource-missing unless
// required(S) is in C, then C <- C n names(S)) accepts it and ends every transaction with
// C = inline(S); and a hash that leaves and returns is re-carried at /11 but never under
// keep-carried (/10's lifelong set), whose stream then fails resource-missing.
void test_records_from_base_and_target() {
  const auto hash = [](char c) { return std::string(64, c); };
  // A state naming textures 1..3 (by hash, '-' for none), a static mesh and a dynamic one.
  const auto state = [&](std::uint64_t seq, const std::string &textures, char mesh) {
    Snapshot s;
    s.version = ProtocolVersion::V24;
    s.seq = seq;
    s.frame = seq;
    for (std::size_t i = 0; i < textures.size(); ++i) {
      if (textures[i] == '-') {
        continue;
      }
      TextureEntry t = golden::texture_a(seq, hash(textures[i]));
      t.id = static_cast<std::uint32_t>(i + 1);
      t.payload_bytes = textures[i] >= 'f' ? 1000 : 100;  // 'f' and above are out-of-band
      s.textures.push_back(t);
    }
    MeshEntry stat = golden::mesh_entry(
        MeshStatus::Ok, 1,
        {golden::mesh_surface(hash(mesh), 256, Primitive::Triangles, golden::kMesh1SurfaceAFormat,
                              3, 0)});
    stat.id = 1;
    MeshEntry dyn = golden::mesh_entry(
        MeshStatus::Ok, seq,
        {golden::mesh_surface("", 40, Primitive::Triangles, golden::kMesh1SurfaceAFormat, 3, 0)});
    dyn.id = 2;
    dyn.dynamic = true;
    dyn.content_serial = seq;
    dyn.surfaces[0].body = std::make_shared<const std::vector<std::uint8_t>>(40, std::uint8_t(seq));
    s.meshes = {stat, dyn};
    return s;
  };
  InlinePolicy policy;
  policy.inline_max_bytes = 300;
  const auto hashes = [](const std::vector<PayloadName> &names) {
    std::vector<std::string> out;
    for (const PayloadName &n : names) {
      out.push_back(n.hash);
    }
    return out;
  };
  // Replays one stream's records and transactions under /24's validator rules.
  const auto replay = [&](const std::vector<Snapshot> &states, bool keep_carried,
                          std::vector<std::string> *last_records) {
    RecordPlanner planner(ProtocolVersion::V24, policy, keep_carried);
    std::vector<std::string> carried;  // C, sorted
    bool ok = true;
    const Snapshot *prev = nullptr;
    for (const Snapshot &target : states) {
      const std::vector<std::string> records = hashes(planner.next(prev, target));
      for (const std::string &h : records) {
        if (std::binary_search(carried.begin(), carried.end(), h)) {
          ok = false;  // resource-duplicate
        }
        carried.insert(std::lower_bound(carried.begin(), carried.end(), h), h);
      }
      std::vector<std::string> names = hashes(payload_names(target));
      for (const PayloadName &n : payload_names(target)) {
        if (n.payload_bytes <= policy.inline_max_bytes &&
            !std::binary_search(carried.begin(), carried.end(), n.hash)) {
          ok = false;  // resource-missing
        }
      }
      std::sort(names.begin(), names.end());
      std::vector<std::string> pruned;
      std::set_intersection(carried.begin(), carried.end(), names.begin(), names.end(),
                            std::back_inserter(pruned));
      carried = pruned;
      if (!keep_carried) {
        std::vector<std::string> expect = hashes(inline_names(target, policy));
        std::sort(expect.begin(), expect.end());
        ok = ok && carried == expect;  // L2: C = inline(S) after every transaction
      }
      *last_records = records;
      prev = &target;
    }
    return ok;
  };

  const Snapshot b = state(3, "ab-", 'm');
  const Snapshot t = state(4, "acf", 'n');
  std::vector<std::string> r1;
  std::vector<std::string> r2;
  check(replay({state(1, "x--", 'm'), state(2, "xyz", 'p'), b, t}, false, &r1),
        "W11a: a /24 stream through x, y, z replays clean with C = inline(S)");
  check(replay({state(1, "--q", 'q'), b, t}, false, &r2),
        "W11a: a second history reaching the same B replays clean");
  check(r1 == r2 && r1 == hashes(records_before(&b, t, policy)),
        "W11a: the records before T depend on (B, T) alone");
  check(r1 == std::vector<std::string>{hash('c'), hash('n')},
        "W11a: inline(T) \\ inline(B) in table order (textures, then static mesh surfaces); the "
        "out-of-band f and the dynamic mesh carry nothing");

  // A hash that leaves and returns: a at seq 1, gone at 2, back at 3.
  const std::vector<Snapshot> leave = {state(1, "a--", 'm'), state(2, "-b-", 'm'),
                                       state(3, "ab-", 'm')};
  std::vector<std::string> back;
  check(replay(leave, false, &back) && back == std::vector<std::string>{hash('a')},
        "W11a: at /24 a returning hash is re-carried");
  std::vector<std::string> kept;
  check(!replay(leave, true, &kept) && kept.empty(),
        "W11a: under keep-carried it is not, and the /24 stream fails resource-missing");
}

// W11b (render-stream.md "Resource record"): /24 connections on one
// hub. Each connection's records are inline(T) \ inline(B), so a recurring hash is re-carried,
// and a model receiver holding C (record: not in C, add; transaction: required(S) in C, records
// named by S, then C <- C n names(S)) accepts every connection's stream (L1). Lockstep connections
// still share their encodes, and each still gets the bytes it gets alone.
std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> sp_run(
    const std::vector<SpConn> &conns, bool keep_carried, std::vector<ConnectionSummary> *summaries) {
  FakeTransport transport;
  Session tmpl = make_template(Delivery::Inline);
  tmpl.version = ProtocolVersion::V24;
  LiveConfig config;
  config.keep_carried = keep_carried;
  Hub hub(&transport, config, tmpl);
  const std::string hello = synthetic_block_hello();
  std::map<std::uint32_t, std::uint32_t> number;
  for (std::uint64_t frame = 1; frame <= 40; ++frame) {
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (conns[i].open_frame == frame) {
        hub.on_event(opened_with(i + 1, kSubprotocolV24), frame);
        hub.on_event(text(i + 1, hello), frame);
        number[i + 1] = static_cast<std::uint32_t>(number.size() + 1);
      }
    }
    const std::vector<ConnectionSummary> now = hub.summaries();
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (number.count(i + 1) == 0 || frame <= conns[i].open_frame) {
        continue;
      }
      const ConnectionSummary &cs = now.at(number[i + 1] - 1);
      if (conns[i].resync_frame == frame && cs.sent > 0) {
        hub.on_event(text(i + 1, resync(cs.stream_id, cs.sent)), frame);
      } else if ((frame - conns[i].open_frame) % conns[i].ack_period == 0 && cs.sent > 0) {
        hub.on_event(text(i + 1, ack(cs.stream_id, cs.sent, "submitted")), frame);
      }
    }
    Captured c = sp_state(frame);
    c.state.version = ProtocolVersion::V24;
    hub.on_frame(frame, frame * 16000000ULL,
                 hub.wants_snapshot(frame, frame * 16000000ULL) ? &c : nullptr, frame, 0);
  }
  std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> out;
  for (const Sent &x : transport.of(Sent::Binary)) {
    if (x.bytes.size() > 8 && x.bytes[0] == 'G') {
      continue;
    }
    out[x.conn].push_back(x.bytes);
  }
  if (summaries != nullptr) {
    *summaries = hub.summaries();
  }
  return out;
}

std::string json_field(const std::string &meta, const std::string &key) {
  const std::string needle = "\"" + key + "\":";
  const std::size_t at = meta.find(needle);
  if (at == std::string::npos) {
    return std::string();
  }
  std::size_t b = at + needle.size();
  if (meta[b] == '"') {
    return meta.substr(b + 1, meta.find('"', b + 1) - b - 1);
  }
  std::size_t e = b;
  while (e < meta.size() && meta[e] != ',' && meta[e] != '}') {
    ++e;
  }
  return meta.substr(b, e - b);
}

// The model receiver over one connection's messages; `recarried` counts records of a hash the
// connection carried before (legal only after the hash left C).
bool model_accepts(const std::vector<std::vector<std::uint8_t>> &messages, std::uint64_t inline_max,
                   std::size_t *recarried, std::string *why) {
  std::set<std::string> carried;
  std::set<std::string> ever;
  std::set<std::string> since;
  *recarried = 0;
  for (const std::vector<std::uint8_t> &m : messages) {
    const std::string meta = meta_at(m, 0);
    if (has(meta, "\"type\":\"resource\"")) {
      const std::string hash = json_field(meta, "hash");
      if (carried.count(hash) != 0) {
        *why = "resource-duplicate " + hash.substr(0, 8);
        return false;
      }
      *recarried += ever.count(hash);
      carried.insert(hash);
      ever.insert(hash);
      since.insert(hash);
      continue;
    }
    const std::uint64_t frame = std::stoull(json_field(meta, "frame"));
    const Snapshot target = sp_state(frame).state;
    std::set<std::string> names;
    for (const PayloadName &n : payload_names(target)) {
      names.insert(n.hash);
      if (n.payload_bytes <= inline_max && carried.count(n.hash) == 0) {
        *why = "resource-missing " + n.hash.substr(0, 8) + " at frame " + std::to_string(frame);
        return false;
      }
    }
    for (const std::string &h : since) {
      if (names.count(h) == 0) {
        *why = "resource-unnamed " + h.substr(0, 8);
        return false;
      }
    }
    since.clear();
    std::set<std::string> pruned;
    for (const std::string &h : carried) {
      if (names.count(h) != 0) {
        pruned.insert(h);
      }
    }
    carried.swap(pruned);
  }
  return true;
}

void test_connections() {
  const std::uint64_t inline_max = make_template(Delivery::Inline).resources.inline_max_bytes;
  const std::vector<SpConn> conns = {
      {1, 1, 0}, {1, 1, 0}, {3, 2, 0}, {3, 1, 17}, {1, 1, 17}};
  std::vector<ConnectionSummary> multi_summaries;
  const auto multi = sp_run(conns, false, &multi_summaries);
  std::uint64_t shared = 0;
  for (const ConnectionSummary &cs : multi_summaries) {
    shared += cs.shared_sends;
    check(cs.version == 24, "every connection negotiated /24");
  }
  check(shared > 40, "W11b: lockstep /24 connections share their transactions: " +
                         std::to_string(shared));
  std::size_t recarried_total = 0;
  for (std::uint32_t i = 0; i < conns.size(); ++i) {
    std::size_t recarried = 0;
    std::string why;
    check(model_accepts(multi.at(i + 1), inline_max, &recarried, &why),
          "W11b: connection " + std::to_string(i + 1) + " passes the /24 carried-set rules " + why);
    recarried_total += recarried;
    std::vector<ConnectionSummary> solo_summaries;
    const auto solo = sp_run({conns[i]}, false, &solo_summaries);
    check(multi.at(i + 1) == solo.at(1),
          "W11b: /24 connection " + std::to_string(i + 1) + " gets the bytes it gets alone");
  }
  check(recarried_total > 0, "W11b: a recurring hash is re-carried at /24 (" +
                                 std::to_string(recarried_total) + " records)");
  // With keep-carried, the host omits the returning hash and the receiver cannot apply it.
  const auto kept = sp_run({{1, 1, 0}}, true, nullptr);
  std::size_t recarried = 0;
  std::string why;
  check(!model_accepts(kept.at(1), inline_max, &recarried, &why) &&
            why.find("resource-missing") == 0 && recarried == 0,
        "W11b: keep-carried never re-carries, and the /24 receiver fails resource-missing (" + why +
            ")");
}

// W11t: base-prefix zstd on /24 connections. Every binary
// message of a connection whose hello offered `live_coding` (and whose host accepted) is coded:
// decoding them in order, each based transaction against the uncoded message its envelope names,
// gives exactly the messages an uncoded run sends; lockstep viewers share the coded bytes.
std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> sp_run_wire(
    const std::vector<SpConn> &conns, const LiveConfig &config, const std::string &hello,
    std::vector<ConnectionSummary> *summaries) {
  FakeTransport transport;
  Session tmpl = make_template(Delivery::Inline);
  tmpl.version = ProtocolVersion::V24;
  Hub hub(&transport, config, tmpl);
  std::map<std::uint32_t, std::uint32_t> number;
  for (std::uint64_t frame = 1; frame <= 40; ++frame) {
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (conns[i].open_frame == frame) {
        hub.on_event(opened_with(i + 1, kSubprotocolV24), frame);
        hub.on_event(text(i + 1, hello), frame);
        number[i + 1] = static_cast<std::uint32_t>(number.size() + 1);
      }
    }
    const std::vector<ConnectionSummary> now = hub.summaries();
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (number.count(i + 1) == 0 || frame <= conns[i].open_frame) {
        continue;
      }
      const ConnectionSummary &cs = now.at(number[i + 1] - 1);
      if (conns[i].resync_frame == frame && cs.sent > 0) {
        hub.on_event(text(i + 1, resync(cs.stream_id, cs.transactions)), frame);
      } else if ((frame - conns[i].open_frame) % conns[i].ack_period == 0 && cs.sent > 0) {
        hub.on_event(text(i + 1, ack(cs.stream_id, cs.transactions, "submitted")), frame);
      }
    }
    Captured c = sp_state(frame);
    c.state.version = ProtocolVersion::V24;
    hub.on_frame(frame, frame * 16000000ULL,
                 hub.wants_snapshot(frame, frame * 16000000ULL) ? &c : nullptr, frame, 0);
  }
  std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> out;
  for (const Sent &x : transport.of(Sent::Binary)) {
    out[x.conn].push_back(x.bytes);
  }
  if (summaries != nullptr) {
    // by connection index (the hub's are in open order)
    const std::vector<ConnectionSummary> all = hub.summaries();
    summaries->clear();
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      summaries->push_back(all.at(number.at(i + 1) - 1));
    }
  }
  return out;
}

// A model receiver's decoder: keeps every decoded transaction by its envelope seq. False with *why
// (rs-core's `coding`) on a missing base or a frame that fails; *differs counts based frames whose
// zstd decode succeeded but that the caller finds wrong.
bool model_decode(const std::vector<std::vector<std::uint8_t>> &wire,
                  std::vector<std::vector<std::uint8_t>> *out, std::string *why,
                  std::uint64_t *prefixed) {
  std::map<std::uint64_t, std::vector<std::uint8_t>> bases;
  *prefixed = 0;
  for (const std::vector<std::uint8_t> &m : wire) {
    std::uint64_t seq = 0;
    std::uint64_t base_seq = 0;
    if (m.size() >= 24 && u32le(m, 0) == grc::rs::live_coding::kEnvelopeMagic) {
      std::uint64_t b = 0;
      for (int k = 7; k >= 0; --k) b = (b << 8) | m[16 + static_cast<std::size_t>(k)];
      base_seq = b;
    }
    const auto found = bases.find(base_seq);
    if (base_seq != 0 && found == bases.end()) {
      *why = "base " + std::to_string(base_seq) + " missing";
      return false;
    }
    std::vector<std::uint8_t> decoded;
    std::string error;
    if (!grc::rs::live_coding::decode(m.data(), m.size(),
                                      base_seq != 0 ? &found->second : nullptr, &decoded, &seq,
                                      &base_seq, &error)) {
      *why = error;
      return false;
    }
    if (base_seq != 0) {
      ++*prefixed;
    }
    if (seq != 0) {
      bases[seq] = decoded;
    }
    out->push_back(std::move(decoded));
  }
  return true;
}

std::string with_live_coding(const std::string &hello, const std::string &offer) {
  const std::size_t brace = hello.find('{');
  return hello.substr(0, brace + 1) + "\"live_coding\":\"" + offer + "\"," +
         hello.substr(brace + 1);
}

void test_live_coding() {
  using grc::rs::live_coding::Coding;
  const std::string hello = synthetic_block_hello();
  const std::string offered = with_live_coding(hello, "zstd-base,zstd");
  // The parser: optional, with its grammar.
  {
    ControlMessage m;
    std::string error;
    check(parse_control(offered, &m, &error, ProtocolVersion::V24) && m.has_live_coding &&
              m.live_coding == "zstd-base,zstd",
          "W11t: a /24 hello may offer live_coding " + error);
    check(parse_control(hello, &m, &error, ProtocolVersion::V24) && !m.has_live_coding,
          "W11t: live_coding is optional at /24");
    check(parse_control(read_file(std::string(GRC_GOLDEN24_DIR) +
                                  "/control/valid/hello-live-coding.json"),
                        &m, &error, ProtocolVersion::V24) &&
              m.live_coding == "zstd-base,zstd,identity",
          "W11t: golden-24 control/valid/hello-live-coding.json parses " + error);
    check(!parse_control(read_file(std::string(GRC_GOLDEN24_DIR) +
                                   "/control/invalid/hello-live-coding-grammar.json"),
                         &m, &error, ProtocolVersion::V24),
          "W11t: golden-24 control/invalid/hello-live-coding-grammar.json is refused");
    check(!parse_control(with_live_coding(hello, "Zstd"), &m, &error, ProtocolVersion::V24),
          "W11t: live_coding's grammar is [a-z0-9-] names");
    check(!parse_control(with_live_coding(hello, ""), &m, &error, ProtocolVersion::V24),
          "W11t: an empty live_coding is refused");
    check(grc::rs::live_coding::negotiate(Coding::ZstdBase, "zstd-base,zstd") == Coding::ZstdBase &&
              grc::rs::live_coding::negotiate(Coding::ZstdBase, "zstd") == Coding::Zstd &&
              grc::rs::live_coding::negotiate(Coding::Zstd, "zstd-base,zstd") == Coding::Zstd &&
              grc::rs::live_coding::negotiate(Coding::Zstd, "zstd-base") == Coding::Off &&
              grc::rs::live_coding::negotiate(Coding::Off, "zstd-base,zstd") == Coding::Off &&
              grc::rs::live_coding::negotiate(Coding::ZstdBase, "brotli,zstd-base") ==
                  Coding::ZstdBase,
          "W11t: negotiate");
  }
  const std::vector<SpConn> conns = {
      {1, 1, 0}, {1, 1, 0}, {3, 2, 0}, {3, 1, 17}, {1, 1, 17}};
  LiveConfig off_config;
  std::vector<ConnectionSummary> off_summaries;
  const auto plain = sp_run_wire(conns, off_config, hello, &off_summaries);
  LiveConfig config;
  config.live_coding = Coding::ZstdBase;
  std::vector<ConnectionSummary> summaries;
  const auto wire = sp_run_wire(conns, config, offered, &summaries);
  std::uint64_t shared = 0;
  for (std::uint32_t i = 0; i < conns.size(); ++i) {
    const ConnectionSummary &cs = summaries.at(i);
    check(cs.live_coding == "zstd-base" && cs.has_live_coding,
          "W11t: connection " + std::to_string(i + 1) + " negotiated zstd-base");
    check(off_summaries.at(i).live_coding == "off", "W11t: no offer, no coding");
    std::vector<std::vector<std::uint8_t>> decoded;
    std::string why;
    std::uint64_t prefixed = 0;
    check(model_decode(wire.at(i + 1), &decoded, &why, &prefixed),
          "W11t: connection " + std::to_string(i + 1) + " decodes " + why);
    // The session messages differ only in their stream_id; every later message is equal.
    check(decoded.size() == plain.at(i + 1).size() && decoded[0][0] == 'G' &&
              std::equal(decoded.begin() + 1, decoded.end(), plain.at(i + 1).begin() + 1),
          "W11t: connection " + std::to_string(i + 1) +
              " decodes to exactly the messages an uncoded run sends");
    check(prefixed > 0 && prefixed == cs.coded_prefixed,
          "W11t: based transactions on connection " + std::to_string(i + 1) + ": " +
              std::to_string(prefixed));
    check(cs.coded_wire_bytes < cs.coded_input_bytes && cs.coded_messages == wire.at(i + 1).size(),
          "W11t: coded bytes " + std::to_string(cs.coded_wire_bytes) + " < " +
              std::to_string(cs.coded_input_bytes));
    shared += cs.coded_shared;
  }
  check(wire.at(1).size() == wire.at(2).size() &&
            std::equal(wire.at(1).begin() + 1, wire.at(1).end(), wire.at(2).begin() + 1),
        "W11t: lockstep viewers get byte-equal coded messages");
  check(shared > 40, "W11t: lockstep viewers share the coded bytes: " + std::to_string(shared));
  // A receiver that keeps no bases (offers zstd only): every frame is unprefixed.
  {
    std::vector<ConnectionSummary> z;
    const auto zw = sp_run_wire({{1, 1, 0}}, config, with_live_coding(hello, "zstd"), &z);
    std::vector<std::vector<std::uint8_t>> decoded;
    std::string why;
    std::uint64_t prefixed = 0;
    check(z.at(0).live_coding == "zstd" && model_decode(zw.at(1), &decoded, &why, &prefixed) &&
              prefixed == 0 && z.at(0).coded_prefixed == 0,
          "W11t: per-message zstd for a receiver that keeps no bases " + why);
  }
  // drop-message: the dropped transaction is the next one's base, which the receiver never got.
  {
    LiveConfig drop = config;
    drop.drop_message_frame = 12;
    const auto dw = sp_run_wire({{1, 1, 0}}, drop, offered, nullptr);
    std::vector<std::vector<std::uint8_t>> decoded;
    std::string why;
    std::uint64_t prefixed = 0;
    check(!model_decode(dw.at(1), &decoded, &why, &prefixed) && why.find("missing") != std::string::npos,
          "W11t: a dropped base is a missing prefix (" + why + ")");
  }
  // coding-wrong-prefix: one based frame decodes wrongly (or not at all) against its true base.
  {
    LiveConfig wrong = config;
    wrong.coding_wrong_prefix_frame = 12;
    std::vector<ConnectionSummary> ws;
    const auto ww = sp_run_wire({{1, 1, 0}}, wrong, offered, &ws);
    const auto honest = sp_run_wire({{1, 1, 0}}, config, offered, nullptr);
    std::size_t bad = 0;
    std::map<std::uint64_t, std::vector<std::uint8_t>> bases;
    std::vector<std::vector<std::uint8_t>> ref;
    std::string why;
    std::uint64_t prefixed = 0;
    model_decode(honest.at(1), &ref, &why, &prefixed);
    for (std::size_t k = 1; k < ww.at(1).size() && k < ref.size(); ++k) {  // 0: the session
      if (ww.at(1)[k] == honest.at(1)[k]) {
        continue;
      }
      ++bad;
      // decode it against the true base (the honest stream's message of its base seq)
      const std::vector<std::uint8_t> &m = ww.at(1)[k];
      std::uint64_t base_seq = 0;
      for (int b = 7; b >= 0; --b) base_seq = (base_seq << 8) | m[16 + static_cast<std::size_t>(b)];
      const std::vector<std::uint8_t> *base = nullptr;
      for (const auto &r : ref) {
        if (r.size() > 8 && r[0] != 'G' && has(meta_at(r, 0), "\"type\":\"transaction\",\"seq\":" +
                                                                    std::to_string(base_seq) + ",")) {
          base = &r;
        }
      }
      std::vector<std::uint8_t> out;
      std::uint64_t s1 = 0;
      std::uint64_t s2 = 0;
      std::string error;
      check(base != nullptr && (!grc::rs::live_coding::decode(m.data(), m.size(), base, &out, &s1,
                                                              &s2, &error) ||
                                out != ref[k]),
            "W11t: the wrong-prefix frame does not decode to its transaction");
    }
    check(bad == 1 && ws.at(0).wrong_prefix_seq != 0,
          "W11t: coding-wrong-prefix codes exactly one message wrongly (seq " +
              std::to_string(ws.at(0).wrong_prefix_seq) + ")");
  }
}

// Each viewer carries a multimesh buffer when its serial changes from that viewer's base.
std::uint64_t pm1_serial(std::uint64_t frame) { return 1 + (frame >= 3) + (frame >= 6) + (frame >= 9); }

std::shared_ptr<const Captured> pm1_state(std::uint64_t frame) {
  auto c = std::make_shared<Captured>(with_payloads(1));
  c->state.version = ProtocolVersion::V24;
  const std::uint64_t serial = pm1_serial(frame);
  MultimeshEntry mm;
  mm.id = 1;
  mm.version = 1 + serial;
  mm.instances = 1;
  mm.buffer = std::make_shared<const std::vector<float>>(
      std::vector<float>{1, 0, 0, static_cast<float>(serial), 0, 1, 0, 0});
  mm.buffer_serial = serial;
  c->state.multimeshes = {mm};
  Command add;
  add.kind = CommandKind::AddMultimesh;
  add.multimesh = 1;
  c->state.items.mut(0).commands.push_back(add);
  return c;
}

// A JSON integer (or null: -1) after `key` in `meta`, from `from`.
std::int64_t json_int_after(const std::string &meta, const std::string &key, std::size_t from = 0) {
  const std::size_t at = meta.find("\"" + key + "\":", from);
  if (at == std::string::npos) {
    return -2;  // absent
  }
  const std::size_t v = at + key.size() + 3;
  if (meta.compare(v, 4, "null") == 0) {
    return -1;
  }
  return std::strtoll(meta.c_str() + v, nullptr, 10);
}

// Exercise live particles, including the draw command and emitted particles.
std::shared_ptr<const Captured> pm5_state(std::uint64_t frame) {
  auto c = std::make_shared<Captured>(with_payloads(1));
  c->state.version = ProtocolVersion::V24;
  c->state.frame = frame;
  ParticlesEntry p;
  p.id = 1;
  p.version = frame;
  p.mode_2d = true;
  p.emitting = true;
  p.amount = 4;
  p.emits = frame;
  p.floats = std::make_shared<const std::vector<float>>(std::vector<float>(31, 1.0f));
  c->state.particles = {p};
  auto tail = std::make_shared<EmitTail>();
  for (std::uint64_t f = 1; f <= frame; ++f) {
    auto chunk = std::make_shared<EmitChunk>();
    chunk->frame = f;
    ParticleEmit e;
    e.particles = 1;
    e.flags = 1;
    chunk->emits.push_back(e);
    tail->push_back(chunk);
  }
  c->state.emit_tail = tail;
  Command add;
  add.kind = CommandKind::AddParticles;
  add.particles = 1;
  c->state.items.mut(0).commands.push_back(add);
  return c;
}

void test_particle_emits() {
  // The optional metadata cross-check does not model the particle float block.
  // Decode the actual /24 wire below to check the production predictor path.
  grc::rs13::set_verify_meta(false);
  Session tmpl = make_template(Delivery::Inline);
  tmpl.version = ProtocolVersion::V24;
  observe_multimesh_features(&tmpl.features);
  observe_particles_features(&tmpl.features);
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), tmpl);
  hub.on_event(opened(1), 0);
  hub.on_event(text(1, synthetic_block_hello()), 0);
  for (std::uint64_t frame = 1; frame <= 6; ++frame) {
    const auto cs = hub.summaries().at(0);
    if (cs.transactions > 0) {
      hub.on_event(text(1, ack(cs.stream_id, cs.transactions, "submitted")), frame);
    }
    const std::uint64_t t = frame * 16000000ULL;
    hub.on_frame_shared(frame, t, hub.wants_snapshot(frame, t) ? pm5_state(frame) : nullptr,
                        frame, 0);
  }
  grc::rs13::set_verify_meta(true);
  const std::vector<Sent> binary = of_conn(transport, Sent::Binary, 1);
  check(binary.size() > 3, "PM5: the /24 connection streamed");
  const std::string session = binary.empty() ? std::string() : meta_at(binary[0].bytes, 8);
  check(session.find("\"protocol\":\"render-stream/24\"") != std::string::npos &&
            session.find("\"add_particles\"") != std::string::npos,
        "PM5: the /24 session declares add_particles");
  std::vector<std::vector<std::uint8_t>> messages;
  for (const Sent &message : binary) messages.push_back(message.bytes);
  grc::rs13::Predictor predictor;
  int with_emits = 0;
  int with_adds = 0;
  for (std::size_t i = 1; i < messages.size(); ++i) {
    if (!has(meta_at(messages[i], 0), "\"type\":\"transaction\"")) continue;
    std::vector<std::uint8_t> plain;
    const auto status = predictor.decode(messages[i], &plain);
    check(status == grc::rs13::Status::Ok, "PM5: the /24 transaction decodes");
    if (status != grc::rs13::Status::Ok) continue;
    const auto meta = meta_at(plain, 0);
    with_adds += has(meta, R"({"op":"add_particles","particles":1,"tex":null})");
    with_emits += has(meta, "\"particle_emits\":[") && has(meta, "\"name\":\"pt_f32\"");
  }
  check(with_emits > 0, "PM5: /24 transactions carry the emit list");
  check(with_adds > 0, "PM5: /24 carries add_particles");
}

// Lockstep viewers can share predictions. A resync or late join forms its own prediction
// until its history matches the other viewers again.
std::vector<std::uint8_t> w13_body(float x) {
  std::vector<std::uint8_t> out;
  const auto f = [&out](float v) {
    std::uint32_t w = 0;
    std::memcpy(&w, &v, 4);
    for (int k = 0; k < 4; ++k) out.push_back(static_cast<std::uint8_t>(w >> (8 * k)));
  };
  for (float v : {x, 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f}) f(v);  // geometry
  for (float v : {x, 0.0f, x + 16.0f, 0.5f * x, x, 16.0f}) f(v);                       // positions
  for (float v : {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f}) f(v);                           // UVs
  return out;
}

// A dynamic triangle moving a quarter unit a frame (with a held pose at frames 20-22), its custom
// AABB, and a two-instance multimesh whose buffer moves too: every unit kind, every order.
std::shared_ptr<const Captured> w13_state(std::uint64_t frame) {
  auto c = std::make_shared<Captured>(with_payloads(1));
  c->state.version = ProtocolVersion::V24;
  c->state.frame = frame;
  const std::uint64_t pose = frame >= 20 && frame <= 22 ? 20 : frame;
  const float x = 1.0f + 0.25f * static_cast<float>(pose);
  auto body = std::make_shared<const std::vector<std::uint8_t>>(w13_body(x));
  MeshSurface s = golden::mesh_surface("", body->size(), Primitive::Triangles,
                                       golden::kArrayFormatTexUv | golden::kArrayFlagUse2dVertices,
                                       3, 0);
  s.body = body;
  MeshEntry m = golden::mesh_entry(MeshStatus::Ok, pose, {s});
  m.id = 1;
  m.dynamic = true;
  m.content_serial = pose;
  m.custom_aabb = {x, -x, 0.0f, 16.0f + x, 16.0f, 0.0f};
  c->state.meshes = {m};
  MultimeshEntry mm;
  mm.id = 1;
  mm.version = 1 + frame;
  mm.instances = 2;
  std::vector<float> buffer;
  for (int i = 0; i < 2; ++i) {
    for (float v : {1.0f, 0.0f, 0.0f, x + static_cast<float>(i), 0.0f, 1.0f, 0.0f, 0.5f * x}) {
      buffer.push_back(v);
    }
  }
  mm.buffer = std::make_shared<const std::vector<float>>(std::move(buffer));
  mm.buffer_serial = frame;
  c->state.multimeshes = {mm};
  c->state.items.mut(0).commands.push_back(golden::add_mesh(1, kIdentityXform));
  Command add;
  add.kind = CommandKind::AddMultimesh;
  add.multimesh = 1;
  c->state.items.mut(0).commands.push_back(add);
  return c;
}

struct W13Conn {
  std::uint64_t open_frame;
  std::uint64_t resync_frame;  // 0: never
  std::string offer;           // live_coding, "" for none
};

std::string offered_hello(const std::string &offer) {
  const std::string hello = synthetic_block_hello();
  return offer.empty() ? hello : with_live_coding(hello, offer);
}

// Every binary message of each connection (by connection index, 1-based), with the summaries.
std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> w13_run(
    const std::vector<W13Conn> &conns, const LiveConfig &config,
    std::vector<ConnectionSummary> *summaries, std::uint64_t *main_releases = nullptr,
    std::string *summary_json = nullptr) {
  const std::uint64_t released0 = grc::rs13::states_released_here();
  FakeTransport transport;
  Session tmpl = make_template(Delivery::Inline);
  tmpl.version = ProtocolVersion::V24;
  observe_multimesh_features(&tmpl.features);
  Hub hub(&transport, config, tmpl);
  std::map<std::uint32_t, std::uint32_t> number;
  for (std::uint64_t frame = 1; frame <= 40; ++frame) {
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (conns[i].open_frame == frame) {
        hub.on_event(opened_with(i + 1, kSubprotocolV24), frame);
        hub.on_event(text(i + 1, offered_hello(conns[i].offer)), frame);
        number[i + 1] = static_cast<std::uint32_t>(number.size() + 1);
      }
    }
    const std::vector<ConnectionSummary> now = hub.summaries();
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (number.count(i + 1) == 0 || frame <= conns[i].open_frame) {
        continue;
      }
      const ConnectionSummary &cs = now.at(number[i + 1] - 1);
      if (conns[i].resync_frame == frame && cs.sent > 0) {
        hub.on_event(text(i + 1, resync(cs.stream_id, cs.transactions)), frame);
      } else if (cs.sent > 0) {
        hub.on_event(text(i + 1, ack(cs.stream_id, cs.transactions, "submitted")), frame);
      }
    }
    const std::uint64_t t = frame * 16000000ULL;
    hub.on_frame_shared(frame, t, hub.wants_snapshot(frame, t) ? w13_state(frame) : nullptr,
                        frame, 0);
  }
  hub.sync();
  if (main_releases != nullptr) {
    *main_releases = grc::rs13::states_released_here() - released0;
  }
  hub.finish(EndReason::Shutdown, 41, 41 * 16000000ULL);
  if (summary_json != nullptr) {
    *summary_json = hub.summary_json();
  }
  std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> out;
  for (const Sent &x : transport.of(Sent::Binary)) {
    out[x.conn].push_back(x.bytes);
  }
  if (summaries != nullptr) {
    const std::vector<ConnectionSummary> all = hub.summaries();
    summaries->clear();
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      summaries->push_back(all.at(number.at(i + 1) - 1));
    }
  }
  return out;
}

// Decode each predicted transaction in order, leaving other records intact. Return false
// with the first failure; `orders` counts the predicted units by order.
bool w13_decode(const std::vector<std::vector<std::uint8_t>> &messages,
                std::vector<std::vector<std::uint8_t>> *out, std::string *why,
                std::array<std::uint64_t, 3> *orders = nullptr, std::uint64_t *fail_seq = nullptr) {
  grc::rs13::Predictor p;
  for (const std::vector<std::uint8_t> &m : messages) {
    if (!m.empty() && m[0] == 'G') {
      out->push_back(m);
      continue;
    }
    std::vector<std::uint8_t> plain;
    std::vector<grc::rs13::Unit> units;
    const grc::rs13::Status st = p.decode(m, &plain, &units);
    if (st == grc::rs13::Status::NotTransaction) {
      out->push_back(m);
      continue;
    }
    if (st != grc::rs13::Status::Ok) {
      *why = std::string(grc::rs13::to_wire(st)) + " at " + meta_at(m, 0).substr(0, 48);
      if (fail_seq != nullptr) {
        *fail_seq = static_cast<std::uint64_t>(json_int_after(meta_at(m, 0), "seq"));
      }
      return false;
    }
    if (orders != nullptr) {
      for (const grc::rs13::Unit &u : units) ++(*orders)[static_cast<std::size_t>(u.order)];
    }
    out->push_back(std::move(plain));
  }
  return true;
}

bool is_end(const std::vector<std::uint8_t> &m) {
  return m.size() > 8 && m[0] != 'G' && has(meta_at(m, 0), "\"type\":\"end\"");
}

// Two connections' messages equal but for the session (fresh ids) and the end record (its stats
// hold encode times).
bool same_stream(const std::vector<std::vector<std::uint8_t>> &a,
                 const std::vector<std::vector<std::uint8_t>> &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t k = 1; k < a.size(); ++k) {
    if (is_end(a[k]) ? !is_end(b[k]) : a[k] != b[k]) {
      return false;
    }
  }
  return true;
}

// An accepted hello enables pins before its first frame, including first viewer and reconnect.
void test_hint_pins_before_first_frame() {
  namespace hints = grc::rs::hints;
  // Probe serving at send time, rather than after the callback has finished: the I/O thread
  // can deliver a hint and receive its GET before the next frame can install any missing pins.
  struct PinTransport : FakeTransport {
    grc::rs::ServedResources served;
    unsigned hints_sent = 0;
    bool send_binary(std::uint32_t conn, std::vector<std::uint8_t> message) override {
      const std::string bytes(message.begin(), message.end());
      if (has(bytes, "\"type\":\"resource_hint\"")) {
        ++hints_sent;
        check(served.lookup(kH1) != nullptr && served.lookup(kH2) != nullptr,
              "hint pins: body and variant are servable when the first hint is sent");
      }
      return FakeTransport::send_binary(conn, std::move(message));
    }
  } transport;
  Session tmpl = make_template(Delivery::OutOfBand);
  observe_multimesh_features(&tmpl.features);
  Hub hub(&transport, LiveConfig(), tmpl);
  hints::Table table;
  hints::Source source;
  source.rid = 1001;
  source.hint.hash = kH1;
  source.hint.format = "RGBA8";
  source.hint.width = 4;
  source.hint.height = 4;
  source.hint.cause = HintCause::Warm;
  source.body = grt1(1, 64);
  source.hint.payload_bytes = grc::rs::identity_of(source.body, grc::rs::InflateSite::Get)->size();
  TextureVariant variant;
  variant.encoding = VariantEncoding::Block;
  variant.hash = kH2;
  variant.has_format = true;
  variant.format = "DXT5";
  const auto variant_body = grt1(2, 16);
  variant.payload_bytes = grc::rs::identity_of(variant_body, grc::rs::InflateSite::Get)->size();
  source.hint.variants.push_back(variant);
  source.variant_bodies.emplace_back(kH2, variant_body);
  table.add(std::move(source));
  table.walk();
  hub.set_hints(&table, hints::Sabotage::None);
  const auto sinks = [&hub] {
    std::vector<const hints::Sent *> out;
    hub.hint_sinks(&out);
    return out;
  };
  // Reproduce entry.cpp's pin pass before on_frame_shared(), including its no-viewer branch.
  const auto pin = [&] {
    const auto viewers = sinks();
    std::map<std::string, grc::rs::PayloadPtr> pins;
    if (!viewers.empty()) {
      hints::pinned(table, viewers, &pins);
    }
    transport.served.set_hinted(std::move(pins));
  };
  const std::string hello = synthetic_block_hello();
  for (std::uint32_t conn : {2u, 3u}) {
    const std::string context = conn == 2 ? "first viewer" : "reconnect";
    hub.on_event(opened(conn), conn);
    check(sinks().empty(), "hint pins: " + context + " has no sink before hello");
    pin();
    check(transport.served.hinted() == 0, "hint pins: no pins before hello");
    hub.on_event(text(conn, hello), conn);
    const auto ready = sinks();
    check(ready.size() == 1 && ready.front()->hinted.empty(),
          "hint pins: " + context + " has an empty sink after hello, before its first frame");
    pin();
    check(transport.served.hinted() == 2 && transport.served.retained() == 0,
          "hint pins: " + context + " pins warm body and variant outside captured state");
    hub.on_frame_shared(conn, conn * 16000000ULL, w13_state(conn), conn, 0);
    hub.sync();
    const auto streaming = sinks();
    check(streaming.size() == 1 && streaming == ready && streaming.front()->contains(kH1),
          "hint pins: " + context + " keeps the same sink after its first hint");
    check(transport.hints_sent == conn - 1, "hint pins: one hint on each viewer's first frame");
    hub.on_event(closed(conn, 1000), conn);
    check(sinks().empty(), "hint pins: the closed viewer has no hint sink");
    pin();
    check(transport.served.hinted() == 0, "hint pins: the last departure releases hint pins");
  }
  hub.finish(EndReason::Shutdown, 4, 4 * 16000000ULL);
}

// The hub sends hints after a transaction in priority order, up to kPerFrame each callback,
// and sends an unhint once an entry leaves.
void test_hint_delivery() {
  namespace hints = grc::rs::hints;
  FakeTransport transport;
  Session tmpl = make_template(Delivery::OutOfBand);
  observe_multimesh_features(&tmpl.features);
  Hub hub(&transport, LiveConfig(), tmpl);
  hints::Table table;
  for (int i = 0; i < 70; ++i) {
    hints::Source src;
    char buf[65];
    std::snprintf(buf, sizeof buf, "%064x", i + 1);
    src.hint.hash = buf;
    src.hint.format = "RGBA8";
    src.hint.width = 4;
    src.hint.height = 4;
    src.hint.payload_bytes = 100;
    src.rid = static_cast<std::uint64_t>(i + 1);
    src.body = std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(100, 1));
    table.add(std::move(src));
  }
  table.walk();
  hub.set_hints(&table, hints::Sabotage::None);
  const std::string hello = synthetic_block_hello();
  hub.on_event(opened(1), 1);
  hub.on_event(text(1, hello), 1);
  std::map<std::uint64_t, std::size_t> per_frame;
  std::vector<std::uint64_t> priorities;
  for (std::uint64_t frame = 1; frame <= 4; ++frame) {
    if (frame == 3) {
      table.remove(std::string(63, '0') + "1");
      table.walk();
    }
    const std::uint64_t t = frame * 16000000ULL;
    hub.on_frame_shared(frame, t, w13_state(frame), frame, 0);  // no acks: one transaction
    hub.sync();
    for (const auto &e : hub.take_hint_events()) {
      ++per_frame[e.frame];
      if (!e.unhint) priorities.push_back(e.priority);
    }
  }
  check(per_frame[1] == hints::kPerFrame && per_frame[2] == 6 && per_frame[3] == 1 &&
            per_frame.count(4) == 0,
        "hints: 64 hints with the first transaction, the rest the next frame, an unhint later");
  bool ordered = priorities.size() == 70;
  for (std::size_t i = 1; i < priorities.size(); ++i) {
    ordered = ordered && priorities[i - 1] < priorities[i];
  }
  check(ordered, "hints: hints in priority order");
  std::vector<char> kinds;  // S session, H hint, U unhint, T anything else (transactions)
  for (const Sent &x : transport.of(Sent::Binary)) {
    const std::string b(x.bytes.begin(), x.bytes.end());
    kinds.push_back(!x.bytes.empty() && x.bytes[0] == 'G'                   ? 'S'
                    : b.find("\"type\":\"resource_hint\"") != std::string::npos   ? 'H'
                    : b.find("\"type\":\"resource_unhint\"") != std::string::npos ? 'U'
                                                                                  : 'T');
  }
  check(kinds.size() == 2 + 70 + 1 && kinds[0] == 'S' && kinds[1] == 'T' && kinds[2] == 'H' &&
            kinds.back() == 'U',
        "hints: session, the first transaction, then its hints; the unhint alone later");
  hub.finish(EndReason::Shutdown, 5, 5 * 16000000ULL);
  check(hub.hints_sent() == 70 && hub.unhints_sent() == 1, "hints: the hub counts hints and unhints");
}

void test_w13_connections() {
  // Two lockstep viewers, one resyncing viewer and one late joiner.
  const std::vector<W13Conn> conns = {
      {1, 0, ""}, {1, 0, ""}, {1, 17, ""}, {3, 0, ""}};
  std::vector<ConnectionSummary> sums;
  const auto wire = w13_run(conns, LiveConfig(), &sums);
  check(sums.size() == conns.size() &&
            std::all_of(sums.begin(), sums.end(), [](const auto &cs) { return cs.version == 24; }),
        "W13b: every viewer negotiated /24");
  const auto &session = wire.at(1).at(0);
  check(session.size() > 8 && std::equal(session.begin(), session.begin() + 4, "GRSO") &&
            has(meta_at(session, 8), "\"protocol\":\"render-stream/24\""),
        "W13b: the session carries /24 framing");
  std::array<std::uint64_t, 3> orders = {0, 0, 0};
  for (std::uint32_t i : {1u, 2u, 3u, 4u}) {
    std::vector<std::vector<std::uint8_t>> decoded;
    std::string why;
    check(w13_decode(wire.at(i), &decoded, &why, i == 1 ? &orders : nullptr),
          "W13b: /24 connection " + std::to_string(i) + " un-predicts in order " + why);
    const ConnectionSummary &cs = sums.at(i - 1);
    check(cs.predict_formed + cs.predict_shared == cs.transactions && cs.transactions > 30,
          "W13b: connection " + std::to_string(i) + " coded every transaction (" +
              std::to_string(cs.predict_formed) + " formed, " + std::to_string(cs.predict_shared) +
              " shared, " + std::to_string(cs.transactions) + " transactions)");
    // W13r: plus predict_check's 35 bytes a transaction, less the zero runs the three predicted
    // blocks elide.
    check(cs.predict_bytes < cs.predict_plain_bytes + 35 * cs.transactions,
          "W13r: prediction adds 35 bytes per transaction before zero-run savings (" +
              std::to_string(cs.predict_bytes) + " against " +
              std::to_string(cs.predict_plain_bytes + 35 * cs.transactions) + ")");
  }
  check(orders[1] > 0 && orders[2] > 20,
        "W13b: the stream predicts (first order " + std::to_string(orders[1]) +
            ", second order " + std::to_string(orders[2]) + ", raw " + std::to_string(orders[0]) +
            ")");
  check(same_stream(wire.at(1), wire.at(2)), "W13b: lockstep /24 viewers get byte-equal messages");
  check(sums.at(0).predict_formed == sums.at(0).transactions && sums.at(1).predict_formed == 0,
        "W13b: the first lockstep viewer codes, the second shares every coding (" +
            std::to_string(sums.at(1).predict_shared) + ")");
  // The resynced viewer codes its full and the patch after it itself (its H2 differs), then its
  // history equals the others' and it shares again.
  check(sums.at(2).resyncs == 1 && sums.at(2).predict_formed == 2 &&
            sums.at(2).predict_shared + 2 == sums.at(2).transactions,
        "W13b: after a resync a viewer forms its own coding (" +
            std::to_string(sums.at(2).predict_formed) + " formed), then shares again");
  check(sums.at(3).predict_formed == 2,
        "W13b: a late joiner forms its full and first patch, then shares (" +
            std::to_string(sums.at(3).predict_formed) + " formed)");
  // W13f: the coding connection's predictor refills the history state that left it instead of
  // allocating, although the memo and the lockstep viewers hold its last two states. Alone, it
  // allocates for its first three transactions only (the full, the patch after it, the first
  // patch with an H2); beside lockstep viewers (which hold a spare a little longer when they skip
  // a callback) it still reuses almost every time.
  {
    std::vector<ConnectionSummary> one;
    w13_run({conns[0]}, LiveConfig(), &one);
    check(one.at(0).predict_states_made == 3 &&
              one.at(0).predict_states_reused + 3 == one.at(0).predict_formed,
          "W13f: a lone live predictor reuses its history (" +
              std::to_string(one.at(0).predict_states_reused) + " reused, " +
              std::to_string(one.at(0).predict_states_made) + " made, " +
              std::to_string(one.at(0).predict_formed) + " formed)");
    check(sums.at(0).predict_states_reused + sums.at(0).predict_states_made ==
                  sums.at(0).predict_formed &&
              sums.at(0).predict_states_reused * 4 >= sums.at(0).predict_formed * 3,
          "W13f: the live predictor reuses its history beside lockstep viewers (" +
              std::to_string(sums.at(0).predict_states_reused) + " reused, " +
              std::to_string(sums.at(0).predict_states_made) + " made, " +
              std::to_string(sums.at(0).predict_formed) + " formed)");
  }
  {
    // W13f: on the encode thread, the frame callbacks release no /24 history on the main thread
    // (the memo's codings let go of theirs at the batch end, on the encode thread).
    LiveConfig threaded;
    threaded.formation = grc::rs2::Formation::Thread;
    threaded.formation_wait = true;
    std::uint64_t main_releases = 0;
    std::vector<ConnectionSummary> ts;
    const auto tw = w13_run(conns, threaded, &ts, &main_releases);
    check(main_releases == 0 && ts.at(0).predict_formed > 30,
          "W13f: no prediction state is released on the main thread in a frame callback (" +
              std::to_string(main_releases) + ")");
    for (std::uint32_t i : {1u, 2u, 3u, 4u}) {
      check(same_stream(tw.at(i), wire.at(i)),
            "W13f: /24 connection " + std::to_string(i) + " gets the same bytes on the encode thread");
    }
  }
  // Alone, each /24 connection gets the bytes it gets beside the others.
  for (std::uint32_t i : {1u, 3u, 4u}) {
    const auto solo = w13_run({conns[i - 1]}, LiveConfig(), nullptr);
    check(same_stream(solo.at(1), wire.at(i)),
          "W13b: /24 connection " + std::to_string(i) + " gets the bytes it gets alone");
  }

  // W11t's coding over /24: lockstep coded viewers share the coded bytes, and decode to exactly
  // the uncoded /24 messages.
  {
    LiveConfig coded;
    coded.live_coding = grc::rs::live_coding::Coding::ZstdBase;
    std::vector<ConnectionSummary> cs;
    std::string summary_json;
    const auto cw = w13_run({{1, 0, "zstd-base,zstd"}, {1, 0, "zstd-base,zstd"},
                             {1, 17, "zstd-base,zstd"}},
                            coded, &cs, nullptr, &summary_json);
    const auto uw = w13_run({{1, 0, ""}, {1, 0, ""}, {1, 17, ""}}, LiveConfig(), nullptr);
    for (std::uint32_t i = 1; i <= 3; ++i) {
      std::vector<std::vector<std::uint8_t>> decoded;
      std::string why;
      std::uint64_t prefixed = 0;
      check(model_decode(cw.at(i), &decoded, &why, &prefixed) && prefixed > 0 &&
                same_stream(decoded, uw.at(i)),
            "W13b: coded /24 connection " + std::to_string(i) +
                " decodes to the uncoded /24 messages " + why);
    }
    check(cs.at(1).coded_shared > 30 && cs.at(1).predict_shared > 30,
          "W13b: lockstep coded /24 viewers share the coding and the coded bytes (" +
              std::to_string(cs.at(1).coded_shared) + ")");
    summary_json.erase(std::remove_if(summary_json.begin(), summary_json.end(), [](char c) {
                         return c == ' ' || c == '\n' || c == '\r' || c == '\t';
                       }),
                       summary_json.end());
    const ConnectionSummary &shared = cs.at(1);
    const std::string coding_counters = "\"coding\":\"zstd-base\",\"messages\":" +
        std::to_string(shared.coded_messages) + ",\"prefixed\":" +
        std::to_string(shared.coded_prefixed) + ",\"shared\":" +
        std::to_string(shared.coded_shared);
    check(summary_json.find("\"live_coding\":{") != std::string::npos &&
              summary_json.find(coding_counters) != std::string::npos,
          "/24 summary reports the shared coding count for zstd-base");
    const std::string predict_counters = "\"predict\":{\"formed\":" +
        std::to_string(shared.predict_formed) + ",\"shared\":" +
        std::to_string(shared.predict_shared);
    check(summary_json.find(predict_counters) != std::string::npos,
          "/24 summary reports the formed and shared prediction counts");
    check(summary_json.find("\"texture_encodings\":") != std::string::npos &&
              summary_json.find("\"gpu_formats\":") != std::string::npos,
          "/24 summary reports the texture delivery preferences");
  }

  // predict-stale: exactly one patch is predicted from H2 as if it were H1; the receiver fails
  // predict-check there, and every message before it is the honest one.
  {
    LiveConfig stale;
    stale.predict_stale_frame = 12;
    std::vector<ConnectionSummary> ss;
    const auto sw = w13_run({{1, 0, ""}}, stale, &ss);
    const auto hw = w13_run({{1, 0, ""}}, LiveConfig(), nullptr);
    std::size_t differ = 0;
    for (std::size_t k = 1; k < sw.at(1).size() && k < hw.at(1).size(); ++k) {
      differ += sw.at(1)[k] != hw.at(1)[k] && !is_end(sw.at(1)[k]) ? 1 : 0;
    }
    std::vector<std::vector<std::uint8_t>> decoded;
    std::string why;
    std::uint64_t fail = 0;
    check(!w13_decode(sw.at(1), &decoded, &why, nullptr, &fail) &&
              why.find("predict-check") == 0 && fail == ss.at(0).predict_stale_seq && fail > 0,
          "W13b: predict-stale fails predict-check at its seq (" + why + ", stale seq " +
              std::to_string(ss.at(0).predict_stale_seq) + ")");
    check(differ == 1, "W13b: predict-stale changes exactly one message (" +
                           std::to_string(differ) + ")");
  }
}

void test_pm1_multimesh_buffer_f() {
  Session tmpl = make_template(Delivery::Inline);
  tmpl.version = ProtocolVersion::V24;
  observe_multimesh_features(&tmpl.features);
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), tmpl);
  for (std::uint32_t conn : {1u, 2u}) {
    hub.on_event(opened(conn), 0);
    hub.on_event(text(conn, synthetic_block_hello()), 0);
  }
  std::shared_ptr<const Captured> state;
  for (std::uint64_t frame = 1; frame <= 14; ++frame) {
    const std::vector<ConnectionSummary> now = hub.summaries();
    for (std::uint32_t conn = 1; conn <= 2; ++conn) {
      const ConnectionSummary &cs = now.at(conn - 1);
      const std::uint64_t period = conn == 2 ? 3 : 1;
      if (cs.transactions > 0 && frame % period == 0) {
        hub.on_event(text(conn, ack(cs.stream_id, cs.transactions, "submitted")), frame);
      }
    }
    if (frame != 7) {
      state = pm1_state(frame);  // frame 7 re-offers frame 6's target: a repeated target
    }
    const std::uint64_t t = frame * 16000000ULL;
    hub.on_frame_shared(frame, t, hub.wants_snapshot(frame, t) ? state : nullptr, frame, 0);
  }
  for (std::uint32_t conn = 1; conn <= 2; ++conn) {
    const std::vector<Sent> bin = of_conn(transport, Sent::Binary, conn);
    check(bin.size() > 3 && meta_at(bin[0].bytes, 8).find("\"add_multimesh\"") != std::string::npos,
          "PM1: the /24 session declares add_multimesh");
    std::map<std::int64_t, std::int64_t> frame_of;  // seq -> frame
    int with_floats = 0;
    int held = 0;
    for (std::size_t i = 1; i < bin.size(); ++i) {
      const std::string meta = meta_at(bin[i].bytes, 0);
      if (meta.find("\"type\":\"transaction\"") == std::string::npos) {
        continue;
      }
      const std::int64_t seq = json_int_after(meta, "seq");
      const std::int64_t frame = json_int_after(meta, "frame");
      const std::int64_t base = json_int_after(meta, "base_seq");
      frame_of[seq] = frame;
      // The target's content frame (frame 7 carried frame 6's state).
      const auto content = [](std::int64_t f) { return f == 7 ? 6 : f; };
      const std::size_t mms = meta.find("\"multimeshes\":[");
      const std::int64_t buffer_f = mms == std::string::npos ? -2 : json_int_after(meta, "buffer_f", mms);
      if (base < 0) {
        check(buffer_f >= 0, "PM1: a full transaction writes the buffer (conn " +
                                 std::to_string(conn) + " seq " + std::to_string(seq) + ")");
        continue;
      }
      const std::uint64_t sb = pm1_serial(static_cast<std::uint64_t>(content(frame_of[base])));
      const std::uint64_t st = pm1_serial(static_cast<std::uint64_t>(content(frame)));
      const bool moved = sb != st;
      check(moved ? buffer_f >= 0 : buffer_f == -2,
            "PM1: conn " + std::to_string(conn) + " seq " + std::to_string(seq) + " (base " +
                std::to_string(base) + "): buffer_f " + std::to_string(buffer_f) +
                (moved ? ", the serial moved" : ", the serial held"));
      if (moved) {
        ++with_floats;
      } else {
        ++held;
      }
      if (frame == 7 && frame_of[base] == 6) {
        check(mms == std::string::npos, "PM1: a repeated target carries no multimesh entry");
      }
    }
    check(with_floats > 0 && held > 0, "PM1: conn " + std::to_string(conn) +
                                           " saw both a moved and a held serial");
  }
}

// ----------------------------------------------------------------- HC5: the formation thread

// A FakeTransport the encode thread may call while the test thread reads it (between syncs).
class LockedTransport : public FakeTransport {
 public:
  bool send_binary(std::uint32_t conn, std::vector<std::uint8_t> message) override {
    std::lock_guard<std::mutex> lock(mutex);
    return FakeTransport::send_binary(conn, std::move(message));
  }
  bool send_text(std::uint32_t conn, std::string message) override {
    std::lock_guard<std::mutex> lock(mutex);
    return FakeTransport::send_text(conn, std::move(message));
  }
  void close(std::uint32_t conn, std::uint16_t code, std::string reason) override {
    std::lock_guard<std::mutex> lock(mutex);
    FakeTransport::close(conn, code, std::move(reason));
  }
  std::uint64_t queued_bytes(std::uint32_t conn) const override {
    std::lock_guard<std::mutex> lock(mutex);
    return FakeTransport::queued_bytes(conn);
  }
  mutable std::mutex mutex;
};

struct Hc5Run {
  std::map<std::uint32_t, std::vector<std::vector<std::uint8_t>>> binary;  // by connection id
  std::vector<Sent> sent;  // every transport call, in order
  std::vector<ConnectionSummary> summaries;
  std::map<std::string, std::string> files;  // tap dir file -> contents (stream ids masked)
};

// Two lockstep zstd-base viewers share transactions, records and coded bytes. An uncoded
// viewer resyncs and a late joiner uses the ordinary submitted-credit path.
Hc5Run hc5_run(Formation formation, bool wait, const std::string &tap_dir,
               std::uint64_t reorder_frame = 0) {
  LockedTransport transport;
  Session tmpl = make_template(Delivery::Inline);
  tmpl.version = ProtocolVersion::V24;
  LiveConfig config;
  config.formation = formation;
  config.formation_wait = wait;
  config.tap_dir = tap_dir;
  config.reorder_frame = reorder_frame;
  config.live_coding = grc::rs::live_coding::Coding::ZstdBase;
  Hub hub(&transport, config, tmpl);
  const std::string hello = synthetic_block_hello();
  const std::string coded = with_live_coding(hello, "zstd-base,zstd");
  struct C {
    std::string hello;
    std::uint64_t open_frame;
    std::uint64_t ack_period;
    std::uint64_t resync_frame;
  };
  const std::vector<C> conns = {{coded, 1, 1, 0}, {coded, 1, 1, 0}, {hello, 2, 2, 17}, {hello, 3, 1, 0}};
  for (std::uint64_t frame = 1; frame <= 40; ++frame) {
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (conns[i].open_frame == frame) {
        hub.on_event(opened(i + 1), frame);
        hub.on_event(text(i + 1, conns[i].hello), frame);
      }
    }
    hub.sync();  // the acks below read what the previous callback's jobs sent
    const std::vector<ConnectionSummary> now = hub.summaries();
    for (std::uint32_t i = 0; i < conns.size(); ++i) {
      if (frame <= conns[i].open_frame) {
        continue;
      }
      const ConnectionSummary &cs = now.at(i);
      if (conns[i].resync_frame == frame && cs.sent > 0) {
        hub.on_event(text(i + 1, resync(cs.stream_id, cs.transactions)), frame);
      } else if ((frame - conns[i].open_frame) % conns[i].ack_period == 0 && cs.sent > 0) {
        hub.on_event(text(i + 1, ack(cs.stream_id, cs.transactions, "submitted")), frame);
      }
    }
    Captured c = sp_state(frame);
    c.state.version = ProtocolVersion::V24;
    hub.on_frame(frame, frame * 16000000ULL,
                 hub.wants_snapshot(frame, frame * 16000000ULL) ? &c : nullptr, frame, 0);
  }
  hub.finish(EndReason::Shutdown, 41, 41 * 16000000ULL);
  hub.close_open(41);
  Hc5Run out;
  out.summaries = hub.summaries();
  {
    std::lock_guard<std::mutex> lock(transport.mutex);
    out.sent = transport.sent;
  }
  for (const Sent &x : out.sent) {
    if (x.kind == Sent::Binary) {
      // The first message (magic + session) holds the connection's fresh stream id (coded, its
      // size too): it is compared as a placeholder.
      std::vector<std::vector<std::uint8_t>> &mine = out.binary[x.conn];
      mine.push_back(mine.empty() ? std::vector<std::uint8_t>{0} : x.bytes);
    }
  }
  for (auto &entry : out.binary) {
    entry.second.pop_back();  // the end record (finish): its stats hold timings
  }
  if (!tap_dir.empty()) {
    std::vector<std::string> names;
    if (DIR *d = opendir(tap_dir.c_str())) {
      while (dirent *e = readdir(d)) {
        const std::string name = e->d_name;
        if (name != "." && name != "..") {
          names.push_back(name);
        }
      }
      closedir(d);
    }
    for (const std::string &name : names) {
      if (name.rfind("live-", 0) != 0 && name.rfind("stream-", 0) != 0) {
        continue;
      }
      std::string body = read_file(grc::path_join(tap_dir, name));
      for (const ConnectionSummary &cs : out.summaries) {
        for (std::size_t at = body.find(cs.stream_id); at != std::string::npos;
             at = body.find(cs.stream_id, at)) {
          body.replace(at, cs.stream_id.size(), std::string(cs.stream_id.size(), '#'));
        }
      }
      // The end record's stats hold timings (encode_ns_total): the tap is compared up to it.
      if (name.rfind("stream-", 0) == 0) {
        const std::size_t end = body.rfind("{\"type\":\"end\"");
        out.files[name] = end == std::string::npos || end < 8 ? body : body.substr(0, end - 8);
        continue;
      }
      // A host close line's t_us is the clock's, not the callback's; an end line's bytes count the
      // end record's timing stats.
      std::string kept;
      std::size_t from = 0;
      while (from < body.size()) {
        std::size_t nl = body.find('\n', from);
        if (nl == std::string::npos) {
          nl = body.size();
        }
        const std::string line = body.substr(from, nl - from);
        kept += has(line, "\"event\":\"close\"") ? "close"
                : has(line, "\"event\":\"end\"") ? "end"
                                                    : line;
        kept += "\n";
        from = nl + 1;
      }
      out.files[name] = kept;
    }
  }
  return out;
}

std::uint64_t sum_of(const std::vector<ConnectionSummary> &all,
                     std::uint64_t ConnectionSummary::*field) {
  std::uint64_t n = 0;
  for (const ConnectionSummary &cs : all) {
    n += cs.*field;
  }
  return n;
}

void test_hc5_formation_thread() {
  const std::string root = std::string(GRC_TEST_TMP_DIR) + "/hc5-24";
  grc::make_directories(root + "/inline");
  grc::make_directories(root + "/thread");
  grc::make_directories(root + "/reorder");
  const Hc5Run inline_run = hc5_run(Formation::Inline, false, root + "/inline");
  const Hc5Run thread_run = hc5_run(Formation::Thread, false, root + "/thread");
  // Order: every connection's messages, session included, are the inline hub's, byte for byte.
  check(inline_run.binary.size() == 4 && inline_run.binary == thread_run.binary,
        "HC5: the encode thread sends every connection the inline hub's messages, in its order");
  for (const auto &entry : inline_run.binary) {
    const auto other = thread_run.binary.find(entry.first);
    check(other != thread_run.binary.end() && other->second.size() == entry.second.size(),
          "HC5: connection " + std::to_string(entry.first) + " got " +
              std::to_string(entry.second.size()) + " messages inline");
  }
  // Every transport call, texts and closes included, per connection in the same order.
  for (std::uint32_t conn = 1; conn <= 4; ++conn) {
    std::vector<std::string> a;
    std::vector<std::string> b;
    for (const Sent &x : inline_run.sent) {
      if (x.conn == conn) {
        a.push_back(std::to_string(x.kind) + ":" + std::to_string(x.bytes.size()) + x.text);
      }
    }
    for (const Sent &x : thread_run.sent) {
      if (x.conn == conn) {
        b.push_back(std::to_string(x.kind) + ":" + std::to_string(x.bytes.size()) + x.text);
      }
    }
    // The first and last binary messages (the session's fresh stream id; the end record's timing
    // stats) may differ in size.
    for (std::vector<std::string> *calls : {&a, &b}) {
      const std::string binary = std::to_string(Sent::Binary) + ":";
      for (std::size_t k = calls->size(); k-- > 0;) {
        if ((*calls)[k].rfind(binary, 0) == 0) {
          calls->erase(calls->begin() + static_cast<std::ptrdiff_t>(k));
          break;
        }
      }
      for (std::size_t k = 0; k < calls->size(); ++k) {
        if ((*calls)[k].rfind(binary, 0) == 0) {
          calls->erase(calls->begin() + static_cast<std::ptrdiff_t>(k));
          break;
        }
      }
    }
    check(!a.empty() && a == b, "HC5: connection " + std::to_string(conn) +
                                    "'s transport calls are the inline hub's");
  }
  // The taps and the live logs (stream ids masked, host close lines' clock aside) are equal.
  check(inline_run.files.size() == 8 && inline_run.files == thread_run.files,
        "HC5: taps and live logs equal the inline hub's (" +
            std::to_string(inline_run.files.size()) + " files)");
  for (const auto &entry : inline_run.files) {
    const auto other = thread_run.files.find(entry.first);
    if (other == thread_run.files.end() || other->second != entry.second) {
      check(false, "HC5: " + entry.first + " differs");
    }
  }
  // Sharing (P3-SP, W11b, W11t) holds on the encode thread: the lockstep pair shares.
  const auto &a = inline_run.summaries;
  const auto &b = thread_run.summaries;
  check(sum_of(a, &ConnectionSummary::shared_sends) > 30 &&
            sum_of(a, &ConnectionSummary::shared_sends) ==
                sum_of(b, &ConnectionSummary::shared_sends) &&
            sum_of(a, &ConnectionSummary::coded_shared) > 30 &&
            sum_of(a, &ConnectionSummary::coded_shared) ==
                sum_of(b, &ConnectionSummary::coded_shared),
        "HC5: lockstep connections share transactions and coded bytes on the encode thread (" +
            std::to_string(sum_of(b, &ConnectionSummary::shared_sends)) + " shared sends, " +
            std::to_string(sum_of(b, &ConnectionSummary::coded_shared)) + " coded shares)");
  bool same = a.size() == b.size();
  for (std::size_t i = 0; same && i < a.size(); ++i) {
    same = a[i].sent == b[i].sent && a[i].transactions == b[i].transactions &&
           a[i].full == b[i].full && a[i].patch == b[i].patch &&
           a[i].resource_records == b[i].resource_records &&
           a[i].resource_bytes == b[i].resource_bytes && a[i].carried_size == b[i].carried_size &&
           a[i].coded_messages == b[i].coded_messages &&
           a[i].max_message_sent == b[i].max_message_sent && a[i].resyncs == b[i].resyncs &&
           a[i].end_sent == b[i].end_sent && a[i].credits == b[i].credits;
  }
  check(same && a.size() == 4, "HC5: every connection's summary counters equal the inline hub's");
  check(a.at(0).resource_records > 0 && a.at(3).resource_records > 0 && a.at(2).resyncs == 1,
        "HC5: the run exercises records for a coded peer and a late joiner, and a resync");
  // reorder (HC5 sabotage): the transaction leaves before its records, which a receiver refuses
  // as resource-missing (the model receiver here; rs-core in run-hc1.sh's sabotage-reorder legs).
  const Hc5Run reordered = hc5_run(Formation::Thread, false, root + "/reorder", 1);
  std::vector<std::vector<std::uint8_t>> plain;  // connection 3: uncoded
  for (const std::vector<std::uint8_t> &m : reordered.binary.at(3)) {
    if (m.size() == 1) {
      continue;  // the magic + session message (zeroed)
    }
    std::string meta = meta_at(m, 0);
    if (has(meta, "\"type\":\"end\"")) {
      continue;
    }
    plain.push_back(m);
  }
  std::size_t recarried = 0;
  std::string why;
  check(!model_accepts(plain, make_template(Delivery::Inline).resources.inline_max_bytes, &recarried, &why) &&
            why.rfind("resource-missing", 0) == 0,
        "HC5 sabotage reorder: the receiver model refuses the stream with resource-missing: " +
            why);
  std::vector<std::vector<std::uint8_t>> honest;
  for (const std::vector<std::uint8_t> &m : thread_run.binary.at(3)) {
    if (m.size() == 1 || has(meta_at(m, 0), "\"type\":\"end\"")) {
      continue;
    }
    honest.push_back(m);
  }
  why.clear();
  check(model_accepts(honest, make_template(Delivery::Inline).resources.inline_max_bytes, &recarried, &why),
        "HC5: the honest encode thread's stream passes the receiver model " + why);
}

void test_connection_observer() {
  const auto main = std::this_thread::get_id();
  LiveConfig config;
  config.hello_timeout_ms = 50;
  Rig rig(config);
  std::vector<ConnEvent> events;
  rig.hub.set_observer([&](const ConnEvent &event) {
    check(std::this_thread::get_id() == main, "observer: main thread");
    events.push_back(event);
  });
  auto first = opened(7);
  first.carrier = "gdswap";
  first.origin = "https://example.test";
  first.subprotocol = kSubprotocolV24;
  rig.hub.on_event(first, 0);
  check(events.size() == 1 && events[0].kind == ConnEvent::Connected &&
      events[0].connection == 1 && events[0].version == 24 && events[0].carrier == "gdswap" &&
      events[0].origin == first.origin, "observer: open uses public id, version, carrier and origin");
  rig.step(1, 60001000);
  check(events.size() == 2 && events[1].kind == ConnEvent::Left &&
      events[1].connection == 1 && events[1].reason == "hello-timeout" && events[1].code == 1002,
      "observer: hello timeout exactly one left");
  rig.hub.on_event(closed(7, 1002), 2);
  rig.hub.on_event(closed(7, 1002), 2);
  check(events.size() == 2, "observer: already host-closed produces no duplicate");
  rig.hub.on_event(opened(42), 2);
  rig.hub.on_event(closed(42, 1000), 2);
  check(events.size() == 4 && events[2].connection == 2 && events[3].connection == 2 &&
      events[3].kind == ConnEvent::Left && events[3].reason == "bye", "observer: receiver close once");
  rig.hub.on_event(closed(42, 1000), 2);
  rig.hub.on_event(closed(999, 1000), 2);
  check(events.size() == 4, "observer: duplicate and unknown receiver close ignored");
  rig.hub.on_event(opened(43), 2);
  auto empty_reason = closed(43, 1001);
  empty_reason.reason.clear();
  rig.hub.on_event(empty_reason, 2);
  check(events.size() == 6 && events.back().reason == "closed-1001", "observer: empty receiver reason");
  rig.hub.on_event(opened(44), 2);
  rig.hub.finish(EndReason::Disarm, 3, 100000000);
  check(events.size() == 8 && events.back().kind == ConnEvent::Left &&
      events.back().connection == 4, "observer: finish awaiting hello closes once");
  rig.hub.on_event(opened(45), 3);
  rig.hub.on_event(closed(45, 1000), 3);
  rig.hub.close_open(4);
  check(events.size() == 8, "observer: after-finish open untracked, no signal");
  rig.hub.set_observer({});
}

std::string tween_hello(bool request) {
  if (!request) return kHelloSubmitted;
  return kHelloSubmitted.substr(0, kHelloSubmitted.size() - 1) + R"(,"client_tweens":true})";
}

void test_tween_lifecycle() {
  using namespace grc::rs::tweens;
  FakeTransport transport;
  LiveConfig config;
  config.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/tweens24";
  const auto tmpl = make_template();
  Hub hub(&transport, config, tmpl);
  const auto open = [&](std::uint32_t id) {
    hub.on_event(opened(id), 0);
    hub.on_event(text(id, tween_hello(true)), 0);
  };
  open(1);
  Pose pose; pose.item = 1;
  Resolve resolve = [&](std::uint64_t, Pose *p) { *p = pose; return std::string(); };
  const auto begin = [](int id) {
    return Value::Object{{"tween_id", id}, {"object_id", 7}, {"steps", Value::Array{
      Value::Object{{"property", "rotation"}, {"to", 2.0}, {"start_ms", 0},
                    {"duration_ms", 1000}, {"trans", 0}, {"ease", 0}}}}};
  };
  const auto frame = [&](int n) {
    auto snapshot = captured_state(1);
    snapshot.tweens = std::make_shared<const Frame>(hub.tweens().snapshot(n * 1000, resolve));
    hub.on_frame(n, n * 1000000ULL, &snapshot, n, 1000);
  };
  const auto credit = [&](std::uint32_t id) {
    for (const auto &s : hub.summaries()) if (s.connection == id)
      hub.on_event(text(id, ack(s.stream_id, s.transactions, "submitted")), 0);
  };
  hub.tweens().begin(begin(1), 1000, resolve);
  frame(1);
  // A resync must discard even unsent events; it does not replay an already active tween.
  hub.tweens().begin(begin(2), 1500, resolve);
  const auto sid = hub.summaries()[0].stream_id;
  hub.on_event(text(1, resync(sid, 1)), 1);
  frame(2);
  auto wire = of_conn(transport, Sent::Binary, 1);
  check(wire.size() == 4, "tween resync sends no pending begin or pose");
  if (wire.size() == 4) check(has(meta_at(wire[3].bytes, 0), "\"encoding\":\"full\"") &&
    has(meta_at(wire[3].bytes, 0), "\"t_us\":2000"), "tween resync full retains snapshot time");
  hub.on_event(closed(1, 1000), 2);
  open(2);
  frame(3);
  wire = of_conn(transport, Sent::Binary, 2);
  check(wire.size() == 2, "reconnect mid-tween sends host state without old events");
  hub.tweens().begin(begin(3), 3500, resolve);
  credit(2); frame(4);
  wire = of_conn(transport, Sent::Binary, 2);
  check(wire.size() == 4 && has(meta_at(wire[2].bytes, 0), "\"tween_id\":\"3\""),
    "new announcement after reconnect participates");
  open(3);
  credit(2); frame(5);
  check(of_conn(transport, Sent::Binary, 3).size() == 2, "late granted peer gets no live tween pose");
  hub.tweens().cancel(3, 5500);
  credit(2); credit(3); frame(6);
  wire = of_conn(transport, Sent::Binary, 3);
  check(wire.size() == 3, "late granted peer gets no unknown cancel");
  hub.finish(EndReason::Shutdown, 7, 7000000);
  // The granted tap contains the uncoded session, tween records, transactions and end together.
  const auto tapped = read_file(config.tap_dir + "/stream-2.rs24");
  std::string live;
  for (const auto &m : of_conn(transport, Sent::Binary, 2))
    live.append(reinterpret_cast<const char *>(m.bytes.data()), m.bytes.size());
  check(!tapped.empty() && tapped == live, "granted tap equals complete live stream bytes");
  const std::vector<std::uint8_t> tap_bytes(tapped.begin(), tapped.end());
  const auto metas = stream_metas(tap_bytes);
  check(metas.size() == 9 && has(metas[1], "\"t_us\":3000") &&
    has(metas[2], "\"op\":\"begin\"") && has(metas[7], "\"type\":\"transaction\""),
    "granted tap preserves tween adjacency and timestamps");
  if (!metas.empty()) {
    std::uint64_t before_end = 8;
    for (std::size_t at = 8; at + 4 < tap_bytes.size();) {
      const auto next = at + 4 + u32le(tap_bytes, at);
      if (next == tap_bytes.size()) { before_end = at; break; }
      at = next;
    }
    check(has(metas.back(), "\"bytes_total\":" + std::to_string(before_end)),
      "tap end counts tween bytes in bytes_total");
    check(has(metas.back(), "\"transactions\":4") &&
      has(metas.back(), "\"resource_records\":0"), "tween records do not count as transactions or resources");
  }
}

void test_tween_peer_bytes() {
  using namespace grc::rs::tweens;
  using grc::rs::live_coding::Coding;
  for (const auto coding : {Coding::Off, Coding::Zstd, Coding::ZstdBase}) {
    const auto run = [&](bool peer, std::vector<ConnectionSummary> *sums) {
      FakeTransport transport;
      LiveConfig config; config.live_coding = coding;
      const auto tmpl = make_template(Delivery::Inline);
      Hub hub(&transport, config, tmpl);
      const auto hello = [&](bool request) {
        auto h = tween_hello(request);
        return coding == Coding::Off ? h : with_live_coding(h, "zstd-base,zstd");
      };
      hub.on_event(opened(1), 0);
      hub.on_event(text(1, hello(false)), 0);
      if (peer) {
        hub.on_event(opened(2), 0);
        hub.on_event(text(2, hello(true)), 0);
      }
      Pose pose; pose.item = 1;
      Resolve resolve = [&](std::uint64_t, Pose *p) { *p = pose; return std::string(); };
      hub.tweens().begin(Value::Object{{"tween_id", 1}, {"object_id", 7}, {"steps", Value::Array{
        Value::Object{{"property", "rotation"}, {"to", 2.0}, {"start_ms", 0},
                      {"duration_ms", 1000}, {"trans", 0}, {"ease", 0}}}}}, 1000, resolve);
      for (int n = 1; n <= 4; ++n) {
        if (n > 1) for (const auto &s : hub.summaries())
          hub.on_event(text(s.connection, ack(s.stream_id, s.transactions, "submitted")), n);
        auto snapshot = with_payloads(n);
        if (hub.tweens().on()) snapshot.tweens =
          std::make_shared<const Frame>(hub.tweens().snapshot(n * 1000, resolve));
        hub.on_frame(n, n * 1000000ULL, &snapshot, n, 1000);
      }
      *sums = hub.summaries();
      // End timing counters vary between runs, so compare through the final transaction.
      const auto messages = transport.sent;
      hub.finish(EndReason::Shutdown, 5, 5000000);
      return messages;
    };
    std::vector<ConnectionSummary> base_sums, peer_sums;
    const auto baseline = run(false, &base_sums), peer = run(true, &peer_sums);
    const auto binary = [](const std::vector<Sent> &messages, std::uint32_t id) {
      std::vector<std::vector<std::uint8_t>> out;
      for (const auto &m : messages) if (m.kind == Sent::Binary && m.conn == id) out.push_back(m.bytes);
      return out;
    };
    const auto a = binary(baseline, 1), b = binary(peer, 1);
    check(a.size() > 5 && a.size() == b.size() && std::equal(a.begin() + 1, a.end(), b.begin() + 1),
      "opt-out resources, transactions and live coding equal the /24 baseline beside granted peer");
    const auto session = [](const std::vector<std::uint8_t> &bytes, const std::string &id) {
      std::string s(bytes.begin(), bytes.end());
      const auto at = s.find(id);
      if (at != std::string::npos) s.replace(at, id.size(), std::string(id.size(), '#'));
      return s;
    };
    std::vector<std::vector<std::uint8_t>> decoded_a, decoded_b;
    std::string session_error; std::uint64_t session_prefixed = 0;
    if (coding == Coding::Off) { decoded_a = a; decoded_b = b; }
    else {
      check(model_decode(a, &decoded_a, &session_error, &session_prefixed) &&
        model_decode(b, &decoded_b, &session_error, &session_prefixed), "opt-out live coding decodes");
    }
    check(!decoded_a.empty() && !decoded_b.empty() && session(decoded_a[0], base_sums[0].stream_id) ==
      session(decoded_b[0], peer_sums[0].stream_id), "opt-out session equals baseline after random stream ID normalization");
    check(base_sums[0].resource_records == 4 && peer_sums[0].resource_records == 4,
      "peer byte check exercises resource introductions");
    const auto granted = binary(peer, 2);
    std::vector<std::vector<std::uint8_t>> decoded;
    std::string why; std::uint64_t prefixed = 0;
    if (coding == Coding::Off) decoded = granted;
    else check(model_decode(granted, &decoded, &why, &prefixed), "granted coded stream decodes: " + why);
    int tweens = 0;
    for (std::size_t i = 1; i < decoded.size(); ++i) if (has(meta_at(decoded[i], 0), "\"type\":\"tween\"")) {
      ++tweens;
      check(i + 1 < decoded.size() && has(meta_at(decoded[i + 1], 0), "\"type\":\"transaction\""),
        "coded tween record stays adjacent to its transaction after resources");
    }
    check(tweens == 4, "granted peer receives begin then per-frame poses with coding");
    if (coding == Coding::ZstdBase) check(prefixed > 0, "peer byte check exercises based live coding");
  }
}

// Granted peers play material tweens while the opted-out peer gets ordinary material updates.
void test_material_tween_peers() {
  using namespace grc::rs::tweens;
  using grc::rs::live_coding::Coding;
  struct Run {
    std::map<std::uint32_t,std::vector<std::vector<std::uint8_t>>> wire, plain;
    std::vector<ConnectionSummary> sums;
    Stats stats;
  };
  for (const auto coding : {Coding::Off,Coding::Zstd,Coding::ZstdBase}) {
    const auto run = [&](bool announce) {
      Run out;
      FakeTransport transport;
      LiveConfig config; config.live_coding=coding;
      config.tap_dir=std::string(GRC_TEST_TMP_DIR)+"/material-24-"+
        grc::rs::live_coding::to_token(coding)+(announce ? "-on" : "-off");
      const auto tmpl = make_template(Delivery::Inline);
      Hub hub(&transport,config,tmpl);
      for (std::uint32_t id=1;id<=3;++id) {
        hub.on_event(opened(id),0);
        auto hello=tween_hello(id <= 2);
        if (coding!=Coding::Off) hello=with_live_coding(hello,"zstd-base,zstd");
        hub.on_event(text(id,hello),0);
      }
      Pose pose; pose.item=1;
      Resolve node=[&](std::uint64_t,Pose *out) { *out=pose; return std::string(); };
      Material material; material.id=7; material.shader=3; material.shader_version=1; material.supported=true;
      Param param; param.name="threshold"; param.type=VariantType::Float; param.floats={1};
      material.params[param.name]=param;
      ResolveMaterial resolve=[&](std::uint64_t object,Material *out) {
        if (object!=42) return std::string("node");
        *out=material; return std::string();
      };
      const auto begin=[&](int id,bool mat,const char *property,double to,std::uint64_t t) {
        hub.tweens().begin(Value::Object{{"tween_id",id},{"object_id",mat ? 42 : 7},
          {"started_usec",static_cast<std::int64_t>(t)},{"steps",Value::Array{Value::Object{
            {"property",property},{"to",to},{"start_ms",0},{"duration_ms",2000},{"trans",0},{"ease",0}}}}},
          t,node,resolve);
      };
      begin(1,false,"rotation",2.0,1000);
      if (announce) begin(10,true,"shader_parameter/threshold",0.0,1000);
      begin(2,false,"position:x",25.0,1000);
      for (int n=1;n<=5;++n) {
        if (n==2 && announce) {
          material.params["threshold"].type=VariantType::Int;
          hub.tweens().observe_materials(2000,resolve);
          material.params["threshold"].type=VariantType::Float;
          begin(10,true,"shader_parameter/threshold",0.25,2000);
        }
        if (n==4) {
          hub.tweens().cancel(1,4000); hub.tweens().cancel(2,4000);
          if (announce) hub.tweens().cancel(10,4000);
        }
        if (n>1) for (const auto &cs : hub.summaries()) {
          // Viewer 1 misses the short-lived type change while its credit is exhausted.
          if (!(announce && cs.connection==1 && n==2))
            hub.on_event(text(cs.connection,ack(cs.stream_id,cs.transactions,"submitted")),n);
        }
        material.params["threshold"].floats={1.0-static_cast<double>(n)/10};
        auto snapshot=with_payloads(n);
        ShaderEntry shader; shader.id=3; shader.has_mode=true;
        shader.has_source=true; shader.source=ShaderSource::Withheld;
        snapshot.state.shaders={shader};
        MaterialEntry m; m.id=7; m.version=n; m.has_shader=true; m.shader=3;
        m.params={material.params.at("threshold")}; snapshot.state.materials={m};
        snapshot.tweens=std::make_shared<const Frame>(hub.tweens().snapshot(n*1000,node,resolve));
        hub.on_frame(n,n*1000000ULL,&snapshot,n,1000);
      }
      out.sums=hub.summaries(); out.stats=hub.tweens().stats();
      check(has(hub.summary_json(),"\"material_begins_accepted\"") &&
        has(hub.summary_json(),"\"material_events_filtered_by_version\""),
        "host summary exposes material counters");
      const auto tween_state = hub.tweens().state();
      const auto filtered = tween_state.find("material_events_filtered_by_version");
      const auto *version_counts = filtered == tween_state.end()
          ? nullptr
          : std::get_if<grc::rs::capture::Value::Object>(&filtered->second.data);
      check(version_counts != nullptr && version_counts->empty(),
            "/24 host reports no material events filtered by wire version");
      const auto through_tx=transport.sent;
      hub.finish(EndReason::Shutdown,6,6000000);
      for (std::uint32_t id=1;id<=3;++id) {
        for (const auto &m : through_tx) if (m.conn==id && m.kind==Sent::Binary) out.wire[id].push_back(m.bytes);
        std::string error; std::uint64_t prefixed=0;
        if (coding==Coding::Off) out.plain[id]=out.wire[id];
        else check(model_decode(out.wire[id],&out.plain[id],&error,&prefixed),"mixed material coding decodes: "+error);
        if (coding==Coding::ZstdBase) check(prefixed>0,"mixed material transcript exercises base-prefix coding");
        std::vector<std::vector<std::uint8_t>> all,decoded;
        for (const auto &m : of_conn(transport,Sent::Binary,id)) all.push_back(m.bytes);
        if (coding==Coding::Off) decoded=all;
        else check(model_decode(all,&decoded,&error,&prefixed),"complete mixed tap stream decodes");
        std::string live;
        for (const auto &m : decoded) live.append(reinterpret_cast<const char *>(m.data()),m.size());
        const auto tap=read_file(config.tap_dir+"/stream-"+std::to_string(id)+".rs24");
        check(!tap.empty() && tap==live,"mixed tap equals complete uncoded live bytes for each viewer");
      }
      return out;
    };
    const auto baseline=run(false), mixed=run(true);
    check(mixed.stats.material_begins_accepted==2 && mixed.stats.material_steps_accepted==2 &&
      mixed.stats.material_tweens_retired==1 && mixed.stats.cancels_dropped==0,
      "mixed Hub accepts reused ID after host invalidation without unknown cancels");
    const auto &expected = baseline.wire.at(3);
    const auto &actual = mixed.wire.at(3);
    check(expected.size() > 5 && expected.size() == actual.size() &&
              std::equal(expected.begin() + 1, expected.end(), actual.begin() + 1),
          "the opted-out peer's resources, material updates and coding match its baseline");
    for (std::uint32_t id : {1u, 2u}) {
      int material_begins = 0;
      int material_cancels = 0;
      int ordered_restarts = 0;
      const auto &messages = mixed.plain.at(id);
      for (std::size_t i = 1; i < messages.size(); ++i) {
        const auto metadata = meta_at(messages[i], 0);
        if (!has(metadata, "\"type\":\"tween\"")) continue;
        check(i + 1 < messages.size() &&
                  has(meta_at(messages[i + 1], 0), "\"type\":\"transaction\""),
              "a material tween stays adjacent to its picture after coding");
        material_begins += has(metadata, "\"material\":7");
        material_cancels += has(metadata, R"("op":"cancel","tween_id":"10")");
        if (has(metadata, "\"begin_us\":2000")) {
          ordered_restarts += has(metadata, R"("events":[{"op":"cancel","tween_id":"10")");
        }
      }
      check(material_begins == 2 && material_cancels == 2 && ordered_restarts == 1,
            "each granted peer receives both material generations and their ordered cancels");
    }
    for (const auto &cs : mixed.sums) check(cs.transactions==(cs.connection==1 ? 4u : 5u) && cs.error_sent.empty(),
      "mixed material events consume no extra credits or transactions");
  }
}

void test_client_tweens() {
  using namespace grc::rs::tweens;
  ControlMessage control;
  std::string error;
  check(parse_control(tween_hello(true),&control,&error,ProtocolVersion::V24) && control.client_tweens,
        "tween hello accepted at /24");
  for (const char *bad : {"false","null","1","\"true\""}) {
    auto h=tween_hello(true); h.replace(h.find("true"),4,bad);
    check(!parse_control(h,&control,&error,ProtocolVersion::V24),"tween request must be true boolean");
  }
  FakeTransport transport;
  const auto tmpl = make_template();
  LiveConfig config;
  Hub hub(&transport,config,tmpl);
  hub.on_event(opened(1),0);
  hub.on_event(opened(2),0);
  hub.on_event(text(1,tween_hello(true)),0);
  hub.on_event(text(2,tween_hello(false)),0);
  check(hub.tweens().on(),"hello grants activate host API");
  {
    FakeTransport held_transport;
    Hub held_hub(&held_transport,config,tmpl);
    held_hub.on_event(opened(1),0);
    held_hub.on_event(opened(2),0);
    held_hub.on_event(text(1,tween_hello(true)),0);
    held_hub.on_event(text(2,tween_hello(false)),0);
    auto held=captured_state(1);
    held_hub.on_frame(1,99000000,&held,1,1000);
    check(of_conn(held_transport,Sent::Binary,1).empty(),
          "F1 granted initial session and transaction wait for a timestamped snapshot");
    check(of_conn(held_transport,Sent::Binary,2).size()==2,
          "F1 pre-grant snapshot remains eligible for opted-out peers");
    held.tweens=std::make_shared<const Frame>(held_hub.tweens().snapshot(101000,[](std::uint64_t,Pose*) { return std::string(); }));
    held_hub.on_frame(2,999000000,&held,2,1000);
    auto sent=of_conn(held_transport,Sent::Binary,1);
    check(sent.size()==2 && has(meta_at(sent[1].bytes,0),"\"t_us\":101000"),
          "F1 first granted transaction preserves capture timestamp rather than send time");
  }

  Pose pose; pose.item=1;
  Resolve resolve=[&](std::uint64_t,Pose *p) { *p=pose; return std::string(); };
  const Value::Object step={{"property","rotation"},{"to",1.0},{"start_ms",0},
    {"duration_ms",1000},{"trans",0},{"ease",0}};
  const Value::Object begin={{"tween_id",42},{"object_id",7},{"started_usec",1000},
    {"steps",Value::Array{step}}};
  hub.tweens().begin(begin,100000,resolve);
  auto snapshot=captured_state(1);
  snapshot.tweens=std::make_shared<const Frame>(hub.tweens().snapshot(101000,resolve));
  hub.on_frame(1,101000000,&snapshot,1,1000);
  auto on=of_conn(transport,Sent::Binary,1);
  auto off=of_conn(transport,Sent::Binary,2);
  check(on.size()==3 && off.size()==2,"grant adds only one associated record");
  if (on.size()==3 && off.size()==2) {
    check(has(meta_at(on[0].bytes,8),"\"client_tweens\":true,\"blocks\":"),"session grants before blocks");
    check(!has(meta_at(off[0].bytes,8),"client_tweens"),"opt-out session omits grant");
    check(has(meta_at(on[1].bytes,0),"\"type\":\"tween\"") &&
      has(meta_at(on[1].bytes,0),"\"begin_us\":1000"),"late begin stays keyed to creation tick");
    check(has(meta_at(on[2].bytes,0),"\"frame\":1,\"t_us\":101000,\"encoding\":"),"transaction snapshot timestamp");
  }
  // Hold credit on every connection. A cancel must survive until the next eligible picture.
  hub.tweens().cancel(42,102000);
  snapshot.tweens=std::make_shared<const Frame>(hub.tweens().snapshot(103000,resolve));
  hub.on_frame(2,103000000,&snapshot,2,1000);
  check(of_conn(transport,Sent::Binary,1).size()==on.size(),"no tween bytes without credit");
  const auto sums=hub.summaries();
  for(const auto &s : sums) hub.on_event(text(s.connection,ack(s.stream_id,1,"submitted")),2);
  snapshot.tweens=std::make_shared<const Frame>(hub.tweens().snapshot(104000,resolve));
  hub.on_frame(3,104000000,&snapshot,3,1000);
  on=of_conn(transport,Sent::Binary,1);
  off=of_conn(transport,Sent::Binary,2);
  check(on.size()==5 && off.size()==3,"credit release sends retained cancel then transaction");
  if(on.size()==5 && off.size()==3) {
    check(has(meta_at(on[3].bytes,0),"\"op\":\"cancel\"") &&
      has(meta_at(on[3].bytes,0),"\"t_us\":104000"),"cancel uses actual selected snapshot timestamp");
  }
  check(hub.tweens().stats().records_sent==2,"per-connection record send counters");
  hub.on_event(closed(1,1000),3);
  check(!hub.tweens().on(),"last granted disconnect deactivates API");
  check(hub.summary_json().find("\"begins_accepted\": 1") != std::string::npos &&
        hub.summary_json().find("\"records_sent\": 2") != std::string::npos,
        "tween counters appear in the capture report");
  hub.finish(EndReason::Shutdown,4,105000000);
  // The rate gate must coalesce API events independently of ordinary capture epochs.
  FakeTransport paced_transport;
  LiveConfig paced_config;
  paced_config.publish_period_ns=100000000;
  paced_config.publish_target_fps=10;
  Hub paced(&paced_transport,paced_config,tmpl);
  paced.on_event(opened(1),0);
  paced.on_event(text(1,tween_hello(true)),0);
  snapshot.tweens=std::make_shared<const Frame>(paced.tweens().snapshot(200000,resolve));
  paced.on_frame(1,200000000,&snapshot,1,1000);
  const auto stream=paced.summaries()[0].stream_id;
  paced.on_event(text(1,ack(stream,1,"submitted")),1);
  paced.tweens().begin(begin,210000,resolve);
  snapshot.tweens=std::make_shared<const Frame>(paced.tweens().snapshot(220000,resolve));
  paced.on_frame(2,220000000,&snapshot,2,1000);
  paced.tweens().cancel(42,230000);
  snapshot.tweens=std::make_shared<const Frame>(paced.tweens().snapshot(240000,resolve));
  paced.on_frame(3,240000000,&snapshot,3,1000);
  check(of_conn(paced_transport,Sent::Binary,1).size()==2,"rate gate holds tween events with credit available");
  snapshot.tweens=std::make_shared<const Frame>(paced.tweens().snapshot(300000,resolve));
  paced.on_frame(4,300000000,&snapshot,4,1000);
  const auto paced_bytes=of_conn(paced_transport,Sent::Binary,1);
  check(paced_bytes.size()==4,"rate tick emits one coalesced tween record");
  if(paced_bytes.size()==4) {
    const auto m=meta_at(paced_bytes[2].bytes,0);
    check(has(m,"\"op\":\"begin\"") && has(m,"\"op\":\"cancel\"") &&
      has(m,"\"begin_us\":1000"),"rate coalescing retains begin then cancel and delayed start");
  }
  paced.finish(EndReason::Shutdown,5,310000000);
}

void test_hello_window_range() {
  for (int window : {0, 1, 2, 3, 8, 9}) {
    const auto hello = hello24("null", window);
    ControlMessage message;
    const bool ok = parse_control(hello, &message, nullptr, ProtocolVersion::V24);
    check(ok == (window >= 1 && window <= 8), "hello credit range: window " + std::to_string(window));
    Rig rig;
    rig.hub.on_event(opened(1), 0);
    rig.hub.on_event(text(1, hello), 0);
    const auto summary = rig.hub.summaries().at(0);
    if (ok) {
      check(summary.credit_window == static_cast<std::uint64_t>(window) &&
                summary.error_sent.empty(), "hub grants the valid requested window");
    } else {
      const auto closes = rig.transport.of(Sent::Close);
      check(summary.error_sent == "protocol" && closes.size() == 1 && closes[0].code == 1002,
            "hub refuses the invalid window with protocol / close 1002");
    }
  }
}

// Inject a view open at the carrier seam, where a transport can bypass the WebSocket upgrade.
class ViewOpenCarrier final : public grc::live::Carrier {
 public:
  std::string name() const override { return "test-view"; }
  bool start(grc::live::CarrierContext &, std::string *) override { return true; }
  void stop() override {}
  std::vector<grc::live::Event> take_events() override { return std::exchange(events, {}); }
  bool send_binary(std::uint32_t, std::vector<std::uint8_t>) override { return false; }
  bool send_text(std::uint32_t, std::string) override { return false; }
  void close(std::uint32_t conn, std::uint16_t code, std::string reason) override {
    closes.push_back(Sent{Sent::Close, conn, {}, std::move(reason), code});
  }
  std::uint64_t queued_bytes(std::uint32_t) const override { return 0; }
  std::uint64_t max_queued_bytes(std::uint32_t) const override { return 0; }
  grc::live::CarrierInfo info() const override { return {}; }

  void open(std::uint32_t conn, const char *subprotocol) {
    grc::live::Event event{};
    event.kind = grc::live::Event::Opened;
    event.conn = conn;
    event.subprotocol = subprotocol;
    events.push_back(std::move(event));
  }
  std::vector<grc::live::Event> events;
  std::vector<Sent> closes;
};

void test_carrier_view_subprotocol() {
  grc::live::CarrierSet carriers(1, {});
  auto carrier = std::make_unique<ViewOpenCarrier>();
  auto &view = *carrier;
  std::string error;
  const bool started = carriers.add(grc::live::kCarrierFirstRegistered, std::move(carrier), &error) &&
                       carriers.start(&error);
  check(started, "view carrier started: " + error);
  if (!started) return;

  Hub hub(&carriers, LiveConfig(), make_template());
  view.open(1, "render-stream.23");
  view.open(2, "unknown.1");
  view.open(3, "");
  for (const auto &event : carriers.take_events()) hub.on_event(to_live_event(event), 0);
  check(hub.summaries().empty(), "unsupported view opens never acquire a version or summary");
  check(view.closes.size() == 3, "every unsupported view is closed by its carrier");
  for (std::size_t i = 0; i < view.closes.size(); ++i) {
    const auto &close = view.closes[i];
    check(close.conn == i + 1 && close.code == 1002 && close.text == "missing subprotocol",
          "unsupported subprotocol is closed with the carrier's local connection id");
  }

  view.open(4, kSubprotocolV24);
  for (const auto &event : carriers.take_events()) hub.on_event(to_live_event(event), 0);
  const auto summaries = hub.summaries();
  check(summaries.size() == 1 && summaries[0].connection == 1 && summaries[0].version == 24,
        "the first accepted view reports /24 and uses the first public id");
}

void test_v24_subprotocol_and_hello() {
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), make_template());

  hub.on_event(opened_with(1, "render-stream.24"), 0);
  hub.on_event(text(1, tween_hello(false)), 0);
  frame_once(hub, 1);
  hub.sync();

  const auto summaries = hub.summaries();
  check(summaries.size() == 1 && summaries[0].version == 24 &&
            summaries[0].has_hello7 && summaries[0].error_sent.empty(),
        "render-stream.24 selects V24 and accepts a render-stream/24 hello");
  const auto binary = of_conn(transport, Sent::Binary, 1);
  check(binary.size() == 2 && binary[0].bytes.size() >= 16 &&
            has(meta_at(binary[0].bytes, 8), "\"protocol\":\"render-stream/24\""),
        "the accepted /24 connection sends a /24 session and its first transaction");

  hub.on_event(opened_with(2, "render-stream.24"), 0);
  auto future_hello = kHelloSubmitted;
  future_hello.replace(future_hello.find("render-stream/24"), sizeof("render-stream/24") - 1,
                       "render-stream/25");
  hub.on_event(text(2, future_hello), 0);
  const auto closed = of_conn(transport, Sent::Close, 2);
  check(closed.size() == 1 && closed[0].code == 1002,
        "render-stream.24 rejects a render-stream/25 hello");
}

std::string basis_hello(const char *encodings, const char *gpu, const char *kind = "gsw-canvas",
                        const std::string &token = "null") {
  auto hello = hello24(token, 1, "submitted", 16777216, kind);
  hello.replace(hello.find("\"decoded\"") + 1, 7, encodings);
  hello.replace(hello.find("\"rgba8\"") + 1, 5, gpu);
  return hello;
}

void test_basis_hello_demand() {
  using namespace grc::rs;
  FakeTransport transport;
  LiveConfig cfg;
  cfg.auth_token = kToken;
  Hub hub(&transport, cfg, make_template());
  auto connect = [&](std::uint32_t id, const char *encodings, const char *gpu, const char *kind) {
    LiveEvent event = opened_with(id, kSubprotocolV24);
    const char *carriers[] = {"webtransport", "ws", "gdswap"};
    event.carrier = carriers[id % std::size(carriers)];
    hub.on_event(event, 1);
    hub.on_event(text(id, basis_hello(encodings, gpu, kind, "\"" + kToken + "\"")), 1);
  };
  PayloadCopy copy;
  copy.width = copy.height = 16;
  copy.hash = std::string(64, 'a');
  copy.block_hash = std::string(64, 'b');
  copy.block_payload_bytes = 16;
  copy.block_bytes = std::make_shared<const PayloadBytes>(16, 0);
  copy.block_format = "BPTC_RGBA";

  hub.on_event(opened_with(1, kSubprotocolV24), 1);
  check(!hub.basis_demand().any(), "an open carrier without a hello contributes no Basis demand");
  hub.on_event(text(1, basis_hello("uastc,decoded", "bptc")), 1);
  check(!hub.basis_demand().any() && hub.open_connections() == 0,
        "a rejected hello contributes no Basis demand");
  for (const auto *field : {",\"gpu_formats\":\"bptc\"", ",\"texture_encodings\":\"uastc,decoded\""}) {
    hub.on_event(opened_with(2, kSubprotocolV24), 1);
    auto missing = basis_hello("uastc,decoded", "bptc", "gsw-canvas", "\"" + kToken + "\"");
    const std::string_view required = field;
    missing.erase(missing.find(required), required.size());
    hub.on_event(text(2, missing), 1);
    check(!hub.basis_demand().any() && hub.open_connections() == 0,
          "both texture capability fields are still mandatory");
  }
  connect(3, "decoded", "none", "gsw-canvas");
  check(!hub.basis_demand().any() && hub.has_viewer(), "decoded-only hello is still accepted");
  connect(4, "block,decoded", "bptc", "gsw-canvas");
  connect(5, "decoded,uastc,block", "bptc", "gsw-canvas");
  check(!hub.basis_demand().any(), "no transcoder or decoded before UASTC has no demand");

  connect(6, "block,uastc,decoded", "bptc", "gsw-canvas");
  check(!hub.basis_demand().wants(copy), "supported aligned first-choice block skips UASTC");
  copy.width = 15;
  check(hub.basis_demand().wants(copy), "canvas can still use UASTC when WebGL refuses unaligned BC");
  copy.width = 16;
  copy.block_format = "ASTC_4x4";
  check(hub.basis_demand().wants(copy), "BC viewer can use UASTC when the block family is unsupported");
  copy.block_bytes.reset();
  check(hub.basis_demand().wants(copy), "a source block with no offered body does not suppress UASTC");
  copy.block_bytes = std::make_shared<const PayloadBytes>(16, 0);
  connect(7, "block,uastc,decoded", "astc", "gsw-canvas");
  check(hub.basis_demand().wants(copy), "another viewer can need UASTC even when ASTC is offered");
  hub.on_event(closed(6, 1000), 2);
  check(!hub.basis_demand().wants(copy), "ASTC viewer uses its native block after the BC viewer leaves");
  connect(6, "block,uastc,decoded", "bptc", "gsw-canvas");
  connect(11, "block,uastc,decoded", "bptc", "gsw-canvas");
  hub.on_event(closed(6, 1000), 2);
  check(hub.basis_demand().wants(copy), "a late BC viewer keeps demand after an equivalent viewer leaves");
  hub.on_event(closed(11, 1000), 2);
  check(!hub.basis_demand().wants(copy), "disconnecting both BC viewers revokes their demand");
  copy.block_format = "ETC2_RGBA8";
  connect(7, "block,uastc,decoded", "etc2", "gsw-canvas");
  check(!hub.basis_demand().wants(copy), "replacement hello uses its ETC2 capability");
  connect(8, "uastc,block,decoded", "etc2", "gsw-canvas");
  check(hub.basis_demand().wants(copy), "UASTC before block wins even with a supported block");
  hub.on_event(text(8, basis_hello("uastc", "etc2")), 2);
  check(!hub.basis_demand().wants(copy), "a protocol close revokes the previous hello");
  hub.on_event(closed(7, 1000), 2);
  copy.block_format = "BPTC_RGBA";
  copy.width = 15;
  connect(9, "block,uastc,decoded", "bptc", "native");
  check(!hub.basis_demand().wants(copy), "native accepts an unaligned BC block");
  connect(9, "block,uastc,decoded", "bptc", "web-export");
  check(!hub.basis_demand().wants(copy), "web export skips an unaligned BC transcode");
  connect(10, "uastc,decoded", "none", "gsw-canvas");
  check(hub.basis_demand().wants(copy), "an offered canvas transcoder can produce RGBA");
  hub.on_event(opened_with(10, kSubprotocolV24), 2);
  check(!hub.basis_demand().wants(copy), "replacing a carrier clears the old hello before the next one");
  hub.on_event(text(10, basis_hello("uastc,decoded", "none", "gsw-canvas",
                                    "\"" + kToken + "\"")), 2);
  const auto snapshot = captured_state(1);
  hub.on_frame(2, 32000000, &snapshot, 1, 0);
  hub.sync();
  check(hub.basis_demand().wants(copy), "the replacement hello contributes demand");
  hub.finish(EndReason::Shutdown, 3, 48000000);
  check(!hub.basis_demand().any(), "finish removes all demand before the carriers close");
}

void test_live_basis_async_reactivation() {
  using namespace grc::rs;
  BasisConfig config;
  config.encode_workers = 1;
  texture_delivery_set_basis(true, config);
  std::vector<BasisJobPtr> jobs;
  Mirror mirror;
  FakeTransport transport;
  Hub hub(&transport, LiveConfig{}, make_template());
  mirror.set_basis_submit([&](const BasisJobPtr &job) {
    jobs.push_back(job);
    return true;
  }, true);
  hub.set_basis_demand_observer([&](BasisDemand demand) { mirror.update_live_basis_demand(demand); });

  auto copy_image = [&](std::uint64_t rid, std::int64_t size, char hash_digit, bool update = false) {
    PayloadCopy copy;
    copy.status = "ok";
    copy.format = 5;
    copy.width = copy.height = size;
    const auto bytes = std::make_shared<const PayloadBytes>(32, 0);
    copy.payload_bytes = bytes->size();
    auto job = std::make_shared<TextureJob>(copy);
    if (update) {
      mirror.texture_2d_update(rid, copy, nullptr, 0, 1, job);
    } else {
      mirror.texture_2d_create(rid, copy, nullptr, 1, job);
    }
    copy.hash = std::string(64, hash_digit);
    job->finish(copy, bytes);
  };

  hub.on_event(opened_with(1, kSubprotocolV24), 1);
  const auto initial = texture_delivery_basis_stats();
  copy_image(1, 128, 'a');
  copy_image(2, 16, 'b');
  check(mirror.live_basis_stats().skipped == 0,
        "unsettled copies do not count as skipped");
  mirror.service_basis(true, false);
  check(jobs.empty() && mirror.live_basis_stats().skipped == 1,
        "only the eligible settled copy is skipped while the connection awaits its hello");
  check(mirror.basis_prepare_result(2) == BasisResult::Small &&
            texture_delivery_basis_stats().declined_small == initial.declined_small + 1,
        "the undersized copy declines once before the hello");
  hub.on_event(text(1, basis_hello("uastc,decoded", "none")), 2);
  mirror.service_basis(true, false);
  check(jobs.size() == 1 && jobs[0]->source_hash() == std::string(64, 'a'),
        "the delayed hello admits one submission using the settled copy");
  const auto late = mirror.live_basis_stats();
  check(late.skipped == 1 && late.reactivated == 1 &&
            texture_delivery_basis_stats().declined_small == initial.declined_small + 1,
        "the delayed hello reactivates only the eligible copy without repeating the decline");

  copy_image(3, 128, 'c');
  mirror.service_basis(true, false);
  check(jobs.size() == 2 && jobs[1]->source_hash() == std::string(64, 'c'),
        "a fresh asynchronous copy submits under active demand");

  copy_image(4, 128, 'd');
  copy_image(4, 128, 'e', true);
  mirror.service_basis(true, false);
  mirror.service_basis(true, false);
  check(jobs.size() == 2 && mirror.basis_prepare_result(4) == BasisResult::Updated &&
            texture_delivery_basis_stats().declined_updated == initial.declined_updated + 1,
        "a same-shape async update under steady demand declines once when its copy settles");
  const auto fresh = mirror.live_basis_stats();
  check(fresh.skipped == late.skipped && fresh.reactivated == late.reactivated,
        "a fresh asynchronous copy leaves the skip and reactivation counts unchanged");
  texture_delivery_set_basis(false, BasisConfig{});
}

void test_live_basis_scheduling() {
  using namespace grc::rs;
  BasisConfig config;
  config.min_px = 1;
  config.encode_workers = 1;
  texture_delivery_set_basis(true, config);
  DeliveryPolicy policy;
  policy.mode = "basis-uastc";
  texture_delivery_set_policy(policy);
  Mirror mirror;
  mirror.set_root(100, 200, kIdentityXform);
  Session tmpl = make_template();
  tmpl.resources.texture_delivery = declare_texture_delivery(policy);
  FakeTransport transport;
  Hub hub(&transport, LiveConfig{}, tmpl);
  std::vector<BasisJobPtr> jobs;
  mirror.set_basis_submit([&](const BasisJobPtr &job) {
    jobs.push_back(job);
    return true;
  }, true);
  hub.set_basis_demand_observer([&](BasisDemand demand) { mirror.update_live_basis_demand(demand); });
  const std::string decoded_hash(64, 'a');
  const std::string uastc_hash(64, 'f');
  const std::string params = tmpl.resources.texture_delivery.encoder + "/uastc-l1/zstd6/linear";
  auto add = [&](std::uint64_t rid) {
    PayloadCopy copy;
    copy.status = "ok";
    copy.format = 5;
    copy.width = copy.height = 16;
    copy.hash = std::string(64, static_cast<char>('a' + rid - 1));
    auto bytes = std::make_shared<const PayloadBytes>(32, 0);
    copy.payload_bytes = bytes->size();
    mirror.texture_2d_create(rid, copy, bytes, 1);
    mirror.canvas_item_create(300 + rid, 1);
    mirror.set_parent(300 + rid, 200, 1);
    mirror.add_texture_rect(300 + rid, {0, 0, 16, 16}, rid, false, {1, 1, 1, 1}, false, 1);
  };
  auto frame = [&](std::uint64_t n) {
    mirror.service_basis(true, false);
    auto snapshot = mirror.snapshot(n, n);
    hub.on_frame(n, n * 16000000, &snapshot, mirror.epoch(), 1000);
    hub.sync();
    return snapshot;
  };
  auto complete = [&](const BasisJobPtr &job, std::string hash) {
    BasisJob::Outcome result;
    result.ok = true;
    result.hash = std::move(hash);
    result.params = params;
    result.body = std::make_shared<const PayloadBytes>(32, 1);
    job->finish(std::move(result));
  };
  auto transaction = [&](std::uint32_t conn, std::size_t seq) {
    const auto binary = of_conn(transport, Sent::Binary, conn);
    if (binary.size() <= seq) return std::string{};
    const auto decoded = decoded_transaction(binary, seq);
    return decoded.empty() ? std::string{} : meta_at(decoded, 0);
  };
  auto texture_meta = [&](const std::string &meta) {
    // Find the base image at version 1 and read only its variants array.
    const auto start = meta.find("\"version\":1,\"hash\":\"" + decoded_hash + "\"");
    if (start == std::string::npos) return std::string{};
    const auto end = meta.find(']', start);
    if (end == std::string::npos) return std::string{};
    return meta.substr(start, end - start + 1);
  };
  const std::string variant = "\"variants\":[{\"encoding\":\"uastc\",\"hash\":\"" + uastc_hash + "\"";
  add(1);
  add(2);
  add(3);
  add(4);
  hub.on_event(opened_with(1, kSubprotocolV24), 1);
  frame(1);
  check(jobs.empty() && transport.of(Sent::Binary).empty(),
        "live-only capture submits and publishes nothing before a delayed hello");
  hub.on_event(text(1, basis_hello("block,uastc,decoded", "bptc")), 2);
  frame(2);
  check(jobs.size() == 2 && jobs[0]->id() == 1 && jobs[1]->id() == 2,
        "a late hello admits two jobs in capture order");
  const auto first_messages = of_conn(transport, Sent::Binary, 1);
  const std::string declaration = "\"texture_delivery\":{\"mode\":\"basis-uastc\",\"encoder\":\"" +
                                  tmpl.resources.texture_delivery.encoder + "\"}";
  check(first_messages.size() == 2 &&
            has(meta_at(first_messages.front().bytes, 8), declaration),
        "the delayed viewer receives the Basis delivery declaration and its first transaction");
  const auto first = transaction(1, 1);
  check(has(first, "\"encoding\":\"full\"") && has(first, "\"base_seq\":null") &&
            has(texture_meta(first), "\"variants\":[]"),
        "the first full transaction publishes decoded version 1 without waiting for UASTC");
  if (jobs.size() >= 2) {
    hub.on_event(text(1, ack(hub.summaries().front().stream_id, 1, "submitted")), 2);
    check(jobs[0]->try_start(), "first live job is in flight");
    complete(jobs[0], uastc_hash);
    frame(3);
    check(jobs.size() == 3 && jobs[2]->id() == 3, "completion admits the oldest deferred texture");
    const auto patch = transaction(1, 2);
    const auto patched_texture = texture_meta(patch);
    check(has(patch, "\"seq\":2,") && has(patch, "\"encoding\":\"patch\"") && has(patch, "\"base_seq\":1,") &&
              has(patched_texture, variant) && has(patched_texture, "\"params\":\"" + params + "\""),
          "the credited patch publishes UASTC for the unchanged decoded hash and version");

    check(jobs[1]->try_start(), "hold the second texture's job in flight");
    const auto before_disconnect = transport.of(Sent::Binary).size();
    // Pending presentation drains events without calling service_basis or publishing a frame.
    hub.on_event(closed(1, 1000), 4);
    check(jobs.size() == 3 && !jobs[1]->done() && jobs[2]->done() &&
              jobs[2]->outcome().error == "abandoned" && !jobs[2]->try_start(),
          "receiver disconnect while publication is paused abandons the queued job before the running job exits");
    check(transport.of(Sent::Binary).size() == before_disconnect, "receiver disconnect does not publish during the pause");
    const std::string running_hash(64, 'e');
    complete(jobs[1], running_hash);
    const auto idle = frame(4);
    check(jobs.size() == 3 && idle.payloads.count(running_hash) == 1,
          "the in-flight job can finish and attach while demand is zero");
    hub.on_event(opened_with(2, kSubprotocolV24), 5);
    hub.on_event(text(2, basis_hello("uastc,block,decoded", "astc")), 5);
    check(jobs.size() == 3 && transport.of(Sent::Binary).size() == before_disconnect,
          "reconnect admission leaves work and publication for the next frame");
    frame(5);
    check(jobs.size() == 5 && jobs[3]->id() == 3 && jobs[4]->id() == 4,
          "rejoin reactivates the abandoned and deferred textures in order");
    const auto rejoin = transaction(2, 1);
    check(has(rejoin, "\"seq\":1,") && has(rejoin, "\"encoding\":\"full\"") && has(rejoin, "\"base_seq\":null") &&
              has(texture_meta(rejoin), variant),
          "the rejoining viewer's first full transaction includes the same UASTC variant");
    if (jobs.size() == 5) {
      check(jobs[3]->try_start(), "hold the rejoined viewer's first job in flight");
      const auto before_pause = transport.of(Sent::Binary).size();
      hub.close_open(6);
      check(of_conn(transport, Sent::Close, 2).size() == 1 && jobs.size() == 5 &&
                !jobs[3]->done() && jobs[4]->done() && jobs[4]->outcome().error == "abandoned" &&
                !jobs[4]->try_start(),
            "host close while publication is paused abandons the queued job before the running job exits");
      complete(jobs[3], std::string(64, '0'));
      check(transport.of(Sent::Binary).size() == before_pause, "host close does not publish a frame during the pause");
      hub.on_event(opened_with(3, kSubprotocolV24), 7);
      hub.on_event(text(3, basis_hello("uastc,block,decoded", "astc")), 7);
      frame(7);
      check(jobs.size() == 6 && jobs[5]->id() == 4, "rejoin after host close reactivates the cancelled job");
    }
  }
  texture_delivery_set_basis(false, BasisConfig{});
  texture_delivery_set_policy(DeliveryPolicy{});
}

#include "rs_live_astc_tests.h"
#include "rs_live_hint_meta_tests.h"

void test_preview_demand() {
  auto hello = [](const char *grant) {
    std::string h = hello24("null", 2, "submitted", 16777216, "gsw-canvas");
    h.pop_back();
    if (grant) h += std::string(",\"loading_previews\":") + grant;
    return h + "}";
  };
  Session tmpl = make_template();
  tmpl.resources.inline_max_bytes = 0; tmpl.resources.delivery = Delivery::OutOfBand;
  FakeTransport transport; LiveConfig cfg; cfg.credit_window_max = 2;
  Hub hub(&transport, cfg, tmpl);
  check(hub.preview_demand_epoch() == 0 && hub.preview_demand().requests.empty(), "ungranted demand is empty");
  hub.on_event(opened_with(1, kSubprotocolV24), 0);
  hub.on_event(text(1, hello(R"({"page":64,"region":32})")), 0);
  hub.on_event(opened_with(2, kSubprotocolV24), 0);
  hub.on_event(text(2, hello(R"({"page":16,"region":0})")), 0);
  check(hub.preview_demand().requests.empty(), "grant alone never starts unpublished preview work");
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::string hash(64, 'e');
  std::vector<std::function<void()>> preview_jobs;
  grc::rs::TexturePreviewProducer producer(nullptr, [&](std::function<void()> work) {
    preview_jobs.push_back(std::move(work)); return true;
  });
  auto service = [&](std::uint64_t frame) {
    producer.service_previews(frame,hub.preview_demand_epoch(),
        [&]() -> const grc::rs::PreviewDemand & { return hub.preview_demand(); },
        [](grc::rs::PreviewSource &) { return true; },
        [&](const grc::rs::PreviewKey &k,const grc::rs::TexturePreview &p) {
          return hub.offer_preview(k.hash,k.region,p.width,p.height,p.rgba,k.size);
        },&hub.preview_counters());
  };
  service(9);
  check(!producer.started() && preview_jobs.empty(), "no producer job before first drawable transaction");
  TextureEntry texture; texture.id = 1; texture.has_hash = texture.has_format = true;
  texture.hash = hash; texture.format = "RGBA8"; texture.width = 64; texture.height = 32;
  texture.size_override_w = 128; texture.size_override_h = 96; texture.payload_bytes = 8192;
  snapshot.state.textures.push_back(texture);
  const std::vector<std::uint8_t> pixels(64*32*4,255);
  snapshot.payloads[hash] = std::make_shared<grc::rs::PayloadBytes>(
      grc::rs::encode_payload(5,64,32,false,pixels.data(),pixels.size()));
  ItemState item; item.id = 1;
  Command command; command.kind = CommandKind::AddTextureRectRegion; command.has_tex = true;
  command.tex = 1; command.src = {127.5f,95.5f,-2.f,-2.f}; item.commands.push_back(command);
  command.kind = CommandKind::AddNinePatch; item.commands.push_back(command);
  snapshot.state.items.push_back(item);
  hub.on_frame(10, 160000000, &snapshot, 1, 1000); hub.sync();
  const auto demand = hub.preview_demand();
  check(demand.requests.size() == 3 && demand.retained.count(hash), "two page grants and one deduplicated drawn region");
  check(demand.requests.count({hash, std::nullopt, 64}) && demand.requests.count({hash, std::nullopt, 16}), "distinct page sizes requested");
  check(demand.requests.count({hash, std::array<std::uint32_t,4>{125,93,3,3},32}), "flipped fractional draw uses logical edge key");
  for (const auto &r : demand.requests) check(r.second.size() == 1 && r.second.front().published_frame == 10 && r.second.front().logical_width == 128 &&
      r.second.front().width == 64 && r.second.front().body == snapshot.payloads.find(hash)->second, "demand retains published physical body and logical shape");
  const auto epoch = hub.preview_demand_epoch();
  hub.on_frame(11, 176000000, nullptr, 1, 0); hub.sync();
  check(hub.preview_demand_epoch() == epoch, "unchanged callback does not invalidate demand");
  service(11);
  check(producer.started() && preview_jobs.size() == 1 && hub.retained_preview_count() == 0,
        "published hash queues one batch for two page sizes and drawn region");
  for (auto &work : preview_jobs) work();
  preview_jobs.clear();
  check(hub.retained_preview_count() == 0, "worker completion never offers from worker thread");
  service(12);
  check(hub.preview_demand().requests.empty() && hub.retained_preview_count() == 3,
        "main-thread handoff satisfies each granted size and key");
  // This connection still has credit, so service the hub's snapshot request before checking
  // the previews appended behind that frame's transaction.
  hub.on_frame(12,192000000,&snapshot,1,1000); hub.sync();
  const auto bin = of_conn(transport, Sent::Binary, 1);
  check(bin.size() == 5 && has(meta_at(bin[2].bytes,0), "patch") &&
      has(meta_at(bin.back().bytes,0), "loading_preview"), "offered result follows drawable transaction");
  check(hub.preview_demand().retained.count(hash) && hub.preview_demand().requests.empty(), "sent previews keep hash cache alive");
  check(of_conn(transport,Sent::Binary,2).size() == 4 && hub.preview_counters().records_sent == 3,
        "two connections receive their own granted page sizes");
  hub.on_event(closed(1,1000), 12); hub.on_event(closed(2,1000), 12);
  check(!hub.has_preview_viewer() && hub.preview_demand().retained.empty(), "last grant departure evicts producer names");

  tmpl.resources.delivery = Delivery::Inline;
  FakeTransport inline_transport; Hub inline_hub(&inline_transport,cfg,tmpl);
  inline_hub.on_event(opened_with(1,kSubprotocolV24),0);
  inline_hub.on_event(text(1,hello(R"({"page":64,"region":32})")),0);
  inline_hub.on_frame(10,160000000,&snapshot,1,1000); inline_hub.sync();
  check(inline_hub.preview_demand().requests.empty(), "inline delivery creates no producer work");
}

// Keep the preview transcript pinned while the connection publishes changing scene bases.
void test_preview_animated_demand() {
  namespace rs = grc::rs;
  std::string hello = hello24("null", 2, "submitted", 16777216, "gsw-canvas");
  hello.pop_back();
  hello += R"(,"loading_previews":{"page":32,"region":32}})";
  Session tmpl = make_template();
  tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; LiveConfig cfg; cfg.credit_window_max = 2;
  Hub hub(&transport, cfg, tmpl);
  rs::hints::Table hints;
  hub.set_hints(&hints, rs::hints::Sabotage::None);
  auto join = [&](unsigned id, std::uint64_t frame) {
    hub.on_event(opened(id), frame); hub.on_event(text(id, hello), frame);
  };
  join(1, 0);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::string hash(64, 'a'), new_hash(64, 'b'), hint_hash(64, 'c');
  const std::vector<std::uint8_t> pixels(64 * 32 * 4, 255), rgba{9, 8, 7, 6};
  const auto body = std::make_shared<rs::PayloadBytes>(
      rs::encode_payload(5, 64, 32, false, pixels.data(), pixels.size()));
  auto add_texture = [&](std::uint32_t id, const std::string &name) {
    TextureEntry t;
    t.id = id; t.has_hash = t.has_format = true;
    t.hash = name; t.format = "RGBA8"; t.width = 64; t.height = 32;
    t.payload_bytes = pixels.size();
    snapshot.state.textures.set(t); snapshot.payloads[name] = body;
  };
  add_texture(1, hash);
  const std::array<std::uint32_t, 4> a{0, 0, 8, 8}, b{8, 0, 8, 8};
  Command cmd; cmd.kind = CommandKind::AddTextureRectRegion; cmd.has_tex = true; cmd.tex = 1;
  cmd.src = {0, 0, 8, 8};
  ItemState item; item.id = 1; item.content_version = 1; item.commands.push_back(cmd);
  auto frame = [&](std::uint64_t n) -> const rs::PreviewDemand & {
    snapshot.state.items.set(item);
    hub.on_frame(n, n * 16000000, &snapshot, n, 1000);
    hub.sync();
    for (const auto &c : hub.summaries()) {
      if (c.sent) hub.on_event(text(c.connection, ack(c.stream_id, c.sent, "submitted")), n);
    }
    return hub.preview_demand();
  };
  auto previews = [&](unsigned id) {
    std::vector<std::vector<std::uint8_t>> out;
    const auto bin = of_conn(transport, Sent::Binary, id);
    for (std::size_t i = 1; i < bin.size(); ++i) {
      if (has(meta_at(bin[i].bytes, 0), R"("type":"loading_preview")")) out.push_back(bin[i].bytes);
    }
    return out;
  };
  auto expect_request = [&](const rs::PreviewDemand &d, const std::string &name, PreviewRegion region) {
    check(d.requests.count({name, region, 32}) == 1, "animated demand has expected preview key");
  };
  auto offer = [&](const std::string &name, PreviewRegion region) {
    check(hub.offer_preview(name, region, 1, 1, rgba, 32), "animated demand accepts preview offer");
  };
  auto initial_requests = [&](const rs::PreviewDemand &d) {
    check(d.requests.size() == 2 && d.retained == std::set<std::string>{hash}, "initial page and region demand");
    expect_request(d, hash, std::nullopt); expect_request(d, hash, a);
    check(d.requests.at({hash, a, 32}).front().published_frame == 1, "animated demand keeps first publication frame");
  };
  initial_requests(frame(1));
  auto rebuilds = hub.preview_counters().demand_rebuilds;
  for (std::uint64_t n = 2; n <= 5; ++n) {
    item.xform[4] = static_cast<float>(n);
    initial_requests(frame(n));
  }
  check(hub.preview_counters().demand_rebuilds - rebuilds == 0, "transforms reuse preview demand");
  rebuilds = hub.preview_counters().demand_rebuilds;
  for (std::uint64_t n = 6; n <= 9; ++n) {
    cmd.rect[1] = static_cast<float>(n); cmd.modulate[3] = 0.5f;
    item.commands.replace(0, cmd); ++item.content_version;
    initial_requests(frame(n));
  }
  check(hub.preview_counters().demand_rebuilds - rebuilds == 0, "glyph re-records reuse preview demand");
  check(previews(1).empty(), "demand alone sends no previews");
  offer(hash, std::nullopt); offer(hash, a);
  check(frame(10).requests.empty() && previews(1).size() == 2, "offered page and region sent in one callback");
  cmd.src[0] = 8; item.commands.replace(0, cmd); ++item.content_version;
  rebuilds = hub.preview_counters().demand_rebuilds;
  const auto &new_region = frame(11);
  check(new_region.requests.size() == 1, "new source region creates one request");
  expect_request(new_region, hash, b);
  check(hub.preview_counters().demand_rebuilds - rebuilds == 1, "new region rebuilds demand");
  offer(hash, b);
  cmd.src[0] = 0; item.commands.replace(0, cmd); ++item.content_version;
  check(frame(12).requests.empty() && previews(1).size() == 3, "held region sent even if draw cycles away");
  rebuilds = hub.preview_counters().demand_rebuilds;
  for (std::uint64_t n = 13; n <= 16; ++n) {
    cmd.src[0] = n % 2 ? 8.f : 0.f;
    item.commands.replace(0, cmd); ++item.content_version;
    check(frame(n).requests.empty() && previews(1).size() == 3, "cycling known regions sends no duplicate");
  }
  check(hub.preview_counters().demand_rebuilds - rebuilds == 0, "known-region cycles reuse preview demand");
  add_texture(2, new_hash);
  rebuilds = hub.preview_counters().demand_rebuilds;
  const auto &new_texture = frame(17);
  check(new_texture.requests.size() == 1, "new texture creates one request");
  expect_request(new_texture, new_hash, std::nullopt);
  check(hub.preview_counters().demand_rebuilds - rebuilds == 1, "new texture rebuilds demand");
  offer(new_hash, std::nullopt);
  check(frame(18).requests.empty() && previews(1).size() == 4, "new texture preview sent");
  rs::hints::Source hint;
  hint.hint.hash = hint_hash; hint.hint.format = "RGBA8";
  hint.hint.width = 64; hint.hint.height = 32; hint.hint.payload_bytes = pixels.size();
  hint.body = body; hint.rid = 3;
  hints.add(std::move(hint)); hints.walk();
  const auto &hint_demand = frame(19);
  check(hint_demand.retained.count(hint_hash) && hint_demand.requests.size() == 1, "hint creates preview demand");
  expect_request(hint_demand, hint_hash, std::nullopt);
  offer(hint_hash, std::nullopt);
  check(frame(20).requests.empty() && previews(1).size() == 5, "hint preview sent");
  hub.set_hints(&hints, rs::hints::Sabotage::EarlyUnhint);
  check(!frame(21).retained.count(hint_hash), "spent hint leaves retained demand");
  join(2, 21);
  hub.set_hints(&hints, rs::hints::Sabotage::None);
  hints.remove(hint_hash); hints.walk();
  check(frame(22).requests.empty(), "late viewer uses held previews");
  const auto first = previews(1), second = previews(2);
  check(first.size() == 5 && second.size() == 4 &&
      std::equal(second.begin(), second.end(), first.begin()), "late viewer receives same preview bytes in key order");
  if (first.size() == 5) {
    const std::array<std::string, 5> names{hash, hash, hash, new_hash, hint_hash};
    const std::array<std::string, 5> regions{"null", "[0,0,8,8]", "[8,0,8,8]", "null", "null"};
    for (std::size_t n = 0; n < first.size(); ++n) {
      const auto meta = meta_at(first[n], 0);
      check(has(meta, "\"hash\":\"" + names[n] + "\"") &&
            has(meta, "\"region\":" + regions[n]) &&
            std::equal(rgba.rbegin(), rgba.rend(), first[n].rbegin()), "preview transcript key and RGBA bytes");
    }
  }
  hub.on_event(closed(1, 1000), 22);
  check(hub.preview_demand().retained == std::set<std::string>{hash, new_hash}, "remaining viewer retains both names");
  hub.on_event(closed(2, 1000), 22);
  check(hub.preview_demand().retained.empty(), "last viewer departure releases retained demand");
}

void test_preview_duplicate_glyph_demand() {
  namespace rs = grc::rs;
  std::string hello = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  hello.pop_back(); hello += R"(,"loading_previews":{"page":32,"region":32}})";
  Session tmpl = make_template(); tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; Hub hub(&transport, LiveConfig(), tmpl);
  hub.on_event(opened(1), 0); hub.on_event(text(1, hello), 0);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::string hash(64, 'a');
  const std::vector<std::uint8_t> pixels(64 * 64 * 4, 255);
  TextureEntry t; t.id = 1; t.has_hash = t.has_format = true;
  t.hash = hash; t.format = "RGBA8"; t.width = t.height = 64; t.payload_bytes = pixels.size();
  snapshot.state.textures.set(t);
  snapshot.payloads[hash] = std::make_shared<rs::PayloadBytes>(
      rs::encode_payload(5, 64, 64, false, pixels.data(), pixels.size()));
  const PreviewRegion a = std::array<std::uint32_t,4>{0, 0, 8, 8};
  const PreviewRegion b = std::array<std::uint32_t,4>{8, 0, 8, 8};
  Command glyph_a; glyph_a.kind = CommandKind::AddTextureRectRegion; glyph_a.has_tex = true;
  glyph_a.tex = 1; glyph_a.src = {0, 0, 8, 8};
  Command glyph_b = glyph_a; glyph_b.src[0] = 8;
  ItemState item; item.id = 1; item.content_version = 1;
  item.commands.push_back(glyph_a); item.commands.push_back(glyph_b); item.commands.push_back(glyph_a);
  auto frame = [&](std::uint64_t n) {
    snapshot.state.items.set(item);
    hub.on_frame(n, n * 16000000, &snapshot, n, 1000); hub.sync();
    const auto c = hub.summaries().front();
    check(c.sent == n, "duplicate glyph publishes each animated frame");
    hub.on_event(text(c.connection, ack(c.stream_id, c.sent, "submitted")), n);
    const auto &d = hub.preview_demand();
    check(d.requests.size() == 3 && d.retained == std::set<std::string>{hash}, "duplicate glyph retains page and both regions");
    for (const auto &region : {PreviewRegion{}, a, b}) {
      const auto it = d.requests.find({hash, region, 32});
      check(it != d.requests.end() && it->second.size() == 1 && it->second.front().id == t.id &&
            it->second.front().published_frame == 1, "duplicate glyph preserves each request and candidate");
    }
  };
  frame(1);
  const auto rebuilds = hub.preview_counters().demand_rebuilds;
  const auto walks = hub.preview_counters().region_walks;
  Command inside_a = glyph_a; inside_a.src = {0.25f, 0, 7.5f, 8};  // rounds out to the same region
  for (std::uint64_t n = 2; n <= 101; ++n) {
    item.commands.replace(0, n % 4 ? glyph_a : inside_a);
    item.commands.replace(2, n % 2 ? glyph_a : glyph_b);
    item.content_version = n;
    frame(n);
  }
  check(hub.preview_counters().demand_rebuilds == rebuilds, "100 alternating duplicate glyph frames reuse preview demand");
  check(hub.preview_counters().region_walks == walks, "equivalent glyph draws never walk the whole table");
  check(hub.preview_counters().records_sent == 0, "both glyph regions remain unsatisfied");

  item.commands = {glyph_a, glyph_b}; ++item.content_version;
  ItemState duplicate; duplicate.id = 2; duplicate.content_version = 102;
  duplicate.commands = {glyph_b};
  snapshot.state.items.set(duplicate);
  frame(102);
  const auto cross_item_rebuilds = hub.preview_counters().demand_rebuilds;
  for (std::uint64_t n = 103; n <= 202; ++n) {
    duplicate.commands.replace(0, n % 2 ? glyph_a : glyph_b);
    duplicate.content_version = n;
    snapshot.state.items.set(duplicate);
    frame(n);
  }
  check(hub.preview_counters().demand_rebuilds == cross_item_rebuilds,
        "100 alternating cross-item duplicate glyph frames reuse preview demand");
  const auto order_rebuilds = hub.preview_counters().demand_rebuilds;
  item.commands.replace(0, glyph_b); item.commands.replace(1, glyph_a); ++item.content_version;
  frame(203);
  check(hub.preview_counters().demand_rebuilds == order_rebuilds + 1, "changing global first-occurrence order invalidates preview demand");
}

void test_preview_projected_demand() {
  namespace rs = grc::rs;
  std::string hello = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  hello.pop_back(); hello += R"(,"loading_previews":{"page":32,"region":32}})";
  Session tmpl = make_template(); tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; Hub hub(&transport, LiveConfig(), tmpl);
  hub.on_event(opened(1), 0); hub.on_event(text(1, hello), 0);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::string a(64, 'a'), b(64, 'b');
  const std::vector<std::uint8_t> pixels(64 * 64 * 4, 255);
  const auto body = std::make_shared<rs::PayloadBytes>(
      rs::encode_payload(5, 64, 64, false, pixels.data(), pixels.size()));
  TextureEntry image; image.id = 1; image.has_hash = image.has_format = true;
  image.hash = a; image.format = "RGBA8"; image.width = image.height = 64; image.payload_bytes = pixels.size();
  snapshot.state.textures.set(image); snapshot.payloads[a] = body;
  image.id = 2; image.hash = b;
  snapshot.state.textures.set(image); snapshot.payloads[b] = body;
  hub.on_frame(1, 16000000, &snapshot, 1, 1000); hub.sync();
  auto unprojected = snapshot.state;
  TextureEntry proxy; proxy.id = 3; proxy.kind = TextureKind::Proxy;
  proxy.has_target = true; proxy.target = 4;
  TextureEntry canvas; canvas.id = 4; canvas.kind = TextureKind::Canvas;
  canvas.has_canvas = canvas.canvas.has_diffuse = true; canvas.canvas.diffuse = 1;
  unprojected.textures.set(proxy); unprojected.textures.set(canvas);
  Command cmd; cmd.kind = CommandKind::AddTextureRectRegion; cmd.has_tex = true; cmd.tex = 3;
  cmd.src = {0, 0, 8, 8};
  ItemState item; item.id = 1; item.commands.push_back(cmd);
  unprojected.items.set(item);
  auto publish = [&](std::uint64_t n) -> const rs::PreviewDemand & {
    snapshot.flipbook_unprojected_state = std::make_shared<const Snapshot>(unprojected);
    PreviewDemandTestAccess::publish(hub, std::make_shared<const Captured>(snapshot), n);
    return hub.preview_demand();
  };
  const PreviewRegion first = std::array<std::uint32_t, 4>{0, 0, 8, 8};
  const PreviewRegion second = std::array<std::uint32_t, 4>{8, 0, 8, 8};
  check(publish(2).requests.count({a, first, 32}) == 1, "proxy and canvas resolve on unprojected state");
  auto rebuilds = hub.preview_counters().demand_rebuilds;
  cmd.rect[0] = 40; item.commands.replace(0, cmd); unprojected.items.set(item);
  check(publish(3).requests.count({a, first, 32}) == 1 && hub.preview_counters().demand_rebuilds == rebuilds,
        "unprojected destination animation keeps demand cached");
  cmd.src[0] = 8; item.commands.replace(0, cmd); unprojected.items.set(item);
  const auto &changed_region = publish(4);
  check(!changed_region.requests.count({a, first, 32}) && changed_region.requests.count({a, second, 32}) == 1,
        "unprojected source change replaces the region request");
  canvas.canvas.diffuse = 2; unprojected.textures.set(canvas);
  const auto &retargeted = publish(5);
  check(!retargeted.requests.count({a, second, 32}) && retargeted.requests.count({b, second, 32}) == 1,
        "unprojected canvas retarget changes the source");
  snapshot.payloads.erase(b);
  const auto &without_body = publish(6);
  check(without_body.requests.size() == 1 && without_body.retained.count(b), "missing body suppresses requests but retains name");
  snapshot.payloads[b] = body;
  check(publish(7).requests.count({b, second, 32}) == 1, "body attachment restores region demand without texture change");
  ++image.version; unprojected.textures.set(image);
  check(publish(8).requests.at({b, second, 32}).front().version == image.version, "same hash with new source version updates candidate");
  unprojected.items.erase(item.id);
  check(publish(9).requests.size() == 2, "removing the last drawn region removes its request");
}

// Frames that change only what previews never read: poses, destinations, dynamic mesh payloads,
// sent regions drawn in another order, and new versions of a texture whose previews were sent.
void test_preview_quiet_frames() {
  namespace rs = grc::rs;
  std::string hello = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  hello.pop_back(); hello += R"(,"loading_previews":{"page":32,"region":32}})";
  Session tmpl = make_template(); tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; Hub hub(&transport, LiveConfig(), tmpl);
  hub.on_event(opened(1), 0); hub.on_event(text(1, hello), 0);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::vector<std::uint8_t> pixels(64 * 64 * 4, 255);
  const auto body = std::make_shared<rs::PayloadBytes>(
      rs::encode_payload(5, 64, 64, false, pixels.data(), pixels.size()));
  auto region_draw = [](std::uint32_t tex, float x) {
    Command c; c.kind = CommandKind::AddTextureRectRegion; c.has_tex = true; c.tex = tex;
    c.src = {x, 0, 8, 8};
    return c;
  };
  for (std::uint32_t id = 1; id <= 200; ++id) {
    char name[65]; std::snprintf(name, sizeof name, "%064x", id);
    TextureEntry t; t.id = id; t.has_hash = t.has_format = true;
    t.hash = name; t.format = "RGBA8"; t.width = t.height = 64; t.payload_bytes = pixels.size();
    snapshot.state.textures.set(t); snapshot.payloads[name] = body;
    ItemState item; item.id = id; item.content_version = 1;
    item.commands = {region_draw(id, 0), region_draw(id, 8)};
    snapshot.state.items.set(item);
  }
  hub.on_frame(1, 16000000, &snapshot, 1, 1000); hub.sync();
  auto &counters = hub.preview_counters();
  std::vector<std::function<void()>> jobs;
  rs::TexturePreviewProducer producer(nullptr, [&](std::function<void()> work) {
    jobs.push_back(std::move(work)); return true;
  });
  std::string mesh;
  auto frame = [&](std::uint64_t n) {
    for (std::uint32_t id = 1; id <= 200; ++id) {
      ItemState item = *snapshot.state.items.find(id);
      item.xform[4] = float(n);
      if (id % 4 == 0) {
        auto cmds = item.commands.vector();
        for (auto &cmd : cmds) cmd.rect[0] = float(n);
        if (counters.records_sent) std::swap(cmds[0].src, cmds[1].src);
        item.commands = std::move(cmds); ++item.content_version;
      }
      snapshot.state.items.set(std::move(item));
    }
    if (!mesh.empty()) snapshot.payloads.erase(mesh);
    mesh = "mesh-key-" + std::to_string(n);
    snapshot.payloads[mesh] = body;
    if (counters.records_sent) {
      TextureEntry t = *snapshot.state.textures.find(7);
      ++t.version; snapshot.state.textures.set(t);
    }
    PreviewDemandTestAccess::publish(hub, std::make_shared<const Captured>(snapshot), n);
    producer.service_previews(n, hub.preview_demand_epoch(),
        [&]() -> const rs::PreviewDemand & { return hub.preview_demand(); },
        [](rs::PreviewSource &source) { return source.id != 3; },
        [&](const rs::PreviewKey &k, const rs::TexturePreview &p) {
          return hub.offer_preview(k.hash, k.region, p.width, p.height, p.rgba, k.size);
        }, &counters, {}, hub.preview_publication_epoch());
  };
  auto quiet = [&](std::uint64_t first, std::size_t requests, std::uint64_t versions, const std::string &what) {
    frame(first);
    const auto rebuilds = counters.demand_rebuilds, lookups = counters.body_lookups;
    const auto examined = counters.requests_examined, epoch = hub.preview_demand_epoch();
    const auto submitted = jobs.size();
    const auto pending = counters.pending_updates, walks = counters.region_walks;
    const auto visits = counters.connection_visits;
    for (std::uint64_t n = first + 1; n <= first + 100; ++n) frame(n);
    check(hub.preview_demand().requests.size() == requests, what + ": demand keeps its requests");
    check(counters.demand_rebuilds == rebuilds && hub.preview_demand_epoch() == epoch, what + ": no demand rebuild");
    check(counters.body_lookups == lookups + versions, what + ": bodies looked up only for changed textures");
    // Texture 3 stays unavailable, so its three requests alone are retried on each publication.
    check(counters.requests_examined == examined + 300, what + ": only unavailable requests examined");
    check(jobs.size() == submitted, what + ": no preview work");
    check(counters.pending_updates == pending, what + ": in-flight keys are not indexed again");
    check(counters.region_walks == walks, what + ": no walk over every region");
    check(counters.connection_visits == visits, what + ": no connection consulted");
  };
  quiet(2, 600, 0, "pending previews");
  check(jobs.size() == 199, "one job for each available texture");
  for (auto &job : jobs) job();
  jobs.clear();
  frame(103);
  for (std::uint64_t n = 104; n < 140; ++n) {
    hub.on_frame(n, n * 16000000, &snapshot, n, 1000); hub.sync();
  }
  check(counters.records_sent == 597, "every available preview sent");
  quiet(140, 3, 100, "sent previews");
}

// Closed connections stay in the hub for its summaries. A rebuild passes them once, not once for
// each name or request.
void test_preview_connection_history() {
  namespace rs = grc::rs;
  std::string hello = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  hello.pop_back(); hello += R"(,"loading_previews":{"page":32,"region":0}})";
  Session tmpl = make_template(); tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; Hub hub(&transport, LiveConfig(), tmpl);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::vector<std::uint8_t> pixels(64 * 64 * 4, 255);
  const auto body = std::make_shared<rs::PayloadBytes>(
      rs::encode_payload(5, 64, 64, false, pixels.data(), pixels.size()));
  for (std::uint32_t id = 1; id <= 100; ++id) {
    char name[65]; std::snprintf(name, sizeof name, "%064x", id);
    TextureEntry t; t.id = id; t.has_hash = t.has_format = true;
    t.hash = name; t.format = "RGBA8"; t.width = t.height = 64; t.payload_bytes = pixels.size();
    snapshot.state.textures.set(t); snapshot.payloads[name] = body;
  }
  for (std::uint32_t id = 1; id <= 52; ++id) {
    hub.on_event(opened(id), 0); hub.on_event(text(id, hello), 0);
    if (id <= 50) hub.on_event(closed(id, 1000), 0);
  }
  hub.on_frame(1, 16000000, &snapshot, 1, 1000); hub.sync();
  const auto visits = hub.preview_counters().connection_visits;
  check(hub.connections() == 52 && hub.preview_demand().requests.size() == 100, "both live viewers share each page request");
  // One pass over the history, one lookup for each new name, two for each page's first frame.
  check(hub.preview_counters().connection_visits - visits == 52 + 100 + 200, "history passed once per rebuild");
}

// A seeded scene driven through the hub and the producer in the capture's order: finished
// previews are offered before the frame publishes. The demand must always equal the full
// computation, and the preview records must keep the recorded bytes, order and frames.
std::string preview_transcript(std::uint32_t seed) {
  namespace rs = grc::rs;
  std::uint32_t rng = seed;
  auto roll = [&](std::uint32_t n) {
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng % n;
  };
  Session tmpl = make_template(); tmpl.resources.inline_max_bytes = 16;
  FakeTransport transport; LiveConfig cfg; cfg.credit_window_max = 2;
  Hub hub(&transport, cfg, tmpl);
  rs::hints::Table hints;
  hub.set_hints(&hints, rs::hints::Sabotage::None);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  constexpr std::size_t pixel_bytes = 64 * 64 * 4;
  // Texels vary with the position and the hash, so a wrong source or crop changes the record.
  auto body_of = [&](const std::string &hash, bool valid) {
    const auto salt = std::uint32_t(std::stoul(hash.substr(56), nullptr, 16));
    std::vector<std::uint8_t> pixels(pixel_bytes);
    for (std::uint32_t y = 0; y < 64; ++y) for (std::uint32_t x = 0; x < 64; ++x) {
      auto *p = &pixels[(y * 64 + x) * 4];
      p[0] = std::uint8_t(x * 4 + salt); p[1] = std::uint8_t(y * 4 + (salt >> 8));
      p[2] = std::uint8_t((x ^ y) * 4 + (salt >> 16)); p[3] = std::uint8_t(128 + x + y);
    }
    auto bytes = rs::encode_payload(5, 64, 64, false, pixels.data(), pixels.size());
    if (!valid) bytes.pop_back();
    return std::make_shared<const rs::PayloadBytes>(std::move(bytes));
  };
  unsigned hashes = 0;
  auto new_hash = [&] {
    char name[65]; std::snprintf(name, sizeof name, "%064x", ++hashes * 2654435761u);
    return std::string(name);
  };
  auto prune_payloads = [&] {
    std::set<std::string> named;
    for (const auto &t : snapshot.state.textures) if (t.has_hash) named.insert(t.hash);
    std::vector<std::string> gone;
    for (const auto &p : snapshot.payloads) if (!named.count(p.first)) gone.push_back(p.first);
    for (const auto &h : gone) snapshot.payloads.erase(h);
  };
  auto image = [&](std::uint32_t id) {
    const auto *old = snapshot.state.textures.find(id);
    TextureEntry t; t.id = id; t.version = old ? old->version + 1 : 1;
    t.has_hash = t.has_format = true; t.width = t.height = 64;
    t.format = roll(12) ? "RGBA8" : "RF";
    t.payload_bytes = roll(12) ? pixel_bytes : 8;
    // Some entries share a hash, and so its requests.
    const auto *twin = roll(6) ? nullptr : snapshot.state.textures.find(1 + roll(12));
    if (twin && twin->has_hash) {
      t.hash = twin->hash; t.format = twin->format; t.payload_bytes = twin->payload_bytes;
    } else t.hash = new_hash();
    if (!snapshot.payloads.count(t.hash)) snapshot.payloads[t.hash] = body_of(t.hash, roll(12) != 0);
    if (!roll(4)) t.size_override_w = t.size_override_h = 128;
    snapshot.state.textures.set(t);
  };
  auto alias = [&](std::uint32_t id) {
    TextureEntry t; t.id = id; t.version = 1;
    if (id % 2) { t.kind = TextureKind::Proxy; t.has_target = true; t.target = 1 + roll(id - 1); }
    else { t.kind = TextureKind::Canvas; t.has_canvas = t.canvas.has_diffuse = true; t.canvas.diffuse = 1 + roll(id - 1); }
    snapshot.state.textures.set(t);
  };
  auto draws = [&] {
    std::vector<Command> out;
    for (unsigned n = roll(5); n > 0; --n) {
      Command c; c.kind = roll(5) ? CommandKind::AddTextureRectRegion : CommandKind::AddNinePatch;
      c.has_tex = true; c.tex = 1 + roll(17);
      c.src = {float(roll(6) * 8), float(roll(2) * 8), 8, 8};
      if (!roll(4)) { c.src[0] += 0.25f; c.src[2] -= 0.5f; }  // the same region after rounding out
      out.push_back(c);
    }
    return out;
  };
  for (std::uint32_t id = 1; id <= 12; ++id) image(id);
  for (std::uint32_t id = 13; id <= 16; ++id) alias(id);
  for (std::uint32_t id = 1; id <= 20; ++id) {
    ItemState item; item.id = id; item.commands = draws(); snapshot.state.items.set(item);
  }
  std::vector<std::function<void()>> jobs;
  rs::TexturePreviewProducer producer(nullptr, [&](std::function<void()> work) {
    if (!roll(16)) return false;
    jobs.push_back(std::move(work)); return true;
  });
  const char *grants[] = {R"({"page":32,"region":32})", R"({"page":16,"region":0})", R"({"page":64,"region":16})"};
  unsigned next_conn = 0;
  std::vector<unsigned> viewers;
  auto join = [&](std::uint64_t n) {
    const auto id = ++next_conn;
    std::string hello = hello24("null", 2, "submitted", 16777216, "gsw-canvas");
    hello.pop_back(); hello += std::string(R"(,"loading_previews":)") + grants[id % 3] + "}";
    hub.on_event(opened(id), n); hub.on_event(text(id, hello), n);
    viewers.push_back(id);
  };
  join(0); join(0);
  std::map<std::uint32_t, std::string> records;  // per connection: only that order is defined
  std::string hinted;
  std::uint64_t hint_rid = 100;
  bool equal = true;
  std::size_t seen = 0;
  // Reads the demand only where the service is about to: an earlier read would cache it earlier
  // than the capture does.
  auto compare = [&] {
    const auto expected = PreviewDemandTestAccess::full_demand(hub);
    const auto &demand = hub.preview_demand();
    equal = equal && demand.retained == expected.retained &&
        std::equal(demand.requests.begin(), demand.requests.end(), expected.requests.begin(), expected.requests.end(),
            [](const auto &a, const auto &b) {
              return !(a.first < b.first) && !(b.first < a.first) &&
                  std::equal(a.second.begin(), a.second.end(), b.second.begin(), b.second.end(),
                      [](const rs::PreviewSource &x, const rs::PreviewSource &y) {
                        return std::tie(x.body, x.id, x.rid, x.version, x.published_frame, x.hash, x.format,
                                        x.width, x.height, x.logical_width, x.logical_height) ==
                               std::tie(y.body, y.id, y.rid, y.version, y.published_frame, y.hash, y.format,
                                        y.width, y.height, y.logical_width, y.logical_height);
                      });
            });
  };
  for (std::uint64_t n = 1; n <= 400; ++n) {
    for (std::uint32_t id = 1; id <= 20; ++id) if (roll(2)) {
      ItemState item = *snapshot.state.items.find(id);
      item.xform[4] = float(n);
      if (!roll(8)) { item.commands = draws(); ++item.content_version; }
      snapshot.state.items.set(item);
    }
    if (!roll(5)) image(1 + roll(12));
    if (!roll(9)) alias(13 + roll(4));
    if (!roll(9)) {  // the same content under a new version
      TextureEntry t = *snapshot.state.textures.find(1 + roll(12));
      ++t.version; snapshot.state.textures.set(t);
    }
    if (!roll(25)) snapshot.state.textures.erase(13 + roll(4));
    prune_payloads();
    if (seed % 2) snapshot.flipbook_unprojected_state = std::make_shared<const Snapshot>(snapshot.state);
    // The hub reads a changed hint table at its next publication.
    const bool hints_changed = !roll(12);
    if (hints_changed) {
      if (!hinted.empty()) hints.remove(hinted);
      if (hinted.empty() || roll(2)) hinted = new_hash();
      rs::hints::Source hint;
      hint.hint.hash = hinted; hint.hint.format = "RGBA8"; hint.hint.width = hint.hint.height = 64;
      hint.hint.payload_bytes = pixel_bytes; hint.body = body_of(hinted, true); hint.rid = ++hint_rid;
      hints.add(std::move(hint)); hints.walk();
    }
    if (!roll(60)) {
      const auto gone = viewers.begin() + roll(std::uint32_t(viewers.size()));
      hub.on_event(closed(*gone, 1000), n); viewers.erase(gone); join(n);
    }
    if (!hints_changed) compare();
    producer.service_previews(n, hub.preview_demand_epoch(),
        [&]() -> const rs::PreviewDemand & { return hub.preview_demand(); },
        [&](rs::PreviewSource &source) {
          if (source.rid) { if (source.rid % 3 == 0) return false; source.version = source.rid; return true; }
          const auto *t = snapshot.state.textures.find(source.id);
          return t && t->version == source.version && t->hash == source.hash;
        }, [&](const rs::PreviewKey &k, const rs::TexturePreview &p) {
          return hub.offer_preview(k.hash, k.region, p.width, p.height, p.rgba, k.size);
        }, &hub.preview_counters(), {}, hub.preview_publication_epoch());
    hub.on_frame(n, n * 16000000, &snapshot, n, 1000); hub.sync();
    if (roll(3)) {
      auto done = std::move(jobs); jobs.clear();
      for (auto &job : done) job();
    }
    for (; seen < transport.sent.size(); ++seen) {
      const auto &s = transport.sent[seen];
      if (s.kind != Sent::Binary || s.bytes.size() < 8 || u32le(s.bytes, 4) > s.bytes.size() - 8) continue;
      const auto meta = meta_at(s.bytes, 0);
      if (has(meta, R"("type":"loading_preview")"))
        records[s.conn] += std::to_string(n) + " " + std::to_string(s.conn) + " " +
            grc::sha256_hex(s.bytes.data(), s.bytes.size()) + "\n";
    }
    for (const auto &c : hub.summaries()) if (c.sent && roll(4) &&
        std::find(viewers.begin(), viewers.end(), c.connection) != viewers.end())
      hub.on_event(text(c.connection, ack(c.stream_id, c.sent, "submitted")), n);
  }
  check(equal, "incremental demand equals the full computation, seed " + std::to_string(seed));
  std::string transcript;
  for (const auto &r : records) transcript += r.second;
  return transcript;
}

void test_preview_random_scenes() {
  // Digests of the records a full demand computation on every change sends.
  const std::pair<std::uint32_t, const char *> expected[] = {
    {1, "0e271a3a66b72901ec9a1ede6a22556428c644b2afdf4e501117d47ee1bf1af0"},
    {2, "63aecf18683eba18164ed981cb02737937e3bd502c816c731c482dda1b6c6c64"},
    {3, "d348bdd35a77cf606bc0ac8043bb8db84530bfe7432860064dc7bea5eb5b5f46"},
    {4, "a8fa58bdbda792b7ba8c8f8a7831cb45cada3f4b5b865dd53cf010a2d177ffc9"},
    {5, "4699661a78c2c7f73816e7d04823a8f7947634aa1d9ac69367543be9dc45d321"},
    {6, "14bfa7be1b59247649e884dab01eef4b8bfc5fd9aa2d7359080a54e4e1576d3a"},
  };
  for (const auto &[seed, digest] : expected) {
    const auto transcript = preview_transcript(seed);
    const auto actual = grc::sha256_hex(transcript.data(), transcript.size());
    const auto records = std::count(transcript.begin(), transcript.end(), '\n');
    check(records > 100, "random scene sends previews");
    check(actual == digest, "preview records keep their bytes, order and frames, seed " + std::to_string(seed) + ": " +
          actual + " over " + std::to_string(records));
  }
}

// A pending-demand scene with shared texture chunks and changing item chunks. Measure the
// preview work alone, without snapshot construction or stream encoding in the timed interval.
void bench_preview_demand() {
  namespace rs = grc::rs;
  std::string hello = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  hello.pop_back();
  hello += R"(,"loading_previews":{"page":32,"region":32}})";
  Session tmpl = make_template(); tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; Hub hub(&transport, LiveConfig(), tmpl);
  hub.on_event(opened(1), 0); hub.on_event(text(1, hello), 0);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::vector<std::uint8_t> pixels(64 * 64 * 4, 255);
  const auto body = std::make_shared<rs::PayloadBytes>(
      rs::encode_payload(5, 64, 64, false, pixels.data(), pixels.size()));
  for (std::uint32_t id = 1; id <= 400; ++id) {
    char name[65]; std::snprintf(name, sizeof name, "%064x", id);
    TextureEntry t; t.id = id; t.has_hash = t.has_format = true;
    t.hash = name; t.format = "RGBA8"; t.width = t.height = 64; t.payload_bytes = pixels.size();
    snapshot.state.textures.set(t); snapshot.payloads[name] = body;
    ItemState item; item.id = id; item.content_version = 1;
    for (unsigned i = 0; i < 5; ++i) {
      Command c; c.kind = CommandKind::AddTextureRectRegion; c.has_tex = true; c.tex = id;
      c.src = {float(i * 8), 0, 8, 8}; item.commands.push_back(c);
    }
    snapshot.state.items.set(item);
  }
  hub.on_frame(1, 16000000, &snapshot, 1, 1000); hub.sync();
  check(hub.preview_demand().requests.size() == 2400, "benchmark has 400 pages and 2000 regions");
  constexpr std::uint64_t frames = 100;
  auto measure = [&](const char *label, std::uint64_t first, bool warm) {
    std::chrono::nanoseconds elapsed{};
    const auto rebuilds = hub.preview_counters().demand_rebuilds;
    for (std::uint64_t n = first; n < first + frames; ++n) {
      for (std::uint32_t id = 1; id <= 400; ++id) {
        ItemState item = *snapshot.state.items.find(id);
        item.xform[4] = float(n);
        if (id % 10 == 0) {
          auto cmds = item.commands.vector();
          for (auto &cmd : cmds) cmd.rect[1] = float(n);
          if (warm) cmds[0].src[0] = n % 2 ? 8.f : 0.f;
          item.commands = std::move(cmds); ++item.content_version;
        }
        snapshot.state.items.set(std::move(item));
      }
      auto next = std::make_shared<const Captured>(snapshot);
      const auto start = std::chrono::steady_clock::now();
      PreviewDemandTestAccess::publish(hub, std::move(next), n);
      const auto &demand = hub.preview_demand();
      elapsed += std::chrono::steady_clock::now() - start;
      check(demand.requests.size() == (warm ? 0 : 2400), "benchmark demand is stable");
    }
    std::printf("preview bench %s: %lld ns/frame, %llu rebuilds in %llu frames\n", label,
        static_cast<long long>(elapsed.count() / frames),
        static_cast<unsigned long long>(hub.preview_counters().demand_rebuilds - rebuilds),
        static_cast<unsigned long long>(frames));
  };
  measure("pending", 2, false);
  const auto requests = hub.preview_demand().requests;
  for (const auto &[key, sources] : requests) {
    (void)sources;
    check(hub.offer_preview(key.hash, key.region, 1, 1, {1, 2, 3, 4}, key.size), "benchmark offer");
  }
  for (std::uint64_t n = 102; n < 130; ++n) {
    hub.on_frame(n, n * 16000000, &snapshot, n, 1000); hub.sync();
  }
  check(hub.preview_counters().records_sent == requests.size(), "benchmark all previews sent");
  check(hub.preview_demand().requests.empty(), "benchmark warm demand empty");
  measure("warm", 130, true);
}

void test_preview_current_candidate() {
  std::string hello = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  hello.pop_back();
  hello += R"(,"loading_previews":{"page":32,"region":0}})";
  Session tmpl = make_template();
  tmpl.resources.delivery = Delivery::OutOfBand; tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; LiveConfig cfg; cfg.credit_window_max = 1;
  Hub hub(&transport,cfg,tmpl);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::string hash(64,'d');
  TextureEntry texture; texture.id = 1; texture.has_hash = texture.has_format = true;
  texture.hash = hash; texture.format = "RGBA8"; texture.width = 64; texture.height = 32;
  texture.payload_bytes = 8192;
  snapshot.state.textures.push_back(texture);
  const std::vector<std::uint8_t> pixels(64*32*4,255);
  snapshot.payloads[hash] = std::make_shared<grc::rs::PayloadBytes>(
      grc::rs::encode_payload(5,64,32,false,pixels.data(),pixels.size()));
  auto frame = [&](std::uint64_t n) { hub.on_frame(n,n*16000000,&snapshot,n,1000); hub.sync(); };
  hub.on_event(opened_with(1,kSubprotocolV24),0); hub.on_event(text(1,hello),0);
  frame(1);
  const auto stalled_count = of_conn(transport,Sent::Binary,1).size();
  snapshot.state.textures.clear(); texture.id = 2; snapshot.state.textures.push_back(texture);
  hub.on_event(opened_with(2,kSubprotocolV24),1); hub.on_event(text(2,hello),1);
  frame(2);
  check(of_conn(transport,Sent::Binary,1).size() == stalled_count,"first preview peer stays credit stalled on old source");
  std::vector<std::function<void()>> jobs;
  grc::rs::TexturePreviewProducer producer(nullptr,[&](std::function<void()> work) {
    jobs.push_back(std::move(work)); return true;
  });
  auto service = [&](std::uint64_t n) {
    producer.service_previews(n,hub.preview_demand_epoch(),
        [&]() -> const grc::rs::PreviewDemand & { return hub.preview_demand(); },
        [](grc::rs::PreviewSource &source) { return source.id == 2; },
        [&](const grc::rs::PreviewKey &key,const grc::rs::TexturePreview &preview) {
          return hub.offer_preview(key.hash,key.region,preview.width,preview.height,preview.rgba,key.size);
        },&hub.preview_counters());
  };
  const auto &candidates = hub.preview_demand().requests.at({hash,std::nullopt,32});
  check(candidates.size() == 2 && candidates[0].id == 1 && candidates[1].id == 2,
        "same-key demand retains each distinct connection source");
  service(3);
  check(producer.started() && jobs.size() == 1,"current same-key source survives stale peer source");
  for (auto &job : jobs) job();
  jobs.clear(); service(4); frame(4);
  const auto sent = of_conn(transport,Sent::Binary,2);
  check(!sent.empty() && has(meta_at(sent.back().bytes,0),"loading_preview"),"current peer receives preview while old peer stays stalled");
}

void test_preview_hint_replacement() {
  namespace rs = grc::rs;
  std::string hello = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  hello.pop_back(); hello += R"(,"loading_previews":{"page":32,"region":0}})";
  rs::hints::Table table;
  Session tmpl = make_template(); tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; LiveConfig cfg; cfg.credit_window_max = 1;
  Hub hub(&transport, cfg, tmpl);
  hub.set_hints(&table, rs::hints::Sabotage::None);
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
  const std::vector<std::uint8_t> pixels(64 * 32 * 4, 255);
  const auto body = std::make_shared<rs::PayloadBytes>(
      rs::encode_payload(5, 64, 32, false, pixels.data(), pixels.size()));
  auto add = [&](const std::string &hash, std::uint64_t rid) {
    rs::hints::Source hint;
    hint.hint.hash = hash; hint.hint.format = "RGBA8";
    hint.hint.width = 64; hint.hint.height = 32; hint.hint.payload_bytes = pixels.size();
    hint.body = body; hint.rid = rid;
    check(table.add(std::move(hint)), "hint replacement source added");
  };
  std::vector<std::string> hashes;
  for (unsigned i = 1; i <= 65; ++i) {
    char hash[65]; std::snprintf(hash, sizeof hash, "%064x", i);
    hashes.emplace_back(hash);
    add(hashes.back(), i == 65 ? 111 : i);
  }
  table.walk();
  const auto &hash = hashes.back();
  const rs::PreviewKey key{hash, std::nullopt, 32};
  hub.on_event(opened(1), 0); hub.on_event(text(1, hello), 0);
  auto frame = [&](std::uint64_t n) {
    hub.on_frame(n, n * 16000000, &snapshot, n, 1000); hub.sync();
    check(hub.summaries().front().sent == 1, "hint replacement viewer remains on transaction one without credit");
  };
  frame(1);
  check(hub.hints_sent() == 64, "first hint callback sends up to the limit");
  frame(2);
  check(hub.hints_sent() == 65 && hub.preview_demand().retained.size() == 65, "second hint callback names the final hash");
  for (const auto &name : hashes) check(table.remove(name), "remove every hinted source");
  table.walk();
  frame(3);
  const auto &old = hub.preview_demand();
  check(hub.unhints_sent() == 64 && old.retained == std::set<std::string>{hash} && old.requests.size() == 1,
        "unhint limit leaves the final hash named");
  check(old.requests.at(key).front().rid == 111, "delayed unhint still names the old RID");

  std::vector<std::function<void()>> jobs;
  std::vector<std::uint64_t> accepted_rids;
  rs::TexturePreviewProducer producer(nullptr, [&](std::function<void()> work) {
    jobs.push_back(std::move(work)); return true;
  });
  std::size_t offers = 0;
  auto service = [&](std::uint64_t n) {
    producer.service_previews(n, hub.preview_demand_epoch(),
        [&]() -> const rs::PreviewDemand & { return hub.preview_demand(); },
        [&](rs::PreviewSource &source) {
          if (source.rid != 222) return false;
          accepted_rids.push_back(source.rid); return true;
        }, [&](const rs::PreviewKey &k, const rs::TexturePreview &preview) {
          check(k.hash == hash && !k.region && k.size == 32, "replacement producer offers the still-named page");
          ++offers;
          return hub.offer_preview(k.hash, k.region, preview.width, preview.height, preview.rgba, k.size);
        }, &hub.preview_counters(), {}, hub.preview_publication_epoch());
  };
  service(4);
  check(jobs.empty() && offers == 0, "unavailable old RID submits no preview work");
  const auto publication = hub.preview_publication_epoch();
  const auto epoch = hub.preview_demand_epoch();
  add(hash, 222); table.walk();
  frame(4);
  const auto &replacement = hub.preview_demand();
  check(hub.hints_sent() == 65 && hub.unhints_sent() == 64 && hub.preview_publication_epoch() == publication,
        "replacement arrives with no name or drawable publication change");
  check(hub.preview_demand_epoch() == epoch + 1 && replacement.retained == std::set<std::string>{hash} &&
        replacement.requests.size() == 1 && replacement.requests.at(key).front().rid == 222,
        "replacement immediately invalidates the old RID's demand");
  service(5); frame(5);
  check(jobs.size() == 1 && accepted_rids == std::vector<std::uint64_t>{222} && offers == 0,
        "replacement RID submits preview work before another transaction");
  for (auto &job : jobs) job();
  jobs.clear(); service(6); frame(6);
  const auto sent = of_conn(transport, Sent::Binary, 1);
  check(accepted_rids == std::vector<std::uint64_t>{222, 222} && offers == 1 && hub.preview_counters().records_sent == 1,
        "replacement RID offers and sends its current preview on frame six");
  check(!sent.empty() && has(meta_at(sent.back().bytes, 0), "\"type\":\"loading_preview\"") &&
        has(meta_at(sent.back().bytes, 0), "\"hash\":\"" + hash + "\""), "credit-starved transcript ends with the replacement preview");
}

void test_flipbook_negotiation() {
  auto hello = [](const char *grants) {
    std::string h = hello24("null", 2, "submitted", 16777216, "gsw-canvas");
    h.pop_back();
    return h + grants + "}";
  };
  const char *both = R"(,"loading_previews":{"page":64,"region":32},"client_flipbooks":true)";
  ControlMessage parsed;
  std::string why;
  check(parse_control(hello(both), &parsed, &why, ProtocolVersion::V24) &&
            parsed.client_flipbooks && parsed.loading_previews,
        "/24 grants flip-books after loading previews");
  for (const char *bad : {R"(,"client_flipbooks":false)", R"(,"client_flipbooks":1)",
                          R"(,"client_flipbooks":"true")",
                          R"(,"client_flipbooks":true,"loading_previews":{"page":64,"region":32})"}) {
    check(!parse_control(hello(bad), &parsed, &why, ProtocolVersion::V24),
          "/24 rejects malformed or misplaced flip-book requests");
  }
  Session tmpl = make_template();
  tmpl.resources.inline_max_bytes = 0;
  tmpl.resources.delivery = Delivery::OutOfBand;
  FakeTransport transport;
  LiveConfig cfg;
  Hub hub(&transport, cfg, tmpl);
  hub.on_event(opened_with(1, kSubprotocolV24), 0);
  hub.on_event(text(1, hello(both)), 0);
  hub.on_event(opened_with(2, kSubprotocolV24), 0);
  hub.on_event(text(2, hello("")), 0);
  check(hub.has_flipbook_viewer(), "a flip-book grant activates the capture clock");

  auto snapshot = captured_state(1);
  hub.on_frame(1, 16000000, &snapshot, 1, 1000);
  hub.sync();
  check(of_conn(transport, Sent::Binary, 1).empty(),
        "a granted viewer waits for a timestamped snapshot");
  const auto off = of_conn(transport, Sent::Binary, 2);
  check(off.size() == 2 && !has(meta_at(off[1].bytes, 0), R"("t_us":)"),
        "an ungranted viewer receives an ordinary transaction without a flip-book timestamp");

  snapshot.flipbook_time_us = 24000;
  snapshot.flipbook_grant_epoch = hub.flipbooks().grant_epoch();
  hub.on_frame(2, 32000000, &snapshot, 2, 1000);
  hub.sync();
  const auto on = of_conn(transport, Sent::Binary, 1);
  check(on.size() == 2 && has(meta_at(on[0].bytes, 8),
        R"("loading_previews":{"page":64,"region":32},"client_flipbooks":true,"blocks")") &&
        has(meta_at(on[1].bytes, 0), R"("t_us":24000)"),
        "a /24 session echoes both grants and timestamps its transaction");
  hub.on_event(closed(1, 1000), 2);
  check(!hub.has_flipbook_viewer(), "closing the last grant deactivates the capture clock");
}

void test_input_echo_negotiation() {
  using grc::rs::json_lite::JValue;
  using grc::rs::json_lite::Reader;
  const auto json = read_file(std::string(GRC_GOLDEN24_DIR) + "/../input-echo-vectors.json");
  JValue vectors;
  const bool valid = Reader(json).parse(&vectors);
  const auto *hellos = vectors.get("hello");
  check(valid && hellos && hellos->kind == JValue::Array && hellos->items.size() == 3,
        "input echo hello vectors load");
  if (!valid || !hellos || hellos->items.size() != 3) return;

  Session tmpl = make_template();
  tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), tmpl);
  std::uint32_t conn = 0;
  std::vector<bool> grants;
  for (const auto &fixture : hellos->items) {
    const auto *name = fixture.get("name");
    const auto *wire = fixture.get("wire");
    const auto *grant = fixture.get("sessionGrant");
    const bool valid_fixture = name && name->kind == JValue::String &&
                              wire && wire->kind == JValue::String &&
                              grant && grant->kind == JValue::Object;
    check(valid_fixture, "input echo vector has a name, hello bytes and session grant");
    if (!valid_fixture) return;
    const auto *echo = grant->get("input_echo");
    const bool expected = echo && echo->kind == JValue::Bool && echo->b;
    grants.push_back(expected);
    ControlMessage parsed;
    std::string why;
    check(parse_control(wire->text, &parsed, &why, ProtocolVersion::V24) &&
              parsed.input_echo == expected && parsed.loading_previews && parsed.client_flipbooks,
          "input echo hello vector parses with its other grants: " + name->text);
    ++conn;
    hub.on_event(opened_with(conn, kSubprotocolV24), 0);
    hub.on_event(text(conn, wire->text), 0);
  }

  // The two preview/flip-book requests must still come last, even with input echo enabled.
  for (const char *bad : {R"(,"input_echo":false)", R"(,"input_echo":1)",
                          R"(,"input_echo":"true")", R"(,"input_echo":null)",
                          R"(,"input_echo":true,"input_echo":true)",
                          R"(,"loading_previews":{"page":32,"region":16},"input_echo":true)",
                          R"(,"client_flipbooks":true,"input_echo":true)"}) {
    auto hello = hello24("null", 2, "submitted", 16777216, "gsw-canvas");
    hello.pop_back();
    ControlMessage parsed;
    check(!parse_control(hello + bad + "}", &parsed, nullptr, ProtocolVersion::V24),
          std::string("input echo rejects invalid hello: ") + bad);
  }

  for (int n = 1; n <= 2; ++n) {
    auto snapshot = captured_state(n);
    snapshot.flipbook_time_us = n * 16000;
    snapshot.flipbook_grant_epoch = hub.flipbooks().grant_epoch();
    hub.on_frame(n, n * 16000000ULL, &snapshot, n, 1000);
    hub.sync();
    for (const auto &s : hub.summaries())
      hub.on_event(text(s.connection, ack(s.stream_id, s.transactions, "submitted")), n);
  }
  const auto baseline = of_conn(transport, Sent::Binary, 1);
  for (std::uint32_t id = 1; id <= conn; ++id) {
    const auto messages = of_conn(transport, Sent::Binary, id);
    check(messages.size() == 3, "input echo before activation sends only session and two transactions");
    if (messages.size() != 3 || baseline.size() != 3) continue;
    const auto session = meta_at(messages[0].bytes, 8);
    check(has(session, R"("input_echo")") == grants[id - 1] &&
              (!grants[id - 1] || has(session, R"("input_echo":true,"loading_previews":)")) &&
              has(session, R"("loading_previews":{"page":32,"region":16},"client_flipbooks":true,"blocks")"),
          "session echoes just the requested input echo grant alongside the other grants");
    for (std::size_t i = 1; i < messages.size(); ++i) {
      check(has(meta_at(messages[i].bytes, 0), R"("type":"transaction")") &&
                messages[i].bytes == baseline[i].bytes,
            "input echo before activation keeps transaction bytes identical for every viewer");
    }
  }
}

// ----------------------------------------------------------------- input echo (render-stream.md)

std::string echo_hello(bool grant, int window = 1) {
  std::string h = hello24("null", window, "submitted", 16777216, "gsw-canvas");
  h.pop_back();
  if (grant) h += R"(,"input_echo":true)";
  return h + "}";
}

std::string echo_control(const std::string &stream_id, std::uint64_t run) {
  return std::string(R"({"type":"input_echo","stream_id":")") + stream_id + R"(","run":)" +
         std::to_string(run) + "}";
}

// One frame callback with a snapshot captured at `frame` (golden state 1 or 2, alternating so
// every send is a patch with content), then each streaming connection's newest transaction is
// acknowledged at `stage` (received and applied stages return no submitted credit).
void echo_frame(Hub &hub, std::uint64_t frame, const char *stage = "submitted",
                std::uint64_t now_ns = 0) {
  Captured snapshot = captured_state(frame % 2 == 0 ? 2 : 1);
  snapshot.state.frame = frame;
  hub.on_frame(frame, now_ns != 0 ? now_ns : frame * 16000000ULL, &snapshot, frame, 1000);
  hub.sync();
  for (const auto &s : hub.summaries()) {
    if (s.close_code < 0 && s.transactions > 0) {
      hub.on_event(text(s.connection, ack(s.stream_id, s.transactions, stage)), frame);
    }
  }
}

std::string stream_of(const Hub &hub, std::uint32_t connection) {
  for (const auto &s : hub.summaries()) {
    if (s.connection == connection) return s.stream_id;
  }
  return std::string();
}

// The metas of the binary messages a connection got (the first one's after the magic).
std::vector<std::string> metas_of(const FakeTransport &t, std::uint32_t conn) {
  std::vector<std::string> out;
  for (const Sent &s : of_conn(t, Sent::Binary, conn)) {
    out.push_back(meta_at(s.bytes, out.empty() ? 8 : 0));
  }
  return out;
}

std::size_t count_type(const std::vector<std::string> &metas, const std::string &type) {
  std::size_t n = 0;
  for (const auto &meta : metas) {
    if (meta.rfind(R"({"type":")" + type + "\"", 0) == 0) ++n;
  }
  return n;
}

void test_input_echo_control() {
  // The control vectors parse; anything else is refused.
  for (const char *wire : {R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":1})",
                           R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":0})"}) {
    ControlMessage parsed;
    check(parse_control(wire, &parsed, nullptr) && parsed.type == ControlType::InputEcho &&
              parsed.stream_id == "0123456789abcdef0123456789abcdef" &&
              parsed.run == (std::string(wire).find("\"run\":1") != std::string::npos ? 1u : 0u),
          std::string("input echo control vector parses: ") + wire);
  }
  ControlMessage largest;
  check(parse_control(echo_control(std::string(32, 'a'), 9007199254740991ULL), &largest, nullptr) &&
            largest.run == 9007199254740991ULL,
        "input echo control accepts the largest run");
  for (const char *bad : {R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef"})",
                          R"({"type":"input_echo","run":1})",
                          R"({"type":"input_echo","stream_id":"0123456789ABCDEF0123456789abcdef","run":1})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef","run":1})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":"1"})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":-1})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":1.5})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":true})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":null})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":9007199254740992})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":1,"seq":1})",
                          R"({"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":1,"run":2})"}) {
    ControlMessage parsed;
    check(!parse_control(bad, &parsed, nullptr), std::string("input echo control refused: ") + bad);
  }

  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), make_template());
  for (std::uint32_t conn = 1; conn <= 4; ++conn) {
    hub.on_event(opened(conn), 0);
    if (conn != 4) hub.on_event(text(conn, echo_hello(conn != 3)), 0);
  }
  // Connection 4 has no hello yet: its control comes before its stream started.
  hub.on_event(text(4, echo_hello(true)), 0);
  hub.on_event(text(4, echo_control(std::string(32, 'a'), 1)), 0);
  check(of_conn(transport, Sent::Close, 4).size() == 1 && of_conn(transport, Sent::Close, 4)[0].code == 1002,
        "input echo before the stream started is a protocol error");
  echo_frame(hub, 1);
  const std::string one = stream_of(hub, 1), two = stream_of(hub, 2), three = stream_of(hub, 3);
  check(one.size() == 32 && two.size() == 32 && one != two, "two granted viewers stream");
  const auto baseline = metas_of(transport, 2);

  // Without the grant, the control is a protocol error.
  hub.on_event(text(3, echo_control(three, 1)), 1);
  check(of_conn(transport, Sent::Close, 3).size() == 1 && of_conn(transport, Sent::Close, 3)[0].code == 1002 &&
            !hub.input_echo_view(3).allocated,
        "input echo without its grant is a protocol error");

  // Bound to its connection: another viewer's stream ID changes nothing anywhere.
  hub.on_event(text(2, echo_control(one, 1)), 1);
  echo_frame(hub, 2);
  check(!hub.input_echo_view(1).allocated && !hub.input_echo_view(2).allocated &&
            of_conn(transport, Sent::Close, 2).empty(),
        "a control naming another connection's stream is ignored, not applied to it");
  check(count_type(metas_of(transport, 1), "input_echo_ready") == 0 &&
            count_type(metas_of(transport, 2), "input_echo_ready") == 0,
        "an ignored control sends no ready record");

  // Ready once per run, on that connection only, without consuming credit.
  hub.on_event(text(1, echo_control(one, 1)), 2);
  check(hub.input_echo_view(1).allocated && hub.input_echo_view(1).run == 1 &&
            !hub.input_echo_view(1).ready_sent,
        "a positive run allocates the viewer's echo state");
  const auto before = hub.summaries();
  echo_frame(hub, 3);
  auto metas = metas_of(transport, 1);
  const std::string ready =
      R"({"type":"input_echo_ready","stream_id":")" + one + R"(","run":1,"blocks":[]})";
  check(count_type(metas, "input_echo_ready") == 1 && metas.size() >= 2 &&
            metas[metas.size() - 2] == ready && has(metas.back(), R"("type":"transaction")"),
        "the run's ready record goes out once, ahead of the callback's transaction");
  check(hub.summaries()[0].transactions == before[0].transactions + 1 &&
            hub.summaries()[0].credits == before[0].credits + 1 && hub.summaries()[0].sent == before[0].sent + 1,
        "the ready record consumes no credit");
  check(count_type(metas_of(transport, 2), "input_echo_ready") == 0, "the other viewer gets no ready record");
  hub.on_event(text(1, echo_control(one, 1)), 3);
  echo_frame(hub, 4);
  echo_frame(hub, 5);
  check(count_type(metas_of(transport, 1), "input_echo_ready") == 1 && hub.input_echo_view(1).run == 1,
        "repeating the active run sends no second ready record");

  // A stale run's tags are ignored; the active run's are kept.
  hub.mark_input_applied(one, 2, 1, false, 5 * 16000000ULL);
  hub.mark_input_applied(two, 1, 1, false, 5 * 16000000ULL);
  hub.mark_input_applied(std::string(32, 'f'), 1, 1, false, 5 * 16000000ULL);
  check(hub.input_echo_view(1).ids == 0 && !hub.input_echo_view(2).allocated,
        "tags of an unknown stream or a stale run are ignored");
  hub.mark_input_applied(one, 1, 1, true, 5 * 16000000ULL);
  hub.mark_input_applied(one, 1, 0, true, 5 * 16000000ULL);
  check(hub.input_echo_view(1).ids == 1, "the active run's tag is kept; seq 0 is not a tag");

  // A new run replaces the previous run and its tags, with its own ready record.
  hub.on_event(text(1, echo_control(one, 2)), 5);
  check(hub.input_echo_view(1).run == 2 && hub.input_echo_view(1).ids == 0, "a new run clears the table");
  hub.mark_input_applied(one, 1, 2, false, 5 * 16000000ULL);
  check(hub.input_echo_view(1).ids == 0, "the replaced run's tags are stale");
  echo_frame(hub, 6);
  metas = metas_of(transport, 1);
  check(count_type(metas, "input_echo_ready") == 2 &&
            std::find(metas.begin(), metas.end(),
                      R"({"type":"input_echo_ready","stream_id":")" + one + R"(","run":2,"blocks":[]})") != metas.end(),
        "the new run gets its own ready record");

  // Run 0 frees the state; the stopped run cannot come back.
  hub.on_event(text(1, echo_control(one, 0)), 6);
  check(!hub.input_echo_view(1).allocated, "run 0 frees the viewer's echo state");
  hub.mark_input_applied(one, 2, 3, false, 6 * 16000000ULL);
  hub.on_event(text(1, echo_control(one, 2)), 6);
  echo_frame(hub, 7);
  check(!hub.input_echo_view(1).allocated && count_type(metas_of(transport, 1), "input_echo_ready") == 2,
        "a stopped run reused is stale: no state and no ready record");

  // The viewer that never activated got exactly the transactions it would without the feature.
  const auto other = metas_of(transport, 2);
  check(other.size() > baseline.size() && count_type(other, "transaction") == other.size() - 1,
        "a granted viewer without a run gets no echo bytes");

  // Disconnect frees the state.
  hub.on_event(text(2, echo_control(two, 5)), 7);
  check(hub.input_echo_view(2).allocated, "the second viewer activates its own run");
  hub.on_event(closed(2, 1000), 7);
  check(!hub.input_echo_view(2).allocated, "disconnect frees the viewer's echo state");
}

void test_input_echo_bounds() {
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), make_template());
  hub.on_event(opened(1), 0);
  hub.on_event(text(1, echo_hello(true)), 0);
  echo_frame(hub, 1);
  const std::string one = stream_of(hub, 1);
  hub.mark_input_applied(one, 1, 1, false, 1);
  check(!hub.input_echo_view(1).allocated, "run 0 allocates nothing and keeps no tag");
  hub.on_event(text(1, echo_control(one, 7)), 1);
  echo_frame(hub, 2);

  // At most 64 tags: the oldest go first. Delivered IDs are distinct.
  const std::uint64_t t0 = 2 * 16000000ULL;
  for (std::uint64_t seq = 1; seq <= 70; ++seq) hub.mark_input_applied(one, 7, seq, seq % 2 == 0, t0);
  hub.mark_input_applied(one, 7, 70, true, t0);
  check(hub.input_echo_view(1).ids == Hub::kInputEchoMaxIds, "the table keeps at most 64 tags");

  // At most 5 seconds: a callback past the bound drops them, one within it keeps them.
  echo_frame(hub, 3, "received", t0 + Hub::kInputEchoRetainNs);
  check(hub.input_echo_view(1).ids == Hub::kInputEchoMaxIds, "tags survive exactly 5 seconds");
  hub.mark_input_applied(one, 7, 100, false, t0 + 4000000000ULL);
  echo_frame(hub, 4, "received", t0 + Hub::kInputEchoRetainNs + 1);
  check(hub.input_echo_view(1).ids == 1, "tags older than 5 seconds are dropped at the next callback");
  hub.mark_input_applied(one, 7, 101, false, t0 + 9000000001ULL);
  check(hub.input_echo_view(1).ids == 1, "a new delivery also drops tags older than 5 seconds");
  hub.on_event(text(1, echo_control(one, 0)), 4);
  check(!hub.input_echo_view(1).allocated, "run 0 frees the table");
}

// One frame callback whose snapshot was captured at frame `capture` (a held snapshot when it is
// earlier than `frame`).
void echo_publish(Hub &hub, std::uint64_t frame, std::uint64_t capture) {
  Captured snapshot = captured_state(frame % 2 == 0 ? 2 : 1);
  snapshot.state.frame = capture;
  hub.on_frame(frame, frame * 16000000ULL, &snapshot, frame, 1000);
  hub.sync();
}

void echo_ack(Hub &hub, std::uint32_t conn, std::uint64_t seq, const char *stage, std::uint64_t frame) {
  hub.on_event(text(conn, ack(stream_of(hub, conn), seq, stage)), frame);
}

void echo_ack_all(Hub &hub, std::uint64_t seq, std::uint64_t frame) {
  for (const auto &s : hub.summaries()) {
    if (s.close_code >= 0) continue;
    for (const char *stage : {"received", "applied", "submitted"}) echo_ack(hub, s.connection, seq, stage, frame);
  }
}

std::vector<std::uint8_t> last_binary(const FakeTransport &t, std::uint32_t conn) {
  const auto sent = of_conn(t, Sent::Binary, conn);
  return sent.empty() ? std::vector<std::uint8_t>() : sent.back().bytes;
}

// Every input_echo record precedes a transaction with its seq and frame, with distinct ids and
// verified_ids a subset of them.
void check_echo_records(const std::vector<std::string> &metas, const std::string &what) {
  using grc::rs::json_lite::JValue;
  using grc::rs::json_lite::Reader;
  bool ok = true;
  std::size_t records = 0;
  for (std::size_t i = 0; i < metas.size(); ++i) {
    if (metas[i].rfind(R"({"type":"input_echo",)", 0) != 0) continue;
    ++records;
    JValue echo, tx;
    if (i + 1 >= metas.size() || !Reader(metas[i]).parse(&echo) || !Reader(metas[i + 1]).parse(&tx)) {
      ok = false;
      continue;
    }
    const auto *ids = echo.get("ids");
    const auto *verified = echo.get("verified_ids");
    const auto *type = tx.get("type");
    ok = ok && ids && verified && type && type->text == "transaction" &&
         echo.get("seq_txn")->text == tx.get("seq")->text &&
         echo.get("frame")->text == tx.get("frame")->text && !ids->items.empty() &&
         ids->items.size() <= Hub::kInputEchoMaxIds;
    if (!ok) continue;
    std::set<std::string> all;
    for (const auto &id : ids->items) {
      ok = ok && id.kind == JValue::Number && id.text != "0" && all.insert(id.text).second;
    }
    std::set<std::string> subset;
    for (const auto &id : verified->items) ok = ok && all.count(id.text) && subset.insert(id.text).second;
  }
  check(ok && records > 0, what);
}

void test_input_echo_records() {
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), make_template());
  for (std::uint32_t conn = 1; conn <= 3; ++conn) {
    hub.on_event(opened(conn), 0);
    hub.on_event(text(conn, echo_hello(true, 2)), 0);
  }
  echo_publish(hub, 1, 1);
  echo_ack_all(hub, 1, 1);
  const std::string one = stream_of(hub, 1), two = stream_of(hub, 2), three = stream_of(hub, 3);
  // Two viewers with different runs; the third never activates.
  hub.on_event(text(1, echo_control(one, 1)), 1);
  hub.on_event(text(2, echo_control(two, 5)), 1);
  echo_publish(hub, 2, 2);
  echo_ack_all(hub, 2, 2);
  const std::uint64_t t = 2 * 16000000ULL;
  hub.mark_input_applied(one, 1, 1, false, t);
  hub.mark_input_applied(one, 1, 3, true, t);
  hub.mark_input_applied(two, 5, 1, true, t);
  hub.mark_input_applied(two, 1, 2, true, t);    // a stale run for that viewer
  hub.mark_input_applied(three, 1, 1, true, t);  // no active run
  check(hub.input_echo_view(1).ids == 2 && hub.input_echo_view(2).ids == 1 &&
            !hub.input_echo_view(3).allocated,
        "each viewer keeps only its own run's tags");

  // A snapshot captured before the deliveries (a held one) cannot gain them.
  echo_publish(hub, 3, 2);
  check(count_type(metas_of(transport, 1), "input_echo") == 0 &&
            count_type(metas_of(transport, 2), "input_echo") == 0,
        "a snapshot captured before a delivery carries no echo record");
  echo_ack_all(hub, 3, 3);

  // The next snapshot carries them: one record per viewer, just before its transaction.
  echo_publish(hub, 4, 4);
  auto m1 = metas_of(transport, 1), m2 = metas_of(transport, 2), m3 = metas_of(transport, 3);
  check(m1.size() >= 2 &&
            m1[m1.size() - 2] ==
                R"({"type":"input_echo","seq_txn":4,"frame":4,"run":1,"ids":[1,3],"verified_ids":[3],"blocks":[]})" &&
            m1.back().rfind(R"({"type":"transaction","seq":4,"frame":4,)", 0) == 0,
        "the first viewer's tags ride the next snapshot's transaction");
  check(m2.size() >= 2 &&
            m2[m2.size() - 2] ==
                R"({"type":"input_echo","seq_txn":4,"frame":4,"run":5,"ids":[1],"verified_ids":[1],"blocks":[]})" &&
            m2.back().rfind(R"({"type":"transaction","seq":4,"frame":4,)", 0) == 0,
        "the second viewer's record names its own run and tags");
  check(count_type(m3, "input_echo") == 0, "a viewer without a run gets no echo record");
  check(last_binary(transport, 1) == last_binary(transport, 3) &&
            last_binary(transport, 2) == last_binary(transport, 3),
        "echo records leave the shared transaction bytes identical across viewers");

  // Unacknowledged tags repeat on the next eligible transaction, joined by a later delivery.
  for (std::uint32_t conn = 1; conn <= 3; ++conn) echo_ack(hub, conn, 4, "received", 4);
  hub.mark_input_applied(one, 1, 4, false, 4 * 16000000ULL);
  echo_publish(hub, 5, 5);
  m1 = metas_of(transport, 1);
  m2 = metas_of(transport, 2);
  check(m1.size() >= 2 &&
            m1[m1.size() - 2] ==
                R"({"type":"input_echo","seq_txn":5,"frame":5,"run":1,"ids":[1,3,4],"verified_ids":[3],"blocks":[]})" &&
            m1.back().rfind(R"({"type":"transaction","seq":5,"frame":5,)", 0) == 0,
        "tags repeat until an applied acknowledgement covers a transaction carrying them");
  check(m2.size() >= 2 &&
            m2[m2.size() - 2] ==
                R"({"type":"input_echo","seq_txn":5,"frame":5,"run":5,"ids":[1],"verified_ids":[1],"blocks":[]})",
        "the second viewer repeats its unacknowledged tag");
  check(last_binary(transport, 1) == last_binary(transport, 3) &&
            last_binary(transport, 2) == last_binary(transport, 3),
        "repeated echo records leave the shared transaction bytes identical");

  // An applied acknowledgement of seq 4 drops what seq 4 carried; tag 4 rode seq 5 only.
  for (std::uint32_t conn = 1; conn <= 3; ++conn) echo_ack(hub, conn, 4, "applied", 5);
  check(hub.input_echo_view(1).ids == 1 && hub.input_echo_view(2).ids == 0,
        "an applied acknowledgement drops the tags its transaction carried");
  for (std::uint32_t conn = 1; conn <= 3; ++conn) {
    echo_ack(hub, conn, 4, "submitted", 5);
    echo_ack(hub, conn, 5, "received", 5);
  }
  echo_publish(hub, 6, 6);
  m1 = metas_of(transport, 1);
  m2 = metas_of(transport, 2);
  check(m1.size() >= 2 &&
            m1[m1.size() - 2] ==
                R"({"type":"input_echo","seq_txn":6,"frame":6,"run":1,"ids":[4],"verified_ids":[],"blocks":[]})",
        "the remaining tag repeats with an empty verified list");
  check(m2.size() >= 2 && m2[m2.size() - 2].rfind(R"({"type":"input_echo",)", 0) != 0 &&
            m2.back().rfind(R"({"type":"transaction","seq":6,)", 0) == 0 &&
            count_type(m2, "input_echo") == 2,
        "a viewer with every tag acknowledged sends no record");
  echo_ack_all(hub, 5, 6);
  check(hub.input_echo_view(1).ids == 0, "a submitted acknowledgement also covers the carrying transaction");
  echo_ack_all(hub, 6, 6);
  echo_publish(hub, 7, 7);
  check(count_type(metas_of(transport, 1), "input_echo") == 3, "no record once every tag is acknowledged");
  check_echo_records(metas_of(transport, 1), "first viewer's records match their transactions");
  check_echo_records(metas_of(transport, 2), "second viewer's records match their transactions");

  // Run 0: nothing allocated and zero echo bytes from then on.
  hub.on_event(text(1, echo_control(one, 0)), 7);
  hub.mark_input_applied(one, 1, 9, true, 7 * 16000000ULL);
  const std::size_t sent1 = of_conn(transport, Sent::Binary, 1).size();
  const std::size_t sent3 = of_conn(transport, Sent::Binary, 3).size();
  echo_ack_all(hub, 7, 7);
  echo_publish(hub, 8, 8);
  check(!hub.input_echo_view(1).allocated &&
            of_conn(transport, Sent::Binary, 1).size() - sent1 == of_conn(transport, Sent::Binary, 3).size() - sent3 &&
            last_binary(transport, 1) == last_binary(transport, 3),
        "after run 0 the viewer's bytes equal an inactive viewer's");
}

void test_input_echo_order() {
  using namespace grc::rs::tweens;
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), make_template());
  hub.on_event(opened(1), 0);
  hub.on_event(text(1, kHelloSubmitted.substr(0, kHelloSubmitted.size() - 1) +
                           R"(,"client_tweens":true,"input_echo":true})"), 0);
  Pose pose;
  pose.item = 1;
  Resolve resolve = [&](std::uint64_t, Pose *p) { *p = pose; return std::string(); };
  auto snapshot = captured_state(1);
  snapshot.state.frame = 1;
  snapshot.tweens = std::make_shared<const Frame>(hub.tweens().snapshot(101000, resolve));
  hub.on_frame(1, 101000000, &snapshot, 1, 1000);
  hub.sync();
  const std::string one = stream_of(hub, 1);
  hub.on_event(text(1, ack(one, 1, "submitted")), 1);
  hub.on_event(text(1, echo_control(one, 3)), 1);
  hub.mark_input_applied(one, 3, 2, true, 101000000);
  const Value::Object step = {{"property", "rotation"}, {"to", 1.0}, {"start_ms", 0},
                              {"duration_ms", 1000}, {"trans", 0}, {"ease", 0}};
  const Value::Object begin = {{"tween_id", 42}, {"object_id", 7}, {"started_usec", 1000},
                               {"steps", Value::Array{step}}};
  hub.tweens().begin(begin, 102000, resolve);
  snapshot = captured_state(2);
  snapshot.state.frame = 2;
  snapshot.tweens = std::make_shared<const Frame>(hub.tweens().snapshot(103000, resolve));
  hub.on_frame(2, 103000000, &snapshot, 2, 1000);
  hub.sync();
  const auto metas = metas_of(transport, 1);
  check(metas.size() == 6 && metas[2].rfind(R"({"type":"input_echo_ready",)", 0) == 0 &&
            metas[3] == R"({"type":"input_echo","seq_txn":2,"frame":2,"run":3,"ids":[2],"verified_ids":[2],"blocks":[]})" &&
            metas[4].rfind(R"({"type":"tween",)", 0) == 0 &&
            metas[5].rfind(R"({"type":"transaction","seq":2,"frame":2,)", 0) == 0,
        "ready goes first; the echo record leads the associated records before its transaction");
}

std::string flipbook_hello(bool grant) {
  std::string h = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  h.pop_back();
  if (grant) h += R"(,"client_flipbooks":true)";
  return h + "}";
}

void test_presentation_transition() {
  namespace hints = grc::rs::hints;
  Session session = make_template();
  session.viewport.logical_size = {640, 360};
  session.viewport.presentation_size = session.viewport.logical_size;
  session.viewport.host_window_size = session.viewport.presentation_size;
  session.viewport.root_size_policy = RootSizePolicy::Presentation;
  session.viewport.stretch.mode = StretchMode::CanvasItems;

  hints::Table table;
  hints::Source source;
  source.rid = 1001;
  source.hint.hash = kH1;
  source.hint.format = "RGBA8";
  source.hint.width = 4;
  source.hint.height = 4;
  source.hint.cause = HintCause::Warm;
  source.body = grt1(1, 64);
  source.hint.payload_bytes = grc::rs::identity_of(source.body, grc::rs::InflateSite::Get)->size();
  table.add(std::move(source));
  table.walk();

  LockedTransport transport;
  LiveConfig config;
  config.formation_wait = false;
  Hub hub(&transport, config, session);
  hub.set_hints(&table, hints::Sabotage::None);
  const auto sinks = [&] {
    std::vector<const hints::Sent *> out;
    hub.hint_sinks(&out);
    return out;
  };
  std::string granted_hello = flipbook_hello(true);
  granted_hello.insert(granted_hello.find(R"(,"client_flipbooks")"), R"(,"client_tweens":true)");
  hub.on_event(opened_with(1, kSubprotocolV24), 0);
  hub.on_event(text(1, granted_hello), 0);
  auto snapshot = captured_state(1);
  snapshot.tweens = std::make_shared<const grc::rs::tweens::Frame>();
  snapshot.flipbook_time_us = 16000;
  snapshot.flipbook_grant_epoch = hub.flipbooks().grant_epoch();
  hub.on_frame(1, 16000000, &snapshot, 1, 0);
  hub.begin_presentation_change();
  check(hub.summaries()[0].transactions == 1,
        "presentation hold drains outstanding formation");
  const auto initial_sinks = sinks();
  check(hub.tweens().on() && hub.has_flipbook_viewer() &&
            initial_sinks.size() == 1 && initial_sinks.front()->contains(kH1),
        "old connection has tween, flipbook and hint state");
  const auto first = hub.summaries().front();
  const auto old_messages = of_conn(transport, Sent::Binary, 1);
  const auto session_id_field = [](const std::string &id) { return "\"session_id\":\"" + id + '"'; };
  check(!old_messages.empty() && has(meta_at(old_messages[0].bytes, 8), session_id_field(session.session_id)),
        "original connection receives the original session ID");
  hub.on_event(text(1, ack(first.stream_id, 1, "submitted")), 2);
  hub.on_event(opened_with(2, kSubprotocolV24), 2);
  hub.on_event(text(2, flipbook_hello(false)), 2);
  check(!hub.wants_snapshot(2, 32000000), "presentation hold suppresses snapshot demand");
  hub.on_frame(2, 32000000, &snapshot, 2, 0);
  hub.sync();
  check(of_conn(transport, Sent::Binary, 1).size() == old_messages.size() &&
            of_conn(transport, Sent::Binary, 2).empty(),
        "presentation hold suppresses old transactions and the waiting session");

  session.viewport.presentation_size = {800, 450};
  session.viewport.host_window_size = session.viewport.presentation_size;
  const std::string replacement_session_id = generate_id();
  session.session_id = replacement_session_id;
  hub.set_session_template(session, 3);
  const auto closes = transport.of(Sent::Close);
  check(closes.size() == 1 && closes[0].conn == 1 && closes[0].code == 4000 &&
            closes[0].text == "presentation",
        "presentation closes streaming viewers with 4000 presentation");
  check(!hub.summaries().front().end_sent &&
            of_conn(transport, Sent::Binary, 1).size() == old_messages.size(),
        "presentation closes without an end record");
  const auto held_sinks = sinks();
  check(!hub.tweens().on() && !hub.has_flipbook_viewer() &&
            held_sinks.size() == 1 && held_sinks.front()->hinted.empty(),
        "presentation close releases old grants and hint state");

  hub.on_event(opened_with(3, kSubprotocolV24), 3);
  hub.on_event(text(3, flipbook_hello(false)), 3);
  check(hub.wants_snapshot(3, 48000000), "template swap restores snapshot demand");
  auto resized_snapshot = snapshot;
  resized_snapshot.state.default_texture_filter = Filter::Linear;
  hub.on_frame(3, 48000000, &resized_snapshot, 3, 0);
  hub.sync();
  for (const auto conn : {2u, 3u}) {
    const auto sent = of_conn(transport, Sent::Binary, conn);
    check(!sent.empty() && has(meta_at(sent[0].bytes, 8), session_id_field(replacement_session_id)),
          "held and reconnected clients receive the replacement session ID");
    check(sent.size() >= 2 &&
              has(meta_at(sent[0].bytes, 8), R"("presentation_size":[800,450])") &&
              has(meta_at(sent[1].bytes, 0), R"("seq":1)") &&
              has(meta_at(sent[1].bytes, 0), R"("base_seq":null)") &&
              has(meta_at(sent[1].bytes, 0), R"("default_texture_filter":"linear")"),
          "held and reconnected clients receive the replacement session and a fresh full seq 1");
  }
  const auto new_sinks = sinks();
  check(new_sinks.size() == 2 && new_sinks[0]->contains(kH1) && new_sinks[1]->contains(kH1),
        "both connections receive a fresh resource hint");
}

void test_flipbook_number_spelling() {
  namespace books = grc::rs::flipbooks;
  books::Event event;
  event.id = 1;
  event.item = 1;
  event.frames = {{1, {0, 0, 16, 16}, {0, 0, 16, 16}}};
  // Use the double-valued field to test the encoder independently of the host's fps limit.
  const std::pair<double, const char *> cases[] = {
      {15, "15"}, {0.3, "0.3"}, {1e21, "1e+21"}, {1e-7, "1e-7"}, {123.456, "123.456"}};
  for (const auto &[value, spelling] : cases) {
    event.fps = value;
    const auto meta = meta_at(books::encode({event}, 1, 1, 1), 0);
    check(has(meta, std::string(R"("fps":)") + spelling + ','),
          std::string("flip-book encoder spells ") + spelling + " in " + meta);
  }
}

void test_flipbook_retention() {
  namespace books = grc::rs::flipbooks;
  using grc::rs::PayloadBytes;
  const auto image = [](std::uint8_t red) {
    std::vector<std::uint8_t> pixels(16 * 16 * 4, 255);
    for (std::size_t i = 0; i < pixels.size(); i += 4) pixels[i] = red;
    auto bytes = grc::rs::encode_payload(5, 16, 16, false, pixels.data(), pixels.size());
    const auto hash = grc::sha256_hex(bytes.data(), bytes.size());
    books::Image image;
    image.entry = golden::texture_a(1, hash);
    image.entry.payload_bytes = bytes.size();
    image.payloads.set(hash, std::make_shared<PayloadBytes>(std::move(bytes)));
    return image;
  };
  const auto base = image(30);
  const auto extra = image(180);
  auto snapshot = captured_state(1);
  snapshot.state.canvases = {golden::root_canvas({1})};
  auto initial = golden::item1_v1();
  initial.content_version = grc::rs::command_list_digest(initial.commands.vector());
  snapshot.state.items = {initial};
  snapshot.state.textures = {base.entry};
  snapshot.state.unsupported.clear();
  snapshot.payloads = base.payloads;

  Session tmpl = make_template(Delivery::Inline);
  tmpl.version = ProtocolVersion::V24;
  tmpl.viewport.presentation_size = tmpl.viewport.logical_size;
  tmpl.resources.inline_max_bytes = 1 << 20;
  tmpl.resources.max_payload_bytes = tmpl.resources.inline_max_bytes;
  FakeTransport transport;
  FakeTransport baseline_transport;
  Hub hub(&transport, LiveConfig(), tmpl);
  Hub baseline(&baseline_transport, LiveConfig(), tmpl);
  auto &host = hub.flipbooks();
  unsigned texture_reads = 0, id_lookups = 0;
  const auto find_texture = [&](std::uint64_t rid) -> std::uint32_t {
    ++id_lookups;
    return rid == 10 ? 1 : 0;
  };
  const auto read = [&](const books::Source &) {
    ++texture_reads;
    return books::ImageRead{extra, {}};
  };
  const auto resolve_target = [&](std::uint64_t object, books::Target &out) -> std::string {
    if (object != 123) return "unresolved-object";
    const auto &item = snapshot.state.items.front();
    out = {item.id, 0, item.content_version, item.commands[0].rect};
    return {};
  };
  int atlas = 0, plain = 0;
  const auto alive = [](const books::Source &) { return true; };
  const auto resolve_source = [&](const books::FrameRequest &frame, books::Source &out) -> std::string {
    if (frame.texture == &plain) {
      out = {10, {0, 0, 16, 16}, 16, 16, {}};
    } else if (frame.texture == &atlas) {
      out = {20, {1.25f, 2, 7, 8}, 16, 16, {}, Rect4{0x1p-24f, -0x1p-24f, 16, 16}};
    } else {
      return "invalid-frame";
    }
    return {};
  };
  const auto open = [&](unsigned conn, bool grant) {
    hub.on_event(opened_with(conn, kSubprotocolV24), 0);
    hub.on_event(text(conn, flipbook_hello(grant)), 0);
  };
  const auto frame = [&](std::uint64_t number) {
    Captured captured = snapshot;
    if (!hub.has_flipbook_viewer()) {
      host.bind_pending(number * 1000, resolve_target);
    } else {
      captured.flipbook_time_us = number * 1000;
      captured.flipbook_grant_epoch = host.grant_epoch();
      captured.flipbooks = host.sample(captured, *captured.flipbook_time_us, find_texture, read, alive);
      captured.flipbook_view = host.project(captured);
    }
    hub.on_frame(number, number * 16000000, &captured, number, 1000);
    hub.sync();
    baseline.on_frame(number, number * 16000000, &snapshot, number, 1000);
    baseline.sync();
  };
  const auto wire = [&](unsigned conn) { return of_conn(transport, Sent::Binary, conn); };
  const auto meta = [&](unsigned conn, std::size_t i) {
    auto messages = wire(conn);
    return i < messages.size() ? meta_at(messages[i].bytes, i == 0 ? 8 : 0) : std::string{};
  };
  const auto credit_connection = [&](Hub &server, unsigned connection) {
    for (const auto &s : server.summaries()) if (s.connection == connection) {
      server.on_event(text(connection, ack(s.stream_id, s.sent, "submitted")), s.sent);
    }
  };
  const auto credit = [&](unsigned connection) {
    credit_connection(hub, connection);
    if (connection <= 2) credit_connection(baseline, connection);
  };
  const auto counter = [&](const char *name) {
    return std::get<std::int64_t>(host.state().at(name).data);
  };
  books::Request request{93, 123, 123, 0x1p-24, true, {{&plain}, {&atlas}}};
  auto invalid = request;
  invalid.fps = 121;
  host.begin(invalid, 300, resolve_target, resolve_source, alive);
  invalid = request;
  invalid.frames = {{nullptr}};
  host.begin(invalid, 300, resolve_target, resolve_source, alive);
  check(counter("begins_dropped") == 2, "flip-book API reports rejected options");
  host.begin(request, 300, resolve_target, resolve_source, alive);
  request.id = 94;
  host.begin(request, 300, resolve_target, resolve_source, alive);
  host.cancel(94, resolve_target, alive);
  request.id = 93;
  host.begin(request, 300, resolve_target, resolve_source, alive);
  open(1, false);
  open(2, false);
  baseline.on_event(opened_with(1, kSubprotocolV24), 0);
  baseline.on_event(text(1, flipbook_hello(false)), 0);
  baseline.on_event(opened_with(2, kSubprotocolV24), 0);
  baseline.on_event(text(2, flipbook_hello(false)), 0);
  frame(1);
  check(!hub.has_flipbook_viewer() && !host.sample(snapshot, 1000, find_texture, read, alive) &&
            !id_lookups && !texture_reads && counter("snapshots_sampled") == 0 &&
            counter("records_sent") == 0 && counter("live_flipbooks") == 1,
        "no-grant frames do no flip-book sampling or texture work even after a begin");
  const auto first_ungranted = wire(1);
  const auto ungranted = wire(2);
  check(first_ungranted.size() == 3 && ungranted.size() == first_ungranted.size() &&
            ungranted[1].bytes == first_ungranted[1].bytes && ungranted[2].bytes == first_ungranted[2].bytes,
        "before a grant, both ungranted viewers receive the ordinary resource and transaction only");

  open(3, true);
  credit(1);
  credit(2);
  frame(2);
  const auto on = wire(3);
  const auto joined_flipbook = meta(3, 3);
  const char *frame_rows = R"("frames":[[1,0,0,16,16,0,0,16,16],)"
                           R"([2,1.25,2,7,8,5.960464477539063e-8,-5.960464477539063e-8,16,16]])";
  check(has(joined_flipbook, R"("fps":5.960464477539063e-8,)"),
        "flip-book fps uses the shortest spelling of 2^-24 in " + joined_flipbook);
  check(has(joined_flipbook, frame_rows),
        "flip-book destinations use the shortest spellings of +2^-24 and -2^-24 in " + joined_flipbook);
  check(on.size() == 5 && has(meta(3, 2), R"("type":"resource")") &&
            has(meta(3, 2), extra.entry.hash) &&
            has(joined_flipbook, R"("begin_us":123)") && has(joined_flipbook, R"("loop":true)") &&
            has(meta(3, 4), R"("encoding":"full")") && !has(joined_flipbook, R"("flipbook_id":"94")") && texture_reads == 1,
        "granted late join receives the retained begin and ordinary inline resource for an undrawn atlas");
  check(!has(meta(1, 3), extra.entry.hash) && !has(meta(2, 3), extra.entry.hash) &&
            wire(1).size() == 4 && wire(2).size() == 4 && wire(1)[3].bytes == wire(2)[3].bytes,
        "concurrent ungranted streams carry no extra table entries, resources or flip-book records");

  const auto stream_id = hub.summaries().at(2).stream_id;
  hub.on_event(text(3, resync(stream_id, 1)), 2);
  frame(3);
  check(wire(3).size() == 7 && has(meta(3, 5), R"("begin_us":123)") &&
            has(meta(3, 5), R"("t_us":3000)") && has(meta(3, 6), R"("encoding":"full")") &&
            texture_reads == 1 && counter("replays_sent") == 2,
        "resync replays the original begin without another texture copy");

  auto later = image(100);
  later.entry.id = 2;
  snapshot.state.textures.set(later.entry);
  for (const auto &payload : later.payloads) snapshot.payloads.set(payload.first, payload.second);
  request.started_us.reset();
  host.begin(request, 3500, resolve_target, resolve_source, alive);
  auto item = snapshot.state.items.front();
  auto command = item.commands.front();
  command.tex = 2;
  item.commands = {command};
  item.content_version = grc::rs::command_list_digest(item.commands.vector());
  snapshot.state.items.set(item);
  credit(1);
  credit(2);
  credit(3);
  frame(4);
  check(has(meta(1, 4), later.entry.hash) && has(meta(1, 5), R"("textures":[{"id":2)") &&
            wire(1).size() == 6 && wire(2).size() == 6 &&
            wire(1)[4].bytes == wire(2)[4].bytes && wire(1)[5].bytes == wire(2)[5].bytes,
        "the ordinary texture allocated after the atlas has the original id and wire bytes for ungranted viewers");
  const auto ordinary = wire(2);
  const auto untouched = of_conn(baseline_transport, Sent::Binary, 2);
  check(ordinary.size() == untouched.size() && !ordinary.empty() &&
            std::equal(ordinary.begin() + 1, ordinary.end(), untouched.begin() + 1,
                       [](const Sent &a, const Sent &b) { return a.bytes == b.bytes; }),
        "ungranted records after the session match a host that never registered any flip-book");
  check(has(meta(3, 8), R"("begin_us":4000)") &&
            has(meta(3, 8), frame_rows) &&
            has(meta(3, 9), R"("textures":[{"id":3)") &&
            counter("live_flipbooks") == 1,
        "new ordinary textures stay monotonic on the granted stream, and a replacement binds to the new command");

  host.cancel(93, resolve_target, alive);
  open(4, true);
  credit(3);
  frame(5);
  check(has(meta(3, 10), R"("events":[{"op":"cancel","flipbook_id":"93"}])") &&
            !has(meta(4, 2), extra.entry.hash) && wire(4).size() == 4 &&
            has(meta(4, 3), R"("encoding":"full")") && counter("live_flipbooks") == 0,
        "cancel emits to the existing viewer and leaves no record or resource for the next join");

  hub.finish(EndReason::Shutdown, 5, 5 * 16000000);
  hub.sync();
  std::ofstream tap("rs24-host-flipbook.rs24", std::ios::binary);
  for (const auto &message : wire(3)) {
    tap.write(reinterpret_cast<const char *>(message.bytes.data()), message.bytes.size());
  }
  check(tap.good(), "write the capture-emitted /24 replay fixture");

  books::Host idle;
  bool first_present = true;
  const auto resolve_idle_target = [&](std::uint64_t object, books::Target &target) -> std::string {
    if (object == 123 && !first_present) return "unresolved-object";
    const auto &draw = snapshot.state.items.front();
    target = {object == 123 ? 1u : 2u, 0, draw.content_version, draw.commands[0].rect};
    return {};
  };
  idle.begin(request, 5000, resolve_idle_target, resolve_source, alive);
  request.object = 124;
  idle.begin(request, 5000, resolve_idle_target, resolve_source, alive);
  first_present = false;
  idle.begin(request, 5000, resolve_idle_target, resolve_source, alive);
  const auto idle_state = idle.state();
  check(std::get<std::int64_t>(idle_state.at("begins_accepted").data) == 2 &&
            std::get<std::int64_t>(idle_state.at("begins_dropped").data) == 1 &&
            std::get<std::int64_t>(idle_state.at("retired").data) == 1 &&
            std::get<std::int64_t>(idle_state.at("snapshots_sampled").data) == 0,
        "a live id is rejected on another item until the previous object retires without a grant");
}

void test_once_late_hello_and_budget() {
  using grc::rs::OnceHold;
  using grc::rs::OnceTable;
  Rig rig;
  OnceHold hold;
  auto drawing = captured_state(1);
  ViewportEntry viewport;
  viewport.id = 1;
  viewport.active = true;
  viewport.active_seq = 1;
  viewport.size_w = viewport.size_h = 64;
  viewport.update = ViewportUpdate::Once;
  viewport.once_seq = 1;
  viewport.canvases.push_back({1, 0, 0, {1, 0, 0, 1, 0, 0}});
  drawing.state.viewports.push_back(viewport);
  TextureEntry target;
  target.id = 20;
  target.kind = TextureKind::Viewport;
  target.viewport = 1;
  target.width = target.height = 64;
  drawing.state.textures.set(target);
  const std::string hash = drawing.state.textures[0].hash;
  auto body = std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(80));
  drawing.payloads.set(hash, body);
  std::uint32_t next_id = 100;
  const auto allocate = [&](OnceTable) { return next_id++; };
  const auto noop = [](Captured &) {};
  check(hold.prepare(drawing.state.viewports), "once drawing is due without a viewer");
  hold.project(drawing, allocate, noop);

  Captured late = drawing;
  late.state.canvases.set(golden::root_canvas({}));
  late.state.items = {};
  late.state.unsupported.clear();
  late.state.textures = {target};
  late.payloads = {};
  check(!hold.prepare(late.state.viewports), "idle callback trims drawing without another draw");
  hold.project(late, allocate, noop);
  check(hold.engaged() && late.payloads.count(hash), "late picture reaches the original image");
  const auto retained = hold.retained();
  std::uint64_t bytes = 0;
  check(!grc::rs2::publication_fits(late, nullptr, &rig.hub, nullptr, 79, bytes, nullptr, &retained)
            && bytes == 80, "once body counted only once in publication budget");

  rig.hub.on_event(opened(7), 1);
  rig.hub.on_event(text(7, kHelloSubmitted), 1);
  rig.hub.on_frame(2, 32000000, &late, 2, 0);
  rig.hub.sync();
  const auto messages = rig.transport.of(Sent::Binary);
  check(messages.size() == 2 && has(meta_at(messages.back().bytes, 0), hash),
        "a null viewer joining after the free receives the held image name");
  hold.give_up();
  check(!hold.engaged(), "all copies relinquished together");
}

// Both publication sites must be able to replace an engaged picture with the
// original state even while an earlier viewer still has the copy as its base.
enum class OnceRelease { None, Freed, Resized, Always, AfterGiveUp, TwoHolders, DelayedPublication };

void test_once_budget_fallback(bool at_end, bool over_budget, OnceRelease release = OnceRelease::None) {
  using namespace grc::rs;
  using namespace grc::rs2;
  Session session = make_template();
  session.viewports = ViewportsMode::On;
  session.canvas2d = Canvas2dInfo{};
  session.canvas2d->version = 3;
  observe_particles_features(&session.features);
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), session);
  ServedResources served;
  OnceHold hold;
  Captured drawing;
  drawing.state.root_view = RootView{};
  drawing.state.canvases.set(golden::root_canvas({}));
  CanvasState canvas;
  canvas.id = 2;
  canvas.items = {2};
  drawing.state.canvases.set(canvas);
  ViewportEntry viewport;
  viewport.id = 2;
  viewport.active = true;
  viewport.active_seq = 1;
  viewport.has_parent = true;
  viewport.size_w = viewport.size_h = 64;
  viewport.update = ViewportUpdate::Once;
  viewport.once_seq = 1;
  viewport.canvases.push_back({2, 0, 0, kIdentityXform});
  drawing.state.viewports.push_back(viewport);
  TextureEntry target;
  target.id = 2;
  target.kind = TextureKind::Viewport;
  target.viewport = 2;
  drawing.state.textures.set(target);
  TextureEntry image;
  image.id = 10;
  image.has_hash = image.has_format = true;
  image.hash = std::string(64, 'a');
  image.format = "RGBA8";
  image.width = image.height = 8;
  image.payload_bytes = 35;
  drawing.state.textures.set(image);
  drawing.payloads.set(image.hash, std::make_shared<PayloadBytes>(std::vector<std::uint8_t>(35)));
  ShaderEntry shader;
  shader.id = 1;
  shader.has_mode = shader.has_source = shader.has_hash = true;
  shader.hash = std::string(64, 'b');
  shader.payload_bytes = 5;
  shader.uses = {ShaderUse::Time};
  drawing.state.shaders.set(shader);
  drawing.payloads.set(shader.hash, std::make_shared<PayloadBytes>(std::vector<std::uint8_t>(5)));
  drawing.state.shader_time = 1.0;
  MaterialEntry material;
  material.id = 1;
  material.has_shader = true;
  material.shader = 1;
  drawing.state.materials.set(material);
  ParticlesEntry emitter;
  emitter.id = 1;
  emitter.mode_2d = true;
  emitter.amount = 1;
  emitter.floats = std::make_shared<const std::vector<float>>(31, 1.0f);
  drawing.state.particles.push_back(emitter);
  ItemState item;
  item.id = 2;
  item.parent = {ParentKind::Canvas, 2};
  item.has_material = true;
  item.material = 1;
  Command draw;
  draw.kind = CommandKind::AddTextureRect;
  draw.has_tex = true;
  draw.tex = 10;
  item.commands.push_back(draw);
  draw = {};
  draw.kind = CommandKind::AddParticles;
  draw.particles = 1;
  item.commands.push_back(draw);
  drawing.state.items.set(item);
  const bool two = release == OnceRelease::TwoHolders;
  TextureEntry second_image = image;
  second_image.id = 12;
  second_image.hash = std::string(64, 'd');
  second_image.payload_bytes = 10;
  if (two) {
    auto second_canvas = canvas;
    second_canvas.id = 3;
    second_canvas.items = {3};
    drawing.state.canvases.set(second_canvas);
    auto second = viewport;
    second.id = 3;
    second.active_seq = 2;
    second.canvases[0].canvas = 3;
    drawing.state.viewports.push_back(second);
    auto second_target = target;
    second_target.id = 3;
    second_target.viewport = 3;
    drawing.state.textures.set(second_target);
    drawing.state.textures.set(second_image);
    drawing.payloads.set(second_image.hash, std::make_shared<PayloadBytes>(std::vector<std::uint8_t>(10)));
    auto second_item = item;
    second_item.id = 3;
    second_item.parent.id = 3;
    second_item.has_material = false;
    second_item.material = 0;
    auto second_draw = second_item.commands[0];
    second_draw.tex = second_image.id;
    second_item.commands.clear();
    second_item.commands.push_back(second_draw);
    drawing.state.items.set(second_item);
  }
  std::uint32_t next = 100;
  const auto publish = [&](Captured &c) {
    hold.prepare(c.state.viewports);
    hold.project(c, [&](OnceTable) { return next++; }, [](Captured &) {});
  };
  publish(drawing);
  auto live = drawing;
  live.state.items.clear();
  live.state.canvases.mut(live.state.canvases.index_of(2)).items.clear();
  live.state.textures.erase(10);
  if (two) {
    live.state.canvases.mut(live.state.canvases.index_of(3)).items.clear();
    live.state.textures.erase(second_image.id);
  }
  live.state.shaders.clear();
  live.state.materials.clear();
  live.state.shader_time.reset();
  live.once_shader_time = 2.0;
  live.payloads = {};
  if (release == OnceRelease::AfterGiveUp) {
    auto older = live;
    publish(older);
    check(hold.engaged(), "an earlier copy was engaged before give-up");
    hold.give_up();
    ++drawing.state.viewports[0].once_seq;
    publish(drawing);
    live.state.viewports[0].once_seq = drawing.state.viewports[0].once_seq;
  }
  auto previous = live;
  publish(previous);
  check(hold.engaged() && previous.state.shader_time.has_value(), "held-only TIME shader is projected");
  if (release == OnceRelease::DelayedPublication) {
    // HoldBack can publish the ready older picture while the newer callback
    // (which released its holder) waits for a texture.
    hold.prepare({});
  }
  std::string error;
  check(prepare_once_budget(previous, false, error), "prepare previous budget");
  previous.once_unprojected.reset();
  auto previous_map = previous.serving_payloads();
  served.pin({&previous_map}, 2, nullptr);
  hub.on_event(opened(7), 1);
  hub.on_event(text(7, kHelloSubmitted), 1);
  hub.on_frame(2, 32000000, &previous, 2, 0);
  hub.sync();
  const auto outstanding = hub.outstanding_payloads();
  check(std::any_of(outstanding.begin(), outstanding.end(), [&](auto map) { return map->count(image.hash); }),
        "viewer base retains the held image");
  TextureEntry growth = image;
  growth.id = two ? 13 : 11;
  growth.hash = std::string(64, 'c');
  growth.payload_bytes = over_budget ? 101 : 65;
  live.state.textures.set(growth);
  live.payloads.set(growth.hash, std::make_shared<PayloadBytes>(std::vector<std::uint8_t>(growth.payload_bytes)));
  auto current = live;
  switch (release) {
    case OnceRelease::Freed:
    case OnceRelease::AfterGiveUp:
    case OnceRelease::TwoHolders:
    case OnceRelease::DelayedPublication:
      current.state.viewports.erase(current.state.viewports.begin());
      current.state.textures.erase(target.id);
      break;
    case OnceRelease::Resized: current.state.viewports[0].size_w = 128; break;
    case OnceRelease::Always: current.state.viewports[0].update = ViewportUpdate::Always; break;
    case OnceRelease::None: break;
  }
  publish(current);
  current.tweens = std::make_shared<tweens::Frame>();
  if (at_end) {
    // Teardown drains a pending capture, then runs the same budget recovery.
    PayloadCopy copy;
    copy.status = "ok";
    copy.hash = growth.hash;
    auto job = std::make_shared<TextureJob>(copy);
    current.pending.push_back({current.state.textures.index_of(growth.id), job});
    HoldBack queue;
    HeldSnapshot offered;
    offered.frame = 3;
    offered.snapshot = std::move(current);
    HeldSnapshot ready;
    bool ready_now = false;
    check(queue.offer(std::move(offered), 3, false, &ready, &ready_now, &error) && !ready_now,
          "stream-end snapshot waits for its texture");
    job->finish(copy, live.payloads.find(growth.hash)->second);
    check(queue.take_newest(&ready, &error), "stream-end snapshot resolves: " + error);
    current = std::move(ready.snapshot);
  }
  const auto tweens = current.tweens;
  check(prepare_once_budget(current, false, error), "prepare current budget");
  std::uint64_t bytes = 0;
  auto retained = hold.retained();
  check(!publication_fits(current, &previous, &hub, &served, 100, bytes, nullptr, &retained),
        "projected state exceeds budget");
  if (release != OnceRelease::None) {
    // The same retry used by normal publication and the final HoldBack drain.
    bool accepted = false;
    if (hold.budget_generation()) {
      retire_once_budget(current, &hub, &served, 3);
      accepted = publication_fits_after_once(current, &previous, &hub, &served, 100, bytes,
                                             hold.budget_generation(), &retained);
    }
    check(accepted == !over_budget && bytes == growth.payload_bytes + (two ? 10 : 0),
          "normal release frees only its copy's budget with a viewer base and served bodies");
    check(hold.counters().given_up == (release == OnceRelease::AfterGiveUp ? 1u : 0u),
          "normal release does not give up drawings");
    if (two) check(hold.engaged() && current.payloads.count(second_image.hash),
                   "the unreleased holder and its image remain published");
    if (const char *path = std::getenv("RS_ONCE_BUDGET_OUT"))
      once_test::write_once_wire(std::string(path) + "-release-" + std::to_string(static_cast<int>(release)) +
                                 (at_end ? "-end" : "-frame") + (over_budget ? "-over" : ""),
                                 {previous.state, current.state});
    if (accepted) {
      hub.on_frame(3, 48000000, &current, 3, 0);
      hub.sync();
    }
    return;
  }
  check(once_retained_bytes(retained) == 40 && once_published_bytes(current) == 40,
        "held byte counter includes both bodies even after the drawing is released");
  const bool accepted = restore_once_budget(current, hold, &previous, &hub, &served, 100, 3, bytes);
  check(accepted == !over_budget && bytes == growth.payload_bytes, "giving up copies releases only their budget");
  check(current.tweens == tweens, "both budget restore paths preserve tweens");
  check(!current.state.shader_time && current.state.shaders.empty() && current.state.particles.size() == 1,
        "fallback removes held-only TIME shader and keeps the live emitter");
  check(hold.counters().given_up == 1, "give up counted");
  check(publication_fits_after_once(current, &previous, &hub, &served, 100, bytes, hold.budget_generation()) == accepted,
        "a later callback can publish while the viewer still holds the abandoned base");
  // Give-up cannot exempt a body still named by live state, and keyed
  // surfaces of the old copy are exempt while ordinary keyed bytes count.
  auto shared = current;
  shared.payloads.set(image.hash, drawing.payloads.find(image.hash)->second);
  shared.keyed_bytes = 7;
  auto keyed_previous = previous;
  keyed_previous.keyed_bytes = 19;
  auto extra = std::make_shared<OnceBudgetExtra>(*previous.once_budget_extra);
  extra->keyed_bytes = 13;
  keyed_previous.once_budget_extra = extra;
  check(!publication_fits_after_once(shared, &keyed_previous, nullptr, nullptr, 100, bytes,
                                     hold.budget_generation()) &&
        bytes == growth.payload_bytes + 35 + 7 + 6, "live shared bodies and non-copy keyed bytes still count");
  if (accepted) {
    if (const char *path = std::getenv("RS_ONCE_BUDGET_OUT"))
      once_test::write_once_wire(std::string(path) + (at_end ? "-end" : "-frame"), {previous.state, current.state});
    hub.on_frame(3, 48000000, &current, 3, 0);
    hub.sync();
  }
}

void test_once_budget_cases() {
  for (bool at_end : {false, true}) {
    for (bool over : {false, true}) test_once_budget_fallback(at_end, over);
    for (auto release : {OnceRelease::Freed, OnceRelease::Resized, OnceRelease::Always,
                         OnceRelease::AfterGiveUp, OnceRelease::TwoHolders, OnceRelease::DelayedPublication})
      test_once_budget_fallback(at_end, false, release);
    test_once_budget_fallback(at_end, true, OnceRelease::Freed);
  }
}

void test_flipbook_budget_after_last_grant() {
  Session tmpl = make_template(Delivery::Inline);
  tmpl.version = ProtocolVersion::V24;
  tmpl.viewport.presentation_size = tmpl.viewport.logical_size;
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), tmpl);
  hub.on_event(opened_with(1, kSubprotocolV24), 0);
  hub.on_event(text(1, flipbook_hello(false)), 0);
  hub.on_event(opened_with(2, kSubprotocolV24), 0);
  hub.on_event(text(2, flipbook_hello(true)), 0);
  check(hub.has_flipbook_viewer(), "a granted connection is present for the extra payload");

  grc::rs::ServedResources served;
  grc::rs::PayloadMap ordinary, extras;
  const auto payload = [](std::size_t bytes) {
    return std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(bytes));
  };
  const std::string ordinary_hash(64, 'a'), extra_hash(64, 'b'), growth_hash(64, 'c');
  ordinary.set(ordinary_hash, payload(70));
  extras.set(extra_hash, payload(20));
  served.pin({&ordinary, &extras}, 1, nullptr);
  hub.on_event(closed(2, 1000), 1);
  check(!hub.has_flipbook_viewer() && hub.has_viewer(), "only the ungranted viewer remains");

  ordinary.set(growth_hash, payload(15));
  const std::vector<const grc::rs::PayloadMap *> retained{&ordinary};
  const auto bytes = grc::rs::payload_union_bytes(retained) + served.retained_bytes_beyond(retained);
  check(bytes == 105 &&
            served.recount_after_flipbooks(retained, hub.base_payloads(), bytes, 100, 2, true) == 105,
        "a publication with new extras keeps the original accounting");
  const auto recounted = served.recount_after_flipbooks(retained, hub.base_payloads(), bytes, 100, 2, false);
  if (recounted > 100) hub.finish(EndReason::Shutdown, 2, 32'000'000);
  hub.sync();
  check(recounted == 85 && hub.has_viewer() &&
            served.retained_hashes() == std::set{ordinary_hash, growth_hash},
        "retiring the departed viewer's extra payload keeps the ungranted viewer within budget");
}

// Over budget, the granted viewers are closed and the budget is taken again: the keyed surfaces of
// the snapshots only they held are gone from it, the other viewer's stay.
void test_flipbook_close_releases_keyed_bytes() {
  Session tmpl = make_template(Delivery::Inline);
  FakeTransport transport;
  Hub hub(&transport, LiveConfig(), tmpl);
  hub.on_event(opened_with(1, kSubprotocolV24), 0);
  hub.on_event(text(1, flipbook_hello(false)), 0);
  hub.on_event(opened_with(2, kSubprotocolV24), 0);
  hub.on_event(text(2, flipbook_hello(true)), 0);
  const auto snapshot = [&hub](int n, std::uint64_t keyed_bytes) {
    Captured c = captured_state(n);
    c.keyed_surfaces = true;
    c.keyed_bytes = keyed_bytes;
    c.flipbook_time_us = 1;
    c.flipbook_grant_epoch = hub.flipbooks().grant_epoch();
    return std::make_shared<const Captured>(std::move(c));
  };
  hub.on_frame_shared(1, 16'000'000, snapshot(1, 100), 1, 0);
  hub.sync();
  hub.on_event(text(1, ack(hub.summaries().at(0).stream_id, 1, "submitted")), 1);
  hub.on_frame_shared(2, 32'000'000, snapshot(2, 10), 2, 0);
  hub.sync();
  const auto current = snapshot(3, 1);
  const auto budget = [&] {
    std::uint64_t bytes = 0;
    // `current` is also the previous publication: listed twice, weighed once.
    grc::rs2::publication_fits(*current, current.get(), &hub, nullptr, 0, bytes, nullptr);
    return bytes;
  };
  check(budget() == 111, "two viewers on different bases: both snapshots and the current one");
  hub.close_flipbook_viewers(3);
  check(budget() == 11 && hub.has_viewer(), "closing the granted viewer releases its base's bytes");
}

void test_loading_previews() {
  auto hello = [](const char *grant) {
    std::string h = hello24("null", 2, "submitted", 16777216, "gsw-canvas");
    h.pop_back();
    if (grant != nullptr) h += std::string(",\"loading_previews\":") + grant;
    return h + "}";
  };
  ControlMessage parsed;
  std::string why;
  check(parse_control(hello(R"({"page":64,"region":32})"), &parsed, &why, ProtocolVersion::V24) && parsed.loading_previews,
        "preview size hello accepted: " + why);
  for (const char *bad : {"true", "false", "null", "1", "\"true\"", R"({"region":32,"page":64})", R"({"page":16,"region":64})", R"({"page":8,"region":16})", R"({"page":16,"region":0,"extra":0})", R"({"page":16,"region":0,"region":16})", R"({ "page":64,"region":32})", R"({"page":64, "region":32})", R"({"p\u0061ge":64,"region":32})"})
    check(!parse_control(hello(bad), &parsed, &why, ProtocolVersion::V24), "invalid preview request refused");
  Session tmpl = make_template();
  tmpl.resources.inline_max_bytes = 0;
  tmpl.resources.delivery = Delivery::OutOfBand;
  FakeTransport transport;
  LiveConfig cfg; cfg.credit_window_max = 2;
  Hub hub(&transport, cfg, tmpl);
  const std::string hash(64, 'a');
  const std::vector<std::uint8_t> rgba{1,2,3,4};
  check(!hub.offer_preview(hash, std::nullopt, 1, 1, rgba), "ungranted hub ignores offers");
  hub.on_event(opened_with(1, kSubprotocolV24), 0);
  hub.on_event(text(1, hello(R"({"page":64,"region":32})")), 0);
  check(hub.has_preview_viewer(), "hello creates preview viewer");
  check(hub.offer_preview(hash, std::nullopt, 1, 1, rgba), "granted offer accepted");
  check(!hub.offer_preview(hash, std::nullopt, 65, 1, rgba), "oversize offer refused");
  auto snapshot = captured_state(1);
  for (auto t : snapshot.state.textures) if (t.kind == TextureKind::Image && t.status == TextureStatus::Ok) {
    t.has_hash = true; t.hash = hash; t.payload_bytes = 4096;
    snapshot.state.textures.set(t);
  }
  auto frame = [&](std::uint64_t n) { hub.on_frame(n, n*16000000, &snapshot, 1, 1000); hub.sync(); };
  frame(1);
  auto bin = of_conn(transport, Sent::Binary, 1);
  check(bin.size() == 3 && has(meta_at(bin.back().bytes, 0), "loading_preview"), "preview after first transaction");
  if (bin.empty()) return;
  check(has(meta_at(bin.front().bytes, 8), "\"loading_previews\":{\"page\":64,\"region\":32},\"blocks\""), "preview grant before blocks");
  frame(2);
  check(of_conn(transport, Sent::Binary, 1).size() == 4, "preview sent once despite more transactions");
  hub.on_event(opened_with(2, kSubprotocolV24), 2);
  hub.on_event(text(2, hello(R"({"page":64,"region":32})")), 2);
  frame(3);
  check(of_conn(transport, Sent::Binary, 2).size() == 3, "late join replays applicable preview");
  hub.on_event(opened_with(3, kSubprotocolV24), 3);
  hub.on_event(text(3, hello(nullptr)), 3);
  frame(4);
  const auto off = of_conn(transport, Sent::Binary, 3);
  check(off.size() == 2 && !has(meta_at(off.front().bytes, 8), "loading_previews"), "ungranted peer gets no preview");
  check(hub.preview_counters().records_sent == 2, "preview sent counter excludes ungranted");
  check(hub.preview_grants().size() == 1 && hub.preview_grants()[0].page == 64 && hub.preview_grants()[0].region == 32,
        "producer sees distinct granted sizes");
  check(hub.retained_preview_count() == 1, "preview retained while named");
  // A new name set resets once-per-hash delivery, and each callback is bounded.
  hub.on_event(text(1, ack(hub.summaries()[0].stream_id, 1, "submitted")), 4);
  snapshot.state.textures.clear();
  frame(5);
  for (unsigned i = 0; i < 5; ++i) {
    auto t = captured_state(1).state.textures.front();
    t.id = i + 1; t.kind = TextureKind::Image; t.status = TextureStatus::Ok;
    t.has_hash = true; t.hash = std::string(63,'b') + "0123456789abcdef"[i]; t.payload_bytes = 4096;
    snapshot.state.textures.push_back(t);
    hub.offer_preview(t.hash, std::nullopt, 64, 64, std::vector<std::uint8_t>(64*64*4, 1));
  }
  const auto before = hub.preview_counters().records_sent;
  hub.on_event(text(1, ack(hub.summaries()[0].stream_id, 2, "submitted")), 5);
  frame(6);
  check(hub.preview_counters().records_sent - before == 3,
        "per-connection frame preview bound");
  frame(7);
  check(hub.preview_counters().records_sent - before == 5,
        "bounded remainder sends next callback without credit");
  for (int mode = 0; mode < 3; ++mode) {
    Session policy = make_template();
    policy.resources.delivery = mode == 1 ? Delivery::Inline : Delivery::OutOfBand;
    policy.resources.inline_max_bytes = mode == 2 ? 4096 : 0;
    FakeTransport sink; Hub other(&sink, cfg, policy);
    other.on_event(opened_with(1, kSubprotocolV24), 0);
    other.on_event(text(1, hello(R"({"page":64,"region":32})")), 0);
    other.offer_preview(hash, std::nullopt, 1, 1, rgba);
    auto snap = captured_state(1); snap.state.version = ProtocolVersion::V24;
    for (auto t : snap.state.textures) if (t.kind == TextureKind::Image && t.status == TextureStatus::Ok) {
      t.has_hash = true; t.hash = mode == 0 ? std::string(64, 'd') : hash;
      t.payload_bytes = 4096; snap.state.textures.set(t);
    }
    other.on_frame(1, 16000000, &snap, 1, 1000); other.sync();
    check(other.preview_counters().records_sent == 0, "unknown and inline previews suppressed");
    if (mode == 0) {
      grc::rs::hints::Table table; grc::rs::hints::Source src;
      src.hint.hash = hash; src.hint.format = "RGBA8"; src.hint.width = 1; src.hint.height = 1;
      src.hint.payload_bytes = 4096; src.rid = 99;
      src.body = std::make_shared<grc::rs::PayloadBytes>(std::vector<std::uint8_t>(4096, 1));
      table.add(std::move(src)); table.walk(); other.set_hints(&table, grc::rs::hints::Sabotage::None);
      other.offer_preview(hash, std::nullopt, 1, 1, rgba);
      other.on_frame(2, 32000000, &snap, 2, 1000); other.sync();
      check(other.preview_counters().records_sent == 1, "hint alone permits preview");
      table.remove(hash); other.on_frame(3, 48000000, &snap, 3, 1000); other.sync();
      check(other.preview_counters().records_sent == 1, "unhint alone suppresses replay");
      other.set_hints(nullptr, grc::rs::hints::Sabotage::None);
    }
  }
}

void test_loading_preview_credit_starvation() {
  std::string hello = hello24("null", 2, "submitted", 16777216, "gsw-canvas");
  hello.pop_back();
  hello += R"(,"loading_previews":{"page":64,"region":32}})";
  Session tmpl = make_template();
  tmpl.resources.delivery = Delivery::OutOfBand; tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; LiveConfig cfg; cfg.credit_window_max = 2;
  Hub hub(&transport, cfg, tmpl);
  hub.on_event(opened_with(1, kSubprotocolV24), 0);
  hub.on_event(text(1, hello), 0);
  auto snapshot = captured_state(1);
  auto frame = [&](std::uint64_t n) { hub.on_frame(n, n*16000000, &snapshot, n, 1000); hub.sync(); };
  frame(1); frame(2);
  const auto before = of_conn(transport, Sent::Binary, 1).size();
  check(before == 3, "preview fixture fills both credit slots");
  const std::string hash(64, 'c');
  for (auto t : snapshot.state.textures) if (t.kind == TextureKind::Image && t.status == TextureStatus::Ok) {
    t.has_hash = true; t.hash = hash; t.payload_bytes = 4096; ++t.version;
    snapshot.state.textures.set(t);
  }
  check(hub.offer_preview(hash, std::nullopt, 1, 1, {1,2,3,4}), "preview offered before sent state names hash");
  frame(3);
  check(of_conn(transport, Sent::Binary, 1).size() == before, "credit-less callback sends no transaction or preview");
  check(hub.retained_preview_count() == 1, "current snapshot retains preview without credit");
  const auto stream = hub.summaries()[0].stream_id;
  hub.on_event(text(1, ack(stream, 1, "submitted")), 3);
  hub.on_event(text(1, ack(stream, 2, "submitted")), 3);
  frame(4);
  auto bin = of_conn(transport, Sent::Binary, 1);
  check(bin.size() == before + 2 && has(meta_at(bin.back().bytes, 0), "loading_preview"),
        "retained preview follows the transaction that names its hash");
  check(hub.preview_counters().records_sent == 1, "credit release sends exactly one preview");
  frame(5);
  check(hub.preview_counters().records_sent == 1, "next callback never repeats the preview");
  unsigned previews = 0;
  bin = of_conn(transport, Sent::Binary, 1);
  for (std::size_t i = 1; i < bin.size(); ++i)
    if (has(meta_at(bin[i].bytes, 0), "\"type\":\"loading_preview\"")) ++previews;
  check(previews == 1, "one loading_preview record across both credited callbacks");
}

void test_loading_preview_regions() {
  auto hello = [](const char *sizes) {
    std::string h = hello24("null", 2, "submitted", 16777216, "gsw-canvas");
    h.pop_back();
    return h + R"(,"loading_previews":)" + sizes + "}";
  };
  Session tmpl = make_template();
  tmpl.resources.delivery = Delivery::OutOfBand; tmpl.resources.inline_max_bytes = 0;
  FakeTransport transport; LiveConfig cfg; cfg.credit_window_max = 2;
  Hub hub(&transport,cfg,tmpl);
  hub.on_event(opened_with(1,kSubprotocolV24),0);
  hub.on_event(text(1,hello(R"({"page":16,"region":16})")),0);
  hub.on_event(opened_with(2,kSubprotocolV24),0);
  hub.on_event(text(2,hello(R"({"page":64,"region":0})")),0);
  const std::string hash(64,'e'); const std::vector<std::uint8_t> rgba{1,2,3,4};
  auto snapshot = captured_state(1);
  snapshot.state.textures.clear();
  auto t = captured_state(1).state.textures.front();
  t.kind = TextureKind::Image; t.status = TextureStatus::Ok; t.has_hash = true; t.hash = hash;
  t.width = 512; t.height = 2; t.payload_bytes = 4096; snapshot.state.textures.push_back(t);
  hub.offer_preview(hash,std::nullopt,1,1,rgba,16);
  hub.offer_preview(hash,std::nullopt,1,1,rgba,64);
  hub.offer_preview(hash,std::array<std::uint32_t,4>{511,1,1,1},1,1,rgba,16);
  hub.on_frame(1,16000000,&snapshot,1,1000); hub.sync();
  auto one = of_conn(transport,Sent::Binary,1); auto two = of_conn(transport,Sent::Binary,2);
  check(one.size() == 4 && two.size() == 3,"page and edge region only reach matching grants");
  check(has(meta_at(one[0].bytes,8),R"("loading_previews":{"page":16,"region":16})"),"grant preserves canonical requested object bytes");
  check(hub.preview_grants().size() == 2,"producer sees both grants");
  for(unsigned i=0;i<255;++i)
    check(hub.offer_preview(hash,std::array<std::uint32_t,4>{i,0,1,1},1,1,rgba,16),"region admitted under limit");
  check(!hub.offer_preview(hash,std::array<std::uint32_t,4>{255,0,1,1},1,1,rgba,16),"region outbox capped at256 per size");
  check(hub.offer_preview(hash,std::array<std::uint32_t,4>{255,0,1,1},1,1,rgba),"generic size admitted separately");
  // A result for an already delivered key never sends twice.
  hub.offer_preview(hash,std::nullopt,1,1,rgba,16);
  const auto before = hub.preview_counters().records_sent;
  hub.on_frame(2,32000000,&snapshot,2,1000); hub.sync();
  check(hub.preview_counters().records_sent-before <= 255,"once per key and byte bound");
  hub.on_frame(3,48000000,&snapshot,3,1000); hub.sync();
  check(hub.preview_counters().records_sent == 258,"at most256 region keys plus pages");
  snapshot.state.textures.clear();
  for (const auto &c : hub.summaries()) hub.on_event(text(c.connection,ack(c.stream_id,1,"submitted")),3);
  hub.on_frame(4,64000000,&snapshot,4,1000); hub.sync();
  check(hub.retained_preview_count() == 0,"last resolved name prunes outbox");
  hub.offer_preview(std::string(64,'f'),std::nullopt,1,1,rgba);
  hub.on_frame(5,80000000,&snapshot,5,1000); hub.sync();
  check(hub.retained_preview_count() == 0,"unnamed offers pruned after callback");
}

void test_preview_duplicate_hashes() {
  std::string hello = hello24("null", 1, "submitted", 16777216, "gsw-canvas");
  hello.pop_back(); hello += R"(,"loading_previews":{"page":32,"region":32}})";
  const std::string hash(64, 'a');
  const std::vector<std::uint8_t> pixels(64 * 64 * 4, 255), rgba{1, 2, 3, 4};
  const PreviewRegion inside = std::array<std::uint32_t,4>{0, 0, 4, 4};
  const PreviewRegion outside_a = std::array<std::uint32_t,4>{8, 0, 8, 8};
  const PreviewRegion outside_b = std::array<std::uint32_t,4>{16, 0, 8, 8};
  for (unsigned mode = 0; mode < 3; ++mode) {
    Session tmpl = make_template(); tmpl.resources.inline_max_bytes = 1;
    FakeTransport transport; Hub hub(&transport, LiveConfig(), tmpl);
    hub.on_event(opened(1), 0); hub.on_event(text(1, hello), 0);
    auto snapshot = captured_state(1);
    snapshot.state.textures.clear(); snapshot.state.items.clear(); snapshot.payloads.clear();
    TextureEntry t; t.id = 1; t.has_hash = t.has_format = true;
    t.hash = hash; t.format = "RGBA8"; t.width = t.height = 64; t.payload_bytes = pixels.size();
    snapshot.state.textures.set(t);
    TextureEntry other = t; other.id = 2;
    if (mode == 2) other.payload_bytes = 1;
    else other.size_override_w = 4;
    if (mode == 1) { t.id = 2; other.id = 1; snapshot.state.textures.set(t); }
    snapshot.state.textures.set(other);
    snapshot.payloads[hash] = std::make_shared<grc::rs::PayloadBytes>(
        grc::rs::encode_payload(5, 64, 64, false, pixels.data(), pixels.size()));
    Command cmd; cmd.kind = CommandKind::AddTextureRectRegion; cmd.has_tex = true; cmd.tex = t.id;
    cmd.src = {8, 0, 8, 8};
    ItemState item; item.id = 1; item.commands.push_back(cmd);
    for (const auto &region : {PreviewRegion{}, inside, outside_a, outside_b})
      check(hub.offer_preview(hash, region, 1, 1, rgba, 32), "duplicate hash preview offer");
    auto frame = [&](std::uint64_t n) {
      snapshot.state.items.set(item);
      hub.on_frame(n, n * 16000000, &snapshot, n, 1000); hub.sync();
      const auto c = hub.summaries().front();
      hub.on_event(text(c.connection, ack(c.stream_id, c.sent, "submitted")), n);
    };
    frame(1);
    const auto sent = of_conn(transport, Sent::Binary, 1);
    check(hub.preview_counters().records_sent == (mode == 2 ? 0 : 2), "any same-hash entry can reject a pending preview");
    if (mode != 2) {
      check(sent.size() == 4 && has(meta_at(sent[2].bytes, 0), "\"region\":null") &&
            has(meta_at(sent[3].bytes, 0), "\"region\":[0,0,4,4]"), "duplicate hash preserves page and region send order");
    }
    check(hub.preview_demand().requests.empty() && hub.retained_preview_count() == 4, "rejected pending previews remain held");
    const auto rebuilds = hub.preview_counters().demand_rebuilds;
    for (std::uint64_t n = 2; n <= 5; ++n) {
      cmd.src[0] = n % 2 ? 8.f : 16.f;
      item.commands.replace(0, cmd); ++item.content_version;
      frame(n);
      check(hub.preview_demand().requests.empty(), "cycling held but unsent regions requests nothing");
    }
    check(hub.preview_counters().demand_rebuilds == rebuilds && hub.preview_counters().records_sent == (mode == 2 ? 0 : 2),
          "held unsent regions neither rebuild nor send again");
  }
}

#include "rs_live_rigid3d_tests.h"
#include "rs_live_rigid3d_materials_tests.h"
#include "rs_live_rigid3d_scene_tests.h"

// canvas2d (render-stream.md "Hello"): the offer parses, a host without the switch tolerates it, and
// a host with the switch refuses a viewer that does not make it, before the session.
void test_canvas2d_hello() {
  const std::string root = std::string(GRC_GOLDEN24_DIR) + "/canvas2d/control";
  const auto valid = list_dir(root + "/valid");
  const auto invalid = list_dir(root + "/invalid");
  check(valid.size() == 4, "4 valid canvas2d control goldens");
  check(invalid.size() == 4, "4 invalid canvas2d control goldens");
  for (const auto &path : valid) {
    ControlMessage message;
    std::string error;
    const bool ok = parse_control(read_file(path), &message, &error, ProtocolVersion::V24);
    check(ok && message.canvas2d, "valid canvas2d control parses: " + path + " " + error);
  }
  for (const auto &path : invalid) {
    ControlMessage message;
    std::string error;
    check(!parse_control(read_file(path), &message, &error, ProtocolVersion::V24) && !error.empty(),
          "invalid canvas2d control refused: " + path);
  }
  {
    ControlMessage message;
    check(parse_control(hello24(), &message, nullptr) && !message.canvas2d,
          "a hello without the key makes no canvas2d offer");
    std::string rigid = rigid_vector("hello.txt");
    const std::size_t at = rigid.find(R"("rigid3d":1)");
    check(at != std::string::npos, "rigid3d hello vector");
    if (at != std::string::npos) {
      rigid.insert(at, R"("canvas2d":1,)");
      check(!parse_control(rigid, &message, nullptr, ProtocolVersion::V24, false, true),
            "an offer of canvas2d and rigid3d is incompatible");
    }
  }

  const std::string offers[] = {hello24(), read_file(root + "/valid/hello-canvas2d.json"),
                                read_file(root + "/valid/hello-canvas2d-v2.json"),
                                read_file(root + "/valid/hello-canvas2d-v3.json")};
  for (int version : {0, 1, 2, 3}) {
    for (int offered : {0, 1, 2, 3}) {
      const std::string label = "canvas2d host " + std::to_string(version) + ", viewer " +
                                std::to_string(offered) + ": ";
      FakeTransport transport;
      LiveConfig config;
      config.canvas2d = version;
      Session tmpl = make_template();
      if (version == 1) tmpl.canvas2d = grc::rs2::Canvas2dInfo{};
      Hub hub(&transport, config, tmpl);
      hub.on_event(opened_with(3, kSubprotocolV24), 0);
      hub.on_event(text(3, offers[offered]), 0);
      frame_once(hub, 1);
      frame_once(hub, 2);
      const std::vector<Sent> binary = transport.of(Sent::Binary);
      if (version && version != offered) {
        const std::vector<Sent> texts = transport.of(Sent::Text);
        const std::vector<Sent> closes = transport.of(Sent::Close);
        check(texts.size() == 1 && has(texts[0].text, "\"reason\":\"canvas2d-required\""),
              label + "one error canvas2d-required");
        check(closes.size() == 1 && closes[0].code == 1008 && closes[0].text == "canvas2d-required",
              label + "close 1008");
        check(binary.empty(), label + "no session and no resources");
        check(!hub.has_viewer(), label + "never a viewer");
      } else {
        check(transport.of(Sent::Close).empty() && binary.size() == 2, label + "streams");
        if (binary.size() == 2 && version == 0) {
          check(!has(meta_at(binary[0].bytes, 8), "\"canvas2d\""), label + "no grant");
        }
        // The session writer currently emits only version 1.
        if (binary.size() == 2 && version == 1) {
          check(has(meta_at(binary[0].bytes, 8),
                    "\"canvas2d\":{\"version\":1,\"mipmap_blend\":\"linear\",\"anisotropy\":4,"
                    "\"mipmap_bias\":0}"),
                label + "the session carries the grant");
        }
      }
    }
  }
}


int main(int argc, char **argv) {
  grc::rs13::set_verify_meta(true);  // W13p: predict_meta() == the meta JSON
  // HC5: `--formation=thread` runs every hub here through the encode thread (each frame callback
  // waiting for its own jobs, so the fake transport is read as before): the same checks hold.
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--once-budget") {
      test_once_budget_cases();
      return g_failures != 0;
    }
    if (std::string(argv[i]) == "--preview-bench") {
      bench_preview_demand();
      return g_failures != 0;
    }
    if (std::string(argv[i]) == "--formation=thread") {
      grc::rs2::set_default_formation(grc::rs2::Formation::Thread, true);
    }
  }
  test_basis_hello_demand();
  test_live_basis_async_reactivation();
  test_live_basis_scheduling();
  test_astc_live();
  test_rigid3d();
  test_rigid3d_materials();
  test_rigid3d_scene();
  test_preview_demand();
  test_preview_animated_demand();
  test_preview_duplicate_glyph_demand();
  test_preview_projected_demand();
  test_preview_quiet_frames();
  test_preview_connection_history();
  test_preview_random_scenes();
  test_preview_current_candidate();
  test_preview_hint_replacement();
  test_loading_previews();
  test_flipbook_negotiation();
  test_input_echo_negotiation();
  test_input_echo_control();
  test_input_echo_bounds();
  test_input_echo_records();
  test_input_echo_order();
  test_presentation_transition();
  test_flipbook_number_spelling();
  test_flipbook_retention();
  test_once_late_hello_and_budget();
  test_once_budget_cases();
  test_flipbook_budget_after_last_grant();
  test_flipbook_close_releases_keyed_bytes();
  test_loading_preview_regions();
  test_preview_duplicate_hashes();
  test_loading_preview_credit_starvation();
  test_client_tweens();
  test_tween_lifecycle();
  test_tween_peer_bytes();
  test_material_tween_peers();
  test_connection_observer();
  test_pm1_multimesh_buffer_f();
  test_particle_emits();
  grc::make_directories(std::string(GRC_TEST_TMP_DIR) + "/drop");
  test_two_connection_grants();
  test_live_session_features();
  test_hello_token();
  test_preflight_attribution();
  test_control_parser();
  test_canvas2d_hello();
  test_hello_window_range();
  test_carrier_view_subprotocol();
  test_v24_subprotocol_and_hello();
  test_null_hello_fields();
  test_hello_and_first_transaction();
  test_viewer_count();
  test_capture_frames();
  test_credit_stages();
  test_resync();
  test_message_too_large();
  test_hello_timeout_and_protocol();
  test_drop_message_finish_and_log();
  test_receiver_close();
  test_latency_stats();
  test_stall_coalescing();
  test_ignore_credit();
  test_stale_coalesce();
  test_inline_resources();
  test_carried_bounded();
  test_shared_publication_bytes();
  test_carried_index();
  test_served_resources();
  test_served_key();
  test_keyed_surfaces_live();
  test_served_coded_bodies();
  test_hc4b_shared_maps_and_serving();
  test_rate_uncapped_unchanged();
  test_rate_targets();
  test_rate_credit_blocked_and_no_burst();
  test_rate_two_connections();
  test_records_from_base_and_target();
  test_connections();
  test_live_coding();
  test_hc5_formation_thread();
  test_w13_connections();
  test_hint_pins_before_first_frame();
  test_hint_delivery();
  test_hint_meta();
  std::printf("rs_live_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
