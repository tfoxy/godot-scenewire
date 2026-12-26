// rs_net_module_test: the capture's net module loader (rs_net_module.h:
// `net-module-missing` and `net-module-abi` refusals), and -- when the real
// module has been built beside this test (scripts/build-rs-net.sh) -- a `wt` carrier through the
// CarrierSet: start, live-carriers.json, stop.
//
// Usage: rs_net_module_test <no-entry fake> <bad-abi fake> <car3 fake> [--require-real-module]
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

#include "rs_carrier_set.h"
#include "rs_net_module.h"
#include "test_paths.h"

namespace {

int g_failed = 0;

void check(bool ok, const std::string &what) {
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) ++g_failed;
}

bool starts_with(const std::string &s, const std::string &p) { return s.rfind(p, 0) == 0; }

// A module from before the setting: the real one behind a table without the bit, whose carrier
// never sees the key, as code that does not know it never asks for it.
const grc_net_module_table_v1 *g_module = nullptr;
int (*g_start)(void *, const grc_carrier_host_v1 *, char *, size_t) = nullptr;
const char *(*g_config)(void *, const char *) = nullptr;

const char *config_before_congestion(void *host, const char *key) {
  return std::strcmp(key, "wt_congestion") == 0 ? nullptr : g_config(host, key);
}

int start_before_congestion(void *self, const grc_carrier_host_v1 *host, char *error, size_t cap) {
  grc_carrier_host_v1 seen = *host;
  g_config = host->config;
  seen.config = config_before_congestion;
  return g_start(self, &seen, error, cap);
}

int create_before_congestion(grc_carrier_v1 *out, char *error, size_t cap) {
  if (g_module->wt_create(out, error, cap) != 1) return 0;
  g_start = out->start;
  out->start = start_before_congestion;
  return 1;
}

// One `wt` carrier asked for `asked` (null: wt_congestion unset): what live-carriers.json states
// is in force (`want`, "" for a refused carrier) and whether the capture logs that it could not
// honour the value.
void check_congestion(const grc_net_module_table_v1 *module, grc::live::CarrierServices services, const char *asked,
                      const std::string &want, bool want_log, const std::string &what) {
  using namespace grc::live;  // NOLINT
  std::vector<std::string> said;
  services.log = [&said](int, const std::string &line) {
    if (line.find("GRC_LIVE_WT_CONGESTION") != std::string::npos) said.push_back(line);
  };
  if (asked != nullptr) services.config["wt_congestion"] = asked;
  CarrierSet set(1, services);
  std::string error;
  std::unique_ptr<NetWtCarrier> wt = NetWtCarrier::create(module, &error);
  if (wt == nullptr || !set.add(kCarrierWt, std::move(wt), &error)) {
    check(false, what + ": no carrier (" + error + ")");
    return;
  }
  const bool started = set.start(&error);
  const std::string json = set.carriers_json();
  if (want.empty()) {
    check(!started && starts_with(error, std::string("carrier-config-invalid: GRC_LIVE_WT_CONGESTION=") + asked) &&
              json.find("\"status\":\"failed\"") != std::string::npos &&
              json.find("\"congestion\":null") != std::string::npos,
          what + ": refused, with the reason (" + error + ")");
  } else {
    check(started && json.find("\"congestion\":\"" + want + "\"") != std::string::npos,
          what + ": live-carriers.json states " + want + " (" + error + ")");
  }
  check(said.size() == (want_log ? 1U : 0U),
        what + (want_log ? ": one log line says so" : ": nothing to log") + (said.empty() ? "" : " (" + said[0] + ")"));
  if (want.empty()) {
    check(said.size() == 1 && said[0].find(error) != std::string::npos, what + ": the log line gives the reason");
  }
  set.stop();
}

}  // namespace

