#include "rs_dev_paths.h"
// rs_tracks: TrackHub (rs_tracks.h).
#include "rs_tracks.h"

#include "rs_platform.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <set>
#include <utility>

#include "report.h"
#include "rs_json_lite.h"
#include "rs_track_caps.h"

namespace grc {
namespace rs {
namespace tracks {

namespace {

constexpr std::uint64_t kNsPerMs = 1000ull * 1000ull;
constexpr std::uint64_t kNsPerS = 1000ull * kNsPerMs;

// The strict JSON reader (rs_json_lite.h).
using json_lite::JValue;
using json_lite::Reader;

bool lower_alnum(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }
bool lower_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

// [a-z][a-z0-9-]{0,31}
bool kind_ok(std::string_view kind) {
  if (kind.empty() || kind.size() > 32 || kind[0] < 'a' || kind[0] > 'z') return false;
  for (const char c : kind) {
    if (!lower_alnum(c) && c != '-') return false;
  }
  return true;
}

// [A-Za-z0-9._:-]{0,64}
bool client_ok(std::string_view client) {
  if (client.size() > 64) return false;
  for (const char c : client) {
    const bool ok = lower_alnum(c) || (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == ':' ||
                    c == '-';
    if (!ok) return false;
  }
  return true;
}

bool hex32(std::string_view text) {
  if (text.size() != 32) return false;
  for (const char c : text) {
    if (!lower_hex(c)) return false;
  }
  return true;
}

// A positive integer spelled without sign, fraction, exponent or leading zero, up to 2^53.
bool positive_integer(const JValue &v, std::uint64_t *out) {
  if (v.kind != JValue::Number || v.text.empty() || v.text.size() > 16 || v.text[0] == '0') return false;
  std::uint64_t n = 0;
  for (const char c : v.text) {
    if (c < '0' || c > '9') return false;
    n = n * 10 + static_cast<std::uint64_t>(c - '0');
  }
  if (n == 0 || n > (1ull << 53)) return false;
  *out = n;
  return true;
}

// 1..8 (or 0..8 when `allow_empty`) distinct formats.
bool format_list(const JValue *v, bool allow_empty, std::vector<std::string> *out) {
  if (v == nullptr || v->kind != JValue::Array) return false;
  if (v->items.size() > 8 || (!allow_empty && v->items.empty())) return false;
  for (const JValue &item : v->items) {
    if (item.kind != JValue::String || !format_ok(item.text)) return false;
    if (std::find(out->begin(), out->end(), item.text) != out->end()) return false;
    out->push_back(item.text);
  }
  return true;
}

bool formats_valid(const std::vector<std::string> &formats, bool allow_empty) {
  if (formats.size() > 8 || (!allow_empty && formats.empty())) return false;
  std::set<std::string> seen;
  for (const std::string &f : formats) {
    if (!format_ok(f) || !seen.insert(f).second) return false;
  }
  return true;
}

// The parsed hello (Q1.2).
struct Hello {
  unsigned audio_codecs = 1;
  std::uint32_t audio_credit_bytes = 0;
  std::string kind;
  std::vector<std::string> formats;
  std::vector<std::string> down_formats;
  std::string credential;
  std::string client;
  std::optional<TrackView> view;
};

// False with *detail naming the first rule broken (a short [a-z0-9-] hint, never input bytes).
bool parse_hello(const std::string &text, bool audio, Hello *out, std::string *detail) {
  JValue root;
  if (!Reader(text).parse(&root)) {
    *detail = "json";
    return false;
  }
  if (root.kind != JValue::Object) {
    *detail = "not-object";
    return false;
  }
  const JValue *type = root.get("type");
  if (type == nullptr || type->kind != JValue::String || type->text != "track-hello") {
    *detail = "type";
    return false;
  }
  const JValue *protocol = root.get("protocol");
  if (protocol == nullptr || protocol->kind != JValue::String || protocol->text != (audio ? kAudioProtocolV1 : kTrackProtocolV1)) {
    *detail = "protocol";
    return false;
  }
  const JValue *kind = root.get("kind");
  if (kind == nullptr || kind->kind != JValue::String || !kind_ok(kind->text) ||
      (audio && kind->text != kKindAudio)) {
    *detail = "kind";
    return false;
  }
  out->kind = kind->text;
  if (audio) {
    if (const JValue *a = root.get("audio")) {
      const JValue *codecs = a->get("codecs");
      const JValue *samples = a->get("sample_codecs");
      const auto strings = [](const JValue *v) {
        return v && v->kind == JValue::Array && std::all_of(v->items.begin(), v->items.end(),
            [](const JValue &x) { return x.kind == JValue::String; });
      };
      if (a->kind != JValue::Object || !strings(codecs) || !strings(samples) ||
          std::none_of(codecs->items.begin(), codecs->items.end(),
              [](const JValue &x) { return x.text == "pcm16"; })) {
        *detail = "audio"; return false;
      }
      if (const auto *credit = a->get("credit_bytes")) {
        if (credit->kind != JValue::Number) { *detail = "audio"; return false; }
        const auto result = std::from_chars(credit->text.data(), credit->text.data() + credit->text.size(),
            out->audio_credit_bytes);
        if (result.ec != std::errc{} ||
            result.ptr != credit->text.data() + credit->text.size() ||
            out->audio_credit_bytes < 16384 || out->audio_credit_bytes > 1048576) {
          *detail = "audio"; return false;
        }
      }
      out->audio_codecs = 0;
      for (const auto &codec : samples->items) out->audio_codecs |= codec.text == "wav" ? 1u : codec.text == "mp3" ? 2u : codec.text == "ogg-vorbis" ? 4u : 0u;
    }
  }
  if (!format_list(root.get("formats"), false, &out->formats)) {
    *detail = "formats";
    return false;
  }
  const JValue *down = root.get("down_formats");
  if (down != nullptr && !format_list(down, true, &out->down_formats)) {
    *detail = "down-formats";
    return false;
  }
  // The credential is a string; its value is the authorization step's question (TRK5 adds a
  // capability form beside the 64-hex shared credential), capped at the message size anyway.
  const JValue *credential = root.get("credential");
  if (credential == nullptr || credential->kind != JValue::String) {
    *detail = "credential";
    return false;
  }
  out->credential = credential->text;
  const JValue *client = root.get("client");
  if (client != nullptr) {
    if (client->kind != JValue::String || !client_ok(client->text)) {
      *detail = "client";
      return false;
    }
    out->client = client->text;
  }
  const JValue *view = root.get("view");
  if (view != nullptr && view->kind != JValue::Null) {
    const JValue *stream_id = view->kind == JValue::Object ? view->get("stream_id") : nullptr;
    const JValue *connection = view->kind == JValue::Object ? view->get("connection") : nullptr;
    TrackView v;
    if (stream_id == nullptr || stream_id->kind != JValue::String || !hex32(stream_id->text) ||
        connection == nullptr || !positive_integer(*connection, &v.connection)) {
      *detail = "view";
      return false;
    }
    v.stream_id = stream_id->text;
    out->view = v;
  }
  return true;
}

void append_json_string(std::string *out, const std::string &value) {
  out->push_back('"');
  for (const char ch : value) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '"' || c == '\\') {
      out->push_back('\\');
      out->push_back(static_cast<char>(c));
    } else if (c < 0x20) {
      static const char *const hex = "0123456789abcdef";
      out->append("\\u00");
      out->push_back(hex[c >> 4]);
      out->push_back(hex[c & 0xF]);
    } else {
      out->push_back(static_cast<char>(c));
    }
  }
  out->push_back('"');
}

std::string json_quoted(const std::string &value) {
  std::string out;
  append_json_string(&out, value);
  return out;
}

#if SCENEWIRE_DEV_PATHS
std::string quoted_list(const std::vector<std::string> &values) {
  std::string out = "[";
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) out.push_back(',');
    append_json_string(&out, values[i]);
  }
  out.push_back(']');
  return out;
}

#endif

// The first entry of `preferred` (the client's order) that `offered` (the receiver's) lists.
std::string negotiate(const std::vector<std::string> &preferred, const std::vector<std::string> &offered) {
  for (const std::string &p : preferred) {
    if (std::find(offered.begin(), offered.end(), p) != offered.end()) return p;
  }
  return std::string();
}

void write_counts(JsonWriter &json, const std::string &name, const std::map<std::string, std::uint64_t> &m) {
  json.key(name).object_begin();
  for (const auto &entry : m) json.key(entry.first).unsigned_integer(entry.second);
  json.object_end();
}

}  // namespace

