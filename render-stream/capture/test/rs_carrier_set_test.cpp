// rs_carrier_set_test: the CarrierSet (rs_carrier_set.h) and the grc_carrier_v1 adapter
// (grc_carrier.h): id namespacing,
// routing, close, queued bytes, per-connection order, the admission total across carriers
// (including the real rs_ws server as `ws`), conn-id-overflow, no callback after stop, the owner
// ledger, resource events and services, GRC_LIVE_CARRIERS parsing and live-carriers.json.
// the two admission pools, admit_subprotocol through the C ABI,
// the admit-pool-mismatch doom, `sessions` counting view connections only, and the host struct's
// size covering admit_subprotocol.
//
// The CAR1 sabotages are test-only: CarrierSet::Sabotage::RouteByLocal must fail the routing
// check and PerCarrierAdmission the admission check; main() runs both checks under each and
// fails if a sabotage goes unnoticed.
#include "rs_platform.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "grc_carrier.h"
#include "rs_carrier_set.h"
#include "rs_ws.h"

using grc::rs::SocketHandle;
using grc::rs::kInvalidSocket;
using grc::live::AbiCarrier;
using grc::live::CarrierServices;
using grc::live::CarrierSet;
using grc::live::Event;

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const std::string &what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

// ------------------------------------------------------------------- a fake C ABI carrier

struct Fake {
  explicit Fake(std::string n) : name(std::move(n)) {
    vt.abi_version = GRC_CARRIER_ABI_VERSION;
    vt.size = sizeof(grc_carrier_v1);
    vt.name = name.c_str();
    vt.self = this;
    vt.start = &Fake::start;
    vt.stop = &Fake::stop;
    vt.send_binary = &Fake::send_binary;
    vt.send_text = &Fake::send_text;
    vt.close = &Fake::close;
    vt.queued_bytes = &Fake::queued_bytes;
    vt.max_queued_bytes = &Fake::max_queued_bytes;
    vt.destroy = &Fake::destroy;
  }

  std::string name;
  grc_carrier_v1 vt{};
  const grc_carrier_host_v1 *host = nullptr;
  bool fail_start = false;
  bool started = false;
  bool stopped = false;
  std::function<void()> on_stop;
  int destroyed = 0;
  bool hold = false;  // keep sent buffers (queued) until flush()
  std::set<std::uint32_t> open;
  std::map<std::uint32_t, std::vector<std::string>> received;  // "b:<bytes>" / "t:<text>"
  std::vector<std::tuple<std::uint32_t, std::uint16_t, std::string>> closes;
  std::map<std::uint32_t, std::uint64_t> queued;
  std::map<std::uint32_t, std::uint64_t> maxq;
  std::vector<std::pair<std::uint32_t, void *>> held;  // (local, owner)
  std::vector<std::pair<std::uint32_t, std::size_t>> held_len;

  static Fake *me(void *self) { return static_cast<Fake *>(self); }
  static int start(void *self, const grc_carrier_host_v1 *host, char *error, std::size_t cap) {
    Fake *f = me(self);
    if (f->fail_start) {
      std::snprintf(error, cap, "bind failed");
      return 0;
    }
    f->host = host;
    f->started = true;
    return 1;
  }
  static void stop(void *self) {
    Fake *f = me(self);
    f->flush();
    f->stopped = true;
    if (f->on_stop) f->on_stop();
  }
  static int send(Fake *f, std::uint32_t local, grc_buf m, const char *tag) {
    if (f->open.count(local) == 0) {
      f->host->release(f->host->host, m.owner);
      return 0;
    }
    f->received[local].push_back(std::string(tag) +
                                 std::string(reinterpret_cast<const char *>(m.data), m.len));
    f->queued[local] += m.len;
    f->maxq[local] = std::max(f->maxq[local], f->queued[local]);
    if (f->hold) {
      f->held.emplace_back(local, m.owner);
      f->held_len.emplace_back(local, m.len);
    } else {
      f->queued[local] -= m.len;
      f->host->release(f->host->host, m.owner);
    }
    return 1;
  }
  static int send_binary(void *self, std::uint32_t local, grc_buf m) { return send(me(self), local, m, "b:"); }
  static int send_text(void *self, std::uint32_t local, grc_buf m) { return send(me(self), local, m, "t:"); }
  static void close(void *self, std::uint32_t local, std::uint16_t code, const char *reason, std::size_t len) {
    me(self)->closes.emplace_back(local, code, std::string(reason, len));
  }
  static std::uint64_t queued_bytes(void *self, std::uint32_t local) {
    auto it = me(self)->queued.find(local);
    return it == me(self)->queued.end() ? 0 : it->second;
  }
  static std::uint64_t max_queued_bytes(void *self, std::uint32_t local) {
    auto it = me(self)->maxq.find(local);
    return it == me(self)->maxq.end() ? 0 : it->second;
  }
  static void destroy(void *self) { ++me(self)->destroyed; }

  void flush() {
    for (std::size_t i = 0; i < held.size(); ++i) {
      queued[held_len[i].first] -= held_len[i].second;
      host->release(host->host, held[i].second);
    }
    held.clear();
    held_len.clear();
  }

  // Carrier-side helpers: what a real carrier's I/O would report.
  int admit(std::uint32_t local) { return host->admit(host->host, local); }
  int admit_sp(std::uint32_t local, const std::string &sp) {
    return host->admit_subprotocol(host->host, local, sp.data(), sp.size());
  }
  void opened(std::uint32_t local, const std::string &sp = "render-stream.24",
              const std::string &origin = "") {
    open.insert(local);
    host->opened(host->host, local, sp.data(), sp.size(), origin.data(), origin.size());
  }
  bool connect(std::uint32_t local) {
    if (admit(local) != 1) return false;
    opened(local);
    return true;
  }
  void text(std::uint32_t local, const std::string &t) { host->text(host->host, local, t.data(), t.size()); }
  void closed(std::uint32_t local, std::uint16_t code = 1000, const std::string &reason = "") {
    open.erase(local);
    host->closed(host->host, local, code, reason.data(), reason.size());
  }
};

std::unique_ptr<AbiCarrier> adopt(Fake &f) {
  std::string error;
  auto c = AbiCarrier::adopt(&f.vt, &error);
  check(c != nullptr, "adopt " + f.name + ": " + error);
  return c;
}

struct Pair {
  Fake a{"fa"};
  Fake b{"fb"};
  std::unique_ptr<CarrierSet> set;
};