int main(int argc, char **argv) {
  using namespace grc::live;  // NOLINT
  const bool require_real = argc == 5 && std::strcmp(argv[4], "--require-real-module") == 0;
  if (argc != 4 && !require_real) {
    std::fprintf(stderr, "usage: rs_net_module_test <no-entry> <bad-abi> <car3> [--require-real-module]\n");
    return 2;
  }
  std::string error;
  bool refused = load_net_module_at("/nonexistent/librender_stream_net.so", &error) == nullptr;
  check(refused && starts_with(error, "net-module-missing: "),
        "a missing module is net-module-missing (" + error + ")");
  error.clear();
  refused = load_net_module_at(argv[1], &error) == nullptr;
  check(refused && starts_with(error, "net-module-abi: "),
        "a module without grc_net_module_v1 is net-module-abi (" + error + ")");
  error.clear();
  refused = load_net_module_at(argv[2], &error) == nullptr;
  check(refused && starts_with(error, "net-module-abi: "),
        "a module with another table version is net-module-abi (" + error + ")");
  // TRK3: a CAR3-era table (size 40, no `features`) still loads and serves no tracks.
  error.clear();
  const grc_net_module_table_v1 *car3 = load_net_module_at(argv[3], &error);
  check(car3 != nullptr && car3->size == 40 && !net_module_serves_tracks(car3),
        "TRK3: a size-40 (CAR3-era) module loads and serves no tracks (" + error + ")");
  {
    grc_net_module_table_v1 t{};
    t.abi_version = GRC_NET_MODULE_ABI_VERSION;
    t.size = sizeof(grc_net_module_table_v1);
    t.features = GRC_NET_FEATURE_TRACKS;
    check(sizeof(t) == 48 && net_module_serves_tracks(&t), "TRK3: size 48 with the tracks bit serves tracks");
    t.features = 0;
    check(!net_module_serves_tracks(&t), "TRK3: size 48 with features 0 serves no tracks");
    t.features = 2u;
    check(!net_module_serves_tracks(&t), "TRK3: size 48 with only another bit serves no tracks");
    check(net_module_serves_audio(&t), "audio: bit 1 enables audio independently of generic tracks");
    t.features = GRC_NET_FEATURE_TRACKS;
    check(!net_module_serves_audio(&t), "audio: tracks bit alone never enables audio");
    t.features |= GRC_NET_FEATURE_AUDIO;
    check(net_module_serves_audio(&t), "audio: both bits enable audio");
    t.size = 43;
    check(!net_module_serves_audio(&t), "audio: a partial features field is never read");
    t.size = 40;
    check(!net_module_serves_tracks(&t), "TRK3: a size-40 table is never read for features");
    check(!net_module_serves_audio(nullptr), "audio: a null module never enables audio");
    check(!net_module_serves_tracks(nullptr), "TRK3: a null table serves no tracks");
    t.size = sizeof(grc_net_module_table_v1);
    t.features = GRC_NET_FEATURE_CONGESTION;
    check(net_module_chooses_congestion(&t), "congestion: bit 2 says wt reads wt_congestion");
    t.features = GRC_NET_FEATURE_TRACKS | GRC_NET_FEATURE_AUDIO;
    check(!net_module_chooses_congestion(&t), "congestion: the other bits never say so");
    t.features = GRC_NET_FEATURE_CONGESTION;
    t.size = 40;
    check(!net_module_chooses_congestion(&t), "congestion: a size-40 table is never read for features");
    check(!net_module_chooses_congestion(nullptr), "congestion: a null module reads nothing");
  }
  // CAR4: the TLS entry is looked up on its own; the bad-ABI fake (a CAR3-shaped module) has none.
  {
    void *handle = nullptr;
    error.clear();
    load_net_module_at(argv[2], &error, &handle);
    check(handle != nullptr, "the bad-ABI fake still dlopen()s (its handle is reported)");
    error.clear();
    check(net_tls_table(handle, argv[2], &error) == nullptr && starts_with(error, "net-module-abi: "),
          "a module without grc_net_tls_v1 is net-module-abi for wss (" + error + ")");
    error.clear();
    check(net_tls_table(nullptr, "x", &error) == nullptr && starts_with(error, "net-module-missing: "),
          "no handle is net-module-missing (" + error + ")");
  }
  const std::string beside = default_net_module_path();
  check(beside.ends_with("/" + grc::rs::library_file_name("render_stream_net")),
        "the default path is beside this binary (" + beside + ")");

  if (!std::filesystem::exists(grc::rs::fs_path(beside))) {
    if (require_real) {
      check(false, "required real module missing: " + beside);
      return 1;
    }
    std::printf("skip the real-module checks: %s not built (scripts/build-rs-net.sh)\n", beside.c_str());
    return g_failed == 0 ? 0 : 1;
  }
  error.clear();
  const grc_net_module_table_v1 *m = load_net_module(nullptr, &error);
  check(m != nullptr, "the real module loads (" + error + ")");
  if (m == nullptr) return 1;
  std::printf("info real table: abi_version=%u size=%u carrier_abi_version=%u features=%llu module_version=%s\n",
              m->abi_version, m->size, m->carrier_abi_version,
              static_cast<unsigned long long>(m->features), m->module_version ? m->module_version : "?");
  check(m->carrier_abi_version == GRC_CARRIER_ABI_VERSION && m->module_version != nullptr &&
            starts_with(m->module_version, "render-stream-net "),
        std::string("its table: carrier ABI 1, version ") + (m->module_version ? m->module_version : "?"));
  check(load_net_module(nullptr, &error) == m, "loaded once (cached)");
  error.clear();
  const grc_net_tls_table_v1 *tls = load_net_tls(nullptr, &error);
  check(tls != nullptr && tls->abi_version == GRC_NET_TLS_ABI_VERSION && tls->module_version != nullptr &&
            std::strcmp(tls->module_version, m->module_version) == 0,
        "CAR4: the real module's grc_net_tls_v1, version " + std::to_string(GRC_NET_TLS_ABI_VERSION) +
            ", same module version (" + error + ")");
  if (tls != nullptr) {
    error.clear();
    check(NetTlsContext::create(tls, "/nonexistent/cert.pem", "/nonexistent/key.pem", &error) == nullptr &&
              starts_with(error, "tls-config-invalid: "),
          "an unreadable pair is tls-config-invalid (" + error + ")");
  }

  const std::string dir = grc::test::temp_directory("rs-net-module-test");
  check(!dir.empty(), "an evidence dir");
  CarrierServices services;
  services.config["wt_listen"] = "127.0.0.1:0";
  services.config["path"] = "/render-stream";
  services.config["subprotocols"] = "render-stream.24";
  services.config["hello_token_subprotocols"] = "render-stream.24";
  services.config["max_inbound_text"] = "4096";
  services.config["max_queued_bytes"] = "67108864";
  services.config["wt_cert"] = "self";
  services.config["evidence_dir"] = dir;
  CarrierSet set(2, services);
  std::unique_ptr<NetWtCarrier> wt = NetWtCarrier::create(m, &error);
  check(wt != nullptr, "wt_create (" + error + ")");
  if (wt == nullptr) {
    grc::test::remove_tree(dir);
    return 1;
  }
  NetWtCarrier *raw = wt.get();
  check(net_module_serves_audio(m) && raw->media_threaded(), "audio: module adapter forwards the media ABI tail");
  check(set.add(kCarrierWt, std::move(wt), &error), "added as index 1 (" + error + ")");
  check(set.start(&error), "started (" + error + ")");
  const std::string json = set.carriers_json();
  std::printf("%s\n", json.c_str());
  const CarrierInfo info = raw->info();
  check(info.transport == "udp" && info.port > 0 && info.address == "127.0.0.1",
        "bound udp 127.0.0.1:" + std::to_string(info.port));
  check(info.tls == "self-signed" && info.cert_sha256.size() == 64, "self-signed, sha256 " + info.cert_sha256);
  FILE *f = grc::rs::open_file(dir + "/live-cert-sha256", "r");
  char line[80] = {0};
  if (f != nullptr) {
    if (std::fgets(line, sizeof line, f) == nullptr) line[0] = '\0';
    std::fclose(f);
  }
  check(std::string(line) == info.cert_sha256 + "\n", "evidence/live-cert-sha256 is the hash");
  check(json.find("\"name\":\"wt\"") != std::string::npos &&
            json.find("\"transport\":\"udp\"") != std::string::npos &&
            json.find("\"module_version\":\"render-stream-net ") != std::string::npos,
        "live-carriers.json names wt over udp with its module version");
  check(json.find("\"congestion\":\"cubic\"") != std::string::npos,
        "live-carriers.json: wt_congestion unset is cubic");
  check(set.take_events().empty(), "no events without a client");
  set.stop();
  check(raw->abi().outstanding_buffers() == 0, "no host buffer outstanding after stop");

  check(net_module_chooses_congestion(m), "the real module reads wt_congestion");
  check_congestion(m, services, "", "cubic", false, "congestion empty");
  check_congestion(m, services, "cubic", "cubic", false, "congestion cubic");
  check_congestion(m, services, "bbr", "bbr", false, "congestion bbr");
  check_congestion(m, services, "reno", "", true, "congestion reno");
  g_module = m;
  grc_net_module_table_v1 older = *m;
  older.features &= ~GRC_NET_FEATURE_CONGESTION;
  older.wt_create = create_before_congestion;
  check_congestion(&older, services, nullptr, "cubic", false, "older module, unset");
  check_congestion(&older, services, "cubic", "cubic", false, "older module, cubic");
  check_congestion(&older, services, "bbr", "cubic", true, "older module, bbr");
  check_congestion(&older, services, "reno", "", true, "older module, reno");
  check(grc::test::remove_tree(dir), "remove the evidence dir recursively");
  return g_failed == 0 ? 0 : 1;
}
