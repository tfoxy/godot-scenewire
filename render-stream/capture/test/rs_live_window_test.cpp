// Credit window tests for the live hub (src/rs_live.cpp).
//
// 1. Window-1 identity. Seeded scenarios drive the hub at credit window 1 through a modelled
//    receiver (acks at every stage with random delays and stalls, stale and foreign acks,
//    resyncs, inline and out-of-band payloads, rate control, two connections, and the
//    drop-message, ignore-credit and stale-coalesce sabotages), and write a transcript of every
//    observable output: each message the transport was handed (record metas and body digests),
//    each close, the pins after every frame, the live logs and taps, and the live summary. Stream
//    ids are random and the end record carries wall-clock encode costs, so both are normalized;
//    nothing else is. test/golden/live-window1-transcripts.txt pins the protocol 24 transcripts.
//    GRC_WRITE_TRANSCRIPTS=1 prints the current digests instead of comparing (to record them).
// 2. Window 2: the grant, two in flight, the window's credit per seq, a resync of the
//    earlier seq discarding the later one, pins over every in-flight transaction, the receiver
//    applying both in one frame, and the window-overrun sabotage.
// 3. Windows 4 and 8: pinned seeded transcripts, RTT adaptation at several host cadences,
//    shrinkage below the outstanding count, stale repetition and both LF1 hold phases.
// Driven through a fake transport: no socket, no engine.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "report.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs2_golden_states.h"
#include "rs2_snapshot.h"
#include "rs_gate8_policy.h"
#include "rs_live.h"
#include "rs_publish.h"
#include "rs_resource_store.h"
#include "rs_sha256.h"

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
  std::vector<Sent> sent;
  std::uint64_t queued = 0;
};

// ----------------------------------------------------------------- record helpers

std::uint32_t u32le(const std::vector<std::uint8_t> &b, std::size_t at) {
  return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8) |
         (static_cast<std::uint32_t>(b[at + 2]) << 16) |
         (static_cast<std::uint32_t>(b[at + 3]) << 24);
}

struct Record {
  std::string meta;
  std::string body_sha;
};

// Records from `at` to the end of `b` (each: u32 length, u32 meta length, meta, body).
std::vector<Record> records_from(const std::vector<std::uint8_t> &b, std::size_t at) {
  std::vector<Record> out;
  while (at + 8 <= b.size()) {
    const std::uint32_t len = u32le(b, at);
    const std::uint32_t meta_len = u32le(b, at + 4);
    if (at + 4 + len > b.size() || 4 + meta_len > len) {
      out.push_back(Record{"<truncated>", ""});
      break;
    }
    Record r;
    r.meta.assign(b.begin() + static_cast<std::ptrdiff_t>(at + 8),
                  b.begin() + static_cast<std::ptrdiff_t>(at + 8 + meta_len));
    r.body_sha = grc::sha256_hex(b.data() + at + 8 + meta_len, len - 4 - meta_len);
    out.push_back(r);
    at += 4 + len;
  }
  return out;
}

bool starts_with_magic(const std::vector<std::uint8_t> &b) {
  static const auto expected = magic(ProtocolVersion::V24);
  return b.size() >= expected.size() && std::equal(expected.begin(), expected.end(), b.begin());
}

std::vector<Record> message_records(const std::vector<std::uint8_t> &b) {
  return records_from(b, starts_with_magic(b) ? 8 : 0);
}

std::uint64_t meta_seq(const std::string &meta) {
  static const std::regex kSeq(R"("seq":(\d+))");
  std::smatch m;
  return std::regex_search(meta, m, kSeq) ? std::stoull(m[1].str()) : 0;
}

bool has(const std::string &text, const std::string &needle) {
  return text.find(needle) != std::string::npos;
}

std::string read_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

LiveEvent opened(std::uint32_t conn, const std::string &subprotocol, std::uint64_t t_ns) {
  LiveEvent e;
  e.kind = LiveEvent::Opened;
  e.conn = conn;
  e.t_ns = t_ns;
  e.subprotocol = subprotocol;
  return e;
}
LiveEvent text(std::uint32_t conn, const std::string &message, std::uint64_t t_ns) {
  LiveEvent e;
  e.kind = LiveEvent::Text;
  e.conn = conn;
  e.text = message;
  e.t_ns = t_ns;
  return e;
}
LiveEvent closed(std::uint32_t conn, std::uint16_t code, std::uint64_t t_ns) {
  LiveEvent e;
  e.kind = LiveEvent::Closed;
  e.conn = conn;
  e.code = code;
  e.reason = "bye";
  e.t_ns = t_ns;
  return e;
}