// Fake `fa` at index 0 and `fb` at index 2 (the sabotage RouteByLocal sends both to 0).
std::unique_ptr<Pair> make_fakes(std::size_t cap, CarrierSet::Sabotage sabotage,
                                CarrierServices services = CarrierServices()) {
  auto p = std::make_unique<Pair>();
  p->set = std::make_unique<CarrierSet>(cap, std::move(services));
  p->set->set_sabotage_for_test(sabotage);
  std::string error;
  check(p->set->add(0, adopt(p->a), &error), "add fa: " + error);
  check(p->set->add(2, adopt(p->b), &error), "add fb: " + error);
  check(p->set->start(&error), "start: " + error);
  return p;
}

const std::uint32_t kB = 2u << 24;

// ------------------------------------------------------------------- the checks

// D5 routing: one local id on two carriers is two hub connections, and every hub call reaches the
// carrier the id names. Returns false on any miss (RouteByLocal must make it false).
bool routing_holds(CarrierSet::Sabotage sabotage) {
  auto p = make_fakes(4, sabotage);
  bool ok = true;
  ok &= p->a.connect(1);
  ok &= p->b.connect(1);
  const std::vector<Event> ev = p->set->take_events();
  ok &= ev.size() == 2 && ev[0].kind == Event::Opened && ev[0].conn == 1 && ev[0].carrier == "fa" &&
        ev[1].kind == Event::Opened && ev[1].conn == (kB | 1) && ev[1].carrier == "fb";
  ok &= p->set->send_binary(kB | 1, {1, 2, 3});
  ok &= p->set->send_text(kB | 1, "hello");
  ok &= p->set->send_binary(1, {9});
  ok &= p->b.received[1].size() == 2 && p->b.received[1][0] == std::string("b:\x01\x02\x03", 5) &&
        p->b.received[1][1] == "t:hello";
  ok &= p->a.received[1].size() == 1 && p->a.received[1][0] == "b:\x09";
  p->b.hold = true;
  ok &= p->set->send_binary(kB | 1, std::vector<std::uint8_t>(100, 7));
  ok &= p->set->queued_bytes(kB | 1) == 100 && p->set->queued_bytes(1) == 0;
  ok &= p->set->max_queued_bytes(kB | 1) == 100;
  p->b.flush();
  ok &= p->set->queued_bytes(kB | 1) == 0 && p->set->max_queued_bytes(kB | 1) == 100;
  p->set->close(kB | 1, 4000, "bye");
  ok &= p->b.closes.size() == 1 && std::get<0>(p->b.closes[0]) == 1 &&
        std::get<1>(p->b.closes[0]) == 4000 && std::get<2>(p->b.closes[0]) == "bye";
  ok &= p->a.closes.empty();
  p->set->stop();
  return ok;
}

// D6: GRC_LIVE_MAX_CONNECTIONS is one total across carriers. Returns false when a carrier can go
// past the total (PerCarrierAdmission must make it false).
bool admission_total_holds(CarrierSet::Sabotage sabotage) {
  auto p = make_fakes(2, sabotage);
  bool ok = true;
  ok &= p->a.connect(1);
  ok &= p->b.connect(1);
  ok &= p->set->admitted() == 2;
  ok &= p->a.admit(2) == 0;  // the third connection, on either carrier, is refused
  ok &= p->b.admit(2) == 0;
  p->b.closed(1);  // the slot returns at closed
  ok &= p->set->admitted() == 1;
  ok &= p->a.connect(2);
  ok &= p->set->admitted() == 2;
  ok &= p->b.admit(3) == 0;
  // A slot granted to a connection that never opens returns at rejected().
  p->a.closed(2);
  ok &= p->b.admit(3) == 1;
  p->b.host->rejected(p->b.host->host, 3, GRC_REJECT_CAPACITY, "", 0);
  ok &= p->set->admitted() == 1;
  ok &= p->set->admitted_max() == 2;
  p->set->stop();
  return ok;
}

void test_routing_and_sabotage() {
  check(routing_holds(CarrierSet::Sabotage::None), "routing: namespaced ids reach their carrier");
  check(!routing_holds(CarrierSet::Sabotage::RouteByLocal),
        "sabotage route-by-local: the routing check must fail");
}

void test_admission_and_sabotage() {
  check(admission_total_holds(CarrierSet::Sabotage::None), "admission: a total across carriers");
  check(!admission_total_holds(CarrierSet::Sabotage::PerCarrierAdmission),
        "sabotage per-carrier admission: the admission check must fail");
}

void test_unknown_index() {
  std::vector<std::string> logs;
  CarrierServices s;
  s.log = [&logs](int, const std::string &line) { logs.push_back(line); };
  auto p = make_fakes(4, CarrierSet::Sabotage::None, s);
  const std::uint32_t conn = (5u << 24) | 1;
  check(!p->set->send_binary(conn, {1}), "unknown index: send_binary returns false");
  check(!p->set->send_text(conn, "x"), "unknown index: send_text returns false");
  check(p->set->queued_bytes(conn) == 0 && p->set->max_queued_bytes(conn) == 0,
        "unknown index: queued bytes 0");
  p->set->close(conn, 1000, "");
  check(logs.size() == 1, "unknown index: logged once (got " + std::to_string(logs.size()) + ")");
  check(p->a.received.empty() && p->b.received.empty(), "unknown index: nothing delivered");
}

void test_event_order() {
  auto p = make_fakes(4, CarrierSet::Sabotage::None);
  // Interleaved callbacks across carriers and connections.
  p->b.connect(1);
  p->a.connect(7);
  p->b.text(1, "b1");
  p->a.text(7, "a1");
  p->b.text(1, "b2");
  p->a.text(7, "a2");
  p->b.closed(1, 1001, "gone");
  p->a.text(7, "a3");
  const std::vector<Event> ev = p->set->take_events();
  std::vector<std::string> a_seq;
  std::vector<std::string> b_seq;
  std::size_t last_a = 0;
  std::size_t first_b = ev.size();
  for (std::size_t i = 0; i < ev.size(); ++i) {
    const Event &e = ev[i];
    const std::string tag = e.kind == Event::Opened ? "open"
                            : e.kind == Event::Text ? "text:" + e.text
                            : e.kind == Event::Closed ? "closed:" + std::to_string(e.code) + ":" + e.reason
                                                      : "other";
    if (e.conn == 7) {
      a_seq.push_back(tag);
      last_a = i;
    } else if (e.conn == (kB | 1)) {
      b_seq.push_back(tag);
      if (first_b == ev.size()) first_b = i;
    }
    check(e.t_ns != 0, "event order: t_ns set");
  }
  check(a_seq == std::vector<std::string>{"open", "text:a1", "text:a2", "text:a3"},
        "event order: carrier fa's connection in callback order");
  check(b_seq == std::vector<std::string>{"open", "text:b1", "text:b2", "closed:1001:gone"},
        "event order: carrier fb's connection in callback order");
  check(last_a < first_b, "event order: carriers drained in index order");
  // A text before opened or after closed is a fault and never an event.
  p->b.text(1, "late");
  p->a.host->text(p->a.host->host, 9, "x", 1);
  check(p->set->take_events().empty(), "event order: text outside open..closed dropped");
  check(p->set->faults(2, "event-order") == 1 && p->set->faults(0, "event-order") == 1,
        "event order: each counted as an event-order fault");
}