// ----------------------------------------------------------------------------- free functions

bool kind_name_ok(std::string_view kind) { return kind_ok(kind); }

bool format_list_ok(const std::vector<std::string> &formats, bool allow_empty) {
  return formats_valid(formats, allow_empty);
}

bool kind_reserved(std::string_view kind) {
  return kind == "clipboard" || kind == "metadata" || kind == "data";
}

bool parse_sabotage(std::string_view text, Sabotage *out) {
  if (text == "track-view-token-accepted") {
    *out = Sabotage::ViewTokenAccepted;
  } else if (text == "track-rate-off") {
    *out = Sabotage::RateOff;
  } else if (text == "track-grant-ignored") {
    *out = Sabotage::GrantIgnored;
  } else if (text == "track-no-release") {
    *out = Sabotage::NoRelease;
  } else if (text == "track-cap-mac-ignored") {
    *out = Sabotage::CapMacIgnored;
  } else if (text == "track-cap-exp-ignored") {
    *out = Sabotage::CapExpIgnored;
  } else if (text == "track-inject-no-release") {
    *out = Sabotage::InjectNoRelease;
  } else {
    *out = Sabotage::None;
    return false;
  }
  return true;
}

const char *sabotage_name(Sabotage sabotage) {
  switch (sabotage) {
    case Sabotage::ViewTokenAccepted: return "track-view-token-accepted";
    case Sabotage::RateOff: return "track-rate-off";
    case Sabotage::GrantIgnored: return "track-grant-ignored";
    case Sabotage::NoRelease: return "track-no-release";
    case Sabotage::CapMacIgnored: return "track-cap-mac-ignored";
    case Sabotage::CapExpIgnored: return "track-cap-exp-ignored";
    case Sabotage::InjectNoRelease: return "track-inject-no-release";
    case Sabotage::None: break;
  }
  return "";
}

bool sabotage_needs_caps(Sabotage sabotage) {
  return sabotage == Sabotage::CapMacIgnored || sabotage == Sabotage::CapExpIgnored;
}

bool sabotage_needs_inject(Sabotage sabotage) { return sabotage == Sabotage::InjectNoRelease; }