std::string ack(const std::string &stream_id, std::uint64_t seq, const char *stage,
                std::uint64_t t_us) {
  return std::string(R"({"type":"ack","stream_id":")") + stream_id + R"(","seq":)" +
         std::to_string(seq) + R"(,"stage":")" + stage + R"(","t_us":)" + std::to_string(t_us) +
         "}";
}
std::string resync(const std::string &stream_id, std::uint64_t seq) {
  return std::string(R"({"type":"resync","stream_id":")") + stream_id + R"(","seq":)" +
         std::to_string(seq) + R"(,"reason":"test"})";
}

std::string hello(const char *stage, int window) {
  return std::string(R"({"type":"hello","protocol":"render-stream/24","receiver":"native","receiver_kind":"native","credit_stage":")") +
         stage + R"(","credit_window":)" + std::to_string(window) +
         R"(,"inbound_buffer_bytes":16777216,"token":null,"manifest_sha256":null,"presentation_backing_w":640,"presentation_backing_h":360,"presentation_css_w":640,"presentation_css_h":360,"dpr_milli":1000,"texture_encodings":"block,decoded","gpu_formats":"s3tc,bptc,rgtc"})";
}

Session make_template(Delivery delivery) {
  Session tmpl = golden::golden_session(Encoding::Full, std::string(), golden::kFullSessionId,
                                        delivery);
  tmpl.stream = StreamInfo();
  tmpl.version = ProtocolVersion::V24;
  return tmpl;
}

// Golden state n (1..8), optionally with bodies for its available image textures.
Captured state_at(int n, bool payloads) {
  Captured c;
  c.state = golden::state(n);
  c.state.version = ProtocolVersion::V24;
  if (payloads) {
    for (const TextureEntry &t : c.state.textures) {
      if (t.kind == TextureKind::Image && t.status == TextureStatus::Ok && t.has_hash) {
        c.payloads[t.hash] = std::make_shared<grc::rs::PayloadBytes>(
            std::vector<std::uint8_t>(t.payload_bytes, static_cast<std::uint8_t>(t.id)));
      }
    }
  }
  return c;
}

// A tiny deterministic generator (the transcripts must not depend on the standard library's).
struct Lcg {
  std::uint64_t s;
  explicit Lcg(std::uint64_t seed) : s(seed * 6364136223846793005ULL + 1442695040888963407ULL) {}
  std::uint32_t next() {
    s = s * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<std::uint32_t>(s >> 33);
  }
  // 0 .. n-1
  std::uint32_t below(std::uint32_t n) { return n == 0 ? 0 : next() % n; }
  bool one_in(std::uint32_t n) { return below(n) == 0; }
};

constexpr std::uint64_t kHostPeriodNs = 16666667ULL;

// ----------------------------------------------------------------- the modelled receiver

struct ConnSpec {
  const char *stage = "submitted";
  int window = 1;
  std::uint64_t open_frame = 1;
  std::uint64_t hello_frame = 2;  // 0: never sends a hello
  std::uint64_t close_frame = 0;  // the receiver closes at this frame (0: at the end)
};

// The legacy window-1 transcripts pin window 1 explicitly, independent of the host default.
LiveConfig window1_config() {
  LiveConfig config;
  config.credit_window_max = 1;
  return config;
}

struct Scenario {
  std::string name;
  std::uint64_t seed = 1;
  LiveConfig config = window1_config();
  Delivery delivery = Delivery::OutOfBand;
  bool payloads = false;
  int frames = 240;
  std::vector<ConnSpec> conns;
  // Receiver timing: each received transaction is applied after 0..max_delay frames (a stall
  // window adds `stall_frames`), then submitted one frame later.
  std::uint32_t max_delay = 2;
  std::uint64_t stall_from = 0;
  std::uint64_t stall_frames = 0;
  // Per-received-transaction odds (1 in N; 0: never).
  std::uint32_t resync_odds = 0;
  std::uint32_t stale_odds = 0;
  std::uint32_t foreign_odds = 0;
  // The receiver applies every queued transaction at its apply frame and acks each (window 2).
  std::uint64_t queued_bytes_mod = 0;
};

struct ModelConn {
  ConnSpec spec;
  std::uint32_t id = 0;
  std::string sid;
  std::size_t seen = 0;  // transport messages examined
  bool awaiting_full = false;
  bool closed = false;
  // frame -> control texts due at that frame
  std::multimap<std::uint64_t, std::string> due;
  std::uint64_t last_received = 0;
  std::uint64_t next_apply_frame = 0;  // applies stay in order
};

std::string scrub(std::string text, const std::vector<std::string> &sids) {
  for (std::size_t i = 0; i < sids.size(); ++i) {
    if (sids[i].empty()) {
      continue;
    }
    const std::string with = "SID" + std::to_string(i + 1);
    std::size_t at = 0;
    while ((at = text.find(sids[i], at)) != std::string::npos) {
      text.replace(at, sids[i].size(), with);
      at += with.size();
    }
  }
  // The end record's wall-clock encode costs, and every length they change (the end record's,
  // the connection's bytes_sent, the tap's size): their digit counts vary from run to run.
  static const std::regex kNs(R"("(encode|snapshot|diff)_ns_total":\d+)");
  static const std::regex kSentBytes(R"("bytes_sent": \d+)");
  static const std::regex kEndBytes(R"(("event":"end".*"bytes":)\d+)");
  text = std::regex_replace(text, kNs, "\"$1_ns_total\":0");
  // Live coding and prediction also report measured encode time in the summary.
  static const std::regex kEncodeUs(R"("encode_us": \d+)");
  text = std::regex_replace(text, kEncodeUs, "\"encode_us\": 0");
  text = std::regex_replace(text, kSentBytes, "\"bytes_sent\": X");
  return std::regex_replace(text, kEndBytes, "$1X");
}

std::string pins_line(const std::vector<const grc::rs::PayloadMap *> &maps) {
  std::set<std::string> hashes;
  for (const grc::rs::PayloadMap *m : maps) {
    for (const auto &entry : *m) {
      hashes.insert(entry.first.substr(0, 12));
    }
  }
  std::string out;
  for (const std::string &h : hashes) {
    out += (out.empty() ? "" : ",") + h;
  }
  return out;
}

struct Outcome {
  std::string transcript;
  std::vector<ConnectionSummary> summaries;
  FakeTransport transport;
};

// Runs one scenario; returns its transcript (and keeps the hub's summaries for extra checks).
void run_scenario(const Scenario &sc, Outcome *out) {
  LiveConfig config = sc.config;
  config.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/window/" + sc.name;
  std::remove((config.tap_dir + "/live-1.jsonl").c_str());
  std::remove((config.tap_dir + "/live-2.jsonl").c_str());
  std::remove((config.tap_dir + "/stream-1.rs24").c_str());
  std::remove((config.tap_dir + "/stream-2.rs24").c_str());
  FakeTransport &transport = out->transport;
  Hub hub(&transport, config, make_template(sc.delivery));
  Lcg rng(sc.seed);
  std::vector<ModelConn> conns;
  for (std::size_t i = 0; i < sc.conns.size(); ++i) {
    ModelConn m;
    m.spec = sc.conns[i];
    m.id = static_cast<std::uint32_t>(10 + i);
    conns.push_back(m);
  }
  std::vector<std::string> sids(conns.size());
  std::ostringstream tr;
  std::size_t sent_seen = 0;
  const auto drain_sent = [&]() {
    for (; sent_seen < transport.sent.size(); ++sent_seen) {
      const Sent &s = transport.sent[sent_seen];
      if (s.kind == Sent::Binary) {
        const std::vector<Record> records = message_records(s.bytes);
        const bool end = records.size() == 1 && has(records[0].meta, "\"type\":\"end\"");
        tr << "B " << s.conn << " " << (end ? std::string("X") : std::to_string(s.bytes.size()));
        for (const Record &r : records) {
          tr << " | " << scrub(r.meta, sids) << " " << r.body_sha.substr(0, 16);
        }
        tr << "\n";
      } else if (s.kind == Sent::Text) {
        tr << "T " << s.conn << " " << scrub(s.text, sids) << "\n";
      } else {
        tr << "C " << s.conn << " " << s.code << " " << s.text << "\n";
      }
    }
  };
  int state_n = 1;
  std::uint64_t epoch = 1;
  for (std::uint64_t frame = 1; frame <= static_cast<std::uint64_t>(sc.frames); ++frame) {
    const std::uint64_t now = frame * kHostPeriodNs;
    if (sc.queued_bytes_mod != 0) {
      transport.queued = rng.below(static_cast<std::uint32_t>(sc.queued_bytes_mod));
    }
    for (ModelConn &m : conns) {
      if (m.closed) {
        continue;
      }
      if (frame == m.spec.open_frame) {
        hub.on_event(opened(m.id, kSubprotocolV24, now - 1000), frame);
        for (const ConnectionSummary &s : hub.summaries()) {
          if (s.connection == static_cast<std::uint32_t>(&m - conns.data() + 1)) {
            m.sid = s.stream_id;
          }
        }
        sids[static_cast<std::size_t>(&m - conns.data())] = m.sid;
      }
      if (m.spec.hello_frame != 0 && frame == m.spec.hello_frame) {
        hub.on_event(text(m.id, hello(m.spec.stage, m.spec.window), now - 900),
                     frame);
      }
      const auto range = m.due.equal_range(frame);
      std::uint64_t t = now - 800;
      for (auto it = range.first; it != range.second; ++it) {
        hub.on_event(text(m.id, it->second, t), frame);
        t += 10;
      }
      m.due.erase(frame);
      if (m.spec.close_frame != 0 && frame == m.spec.close_frame) {
        hub.on_event(closed(m.id, 1000, now - 500), frame);
        m.closed = true;
      }
    }
    // The mirror moves on most frames.
    if (!rng.one_in(4)) {
      state_n = 1 + static_cast<int>(rng.below(8));
      ++epoch;
    }
    const Captured snapshot = state_at(state_n, sc.payloads);
    const bool wants = hub.wants_snapshot(frame, now);
    hub.on_frame(frame, now, wants ? &snapshot : nullptr, epoch, 1000);
    tr << "F " << frame << " wants " << (wants ? 1 : 0) << " base " << pins_line(hub.base_payloads())
       << " held " << pins_line(hub.held_payloads()) << "\n";
    drain_sent();
    // The receivers read what was sent to them this frame.
    for (ModelConn &m : conns) {
      for (; m.seen < transport.sent.size(); ++m.seen) {
        const Sent &s = transport.sent[m.seen];
        if (s.conn != m.id || s.kind != Sent::Binary || m.closed) {
          continue;
        }
        for (const Record &r : message_records(s.bytes)) {
          if (!has(r.meta, "\"type\":\"transaction\"")) {
            continue;
          }
          const std::uint64_t seq = meta_seq(r.meta);
          const bool full = has(r.meta, "\"encoding\":\"full\"");
          const std::uint64_t t_us = now / 1000;
          m.due.emplace(frame + 1, ack(m.sid, seq, "received", t_us));
          if (m.awaiting_full && !full) {
            continue;  // ignored until a full transaction
          }
          m.awaiting_full = false;
          if (sc.resync_odds != 0 && rng.one_in(sc.resync_odds)) {
            m.due.emplace(frame + 1, resync(m.sid, seq));
            m.awaiting_full = true;
            continue;
          }
          std::uint64_t delay = rng.below(sc.max_delay + 1);
          if (sc.stall_frames != 0 && frame >= sc.stall_from &&
              frame < sc.stall_from + sc.stall_frames) {
            delay += sc.stall_frames;
          }
          std::uint64_t apply = std::max(frame + 1 + delay, m.next_apply_frame);
          m.next_apply_frame = apply;
          m.due.emplace(apply, ack(m.sid, seq, "applied", t_us + 1));
          m.due.emplace(apply + 1, ack(m.sid, seq, "submitted", t_us + 2));
          if (sc.stale_odds != 0 && seq > 1 && rng.one_in(sc.stale_odds)) {
            m.due.emplace(apply + 2, ack(m.sid, seq - 1, m.spec.stage, t_us + 3));
          }
          if (sc.foreign_odds != 0 && rng.one_in(sc.foreign_odds)) {
            m.due.emplace(apply + 1,
                          ack(std::string(32, 'f'), seq, m.spec.stage, t_us + 4));
          }
          m.last_received = seq;
        }
      }
    }
  }
  const std::uint64_t end_frame = static_cast<std::uint64_t>(sc.frames) + 1;
  hub.finish(EndReason::Shutdown, end_frame, end_frame * kHostPeriodNs);
  drain_sent();
  for (ModelConn &m : conns) {
    if (!m.closed) {
      hub.on_event(closed(m.id, 1000, end_frame * kHostPeriodNs + 1000), end_frame);
    }
  }
  hub.close_open(end_frame);
  drain_sent();
  tr << "S " << scrub(hub.summary_json(), sids) << "\n";
  out->summaries = hub.summaries();
  for (std::size_t i = 1; i <= conns.size(); ++i) {
    const std::string n = std::to_string(i);
    tr << "L " << n << "\n" << scrub(read_file(config.tap_dir + "/live-" + n + ".jsonl"), sids);
    const std::string tap = read_file(config.tap_dir + "/stream-" + n + ".rs24");
    const std::vector<std::uint8_t> tap_bytes(tap.begin(), tap.end());
    tr << "R " << n << "\n";
    for (const Record &r : message_records(tap_bytes)) {
      tr << scrub(r.meta, sids) << " " << r.body_sha.substr(0, 16) << "\n";
    }
  }
  out->transcript = tr.str();
}

// The window-1 scenarios. Each is pinned by its transcript's sha256 (test/golden/
// live-window1-transcripts.txt); none may ever change.
std::vector<Scenario> window1_scenarios() {
  std::vector<Scenario> out;
  {
    Scenario s;
    s.name = "submitted-uncapped";
    s.seed = 11;
    s.conns = {ConnSpec{}};
    s.stale_odds = 9;
    s.foreign_odds = 13;
    s.queued_bytes_mod = 4096;
    out.push_back(s);
  }
  {
    Scenario s;
    s.name = "applied-rate30-stall";
    s.seed = 12;
    s.config.publish_period_ns = 1000000000ULL / 30;
    s.config.publish_target_fps = 30;
    ConnSpec c;
    c.stage = "applied";
    s.conns = {c};
    s.max_delay = 3;
    s.stall_from = 80;
    s.stall_frames = 40;
    out.push_back(s);
  }
  {
    Scenario s;
    s.name = "rate60-resync";
    s.seed = 13;
    s.config.publish_period_ns = 1000000000ULL / 60;
    s.config.publish_target_fps = 60;
    s.conns = {ConnSpec{}};
    s.resync_odds = 17;
    s.stale_odds = 7;
    out.push_back(s);
  }
  {
    Scenario s;
    s.name = "inline-payloads";
    s.seed = 14;
    s.delivery = Delivery::Inline;
    s.payloads = true;
    s.conns = {ConnSpec{}};
    s.resync_odds = 31;
    out.push_back(s);
  }
  {
    Scenario s;
    s.name = "http-pins-two-connections";
    s.seed = 15;
    s.payloads = true;
    ConnSpec a;
    ConnSpec b;
    b.stage = "applied";
    b.open_frame = 20;
    b.hello_frame = 23;
    b.close_frame = 170;
    s.conns = {a, b};
    s.max_delay = 4;
    out.push_back(s);
  }
  {
    Scenario s;
    s.name = "drop-message";
    s.seed = 16;
    s.config.drop_message_frame = 60;
    s.conns = {ConnSpec{}};
    out.push_back(s);
  }
  {
    Scenario s;
    s.name = "ignore-credit";
    s.seed = 17;
    s.config.ignore_credit_frame = 70;
    s.conns = {ConnSpec{}};
    s.max_delay = 5;
    s.queued_bytes_mod = 70000;
    out.push_back(s);
  }
  {
    Scenario s;
    s.name = "stale-coalesce";
    s.seed = 18;
    s.config.stale_coalesce_frame = 50;
    s.payloads = true;
    s.conns = {ConnSpec{}};
    s.stall_from = 100;
    s.stall_frames = 30;
    out.push_back(s);
  }
  {
    // Both viewers get window 1 when one asks for 1 and the other asks for 2.
    Scenario s;
    s.name = "two-viewers-window1";
    s.seed = 19;
    s.config.publish_period_ns = 1000000000ULL / 60;
    s.config.publish_target_fps = 60;
    ConnSpec first;
    ConnSpec second;
    second.window = 2;
    second.open_frame = 5;
    second.hello_frame = 6;
    s.conns = {first, second};
    s.stale_odds = 11;
    s.resync_odds = 41;
    out.push_back(s);
  }
  {
    Scenario s;
    s.name = "max2-asks1";
    s.seed = 20;
    s.config.credit_window_max = 2;
    s.payloads = true;
    ConnSpec second;
    second.window = 1;
    s.conns = {second};
    s.max_delay = 3;
    s.resync_odds = 23;
    out.push_back(s);
  }
  return out;
}

void test_window1_transcripts() {
  const bool write = std::getenv("GRC_WRITE_TRANSCRIPTS") != nullptr;
  std::map<std::string, std::string> pinned;
  {
    std::istringstream in(read_file(GRC_WINDOW1_TRANSCRIPTS));
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#') {
        continue;
      }
      std::istringstream fields(line);
      std::string name;
      std::string sha;
      fields >> name >> sha;
      pinned[name] = sha;
    }
  }
  for (const Scenario &sc : window1_scenarios()) {
    Outcome o;
    run_scenario(sc, &o);
    const std::string sha = grc::sha256_hex(o.transcript.data(), o.transcript.size());
    std::size_t lines = static_cast<std::size_t>(
        std::count(o.transcript.begin(), o.transcript.end(), '\n'));
    const std::string path = std::string(GRC_TEST_TMP_DIR) + "/window/" + sc.name + ".txt";
    std::ofstream(path, std::ios::binary) << o.transcript;
    if (write) {
      std::printf("%s %s %zu\n", sc.name.c_str(), sha.c_str(), lines);
      continue;
    }
    check(pinned.count(sc.name) != 0 && pinned[sc.name] == sha,
          "window-1 transcript " + sc.name + " is unchanged (sha256 " + sha + ", " +
              std::to_string(lines) + " lines; pinned " +
              (pinned.count(sc.name) != 0 ? pinned[sc.name] : std::string("none")) +
              "; transcript at " + path + ")");
    for (const ConnectionSummary &s : o.summaries) {
      check(s.credit_window == 1 && s.max_in_flight <= 1 + (sc.name == "ignore-credit" ? 1000 : 0),
            sc.name + ": connection " + std::to_string(s.connection) + " ran at window 1");
    }
  }
}