void test_conn_id_overflow() {
  auto p = make_fakes(4, CarrierSet::Sabotage::None);
  const std::uint32_t big = GRC_CARRIER_LOCAL_MAX + 1;
  check(p->a.admit(big) == 0, "overflow: admit of 2^24 refused");
  check(p->a.admit(0) == 0, "overflow: admit of 0 refused");
  check(p->set->faults(0, "conn-id-overflow") == 2, "overflow: two conn-id-overflow faults");
  check(p->set->admitted() == 0, "overflow: no slot held");
  // A carrier that opens it anyway is closed (1011) from the main thread, never reported.
  p->a.opened(big);
  const std::vector<Event> ev = p->set->take_events();
  check(ev.empty(), "overflow: no Opened event reaches the hub");
  check(p->a.closes.size() == 1 && std::get<0>(p->a.closes[0]) == big &&
            std::get<1>(p->a.closes[0]) == 1011 && std::get<2>(p->a.closes[0]) == "conn-id-overflow",
        "overflow: the connection is closed 1011 conn-id-overflow");
  p->a.closed(big, 1011, "conn-id-overflow");
  check(p->set->take_events().empty(), "overflow: its closed() is absorbed");
  check(p->set->faults(0, "conn-id-overflow") == 3, "overflow: counted");
  check(p->set->faults(0, "event-order") == 0, "overflow: no event-order fault for the absorbed close");
  // The largest valid local works and namespaces without touching the index bits.
  check(p->b.connect(GRC_CARRIER_LOCAL_MAX), "overflow: local 2^24-1 admitted");
  const std::vector<Event> ok = p->set->take_events();
  check(ok.size() == 1 && ok[0].conn == (kB | GRC_CARRIER_LOCAL_MAX), "overflow: 2^24-1 namespaced");
  // Opened without a granted admit is the same kind of refusal.
  p->a.opened(5);
  check(p->set->take_events().empty() && p->set->faults(0, "opened-without-admit") == 1,
        "opened without admit: refused and counted");
}

void test_stop_and_ledger() {
  auto p = make_fakes(4, CarrierSet::Sabotage::None);
  auto *fa = static_cast<AbiCarrier *>(p->set->carrier(0));
  p->a.connect(1);
  p->a.hold = true;
  p->set->take_events();
  check(p->set->send_binary(1, {1, 2, 3, 4}), "ledger: send accepted");
  check(p->set->send_text(1, "held"), "ledger: text accepted");
  check(fa->outstanding_buffers() == 2, "ledger: two buffers held by the carrier");
  check(!p->set->send_binary(99, {1}), "ledger: send to an unknown local fails");
  check(fa->outstanding_buffers() == 2, "ledger: ...and its buffer is released");
  p->a.closed(1);
  check(p->set->take_events().size() == 1, "stop: the Closed before stop is drained");
  p->set->stop();
  check(p->a.stopped, "stop: carrier stopped");
  check(fa->outstanding_buffers() == 0, "ledger: every buffer released by stop");
  check(p->set->faults(0, "buffer-held-after-stop") == 0, "ledger: no buffer-held-after-stop fault");
  // No callback after stop: everything is ignored and counted.
  p->a.opened(3);
  p->a.text(3, "x");
  check(fa->late_callbacks() == 2, "stop: late callbacks counted");
  check(fa->take_events().empty(), "stop: late callbacks queue nothing");
  check(p->set->take_events().empty(), "stop: the set reports nothing after stop");
  check(p->set->faults(0, "callback-after-stop") == 2, "stop: callback-after-stop faults");
  check(!p->set->send_binary(1, {1}), "stop: sends refused after stop");
  check(p->set->admitted() == 0, "stop: no slot left held");
  p->set.reset();
  check(p->a.destroyed == 1 && p->b.destroyed == 1, "destroy: each carrier destroyed once");
}

struct MapSource final : grc::live::ResourceSource {
  std::map<std::string, std::shared_ptr<const grc::rs::PageBytes>> bodies;
  std::shared_ptr<const grc::rs::PageBytes> lookup(std::string_view hash) override {
    auto it = bodies.find(std::string(hash));
    return it == bodies.end() ? nullptr : it->second;
  }
  std::map<std::string, std::shared_ptr<const grc::rs::PageBytes>> zstd;
  std::shared_ptr<const grc::rs::PageBytes> lookup_coded(std::string_view hash,
                                                                grc::live::Coding coding) override {
    auto it = zstd.find(std::string(hash));
    return coding != grc::live::Coding::Zstd || it == zstd.end() ? nullptr : it->second;
  }
  std::vector<bool> viewers;  // whole_body_viewer's calls
  void whole_body_viewer(bool opened) override { viewers.push_back(opened); }
};

