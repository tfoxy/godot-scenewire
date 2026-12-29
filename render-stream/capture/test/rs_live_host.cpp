#include "rs_audio_reference.h"
// Test-only live host for the Node interop self-test (scripts/test/self-test-rs-ws.ts).
// Not linked into render_stream_capture. It wires the production
// pieces exactly as entry.cpp does -- grc::live::Server (rs_ws) with the view subprotocol and the
// Origin allowlist, and grc::rs2::Hub (rs_live) with its hello token check -- around a fixed
// one-item scene instead of the mirror, so an independent client can drive /24 connections,
// the hello token, the 403s and the CORS preflight end to end over real loopback sockets without
// an engine.
//
// Configuration is read from the same environment variables entry.cpp reads, with the same
// rules, so the sabotage cases exercise the same switches:
//   GRC_LIVE_ALLOWED_ORIGINS    comma list (rs_ws.h parse_allowed_origins); invalid -> exit 2
//   GRC_LIVE_CREDIT_WINDOW_MAX  1..8 (default 8); invalid -> exit 2
//   GRC_SABOTAGE                no-cors | accept-any-origin | token-ignored (anything else -> 2)
//   GRC_LIVE_EXPOSE             CAR2: loopback (default) | lan; with --token and
//                               GRC_LIVE_ALLOWED_ORIGINS it follows entry.cpp's refusals
//                               (expose-invalid, lan-needs-token, lan-needs-origins; exit 2)
//   GRC_LIVE_LISTEN             CAR2: <host>:<port> of `ws` (default 127.0.0.1 and --port); the
//                               host needs GRC_LIVE_EXPOSE=lan unless loopback (non-loopback; 2)
//   GRC_LIVE_WT_LISTEN          CAR2: the same for `wt` (default 127.0.0.1 and --wt-port)
// and from flags:
//   --latency-bench-frames=N small /16 fixture with async formation at 60 Hz for N frames
//   --benchmark=24 engine-free animated scene, anchored 60 Hz callbacks (default: old fixture)
//   --items=N         benchmark rectangle count (default 1024)
//   --frames=N        stop after N callbacks (default 0: until signal)
//                     benchmark summaries also write PATH.timeline.jsonl once per second
//   --audio           arm an empty synthetic audio source (grants audio when --tracks is absent)
//   --audio-demo      arm synthetic samples, voice/cue/take events and a subscribed lane
//   --audio-link      synthetic host through a queued in-process grc-audio-link/1
//   --audio-link-relay-to-all test-only sabotage of per-client take routing
//   --port=N          0 (default) binds an ephemeral port
//   --token=VALUE     a bearer session: VALUE is required on GETs and in the hello's `token`
//   --max-clients=N   WebSocket admission limit (default 4)
//   --summary=PATH    on SIGTERM/SIGINT, write the hub's live-summary.json (with the serving
//                     totals) to PATH after the linger
//   --carriers=LIST   CAR3: the carriers to start, as GRC_LIVE_CARRIERS (default ws); `wt`
//                     loads the net module (--net-module=PATH, else beside this binary) and
//                     binds UDP --wt-port=N (default 0, ephemeral) with a self-signed certificate
//   --tap-dir=DIR     the hub's tap (rs_live.h LiveConfig::tap_dir; absolute)
//   --audio-commands=FILE with --audio-demo: start/stop/pair/cue; --audio-link: cue/link-down
//   --audio-demo-mp3  with --audio-demo and the grant: also registers rs_audio_demo_mp3.h's sample,
//                     prints `RS_AUDIO_ASSET <codec> <lookups>` as its variants are asked for, and
//                     takes the commands mp3 (play it), quiet (the lane's group gain to 0), hold
//                     and release (nothing here: the test's relay acts on them)
//   --evidence-dir=DIR where wt writes live-cert-sha256, and live-carriers.json at stop
//   every other name in --carriers is an in-memory
//   consumer carrier (rs_mem_carrier.h) registered through grc_carrier_register, found with
//   dlsym(RTLD_DEFAULT) (this binary exports it, as the capture library does), before the set is
//   built; `ws` starts only when listed. Also registered: `idle`, never listed, which must never
//   start and be destroyed once.
//   --mem-connections=N connections each in-memory carrier opens (default 1)
//   --mem-fault=F       double-release: the third binary buffer is released twice (sabotage)
//   --mem-out=DIR       where each in-memory carrier writes mem-<name>.json and its bytes
//   --skip-register=NAME a listed name left unregistered (carrier-unregistered; exit 2)
//   --big-resource-mib=N also serves hash 22...2: a GRT1 body of N MiB held zstd at rest in a
//                     ServedResources, as the capture holds a texture body (resource-path costs)
//   --textures=N      instead of the one rectangle, N items (1..32), each drawing its own RGBA8
//                     texture: deterministic texels, served as a resource under its SHA-256. The
//                     sizes cycle 16, 64 and 256 texels a side; every other one is noise, the rest
//                     are smooth and held zstd at rest; `ws` codes GETs as the capture does
//   --register-checks   first registers the refused cases (bad version, short size, a null entry
//                       point, a bad name, ws, wt, a duplicate) and prints each result
//   stdout, CAR6: "RS_LIVE_HOST_REGISTER <case> <result>" per registration, including `late`
//   (one attempt after live started), and at the end "RS_LIVE_HOST_EXT <name> starts=<n>
//   destroys=<n>" per registered carrier.
// CAR4: GRC_LIVE_TLS_CERT/GRC_LIVE_TLS_KEY (as entry.cpp) make `ws` serve wss beside ws through the
// net module's TLS session (--net-module, as for wt); a pair the module refuses exits 2 with
// `tls-config-invalid`. Then stdout adds "RS_LIVE_HOST_TLS_SHA256 <hex>" after the port lines and
// "RS_LIVE_HOST_TLS_STATS connections=N handshakes=N failed=N plaintext_loopback=N
// tls_required=N plaintext_lan=N" at stop. GRC_LIVE_LAN_PLAINTEXT=allow (D12, as entry.cpp, through
// rs_expose.h: needs GRC_LIVE_EXPOSE=lan, else `lan-plaintext-invalid`, exit 2) serves plaintext
// from LAN peers too, and live-carriers.json records it as `ws`'s lan_plaintext.
// stdout: "RS_LIVE_HOST_PORT <port>" first (with wt, then "RS_LIVE_HOST_WT_PORT <port>" and
// "RS_LIVE_HOST_CERT_SHA256 <hex>"), then one line per transport event, in the formats
// entry.cpp logs to stdout.log where it has one (`live: 403 origin <origin> <method> <route>`).
//
// The transport is the CarrierSet (rs_carrier_set.h) with `ws` at index 0, as in entry.cpp.
//
// --tracks=<kinds> builds the same TrackHub entry.cpp builds
// (rs_tracks.h, the kinds parsed by parse_kinds) and routes track connections to it before the
// view Hub, exactly as live_drain does; its credentials are written to
// <--evidence-dir>/live-track-<kind>-token (required) and stdout prints
// "RS_LIVE_HOST_TRACK_TOKEN_FILE <path>" per kind. --max-tracks=N (default 4),
// --track-rate=N (default 1000/s, burst twice it), --track-keepalive-ms=N (default 1000) and
// --hello-timeout-ms=N (default 5000) are its knobs. An in-host test receiver binds every granted
// kind (--track-receiver=none binds nothing; --track-formats=a,b and --track-down-formats=a,b
// set what it declares, default gsw-input/1 and none; --track-echo sends each up payload back as
// a down payload) and records opened/message/closed as JSON lines to --track-out=FILE -- the only
// place a payload is ever written, so the self-test can compare them (test-only). GRC_SABOTAGE
// also takes the four track sabotages (track-view-token-accepted, track-rate-off,
// track-grant-ignored, track-no-release). TRK5: --track-caps=hmac serves per-viewer capabilities
// (rs_track_caps.h) instead: the key goes to <--evidence-dir>/live-track-cap-key, stdout prints
// "RS_LIVE_HOST_TRACK_CAP_KEY_FILE <path>" instead of the token files, the receiver's opened line
// carries the `subject`, and GRC_SABOTAGE also takes track-cap-mac-ignored and
// track-cap-exp-ignored (both need --track-caps=hmac). At stop the tracks close 1001 `stream-ended` before
// the view linger, and <--evidence-dir>/live-tracks.json is written (also after every change).