// ----------------------------------------------------------------- window 2 (G7q)

// A hub with GRC_LIVE_CREDIT_WINDOW_MAX=2 and one connection asking for `window`.
struct W2Rig {
  FakeTransport transport;
  Hub hub;
  std::uint64_t frame = 0;
  std::uint64_t epoch = 1;
  bool payloads = false;
  std::string sid;
  explicit W2Rig(int window, LiveConfig config = LiveConfig(), const char *stage = "submitted")
      : hub(&transport, with_max2(std::move(config)),
            make_template(Delivery::OutOfBand)) {
    hub.on_event(opened(1, kSubprotocolV24, 0), 0);
    hub.on_event(text(1, hello(stage, window), 0), 0);
    sid = hub.summaries().at(0).stream_id;
  }
  static LiveConfig with_max2(LiveConfig config) {
    config.credit_window_max = 2;
    return config;
  }
  // One frame callback; the mirror moves to golden state `n` (a new epoch when it changes).
  void step(int n) {
    ++frame;
    ++epoch;
    const Captured snapshot = state_at(n, payloads);
    const std::uint64_t now = frame * kHostPeriodNs;
    hub.on_frame(frame, now, hub.wants_snapshot(frame, now) ? &snapshot : nullptr, epoch, 1000);
  }
  void send_ack(std::uint64_t seq, const char *stage = "submitted") {
    hub.on_event(text(1, ack(sid, seq, stage, frame), frame * kHostPeriodNs + 5), frame);
  }
  void send_resync(std::uint64_t seq) {
    hub.on_event(text(1, resync(sid, seq), frame * kHostPeriodNs + 5), frame);
  }
  // The transaction metas sent so far, in order.
  std::vector<std::string> transactions() const {
    std::vector<std::string> out;
    for (const Sent &s : transport.sent) {
      if (s.kind != Sent::Binary) {
        continue;
      }
      for (const Record &r : message_records(s.bytes)) {
        if (has(r.meta, "\"type\":\"transaction\"")) {
          out.push_back(r.meta);
        }
      }
    }
    return out;
  }
  ConnectionSummary summary() const { return hub.summaries().at(0); }
  std::vector<std::string> log() const {
    std::vector<std::string> out;
    std::istringstream in(read_file(std::string(GRC_TEST_TMP_DIR) + "/w2/live-1.jsonl"));
    std::string line;
    while (std::getline(in, line)) {
      out.push_back(line);
    }
    return out;
  }
};

LiveConfig tapped() {
  LiveConfig config;
  config.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/w2";
  return config;
}