void test_resources_and_services() {
  MapSource source;
  const std::string h(64, 'a');
  source.bodies[h] = std::make_shared<const grc::rs::PageBytes>(std::vector<std::uint8_t>{5, 6, 7});
  CarrierServices s;
  s.resources = &source;
  s.auth_token = "secret";
  // CAR8: a portless entry parses and is matched exactly -- the same check rs-net's wt calls.
  std::string origin_error;
  check(grc::live::parse_allowed_origins("http://127.0.0.1:8080,https://example.com", &s.allowed_origins, &origin_error),
        "portless origin parses");
  s.config["listen"] = "127.0.0.1:0";
  auto p = make_fakes(4, CarrierSet::Sabotage::None, s);
  const grc_carrier_host_v1 *host = p->b.host;
  auto *fb = static_cast<AbiCarrier *>(p->set->carrier(2));
  check(host->abi_version == GRC_CARRIER_ABI_VERSION && host->size == sizeof(grc_carrier_host_v1),
        "host: version and size");
  check(host->config(host->host, "listen") != nullptr &&
            std::string(host->config(host->host, "listen")) == "127.0.0.1:0",
        "host: config value");
  check(host->config(host->host, "tls_cert") == nullptr, "host: unset config is NULL");
  check(host->token_ok(host->host, "secret", 6) == 1, "host: right token");
  check(host->token_ok(host->host, "secreT", 6) == 0, "host: wrong token");
  check(host->origin_ok(host->host, "", 0) == 1, "host: no origin");
  check(host->origin_ok(host->host, "http://127.0.0.1:8080", 21) == 1, "host: allowed origin");
  check(host->origin_ok(host->host, "http://evil:1", 13) == 0, "host: foreign origin");
  check(host->origin_ok(host->host, "https://example.com", 19) == 1, "host: portless allowed origin");
  check(host->origin_ok(host->host, "https://example.com:443", 23) == 0, "host: portless entry is exact");
  grc_buf buf{};
  check(host->lookup(host->host, h.data(), GRC_CODING_IDENTITY, &buf) == 1 && buf.len == 3 &&
            buf.data[0] == 5,
        "host: lookup found");
  grc_buf coded{};
  check(host->lookup(host->host, h.data(), GRC_CODING_GZIP, &coded) == 0,
        "host: a coding the source does not hold misses (serve identity)");
  check(fb->outstanding_buffers() == 1, "host: lookup buffer counted");
  host->release(host->host, buf.owner);
  check(fb->outstanding_buffers() == 0, "host: lookup buffer released");
  const std::string miss(64, 'b');
  check(host->lookup(host->host, miss.data(), GRC_CODING_IDENTITY, &buf) == 0, "host: lookup miss");
  // lookup_coded: the held coded body with its identity size; 2 when servable in another form.
  const std::string hz(64, 'c');
  source.bodies[hz] = std::make_shared<const grc::rs::PageBytes>(std::vector<std::uint8_t>(40, 1));
  source.zstd[hz] = std::make_shared<const grc::rs::PageBytes>(std::vector<std::uint8_t>{9, 9});
  std::uint64_t identity_bytes = 0;
  grc_buf held{};
  check(host->size >= offsetof(grc_carrier_host_v1, lookup_coded) + sizeof(void *) && host->lookup_coded != nullptr,
        "host: lookup_coded is offered");
  check(host->lookup_coded(host->host, hz.data(), GRC_CODING_ZSTD, &held, &identity_bytes) == 1 && held.len == 2 &&
            held.data[0] == 9 && identity_bytes == 40,
        "host: lookup_coded gives the held body and the identity size");
  check(fb->outstanding_buffers() == 1, "host: lookup_coded buffer counted");
  host->release(host->host, held.owner);
  check(fb->outstanding_buffers() == 0, "host: lookup_coded buffer released");
  identity_bytes = 0;
  grc_buf untouched{};
  check(host->lookup_coded(host->host, hz.data(), GRC_CODING_GZIP, &untouched, &identity_bytes) == 2 &&
            untouched.data == nullptr && identity_bytes == 40,
        "host: lookup_coded of a coding not held is 2 with the identity size");
  identity_bytes = 0;
  check(host->lookup_coded(host->host, h.data(), GRC_CODING_IDENTITY, nullptr, &identity_bytes) == 2 &&
            identity_bytes == 3,
        "host: lookup_coded(identity) is a size probe");
  check(host->lookup_coded(host->host, miss.data(), GRC_CODING_ZSTD, &untouched, &identity_bytes) == 0,
        "host: lookup_coded miss");
  check(host->lookup_coded(host->host, hz.data(), static_cast<grc_coding>(7), &untouched, &identity_bytes) == 0,
        "host: lookup_coded of an unknown coding refuses");
  check(fb->outstanding_buffers() == 0, "host: lookup_coded leaves no buffer");
  host->resource_served(host->host, 4, h.data(), 200, GRC_CODING_GZIP, 3, 2);
  host->rejected(host->host, 5, GRC_REJECT_AUTH, "", 0);
  host->rejected(host->host, 6, GRC_REJECT_ORIGIN, "http://evil:1", 13);
  const std::vector<Event> ev = p->set->take_events();
  check(ev.size() == 3, "resources: three events");
  if (ev.size() == 3) {
    check(ev[0].kind == Event::HttpGet && ev[0].method == "GET" && ev[0].route == "resource" &&
              ev[0].hash == h && ev[0].http_status == 200 && ev[0].bytes == 3 &&
              ev[0].coding == "gzip" && ev[0].coded_bytes == 2 && ev[0].carrier == "fb",
          "resources: resource_served is an HttpGet event");
    check(ev[1].kind == Event::AuthRejected && ev[1].http_status == 401, "rejected auth: 401");
    check(ev[2].kind == Event::OriginRejected && ev[2].http_status == 403 &&
              ev[2].origin == "http://evil:1" && ev[2].route == "upgrade",
          "rejected origin: 403 with the origin");
  }
  const std::string json = p->set->carriers_json();
  check(json.find("\"schema\":\"render-stream-live-carriers/1\"") != std::string::npos &&
            json.find("\"name\":\"fb\",\"index\":2,\"status\":\"listening\"") != std::string::npos &&
            json.find("\"resource_gets\":1") != std::string::npos &&
            json.find("\"abi_version\":1,\"module_version\":null,\"congestion\":null") != std::string::npos,
        "live-carriers.json: " + json);
}

void test_start_failure() {
  Fake a("fa");
  Fake b("fb");
  b.fail_start = true;
  CarrierSet set(1, CarrierServices());
  std::string error;
  check(set.add(0, adopt(a), &error), "add");
  check(set.add(2, adopt(b), &error), "add");
  check(!set.add(2, adopt(b), &error), "add: a taken index refused");
  check(set.start(&error), "start: one failed carrier does not stop the others");
  check(set.started(0) && !set.started(2), "start: per-carrier state");
  check(set.carriers_json().find("\"status\":\"failed\",\"error\":\"bind failed\"") != std::string::npos,
        "start: the failure is recorded");
  Fake c("fc");
  check(!set.add(3, adopt(c), &error) && error == "carrier-late", "add after start: carrier-late");

  Fake only("fo");
  only.fail_start = true;
  CarrierSet lone(1, CarrierServices());
  check(lone.add(0, adopt(only), &error), "add");
  check(!lone.start(&error) && error == "bind failed", "start: the only carrier failing fails");

  Fake bad("bad");
  bad.vt.abi_version = 2;
  check(AbiCarrier::adopt(&bad.vt, &error) == nullptr, "adopt: abi_version 2 refused");
  Fake small("small");
  small.vt.size = GRC_CARRIER_V1_MIN_SIZE - 8;
  check(AbiCarrier::adopt(&small.vt, &error) == nullptr, "adopt: short struct refused");
  Fake upper("Upper");
  check(AbiCarrier::adopt(&upper.vt, &error) == nullptr, "adopt: malformed name refused");
  Fake hole("hole");
  hole.vt.close = nullptr;
  check(AbiCarrier::adopt(&hole.vt, &error) == nullptr, "adopt: null entry point refused");
  Fake big("big");
  big.vt.size = sizeof(grc_carrier_v1) + 16;  // a later v1 that grew: accepted
  auto adopted = AbiCarrier::adopt(&big.vt, &error);
  check(adopted != nullptr, "adopt: a grown v1 struct accepted");
}