bool parse_kinds(const char *text, std::vector<std::string> *kinds, std::string *error) {
  kinds->clear();
  const std::string value = text != nullptr ? std::string(text) : std::string();
  if (value.empty()) return true;  // the pure path
  std::size_t start = 0;
  while (start <= value.size()) {
    std::size_t comma = value.find(',', start);
    if (comma == std::string::npos) comma = value.size();
    std::string item = value.substr(start, comma - start);
    // Spaces around an entry are ignored, as GRC_LIVE_ALLOWED_ORIGINS's.
    const std::size_t b = item.find_first_not_of(' ');
    const std::size_t e = item.find_last_not_of(' ');
    item = b == std::string::npos ? std::string() : item.substr(b, e - b + 1);
    if (item.empty()) {
      *error = "tracks-invalid: empty item in GRC_LIVE_TRACKS";
      kinds->clear();
      return false;
    }
    if (!kind_ok(item)) {
      *error = "tracks-invalid: malformed kind in GRC_LIVE_TRACKS";
      kinds->clear();
      return false;
    }
    if (std::find(kinds->begin(), kinds->end(), item) != kinds->end()) {
      *error = "tracks-invalid: duplicate kind " + item;
      kinds->clear();
      return false;
    }
    if (kind_reserved(item)) {
      *error = "tracks-reserved: " + item;
      kinds->clear();
      return false;
    }
    if (item != kKindInput && item != kKindAudio) {
      *error = "tracks-invalid: unknown kind " + item;
      kinds->clear();
      return false;
    }
    kinds->push_back(item);
    start = comma + 1;
  }
  return true;
}