void test_window2_grant_and_two_in_flight() {
  W2Rig rig(2, tapped());
  rig.step(1);  // session + seq 1 (the hello's credit)
  {
    const std::vector<Sent> &sent = rig.transport.sent;
    check(!sent.empty() && has(message_records(sent[0].bytes)[0].meta,
                               "\"publication\":{\"mode\":\"every-frame\",\"target_fps\":null,"
                               "\"credit_window\":2}"),
          "w2: the session declares publication.credit_window 2 (asked 2, max 2)");
  }
  check(rig.summary().credit_window == 2, "w2: the summary records the grant 2");
  rig.step(2);  // seq 2 with seq 1 still in flight
  rig.step(3);  // window full: nothing
  std::vector<std::string> t = rig.transactions();
  check(t.size() == 2, "w2: two transactions in flight, a third waits (sent " +
                           std::to_string(t.size()) + ")");
  if (t.size() == 2) {
    check(has(t[0], "\"seq\":1,") && has(t[0], "\"encoding\":\"full\""), "w2: seq 1 is full");
    check(has(t[1], "\"seq\":2,") && has(t[1], "\"encoding\":\"patch\"") &&
              has(t[1], "\"base_seq\":1,"),
          "w2: seq 2 is a patch against seq 1, the last one sent: " + t[1].substr(0, 90));
  }
  check(rig.summary().coalesced == 1, "w2: the full window coalesced one callback");
  rig.send_ack(1, "applied");  // not the credit stage: timing only
  rig.step(4);
  check(rig.transactions().size() == 2, "w2: an ack at another stage frees no slot");
  rig.send_ack(1);
  rig.step(5);
  t = rig.transactions();
  check(t.size() == 3 && has(t[2], "\"seq\":3,") && has(t[2], "\"base_seq\":2,") &&
            has(t[2], "\"frame\":5,"),
        "w2: seq 1's credit lets seq 3 out, a patch against seq 2 with the newest state");
  rig.step(6);
  check(rig.transactions().size() == 3, "w2: seqs 2 and 3 fill the window again");
  // Out of order: seq 3's ack frees its own slot (acks are per seq).
  rig.send_ack(3);
  rig.step(7);
  check(rig.transactions().size() == 4, "w2: seq 3's ack frees a slot while seq 2 is out");
  rig.send_ack(2);
  rig.send_ack(4);
  rig.step(8);
  rig.step(9);
  const ConnectionSummary s = rig.summary();
  check(s.max_in_flight == 2 && s.sent_without_credit == 0,
        "w2: max_in_flight 2, nothing without credit (" + std::to_string(s.max_in_flight) + ")");
  // The live log: in_flight is the newest slot, in_flight_seqs every slot.
  rig.hub.finish(EndReason::Shutdown, rig.frame, rig.frame * kHostPeriodNs);
  rig.hub.on_event(closed(1, 1000, 0), rig.frame);
  bool saw_two = false;
  bool hello_grant = false;
  for (const std::string &line : rig.log()) {
    if (has(line, "\"in_flight\":2,") && has(line, "\"in_flight_seqs\":[1,2]")) {
      saw_two = true;
    }
    if (has(line, "\"event\":\"hello\"") && has(line, "\"credit_window_granted\":2")) {
      hello_grant = true;
    }
  }
  check(saw_two, "w2: a frame line lists both slots, in_flight_seqs [1,2]");
  check(hello_grant, "w2: the hello line records credit_window_granted 2");
}

void test_window2_resync_earlier_seq() {
  W2Rig rig(2, tapped());
  rig.step(1);
  rig.send_ack(1);
  rig.step(2);  // seq 2
  rig.step(3);  // seq 3: seqs 2 and 3 in flight
  check(rig.transactions().size() == 3, "w2 resync: seqs 2 and 3 in flight");
  rig.send_resync(2);  // the earlier seq
  rig.step(4);
  std::vector<std::string> t = rig.transactions();
  check(t.size() == 4 && has(t[3], "\"seq\":4,") && has(t[3], "\"encoding\":\"full\""),
        "w2 resync: a resync of the earlier seq makes the next send full");
  rig.step(5);
  t = rig.transactions();
  check(t.size() == 5 && has(t[4], "\"base_seq\":4,"),
        "w2 resync: seq 3's slot came back with the resync (seq 5 goes out beside seq 4)");
  rig.send_ack(3);  // the discarded seq's late ack
  rig.step(6);
  check(rig.transactions().size() == 5, "w2 resync: the discarded seq's late ack frees nothing");
  const ConnectionSummary s = rig.summary();
  check(s.resyncs == 1 && s.acks_ignored == 1 && s.max_in_flight == 2,
        "w2 resync: one resync, the late ack ignored, max_in_flight 2 (resyncs " +
            std::to_string(s.resyncs) + ", ignored " + std::to_string(s.acks_ignored) + ")");
  rig.hub.finish(EndReason::Shutdown, rig.frame, rig.frame * kHostPeriodNs);
  rig.hub.on_event(closed(1, 1000, 0), rig.frame);
  bool discarded = false;
  bool stale = false;
  for (const std::string &line : rig.log()) {
    discarded = discarded || (has(line, "\"event\":\"resync\"") && has(line, "\"seq\":2,") &&
                              has(line, "\"credited\":true") && has(line, "\"discarded\":[3]"));
    stale = stale || (has(line, "\"event\":\"ack\"") && has(line, "\"seq\":3,") &&
                      has(line, "\"ignored\":\"stale\""));
  }
  check(discarded, "w2 resync: the resync line credits seq 2 and lists discarded [3]");
  check(stale, "w2 resync: seq 3's late ack is logged stale");
}

void test_window2_pins_every_in_flight() {
  W2Rig rig(2);
  rig.payloads = true;
  // States with different ok image payloads: the pins are the union over the two in flight.
  const auto hashes = [](int n) {
    std::set<std::string> out;
    for (const auto &entry : state_at(n, true).payloads) {
      out.insert(entry.first);
    }
    return out;
  };
  int a = 0;
  int b = 0;
  for (int i = 1; i <= 8 && b == 0; ++i) {
    for (int j = 1; j <= 8; ++j) {
      const std::set<std::string> hi = hashes(i);
      const std::set<std::string> hj = hashes(j);
      if (!hi.empty() && !hj.empty() && hi != hj) {
        bool disjoint_part = false;
        for (const std::string &h : hi) {
          disjoint_part = disjoint_part || hj.count(h) == 0;
        }
        if (disjoint_part) {
          a = i;
          b = j;
          break;
        }
      }
    }
  }
  check(a != 0 && b != 0, "w2 pins: two golden states with different payloads");
  if (a == 0 || b == 0) {
    return;
  }
  const auto pinned = [&rig]() {
    std::set<std::string> out;
    for (const grc::rs::PayloadMap *m : rig.hub.base_payloads()) {
      for (const auto &entry : *m) {
        out.insert(entry.first);
      }
    }
    return out;
  };
  rig.step(a);  // seq 1: state a
  rig.step(b);  // seq 2: state b, seq 1 still in flight
  std::set<std::string> both = hashes(a);
  const std::set<std::string> hb = hashes(b);
  both.insert(hb.begin(), hb.end());
  check(pinned() == both, "w2 pins: both in-flight transactions' payloads are pinned");
  rig.send_ack(1);
  rig.step(b);  // the mirror did not change state, but a new epoch: seq 3 (state b)
  check(pinned() == hb, "w2 pins: seq 1's payloads unpin once its credit returned");
}