void test_carrier_list() {
  std::vector<std::string> names;
  std::string error;
  check(grc::live::parse_carrier_list(nullptr, &names, &error) && names == std::vector<std::string>{"ws"},
        "carriers: unset is ws");
  check(grc::live::parse_carrier_list("ws", &names, &error) && names == std::vector<std::string>{"ws"},
        "carriers: ws");
  check(grc::live::parse_carrier_list(" ws , wt,my-carrier1", &names, &error) &&
            names == std::vector<std::string>{"ws", "wt", "my-carrier1"},
        "carriers: list with spaces");
  for (const char *bad : {"", ",", "ws,", "ws,ws", "WS", "ws;wt", "abcdefghijklmnopq", "w s"}) {
    error.clear();
    check(!grc::live::parse_carrier_list(bad, &names, &error) && error.rfind("carriers-invalid", 0) == 0,
          std::string("carriers: refused \"") + bad + "\" (" + error + ")");
  }
}

// ------------------------------------------------------------------- ws: the real rs_ws server

SocketHandle connect_upgrade(std::uint16_t port, int *status) {
  const auto fd = grc::rs::tcp_connect(grc::rs::loopback_address(grc::rs::AddrFamily::IPv4), port, nullptr);
  if (fd == kInvalidSocket) {
    *status = -1;
    return kInvalidSocket;
  }
  const std::string req =
      "GET /render-stream HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
      "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Protocol: render-stream.24\r\n\r\n";
  if (grc::rs::socket_send(fd, req.data(), req.size()) != static_cast<std::ptrdiff_t>(req.size())) {
    *status = -1;
  }
  std::string head;
  char ch;
  while (head.find("\r\n\r\n") == std::string::npos && grc::rs::socket_recv(fd, &ch, 1) == 1) head.push_back(ch);
  *status = head.size() > 12 ? std::atoi(head.substr(9, 3).c_str()) : -1;
  return fd;
}

