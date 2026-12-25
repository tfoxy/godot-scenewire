// Decoded payloads held as recipes (rs_payload_recipe.h): what they are made into, who shares the
// job, how requests wait, and what is weighed.
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "rs_audio_assets.h"
#include "rs_hints.h"
#include "rs_live.h"
#include "rs_payload_recipe.h"
#include "rs_resource_store.h"
#include "rs_texture_source_fixture.h"
#include "rs_ws.h"
#ifdef __linux__
#include <pthread.h>
#endif
#ifndef _WIN32
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#ifdef __linux__
// The link sends every unlock here (CMakeLists.txt), so a test can act in the gap after one of them.
namespace {
thread_local void (*after_unlock)() = nullptr;  // called once
}
extern "C" int __real_pthread_mutex_unlock(pthread_mutex_t *mutex);
extern "C" int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex);
extern "C" int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex) {
  const int result = __real_pthread_mutex_unlock(mutex);
  if (void (*const act)() = after_unlock) {
    after_unlock = nullptr;
    act();
  }
  return result;
}
#endif

namespace live = grc::live;
namespace {
std::mutex queue_mutex;
std::deque<std::function<void()>> queue;
bool refuse = false;
bool submit(std::function<void()> work) {
  std::lock_guard<std::mutex> lock(queue_mutex);
  if (refuse) return false;
  queue.push_back(std::move(work));
  return true;
}
std::size_t run_queue() {
  std::deque<std::function<void()>> work;
  {
    std::lock_guard<std::mutex> lock(queue_mutex);
    work.swap(queue);
  }
  for (auto &w : work) w();
  return work.size();
}

DecodedDemand block_viewer() { return DecodedDemand::from_hello("block,decoded", "s3tc,bptc", "native"); }
DecodedDemand decoded_viewer() { return DecodedDemand::from_hello("decoded", "none", "native"); }
void lazy() {
  set_recipe_submit(&submit);
  set_recipe_policy(true, 0);
  set_decoded_demand(block_viewer());
}
void eager() { set_decoded_demand(decoded_viewer()); }

void demand() {
  const auto needs = [](const DecodedDemand &d, const char *family, int w, int h) { return d.needs(DecodedDemand::describe(family, w, h)); };
  EXPECT(!needs(block_viewer(), "bptc", 64, 64) && !needs(block_viewer(), "s3tc", 63, 64));
  EXPECT(needs(block_viewer(), "etc2", 64, 64) && needs(block_viewer(), "", 64, 64));
  const DecodedDemand web = DecodedDemand::from_hello("block,uastc,decoded", "s3tc,etc2", "web");
  EXPECT(!needs(web, "s3tc", 4096, 4096) && needs(web, "s3tc", 4100, 4096) && needs(web, "s3tc", 62, 64));
  EXPECT(!needs(web, "etc2", 62, 64));  // the alignment rule is for BC formats
  EXPECT(needs(DecodedDemand::from_hello("uastc,block", "s3tc", "native"), "s3tc", 64, 64));
  EXPECT(needs(DecodedDemand::from_hello("", "", "native"), "s3tc", 64, 64));
  // A receiver takes no block over the limit it states, whatever its kind.
  for (const char *kind : {"web", "native"}) {
    const DecodedDemand small = DecodedDemand::from_hello("block,astc,astcmax2048,decoded", "bptc,astc", kind);
    EXPECT(!needs(small, "bptc", 2048, 2048) && needs(small, "bptc", 2052, 64) && needs(small, "bptc", 4096, 4096));
    const DecodedDemand large = DecodedDemand::from_hello("block,astc,astcmax16384,decoded", "bptc,astc", kind);
    EXPECT(!needs(large, "bptc", 8192, 8192) && needs(large, "bptc", 16388, 64));
    DecodedDemand both = large;
    both.unite(small);
    EXPECT(needs(both, "bptc", 4096, 4096) && both.covers(small) && both.covers(large) && !large.covers(small));
  }
  lazy();
  set_decoded_demand(DecodedDemand::from_hello("block,astc,astcmax64,decoded", "s3tc,astc", "web"));
  EXPECT(Texture(64, 64).body->recipe != nullptr && Texture(128, 64).body->recipe == nullptr);
}

DecodedPixels wrong_decode(const DecodedShape &s, const std::uint8_t *d, std::size_t n) {
  DecodedPixels p = fake_decode(s, d, n);
  const_cast<std::uint8_t *>(p.data)[7] ^= 1;
  return p;
}
DecodedPixels no_decode(const DecodedShape &, const std::uint8_t *, std::size_t) { return {}; }
void drop_queue() {
  std::deque<std::function<void()>> dropped;
  std::lock_guard<std::mutex> lock(queue_mutex);
  dropped.swap(queue);
}

void eligibility() {
  lazy();
  EXPECT(Texture(64, 64).body->recipe != nullptr);
  EXPECT(Texture(64, 64, kAstc).body->recipe == nullptr);
  EXPECT(Texture(64, 64, kDxt5, false).body->recipe == nullptr);  // not on a worker
  count_whole_body_viewer(1);
  EXPECT(Texture(64, 64).body->recipe == nullptr);
  count_whole_body_viewer(-1);
  set_decoded_demand({});
  EXPECT(Texture(64, 64).body->recipe == nullptr);  // no receiver: nothing is known
  eager();
  EXPECT(Texture(64, 64).body->recipe == nullptr);
  set_recipe_policy(true, 1 << 20);
  set_decoded_demand(block_viewer());
  EXPECT(Texture(64, 64).body->recipe == nullptr);  // carried inline
  // A payload from the texture cache says nothing about this engine's decoders.
  lazy();
  Texture cached(68, 64);
  EXPECT(recipe_wanted(cached.copy));
  cached.copy.decoder_unproven = true;
  EXPECT(!recipe_wanted(cached.copy) && make_recipe(&cached.copy, nullptr) == nullptr);
  set_recipe_policy(false);
}

void same_payload() {
  set_recipe_policy(false);
  const Texture made(253, 509);  // a body of its own
  lazy();
  const Texture held(253, 509);
  EXPECT(held.body->recipe && held.copy.hash == made.copy.hash);
  EXPECT(held.body->size() == 0 && held.body->capacity() == 0 && held.body->held_bytes() == 0);
  EXPECT(held.body->identity_size() == made.body->identity_size());
  EXPECT(settled(held.body) == held.body);
  // Everyone shares one job.
  decodes = 0;
  const auto a = materialize(held.body), b = materialize(held.body);
  EXPECT(a && a == b && run_queue() == 1 && decodes == 1);
  EXPECT(a->state() == BodyStream::State::Done && materialize(held.body) == nullptr);
  const PayloadPtr body = settled(held.body);
  EXPECT(body->rest == made.body->rest && *body == *made.body);
  EXPECT(sibling_held_bytes(held.body) == body->held_bytes());
  // The same texture again is the same body, over the same block body.
  const Texture again(253, 509);
  EXPECT(again.body == held.body && again.copy.block_bytes == held.copy.block_bytes);
}

// A job that is dropped, refused or fails leaves the recipe as it was, and the next one gives the payload.
void temporary_failures() {
  lazy();
  Texture t(64, 64);
  const PayloadPtr block = t.copy.block_bytes;
  const auto job = materialize(t.body);
  drop_queue();
  EXPECT(job->state() == BodyStream::State::Failed && unmade(t.body));
  refuse = true;
  EXPECT(materialize(t.body) == nullptr && unmade(t.body));
  refuse = false;
  const auto before = recipe_stats();
  for (const BlockDecoder decoder : {&no_decode, &wrong_decode}) {
    set_block_decoder(decoder);
    for (int i = 0; i < 3; ++i) {
      const auto failing = materialize(t.body);
      EXPECT(failing && run_queue() == 1 && failing->state() == BodyStream::State::Failed);
      EXPECT(unmade(t.body) && materialized(t.body) == nullptr && recipe_block(t.body) == block);
    }
  }
  set_block_decoder(&fake_decode);
  EXPECT(recipe_stats().failed == before.failed + 12 && recipe_stats().made == before.made);
  EXPECT(Texture(64, 64).body == t.body);
  EXPECT(materialize(t.body) && run_queue() == 1 && !unmade(t.body) && recipe_block(t.body) == nullptr);
  // With no submit set, a job that waits ends without a decode and no other starts.
  Texture late(68, 64);
  const auto waiting = materialize(late.body);
  decodes = 0;
  set_recipe_submit({});
  run_queue();
  EXPECT(waiting->state() == BodyStream::State::Failed && materialize(late.body) == nullptr && decodes == 0);
}

// A queued job dropped just as a worker comes for the body: the worker makes it, for nothing has failed.
void dropped_under_a_worker() {
#if defined(__linux__) && defined(__GLIBCXX__)  // libc++ may unlock inside its shared library
  for (const bool asked : {false, true}) {
    lazy();
    Texture t(asked ? 92 : 96, 64);
    const auto job = materialize(t.body, asked);
    decodes = 0;
    after_unlock = &drop_queue;
    const PayloadPtr made = materialized(t.body);
    EXPECT(after_unlock == nullptr && run_queue() == 0);  // it was dropped
    EXPECT(made != nullptr && made == settled(t.body) && decodes == 1);
    EXPECT(job->state() == BodyStream::State::Done);
  }
#endif
}

// One live body per decoded hash, whoever comes first.
void one_body() {
  eager();
  auto made = std::make_unique<Texture>(80, 64);
  EXPECT(Texture(80, 64).body == made->body);
  lazy();
  auto held = std::make_unique<Texture>(80, 64);
  EXPECT(held->body == made->body && !held->body->recipe);
  made.reset();
  held.reset();
  EXPECT(Texture(80, 64).body->recipe != nullptr);  // no longer held anywhere
  // A copy that brings the bytes gives them to the recipe, and whoever waits has them.
  Texture recipe(84, 64);
  const std::weak_ptr<const PayloadBytes> block = recipe.copy.block_bytes;
  const auto job = materialize(recipe.body);
  eager();
  const Texture bytes(84, 64);
  EXPECT(bytes.body == recipe.body && !unmade(recipe.body) && job->state() == BodyStream::State::Done);
  recipe.copy.block_bytes.reset();
  EXPECT(block.expired());  // the finished recipe does not keep it
  decodes = 0;
  run_queue();
  EXPECT(decodes == 0);
  // The same pixels from other blocks: no recipe over two sources.
  lazy();
  Texture one(88, 64);
  PayloadCopy other = one.copy;
  other.block_hash = std::string(64, 'b');
  const auto same = identity_of(one.copy.block_bytes, InflateSite::Get);
  other.block_bytes = std::make_shared<PayloadBytes>(same->begin(), same->end());
  const PayloadPtr own = other.block_bytes;
  EXPECT(make_recipe(&other, nullptr) == nullptr);
  EXPECT(materialized(one.body) && make_recipe(&other, nullptr) == one.body && other.block_bytes == own);
}

PayloadMap map_of(const Texture &t, const PayloadPtr &body) {
  PayloadMap map;
  map.set(t.copy.hash, body);
  if (t.copy.block_bytes) map.set(t.copy.block_hash, t.copy.block_bytes);
  return map;
}

void serving() {
  lazy();
  Texture t(256, 256);
  ServedResources served;
  std::vector<ServeEvent> events;
  const PayloadMap map = map_of(t, t.body);
  served.pin({&map}, 1, &events);
  served.retire(map, {}, 1, &events);
  EXPECT(served.retained_bytes() == t.copy.block_bytes->held_bytes() && served.materialized_bytes() == 0);
  EXPECT(served.contains(t.copy.hash));
  auto got = served.lookup_body(t.copy.hash, live::Coding::Zstd);
  EXPECT(got.pending && !got.bytes && got.identity_bytes == t.body->identity_size());
  run_queue();
  got = served.lookup_body(t.copy.hash, live::Coding::Zstd);
  EXPECT(!got.pending && got.bytes && got.coding == live::Coding::Zstd);
  EXPECT(served.materialized_bytes() == settled(t.body)->held_bytes());
  // Another texture brings the payload, and the block texture leaves first.
  eager();
  Texture plain(256, 256);
  EXPECT(plain.body == t.body);
  PayloadMap both = map_of(plain, plain.body);
  served.pin({&both}, 2, &events);
  both.erase(t.copy.block_hash);
  served.retire(both, {}, 3, &events);
  EXPECT(served.retained_bytes() == settled(t.body)->held_bytes());
}

// An older snapshot holds the payload a decoded viewer needed; a newer texture of the same blocks comes
// when only block viewers are left, and then a viewer that fetches whole bodies.
void older_payload() {
  eager();
  auto old = std::make_unique<Texture>(260, 256);
  const std::string hash = old->copy.hash;
  ServedResources served;
  const PayloadMap base = map_of(*old, old->body);
  served.pin({&base}, 1, nullptr);
  served.retire(base, {}, 1, nullptr);
  lazy();
  const Texture now(260, 256);
  const PayloadMap current = map_of(now, now.body);
  served.pin({&current}, 2, nullptr);
  served.retire(current, {&base}, 2, nullptr);
  served.whole_body_viewer(true);
  EXPECT(served.whole_bodies_ready());
  old.reset();
  served.retire(current, {}, 3, nullptr);
  EXPECT(served.lookup_coded(hash, live::Coding::Zstd) != nullptr);
  served.whole_body_viewer(false);
}

void joining() {
  lazy();
  Texture shown(128, 128), hinted(132, 128), later(136, 128);
  ServedResources served;
  const PayloadMap map = map_of(shown, shown.body);
  served.pin({&map}, 1, nullptr);
  served.set_hinted({{hinted.copy.hash, hinted.body}});
  EXPECT(run_queue() == 0);
  served.set_decoded_demand(decoded_viewer());
  EXPECT(run_queue() == 2 && settled(shown.body) != shown.body && settled(hinted.body) != hinted.body);
  const PayloadMap next = map_of(later, later.body);  // a recipe made just before the viewer came
  served.pin({&next}, 2, nullptr);
  EXPECT(run_queue() == 1 && settled(later.body) != later.body);
  // A carrier that fetches whole bodies is told of nothing until all are made.
  served.set_decoded_demand(block_viewer());
  Texture whole(140, 128);
  const PayloadMap last = map_of(whole, whole.body);
  served.pin({&last}, 3, nullptr);
  EXPECT(served.whole_bodies_ready());
  Texture warm(142, 128), slipped(146, 128);
  served.set_hinted({{warm.copy.hash, warm.body}});
  served.whole_body_viewer(true);
  EXPECT(!served.whole_bodies_ready() && served.awaited() == 2);
  drop_queue();
  EXPECT(!served.whole_bodies_ready());  // dropped: started again
  set_block_decoder(&no_decode);
  EXPECT(run_queue() == 2 && !served.whole_bodies_ready());  // failed: again
  set_block_decoder(&fake_decode);
  EXPECT(run_queue() == 2 && served.whole_bodies_ready());
  EXPECT(served.lookup_coded(whole.copy.hash, live::Coding::Zstd) && served.lookup_coded(warm.copy.hash, live::Coding::Zstd));
  // One held back by a worker since before the viewer came.
  served.set_hinted({{slipped.copy.hash, slipped.body}});
  EXPECT(!served.whole_bodies_ready());
  served.set_hinted({});  // nobody can be told of it any more
  EXPECT(served.whole_bodies_ready() && served.awaited() == 0);
  run_queue();
  served.whole_body_viewer(false);
}

// The jobs of a viewer that fetches whole bodies end with it, except one that a request waits for.
void joined_and_gone() {
  lazy();
  Texture shown(160, 128), asked(164, 128);
  ServedResources served;
  PayloadMap map = map_of(shown, shown.body);
  map.set(asked.copy.hash, asked.body);
  served.pin({&map}, 1, nullptr);
  served.whole_body_viewer(true);
  const auto got = served.lookup_body(asked.copy.hash, live::Coding::Zstd);
  served.whole_body_viewer(false);
  decodes = 0;
  EXPECT(got.pending && run_queue() == 2 && decodes == 1);
  EXPECT(unmade(shown.body) && !unmade(asked.body) && got.resume().bytes != nullptr);
  // A worker that waits for a dropped job makes the body itself.
  Texture previewed(172, 128);
  materialize(previewed.body, false);
  EXPECT(materialized(previewed.body) != nullptr && run_queue() == 1);
  // Dropped, not failed: the next viewer gets it.
  served.whole_body_viewer(true);
  EXPECT(!served.whole_bodies_ready() && run_queue() == 1 && served.whole_bodies_ready());
  served.whole_body_viewer(false);
}

// A made recipe gets its second coding ahead of a request only for a viewer that fetches whole bodies.
void second_coding() {
  lazy();
  Texture early(176, 128), late(180, 128);
  ServedResources served;
  served.set_sibling_submit([](std::function<void()> work) { work(); return true; });
  served.set_decoded_demand(decoded_viewer());
  served.set_hinted({{early.copy.hash, early.body}});
  EXPECT(run_queue() == 1 && !unmade(early.body));
  PayloadMap map = map_of(early, early.body);
  served.pin({&map}, 1, nullptr);
  EXPECT(settled(early.body)->sibling == nullptr);
  served.set_decoded_demand(block_viewer());
  map.set(late.copy.hash, late.body);
  served.pin({&map}, 2, nullptr);
  served.whole_body_viewer(true);
  EXPECT(settled(early.body)->sibling != nullptr && !served.whole_bodies_ready());
  EXPECT(run_queue() == 1 && served.whole_bodies_ready() && settled(late.body)->sibling != nullptr);
  served.whole_body_viewer(false);
}

// A finished body is weighed as it is finished, and no longer once its recipe is retired.
void accounting() {
  lazy();
  Texture a(144, 128), b(148, 128);
  auto served = std::make_unique<ServedResources>();
  ServedResources other;  // each holder has its own sum
  PayloadMap both = map_of(a, a.body);
  both.set(b.copy.hash, b.body);
  both.set(b.copy.block_hash, b.copy.block_bytes);
  const PayloadMap only_b = map_of(b, b.body);
  served->pin({&both}, 1, nullptr);
  served->retire(both, {}, 1, nullptr);
  other.pin({&only_b}, 1, nullptr);
  const std::uint64_t blocks = a.copy.block_bytes->held_bytes() + b.copy.block_bytes->held_bytes();
  EXPECT(served->retained_bytes() == blocks && served->totals().retained_bytes_max == blocks);
  EXPECT(materialized(a.body) && materialized(b.body));
  const std::uint64_t made_a = settled(a.body)->held_bytes(), made_b = settled(b.body)->held_bytes();
  EXPECT(served->materialized_bytes() == made_a + made_b && other.materialized_bytes() == made_b);
  EXPECT(served->retained_bytes() == blocks + made_a + made_b);
  EXPECT(served->totals().retained_bytes_max == blocks + made_a + made_b);  // no pin or retirement since
  served->retire(only_b, {}, 2, nullptr);
  EXPECT(served->materialized_bytes() == made_b);
  EXPECT(served->retained_bytes() == b.copy.block_bytes->held_bytes() + made_b);
  EXPECT(served->totals().retained_bytes_max == blocks + made_a + made_b);
  served->pin({&both}, 3, nullptr);  // back, finished already
  EXPECT(served->materialized_bytes() == made_a + made_b);
  served.reset();
  EXPECT(other.materialized_bytes() == made_b);
  // The maximum is taken as the body is installed, whatever the holder does next.
  Texture c(150, 128);
  const auto holder = std::make_shared<HeldBytes>();
  hold_bytes(c.body, holder);
  EXPECT(materialized(c.body) != nullptr);
  release_bytes(c.body, holder);
  EXPECT(holder->total == 0 && holder->made == 0 && holder->max == settled(c.body)->held_bytes());
}

// A frame that reads the sum while a job finishes must not keep a wrong one.
void accounting_race() {
  lazy();
  int wrong = 0;
  for (int round = 0; round < 1500; ++round) {
    Texture t(16, 16);
    ServedResources served;
    const PayloadMap map = map_of(t, t.body);
    served.pin({&map}, 1, nullptr);
    std::atomic<bool> done{false};
    std::thread frame([&] { while (!done) served.materialized_bytes(); });
    materialized(t.body);
    done = true;
    frame.join();
    wrong += served.materialized_bytes() != settled(t.body)->held_bytes();
  }
  EXPECT(wrong == 0);
}

// Only the job makes a payload: what the I/O and main threads call starts it and returns.
void never_on_the_caller() {
  lazy();
  Texture t(152, 128);
  ServedResources served;
  grc::audio::AudioResources audio(served);
  const PayloadMap map = map_of(t, t.body);
  served.pin({&map}, 1, nullptr);
  for (live::ResourceSource *source : {static_cast<live::ResourceSource *>(&served), static_cast<live::ResourceSource *>(&audio)}) {
    decodes = 0;
    EXPECT(source->contains(t.copy.hash) && !source->contains(std::string(64, 'a')));
    EXPECT(decodes == 0 && settled(t.body) == t.body);
    live::ResourceBody out;
    EXPECT(!source->lookup(t.copy.hash) && !source->lookup_coded(t.copy.hash, live::Coding::Zstd));
    EXPECT(!source->lookup_coded_body(t.copy.hash, live::Coding::Zstd, &out));
    EXPECT(source->lookup_body(t.copy.hash, live::Coding::Zstd).pending);
    EXPECT(identity_of(t.body, InflateSite::Get) == nullptr && decodes == 0);
  }
  EXPECT(run_queue() == 1 && served.lookup(t.copy.hash) && audio.lookup(t.copy.hash));
}

// The last whole-body viewer leaves before the jobs end.
void leaving() {
  lazy();
  std::weak_ptr<const PayloadBytes> body, block;
  ServedResources served;
  {
    Texture t(168, 128);
    body = t.body;
    block = t.copy.block_bytes;
    const PayloadMap map = map_of(t, t.body);
    served.pin({&map}, 1, nullptr);
    served.whole_body_viewer(true);
    served.whole_body_viewer(true);
    served.whole_body_viewer(false);
    EXPECT(served.awaited() == 1);  // another one is left
    served.whole_body_viewer(false);
    EXPECT(served.awaited() == 0);
  }
  served.retire(PayloadMap(), {}, 2, nullptr);
  run_queue();
  EXPECT(body.expired() && block.expired());
}

void hint_budget() {
  for (const bool recipe : {true, false}) {
    if (recipe) lazy(); else eager();
    Texture t(200, 128);
    EXPECT((t.body->recipe != nullptr) == recipe);
    const std::uint64_t held = t.body->held_bytes() + t.copy.block_bytes->held_bytes();
    for (const bool listed : {true, false}) {
      if (!listed && !recipe) continue;
      for (const std::uint64_t budget : {held, held - 1}) {
        hints::Table table;
        table.configure(budget);
        hints::Source source;
        source.hint.hash = t.copy.hash;
        source.body = t.body;
        if (listed) source.variant_bodies.emplace_back(t.copy.block_hash, t.copy.block_bytes);
        EXPECT(table.add(source));
        table.walk({});
        EXPECT(table.live().front()->admitted == (budget == held));
      }
    }
  }
}

#ifndef _WIN32
std::string get(int fd, const std::string &path, const char *accept, const std::string &more = "") {
  const std::string head = "GET " + path + " HTTP/1.1\r\nHost: x\r\nAccept-Encoding: " + accept + "\r\n" + more + "\r\n";
  EXPECT(::send(fd, head.data(), head.size(), 0) == ssize_t(head.size()));
  std::string in;
  std::size_t want = std::string::npos;
  char buffer[65536];
  while (in.size() < want) {
    const ssize_t n = ::recv(fd, buffer, sizeof buffer, 0);
    if (n <= 0) break;
    in.append(buffer, std::size_t(n));
    const auto end = in.find("\r\n\r\n"), length = in.find("Content-Length: ");
    if (end != std::string::npos && want == std::string::npos && length != std::string::npos)
      want = end + 4 + std::stoul(in.substr(length + 16));
  }
  return in;
}
int dial(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  EXPECT(::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0);
  return fd;
}

// The same answers, byte for byte, from a payload made in the texture copy and one made for the
// request, with every request waiting on the same job.
void http() {
  set_recipe_policy(false);
  Texture made(512, 300);
  lazy();
  Texture held(512, 300);
  EXPECT(held.body->recipe != nullptr);
  std::string answers[2][2];
  for (int recipe = 0; recipe < 2; ++recipe) {
    ServedResources served;
    const PayloadMap map = recipe ? map_of(held, held.body) : map_of(made, made.body);
    served.pin({&map}, 1, nullptr);
    live::ServerConfig config;
    config.resource_prefix = "/r/";
    config.codings = {live::Coding::Zstd, live::Coding::Gzip};
    live::Server server;
    std::string error;
    EXPECT(server.start(config, &served, &error));
    decodes = 0;
    std::vector<std::thread> clients;
    std::string got[6];
    for (int i = 0; i < 6; ++i) {
      clients.emplace_back([&, i] {
        const int fd = dial(server.port());
        got[i] = get(fd, "/r/" + held.copy.hash, i % 2 ? "zstd" : "identity");
        // The connection stays usable after a wait.
        EXPECT(get(fd, "/r/" + held.copy.block_hash, "zstd").rfind("HTTP/1.1 200", 0) == 0);
        ::close(fd);
      });
    }
    if (recipe) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
      while (run_queue() == 0 && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    }
    for (auto &c : clients) c.join();
    for (int i = 0; i < 6; ++i) EXPECT(got[i] == got[i % 2] && got[i].rfind("HTTP/1.1 200", 0) == 0);
    EXPECT(decodes == (recipe ? 1u : 0u));
    answers[recipe][0] = got[0];
    answers[recipe][1] = got[1];
    server.stop(1000);
  }
  EXPECT(answers[0][0] == answers[1][0] && answers[0][1] == answers[1][1]);
  EXPECT(answers[1][0].find("Content-Length: " + std::to_string(held.body->identity_size())) != std::string::npos);
}

bool wait_queued() {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  for (;;) {
    { std::lock_guard<std::mutex> lock(queue_mutex); if (!queue.empty()) return true; }
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::yield();
  }
}

// What a request that waits is answered with when the hash is retired, or its hint withdrawn, before
// the job ends, and when the job fails. With the audio route in front, as a session with audio has it.
void http_waiting() {
  lazy();
  live::ServerConfig config;
  config.resource_prefix = "/r/";
  config.codings = {live::Coding::Zstd, live::Coding::Gzip};
  for (const bool hinted : {false, true}) {
    for (const bool fails : {false, true}) {
      Texture t(256 + (hinted ? 4 : 0) + (fails ? 8 : 0), 300);
      ServedResources served;
      grc::audio::AudioResources audio(served);
      const PayloadMap map = map_of(t, t.body);
      if (hinted) served.set_hinted({{t.copy.hash, t.body}});
      else served.pin({&map}, 1, nullptr);
      live::Server server;
      std::string error, got;
      EXPECT(server.start(config, &audio, &error));
      decodes = 0;
      // A revalidation needs no body.
      const int first = dial(server.port());
      EXPECT(get(first, "/r/" + t.copy.hash, "zstd", "If-None-Match: \"" + t.copy.hash + "\"\r\n").rfind("HTTP/1.1 304", 0) == 0);
      { std::lock_guard<std::mutex> lock(queue_mutex); EXPECT(queue.empty() && decodes == 0); }
      std::thread client([&] { got = get(first, "/r/" + t.copy.hash, "zstd"); });
      EXPECT(wait_queued() && decodes == 0);
      if (!fails) {
        served.set_hinted({});
        served.retire(PayloadMap(), {}, 2, nullptr);
        EXPECT(!served.contains(t.copy.hash));
      }
      if (fails) set_block_decoder(&wrong_decode);
      run_queue();
      client.join();
      set_block_decoder(&fake_decode);
      EXPECT(got.rfind(fails ? "HTTP/1.1 503" : "HTTP/1.1 200", 0) == 0);
      if (!fails) {
        const PayloadPtr made = settled(t.body);
        EXPECT(made != t.body && got.size() > made->size() &&
               std::memcmp(got.data() + got.size() - made->size(), made->data(), made->size()) == 0);
      } else {
        EXPECT(served.contains(t.copy.hash) && unmade(t.body));
        std::thread again([&] { got = get(first, "/r/" + t.copy.hash, "zstd"); });
        EXPECT(wait_queued());
        run_queue();
        again.join();
        EXPECT(got.rfind("HTTP/1.1 200", 0) == 0);
        // Once no job can run, an answer at once.
        Texture late(280, 300);
        served.set_hinted({{late.copy.hash, late.body}});
        set_recipe_submit({});
        decodes = 0;
        EXPECT(get(first, "/r/" + late.copy.hash, "zstd").rfind("HTTP/1.1 503", 0) == 0 && decodes == 0);
        lazy();
      }
      ::close(first);
      server.stop(1000);
    }
  }
}
#endif

// Requests, waiters, drops and joins against each other. Run under ThreadSanitizer too.
void stress() {
  for (int round = 0; round < 60; ++round) {
    lazy();
    auto t = std::make_unique<Texture>(64 + 4 * std::uint32_t(round % 5), 64);
    ServedResources served;
    const PayloadMap map = map_of(*t, t->body);
    served.pin({&map}, 1, nullptr);
    std::atomic<bool> stop{false};
    std::atomic<int> missing{0};
    std::thread worker([&] {
      while (!stop) {
        if (round % 3 == 0) { std::lock_guard<std::mutex> lock(queue_mutex); if (!queue.empty() && !(round & 8)) queue.pop_back(); }
        run_queue();
        std::this_thread::yield();
      }
      run_queue();
    });
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
      readers.emplace_back([&, i] {
        if (i == 3) { if (!materialized(t->body)) ++missing; return; }
        for (;;) {
          const auto got = served.lookup_body(t->copy.hash, i ? live::Coding::Zstd : live::Coding::Identity);
          if (got.bytes) return;
          if (!got.pending) { ++missing; return; }  // a 404 for a body that will exist
          while (got.pending->state() == BodyStream::State::Open) std::this_thread::yield();
        }
      });
    }
    std::thread viewer([&] {
      served.set_decoded_demand(decoded_viewer());
      served.materialized_bytes();
      served.whole_body_viewer(true);
      while (!served.whole_bodies_ready()) std::this_thread::yield();
      served.whole_body_viewer(false);
    });
    if (round % 4 == 0) {  // another texture brings the bytes
      auto bytes = std::make_shared<PayloadBytes>();
      payload_header(payload_meta("RGBA8", std::uint32_t(t->copy.width), 64, false, std::int64_t(t->pixels.size())), t->pixels.size(), bytes.get());
      bytes->insert(bytes->end(), t->pixels.begin(), t->pixels.end());
      EXPECT(share_body(t->copy.hash, bytes) == t->body);
    }
    for (auto &r : readers) r.join();
    viewer.join();
    stop = true;
    worker.join();
    EXPECT(missing == 0);
    EXPECT(served.materialized_bytes() == settled(t->body)->held_bytes());
  }
}
}  // namespace

int main() {
  set_rest_config({RestCoding::Zstd, false, RestCoding::Gzip});
  set_block_decoder(&fake_decode);
  set_recipe_policy(true, 0);
  demand();
  eligibility();
  same_payload();
  temporary_failures();
  dropped_under_a_worker();
  one_body();
  serving();
  older_payload();
  joining();
  joined_and_gone();
  second_coding();
  accounting();
  accounting_race();
  never_on_the_caller();
  leaving();
  hint_budget();
#ifndef _WIN32
  http();
  http_waiting();
#endif
  stress();
  std::printf("%d passed, %d failed\n", passed.load(), failed.load());
  return failed != 0;
}