void test_window_pins_static_owners_of_dynamic_backing() {
  using grc::rs::PayloadMap;
  using grc::rs::ServedResources;
  LiveConfig config;
  config.stale_coalesce_frame = 3;
  W2Rig rig(2, config);
  ServedResources served;
  served.set_shadow(true);
  const std::string shared(64, 'a');
  const std::string inline_only = "hc3-key:24";
  auto body = std::make_shared<grc::rs::PayloadBytes>(96, 0);
  auto other = std::make_shared<grc::rs::PayloadBytes>(48, 0);
  Captured named = state_at(1, false);
  named.payloads.set(shared, body);
  Captured inline_frame = named;
  inline_frame.payloads.set(inline_only, other);
  inline_frame.dynamic_only.emplace(shared, true);
  inline_frame.dynamic_only.emplace(inline_only, true);
  inline_frame.serving_source = inline_frame.payloads;

  const auto refs = [](const std::vector<PayloadMap> &maps) {
    std::vector<const PayloadMap *> out;
    for (const auto &map : maps) {
      out.push_back(&map);
    }
    return out;
  };
  const auto step = [&](const Captured &capture, bool publish = true) {
    const auto current = capture.serving_payloads();
    const auto held = rig.hub.held_serving_payloads();
    auto sendable = refs(held);
    sendable.insert(sendable.begin(), &current);
    const auto frame = ++rig.frame;
    if (publish) {
      served.pin(sendable, frame, nullptr);
    }
    rig.hub.on_frame(frame, frame * kHostPeriodNs, publish ? &capture : nullptr,
                     ++rig.epoch, 1000);
    if (publish) {
      const auto outstanding = rig.hub.outstanding_serving_payloads();
      served.retire(current, refs(outstanding), frame, nullptr);
    }
  };

  step(named);
  step(inline_frame);
  check(served.lookup(shared) == body && served.lookup(inline_only) == nullptr,
        "a window-2 static base protects its body while newer inline-only bodies are excluded");
  const auto filtered = inline_frame.serving_payloads();
  {
    W2Rig budget(2);
    Captured older = state_at(1, false);
    older.payloads.set("hc3-key:older", body);
    older.dynamic_only.emplace("hc3-key:older", true);
    Captured newer = state_at(1, false);
    newer.payloads.set(inline_only, other);
    newer.dynamic_only.emplace(inline_only, true);
    const auto publish = [&](const Captured &capture) {
      const auto frame = ++budget.frame;
      budget.hub.on_frame(frame, frame * kHostPeriodNs, &capture, ++budget.epoch, 1000);
    };
    publish(older);
    publish(newer);
    std::uint64_t bytes = 0;
    const auto fits = [&](std::uint64_t limit) {
      return grc::rs2::publication_fits(newer, &newer, &budget.hub, nullptr, limit, bytes, nullptr);
    };
    check(!fits(100) && bytes == 144 && fits(144),
          "the older in-flight backing alone pushes the publication over budget");
    budget.send_ack(1);
    publish(newer);
    check(fits(100) && bytes == 48, "credit releases the older backing from the budget");
  }
  check(served.retained_bytes_beyond({&filtered, &inline_frame.payloads}) == 0 &&
            served.retained_bytes_beyond({&filtered}) == 96,
        "budget accounting includes a previously served body unless raw backing already counts it");

  const std::string stale_only(64, 'b');
  Captured pending = state_at(1, false);
  pending.payloads.set(stale_only, other);
  step(pending);  // Only the pending stale target owns this hash.
  step(inline_frame);
  check(served.lookup(stale_only) == other && rig.hub.held_serving_payloads().size() == 1,
        "the held stale target keeps its static body servable");
  rig.send_ack(1);
  step(inline_frame, false);  // The stale target can send without a new publication.
  check(served.lookup(stale_only) == other && rig.summary().stale_sent == 1,
        "the stale send can fetch its body on a callback without a new snapshot");
  rig.send_ack(2);
  rig.send_ack(3);
  step(inline_frame);
  check(served.lookup(stale_only) == nullptr && served.lookup(shared) == nullptr &&
            served.lookup(inline_only) == nullptr &&
            served.shadow_failure().empty(),
        "after the last static use expires, both backing keys answer 404");
}

void test_window_overrun_sabotage() {
  {
    LiveConfig config;
    config.window_overrun_frame = 3;
    W2Rig rig(2, config);
    for (int i = 0; i < 10; ++i) {
      rig.step(1 + i % 4);
    }
    const ConnectionSummary s = rig.summary();
    check(rig.transactions().size() == 10 && s.max_in_flight == 10 &&
              s.sent_without_credit == 8,
          "window-overrun: from frame 3 every callback sends past the full window (sent " +
              std::to_string(rig.transactions().size()) + ", max_in_flight " +
              std::to_string(s.max_in_flight) + ", without credit " +
              std::to_string(s.sent_without_credit) + ")");
  }
  {
    // Still paced: at 30 fps on a 60 fps host, one send every other callback.
    LiveConfig config;
    config.window_overrun_frame = 1;
    config.publish_period_ns = 1000000000ULL / 30;
    config.publish_target_fps = 30;
    W2Rig rig(2, config);
    for (int i = 0; i < 20; ++i) {
      rig.step(1 + i % 4);
    }
    const std::size_t sent = rig.transactions().size();
    check(sent >= 9 && sent <= 11 && rig.summary().max_in_flight == sent,
          "window-overrun: paced at 30 fps (sent " + std::to_string(sent) + " in 20 callbacks)");
  }
  {
    // Without the sabotage the same callbacks hold the window.
    W2Rig rig(2);
    for (int i = 0; i < 10; ++i) {
      rig.step(1 + i % 4);
    }
    check(rig.transactions().size() == 2 && rig.summary().max_in_flight == 2,
          "window-overrun: the honest host keeps two in flight");
  }
}

// G7q stale-coalesce at window 2: a send made while the stale send still holds its slot repeats
// the stale target (so a receiver folding the two still draws it); after its credit, the newest.
void test_window2_stale_coalesce_held() {
  LiveConfig config = tapped();
  config.stale_coalesce_frame = 1;
  W2Rig rig(2, config);
  rig.step(1);  // seq 1 (the hello's credit)
  rig.step(2);  // seq 2, a free slot
  rig.step(3);  // window full: frame 3's snapshot is kept as the first missed target
  rig.step(4);
  rig.send_ack(1);
  rig.step(1);  // frame 5: seq 3 carries frame 3's snapshot
  rig.send_ack(2);
  rig.step(2);  // frame 6: seq 4, with seq 3 in flight, repeats it
  rig.send_ack(3);
  rig.step(3);  // frame 7: seq 3 credited, seq 5 is the newest state
  const auto sent_line = [&](int seq) {
    for (const std::string &l : rig.log()) {
      if (has(l, "\"sent\":{\"seq\":" + std::to_string(seq) + ",")) {
        return l;
      }
    }
    return std::string();
  };
  const std::string s3 = sent_line(3);
  const std::string s4 = sent_line(4);
  const std::string s5 = sent_line(5);
  check(has(s3, "\"stale_from\":3") && has(s3, "\"frame\":5,"),
        "w2 stale-coalesce: seq 3 at frame 5 carries frame 3's snapshot: " + s3.substr(0, 120));
  check(has(s4, "\"stale_from\":3") && has(s4, "\"frame\":6,"),
        "w2 stale-coalesce: seq 4, sent while seq 3 is in flight, repeats it: " +
            s4.substr(0, 120));
  check(!s5.empty() && !has(s5, "stale_from") && has(s5, "\"frame\":7,"),
        "w2 stale-coalesce: after seq 3's credit, seq 5 is the newest state: " +
            s5.substr(0, 120));
  check(rig.summary().stale_sent == 2, "w2 stale-coalesce: two stale sends (stale_sent " +
                                           std::to_string(rig.summary().stale_sent) + ")");
}

// Seeded receiver runs: the outstanding count stays within the grant, every patch bases on
// the previous send, and resyncs and stalls preserve the pinned transcript.
void test_window_model(int window) {
  for (std::uint64_t seed = 31; seed < 37; ++seed) {
    Scenario s;
    s.name = "w" + std::to_string(window) + "-model-" + std::to_string(seed);
    s.seed = seed;
    s.config.credit_window_max = window;
    if (seed % 2 == 0) {
      s.config.publish_period_ns = 1000000000ULL / 60;
      s.config.publish_target_fps = 60;
    }
    s.payloads = seed % 3 == 0;
    ConnSpec c;
    c.window = window;
    c.stage = seed % 3 == 1 ? "applied" : "submitted";
    s.conns = {c};
    s.max_delay = 1 + static_cast<std::uint32_t>(seed % 4);
    s.resync_odds = 19;
    s.stale_odds = 13;
    s.stall_from = 120;
    s.stall_frames = 20;
    Outcome o;
    run_scenario(s, &o);
    const std::string digest = grc::sha256_hex(o.transcript.data(), o.transcript.size());
    std::ofstream(std::string(GRC_TEST_TMP_DIR) + "/window/" + s.name + ".txt") << o.transcript;
    if (std::getenv("GRC_WRITE_TRANSCRIPTS") != nullptr ||
        (window > 2 && std::getenv("GRC_WRITE_WIDE_TRANSCRIPTS") != nullptr)) {
      std::printf("%s %s\n", s.name.c_str(), digest.c_str());
    } else {
      const std::string pins = read_file(GRC_WINDOW_TRANSCRIPTS);
      check(has(pins, s.name + " " + digest), s.name + ": window transcript unchanged");
    }
    const ConnectionSummary sum = o.summaries.at(0);
    check(sum.credit_window == static_cast<std::uint64_t>(window) &&
              sum.max_in_flight <= static_cast<std::uint64_t>(window) &&
              sum.max_in_flight >= static_cast<std::uint64_t>(std::min(2, window)) &&
              sum.error_sent.empty() && sum.sent_without_credit == 0,
          s.name + ": granted window held (max_in_flight " + std::to_string(sum.max_in_flight) +
              ", error " + sum.error_sent + ")");
    std::uint64_t previous = 0;
    bool chained = true;
    for (const Sent &m : o.transport.sent) {
      if (m.kind != Sent::Binary) {
        continue;
      }
      for (const Record &r : message_records(m.bytes)) {
        if (!has(r.meta, "\"type\":\"transaction\"")) {
          continue;
        }
        const std::uint64_t seq = meta_seq(r.meta);
        if (has(r.meta, "\"encoding\":\"patch\"")) {
          chained = chained && has(r.meta, "\"base_seq\":" + std::to_string(previous) + ",");
        }
        previous = seq;
      }
    }
    check(chained, s.name + ": every patch is against the previous transaction sent");
  }
}