std::vector<Event> wait_events(CarrierSet &set, std::size_t n, int timeout_ms) {
  std::vector<Event> out;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (out.size() < n && std::chrono::steady_clock::now() < deadline) {
    for (Event &e : set.take_events()) out.push_back(std::move(e));
    if (out.size() < n) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return out;
}

void test_ws_viewer_limit() {
  grc::live::ServerConfig config;
  config.max_clients = 64;
  config.max_http_clients = grc::live::http_clients_for_viewers(config.max_clients);
  check(config.max_http_clients == 386, "ws: HTTP capacity scales with 64 viewers");
  CarrierSet set(config.max_clients, CarrierServices());
  auto ws = std::make_unique<grc::live::WsCarrier>(config, nullptr, 500);
  auto *server = ws.get();
  std::string error;
  if (!set.add(grc::live::kCarrierWs, std::move(ws), &error) || !set.start(&error)) {
    check(false, "ws: viewer limit setup " + error);
    return;
  }
  std::vector<SocketHandle> viewers;
  int status = 0;
  for (std::size_t i = 0; i < config.max_clients; ++i) {
    const auto fd = connect_upgrade(server->port(), &status);
    check(status == 101, "ws: admit viewer " + std::to_string(i + 1));
    viewers.push_back(fd);
  }
  check(wait_events(set, 64, 2000).size() == 64 && set.admitted() == 64, "ws: 64 viewers open");
  const auto extra = connect_upgrade(server->port(), &status);
  check(status == 503, "ws: viewer 65 gets 503");
  if (extra != kInvalidSocket) grc::rs::socket_close(extra);
  grc::rs::socket_close(viewers.back());
  const auto events = wait_events(set, 1, 2000);
  check(events.size() == 1 && events.front().kind == Event::Closed && set.admitted() == 63,
        "ws: one viewer released");
  viewers.back() = connect_upgrade(server->port(), &status);
  check(status == 101 && set.admitted() == 64, "ws: replacement viewer admitted");
  for (auto fd : viewers) if (fd != kInvalidSocket) grc::rs::socket_close(fd);
  set.stop();
}

void test_ws_shares_admission() {
  Fake b("fb");
  CarrierSet set(1, CarrierServices());
  grc::live::ServerConfig config;
  config.max_clients = 4;  // ignored: the set's total (1) decides
  config.subprotocols = {"render-stream.24"};
  auto ws = std::make_unique<grc::live::WsCarrier>(config, nullptr, 500);
  grc::live::WsCarrier *wsp = ws.get();
  std::string error;
  check(set.add(grc::live::kCarrierWs, std::move(ws), &error), "ws: add");
  check(set.add(2, adopt(b), &error), "ws: add fb");
  check(set.start(&error), "ws: start " + error);
  check(b.connect(1), "ws: fb takes the one slot");
  int status = 0;
  SocketHandle fd = connect_upgrade(wsp->port(), &status);
  check(status == 503, "ws: upgrade refused 503 while fb holds the slot (got " + std::to_string(status) + ")");
  if (fd != kInvalidSocket) grc::rs::socket_close(fd);
  b.closed(1);
  set.take_events();
  fd = connect_upgrade(wsp->port(), &status);
  check(status == 101, "ws: upgrade accepted once the slot returned (got " + std::to_string(status) + ")");
  std::vector<Event> ev = wait_events(set, 1, 2000);
  check(ev.size() == 1 && ev[0].kind == Event::Opened && ev[0].carrier == "ws" &&
            (ev[0].conn >> 24) == 0 && ev[0].conn != 0,
        "ws: Opened with an index-0 id and carrier ws");
  const std::uint32_t conn = ev.empty() ? 0 : ev[0].conn;
  check(b.admit(2) == 0, "ws: fb refused while ws holds the slot");
  check(set.send_text(conn, "hi"), "ws: send through the set");
  grc::rs::socket_close(fd);
  ev = wait_events(set, 1, 2000);
  check(ev.size() == 1 && ev[0].kind == Event::Closed && ev[0].conn == conn, "ws: Closed");
  check(set.admitted() == 0, "ws: the slot returned at Closed");
  fd = connect_upgrade(wsp->port(), &status);
  ev = wait_events(set, 1, 2000);
  check(status == 101 && ev.size() == 1 && ev[0].conn > conn, "ws: closed local id never reused");
  check(!set.send_media(conn, 0, 0, 1, 0, {'o','l','d'}), "ws: stale local cannot send to reconnect");
  grc::rs::socket_close(fd);
  wait_events(set, 1, 2000);
  check(set.carriers_json().find("\"name\":\"ws\",\"index\":0,\"status\":\"listening\",\"error\":null,"
                                 "\"address\":\"127.0.0.1\",\"port\":" +
                                 std::to_string(wsp->port()) +
                                 ",\"transport\":\"tcp\",\"tls\":\"none\",\"cert_sha256\":null,\"lan_plaintext\":false,"
                                 "\"abi_version\":null") != std::string::npos,
        "ws: live-carriers.json entry");
  set.stop();
}


// ------------------------------------------------------------------- TRK1: two pools

using grc::live::AdmissionPool;

const std::string kViewSp = "render-stream.24";
const std::string kTrackSp = "render-stream-track.1";

CarrierServices track_services() {
  CarrierServices s;
  s.config["subprotocols"] = kViewSp;
  s.config["track_subprotocols"] = kTrackSp;
  return s;
}

void test_two_pools() {
  grc::live::SharedAdmission a(2, 3);
  check(a.cap(AdmissionPool::View) == 2 && a.cap(AdmissionPool::Track) == 3 && a.cap() == 2, "pools: caps");
  check(a.admit(AdmissionPool::View) && a.admit(), "pools: two view slots");
  check(!a.admit(AdmissionPool::View), "pools: the third view slot refused");
  check(a.admit(AdmissionPool::Track) && a.admit(AdmissionPool::Track) && a.admit(AdmissionPool::Track),
        "pools: three track slots while the view pool is full");
  check(!a.admit(AdmissionPool::Track), "pools: the fourth track slot refused");
  check(a.held(AdmissionPool::View) == 2 && a.held() == 2 && a.held(AdmissionPool::Track) == 3,
        "pools: held per pool");
  a.release(AdmissionPool::Track);
  check(a.held(AdmissionPool::Track) == 2 && a.held(AdmissionPool::View) == 2,
        "pools: a track release returns to the track pool only");
  check(!a.admit(AdmissionPool::View), "pools: a freed track slot is not a view slot");
  check(a.admit(AdmissionPool::Track), "pools: ...it is a track slot");
  a.release(AdmissionPool::View);
  a.release();
  check(a.held(AdmissionPool::View) == 0 && a.held(AdmissionPool::Track) == 3,
        "pools: view releases return to the view pool only");
  a.release(AdmissionPool::View);
  check(a.held(AdmissionPool::View) == 0, "pools: release on an empty pool does not underflow");
  check(a.held_max(AdmissionPool::View) == 2 && a.held_max() == 2 && a.held_max(AdmissionPool::Track) == 3,
        "pools: held_max per pool");
  check(a.admit(AdmissionPool::View) && a.held_max(AdmissionPool::View) == 2, "pools: held_max is a high-water mark");
  grc::live::SharedAdmission off(1);
  check(off.cap(AdmissionPool::Track) == 0 && !off.admit(AdmissionPool::Track) && off.admit(),
        "pools: tracks off -> track cap 0, view unchanged");

  AdmissionPool pool = AdmissionPool::View;
  const std::map<std::string, std::string> cfg = {{"subprotocols", "test-view,render-stream.24"},
                                                  {"track_subprotocols", kTrackSp}};
  check(grc::live::subprotocol_pool(cfg, "render-stream.24", &pool) && pool == AdmissionPool::View,
        "subprotocol_pool: second view entry");
  check(grc::live::subprotocol_pool(cfg, kTrackSp, &pool) && pool == AdmissionPool::Track,
        "subprotocol_pool: track");
  check(!grc::live::subprotocol_pool(cfg, "render-stream", &pool) &&
            !grc::live::subprotocol_pool(cfg, "render-stream.25", &pool) &&
            !grc::live::subprotocol_pool(cfg, "", &pool) && !grc::live::subprotocol_pool(cfg, "nope.1", &pool),
        "subprotocol_pool: prefixes, empty and unknown are in neither list");
  check(!grc::live::subprotocol_pool({{"subprotocols", kViewSp}}, kTrackSp, &pool),
        "subprotocol_pool: no track list -> a track subprotocol is unknown");
}

void test_admit_subprotocol() {
  Fake a("fa");
  CarrierSet set(1, track_services(), 2);
  std::string error;
  check(set.add(0, adopt(a), &error) && set.start(&error), "admit_sp: start " + error);
  const grc_carrier_host_v1 *host = a.host;
  check(host->size >= offsetof(grc_carrier_host_v1, admit_subprotocol) + sizeof(void *),
        "host: size covers admit_subprotocol");
  check(host->admit_subprotocol != nullptr, "host: admit_subprotocol set");
  check(host->config(host->host, "track_subprotocols") != nullptr &&
            std::string(host->config(host->host, "track_subprotocols")) == kTrackSp,
        "host: track_subprotocols config");
  check(a.admit_sp(1, kTrackSp) == 1, "admit_sp: a track sp takes a track slot");
  check(set.admitted_tracks() == 1 && set.admitted() == 0, "admit_sp: ...from the track pool");
  check(a.admit_sp(2, kTrackSp) == 1 && a.admit_sp(3, kTrackSp) == 0, "admit_sp: track pool full -> 0");
  check(a.admit_sp(4, kViewSp) == 1 && set.admitted() == 1 && set.admitted_tracks() == 2,
        "admit_sp: a view sp takes a view slot");
  check(a.admit_sp(5, kViewSp) == 0 && a.admit(5) == 0, "admit_sp: view pool full -> 0 (and admit())");
  check(a.admit_sp(6, "nope.1") == 0 && a.admit_sp(6, "") == 0 && a.admit_sp(6, "render-stream-track") == 0,
        "admit_sp: unknown sp -> 0");
  check(host->admit_subprotocol(host->host, 6, nullptr, 0) == 0, "admit_sp: null sp -> 0");
  check(a.admit_sp(1, kTrackSp) == 0 && set.faults(0, "local-reused") == 1, "admit_sp: a reused local is a fault");
  check(a.admit_sp(0, kTrackSp) == 0 && set.faults(0, "conn-id-overflow") == 1, "admit_sp: local 0 refused");
  check(set.admitted() == 1 && set.admitted_tracks() == 2, "admit_sp: refusals hold nothing");

  a.opened(1, kTrackSp);
  a.opened(4, kViewSp);
  std::vector<Event> ev = set.take_events();
  check(ev.size() == 2 && ev[0].kind == Event::Opened && ev[0].subprotocol == kTrackSp && ev[1].kind == Event::Opened &&
            ev[1].subprotocol == kViewSp,
        "admit_sp: both open with their subprotocols");
  check(set.carriers_json().find("\"sessions\":1,") != std::string::npos,
        "sessions: a track Opened is not a session: " + set.carriers_json());
  a.closed(1);
  check(set.admitted_tracks() == 1 && set.admitted() == 1, "admit_sp: a track closed returns a track slot");
  a.host->rejected(a.host->host, 2, GRC_REJECT_CAPACITY, "", 0);
  check(set.admitted_tracks() == 0 && set.admitted() == 1, "admit_sp: a track rejected returns a track slot");
  a.closed(4);
  check(set.admitted() == 0 && set.admitted_tracks() == 0, "admit_sp: a view closed returns a view slot");
  check(set.admitted_tracks_max() == 2 && set.admitted_max() == 1, "admit_sp: held_max per pool");
  set.take_events();
  // A track slot still held at stop returns to the track pool.
  check(a.admit_sp(9, kTrackSp) == 1 && set.admitted_tracks() == 1, "admit_sp: held before stop");
  set.stop();
  check(set.admitted_tracks() == 0 && set.admitted() == 0, "admit_sp: stop returns the track slot");

  // Tracks off (max_tracks 0): a track sp is refused even with the config listing it.
  Fake b("fb");
  CarrierSet off(1, track_services());
  check(off.add(0, adopt(b), &error) && off.start(&error), "admit_sp off: start");
  check(b.admit_sp(1, kTrackSp) == 0 && b.admit_sp(2, kViewSp) == 1, "admit_sp off: track 0, view 1");
  off.stop();
}

// A C ABI carrier's view connections are whole-body viewers from admission to their end, once
// each; its track connections, and connections on the real ws carrier, are not.
void test_whole_body_viewers() {
  MapSource source;
  CarrierServices s;
  s.resources = &source;
  s.config["subprotocols"] = kViewSp;
  s.config["track_subprotocols"] = kTrackSp;
  Fake f("fb");
  CarrierSet set(4, s, 2);
  std::string error;
  check(set.add(2, adopt(f), &error) && set.start(&error), "viewers: start: " + error);
  using Calls = std::vector<bool>;
  check(f.admit_sp(1, kTrackSp) == 1, "viewers: a track is admitted");
  f.opened(1, kTrackSp);
  f.closed(1);
  check(source.viewers.empty(), "viewers: a track connection is none");
  check(f.admit_sp(2, kViewSp) == 1 && source.viewers == Calls{true}, "viewers: a view admission opens one");
  f.opened(2, kViewSp);
  check(f.connect(3) && source.viewers == Calls{true, true}, "viewers: a plain admission opens a second");
  check(f.admit(3) == 0 && source.viewers.size() == 2, "viewers: a refused admission opens none");
  f.closed(2);
  check(source.viewers == Calls{true, true, false}, "viewers: the first close ends one");
  f.closed(3);
  f.closed(3);  // out of order: a fault, not a second end
  check(source.viewers == Calls{true, true, false, false}, "viewers: the last close ends the other, once");
  check(f.admit(4) == 1, "viewers: admitted, never opened");
  f.host->rejected(f.host->host, 4, GRC_REJECT_CAPACITY, "", 0);
  check(source.viewers == Calls{true, true, false, false, true, false}, "viewers: a rejection ends one");
  source.viewers.clear();
  check(f.connect(5) && f.admit_sp(6, kTrackSp) == 1, "viewers: one of each left open");
  set.stop();
  check(source.viewers == Calls{true, false}, "viewers: stop ends the view connection left open");
}

void test_admit_pool_mismatch() {
  Fake a("fa");
  CarrierSet set(2, track_services(), 2);
  std::string error;
  check(set.add(0, adopt(a), &error) && set.start(&error), "mismatch: start " + error);
  // A view slot (admit()) opened with the track subprotocol.
  check(a.admit(1) == 1, "mismatch: view admit");
  a.opened(1, kTrackSp);
  check(set.take_events().empty(), "mismatch: view slot + track sp never reaches the hub");
  check(set.faults(0, "admit-pool-mismatch") == 1, "mismatch: fault counted");
  check(a.closes.size() == 1 && std::get<0>(a.closes[0]) == 1 && std::get<1>(a.closes[0]) == 1011 &&
            std::get<2>(a.closes[0]) == "admit-pool-mismatch",
        "mismatch: closed 1011 admit-pool-mismatch");
  a.text(1, "x");
  a.closed(1, 1011, "admit-pool-mismatch");
  check(set.take_events().empty() && set.admitted() == 0, "mismatch: its text/closed absorbed, view slot back");
  // A track slot opened with the view subprotocol.
  check(a.admit_sp(2, kTrackSp) == 1, "mismatch: track admit");
  a.opened(2, kViewSp);
  check(set.take_events().empty() && set.faults(0, "admit-pool-mismatch") == 2, "mismatch: track slot + view sp");
  check(a.closes.size() == 2 && std::get<0>(a.closes[1]) == 2 && std::get<1>(a.closes[1]) == 1011 &&
            std::get<2>(a.closes[1]) == "admit-pool-mismatch",
        "mismatch: closed 1011 too");
  check(set.admitted_tracks() == 1, "mismatch: the doomed track slot is held until closed");
  a.closed(2, 1011, "admit-pool-mismatch");
  set.take_events();
  check(set.admitted_tracks() == 0 && set.admitted() == 0, "mismatch: track slot back at closed");
  // A track slot opened with an unknown subprotocol counts as a view one: also a mismatch.
  check(a.admit_sp(3, kTrackSp) == 1, "mismatch: track admit 2");
  a.opened(3, "nope.1");
  check(set.take_events().empty() && set.faults(0, "admit-pool-mismatch") == 3, "mismatch: track slot + unknown sp");
  a.closed(3);
  // A view slot opened with an unknown subprotocol keeps today's behaviour (opens).
  check(a.admit(4) == 1, "mismatch: view admit 2");
  a.opened(4, "nope.1");
  const std::vector<Event> ev = set.take_events();
  check(ev.size() == 1 && ev[0].kind == Event::Opened && ev[0].subprotocol == "nope.1",
        "mismatch: view slot + unknown sp still opens");
  check(set.faults(0, "admit-pool-mismatch") == 3, "mismatch: no fault for it");
  check(set.carriers_json().find("\"sessions\":1,") != std::string::npos,
        "sessions: the unknown-sp view connection is a session, doomed ones are not");
  set.stop();
}

void test_split_stop() {
  const auto main = std::this_thread::get_id();
  for (int mode : {0, 1, 2, 3}) {
    Fake ws("ws"), wt("wt"), a("a"), b("b"), failed("failed");
    failed.fail_start = true;
    std::vector<int> order;
    std::vector<std::thread::id> threads;
    auto record = [&](Fake &f, int index) {
      f.on_stop = [&, index] { order.push_back(index); threads.push_back(std::this_thread::get_id()); };
    };
    record(ws, 0); record(wt, 1); record(a, 2); record(b, 255); record(failed, 3);
    CarrierSet set(2, {});
    std::string error;
    check(set.add(0, adopt(ws), &error) && set.add(1, adopt(wt), &error) &&
        set.add(2, adopt(a), &error) && set.add(255, adopt(b), &error) &&
        set.add(3, adopt(failed), &error) && set.start(&error), "split stop: start mixed slots");
    if (mode == 0) {
      set.stop();
      check(order == std::vector<int>({0, 1, 2, 255}), "stop retains original index order");
    } else if (mode == 1) {
      set.stop_consumers();
      check(order == std::vector<int>({2, 255}) && !ws.stopped && !wt.stopped,
          "split stop: only consumers on main");
      std::thread worker([&] { set.stop_builtin(); });
      worker.join();
      check(order == std::vector<int>({2, 255, 0, 1}) && threads[0] == main && threads[1] == main &&
          threads[2] != main && threads[3] != main, "split stop: built-ins alone on worker");
    } else if (mode == 2) {
      set.stop_consumers();
      set.stop();
      check(order == std::vector<int>({2, 255, 0, 1}), "split stop: blocking stop completes remaining");
    } else {
      set.stop_builtin();
      set.stop_consumers();
      check(order == std::vector<int>({0, 1, 2, 255}), "split stop: either half may run first");
    }
    const auto before = order;
    set.stop_consumers(); set.stop_builtin(); set.stop(); set.stop();
    check(order == before && !failed.stopped, "split stop: idempotent, failed slots untouched");
    check(ws.stopped && wt.stopped && a.stopped && b.stopped && set.started(0) &&
        set.take_events().empty(), "split stop: stopped carriers retain started history, no events");
  }
  CarrierSet empty(1, {});
  empty.stop_consumers(); empty.stop_builtin(); empty.stop();
  check(empty.take_events().empty(), "split stop: absent slots safe");
}

}  // namespace