bool utf8_valid(std::string_view text) {
  const auto *p = reinterpret_cast<const unsigned char *>(text.data());
  const std::size_t n = text.size();
  std::size_t i = 0;
  while (i < n) {
    const unsigned char c = p[i];
    if (c < 0x80) {
      ++i;
      continue;
    }
    std::size_t len = 0;
    std::uint32_t cp = 0;
    std::uint32_t min = 0;
    if ((c & 0xE0) == 0xC0) {
      len = 2;
      cp = c & 0x1F;
      min = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
      cp = c & 0x0F;
      min = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
      cp = c & 0x07;
      min = 0x10000;
    } else {
      return false;
    }
    if (i + len > n) return false;
    for (std::size_t k = 1; k < len; ++k) {
      if ((p[i + k] & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (p[i + k] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    i += len;
  }
  return true;
}

bool format_ok(std::string_view format) {
  const std::size_t slash = format.find('/');
  if (slash == std::string_view::npos || slash == 0 || slash > 48) return false;
  const std::string_view name = format.substr(0, slash);
  const std::string_view number = format.substr(slash + 1);
  if (name[0] < 'a' || name[0] > 'z') return false;
  for (const char c : name) {
    if (!lower_alnum(c) && c != '.' && c != '-') return false;
  }
  if (number.empty() || number.size() > 5 || number[0] == '0') return false;
  std::uint32_t n = 0;
  for (const char c : number) {
    if (c < '0' || c > '9') return false;
    n = n * 10 + static_cast<std::uint32_t>(c - '0');
  }
  return n >= 1 && n <= 65535;
}

std::string generate_credential() {
  unsigned char buf[32] = {};
  if (!fill_random(buf, sizeof(buf))) {
    return std::string();  // no entropy: the caller refuses rather than write a weak secret
  }
  static const char *const hex = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (const unsigned char b : buf) {
    out.push_back(hex[b >> 4]);
    out.push_back(hex[b & 0xF]);
  }
  return out;
}

bool write_secret_file(const std::string &path, const std::string &text) {
  return write_private_file(path, text);
}

// ----------------------------------------------------------------------------- the hub

struct TrackHub::Conn {
  bool audio = false;
  std::uint64_t audio_messages_out = 0, audio_bytes_out = 0;
  std::uint32_t conn = 0;
  std::string carrier;
  std::string origin;
  enum class Phase { Hello, Open, Closing } phase = Phase::Hello;
  std::uint64_t opened_ns = 0;
  std::uint64_t last_rx_ns = 0;
  std::uint64_t last_tx_ns = 0;
  double tokens = 0;
  std::uint64_t refill_ns = 0;
  TrackInfo info;  // source != 0 once accepted
  TrackReceiver *receiver = nullptr;
  std::uint64_t messages_in = 0;
  std::uint64_t bytes_in = 0;
#if SCENEWIRE_DEV_PATHS
  // The tap (GRC_LIVE_TAP_DIR): its hello line waits for the source or the refusal.
  std::FILE *tap = nullptr;
  std::string tap_hello;
  std::uint64_t tap_second_ns = 0;
  std::uint64_t tap_messages = 0;
  std::uint64_t tap_bytes = 0;
#endif
};

// This receiver is owned by the capture; it is never exposed to script bind().
class TrackHub::AudioReceiver final : public TrackReceiver {
 public:
  std::vector<std::string> formats() const override { return {"gsw-audio/1"}; }
  std::vector<std::string> down_formats() const override { return {}; }
  void opened(const TrackInfo &) override {}
  void message(std::uint32_t, const std::string &) override {}
  void closed(std::uint32_t, std::uint16_t, const std::string &) override {}
};

TrackHub::TrackHub(TrackConfig config, rs2::LiveTransport &transport, Log log)
    : config_(std::move(config)), transport_(transport), log_(std::move(log)) {
  for (const std::string &kind : config_.kinds) kinds_[kind];
  if (kinds_.count(kKindAudio) && config_.audio.godot_sample && audio::godot_slab().available()) config_.audio_source_armed = true;
  if (kinds_.count(kKindAudio)) audio_ = std::make_unique<audio::Hub>(config_.audio, transport_, config_.audio_synthetic_demo, config_.audio_source_armed);
  if (kinds_.count(kKindAudio) && config_.audio_source_armed) {
    audio_receiver_ = std::make_unique<AudioReceiver>();
    receivers_[kKindAudio] = audio_receiver_.get();
  }
#if SCENEWIRE_DEV_PATHS
  if (!config_.tap_dir.empty()) make_directories(config_.tap_dir);
#endif
}

TrackHub::~TrackHub() {
  stop_audio();
#if SCENEWIRE_DEV_PATHS
  for (auto &entry : conns_) close_tap(*entry.second);
#endif
}

std::int64_t TrackHub::wall_now_s() const {
  if (config_.wall_clock_s) return config_.wall_clock_s();
  return rs::wall_clock_s();
}

TrackHub::Conn *TrackHub::find(std::uint32_t conn) {
  const auto it = conns_.find(conn);
  return it == conns_.end() ? nullptr : it->second.get();
}

TrackHub::Conn *TrackHub::find_source(std::uint32_t source) {
  if (source == 0) return nullptr;
  for (auto &entry : conns_) {
    Conn &c = *entry.second;
    if (c.phase == Conn::Phase::Open && c.info.source == source) return &c;
  }
  return nullptr;
}

bool TrackHub::claims(const live::Event &e) const {
  switch (e.kind) {
    case live::Event::Opened:
      return e.subprotocol == kTrackSubprotocolV1 ||
             (e.subprotocol == kAudioSubprotocolV1 && kinds_.count(kKindAudio));
    case live::Event::Text:
    case live::Event::Closed:
      return conns_.count(e.conn) != 0;
    default:
      return false;
  }
}

TrackHub::KindStats *TrackHub::stats(const std::string &kind) {
  const auto it = kinds_.find(kind);
  return it == kinds_.end() ? nullptr : &it->second;
}

const TrackHub::KindStats *TrackHub::kind_stats(const std::string &kind) const {
  const auto it = kinds_.find(kind);
  return it == kinds_.end() ? nullptr : &it->second;
}

void TrackHub::count_refused(const std::string &kind, const std::string &key) {
  KindStats *s = stats(kind);
  if (s != nullptr) {
    ++s->refused[key];
  } else {
    ++refused_[key];
  }
}

bool TrackHub::text_out(Conn &c, std::string text) {
  c.last_tx_ns = now_ns_;
  const bool ok = c.audio ? audio_->sender().text(c.conn, std::move(text)) :
      transport_.send_text(c.conn, std::move(text));
  if (c.audio) audio_drain();
  if (!ok) {
    KindStats *s = stats(c.info.kind);
    if (s != nullptr) ++s->faults["send-failed"];
  }
  return ok;
}

#if SCENEWIRE_DEV_PATHS
void TrackHub::tap(Conn &c, const std::string &line) {
  if (config_.tap_dir.empty()) return;
  if (c.tap == nullptr) {
    const std::string name = c.info.source != 0 ? "track-" + std::to_string(c.info.source) + ".jsonl"
                                                : "track-conn-" + std::to_string(c.conn) + ".jsonl";
    c.tap = open_file(path_join(config_.tap_dir, name), "wb");
    if (c.tap == nullptr) return;
    if (!c.tap_hello.empty()) {
      std::fputs(c.tap_hello.c_str(), c.tap);
      std::fputc('\n', c.tap);
      c.tap_hello.clear();
    }
  }
  std::fputs(line.c_str(), c.tap);
  std::fputc('\n', c.tap);
  std::fflush(c.tap);
}

void TrackHub::tap_counts(Conn &c, bool force) {
  if (c.tap == nullptr) return;
  // Each elapsed second with traffic gets one line; `force` (a close) flushes a partial second.
  if (c.tap_messages == 0 && c.tap_bytes == 0) return;
  (void)force;
  tap(c, "{\"event\":\"counts\",\"t_ns\":" + std::to_string(c.tap_second_ns) +
             ",\"messages\":" + std::to_string(c.tap_messages) +
             ",\"bytes\":" + std::to_string(c.tap_bytes) + "}");
  c.tap_messages = 0;
  c.tap_bytes = 0;
}

void TrackHub::close_tap(Conn &c) {
  if (c.tap != nullptr) {
    std::fclose(c.tap);
    c.tap = nullptr;
  }
}

#endif
std::string TrackHub::error_json(const std::string &reason, const std::string &detail) {
  return "{\"type\":\"track-error\",\"reason\":" + json_quoted(reason) + ",\"detail\":" + json_quoted(detail) + "}";
}

void TrackHub::on_event(const live::Event &e, std::uint64_t now_ns) {
  now_ns_ = now_ns;
  switch (e.kind) {
    case live::Event::Opened: {
      auto c = std::make_unique<Conn>();
      c->audio = e.subprotocol == kAudioSubprotocolV1;
      c->conn = e.conn;
      if (c->audio) audio_->sender().add(e.conn, e.carrier);
      c->carrier = e.carrier;
      c->origin = e.origin;
      c->opened_ns = now_ns;
      c->last_rx_ns = now_ns;
      c->last_tx_ns = now_ns;
      Conn &ref = *c;
      conns_[e.conn] = std::move(c);
      if (ended_) {
        // T13: after close_all, a late track connection is closed the same way at once.
        refuse(ref, end_code_, end_reason_, std::string());
      }
      return;
    }
    case live::Event::Text: {
      Conn *c = find(e.conn);
      if (c == nullptr) return;
      c->last_rx_ns = now_ns;
      if (c->phase == Conn::Phase::Hello) {
        on_hello(*c, e.text, now_ns);
      } else if (c->phase == Conn::Phase::Open) {
        on_payload(*c, e, now_ns);
      }
      // Closing: a refused or closing track's late texts are dropped (Q1.3).
      return;
    }
    case live::Event::Closed: {
      Conn *c = find(e.conn);
      if (c == nullptr) return;
      if (c->phase == Conn::Phase::Open) {
        // The peer (or the network) ended an open track: its one closed() (T8).
        const std::string key = "peer-" + std::to_string(e.code);
        KindStats *s = stats(c->info.kind);
        if (s != nullptr) ++s->closes[key];
#if SCENEWIRE_DEV_PATHS
        tap_counts(*c, true);
        tap(*c, "{\"event\":\"close\",\"by\":\"peer\",\"code\":" + std::to_string(e.code) +
                    ",\"reason\":" + json_quoted(e.reason) + ",\"messages\":" +
                    std::to_string(c->messages_in) + "}");
#endif
        log_("live: track close source=" + std::to_string(c->info.source) + " code=" +
             std::to_string(e.code) + " reason=" + (e.reason.empty() ? key : e.reason) +
             " messages=" + std::to_string(c->messages_in));
        c->phase = Conn::Phase::Closing;
        if (config_.sabotage != Sabotage::NoRelease) {
          report_closed(e.conn, e.code, e.reason.empty() ? key : e.reason);
        }
        changed_ = true;
      }
#if SCENEWIRE_DEV_PATHS
      Conn *again = find(e.conn);
      if (again != nullptr) close_tap(*again);
#endif
      if (c->audio) { audio_drain(); audio_->removed(e.conn); changed_ = true; }
      conns_.erase(e.conn);
      return;
    }
    default:
      return;
  }
}

void TrackHub::on_hello(Conn &c, const std::string &text, std::uint64_t now_ns) {
  (void)now_ns;
  if (!utf8_valid(text)) {
    refuse(c, 1007, "track-utf8", std::string());
    return;
  }
  Hello hello;
  std::string detail;
  if (!parse_hello(text, c.audio, &hello, &detail)) {
    refuse(c, 1002, "track-protocol", detail);
    return;
  }
  if (c.audio && hello.audio_credit_bytes && c.carrier != "ws") {
    refuse(c, 1002, "track-protocol", "audio");
    return;
  }
  c.info.kind = hello.kind;
  c.info.client = hello.client;
  c.info.view = hello.view;
  c.info.carrier = c.carrier;
  c.info.origin = c.origin;
#if SCENEWIRE_DEV_PATHS
  if (!config_.tap_dir.empty()) {
    // The hello with its credential redacted (Q9): never secret material in a tap.
    std::string line = "{\"event\":\"hello\",\"kind\":" + json_quoted(hello.kind) +
                       ",\"formats\":" + quoted_list(hello.formats) +
                       ",\"down_formats\":" + quoted_list(hello.down_formats) +
                       ",\"credential\":\"<redacted>\",\"client\":" + json_quoted(hello.client) +
                       ",\"view\":" +
                       (hello.view ? "{\"stream_id\":" + json_quoted(hello.view->stream_id) +
                                         ",\"connection\":" + std::to_string(hello.view->connection) + "}"
                                   : std::string("null")) +
                       ",\"carrier\":" + json_quoted(c.carrier) + "}";
    c.tap_hello = std::move(line);
  }
#endif
  // 2. The grant (GRC_LIVE_TRACKS).
  const bool granted = (c.audio || hello.kind != kKindAudio) &&
      std::find(config_.kinds.begin(), config_.kinds.end(), hello.kind) != config_.kinds.end();
  if (!granted && config_.sabotage != Sabotage::GrantIgnored) {
    refuse(c, 1008, "track-kind-refused", std::string());
    return;
  }
  // 3. The kind's credential, never the view token (T5).
  const bool view_token = !config_.view_token.empty() &&
                          live::constant_time_equals(hello.credential, config_.view_token);
  if (view_token && config_.sabotage != Sabotage::ViewTokenAccepted) {
    refuse(c, 1008, "track-unauthorized", "view-token");
    return;
  }
  if (!view_token && config_.caps == CapsMode::Hmac) {
    // TRK5: a per-viewer capability (rs_track_caps.h), checked against the wall clock.
    if (hello.credential.empty()) {
      refuse(c, 1008, "track-unauthorized", "missing");
      return;
    }
    caps::Ignore ignore;
    ignore.mac = config_.sabotage == Sabotage::CapMacIgnored;
    ignore.exp = config_.sabotage == Sabotage::CapExpIgnored;
    const caps::Verdict verdict =
        caps::verify(config_.cap_key, hello.credential, hello.kind, wall_now_s(), ignore);
    if (!verdict.ok) {
      refuse(c, 1008, "track-unauthorized", verdict.detail);
      return;
    }
    c.info.subject = verdict.subject;
  } else if (!view_token) {
    const auto cred = config_.credentials.find(hello.kind);
    const bool ok = cred != config_.credentials.end() && !cred->second.empty() &&
                    live::constant_time_equals(hello.credential, cred->second);
    if (!ok) {
      refuse(c, 1008, "track-unauthorized", hello.credential.empty() ? "missing" : "wrong");
      return;
    }
  }
  // 4. A receiver for the kind.
  if (c.audio && audio_->cue_source() && !audio_receiver_) {
    audio_receiver_ = std::make_unique<AudioReceiver>();
    receivers_[kKindAudio] = audio_receiver_.get();
  }
  const auto bound = receivers_.find(hello.kind);
  if (bound == receivers_.end() || bound->second == nullptr) {
    refuse(c, 1013, "track-no-receiver", std::string());
    return;
  }
  TrackReceiver *receiver = bound->second;
  // 5. A common up format; the down format is optional.
  const std::string format = negotiate(hello.formats, receiver->formats());
  if (format.empty()) {
    refuse(c, 1008, "track-format-refused", std::string());
    return;
  }
  const std::string down_format = negotiate(hello.down_formats, receiver->down_formats());
  c.info.source = next_source_++;
  c.info.format = format;
  c.info.down_format = down_format;
  c.receiver = receiver;
  c.phase = Conn::Phase::Open;
  c.tokens = static_cast<double>(config_.burst);
  c.refill_ns = c.last_rx_ns;
  const std::string ready =
      "{\"type\":\"track-ready\",\"protocol\":\"" + std::string(c.audio ? kAudioProtocolV1 : kTrackProtocolV1) +
      "\",\"source\":" + std::to_string(c.info.source) + ",\"kind\":" + json_quoted(c.info.kind) +
      ",\"format\":" + json_quoted(format) +
      ",\"down_format\":" + (down_format.empty() ? std::string("null") : json_quoted(down_format)) +
      ",\"keepalive_ms\":" + std::to_string(config_.keepalive_ms) +
      ",\"max_message_bytes\":" + std::to_string(config_.max_message_bytes) +
      ",\"rate\":{\"messages_per_second\":" + std::to_string(config_.rate_per_s) +
      ",\"burst\":" + std::to_string(config_.burst) + "}" +
      (c.audio ? ",\"audio\":{\"clock_us\":" + std::to_string(now_ns_ / 1000) +
          audio_->ready(c.conn) : "") + "}";
  text_out(c, ready);
#if SCENEWIRE_DEV_PATHS
  c.tap_second_ns = c.last_rx_ns;
  tap(c, "{\"event\":\"ready\",\"source\":" + std::to_string(c.info.source) + ",\"format\":" +
             json_quoted(format) + ",\"down_format\":" +
             (down_format.empty() ? std::string("null") : json_quoted(down_format)) +
             (config_.caps == CapsMode::Hmac ? ",\"subject\":" + json_quoted(c.info.subject) : std::string()) + "}");
#endif
  KindStats *s = stats(c.info.kind);
  if (s != nullptr) ++s->opened;
  changed_ = true;
  log_("live: track open source=" + std::to_string(c.info.source) + " kind=" + c.info.kind +
       " format=" + format + " carrier=" + c.carrier + " origin=" + (c.origin.empty() ? "-" : c.origin) +
       (c.info.subject.empty() ? std::string() : " subject=" + c.info.subject));
  // Q4: opened() only after track-ready was queued.
  const TrackInfo info = c.info;
  if (c.audio) { audio_->opened(c.conn, hello.audio_codecs, hello.audio_credit_bytes); audio_drain(); }
  receiver->opened(info);
}

void TrackHub::on_payload(Conn &c, const live::Event &e, std::uint64_t now_ns) {
  // T9: the token bucket over every client text, keepalives included. Over it: close, never drop.
  if (now_ns > c.refill_ns) {
    const double add = static_cast<double>(now_ns - c.refill_ns) * config_.rate_per_s / 1e9;
    c.tokens = std::min(static_cast<double>(config_.burst), c.tokens + add);
    c.refill_ns = now_ns;
  }
  if (c.tokens < 1.0 && config_.sabotage != Sabotage::RateOff) {
    host_close(c.conn, 1008, "track-rate", std::string(), true);
    return;
  }
  c.tokens -= 1.0;
  if (e.text.size() > config_.max_message_bytes) {
    // A consumer carrier with a larger cap than max_inbound_text: never skipped, closed (Q4).
    host_close(c.conn, 1009, "message-too-large", std::string(), true);
    return;
  }
  if (!utf8_valid(e.text)) {
    host_close(c.conn, 1007, "track-utf8", std::string(), true);
    return;
  }
  if (e.text.empty()) return;  // T10: a keepalive, never delivered
  ++c.messages_in;
  c.bytes_in += e.text.size();
#if SCENEWIRE_DEV_PATHS
  ++c.tap_messages;
  c.tap_bytes += e.text.size();
#endif
  KindStats *s = stats(c.info.kind);
  if (s != nullptr) {
    ++s->messages_in;
    s->bytes_in += e.text.size();
  }
  // Input texts are delivered verbatim; audio owns its payload grammar.
  if (c.audio) {
    if (!audio_->message(c.conn, e.text)) host_close(c.conn, 1002, "audio-protocol", std::string(), true);
    audio_drain();
  } else {
    c.receiver->message(c.info.source, e.text);
  }
}

void TrackHub::refuse(Conn &c, std::uint16_t code, const std::string &reason, const std::string &detail) {
  // The view token always, and with capabilities every detail, is counted apart.
  const std::string key =
      reason == "track-unauthorized" && (detail == "view-token" || config_.caps == CapsMode::Hmac)
          ? reason + ":" + detail
          : reason;
  count_refused(c.info.kind, key);
  log_("live: track refused reason=" + reason + " detail=" + (detail.empty() ? "-" : detail) +
       " carrier=" + c.carrier);
#if SCENEWIRE_DEV_PATHS
  if (!config_.tap_dir.empty()) {
    tap(c, "{\"event\":\"error\",\"reason\":" + json_quoted(reason) + ",\"detail\":" + json_quoted(detail) +
               ",\"code\":" + std::to_string(code) + "}");
  }
#endif
  c.phase = Conn::Phase::Closing;
  text_out(c, error_json(reason, detail));
  transport_close(c, code, reason);
}

void TrackHub::report_closed(std::uint32_t conn, std::uint16_t code, const std::string &reason) {
  Conn *c = find(conn);
  if (c == nullptr || c->receiver == nullptr || c->info.source == 0) return;
  TrackReceiver *receiver = c->receiver;
  const std::uint32_t source = c->info.source;
  c->receiver = nullptr;  // exactly once
  KindStats *s = stats(c->info.kind);
  if (s != nullptr) ++s->closed;
  receiver->closed(source, code, reason);
}

void TrackHub::host_close(std::uint32_t conn, std::uint16_t code, const std::string &reason,
                          const std::string &detail, bool notify) {
  Conn *c = find(conn);
  if (c == nullptr || c->phase == Conn::Phase::Closing) return;
  const bool was_open = c->phase == Conn::Phase::Open;
  if (!was_open) {
    refuse(*c, code, reason, detail);
    return;
  }
  KindStats *s = stats(c->info.kind);
  if (s != nullptr) ++s->closes[reason];
#if SCENEWIRE_DEV_PATHS
  tap_counts(*c, true);
  tap(*c, "{\"event\":\"close\",\"by\":\"host\",\"code\":" + std::to_string(code) +
              ",\"reason\":" + json_quoted(reason) + ",\"messages\":" + std::to_string(c->messages_in) + "}");
#endif
  log_("live: track close source=" + std::to_string(c->info.source) + " code=" + std::to_string(code) +
       " reason=" + reason + " messages=" + std::to_string(c->messages_in));
  c->phase = Conn::Phase::Closing;
  if (notify) text_out(*c, error_json(reason, detail));
  transport_close(*c, code, reason);
  changed_ = true;
  report_closed(conn, code, reason);
}

void TrackHub::transport_close(Conn &c, std::uint16_t code, const std::string &reason) {
  if (c.audio) { audio_->sender().close(c.conn, code, reason); audio_drain(); }
  else transport_.close(c.conn, code, reason);
}
void TrackHub::audio_drain() {
  if (!audio_) return;
  audio_->sender().frame();
  for (auto &[id, c] : conns_) {
    if (!c->audio) continue;
    const auto current = audio_->sender().stats(id);
    if (auto *s = stats(c->info.kind)) {
      s->messages_out += current.payload_messages - c->audio_messages_out;
      s->bytes_out += current.payload_bytes - c->audio_bytes_out;
    }
    c->audio_messages_out = current.payload_messages; c->audio_bytes_out = current.payload_bytes;
  }
  for (const auto &close : audio_->sender().take_closes()) {
    Conn *c = find(close.conn);
    if (!c) continue;
    if (c->phase == Conn::Phase::Open) {
      if (auto *s = stats(c->info.kind)) ++s->closes[close.reason];
      c->phase = Conn::Phase::Closing;
      report_closed(close.conn, close.code, close.reason);
      changed_ = true;
    }
    transport_.close(close.conn, close.code, close.reason);
  }
}
void TrackHub::stop_audio() {
  if (audio_) { audio_->shutdown(); audio_drain(); }
}

void TrackHub::tick(std::uint64_t now_ns) {
  now_ns_ = now_ns;
  audio_drain();
  const std::uint64_t keepalive_ns = static_cast<std::uint64_t>(config_.keepalive_ms) * kNsPerMs;
  const std::uint64_t hello_ns = config_.hello_timeout_ms * kNsPerMs;
  std::vector<std::uint32_t> ids;
  ids.reserve(conns_.size());
  for (const auto &entry : conns_) ids.push_back(entry.first);
  for (const std::uint32_t id : ids) {
    Conn *c = find(id);
    if (c == nullptr) continue;
    if (c->phase == Conn::Phase::Hello) {
      if (now_ns >= c->opened_ns + hello_ns) refuse(*c, 1002, "track-hello-timeout", std::string());
      continue;
    }
    if (c->phase != Conn::Phase::Open) continue;
    if (now_ns >= c->last_rx_ns + 3 * keepalive_ns) {
      host_close(id, 1001, "track-idle", std::string(), true);
      continue;
    }
    if (now_ns >= c->last_tx_ns + keepalive_ns) {
      text_out(*c, std::string());  // T10: the host's keepalive
    }
#if SCENEWIRE_DEV_PATHS
    if (now_ns >= c->tap_second_ns + kNsPerS) {
      tap_counts(*c, false);
      c->tap_second_ns = now_ns;
    }
#endif
  }
}

bool TrackHub::bind(const std::string &kind, TrackReceiver *receiver, std::string *error) {
  const auto fail = [error](const char *why) {
    if (error != nullptr) *error = why;
    return false;
  };
  if (kind == kKindAudio) return fail("track-kind-bound");
  if (receiver == nullptr || !kind_ok(kind)) return fail("track-kind-invalid");
  if (!formats_valid(receiver->formats(), false) || !formats_valid(receiver->down_formats(), true)) {
    return fail("track-formats-invalid");
  }
  const auto it = receivers_.find(kind);
  if (it != receivers_.end() && it->second != receiver) return fail("track-kind-bound");
  receivers_[kind] = receiver;
  return true;
}

void TrackHub::unbind(TrackReceiver *receiver) {
  std::vector<std::uint32_t> ids;
  for (const auto &entry : conns_) {
    if (entry.second->phase == Conn::Phase::Open && entry.second->receiver == receiver) {
      ids.push_back(entry.first);
    }
  }
  for (const std::uint32_t id : ids) host_close(id, 1013, "track-receiver-gone", std::string(), true);
  for (auto it = receivers_.begin(); it != receivers_.end();) {
    it = it->second == receiver ? receivers_.erase(it) : std::next(it);
  }
}

bool TrackHub::send(std::uint32_t source, std::string text) {
  Conn *c = find_source(source);
  if (c == nullptr || c->info.down_format.empty() || text.empty() ||
      text.size() > config_.max_message_bytes || !utf8_valid(text)) {
    return false;
  }
  const std::size_t bytes = text.size();
  if (!text_out(*c, std::move(text))) return false;
  KindStats *s = stats(c->info.kind);
  if (s != nullptr) {
    ++s->messages_out;
    s->bytes_out += bytes;
  }
  return true;
}

bool TrackHub::close(std::uint32_t source, std::uint16_t code) {
  if (code != 1000 && (code < 4000 || code > 4999)) return false;
  Conn *c = find_source(source);
  if (c == nullptr) return false;
  host_close(c->conn, code, "track-closed", std::string(), true);
  return true;
}

void TrackHub::close_all(std::uint16_t code, const std::string &reason) {
  ended_ = true;
  end_code_ = code;
  end_reason_ = reason;
  std::vector<std::uint32_t> ids;
  for (const auto &entry : conns_) ids.push_back(entry.first);
  for (const std::uint32_t id : ids) {
    Conn *c = find(id);
    if (c == nullptr || c->phase == Conn::Phase::Closing) continue;
    host_close(id, code, reason, std::string(), true);
  }
}

bool TrackHub::take_changed() {
  // Audio has live counters even when its sockets stay open. With no audio socket,
  // change/stop snapshots suffice and there is no periodic evidence work.
  if (audio_ && now_ns_ >= audio_evidence_ns_ + kNsPerS &&
      std::any_of(conns_.begin(), conns_.end(), [](const auto &entry) { return entry.second->audio; })) {
    changed_ = true; audio_evidence_ns_ = now_ns_;
  }
  const bool was = changed_;
  changed_ = false;
  return was;
}

std::size_t TrackHub::open_tracks() const {
  std::size_t n = 0;
  for (const auto &entry : conns_) n += entry.second->phase == Conn::Phase::Open ? 1 : 0;
  return n;
}

std::string TrackHub::json(const Extras &extras) const {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-live-tracks/1"));
  json.key("kinds").array_begin();
  for (const std::string &k : config_.kinds) json.string(k);
  json.array_end();
  json.key("max_tracks").unsigned_integer(extras.max_tracks);
  json.key("admitted_max").unsigned_integer(extras.admitted_max);
  json.key("keepalive_ms").unsigned_integer(config_.keepalive_ms);
  json.key("rate").object_begin();
  json.key("messages_per_second").unsigned_integer(config_.rate_per_s);
  json.key("burst").unsigned_integer(config_.burst);
  json.object_end();
  if (config_.inject_mode.empty()) {
    json.field_null("inject");
  } else {
    json.key("inject").object_begin();
    json.field("mode", config_.inject_mode);
    json.field("addon_sha256", config_.inject_addon_sha256);
    json.object_end();
  }
  json.field("caps", std::string(config_.caps == CapsMode::Hmac ? "hmac" : "shared"));
  json.key("carriers").array_begin();
  for (const CarrierTracks &c : extras.carriers) {
    json.object_begin();
    json.field("name", c.name);
    if (c.tracks.has_value()) {
      json.field("tracks", *c.tracks);
    } else {
      json.field_null("tracks");
    }
    json.object_end();
  }
  json.array_end();
  json.key("tracks").object_begin();
  for (const auto &entry : kinds_) {
    const KindStats &s = entry.second;
    json.key(entry.first).object_begin();
    const auto bound = receivers_.find(entry.first);
    json.field("bound", bound != receivers_.end());
    json.key("formats").array_begin();
    if (bound != receivers_.end()) {
      for (const std::string &f : bound->second->formats()) json.string(f);
    }
    json.array_end();
    json.key("down_formats").array_begin();
    if (bound != receivers_.end()) {
      for (const std::string &f : bound->second->down_formats()) json.string(f);
    }
    json.array_end();
    json.key("opened").unsigned_integer(s.opened);
    json.key("closed").unsigned_integer(s.closed);
    json.key("messages_in").unsigned_integer(s.messages_in);
    json.key("bytes_in").unsigned_integer(s.bytes_in);
    json.key("messages_out").unsigned_integer(s.messages_out);
    json.key("bytes_out").unsigned_integer(s.bytes_out);
    write_counts(json, "refused", s.refused);
    write_counts(json, "closes", s.closes);
    write_counts(json, "faults", s.faults);
    json.object_end();
  }
  json.object_end();
  write_counts(json, "refused", refused_);
  json.field_or_null("sabotage", sabotage_name(config_.sabotage));
  json.object_end();
  return json.take();
}

}  // namespace tracks
}  // namespace rs
}  // namespace grc