void test_current_window_hellos() {
  for (int window : {1, 8}) {
    const std::string name = window == 1 ? "hello-native-block.json" : "hello-window8.json";
    const std::string hello = read_file(std::string(GRC_GOLDEN24_DIR) + "/control/valid/" + name);
    check(!hello.empty(), name + ": fixture is readable");
    FakeTransport transport;
    LiveConfig config;
    config.credit_window_max = window;
    Hub hub(&transport, config, make_template(Delivery::OutOfBand));
    hub.on_event(opened(1, "render-stream.24", 0), 0);
    hub.on_event(text(1, hello, 0), 0);
    const auto step = [&](int frame) {
      auto snapshot = state_at(1 + frame % 8, false);
      // The window-8 hello requests tweens, so use a snapshot captured with the grant.
      snapshot.tweens = std::make_shared<const grc::rs::tweens::Frame>();
      const auto now = frame * kHostPeriodNs;
      hub.on_frame(frame, now, hub.wants_snapshot(frame, now) ? &snapshot : nullptr, frame, 0);
    };
    constexpr int warmup_frames = 10;
    for (int frame = 1; frame <= warmup_frames; ++frame) {
      step(frame);
    }
    int frame = warmup_frames;
    const auto initial = hub.summaries().at(0);
    const auto grant = static_cast<std::uint64_t>(window);
    check(initial.credit_window == grant && initial.sent == std::min(grant, std::uint64_t{2}) &&
              initial.error_sent.empty(),
          name + ": publication stops at the initial window before the first RTT sample");
    hub.on_event(text(1, ack(initial.stream_id, 1, "submitted", 0), frame * kHostPeriodNs), frame);
    step(++frame);
    check(hub.summaries().at(0).sent == initial.sent, name + ": submitted does not release applied credit");
    // A full transaction's RTT does not expand the initial window.
    hub.on_event(text(1, ack(initial.stream_id, 1, "applied", 0), frame * kHostPeriodNs), frame);
    const int stop = frame + window + 1;
    while (frame < stop) {
      step(++frame);
    }
    const auto full = hub.summaries().at(0);
    const auto floor = std::min(grant, std::uint64_t{2});
    check(full.max_in_flight == floor && full.sent == floor + 1 && full.sent_without_credit == 0,
          name + ": applied credit fills the initial window without expanding it from a full RTT");
    hub.on_event(text(1, ack(initial.stream_id, 2, "applied", 0), frame * kHostPeriodNs), frame);
    step(++frame);
    step(++frame);
    if (window > 2) {
      check(hub.summaries().at(0).sent == full.sent,
            name + ": first patch credit starts a startup drain");
      hub.on_event(text(1, ack(initial.stream_id, 3, "applied", 0), frame * kHostPeriodNs), frame);
      step(++frame);
      check(hub.summaries().at(0).sent == full.sent + 1,
            name + ": drained window permits an isolated patch");
    } else {
      check(hub.summaries().at(0).sent == full.sent + 1, name + ": one applied credit releases one send");
    }
  }
}

// Adaptive credit rig: exact host-clock event times, independent of wall time or the receiver's t_us.
struct WideRig {
  FakeTransport transport;
  Hub hub;
  std::uint64_t frame = 0;
  std::uint64_t now = 0;
  std::uint64_t idle_epoch = 0;
  std::string sid;
  explicit WideRig(int window, LiveConfig config = LiveConfig(),
                   const char *stage = "submitted")
      : hub(&transport, std::move(config), make_template(Delivery::OutOfBand)) {
    hub.on_event(opened(1, kSubprotocolV24, 0), 0);
    hub.on_event(text(1, hello(stage, window), 0), 0);
    sid = hub.summaries().at(0).stream_id;
  }
  void step(std::uint64_t interval = kHostPeriodNs, bool busy = true) {
    now += interval;
    ++frame;
    const Captured snapshot = state_at(1 + static_cast<int>(frame % 8), false);
    hub.on_frame(frame, now, busy && hub.wants_snapshot(frame, now) ? &snapshot : nullptr,
                 busy ? frame : idle_epoch, 0);
    if (busy) idle_epoch = frame;
  }
  void credit(std::uint64_t seq, std::uint64_t at) {
    hub.on_event(text(1, ack(sid, seq, "submitted", at / 1000), at), frame);
  }
  ConnectionSummary summary() const { return hub.summaries().at(0); }

  // Prime with regular credits at a fixed RTT, then leave one transaction in flight.
  std::uint64_t prime_with_one_outstanding(std::uint64_t rtt, std::uint64_t period = kHostPeriodNs) {
    std::map<std::uint64_t, std::uint64_t> due;
    for (int n = 0; n < 120 || !due.empty(); ++n) {
      const auto end = due.upper_bound(now + period);
      for (auto it = due.begin(); it != end; ++it) credit(it->second, it->first);
      due.erase(due.begin(), end);
      const auto before = summary().sent;
      step(period, n < 120);
      if (summary().sent > before) due.emplace(now + rtt, before + 1);
    }
    step(period);
    return summary().sent;
  }
};

// FIFO receiver, with real Hub publication and exact credit timestamps. The epoch
// advances independently of the callback, including callbacks without a free slot.
struct RateRig {
  WideRig rig{8};
  std::uint64_t path_ns;
  std::uint64_t work_ns;
  std::uint64_t alternate_work_ns;
  std::uint64_t first_work_ns = 0;
  std::uint64_t work_done = 0;
  std::multimap<std::uint64_t, std::uint64_t> credits;
  std::uint64_t sent = 0;
  std::uint64_t last_send = 0;
  std::uint64_t max_gap = 0;
  std::uint64_t peak = 0;
  std::uint64_t epoch = 0;
  std::uint64_t next_empty_stall_ns = 0;
  std::uint64_t stall_frame = 0;
  std::uint64_t stall_ns = 0;

  RateRig(unsigned path_ms, unsigned work_ms, unsigned alternate_ms = 0)
      : path_ns(path_ms * 1000000ULL), work_ns(work_ms * 1000000ULL),
        alternate_work_ns(alternate_ms * 1000000ULL) {}

  void step(bool publish = true, bool new_content = true) {
    const auto end = credits.upper_bound(rig.now + kHostPeriodNs);
    for (auto it = credits.begin(); it != end; ++it) rig.credit(it->second, it->first);
    credits.erase(credits.begin(), end);
    rig.now += kHostPeriodNs;
    ++rig.frame;
    if (new_content) ++epoch;
    const Captured snapshot = state_at(1 + static_cast<int>(epoch % 8), false);
    rig.hub.on_frame(rig.frame, rig.now,
                     publish && rig.hub.wants_snapshot(rig.frame, rig.now) ? &snapshot : nullptr,
                     epoch, 0);
    const auto sum = rig.hub.summaries(false).at(0);
    if (sum.sent != sent) {
      std::uint64_t work = sent == 0 && first_work_ns ? first_work_ns
                            : sent % 2 == 0 ? work_ns : alternate_work_ns;
      if (sent >= 2 && credits.empty()) {
        work += next_empty_stall_ns;
        next_empty_stall_ns = 0;
      }
      if (stall_ns && rig.frame > stall_frame) {
        work += stall_ns;
        stall_ns = 0;
      }
      work_done = std::max(work_done, rig.now + path_ns / 2) + work;
      credits.emplace(work_done + path_ns - path_ns / 2, sum.sent);
      sent = sum.sent;
      if (last_send) max_gap = std::max(max_gap, rig.frame - last_send);
      last_send = rig.frame;
    }
    peak = std::max<std::uint64_t>(peak, credits.size());
  }
  void run(int seconds, bool publish = true, unsigned epoch_period = 1) {
    for (int i = 0; i < seconds * 60; ++i) step(publish, publish && i % epoch_period == 0);
  }
  void reset_measurement() { max_gap = peak = 0; last_send = 0; }
  std::uint64_t window() const { return rig.hub.summaries(false).at(0).w_eff; }
};