int media_send(void *self, std::uint32_t local, std::uint8_t cls, std::uint32_t group,
    std::uint32_t flags, std::uint64_t deadline, grc_buf message) {
  check(cls == 3 && group == 1 && flags == 0 && deadline == 123, "ABI media metadata survives");
  return Fake::send_binary(self, local, message);
}
void test_audio_media_abi() {
  std::string error;
  for (std::size_t tail = 0; tail < sizeof(void *); ++tail) {
    Fake old("legacy"); old.vt.size = GRC_CARRIER_V1_MIN_SIZE + tail; old.vt.send_media = &media_send;
    auto carrier = AbiCarrier::adopt(&old.vt, &error);
    check(carrier && !carrier->media_threaded(), "ABI prefix accepted without reading partial optional pointer");
  }
  Fake modern("modern"); modern.vt.send_media = &media_send;
  CarrierSet set(1, CarrierServices());
  check(set.add(2, adopt(modern), &error) && set.start(&error), "media carrier starts");
  check(modern.connect(1), "media connection admitted");
  const auto conn = grc::live::carrier_conn(2, 1);
  check(set.media_threaded(conn), "ABI optional media present");
  check(set.send_media(conn, 3, 1, 0, 123, {1,2,3}), "ABI media send accepted");
  check(set.carrier(2)->media_threaded(), "ABI media tail retained");
  auto *abi = dynamic_cast<AbiCarrier *>(set.carrier(2));
  check(abi && abi->outstanding_buffers() == 0, "media buffer released once");
  set.stop();
}

