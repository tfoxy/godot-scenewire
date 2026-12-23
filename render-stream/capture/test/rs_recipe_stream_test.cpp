// Decoded payloads held as recipes, in the stream around them: what the mirror publishes, when the hub
// sends to a carrier that fetches whole bodies, what the budget counts, and the jobs through a disarm.
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rs2_golden_states.h"
#include "rs_live.h"
#include "rs_mirror.h"
#include "rs_payload_recipe.h"
#include "rs_hints.h"
#include "rs_resource_store.h"
#include "rs_texture_source_fixture.h"
#include "rs_texture_worker.h"

namespace golden = grc::rs2::golden;
namespace {
void lazy() {
  set_recipe_policy(true, 0);
  set_decoded_demand(DecodedDemand::from_hello("block,decoded", "s3tc", "native"));
}
void eager() {
  set_recipe_policy(true, 0);
  set_decoded_demand(DecodedDemand::from_hello("decoded", "none", "native"));
}

DecodedPixels wrong_decode(const DecodedShape &s, const std::uint8_t *d, std::size_t n) {
  DecodedPixels p = fake_decode(s, d, n);
  const_cast<std::uint8_t *>(p.data)[7] ^= 1;
  return p;
}

struct Scene {
  Mirror mirror;
  std::uint64_t frame = 0;
  Scene() {
    mirror.reset();
    mirror.set_root(0x1000, 0x2000, {1, 0, 0, 1, 0, 0});
  }
  void draw(std::uint64_t item, std::uint64_t texture) {
    mirror.canvas_item_create(item, 0);
    mirror.set_parent(item, 0x2000, 0);
    mirror.add_texture_rect(item, {0, 0, 96, 64}, texture, false, {1, 1, 1, 1}, false, 0);
  }
  Captured snapshot() {
    ++frame;
    return mirror.snapshot(frame, frame);
  }
};
const rs2::TextureEntry *entry(const Captured &c, std::uint32_t id) {
  for (const auto &t : c.state.textures) {
    if (t.id == id) return &t;
  }
  return nullptr;
}

// Two textures with the same pixels name one body, which stays when either of them leaves.
void mirror_names_one_body() {
  for (const bool made_first : {true, false}) {
    Scene s;
    if (made_first) eager(); else lazy();
    Texture first(64, 64);
    if (made_first) lazy(); else eager();
    Texture second(64, 64);
    EXPECT(first.body == second.body && !unmade(first.body));
    s.mirror.texture_2d_create(1, first.copy, first.body, 1);
    s.mirror.texture_2d_create(2, second.copy, second.body, 1);
    s.draw(101, 1);
    s.draw(102, 2);
    EXPECT(s.snapshot().payloads.at(first.copy.hash) == first.body);
    s.mirror.free_rid(1, 2);
    EXPECT(s.snapshot().payloads.at(first.copy.hash) == first.body);
  }
}

// Nothing published, and nothing the mirror keeps of the texture, changes when its payload cannot be made.
void mirror_keeps_a_failed_texture() {
  lazy();
  Scene s;
  Texture t(64, 64);
  s.mirror.texture_2d_create(1, t.copy, t.body, 1);
  s.draw(101, 1);
  const Captured before = s.snapshot();
  const std::uint64_t epoch = s.mirror.epoch();
  set_block_decoder(&wrong_decode);
  for (int i = 0; i < 3; ++i) EXPECT(!materialized(t.body));
  set_block_decoder(&fake_decode);
  const Captured after = s.snapshot();
  EXPECT(s.mirror.epoch() == epoch && after.state.textures.size() == 1);
  const auto *e = entry(after, 1), *was = entry(before, 1);
  EXPECT(e->status == rs2::TextureStatus::Ok && e->version == was->version && e->format == was->format &&
         e->hash == t.copy.hash && e->variants.size() == was->variants.size());
  EXPECT(after.payloads.count(t.copy.hash) == 1 && after.payloads.count(t.copy.block_hash) == 1);
  PayloadPtr source;
  EXPECT(s.mirror.texture_source_body(1, kDxt5, &source) && source == t.copy.block_bytes);
}

// What the budget counts of a payload that an older publication had and of one finished before it is
// published, just above and just below the limit.
void budget() {
  const auto counted = [](const Captured &now, const Captured *before, const ServedResources &served) {
    std::uint64_t bytes = 0;
    rs2::publication_fits(now, before, nullptr, &served, ~std::uint64_t(0), bytes, nullptr);
    std::uint64_t again = 0;
    EXPECT(rs2::publication_fits(now, before, nullptr, &served, bytes, again, nullptr));
    EXPECT(!rs2::publication_fits(now, before, nullptr, &served, bytes - 1, again, nullptr));
    return bytes;
  };
  Scene s;
  eager();
  Texture old(96, 64);
  const std::uint64_t body = old.body->held_bytes();
  s.mirror.texture_2d_create(1, old.copy, old.body, 1);
  s.draw(101, 1);
  ServedResources served;
  const Captured first = s.snapshot();
  served.pin({&first.payloads}, 1, nullptr);
  served.retire(first.payloads, {}, 1, nullptr);
  lazy();
  Texture now(96, 64);
  s.mirror.texture_2d_create(2, now.copy, now.body, 2);
  s.draw(102, 2);
  s.mirror.free_rid(1, 2);
  const Captured second = s.snapshot();
  served.pin({&second.payloads}, 2, nullptr);
  served.retire(second.payloads, {&first.payloads}, 2, nullptr);
  EXPECT(counted(second, &first, served) == body + old.copy.block_bytes->held_bytes());
  Texture hinted(100, 64);
  EXPECT(materialized(hinted.body) != nullptr);
  s.mirror.texture_2d_create(3, hinted.copy, hinted.body, 3);
  s.draw(103, 3);
  const Captured third = s.snapshot();
  const std::uint64_t all = body + old.copy.block_bytes->held_bytes() + settled(hinted.body)->held_bytes() +
                            hinted.copy.block_bytes->held_bytes();
  EXPECT(counted(third, &second, served) == all);
  served.pin({&third.payloads}, 3, nullptr);
  served.retire(third.payloads, {}, 3, nullptr);
  EXPECT(counted(third, nullptr, served) == all && served.retained_bytes() == all);
}

class Transport : public rs2::LiveTransport {
 public:
  bool send_binary(std::uint32_t conn, std::vector<std::uint8_t> message) override {
    sent.emplace_back(conn, std::string(message.begin(), message.end()));
    return true;
  }
  bool send_text(std::uint32_t, std::string) override { return true; }
  void close(std::uint32_t, std::uint16_t, std::string) override { ++closed; }
  std::uint64_t queued_bytes(std::uint32_t) const override { return 0; }
  std::uint64_t max_queued_bytes(std::uint32_t) const override { return 0; }
  std::size_t to(std::uint32_t conn) const {
    std::size_t n = 0;
    for (const auto &s : sent) n += s.first == conn;
    return n;
  }
  bool names(std::uint32_t conn, const std::string &hash) const {
    for (const auto &s : sent) {
      if (s.first == conn && s.second.find(hash) != std::string::npos) return true;
    }
    return false;
  }
  std::vector<std::pair<std::uint32_t, std::string>> sent;
  int closed = 0;
};

struct Host {
  Transport transport;
  rs2::Hub hub;
  ServedResources served;
  Scene scene;
  static rs2::Session session() {
    rs2::Session out = golden::golden_session(rs2::Encoding::Full, std::string(), golden::kFullSessionId,
                                              rs2::Delivery::OutOfBand);
    out.version = rs2::ProtocolVersion::V24;
    out.viewport.presentation_size = out.viewport.logical_size;
    out.stream = rs2::StreamInfo();
    return out;
  }
  Host() : hub(&transport, rs2::LiveConfig(), session()) {
    hub.set_decoded_demand_observer([this](const DecodedDemand &d) { served.set_decoded_demand(d); });
    hub.set_whole_bodies_ready([this] { return served.whole_bodies_ready(); });
  }
  void join(std::uint32_t conn, const char *carrier) {
    rs2::LiveEvent e;
    e.kind = rs2::LiveEvent::Opened;
    e.subprotocol = rs2::kSubprotocolV24;
    e.conn = conn;
    e.t_ns = 1000;
    e.carrier = carrier;
    if (std::string(carrier) != "ws") served.whole_body_viewer(true);  // as the carrier set does
    hub.on_event(e, scene.frame);
    e = {};
    e.kind = rs2::LiveEvent::Text;
    e.conn = conn;
    e.t_ns = 2000;
    e.text = R"({"type":"hello","protocol":"render-stream/24","receiver":"t","receiver_kind":"native","credit_stage":"submitted","credit_window":1,"inbound_buffer_bytes":16777216,"token":null,"manifest_sha256":null,"presentation_backing_w":640,"presentation_backing_h":360,"presentation_css_w":640,"presentation_css_h":360,"dpr_milli":1000,"texture_encodings":"block,decoded","gpu_formats":"s3tc"})";
    hub.on_event(e, scene.frame);
  }
  void step() {
    const auto shared = std::make_shared<const Captured>(scene.snapshot());
    served.pin({&shared->payloads}, scene.frame, nullptr);
    hub.on_frame_shared(scene.frame, scene.frame * 16000000, shared, scene.frame, 0);
    hub.sync();
    served.retire(shared->payloads, {}, scene.frame, nullptr);
  }
};

// A carrier that fetches whole bodies is sent nothing until they are made; a `ws` viewer waits for none.
void hub_holds_whole_body_carriers() {
  std::vector<std::function<void()>> jobs;
  set_recipe_submit([&jobs](std::function<void()> work) { jobs.push_back(std::move(work)); return true; });
  const auto run = [&jobs] { for (auto &j : std::exchange(jobs, {})) j(); };
  lazy();
  Texture t(64, 64), hinted(68, 64);
  EXPECT(unmade(t.body) && unmade(hinted.body));
  Host host;
  host.scene.mirror.texture_2d_create(1, t.copy, t.body, 1);
  host.scene.draw(101, 1);
  host.join(1, "ws");
  host.step();
  EXPECT(host.transport.closed == 0 && host.transport.names(1, t.copy.hash) && jobs.empty());
  host.join(2, "webtransport");
  EXPECT(jobs.size() == 1);
  host.step();
  EXPECT(host.transport.to(2) == 0);
  set_block_decoder(&wrong_decode);
  run();
  set_block_decoder(&fake_decode);
  host.step();  // failed: it waits on, and the job runs again
  EXPECT(host.transport.to(2) == 0 && jobs.size() == 1);
  run();
  host.step();
  EXPECT(host.transport.names(2, t.copy.hash) && !host.transport.names(2, "payload-unavailable"));
  EXPECT(host.served.lookup_coded(t.copy.hash, grc::live::Coding::Zstd) != nullptr);
  // A hint whose recipe is older than the viewer, at callbacks without a snapshot.
  hints::Table table;
  hints::Source source;
  table.configure(1 << 20);
  source.hint.hash = hinted.copy.hash;
  source.hint.format = "RGBA8";
  source.hint.width = 68;
  source.hint.height = 64;
  source.hint.payload_bytes = hinted.copy.payload_bytes;
  source.body = hinted.body;
  EXPECT(table.add(source));
  table.walk({});
  host.hub.set_hints(&table, hints::Sabotage::None);
  host.served.set_hinted({{hinted.copy.hash, hinted.body}});
  const auto idle = [&host] {
    ++host.scene.frame;
    host.hub.on_frame(host.scene.frame, host.scene.frame * 16000000, nullptr, host.scene.frame, 0);
    host.hub.sync();
  };
  idle();
  idle();
  EXPECT(host.transport.names(1, hinted.copy.hash) && !host.transport.names(2, hinted.copy.hash));
  run();
  idle();
  idle();
  EXPECT(host.transport.names(2, hinted.copy.hash));
  EXPECT(host.served.lookup_coded(hinted.copy.hash, grc::live::Coding::Zstd) != nullptr);
  set_recipe_submit(nullptr);
}

std::mutex gate_mutex;
std::condition_variable gate_moved;
bool gate_open = true;
std::atomic<int> gate_entered{0}, gate_left{0};
DecodedPixels gated_decode(const DecodedShape &s, const std::uint8_t *d, std::size_t n) {
  std::unique_lock<std::mutex> lock(gate_mutex);
  ++gate_entered;
  gate_moved.notify_all();
  gate_moved.wait(lock, [] { return gate_open; });
  lock.unlock();
  auto out = fake_decode(s, d, n);
  ++gate_left;
  return out;
}

// The texture workers take the jobs. From a disarm on, only the one that runs already ends with a body.
void jobs_through_a_disarm() {
  lazy();
  set_recipe_submit([](std::function<void()> work) { return texture_worker_pool().submit_front(std::move(work), false); });
  Texture a(64, 64), b(68, 64), c(72, 64), d(76, 64);
  EXPECT(texture_worker_pool().start(1, 0));
  const auto job = materialize(a.body);
  texture_worker_pool().drain();
  EXPECT(job && job->state() == BodyStream::State::Done && texture_worker_pool().stats().completed == 1);
  set_block_decoder(&gated_decode);
  gate_open = false;
  const auto running = materialize(b.body);
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    EXPECT(gate_moved.wait_for(lock, std::chrono::seconds(20), [] { return gate_entered == 1; }));
  }
  const auto queued = materialize(c.body);
  EXPECT(running && queued);
  ServedResources served;
  PayloadMap map;
  map.set(d.copy.hash, d.body);
  served.pin({&map}, 1, nullptr);
  set_recipe_submit({});
  const auto got = served.lookup_body(d.copy.hash, grc::live::Coding::Zstd);
  EXPECT(got.unavailable && !got.pending && !got.bytes);
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    gate_open = true;
  }
  gate_moved.notify_all();
  texture_worker_pool().stop();
  EXPECT(gate_entered == 1 && gate_left == 1);
  EXPECT(running->state() == BodyStream::State::Done && !unmade(b.body));
  EXPECT(queued->state() == BodyStream::State::Failed && unmade(c.body) && materialize(c.body) == nullptr);
  set_block_decoder(&fake_decode);
}
}  // namespace

int main() {
  set_rest_config({RestCoding::Zstd, false, RestCoding::Gzip});
  set_block_decoder(&fake_decode);
  mirror_names_one_body();
  mirror_keeps_a_failed_texture();
  budget();
  hub_holds_whole_body_carriers();
  jobs_through_a_disarm();
  std::printf("%d passed, %d failed\n", passed.load(), failed.load());
  return failed != 0;
}