#include "rs_page_allocator.h"
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "report.h"
#include "rs2_golden_states.h"
#include "rs2_snapshot.h"
#include <dlfcn.h>
#include <array>
#include <atomic>
#include <fstream>

#include "rs_carrier_ext.h"
#include "rs_carrier_set.h"
#include "rs_mem_carrier.h"
#include "rs_expose.h"
#include "rs_net_module.h"
#include "rs_live.h"
#include "rs_track_caps.h"
#include "rs_tracks.h"
#include "rs_sha256.h"
#include "rs_payload_rest.h"
#include "rs_texture_payload.h"
#include "rs_publish.h"
#include "rs_resource_store.h"
#include "rs_ws.h"
#include "rs_audio_demo_mp3.h"

namespace {

using namespace grc::rs2;  // NOLINT

volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

// The one servable resource, by hash; anything else is 404 (rs_ws_echo.cpp's kHash1MiB pattern,
// shorter).
constexpr std::string_view kHash = "1111111111111111111111111111111111111111111111111111111111111111";

class FixedSource : public grc::live::ResourceSource {
 public:
  FixedSource() {
    std::vector<std::uint8_t> body(1024);
    for (std::size_t i = 0; i < body.size(); ++i) body[i] = static_cast<std::uint8_t>(i % 251);
    body_ = std::make_shared<const ::grc::rs::PageBytes>(std::move(body));
  }
  // --big-resource-mib: a GRT1 body of `mib` MiB of texture-like texels, coded zstd at rest and
  // held in a ServedResources exactly as the capture holds a texture body, under kBigHash.
  // --audio-demo: the synthetic source's two WAVs, its take and its sample, and with
  // --audio-demo-mp3 that sample's two variants.
  struct HeldWav {
    std::shared_ptr<const ::grc::rs::PageBytes> bytes;
    std::string hash;
    std::atomic<std::uint64_t> hits{0};
    /// The hits the audio evidence has been told of, and those printed.
    std::uint64_t recorded = 0;
    std::uint64_t printed = 0;
    const char *codec = "wav";
  };
  std::array<HeldWav, 4> audio;
  void hold_audio(bool mp3) {
    const auto hold = [](HeldWav &wav, std::vector<std::uint8_t> bytes) {
      wav.bytes = std::make_shared<const ::grc::rs::PageBytes>(std::move(bytes));
      wav.hash = grc::sha256_hex(wav.bytes->data(), wav.bytes->size());
    };
    hold(audio[0], grc::audio::Hub::synthetic_wav());
    hold(audio[1], grc::audio::Hub::synthetic_sample_wav());
    if (!mp3) return;
    hold(audio[2], demo_mp3::mp3());
    audio[2].codec = "mp3";
    hold(audio[3], demo_mp3::wav());
  }
  void hold_big(std::size_t mib) {
    const std::size_t data = mib << 20;
    std::vector<std::uint8_t> b = {'G', 'R', 'T', '1', '\r', '\n', 0x1a, '\n', 2, 0, 0, 0, '{', '}'};
    for (int shift = 0; shift < 32; shift += 8) b.push_back(static_cast<std::uint8_t>((data >> shift) & 0xff));
    b.reserve(b.size() + data);
    std::uint32_t noise = 0x9e3779b9u;
    for (std::size_t i = 0; i < data; ++i) {
      noise = noise * 1664525u + 1013904223u;
      const std::size_t texel = i / 4;
      const std::uint8_t base = static_cast<std::uint8_t>((i % 4 == 3) ? 255 : (texel % 2048) / 8 + (texel / 2048) % 64);
      b.push_back(static_cast<std::uint8_t>(base + ((noise >> 28) & 3)));
    }
    grc::rs::RestConfig rest;
    rest.coding = grc::rs::RestCoding::Zstd;
    grc::rs::set_rest_config(rest);
    grc::rs::PayloadPtr payload = std::make_shared<grc::rs::PayloadBytes>(std::move(b));
    grc::rs::code_at_rest(&payload);
    std::fprintf(stderr, "rs_live_host: big resource %s identity %llu held %llu (%s)\n", std::string(kBigHash).c_str(),
                 static_cast<unsigned long long>(payload->identity_size()),
                 static_cast<unsigned long long>(payload->size()), payload->coded() ? "zstd" : "identity");
    big_ = std::make_unique<grc::rs::ServedResources>();
    const grc::rs::PayloadMap map = {{std::string(kBigHash), payload}};
    std::vector<grc::rs::ServeEvent> events;
    big_->pin({&map}, 1, &events);
  }
  // --textures: the scene's payloads, held as the capture holds them.
  void hold_textures(const grc::rs::PayloadMap &map) {
    textures_ = std::make_unique<grc::rs::ServedResources>();
    std::vector<grc::rs::ServeEvent> events;
    textures_->pin({&map}, 1, &events);
  }
  std::shared_ptr<const ::grc::rs::PageBytes> lookup(std::string_view hash) override {
    if (textured(hash)) return textures_->lookup(hash);
    if (hash == kHash) return body_;
    if (HeldWav *wav = held_wav(hash)) { ++wav->hits; return wav->bytes; }
    return big_ != nullptr ? big_->lookup(hash) : nullptr;
  }
  std::shared_ptr<const ::grc::rs::PageBytes> lookup_coded(std::string_view hash,
                                                                grc::live::Coding coding) override {
    if (textured(hash)) return textures_->lookup_coded(hash, coding);
    return big_ != nullptr ? big_->lookup_coded(hash, coding) : nullptr;
  }
  bool contains(std::string_view hash) override {
    return textured(hash) || hash == kHash || held_wav(hash) != nullptr || (big_ != nullptr && big_->contains(hash));
  }
  grc::live::ResourceBody lookup_body(std::string_view hash, grc::live::Coding accepted) override {
    if (textured(hash)) return textures_->lookup_body(hash, accepted);
    if (hash != kHash && held_wav(hash) == nullptr && big_ != nullptr) return big_->lookup_body(hash, accepted);
    return ResourceSource::lookup_body(hash, accepted);
  }
  bool lookup_coded_body(std::string_view hash, grc::live::Coding coding, grc::live::ResourceBody *out) override {
    if (textured(hash)) return textures_->lookup_coded_body(hash, coding, out);
    if (hash != kHash && held_wav(hash) == nullptr && big_ != nullptr) return big_->lookup_coded_body(hash, coding, out);
    return ResourceSource::lookup_coded_body(hash, coding, out);
  }