void test_audio_offer(bool audio_supported, bool audio_only) {
  Fake wt("wt"), ext("ext");
  CarrierServices services;
  services.config["track_subprotocols"] = audio_only ? "render-stream-audio.1" : "render-stream-track.1,render-stream-audio.1";
  CarrierSet set(1, services, 1);
  std::string error;
  auto wt_carrier = adopt(wt);
  wt_carrier->set_wt_audio_supported(audio_supported);
  check(set.add(1, std::move(wt_carrier), &error) && set.add(2, adopt(ext), &error), "audio carrier setup");
  check(set.start(&error), "audio carriers start");
  const std::string expected = audio_supported ? services.config["track_subprotocols"] : audio_only ? "" : "render-stream-track.1";
  check(std::string(wt.host->config(wt.host->host, "track_subprotocols")) == expected,
        "wt offers granted audio only with audio carriage support; no extra track grant");
  check(std::string(ext.host->config(ext.host->host, "track_subprotocols")) == services.config["track_subprotocols"],
        "consumer carrier sees the granted audio subprotocol");
  set.stop();
}

int main() {
  test_audio_media_abi();
  for (bool supported : {false, true})
    for (bool only : {false, true}) test_audio_offer(supported, only);
  test_split_stop();
  test_routing_and_sabotage();
  test_admission_and_sabotage();
  test_unknown_index();
  test_event_order();
  test_conn_id_overflow();
  test_stop_and_ledger();
  test_resources_and_services();
  test_start_failure();
  test_carrier_list();
  test_ws_viewer_limit();
  test_ws_shares_admission();
  test_two_pools();
  test_admit_subprotocol();
  test_whole_body_viewers();
  test_admit_pool_mismatch();
  std::printf("rs_carrier_set_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