void test_adaptive_window_cases() {
  // Baseline sends and gaps from the original host window, over the same measurement
  // intervals. Sparse content repeats the same snapshot on every eligible callback.
  struct Case {
    const char *name;
    unsigned path, work, alternate, first_work, drain_stall, stall, measure_from;
    unsigned epoch_period, baseline_sends, baseline_gap, max_in_flight;
  };
  for (const Case &c : {
           Case{"slow 60 ms: queued RTT must not drive window to grant", 1, 60, 60, 0, 0, 0, 2, 1, 416, 4, 3},
           Case{"slow 70/50 ms: variable work must not inflate the queue", 1, 70, 50, 0, 0, 0, 2, 1, 417, 5, 3},
           Case{"slow first 400 ms: full RTT must not inflate patch window", 1, 60, 60, 400, 0, 0, 2, 1, 417, 4, 3},
           Case{"slow drain stall: one bad isolated sample must recover", 1, 60, 60, 0, 400, 0, 2, 1, 416, 4, 3},
           Case{"slow sparse content: repeated publications must not drive growth", 1, 60, 60, 0, 0, 0, 2, 5, 416, 4, 3},
           Case{"far 100 ms: retain full host rate", 100, 0, 0, 0, 0, 0, 2, 1, 1500, 1, 8},
           Case{"far 134 ms: credit grant limits rate", 134, 0, 0, 0, 0, 0, 2, 1, 1333, 2, 8},
           Case{"far 200 ms: credit grant limits rate", 200, 0, 0, 0, 0, 0, 2, 1, 1000, 5, 8},
           Case{"far 80 ms 28/2 work: uneven returns must not starve receiver", 80, 28, 2, 0, 0, 0, 2, 1, 1500, 1, 8},
           Case{"far 100 ms 30/0 work: uneven returns must not starve receiver", 100, 30, 0, 0, 0, 0, 2, 1, 1500, 1, 8},
           Case{"far 100 ms stall: throughput recovers within four seconds", 100, 0, 0, 0, 0, 50, 8, 1, 1140, 1, 8},
       }) {
    RateRig model(c.path, c.work, c.alternate);
    model.first_work_ns = c.first_work * 1000000ULL;
    model.next_empty_stall_ns = c.drain_stall * 1000000ULL;
    model.stall_ns = c.stall * 1000000ULL;
    model.stall_frame = 4 * 60;
    model.run(c.measure_from, true, c.epoch_period);
    const auto before = model.sent;
    model.reset_measurement();
    model.run(27 - c.measure_from, true, c.epoch_period);
    const auto sends = model.sent - before;
    std::printf("%s: sends %llu, gap %llu frames, peak %llu, window %llu (baseline %u, gap %u)\n",
                c.name, static_cast<unsigned long long>(sends),
                static_cast<unsigned long long>(model.max_gap), static_cast<unsigned long long>(model.peak),
                static_cast<unsigned long long>(model.window()), c.baseline_sends, c.baseline_gap);
    check(model.peak <= c.max_in_flight && model.next_empty_stall_ns == 0 && model.stall_ns == 0 &&
              sends * 100 >= c.baseline_sends * 95 &&
              (c.max_in_flight == 3 || model.max_gap <= c.baseline_gap + 2), c.name);
  }

  for (const auto return_at : {21, 25, 26}) {
    RateRig path(100, 0);
    path.run(10);
    path.path_ns = 5000000;
    path.run(return_at - 11);
    const auto short_before = path.sent;
    path.reset_measurement();
    path.run(1);
    check(path.sent - short_before == 60 && path.peak <= 2,
          "shorter path: settles to full rate with at most two in flight within 15 s");
    path.path_ns = 100000000;
    path.run(15);
    const auto long_before = path.sent;
    path.reset_measurement();
    path.run(1);
    std::printf("path return at %d s: sends %llu/s, gap %llu frames, window %llu\n", return_at,
                static_cast<unsigned long long>(path.sent - long_before),
                static_cast<unsigned long long>(path.max_gap), static_cast<unsigned long long>(path.window()));
    check(path.sent - long_before >= 57 && path.max_gap <= 3,
          "longer path: throughput recovers within 15 s after return at " + std::to_string(return_at) + " s");
  }

  RateRig idle(100, 0);
  idle.run(2);
  const auto before = idle.sent;
  idle.run(2);
  const auto busy = idle.sent - before;
  idle.run(5, false);
  const auto resumed = idle.sent;
  idle.next_empty_stall_ns = 1000000;
  idle.run(2);
  const auto transient = idle.sent - resumed;
  const auto recovered = idle.sent;
  idle.run(2);
  std::printf("idle return: before %llu/2 s, first interval %llu/2 s, recovered %llu/2 s\n",
              static_cast<unsigned long long>(busy), static_cast<unsigned long long>(transient),
              static_cast<unsigned long long>(idle.sent - recovered));
  check(idle.next_empty_stall_ns == 0 && transient + 1 >= busy && idle.sent - recovered >= busy,
        "idle content: 1 ms RTT jitter after 5 s without updates must not lower sustained send rate");
}

void test_wide_window_measures_callback_period() {
  for (const auto period : {33333333ULL, 8333333ULL}) {
    WideRig rig(8);
    const auto seq = rig.prime_with_one_outstanding(48000000, period);
    check(rig.summary().w_eff == (period == 33333333ULL ? 3 : 6),
          "wide: window follows the measured 30/120 Hz cadence with 48 ms RTT");
    check(rig.hub.summaries(false).at(0).w_eff == rig.summary().w_eff,
          "wide: the timeline reads the same effective window");
    rig.credit(seq, rig.now + 96000000);
    check(rig.summary().srtt_us == 54000, "wide: RTT EWMA weights the next sample by 1/8");
  }
}

void test_wide_stale_coalesce_repeats() {
  LiveConfig config;
  config.stale_coalesce_frame = 120;
  WideRig rig(4, config);
  const auto first = rig.prime_with_one_outstanding(64000000);
  for (int i = 0; i < 3; ++i) rig.step();  // four outstanding
  rig.step(kHostPeriodNs, false);  // an idle callback adds no pending target
  rig.step();  // first missed snapshot
  const auto first_stale = rig.summary().sent + 1;
  for (std::uint64_t seq = first; seq < first_stale; ++seq) {
    rig.credit(seq, rig.now + 1);
    rig.step();  // repeat while the first stale patch holds its slot
  }
  check(rig.summary().stale_sent == 4, "wide stale: every send repeats the held stale snapshot");
  rig.credit(first_stale, rig.now + 1);
  rig.step();
  check(rig.summary().stale_sent == 4, "wide stale: after its credit the newest snapshot is sent");
}

void test_wide_window_caps_and_shrinks() {
  WideRig rig(8);
  const auto first = rig.prime_with_one_outstanding(150000000);  // clamp to grant 8
  for (int i = 0; i < 7; ++i) rig.step();
  const auto filled = rig.summary().sent;
  check(filled == first + 7 && rig.summary().max_in_flight == 8,
        "wide: high RTT fills all eight slots and then stops");
  rig.step();
  check(rig.summary().sent == filled, "wide: ninth outstanding waits");
  // Keep the window full while returning queued credits, until the adaptive cap shrinks.
  for (int n = 0; n < 60; ++n) rig.step();
  auto seq = first;
  while (rig.summary().w_eff == 8 && seq < first + 16) {
    const auto before = rig.summary().sent;
    rig.credit(seq++, rig.now);
    rig.step();
    if (rig.summary().w_eff < 8) {
      check(rig.summary().sent == before, "wide: shrinking to the outstanding count does not reopen a slot");
      break;
    }
  }
  check(rig.summary().w_eff < 8, "wide: sustained queue delay reduces the cap");
  const auto before = rig.summary().sent;
  for (; seq <= before; ++seq) rig.credit(seq, rig.now);
  rig.step();
  check(rig.summary().sent == before + 1, "wide: sending resumes after the shrunken window drains");
}