 private:
  HeldWav *held_wav(std::string_view hash) {
    for (auto &wav : audio) {
      if (wav.bytes && hash == wav.hash) return &wav;
    }
    return nullptr;
  }
  bool textured(std::string_view hash) { return textures_ != nullptr && textures_->contains(hash); }
  std::unique_ptr<grc::rs::ServedResources> textures_;
  static constexpr std::string_view kBigHash = "2222222222222222222222222222222222222222222222222222222222222222";
  std::shared_ptr<const ::grc::rs::PageBytes> body_;
  std::unique_ptr<grc::rs::ServedResources> big_;
};

// A rate scene with one root canvas, one item, and one add_rect.
grc::rs::Captured scene() {
  ItemState it;
  it.id = 1;
  it.origin = Origin::Created;
  it.parent = ParentRef{ParentKind::Canvas, 1};
  it.xform = kIdentityXform;
  it.content_version = 1;
  Command rect;
  rect.kind = CommandKind::AddRect;
  rect.antialiased = false;
  rect.rect = Rect4{0.0f, 0.0f, 16.0f, 16.0f};
  rect.color = kWhite;
  it.commands = {rect};
  grc::rs::Captured out;
  out.state.version = ProtocolVersion::V24;
  out.state.canvases = {golden::root_canvas({1})};
  out.state.items = {it};
  return out;
}

// --textures: `count` items in a row instead of scene()'s rectangle, each with its own texture.
grc::rs::Captured textured_scene(std::uint32_t count) {
  grc::rs::RestConfig rest;
  rest.coding = grc::rs::RestCoding::Zstd;
  grc::rs::set_rest_config(rest);
  grc::rs::Captured out = scene();
  const ItemState prototype = out.state.items.front();
  out.state.items.clear();
  CanvasState canvas = out.state.canvases.front();
  canvas.items.clear();
  float x = 0.0f;
  for (std::uint32_t id = 1; id <= count; ++id) {
    const int side = 16 << (2 * ((id - 1) % 3));
    const bool noise = id % 2 == 0;
    std::vector<std::uint8_t> texels(static_cast<std::size_t>(side) * side * 4);
    std::uint32_t random = 0x9e3779b9u * id;
    for (std::size_t i = 0; i < texels.size(); ++i) {
      random = random * 1664525u + 1013904223u;
      const std::size_t texel = i / 4;
      std::uint32_t value = noise ? random >> 24 : (texel % side) / 4 + (texel / side) % 32 + id * 8 + i % 4 * 16;
      texels[i] = static_cast<std::uint8_t>(i % 4 == 3 && !noise ? 255 : value);
    }
    std::vector<std::uint8_t> body = grc::rs::encode_payload(
        grc::rs::image_format_from_name("RGBA8"), side, side, false, texels.data(), texels.size());

    TextureEntry texture;
    texture.id = id;
    texture.kind = TextureKind::Image;
    texture.version = 1;
    texture.has_hash = true;
    texture.hash = grc::sha256_hex(body.data(), body.size());
    texture.has_format = true;
    texture.format = "RGBA8";
    texture.width = side;
    texture.height = side;
    texture.payload_bytes = body.size();
    grc::rs::PayloadPtr payload = std::make_shared<grc::rs::PayloadBytes>(std::move(body));
    grc::rs::code_at_rest(&payload);
    out.payloads.set(texture.hash, std::move(payload));
    out.state.textures.set(std::move(texture));

    ItemState item = prototype;
    item.id = id;
    item.draw_index = static_cast<std::int32_t>(id - 1);
    item.xform[4] = x;
    x += static_cast<float>(side);
    item.commands = {golden::add_texture_rect(true, id, false, false,
                                              Rect4{0.0f, 0.0f, static_cast<float>(side), static_cast<float>(side)})};
    out.state.items.set(std::move(item));
    canvas.items.push_back(id);
  }
  out.state.canvases.set(std::move(canvas));
  return out;
}

std::uint64_t now_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

void print(const std::string &line) {
  std::printf("%s\n", line.c_str());
  std::fflush(stdout);
}

std::vector<std::string> split_commas(const std::string &text) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (!text.empty() && start <= text.size()) {
    std::size_t comma = text.find(',', start);
    if (comma == std::string::npos) comma = text.size();
    out.push_back(text.substr(start, comma - start));
    start = comma + 1;
  }
  return out;
}

std::string json_string(const std::string &value) {
  std::string out = "\"";
  for (const char ch : value) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(ch);
    } else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", c);
      out += buf;
    } else {
      out.push_back(ch);
    }
  }
  out.push_back('"');
  return out;
}

// TRK1: the recording test receiver (test-only: the one place payloads are written).
class RecordingReceiver final : public grc::rs::tracks::TrackReceiver {
 public:
  RecordingReceiver(std::vector<std::string> formats, std::vector<std::string> down, std::FILE *out)
      : formats_(std::move(formats)), down_(std::move(down)), out_(out) {}
  void set_hub(grc::rs::tracks::TrackHub *hub, bool echo) {
    hub_ = hub;
    echo_ = echo;
  }
  std::vector<std::string> formats() const override { return formats_; }
  std::vector<std::string> down_formats() const override { return down_; }
  void opened(const grc::rs::tracks::TrackInfo &info) override {
    write("{\"event\":\"opened\",\"source\":" + std::to_string(info.source) + ",\"kind\":" +
          json_string(info.kind) + ",\"format\":" + json_string(info.format) + ",\"down_format\":" +
          (info.down_format.empty() ? std::string("null") : json_string(info.down_format)) +
          ",\"client\":" + json_string(info.client) + ",\"carrier\":" + json_string(info.carrier) +
          ",\"origin\":" + json_string(info.origin) + ",\"subject\":" + json_string(info.subject) +
          ",\"view\":" +
          (info.view ? "{\"stream_id\":" + json_string(info.view->stream_id) +
                           ",\"connection\":" + std::to_string(info.view->connection) + "}"
                     : std::string("null")) +
          "}");
  }
  void message(std::uint32_t source, const std::string &text) override {
    write("{\"event\":\"message\",\"source\":" + std::to_string(source) + ",\"text\":" +
          json_string(text) + "}");
    if (echo_ && hub_ != nullptr) hub_->send(source, text);
  }
  void closed(std::uint32_t source, std::uint16_t code, const std::string &reason) override {
    write("{\"event\":\"closed\",\"source\":" + std::to_string(source) + ",\"code\":" +
          std::to_string(code) + ",\"reason\":" + json_string(reason) + "}");
  }

 private:
  void write(const std::string &line) {
    if (out_ == nullptr) return;
    std::fputs(line.c_str(), out_);
    std::fputc('\n', out_);
    std::fflush(out_);
  }
  std::vector<std::string> formats_;
  std::vector<std::string> down_;
  std::FILE *out_;
  grc::rs::tracks::TrackHub *hub_ = nullptr;
  bool echo_ = false;
};

}  // namespace

int main(int argc, char **argv) {
  grc::live::ServerConfig server_config;
  server_config.max_clients = 4;
  std::string token;
  std::string summary_path;
  std::string carriers_list = "ws";
  std::string net_module;
  std::string tap_dir;
  std::string evidence_dir;
  unsigned wt_port = 0;
  int mem_connections = 1;
  std::string mem_fault;
  std::string mem_out;
  std::string skip_register;
  bool register_checks = false;
  // TRK1
  std::string track_kinds_text;
  bool tracks_flag = false;
  bool audio_source = false;
  bool audio_demo = false, audio_link = false, audio_relay_to_all = false, audio_demo_mp3 = false;
  std::uint32_t audio_mp3_sample = 0;
  std::string audio_commands;
  std::size_t audio_command_count = 0;
  std::uint32_t audio_voice = 0;
  unsigned long max_tracks = 4;
  unsigned long track_rate = 1000;
  unsigned long track_keepalive_ms = 1000;
  unsigned long hello_timeout_ms = 5000;
  std::string track_out;
  std::string track_receiver = "bound";
  std::string track_formats = "gsw-input/1";
  std::string track_down_formats;
  bool track_echo = false;
  std::string track_caps;
  unsigned long big_resource_mib = 0;
  unsigned long texture_count = 0;
  bool benchmark = false;
  bool latency_bench = false;
  unsigned long item_count = 1024;
  unsigned long frames = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value_of = [&](const char *flag) -> const char * {
      const std::size_t n = std::strlen(flag);
      return arg.rfind(flag, 0) == 0 && arg.size() > n && arg[n] == '=' ? arg.c_str() + n + 1 : nullptr;
    };
    if (const char *v = value_of("--benchmark")) {
      if (std::string(v) != "24") {
        std::fprintf(stderr, "rs_live_host: --benchmark must be 24\n");
        return 2;
      }
      benchmark = true;
    } else if (const char *v = value_of("--latency-bench-frames")) {
      char *end = nullptr;
      frames = std::strtoul(v, &end, 10);
      if (*end != '\0' || frames < 1 || frames > 1000000) {
        std::fprintf(stderr, "rs_live_host: --latency-bench-frames needs 1..1000000\n");
        return 2;
      }
      latency_bench = true;
    } else if (const char *v = value_of("--items")) {
      item_count = std::strtoul(v, nullptr, 10);
      if (item_count < 1 || item_count > 32768) return 2;
    } else if (const char *v = value_of("--frames")) {
      frames = std::strtoul(v, nullptr, 10);
    } else if (const char *v = value_of("--port")) {
      server_config.port = static_cast<std::uint16_t>(std::strtoul(v, nullptr, 10));
    } else if (const char *v = value_of("--token")) {
      token = v;
    } else if (const char *v = value_of("--max-clients")) {
      server_config.max_clients = static_cast<std::size_t>(std::strtoul(v, nullptr, 10));
    } else if (const char *v = value_of("--summary")) {
      summary_path = v;
    } else if (const char *v = value_of("--carriers")) {
      carriers_list = v;
    } else if (const char *v = value_of("--net-module")) {
      net_module = v;
    } else if (const char *v = value_of("--tap-dir")) {
      tap_dir = v;
    } else if (const char *v = value_of("--evidence-dir")) {
      evidence_dir = v;
    } else if (const char *v = value_of("--wt-port")) {
      wt_port = static_cast<unsigned>(std::strtoul(v, nullptr, 10));
    } else if (const char *v = value_of("--mem-connections")) {
      mem_connections = static_cast<int>(std::strtol(v, nullptr, 10));
    } else if (const char *v = value_of("--mem-fault")) {
      mem_fault = v;
    } else if (const char *v = value_of("--mem-out")) {
      mem_out = v;
    } else if (const char *v = value_of("--skip-register")) {
      skip_register = v;
    } else if (const char *v = value_of("--tracks")) {
      tracks_flag = true;
      track_kinds_text = v;
    } else if (const char *v = value_of("--max-tracks")) {
      max_tracks = std::strtoul(v, nullptr, 10);
    } else if (const char *v = value_of("--track-rate")) {
      track_rate = std::strtoul(v, nullptr, 10);
    } else if (const char *v = value_of("--track-keepalive-ms")) {
      track_keepalive_ms = std::strtoul(v, nullptr, 10);
    } else if (const char *v = value_of("--hello-timeout-ms")) {
      hello_timeout_ms = std::strtoul(v, nullptr, 10);
    } else if (const char *v = value_of("--track-out")) {
      track_out = v;
    } else if (const char *v = value_of("--track-receiver")) {
      track_receiver = v;
    } else if (const char *v = value_of("--track-formats")) {
      track_formats = v;
    } else if (const char *v = value_of("--track-down-formats")) {
      track_down_formats = v;
    } else if (const char *v = value_of("--audio-commands")) {
      audio_commands = v;
    } else if (arg == "--audio-link") {
      audio_link = true;
    } else if (arg == "--audio-link-relay-to-all") {
      audio_relay_to_all = true;
    } else if (arg == "--audio-demo-mp3") {
      audio_demo_mp3 = true;
    } else if (arg == "--audio-demo") {
      audio_demo = true;
      audio_source = true;
    } else if (arg == "--audio") {
      audio_source = true;
    } else if (arg == "--track-echo") {
      track_echo = true;
    } else if (const char *v = value_of("--track-caps")) {
      track_caps = v;
    } else if (arg == "--register-checks") {
      register_checks = true;
    } else if (const char *v = value_of("--big-resource-mib")) {
      big_resource_mib = std::strtoul(v, nullptr, 10);
    } else if (const char *v = value_of("--textures")) {
      char *end = nullptr;
      texture_count = std::strtoul(v, &end, 10);
      if (*end != '\0' || texture_count < 1 || texture_count > 32) {
        std::fprintf(stderr, "rs_live_host: --textures needs 1..32\n");
        return 2;
      }
    }
  }

  // entry.cpp's live configuration, from the same variables.
  LiveConfig live_config;
  std::string error;
  // GRC_LIVE_EXPOSE, GRC_LIVE_LISTEN and GRC_LIVE_WT_LISTEN, through
  // the same functions entry.cpp calls (rs_expose.h).
  grc::live::Expose expose = grc::live::Expose::Loopback;
  std::string wt_host = "127.0.0.1";
  {
    std::string why;
    const auto refuse = [&]() {
      std::fprintf(stderr, "rs_live_host: %s\n", why.c_str());
      std::exit(2);
    };
    if (!grc::live::parse_expose(std::getenv("GRC_LIVE_EXPOSE"), &expose, &why)) refuse();
    const char *listen = std::getenv("GRC_LIVE_LISTEN");
    if (listen != nullptr && *listen != '\0') {
      std::uint16_t port = 0;
      if (!grc::live::parse_listen_address(listen, expose, "GRC_LIVE_LISTEN", &server_config.host, &port, &why)) {
        refuse();
      }
      server_config.port = port;
    }
    const char *wt_listen = std::getenv("GRC_LIVE_WT_LISTEN");
    if (wt_listen != nullptr && *wt_listen != '\0') {
      std::uint16_t port = 0;
      if (!grc::live::parse_listen_address(wt_listen, expose, "GRC_LIVE_WT_LISTEN", &wt_host, &port, &why)) {
        refuse();
      }
      wt_port = port;
    }
  }
  const char *origins = std::getenv("GRC_LIVE_ALLOWED_ORIGINS");
  if (!grc::live::parse_allowed_origins(origins != nullptr ? origins : "", &server_config.allowed_origins,
                                        &error)) {
    std::fprintf(stderr, "rs_live_host: origin-config-invalid: %s\n", error.c_str());
    return 2;
  }
  if (!grc::live::check_expose(expose, !token.empty(), server_config.allowed_origins.size(), &error)) {
    std::fprintf(stderr, "rs_live_host: %s\n", error.c_str());
    return 2;
  }
  server_config.allow_non_loopback = expose == grc::live::Expose::Lan;
  // The capture's default HTTP codings, so `ws` serves a textured scene's bodies as a game would.
  if (texture_count > 0) server_config.codings = {grc::live::Coding::Zstd, grc::live::Coding::Gzip};
  if (!grc::live::parse_lan_plaintext(std::getenv("GRC_LIVE_LAN_PLAINTEXT"), expose, &server_config.lan_plaintext,
                                      &error)) {
    std::fprintf(stderr, "rs_live_host: %s\n", error.c_str());
    return 2;
  }
  // the consumer's pair, both or neither, through the module.
  std::unique_ptr<grc::live::NetTlsContext> tls;
  {
    const char *cert = std::getenv("GRC_LIVE_TLS_CERT");
    const char *key = std::getenv("GRC_LIVE_TLS_KEY");
    const bool has_cert = cert != nullptr && *cert != '\0';
    const bool has_key = key != nullptr && *key != '\0';
    if (has_cert != has_key) {
      std::fprintf(stderr, "rs_live_host: tls-config-invalid: GRC_LIVE_TLS_CERT and GRC_LIVE_TLS_KEY go together\n");
      return 2;
    }
    if (has_cert) {
      const grc_net_tls_table_v1 *t = grc::live::load_net_tls(net_module.c_str(), &error);
      if (t != nullptr) tls = grc::live::NetTlsContext::create(t, cert, key, &error);
      if (tls == nullptr) {
        std::fprintf(stderr, "rs_live_host: %s\n", error.c_str());
        return 2;
      }
      server_config.tls = tls.get();
    }
  }
  const char *window = std::getenv("GRC_LIVE_CREDIT_WINDOW_MAX");
  if (window != nullptr && *window != '\0') {
    const std::string w(window);
    if (w.size() != 1 || w[0] < '1' || w[0] > '8') {
      std::fprintf(stderr, "rs_live_host: invalid GRC_LIVE_CREDIT_WINDOW_MAX (1..8)\n");
      return 2;
    }
    live_config.credit_window_max = static_cast<std::uint64_t>(w[0] - '0');
  }
  const char *sabotage_env = std::getenv("GRC_SABOTAGE");
  const std::string sabotage = sabotage_env != nullptr ? sabotage_env : "";
  grc::rs::tracks::Sabotage track_sabotage = grc::rs::tracks::Sabotage::None;
  const bool is_track_sabotage = grc::rs::tracks::parse_sabotage(sabotage, &track_sabotage);
  if (!sabotage.empty() && sabotage != "no-cors" && sabotage != "accept-any-origin" &&
      sabotage != "token-ignored" && !is_track_sabotage) {
    std::fprintf(stderr, "rs_live_host: GRC_SABOTAGE %s is not a listener sabotage\n", sabotage.c_str());
    return 2;
  }
  // TRK1: the grant, its knobs (entry.cpp's ranges) and the credentials, before anything listens.
  grc::rs::tracks::TrackConfig track_config;
  if (!tracks_flag) {
    const char *env = std::getenv("GRC_LIVE_TRACKS");
    if (env) { track_kinds_text = env; tracks_flag = true; }
  }
  if ((audio_source || audio_link) && !tracks_flag) { tracks_flag = true; track_kinds_text = "audio"; }
  if (tracks_flag) {
    std::string why;
    if (!grc::rs::tracks::parse_kinds(track_kinds_text.c_str(), &track_config.kinds, &why)) {
      std::fprintf(stderr, "rs_live_host: %s\n", why.c_str());
      return 2;
    }
  }
  const bool audio_granted = std::find(track_config.kinds.begin(), track_config.kinds.end(),
      grc::rs::tracks::kKindAudio) != track_config.kinds.end();
  std::string audio_error;
  if (!grc::audio::configure(audio_granted, &track_config.audio, &audio_error)) {
    std::fprintf(stderr, "rs_live_host: %s\n", audio_error.c_str()); return 2;
  }
  track_config.audio_source_armed = audio_source;
  track_config.audio_synthetic_demo = audio_demo;
  if ((audio_link && (audio_demo || !audio_granted)) || (audio_relay_to_all && !audio_link)) {
    std::fprintf(stderr, "rs_live_host: --audio-link needs its own audio grant/source\n"); return 2;
  }
  if (audio_demo_mp3 && (!audio_demo || !audio_granted)) {
    std::fprintf(stderr, "rs_live_host: --audio-demo-mp3 needs --audio-demo and the audio grant\n"); return 2;
  }
  if (!audio_commands.empty() && ((!audio_demo && !audio_link) || !audio_granted)) {
    std::fprintf(stderr, "rs_live_host: --audio-commands needs --audio-demo or --audio-link and the audio grant\n"); return 2;
  }
  const bool tracks_on = !track_config.kinds.empty();
  if (is_track_sabotage && !tracks_on) {
    std::fprintf(stderr, "rs_live_host: sabotage %s needs --tracks\n", sabotage.c_str());
    return 2;
  }
  if (tracks_on) {
    if (max_tracks < 1 || max_tracks > 64) {
      std::fprintf(stderr, "rs_live_host: track-max-invalid\n");
      return 2;
    }
    if (track_rate < 1 || track_rate > 10000) {
      std::fprintf(stderr, "rs_live_host: track-rate-invalid\n");
      return 2;
    }
    if (track_keepalive_ms < 250 || track_keepalive_ms > 30000) {
      std::fprintf(stderr, "rs_live_host: track-keepalive-invalid\n");
      return 2;
    }
    track_config.rate_per_s = static_cast<std::uint32_t>(track_rate);
    track_config.burst = static_cast<std::uint32_t>(track_rate * 2);
    track_config.keepalive_ms = static_cast<std::uint32_t>(track_keepalive_ms);
    track_config.hello_timeout_ms = hello_timeout_ms;
    track_config.max_message_bytes = server_config.max_inbound_text;
    track_config.tap_dir = tap_dir;
    track_config.sabotage = track_sabotage;
    track_config.view_token = token;
    // As the capture: credentials stay in memory; files only with an evidence folder.
    const bool files = !evidence_dir.empty();
    if (files) grc::make_directories(evidence_dir);
    if (!track_caps.empty() && track_caps != "hmac") {
      std::fprintf(stderr, "rs_live_host: track-caps-invalid\n");
      return 2;
    }
    if (grc::rs::tracks::sabotage_needs_caps(track_sabotage) && track_caps != "hmac") {
      std::fprintf(stderr, "rs_live_host: sabotage %s needs --track-caps=hmac\n", sabotage.c_str());
      return 2;
    }
    if (track_caps == "hmac" && !files) {  // as the capture: the cap key exists only as a file
      std::fprintf(stderr, "rs_live_host: track-caps-need-evidence-dir\n");
      return 2;
    }
    if (track_caps == "hmac") {
      track_config.caps = grc::rs::tracks::CapsMode::Hmac;
      std::string key;
      while (key.empty() || grc::rs::tracks::caps::key_to_hex(key) == token) key = grc::rs::tracks::caps::generate_key();
      const std::string path = evidence_dir + "/live-track-cap-key";
      if (files && !grc::rs::tracks::write_secret_file(path, grc::rs::tracks::caps::key_to_hex(key))) {
        std::fprintf(stderr, "rs_live_host: track-token-write-failed: %s\n", path.c_str());
        return 2;
      }
      track_config.cap_key = key;
    }
    for (const std::string &kind : track_config.kinds) {
      if (track_config.caps == grc::rs::tracks::CapsMode::Hmac) break;
      std::string credential;
      while (credential.empty() || credential == token) credential = grc::rs::tracks::generate_credential();
      const std::string path = evidence_dir + "/live-track-" + kind + "-token";
      if (files && !grc::rs::tracks::write_secret_file(path, credential)) {
        std::fprintf(stderr, "rs_live_host: track-token-write-failed: %s\n", path.c_str());
        return 2;
      }
      track_config.credentials[kind] = credential;
    }
    server_config.track_subprotocols = {grc::rs::tracks::kTrackSubprotocolV1};
    if (audio_granted) server_config.track_subprotocols.push_back(grc::rs::tracks::kAudioSubprotocolV1);
    server_config.max_tracks = max_tracks;
  }
  server_config.subprotocols = {kSubprotocolV24};
  server_config.max_http_clients = grc::live::http_clients_for_viewers(server_config.max_clients);
  server_config.hello_token_subprotocols = {kSubprotocolV24};
  server_config.auth_token = token;
  server_config.enforce_origins = sabotage != "accept-any-origin";
  server_config.cors_headers = sabotage != "no-cors";
  live_config.auth_token = token;
  live_config.token_ignored = sabotage == "token-ignored";
  live_config.tap_dir = tap_dir;
  std::vector<std::string> carrier_names;
  if (!grc::live::parse_carrier_list(carriers_list.c_str(), &carrier_names, &error)) {
    std::fprintf(stderr, "rs_live_host: %s\n", error.c_str());
    return 2;
  }

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

  FixedSource source;
  if (big_resource_mib > 0) source.hold_big(big_resource_mib);
  if (audio_demo) source.hold_audio(audio_demo_mp3);
  grc::live::CarrierServices services;
  services.auth_token = token;
  services.allowed_origins = server_config.allowed_origins;
  services.enforce_origins = server_config.enforce_origins;
  services.resources = &source;
  services.log = [](int, const std::string &line) { std::fprintf(stderr, "%s\n", line.c_str()); };
  services.config["path"] = server_config.path;
  services.config["subprotocols"] = kSubprotocolV24;
  services.config["hello_token_subprotocols"] = kSubprotocolV24;
  services.config["max_inbound_text"] = std::to_string(server_config.max_inbound_text);
  services.config["max_queued_bytes"] = std::to_string(server_config.max_queued_bytes);
  services.config["wt_listen"] =
      (wt_host.find(':') != std::string::npos ? "[" + wt_host + "]" : wt_host) + ":" + std::to_string(wt_port);
  services.config["expose"] = expose == grc::live::Expose::Lan ? "lan" : "loopback";
  services.config["wt_cert"] = "self";
  if (!evidence_dir.empty()) services.config["evidence_dir"] = evidence_dir;
  if (tracks_on) services.config["track_subprotocols"] = std::string(grc::rs::tracks::kTrackSubprotocolV1) +
      (audio_granted ? std::string(",") + grc::rs::tracks::kAudioSubprotocolV1 : "");
  // CAR6: declared before the set, so its report runs after the set destroyed every carrier.
  struct ExtStats {
    std::string name;
    int starts = 0;
    int destroys = 0;
  };
  struct ExtReport {
    std::vector<std::unique_ptr<ExtStats>> stats;
    bool armed = false;  // set once the host reaches its normal end
    ~ExtReport() {
      if (!armed) return;
      for (const auto &st : stats) {
        print("RS_LIVE_HOST_EXT " + st->name + " starts=" + std::to_string(st->starts) +
              " destroys=" + std::to_string(st->destroys));
      }
      print("live: stopped");
    }
  } ext_report;
  std::vector<std::unique_ptr<ExtStats>> &ext_stats = ext_report.stats;
  grc::live::CarrierSet transport(server_config.max_clients, services, tracks_on ? max_tracks : 0);
  auto ws_carrier = std::make_unique<grc::live::WsCarrier>(server_config, &source, 2000);
  grc::live::WsCarrier *ws = ws_carrier.get();
  grc::live::NetWtCarrier *wt = nullptr;
  // CAR6: consumer carriers, registered through the exported entry point before the set exists.
  grc_carrier_register_fn register_fn = nullptr;
  const auto ensure_register_fn = [&]() {
    if (register_fn == nullptr) {
      register_fn = reinterpret_cast<grc_carrier_register_fn>(dlsym(RTLD_DEFAULT, "grc_carrier_register"));
      print(std::string("RS_LIVE_HOST_REGISTER dlsym ") + (register_fn != nullptr ? "found" : "missing"));
      if (register_fn == nullptr) std::exit(1);
    }
  };
  const auto mem_options = [&](const std::string &name) {
    grc::test::MemCarrierOptions o;
    o.name = name;
    o.connections = mem_connections;
    o.fault = mem_fault;
    o.out_dir = mem_out;
    o.hello = std::string("{\"type\":\"hello\",\"protocol\":\"render-stream/24\",\"receiver\":\"mem-") + name +
              "\",\"receiver_kind\":\"gsw-canvas\",\"credit_stage\":\"submitted\",\"credit_window\":1,"
              "\"inbound_buffer_bytes\":16777216,\"token\":" +
              (token.empty() ? std::string("null") : "\"" + token + "\"") +
              ",\"manifest_sha256\":null,\"presentation_backing_w\":640,\"presentation_backing_h\":360,"
              "\"presentation_css_w\":640,\"presentation_css_h\":360,\"dpr_milli\":1000,"
              "\"texture_encodings\":\"decoded\",\"gpu_formats\":\"rgba8\"}";
    return o;
  };
  const auto register_mem = [&](const std::string &label, const std::string &name) {
    ensure_register_fn();
    ext_stats.push_back(std::make_unique<ExtStats>());
    ExtStats *st = ext_stats.back().get();
    st->name = name;
    grc_carrier_v1 vt = grc::test::make_mem_carrier(mem_options(name), &st->starts, &st->destroys);
    const int rc = register_fn(&vt);
    print("RS_LIVE_HOST_REGISTER " + label + " " + std::to_string(rc));
    if (rc < 0) {
      vt.destroy(vt.self);  // refused: still ours
      ext_stats.pop_back();
    }
    return rc;
  };
  bool any_ext = false;
  for (const std::string &name : carrier_names) any_ext |= name != "ws" && name != "wt";
  if (any_ext || register_checks) {
    ensure_register_fn();
    grc::live::carrier_registry().set_log([](const std::string &line) { std::fprintf(stderr, "%s\n", line.c_str()); });
  }
  if (register_checks) {
    // The refused cases (grc_carrier.h): each returns -1 and leaves the struct with its caller.
    int starts = 0;
    int destroys = 0;
    const auto refused_case = [&](const char *label, void (*mutate)(grc_carrier_v1 *), const char *name) {
      grc::test::MemCarrierOptions o = mem_options(name);
      grc_carrier_v1 vt = grc::test::make_mem_carrier(o, &starts, &destroys);
      mutate(&vt);
      print(std::string("RS_LIVE_HOST_REGISTER ") + label + " " + std::to_string(register_fn(&vt)));
      vt.destroy(vt.self);
    };
    refused_case("bad-version", [](grc_carrier_v1 *v) { v->abi_version = 2; }, "badver");
    refused_case("short-size", [](grc_carrier_v1 *v) { v->size = GRC_CARRIER_V1_MIN_SIZE - 8; }, "short");
    refused_case("null-entry", [](grc_carrier_v1 *v) { v->queued_bytes = nullptr; }, "nullentry");
    refused_case("bad-name", [](grc_carrier_v1 *) {}, "Bad_Name");
    refused_case("reserved-ws", [](grc_carrier_v1 *) {}, "ws");
    refused_case("reserved-wt", [](grc_carrier_v1 *) {}, "wt");
    print("RS_LIVE_HOST_REGISTER refused-touched starts=" + std::to_string(starts) +
          " destroys=" + std::to_string(destroys));
  }
  for (const std::string &name : carrier_names) {
    if (name == "ws" || name == "wt" || name == skip_register) continue;
    register_mem(name, name);
  }
  if (any_ext) register_mem("idle", "idle");  // registered, never listed: never started
  if (register_checks && !carrier_names.empty()) {
    for (const std::string &name : carrier_names) {
      if (name != "ws" && name != "wt" && name != skip_register) {
        // A duplicate of a registered name.
        grc_carrier_v1 vt = grc::test::make_mem_carrier(mem_options(name), nullptr, nullptr);
        print("RS_LIVE_HOST_REGISTER duplicate " + std::to_string(register_fn(&vt)));
        vt.destroy(vt.self);
        break;
      }
    }
  }
  // entry.cpp's arm: registration closes, the listed carriers join the set, the rest are destroyed.
  std::vector<grc::live::RegisteredCarrier> registered = grc::live::carrier_registry().close();
  for (const std::string &name : carrier_names) {
    if (name == "ws") {
      if (!transport.add(grc::live::kCarrierWs, std::move(ws_carrier), &error)) {
        std::fprintf(stderr, "rs_live_host: %s\n", error.c_str());
        return 1;
      }
    } else if (name == "wt") {
      const grc_net_module_table_v1 *m = grc::live::load_net_module(net_module.c_str(), &error);
      std::unique_ptr<grc::live::NetWtCarrier> c =
          m != nullptr ? grc::live::NetWtCarrier::create(m, &error) : nullptr;
      if (c == nullptr) {
        std::fprintf(stderr, "rs_live_host: %s\n", error.c_str());
        return 1;
      }
      wt = c.get();
      if (!transport.add(grc::live::kCarrierWt, std::move(c), &error)) {
        std::fprintf(stderr, "rs_live_host: %s\n", error.c_str());
        return 1;
      }
    } else {
      bool found = false;
      for (auto it = registered.begin(); it != registered.end(); ++it) {
        if (it->name != name) continue;
        std::unique_ptr<grc::live::AbiCarrier> c = grc::live::AbiCarrier::adopt(&it->vtable, &error);
        const std::uint8_t index = it->index;
        registered.erase(it);
        if (c == nullptr || !transport.add(index, std::move(c), &error)) {
          std::fprintf(stderr, "rs_live_host: %s\n", error.c_str());
          return 1;
        }
        found = true;
        break;
      }
      if (!found) {
        std::fprintf(stderr, "rs_live_host: carrier-unregistered: %s\n", name.c_str());
        for (grc::live::RegisteredCarrier &r : registered) r.vtable.destroy(r.vtable.self);
        return 2;
      }
    }
  }
  for (grc::live::RegisteredCarrier &r : registered) r.vtable.destroy(r.vtable.self);  // unlisted
  registered.clear();
  if (!transport.start(&error) || (wt != nullptr && !transport.started(grc::live::kCarrierWt))) {
    std::fprintf(stderr, "rs_live_host: start failed: %s\n%s\n", error.c_str(),
                 transport.carriers_json().c_str());
    return 1;
  }
  const bool has_ws = transport.started(grc::live::kCarrierWs);
  if (any_ext) register_mem("late", "late");  // after live started: carrier-late, -1
  Session tmpl = golden::golden_session_v6(Encoding::Patch, std::string(), generate_id(), Delivery::OutOfBand);
  tmpl.version = ProtocolVersion::V24;
  if (benchmark) {
    tmpl.viewport.logical_size = {1920, 1080};
    tmpl.viewport.presentation_size = {1920, 1080};
    tmpl.viewport.host_window_size = {1920, 1080};
    tmpl.host_visible_rect = {0.0f, 0.0f, 1920.0f, 1080.0f};
  }
  tmpl.stream = StreamInfo();
  ResourcePolicy policy;
  policy.permitted_formats = {"L8", "LA8", "R8", "RG8", "RGB8", "RGBA8"};
  policy.max_payload_bytes = 16777216;
  tmpl.resources = resources_info(policy, Fetch::Http);
  tmpl.resources.auth = token.empty() ? Auth::None : Auth::Bearer;
  if (latency_bench) {
    live_config.formation = Formation::Thread;
    live_config.formation_wait = false;
  }
  Hub hub(&transport, live_config, tmpl);
  ServingSummary serving;
  // TRK1: the track hub and its recording receiver, as entry.cpp builds them.
  std::FILE *track_file = nullptr;
  if (tracks_on && !track_out.empty()) {
    track_file = std::fopen(track_out.c_str(), "wb");
    if (track_file == nullptr) {
      std::fprintf(stderr, "rs_live_host: cannot write %s\n", track_out.c_str());
      return 1;
    }
  }
  std::vector<std::string> receiver_down;
  if (!track_down_formats.empty()) receiver_down = split_commas(track_down_formats);
  RecordingReceiver receiver(split_commas(track_formats), receiver_down, track_file);
  std::unique_ptr<grc::rs::tracks::TrackHub> tracks;
  std::unique_ptr<grc::audio::ReferenceLink> reference_link;
  const auto write_tracks_json = [&]() {
    if (tracks == nullptr || evidence_dir.empty()) return;  // files only with --evidence-dir
    grc::rs::tracks::TrackHub::Extras extras;
    extras.max_tracks = max_tracks;
    extras.admitted_max = transport.admitted_tracks_max();
    for (unsigned i = 0; i < 256; ++i) {
      grc::live::Carrier *c = transport.carrier(static_cast<std::uint8_t>(i));
      if (c == nullptr) continue;
      grc::rs::tracks::CarrierTracks ct;
      ct.name = c->name();
      if (i == grc::live::kCarrierWs) ct.tracks = transport.started(grc::live::kCarrierWs);
      if (i == grc::live::kCarrierWt) {
        ct.tracks = wt != nullptr && wt->serves_tracks() && transport.started(grc::live::kCarrierWt);
      }
      extras.carriers.push_back(ct);
    }
    if (auto *audio = tracks->audio_hub()) {
      for (auto &wav : source.audio) {
        for (const auto hits = wav.hits.load(); wav.recorded < hits; ++wav.recorded) {
          audio->asset_served(wav.hash, wav.codec, wav.bytes->size());
        }
      }
      const std::string path = evidence_dir + "/live-audio.json";
      if (grc::write_file(path + ".tmp", audio->json())) grc::rs::replace_file(path + ".tmp", path);
    }
    const std::string path = evidence_dir + "/live-tracks.json";
    const std::string tmp = path + ".tmp";
    if (grc::write_file(tmp, tracks->json(extras))) std::rename(tmp.c_str(), path.c_str());
  };
  if (tracks_on) {
    tracks = std::make_unique<grc::rs::tracks::TrackHub>(
        track_config, transport, [](const std::string &line) { print(line); });
    if (track_receiver != "none") {
      for (const std::string &kind : track_config.kinds) {
        if (kind == grc::rs::tracks::kKindAudio) continue;
        std::string why;
        if (!tracks->bind(kind, &receiver, &why)) {
          std::fprintf(stderr, "rs_live_host: bind %s: %s\n", kind.c_str(), why.c_str());
          return 2;
        }
      }
      receiver.set_hub(tracks.get(), track_echo);
    }
    if (audio_demo_mp3) {
      const auto &mp3 = source.audio[2], &wav = source.audio[3];
      audio_mp3_sample = tracks->audio_hub()->sample(
          demo_mp3::members(mp3.hash, mp3.bytes->size(), wav.hash, wav.bytes->size()));
    }
    if (audio_link) {
      if (audio_relay_to_all) tracks->audio_hub()->test_relay_to_all();
      reference_link = std::make_unique<grc::audio::ReferenceLink>();
    }
    write_tracks_json();
  }
  grc::rs::Captured snapshot =
      texture_count > 0 ? textured_scene(static_cast<std::uint32_t>(texture_count)) : scene();
  snapshot.state.version = tmpl.version;
  if (texture_count > 0) source.hold_textures(snapshot.payloads);
  if (benchmark) {
    const ItemState prototype = snapshot.state.items.front();
    snapshot.state.items.clear();
    CanvasState canvas = snapshot.state.canvases.front();
    canvas.items.clear();
    for (std::uint32_t id = 1; id <= item_count; ++id) {
      ItemState item = prototype;
      item.id = id;
      item.draw_index = static_cast<std::int32_t>(id - 1);
      item.xform[4] = static_cast<float>(((id - 1) % 64) * 28);
      item.xform[5] = static_cast<float>(((id - 1) / 64) * 28);
      snapshot.state.items.set(std::move(item));
      canvas.items.push_back(id);
    }
    snapshot.state.canvases.set(std::move(canvas));
  }
  print("RS_LIVE_HOST_PORT " + std::to_string(has_ws ? ws->port() : 0));
  if (wt != nullptr) {
    const grc::live::CarrierInfo info = wt->info();
    print("RS_LIVE_HOST_WT_PORT " + std::to_string(info.port));
    print("RS_LIVE_HOST_CERT_SHA256 " + info.cert_sha256);
  }
  if (tls != nullptr) print("RS_LIVE_HOST_TLS_SHA256 " + tls->cert_sha256());
  if (evidence_dir.empty()) {
    // No credential files to name: the credentials stay in memory.
  } else if (track_config.caps == grc::rs::tracks::CapsMode::Hmac) {
    print("RS_LIVE_HOST_TRACK_CAP_KEY_FILE " + evidence_dir + "/live-track-cap-key");
  } else {
    for (const std::string &kind : track_config.kinds) {
      print("RS_LIVE_HOST_TRACK_TOKEN_FILE " + evidence_dir + "/live-track-" + kind + "-token");
    }
  }

  std::uint64_t frame = 0;
  const auto drain = [&]() {
    for (const grc::live::Event &event : transport.take_events()) {
      // TRK1: entry.cpp's live_drain routing -- a track connection never reaches the view Hub.
      if (tracks != nullptr && tracks->claims(event)) {
        if (event.kind == grc::live::Event::Opened) {
          print("live: track connection conn=" + std::to_string(event.conn) + " origin=" + event.origin +
                (event.carrier.empty() ? "" : " carrier=" + event.carrier));
        }
        tracks->on_event(event, now_ns());
        continue;
      }
      switch (event.kind) {
        case grc::live::Event::HttpGet: {
          const bool preflight = event.method == "OPTIONS";
          if (preflight) {
            ++serving.preflights;
          } else {
            ++serving.http_gets;
            if (event.http_status == 200) {
              serving.http_bytes += event.bytes;
            } else {
              ++serving.http_errors;
            }
          }
          hub.on_http_get(event.hash, event.http_status, event.bytes, event.t_ns, frame, preflight);
          print("live: http " + event.method + " " + std::to_string(event.http_status) + " origin=" +
                event.origin);
          break;
        }
        case grc::live::Event::OriginRejected:
          ++serving.origin_rejected;
          print("live: 403 origin " + event.origin + " " + event.method + " " + event.route);
          break;
        case grc::live::Event::AuthRejected:
          print("live: 401 unauthorized upgrade (missing or wrong bearer token)");
          break;
        case grc::live::Event::Opened:
          print("live: opened conn=" + std::to_string(event.conn) + " subprotocol=" + event.subprotocol +
                " origin=" + event.origin + (event.carrier.empty() ? "" : " carrier=" + event.carrier));
          hub.on_event(to_live_event(event), frame);
          break;
        case grc::live::Event::Text:
        case grc::live::Event::Closed:
          hub.on_event(to_live_event(event), frame);
          break;
      }
    }
  };

  const auto track_tick = [&]() {
    if (tracks == nullptr) return;
    // Ahead of the commands: a request made before a command was written is printed before it.
    for (std::size_t i = 2; audio_demo_mp3 && i < source.audio.size(); ++i) {
      auto &held = source.audio[i];
      const auto hits = held.hits.load();
      if (hits == held.printed) continue;
      held.printed = hits;
      print(std::string("RS_AUDIO_ASSET ") + held.codec + " " + std::to_string(hits));
    }
    // Test-only source control: consume each appended line once, in file order. No game state.
    if (!audio_commands.empty()) {
      std::ifstream input(audio_commands);
      std::string command;
      std::size_t line = 0;
      while (std::getline(input, command)) {
        if (++line <= audio_command_count) continue;
        auto *audio = tracks->audio_hub();
        if (reference_link && command == "cue") reference_link->cue();
        else if (reference_link && command == "link-down") reference_link->disconnect();
        else if (reference_link) { std::fprintf(stderr, "rs_live_host: invalid link command\n"); g_stop = 1; break; }
        else if (command == "start") audio_voice = audio->start(1);
        else if (command == "stop") { audio->stop(audio_voice); audio_voice = 0; }
        else if (command == "cue") audio->synthetic_cue();
        else if (command == "pair") { const auto voice = audio->start(1); audio->stop(voice); }
        else if (command == "mp3" && audio_mp3_sample != 0) audio->start(audio_mp3_sample);
        else if (command == "quiet" && audio_mp3_sample != 0) {
          static_cast<grc::audio::GodotSink *>(audio)->godot_text(
              "{\"type\":\"groups\",\"t\":" + std::to_string(grc::audio::now_us()) +
              ",\"gains\":{\"SFX\":0},\"snapshot\":false}");
        } else if ((command == "hold" || command == "release") && audio_mp3_sample != 0) {
          // The test's relay between this host and the client acts on these.
        }
        else { std::fprintf(stderr, "rs_live_host: invalid audio command\n"); g_stop = 1; break; }
        audio_command_count = line;
        print("RS_AUDIO_COMMAND " + std::to_string(line));
      }
    }
    tracks->tick(now_ns());
    if (tracks->take_changed()) write_tracks_json();
  };
  const auto start = std::chrono::steady_clock::now();
  std::uint64_t timeline_at = now_ns();
  std::FILE *timeline = benchmark && !summary_path.empty()
      ? std::fopen((summary_path + ".timeline.jsonl").c_str(), "wb") : nullptr;
  while (!g_stop && (frames == 0 || frame < frames)) {
    ++frame;
    drain();
    track_tick();
    const std::uint64_t now = now_ns();
    if (benchmark) {
      // Every offered frame changes appearance, so a skipped send cannot hide behind an idle scene.
      for (std::uint32_t id = 1; id <= item_count; ++id) {
        ItemState item = *snapshot.state.items.find(id);
        item.xform[4] = static_cast<float>(((id - 1) % 64) * 28 + frame % 16);
        snapshot.state.items.set(std::move(item));
      }
    }
    hub.on_frame(frame, now, hub.wants_snapshot(frame, now) ? &snapshot : nullptr,
                 benchmark ? frame : 1, 0);
    if (timeline != nullptr && now >= timeline_at) {
      std::fprintf(timeline, "{\"frame\":%llu,\"t_us\":%llu,\"summary\":%s}\n",
                   static_cast<unsigned long long>(frame), static_cast<unsigned long long>(now / 1000),
                   hub.summary_json(&serving).c_str());
      std::fflush(timeline);
      timeline_at = now + 1000000000ull;
    }
    if (benchmark || latency_bench) {
      std::this_thread::sleep_until(start + std::chrono::nanoseconds(frame * 1000000000ull / 60));
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
  }

  if (timeline != nullptr) std::fclose(timeline);

  // entry.cpp's shutdown: the end record, a linger for the receivers to close, then the rest.
  // Everything the I/O thread already answered reaches the hub before the end records go out.
  drain();
  if (tracks != nullptr) {
    tracks->close_all(1001, "stream-ended");  // T13: before the view linger, never held by it
    write_tracks_json();
  }
  hub.finish(EndReason::Shutdown, frame, now_ns());
  const std::uint64_t deadline = now_ns() + 1500ull * 1000ull * 1000ull;
  while (hub.open_connections() > 0 && now_ns() < deadline) {
    drain();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  drain();
  hub.close_open(frame);
  if (tracks != nullptr) tracks->close_all(1001, "stream-ended");
  reference_link.reset();
  if (tracks != nullptr) tracks->stop_audio();
  transport.stop();
  if (tracks != nullptr) {
    tracks->take_changed();
    write_tracks_json();
  }
  if (track_file != nullptr) std::fclose(track_file);
  if (tls != nullptr && has_ws) {
    const grc::live::Server::TlsStats t = ws->tls_stats();
    print("RS_LIVE_HOST_TLS_STATS connections=" + std::to_string(t.tls_connections) +
          " handshakes=" + std::to_string(t.handshakes) + " failed=" + std::to_string(t.tls_failed) +
          " plaintext_loopback=" + std::to_string(t.plaintext_loopback) +
          " tls_required=" + std::to_string(t.tls_required) +
          " plaintext_lan=" + std::to_string(t.plaintext_lan));
  }
  if (!evidence_dir.empty()) {
    grc::write_file(evidence_dir + "/live-carriers.json", transport.carriers_json());
  }
  if (!summary_path.empty()) {
    if (!grc::write_file(summary_path, hub.summary_json(&serving))) {
      std::fprintf(stderr, "rs_live_host: cannot write %s\n", summary_path.c_str());
      return 1;
    }
  }
  ext_report.armed = true;  // "live: stopped" is printed once every carrier is destroyed
  return 0;
}