void test_wide_window_hold_and_sabotages() {
  WideRig held(8);
  const auto first = held.prime_with_one_outstanding(150000000);
  for (int n = 0; n < 7; ++n) held.step();
  const auto filled = held.summary().sent;
  held.credit(first, held.now);  // seven outstanding; the cached window still has a free slot
  const auto after_hold = held.now + 1000000000;
  check(held.hub.hold_view(held.frame + 1).blocked == 0,
        "wide hold: cached window has credit before the long hold");
  check(held.hub.wants_snapshot(held.frame + 1, after_hold),
        "wide hold: a long interval does not change the window without returned patch credits");
  check(held.hub.hold_view(held.frame + 1, after_hold).blocked == 0,
        "wide hold: phase 1 uses the same credit decision as publication");
  for (std::uint64_t seq = first + 1; seq <= filled; ++seq) held.credit(seq, after_hold);
  check(held.hub.hold_view(held.frame + 1, after_hold).blocked == 0,
        "wide hold: draining the window permits the held callback");
  held.step(1000000000);
  check(held.hub.hold_view(held.frame).lagging == 1,
        "wide hold: after publishing, phase 2 still waits for the held frame");
  held.credit(filled + 1, held.now + 1);
  check(held.hub.hold_view(held.frame).lagging == 0,
        "wide hold: the held callback's own ack releases phase 2");

  // LF1: once adaptation opens the window, the pre-publish credit phase can finish while the
  // viewer still lags. The post-publish phase must wait for a frame inside the shot window.
  WideRig rig(8);
  rig.step();
  rig.step();
  rig.step();
  rig.credit(1, kHostPeriodNs + 48000000);
  auto hold = rig.hub.hold_view(4);
  check(hold.blocked == 0 && hold.lagging == 1,
        "wide hold: phase 1 has credit but phase 2 must still wait");
  rig.step();  // seq 3 at frame 4
  check(rig.hub.hold_view(4).lagging == 1, "wide hold: publish alone does not release phase 2");
  rig.credit(2, rig.now + 1);
  check(rig.hub.hold_view(4).lagging == 1, "wide hold: ack before the window cannot release it");
  rig.credit(3, rig.now + 2);
  check(rig.hub.hold_view(4).lagging == 0, "wide hold: ack inside the window releases phase 2");

  LiveConfig config;
  config.window_overrun_frame = 1;
  WideRig overrun(8, config);
  for (int n = 0; n < 10; ++n) overrun.step();
  check(overrun.summary().sent == 10 && overrun.summary().sent_without_credit == 8,
        "wide overrun: sabotage sends past effective window 2, before granted window 8 fills");
}

// A free main thread applies up to two undrawn transactions between slow draws. Each draw
// submits the whole applied queue with one timestamp, then deferred applies can return credits.
// Applied credits bound unapplied transactions, not the viewer's draw rate.
void test_slow_draws_bound_in_flight_and_host_sends() {
  for (const unsigned hz : {20, 30}) {
    for (const std::uint64_t phase : {1ULL, 8188028ULL, 16000000ULL}) {
      WideRig rig(8, LiveConfig(), "applied");
      std::uint64_t applied = 0, submitted = 0, received = 0;
      std::uint64_t coalesced_draws = 0;
      std::uint64_t next_draw = phase;
      bool no_burst = true, within_window = true;
      auto apply_pending = [&](std::uint64_t at) {
        while (applied < received && applied - submitted < 2) {
          rig.hub.on_event(text(1, ack(rig.sid, ++applied, "applied", at / 1000), at),
                           rig.frame);
        }
        const auto sum = rig.summary();
        within_window = within_window && sum.sent - applied <= sum.w_eff;
      };
      for (int n = 0; n < 1200; ++n) {
        const auto next_host = rig.now + kHostPeriodNs;
        while (next_draw < next_host) {
          if (applied - submitted >= 2) ++coalesced_draws;
          while (submitted < applied) {
            rig.hub.on_event(text(1, ack(rig.sid, ++submitted, "submitted", next_draw / 1000),
                                   next_draw), rig.frame);
          }
          apply_pending(next_draw);
          next_draw += 1000000000ULL / hz;
        }
        const auto before = rig.summary().sent;
        rig.step();
        no_burst = no_burst && rig.summary().sent - before <= 1;
        within_window = within_window && rig.summary().sent - applied <= rig.summary().w_eff;
        while (received < rig.summary().sent) {
          rig.hub.on_event(text(1, ack(rig.sid, ++received, "received", rig.now / 1000),
                                 rig.now), rig.frame);
        }
        apply_pending(rig.now);
      }
      const auto sum = rig.summary();
      check(within_window && sum.sent_without_credit == 0,
            "slow draws: unapplied in-flight count never exceeds w_eff");
      check(no_burst && sum.sent <= rig.frame,
            "slow draws: sends never exceed one per host callback");
      check(coalesced_draws > 0 && sum.w_eff >= 2 && sum.max_in_flight <= 8 &&
                sum.sent - applied <= sum.max_in_flight,
            "slow draws: received acks do not release outstanding applied credits");
      const auto json = rig.hub.summary_json();
      check(!has(json, "\"pace_period_us\"") && !has(json, "\"draws_per_s\"") &&
                !has(json, "\"coalesced_share\""),
            "slow draws: /18 has no separate viewer pacing telemetry");
    }
  }
}

}  // namespace

// LF1 (entry.cpp GRC_LIVE_HOLD_WINDOWS): hold_view counts a streaming connection as lagging until
// an applied or submitted ack names a frame >= `from` (a received ack does not), and as blocked
// while it has no free credit slot; a closed connection is neither.
void test_hold_view() {
  W2Rig rig(2);
  rig.step(1);  // seq 1, frame 1
  rig.step(2);  // seq 2, frame 2: the window is full
  Hub::HoldView v = rig.hub.hold_view(2);
  check(v.lagging == 1 && v.blocked == 1, "hold: nothing acked, no credit: lagging and blocked");
  rig.send_ack(1, "applied");  // frame 1, not the credit stage
  v = rig.hub.hold_view(2);
  check(v.lagging == 1 && v.blocked == 1, "hold: an apply of frame 1 is before the window at 2");
  rig.send_ack(1);  // submitted: seq 1's credit
  v = rig.hub.hold_view(2);
  check(v.lagging == 1 && v.blocked == 0, "hold: credit returned, still lagging");
  rig.send_ack(2, "applied");
  check(rig.hub.hold_view(2).lagging == 0, "hold: frame 2 applied: no longer lagging at 2");
  check(rig.hub.hold_view(3).lagging == 1, "hold: but lagging for a window from 3");
  rig.step(3);  // seq 3, frame 3
  rig.send_ack(3, "received");
  check(rig.hub.hold_view(3).lagging == 1, "hold: a received ack is not an apply");
  rig.send_ack(3);  // submitted
  check(rig.hub.hold_view(3).lagging == 0, "hold: a submitted ack counts as applied");
  check(rig.hub.hold_view(1).lagging == 0, "hold: an older window stays satisfied");
  rig.hub.on_event(closed(1, 1000, 0), rig.frame);
  v = rig.hub.hold_view(100);
  check(v.lagging == 0 && v.blocked == 0, "hold: a closed connection never holds");
}

// LF1 (entry.cpp GRC_LIVE_HOLD_RECOVERY_FRAMES): backlog_sent_frames is the pending episode the
// last callback's send ended, in host frames, and 0 for a callback that ended none.
void test_backlog_sent_frames() {
  W2Rig rig(2);
  rig.step(1);
  rig.step(2);  // the window is full
  check(rig.hub.backlog_sent_frames() == 0, "backlog: an ordinary send ends no episode");
  for (int n = 3; n <= 6; ++n) {
    rig.step(n);  // no credit: pending since frame 3
  }
  check(rig.hub.backlog_sent_frames() == 0, "backlog: nothing sent while pending");
  rig.send_ack(1);
  rig.step(7);  // the recovery
  check(rig.hub.backlog_sent_frames() == 4,
        "backlog: the recovery at frame 7 ended the episode pending since 3 (" +
            std::to_string(rig.hub.backlog_sent_frames()) + ")");
  rig.step(8);  // the window is full again
  check(rig.hub.backlog_sent_frames() == 0, "backlog: the next callback starts from 0");
}

int main(int argc, char **argv) {
  // HC5: `--formation=thread` runs every hub here through the encode thread (each frame callback
  // waiting for its own jobs, so the fake transport is read as before): the same checks hold.
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--formation=thread") {
      grc::rs2::set_default_formation(grc::rs2::Formation::Thread, true);
    }
  }
  grc::make_directories(std::string(GRC_TEST_TMP_DIR) + "/window");
  grc::make_directories(std::string(GRC_TEST_TMP_DIR) + "/w2");
  test_adaptive_window_cases();
  test_slow_draws_bound_in_flight_and_host_sends();
  test_wide_window_measures_callback_period();
  test_wide_stale_coalesce_repeats();
  test_wide_window_caps_and_shrinks();
  test_wide_window_hold_and_sabotages();
  test_window1_transcripts();
  test_window2_grant_and_two_in_flight();
  test_window2_resync_earlier_seq();
  test_window2_pins_every_in_flight();
  test_window_pins_static_owners_of_dynamic_backing();
  test_window_overrun_sabotage();
  test_window_model(2);
  test_window_model(4);
  test_window_model(8);
  test_current_window_hellos();
  test_window2_stale_coalesce_held();
  test_hold_view();
  test_backlog_sent_frames();
  std::printf("rs_live_window_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
