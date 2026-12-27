#include "rs_audio_hub.h"
#include "rs_json_lite.h"
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <algorithm>
#include <map>
#include <set>
#include <string_view>
namespace a = grc::audio;
namespace j = grc::rs::json_lite;
thread_local bool count_allocations = false;
std::atomic<unsigned> allocations{0};
[[gnu::noinline]] void *operator new(std::size_t size) {
  if (count_allocations) allocations.fetch_add(1, std::memory_order_relaxed);
  if (void *p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}
void *operator new[](std::size_t size) { return ::operator new(size); }
[[gnu::noinline]] void operator delete(void *p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void *p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void *p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
unsigned checks = 0, failures = 0;
void check(bool ok, const char *name) {
  ++checks; if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", name); }
}
struct Fake : grc::rs2::LiveTransport, a::MediaTransport {
  struct Text { std::uint32_t conn; std::string text; std::thread::id thread; };
  std::mutex mu;
  std::vector<Text> texts;
  bool threaded = false;
  std::uint64_t queued = 0;
  bool send_binary(std::uint32_t, a::Bytes) override { return true; }
  bool send_text(std::uint32_t conn, std::string text) override {
    std::lock_guard lock(mu); texts.push_back({conn, std::move(text), std::this_thread::get_id()}); return true;
  }
  void close(std::uint32_t, std::uint16_t, std::string) override {}
  std::uint64_t queued_bytes(std::uint32_t) const override { return queued; }
  std::uint64_t max_queued_bytes(std::uint32_t) const override { return 0; }
  bool media_threaded(std::uint32_t) const override { return threaded; }
  bool send_media(std::uint32_t conn, std::uint8_t, std::uint32_t,
      std::uint32_t, std::uint64_t, a::Bytes bytes) override {
    return send_text(conn, std::string(bytes.begin(), bytes.end()));
  }
};
// What connection `conn` was told of groups and loops since the last drain, one line a message:
// "state", "<kind> <group> <key>", "gain <group>=<value>" or "gains-replaced". Clears its texts.
// A cue ends in " *" when it has play()'s pitch and volume, so a live one; one without has unity.
using Lines = std::vector<std::string>;
Lines heard(a::Hub &h, Fake &t, std::uint32_t conn) {
  h.drain_cues(); h.sender().frame();
  Lines lines;
  std::lock_guard lock(t.mu);
  for (const auto &text : t.texts) {
    if (text.conn != conn) continue;
    j::JValue v;
    if (!j::Reader(text.text).parse(&v)) { lines.push_back("invalid-json"); continue; }
    const auto &type = v.get("type")->text;
    if (type == "audio-state") lines.push_back("state");
    if (type == "cue") {
      lines.push_back(v.get("kind")->text + " " + v.get("group")->text + " " + v.get("key")->text);
      const auto &pitch = v.get("pitch")->text, &volume = v.get("volume")->text;
      if (pitch == "0.5" && volume == "0.25") lines.back() += " *";
      else if (pitch != "1" || volume != "1") lines.back() += " (" + pitch + " " + volume + ")";
    }
    if (type == "groups") {
      if (v.get("snapshot")->b) lines.push_back("gains-replaced");
      for (const auto &[name, gain] : v.get("gains")->fields) lines.push_back("gain " + name + "=" + gain.text);
    }
  }
  std::erase_if(t.texts, [&](const auto &text) { return text.conn == conn; });
  return lines;
}
// The loops of one gain change come as a set; compare them without their order.
Lines sorted_from(Lines lines, std::size_t first) {
  if (lines.size() > first) std::sort(lines.begin() + static_cast<std::ptrdiff_t>(first), lines.end());
  return lines;
}
void expect(const Lines &got, const Lines &want, const char *name) {
  check(got == want, name);
  if (got == want) return;
  for (const auto &line : got) std::fprintf(stderr, "  got: %s\n", line.c_str());
  for (const auto &line : want) std::fprintf(stderr, "  want: %s\n", line.c_str());
}
int play(const grc_audio_cue_v1 &api, std::uint32_t kind, std::string_view group, std::string_view key) {
  std::uint8_t id[16];
  api.key_id(key.data(), key.size(), id);
  return api.cue(kind, id, key.data(), key.size(), group.data(), group.size(), 1, 0.5f, 0.25f);
}
int set_gain(const grc_audio_cue_v1 &api, std::string_view group, float gain, int snapshot = 0) {
  const grc_audio_gain g{group.data(), group.size(), gain};
  return api.groups(&g, 1, snapshot);
}
void join(a::Hub &h, std::uint32_t conn) { h.sender().add(conn); h.opened(conn); }
std::string counter(const a::Hub &h, const char *name) {
  j::JValue evidence;
  if (!j::Reader(h.json()).parse(&evidence)) return "invalid-json";
  const auto *value = evidence.get("cue")->get(name);
  return value ? value->text : "missing";
}
// The sequence rs-audio's loop_cues.rs plays into a client, as the capture sends it.
constexpr std::string_view loop_sequence =
#include "rs_audio_loop_cues.inc"
;
// The producer has the table before the first arm. Runs before anything here makes a Hub.
void loops_before_the_first_arm(const grc_audio_cue_v1 &api) {
  constexpr std::uint32_t oneshot = 1, start = 2, stop = 3, stop_all = 4;
  const grc_audio_gain muted{"SFX", 3, 0};
  check(api.groups(&muted, 1, 1) == 0, "no group gains are taken before the first grant");
  check(api.cue(oneshot, nullptr, nullptr, 9999, nullptr, 9999, 0, 0, 0) == 0,
      "a one-shot before the first grant returns before reading its input");
  count_allocations = true;
  const int a = play(api, start, "SFX", "a"), b = play(api, start, "SFX", "b");
  count_allocations = false;
  check(a == 0 && b == 0 && api.active() == 0 && allocations == 0,
      "loops before the first grant are dormant and allocate nothing");
  Fake t; a::Hub h({}, t, false, false, false);
  join(h, 1);
  expect(heard(h, t, 1), {"state", "loop-start SFX a", "loop-start SFX b"},
      "a loop started before the first arm is told to a listener");
  play(api, stop, "SFX", "a");
  join(h, 2);
  expect(heard(h, t, 2), {"state", "loop-start SFX b"}, "and stays known when another stops");
  play(api, stop_all, "SFX", "");
}
// The names of earlier arms' groups do not keep a new group's loops out.
void retired_group_names() {
  auto ingress = std::make_unique<a::CueIngress>();  // its own, so every slot's use is known
  const auto cue = [&](std::uint32_t kind, std::string_view group, std::string_view key) {
    std::uint8_t id[16];
    a::cue_key_id(key.data(), key.size(), id);
    ingress->cue(kind, id, key.data(), key.size(), group.data(), group.size(), 1, 1, 1);
  };
  ingress->bind(nullptr, nullptr);
  cue(2, "kept", "k");
  for (unsigned n = 1; n < a::cue_group_slots; ++n) {
    const auto name = "old" + std::to_string(n);
    cue(2, name, "x"); cue(3, name, "x");
  }
  cue(2, "over", "x");
  check(ingress->loops_full() == 1, "within one arm a group beyond the slots is left out and counted");
  ingress->unbind(); ingress->bind(nullptr, nullptr);
  cue(2, "new", "a"); cue(2, "new", "b");
  std::vector<a::CueRecord> loops;
  loops.reserve(a::cue_loop_slots);
  ingress->running_loops(loops);
  Lines told;
  for (const auto &loop : loops)
    told.push_back(std::string(loop.group.data(), loop.group_len) + " " + std::string(loop.key.data(), loop.key_len));
  expect(told, {"kept k", "new a", "new b"}, "a new arm gives a retired group's slot to a new one");
  check(ingress->loops_full() == 1, "and counts nothing for it");
  ingress->unbind();
}
void running_loops(const grc_audio_cue_v1 &api) {
  constexpr std::uint32_t start = 2, stop = 3, stop_all = 4;
  // Each block stops what it started: the ingress, and so the set, is the process's.
  const auto clear = [&] { play(api, stop_all, "SFX", ""); play(api, stop_all, "Other", ""); };
  {
    // Two loops start before anyone listens; one is stopped, the other stays open.
    Fake t; a::Hub h({}, t, false, false, false);
    api.groups(nullptr, 0, 1); clear();
    count_allocations = true;
    const int a = play(api, start, "SFX", "a"), b = play(api, start, "SFX", "b");
    const int again = play(api, start, "SFX", "a");
    const int oneshot = play(api, 1, "SFX", "shot");
    count_allocations = false;
    check(api.active() == 0 && a == 0 && b == 0 && again == 0 && oneshot == 0, "dormant loops report dormant");
    join(h, 1);
    expect(heard(h, t, 1), {"state", "loop-start SFX a", "loop-start SFX b"},
        "a connection is told the running loops, once each, after its opening state");
    check(play(api, stop, "SFX", "a") == 1, "stop queued");
    expect(heard(h, t, 1), {"loop-stop SFX a *"}, "one loop stops");
    join(h, 2);
    expect(heard(h, t, 2), {"state", "loop-start SFX b"}, "a later connection is told the loop left running");
    expect(heard(h, t, 1), {}, "another's opening repeats nothing");

    // A start and a stop still in the ring when a connection opens: it has their outcome.
    play(api, start, "SFX", "c");
    join(h, 3);
    expect(heard(h, t, 3), {"state", "loop-start SFX b", "loop-start SFX c"}, "a queued start is not doubled");
    expect(heard(h, t, 1), {"loop-start SFX c *"}, "and reaches the earlier listener");
    play(api, stop, "SFX", "c");
    join(h, 4);
    expect(heard(h, t, 4), {"state", "loop-start SFX b"}, "a queued stop leaves nothing behind");
    expect(heard(h, t, 3), {"loop-stop SFX c *"}, "and reaches the earlier listener");
    play(api, stop, "SFX", "b");
    for (std::uint32_t conn : {1, 4}) {
      const auto told = heard(h, t, conn);
      check(!told.empty() && told.back() == "loop-stop SFX b *", "a cue after the opening reaches the connection");
    }
  }
  {
    // While a producer starts and stops, every connection's messages must fold into the producer's
    // set: no start of a running loop, no stop of an idle one.
    Fake t; a::Hub h({}, t, false, false, false);
    api.groups(nullptr, 0, 1); clear();
    const std::array<std::string_view, 3> keys{"a", "b", "c"};
    std::array<bool, 3> running{};
    // Each side waits for the other, so that every opening finds cues queued and more arriving: the
    // producer stays at most 30 cues ahead of the 18 each opening waits for.
    std::atomic<unsigned> done{0}, joined{0};
    std::thread producer([&] {
      for (unsigned n = 0; n < 600; ++n) {
        while (n > joined.load() * 18 + 30) std::this_thread::yield();
        const auto k = (n * 7 + n / 5) % keys.size();
        play(api, running[k] ? stop : start, "SFX", keys[k]);
        running[k] = !running[k];
        done.store(n + 1);
      }
    });
    for (std::uint32_t conn = 1; conn <= 32; ++conn) {
      while (done.load() < (conn - 1) * 18) std::this_thread::yield();
      join(h, conn);
      h.drain_cues();
      joined.store(conn);
    }
    producer.join();
    bool alternates = true, same = true;
    for (std::uint32_t conn = 1; conn <= 32; ++conn) {
      std::set<std::string> known;
      for (const auto &line : heard(h, t, conn)) {
        if (line.starts_with("loop-start SFX ")) alternates &= known.insert(line.substr(15, 1)).second;
        if (line.starts_with("loop-stop SFX ")) alternates &= known.erase(line.substr(14, 1)) == 1;
      }
      for (std::size_t k = 0; k < keys.size(); ++k) same &= known.count(std::string(keys[k])) == running[k];
    }
    check(alternates, "no loop cue is doubled for a connection that opens beside the producer");
    check(same, "no loop cue is lost for one");
    check(h.sender().take_closes().empty(), "the concurrent run does not overflow");
    clear();
  }
  {
    // Gain 0 while one loop starts, one stops and one runs on, then raised.
    Fake t; a::Hub h({}, t, false, false, false);
    api.groups(nullptr, 0, 1); clear(); set_gain(api, "SFX", 1);
    join(h, 1);
    play(api, start, "SFX", "stops"); play(api, start, "SFX", "runs");
    heard(h, t, 1);
    set_gain(api, "SFX", 0);
    check(play(api, start, "SFX", "starts") == 0 && play(api, stop, "SFX", "stops") == 0, "muted loop cues drop");
    expect(heard(h, t, 1), {"gain SFX=0"}, "muted: the gain alone");
    join(h, 2);
    expect(heard(h, t, 2), {"state"}, "a connection is not told a muted group's loops");
    set_gain(api, "SFX", 0);
    expect(heard(h, t, 1), {"gain SFX=0"}, "0 to 0: the gain alone");
    heard(h, t, 2);
    check(set_gain(api, "SFX", 0.5f) == 1, "raise applied");
    for (std::uint32_t conn : {1, 2})
      expect(sorted_from(heard(h, t, conn), 2),
          {"gain SFX=0.5", "loop-stop-all SFX ", "loop-start SFX runs", "loop-start SFX starts"},
          "raised from 0: the gain, stop-all, then each running loop");
    set_gain(api, "SFX", 1);
    expect(heard(h, t, 1), {"gain SFX=1"}, "raised from more than 0: the gain alone");

    // A snapshot raises a group by listing it, or by leaving it out.
    set_gain(api, "SFX", 0); heard(h, t, 1);
    set_gain(api, "SFX", 0, 1);
    expect(heard(h, t, 1), {"gains-replaced", "gain SFX=0"}, "a snapshot keeping 0 replays nothing");
    set_gain(api, "SFX", 0.5f, 1);
    expect(sorted_from(heard(h, t, 1), 3),
        {"gains-replaced", "gain SFX=0.5", "loop-stop-all SFX ", "loop-start SFX runs", "loop-start SFX starts"},
        "a snapshot raises a listed group");
    set_gain(api, "SFX", 0); heard(h, t, 1);
    api.groups(nullptr, 0, 1);
    expect(sorted_from(heard(h, t, 1), 2),
        {"gains-replaced", "loop-stop-all SFX ", "loop-start SFX runs", "loop-start SFX starts"},
        "a snapshot raises a group it leaves out");
    clear();
  }
  {
    // Music, ambience and effects, each muted and restored: only effects have loops.
    Fake t; a::Hub h({}, t, false, false, false);
    api.groups(nullptr, 0, 1); clear();
    join(h, 1);
    play(api, start, "SFX", "hum");
    heard(h, t, 1);
    for (const std::string_view group : {"Music", "Ambience"}) {
      const std::string name(group);
      set_gain(api, group, 0);
      expect(heard(h, t, 1), {"gain " + name + "=0"}, "mute without loops");
      set_gain(api, group, 1);
      expect(heard(h, t, 1), {"gain " + name + "=1"}, "a group without a loop cue gets the gain alone");
    }
    set_gain(api, "SFX", 0);
    set_gain(api, "SFX", 1);
    expect(heard(h, t, 1), {"gain SFX=0", "gain SFX=1", "loop-stop-all SFX ", "loop-start SFX hum"},
        "restored effects start their loop again");
    play(api, stop, "SFX", "hum"); set_gain(api, "SFX", 0); heard(h, t, 1);
    set_gain(api, "SFX", 1);
    expect(heard(h, t, 1), {"gain SFX=1", "loop-stop-all SFX "}, "no loop left: the lanes stay shut as before");
  }
  {
    // stop-all empties its own group only.
    Fake t; a::Hub h({}, t, false, false, false);
    api.groups(nullptr, 0, 1); clear();
    play(api, start, "SFX", "a"); play(api, start, "Other", "x"); play(api, start, "SFX", "b");
    play(api, stop_all, "SFX", "");
    join(h, 1);
    expect(heard(h, t, 1), {"state", "loop-start Other x"}, "stop-all forgets its group's loops");
    // Producers made dormant by an overflow still report their loops.
    for (unsigned n = 0; n < 1025; ++n) play(api, 1, "SFX", "shot");
    h.drain_cues(); h.sender().frame();
    h.sender().take_closes(); h.removed(1);
    check(api.active() == 0 && play(api, start, "SFX", "late") == 0, "overflowed producers are dormant");
    join(h, 2);
    expect(sorted_from(heard(h, t, 2), 1), {"state", "loop-start Other x", "loop-start SFX late"},
        "a loop started after an overflow is replayed");
    clear();
  }
  {
    // A full set counts the loop and leaves it out.
    Fake t; a::Hub h({}, t, false, false, false);
    api.groups(nullptr, 0, 1); clear();
    const auto full_before = counter(h, "loops_full");
    std::vector<std::string> keys;
    for (std::size_t i = 0; i <= a::cue_loop_slots; ++i) keys.push_back("loop" + std::to_string(i));
    count_allocations = true;
    for (const auto &key : keys) play(api, start, "SFX", key);
    play(api, start, "SFX", keys.front());  // already running: not a new one
    count_allocations = false;
    check(full_before != "missing" && counter(h, "loops_full") == std::to_string(std::stoull(full_before) + 1),
        "the loop beyond the set is counted");
    join(h, 1);
    auto told = heard(h, t, 1);
    check(told.size() == a::cue_loop_slots + 1 &&
        std::find(told.begin(), told.end(), "loop-start SFX " + keys.back()) == told.end(),
        "the set holds its bound and leaves the last one out");
    check(play(api, start, "SFX", keys.back()) == 1, "live listeners still get a left-out loop");
    heard(h, t, 1);
    play(api, stop, "SFX", keys.front());
    play(api, start, "SFX", keys.back());
    join(h, 2);
    told = heard(h, t, 2);
    check(told.size() == a::cue_loop_slots + 1 &&
        std::find(told.begin(), told.end(), "loop-start SFX " + keys.back()) != told.end(),
        "a stop frees a slot");
    clear();
  }
  {
    // A new arm: the loops run on, and "had a loop cue" is counted anew.
    api.groups(nullptr, 0, 1); clear();
    {
      Fake t; a::Hub h({}, t, false, false, false);
      join(h, 1);
      play(api, start, "SFX", "over"); play(api, start, "SFX", "on"); play(api, stop, "SFX", "on");
      play(api, stop, "SFX", "over"); play(api, start, "Other", "kept");
      h.drain_cues();
    }
    Fake t; a::Hub h({}, t, false, false, false);
    set_gain(api, "SFX", 1, 1);
    join(h, 1);
    expect(heard(h, t, 1), {"state", "loop-start Other kept"}, "a running loop outlives the arm");
    set_gain(api, "SFX", 0); set_gain(api, "SFX", 1);
    expect(heard(h, t, 1), {"gain SFX=0", "gain SFX=1"}, "no loop cue since the arm: the gain alone");
    set_gain(api, "Other", 0); set_gain(api, "Other", 1);
    expect(heard(h, t, 1), {"gain Other=0", "gain Other=1", "loop-stop-all Other ", "loop-start Other kept"},
        "a group with a loop from before the arm is replayed");
    clear();
  }
  {
    // The whole sequence a client meets, held to the bytes rs-audio's test plays.
    Fake t; a::Hub h({}, t, false, false, false);
    api.groups(nullptr, 0, 1); clear(); set_gain(api, "Music", 1);
    std::string got = "\n";
    const auto step = [&](const char *expected) {
      h.drain_cues(); h.sender().frame();
      for (const auto &text : t.texts) {
        std::string line = text.text;
        if (!line.starts_with("{\"type\":\"cue\"") && !line.starts_with("{\"type\":\"groups\"")) continue;
        // Without the capture's and the carrier's clocks.
        const auto time = line.find(",\"t\":");
        line.erase(time, line.find(',', time + 1) - time);
        const auto sent = line.rfind(",\"s\":");
        line.erase(sent, line.size() - 1 - sent);
        got += line + "\n";
      }
      t.texts.clear();
      got += expected; got += "\n";
    };
    play(api, start, "SFX", "event:/loop/a"); play(api, start, "SFX", "event:/loop/b");
    join(h, 1); step("# connected sfx=1 music=1");
    play(api, stop, "SFX", "event:/loop/a"); step("# one-stopped sfx=1 music=1");
    set_gain(api, "Music", 0); step("# music-muted sfx=1 music=0");
    set_gain(api, "Music", 1); step("# music-restored sfx=1 music=1");
    set_gain(api, "SFX", 0); step("# sfx-muted sfx=0 music=1");
    play(api, start, "SFX", "event:/loop/c"); play(api, stop, "SFX", "event:/loop/b");
    set_gain(api, "SFX", 1); step("# sfx-restored sfx=1 music=1");
    play(api, stop, "SFX", "event:/loop/c"); step("# all-stopped sfx=0 music=1");
    check(got == loop_sequence, "the client sequence is the one rs-audio plays");
    if (got != loop_sequence) std::fprintf(stderr, "--- got ---%s--- end ---\n", got.c_str());
    clear();
  }
}
int main() {
  count_allocations = true; void *probe = ::operator new(16); count_allocations = false;
  ::operator delete(probe);
  check(allocations.exchange(0) == 1, "allocation counter detects producer-thread allocation");
  grc_audio_cue_v1 api{};
  check(grc_audio_cue_get_v1(nullptr) == -1, "null ABI output refused");
  check(grc_audio_cue_get_v1(&api) == 1 && api.abi_version == 2 && api.size == sizeof(api) &&
      api.active && api.now_us && api.cue && api.groups && api.key_id && api.credential,
      "complete ABI 2 table");
  {
    // The arm's audio credential: set before armed, read only with that arm's view token.
    const std::string view1(64, 'a'), audio1(64, '1'), view2(64, 'b'), audio2(64, '2');
    char out[a::cue_credential_bytes] = {};
    check(api.credential(view1.data(), view1.size(), out, sizeof(out)) == 0, "no credential before an arm");
    check(a::cue_credential_set(view1.data(), view1.size(), audio1.data(), audio1.size()), "arm 1 credential set");
    count_allocations = true;
    const int got1 = api.credential(view1.data(), view1.size(), out, sizeof(out));
    const bool got1_ok = got1 == 64 && std::memcmp(out, audio1.data(), 64) == 0;
    const int other = api.credential(view2.data(), view2.size(), out, sizeof(out));
    const int prefix = api.credential(view1.data(), 63, out, sizeof(out));
    const int empty = api.credential(nullptr, 0, out, sizeof(out));
    const int small = api.credential(view1.data(), view1.size(), out, 63);
    const int null_out = api.credential(view1.data(), view1.size(), nullptr, sizeof(out));
    const int null_view = api.credential(nullptr, 64, out, sizeof(out));
    count_allocations = false;
    check(got1_ok, "matching view token reads the arm's audio credential");
    check(other == 0 && prefix == 0 && empty == 0, "another or truncated view token reads nothing");
    check(small == -1 && null_out == -1 && null_view == -1, "too-small cap and invalid arguments refused");
    // Re-arm rotates both values; the old token no longer matches.
    check(a::cue_credential_set(view2.data(), view2.size(), audio2.data(), audio2.size()), "arm 2 credential set");
    check(api.credential(view1.data(), view1.size(), out, sizeof(out)) == 0, "re-arm retires the old view token");
    check(api.credential(view2.data(), view2.size(), out, sizeof(out)) == 64 &&
        std::memcmp(out, audio2.data(), 64) == 0, "re-arm serves the new credential");
    count_allocations = true;
    a::cue_credential_clear();
    const int cleared = api.credential(view2.data(), view2.size(), out, sizeof(out));
    count_allocations = false;
    check(cleared == 0, "disarm clears the credential");
    // An arm served without a view token matches the empty token only.
    check(a::cue_credential_set(nullptr, 0, audio1.data(), audio1.size()) &&
        api.credential(nullptr, 0, out, sizeof(out)) == 64 &&
        api.credential(view1.data(), view1.size(), out, sizeof(out)) == 0, "tokenless arm matches the empty token");
    const std::string oversized(a::cue_credential_bytes + 1, 'c');
    check(!a::cue_credential_set(view1.data(), view1.size(), oversized.data(), oversized.size()) &&
        api.credential(nullptr, 0, out, sizeof(out)) == 0, "oversized credential refused and slot cleared");
  }
  check(api.active() == 0 && api.cue(0, nullptr, nullptr, 9999, nullptr, 9999, 0, 0, 0) == 0,
      "ungranted/dormant returns before reading producer input");
  loops_before_the_first_arm(api);
  retired_group_names();
  const std::string key = "event:/test/cue|value=1";
  std::uint8_t id[16];
  check(api.key_id(key.data(), key.size(), id) == 1 &&
      a::hex(a::Bytes(id, id + 16)) == a::key_id(key), "key helper agrees with wire codec");
  check(api.now_us() > 0 && api.now_us() <= a::now_us(), "capture monotonic clock");
  {
    // Exercise the actual MPSC algorithm with no ingress mutex and a full wrap.
    auto ring = std::make_unique<a::CueRing>();
    for (unsigned round = 0; round < 3; ++round) {
      std::array<std::thread, 8> threads;
      std::atomic<unsigned> refused{0};
      std::barrier start(8);
      for (unsigned p = 0; p < threads.size(); ++p) threads[p] = std::thread([&, p] {
        start.arrive_and_wait(); count_allocations = true;
        for (unsigned n = 0; n < 128; ++n) {
          a::CueRecord r; r.kind = p; r.t_us = n;
          if (!ring->push(r)) ++refused;
        }
        count_allocations = false;
      });
      for (auto &t : threads) t.join();
      check(refused == 0, "all 1024 concurrent ring reservations accepted");
      a::CueRecord r;
      check(!ring->push(r), "1025th slot refused without corrupting FIFO");
      std::array<unsigned, 8> next{}; unsigned count = 0; bool ordered = true;
      while (ring->pop(r)) { ++count; ordered &= r.t_us == next[r.kind]++; }
      check(count == 1024 && ordered, "ring FIFO per producer across wraps");
    }
    check(ring->high_water() == 1024, "ring high-water reaches exact capacity");
    std::array<std::thread, 4> producers;
    std::barrier start(5);
    for (unsigned p = 0; p < producers.size(); ++p) producers[p] = std::thread([&, p] {
      start.arrive_and_wait(); count_allocations = true;
      for (unsigned n = 0; n < 2048; ++n) {
        a::CueRecord r; r.kind = p; r.t_us = n;
        while (!ring->push(r)) std::this_thread::yield();
      }
      count_allocations = false;
    });
    start.arrive_and_wait();
    std::array<unsigned, 4> next{}; unsigned count = 0; bool ordered = true;
    while (count < 8192) {
      a::CueRecord r;
      if (ring->pop(r)) { ++count; ordered &= r.t_us == next[r.kind]++; }
      else std::this_thread::yield();
    }
    for (auto &p : producers) p.join();
    check(ordered && count == 8192, "simultaneous producer/consumer FIFO through ring reuse");
  }
  {
    auto ingress = std::make_unique<a::CueIngress>();
    ingress->connections(true);
    for (unsigned n = 0; n < 1024; ++n)
      api.cue(1, id, key.data(), key.size(), "SFX", 3, n, 1, 1);
    check(api.cue(1, id, key.data(), key.size(), "SFX", 3, 1024, 1, 1) == -1 &&
        ingress->overflow() && api.active() == 0 && !ingress->overflow(),
        "consuming overflow atomically disables producers and clears the notification");
    ingress->connections(false);
  }
  {
    Fake t; a::Hub h({}, t, false, false, false);
    const grc_audio_gain muted{"SFX", 3, 0};
    check(api.groups(&muted, 1, 1) == 1 && api.active() == 0, "dormant group gains retained");
    check(api.cue(99, nullptr, nullptr, 9999, nullptr, 9999, 0, 0, 0) == 0, "dormancy ignores invalid values");
    h.sender().add(1); h.opened(1); h.sender().frame();
    check(api.active() == 1, "open connection activates producer");
    check(t.texts.size() == 1 && t.texts[0].text.find("\"groups\":{\"SFX\":0}") != std::string::npos,
        "audio-state includes dormant group snapshot");
    const auto dropped = [&] {
      j::JValue evidence;
      if (!j::Reader(h.json()).parse(&evidence)) return std::string("invalid-json");
      const auto *cue = evidence.get("cue");
      const auto *counter = cue ? cue->get("dropped_zero_gain") : nullptr;
      return counter && counter->kind == j::JValue::Number ? counter->text : "missing";
    };
    check(dropped() == "0", "zero-gain drop counter starts at zero after dormant cues");
    check(api.cue(1, id, key.data(), key.size(), "SFX", 3, 123, 1, 1) == 0, "zero group gain suppresses cue");
    check(dropped() == "1", "muted cue increments live-audio zero-gain drop counter to one");
    const grc_audio_gain gain{"SFX", 3, 0.5f};
    check(api.groups(&gain, 1, 0) == 1, "incremental group gain");
    auto bad = a::Bytes(id, id + 16); bad[0] ^= 1;
    count_allocations = true;
    const int mismatch = api.cue(1, bad.data(), key.data(), key.size(), "SFX", 3, 123, 1, 1);
    const int too_long = api.cue(1, id, key.data(), 513, "SFX", 3, 123, 1, 1);
    const int invalid_utf8 = api.cue(1, id, "\xc0\xaf", 2, "SFX", 3, 123, 1, 1);
    const int invalid_kind = api.cue(5, id, key.data(), key.size(), "SFX", 3, 123, 1, 1);
    const int invalid_pitch = api.cue(1, id, key.data(), key.size(), "SFX", 3, 123, std::numeric_limits<float>::infinity(), 1);
    const int invalid_group = api.cue(1, id, key.data(), key.size(), "bad\"", 4, 123, 1, 1);
    count_allocations = false;
    check(mismatch == -1 && too_long == -1 && invalid_utf8 == -1 && invalid_kind == -1 &&
        invalid_pitch == -1 && invalid_group == -1, "refuse mismatched, oversized and invalid cues allocation-free");
    for (unsigned kind = 1; kind <= 4; ++kind)
      check(api.cue(kind, id, key.data(), key.size(), "SFX", 3, 123 + kind, 1.25f, 0.75f) == 1, "all cue kinds accepted");
    std::uint8_t empty[16];
    check(api.key_id(nullptr, 0, empty) == 1 && api.cue(4, empty, nullptr, 0, "SFX", 3, 128, 1, 1) == 1,
        "loop-stop-all supports empty key with matching digest");
    h.drain_cues(); h.sender().frame();
    check(dropped() == "1", "accepted and invalid cues leave zero-gain drop counter unchanged");
    unsigned cues = 0; bool fields = true;
    for (const auto &text : t.texts) {
      j::JValue v; fields &= j::Reader(text.text).parse(&v);
      if (v.get("type")->text == "cue") {
        ++cues; fields &= v.get("s") && v.get("t") && v.get("key_id") && v.get("group") && v.get("pitch") && v.get("volume");
      }
    }
    check(cues == 5 && fields, "cue fields and event/carrier timestamps");
    h.removed(1); check(api.active() == 0, "last connection makes cue dormant");
  }
  {
    Fake t; a::Hub h({}, t, false, false, false);
    api.groups(nullptr, 0, 1);
    for (unsigned conn : {1, 2}) { h.sender().add(conn); h.opened(conn); }
    h.sender().frame(); t.texts.clear();
    std::array<std::thread, 8> threads; std::barrier start(8);
    std::atomic<unsigned> refused{0};
    for (unsigned p = 0; p < threads.size(); ++p) threads[p] = std::thread([&, p] {
      start.arrive_and_wait(); count_allocations = true;
      for (unsigned n = 0; n < 100; ++n)
        if (api.cue(1, id, key.data(), key.size(), "SFX", 3, 10000 + p * 1000 + n, 1, 1) != 1) ++refused;
      count_allocations = false;
    });
    for (auto &thread : threads) thread.join();
    h.drain_cues(); h.sender().frame();
    std::array<std::array<unsigned, 8>, 2> next{}; bool ordered = true; unsigned cue_count = 0;
    for (const auto &text : t.texts) {
      j::JValue v; if (!j::Reader(text.text).parse(&v) || !v.get("t")) { ordered = false; continue; }
      if (v.get("type")->text != "cue") continue;
      ++cue_count;
      const auto stamp = std::stoull(v.get("t")->text) - 10000;
      const auto producer = stamp / 1000, seq = stamp % 1000;
      ordered &= producer < 8 && seq == next[text.conn - 1][producer]++;
    }
    check(refused == 0 && cue_count == 1600 && ordered, "800 concurrent ABI cues reach both connections in producer FIFO");
    for (unsigned n = 0; n < 1024; ++n)
      if (api.cue(1, id, key.data(), key.size(), "SFX", 3, 20000 + n, 1, 1) != 1) ++refused;
    check(refused == 0 && api.cue(1, id, key.data(), key.size(), "SFX", 3, 30000, 1, 1) == -1,
        "overflow explicitly refuses cue");
    h.drain_cues(); h.sender().frame();
    const auto closes = h.sender().take_closes();
    check(closes.size() == 2 && closes[0].code == 1013 && closes[1].code == 1013 &&
        closes[0].reason == "audio-overflow" && closes[1].reason == "audio-overflow", "overflow resyncs every audio connection");
    check(api.active() == 0, "overflow turns producer dormant until reconnect");
    h.removed(1);
    check(api.active() == 0, "removing one overflowed connection cannot reactivate the other");
    h.removed(2);
    h.sender().add(3); h.opened(3);
    check(api.cue(1, id, key.data(), key.size(), "SFX", 3, 31000, 1, 1) == 1, "reconnect accepts fresh cues");
    h.drain_cues(); h.sender().frame();
    check(h.sender().take_closes().empty(), "overflow does not recur on reconnect");
  }
  {
    Fake t; a::Hub h({}, t, false, false, false);
    std::array<std::string, 64> names;
    std::array<grc_audio_gain, 64> gains;
    for (unsigned i = 0; i < names.size(); ++i) {
      names[i] = std::to_string(100 + i) + std::string(61, 'g');
      gains[i] = {names[i].data(), names[i].size(), 0.000100000005f};
    }
    check(a::float_r(gains[0].gain).size() == 14, "longest nonnegative float spelling is exercised");
    check(api.groups(gains.data(), gains.size(), 1) == 1, "full group slab fits");
    const grc_audio_gain extra{"extra", 5, 1};
    check(api.groups(&extra, 1, 0) == 0, "65th group omitted without a close");
    const grc_audio_gain invalid{"bad\\", 4, 1};
    check(api.groups(&invalid, 1, 0) == -1, "invalid group gain name refused");
    for (const auto &name : {std::string(65, 'a'), std::string("bad\""), std::string("bad\\"),
             std::string("bad\n"), std::string("bad\x7f"), std::string("bad\xc3\xa9")}) {
      const grc_audio_gain bad_gain{name.data(), name.size(), 1};
      check(api.groups(&bad_gain, 1, 0) == -1, "groups refuses oversized/non-printable/escaped names");
    }
    h.sender().add(1); h.opened(1); h.sender().frame();
    bool refused_names = true;
    count_allocations = true;
    for (const auto &bad_name : {std::string_view("bad\""), std::string_view("bad\\"),
             std::string_view("bad\n"), std::string_view("bad\x7f"), std::string_view("bad\xc3\xa9")})
      refused_names &= api.cue(1, id, key.data(), key.size(), bad_name.data(), bad_name.size(), 1, 1, 1) == -1;
    const int max_name = api.cue(1, id, key.data(), key.size(), names[0].data(), names[0].size(), 1, 1, 1);
    const int unknown_group = api.cue(1, id, key.data(), key.size(), extra.group, extra.group_len, 1, 1, 1);
    count_allocations = false;
    check(refused_names && max_name == 1, "cue enforces printable ASCII group names and accepts 64 bytes");
    check(unknown_group == 1, "omitted group uses unity gain with a full slab");
    j::JValue evidence;
    check(h.sender().take_closes().empty() && j::Reader(h.json()).parse(&evidence) &&
        evidence.get("cue")->get("groups_full")->text == "1" &&
        evidence.get("cue")->get("groups_refused")->text != "0", "group overflow/refusals counted and connection retained");
    check(api.groups(nullptr, 0, 1) == 1 && a::grant_cues().group_snapshot() == "{}", "empty snapshot replaces entire slab");
  }
  {
    Fake t; a::Config config; a::Sender sender(config, t, false);
    sender.add(1); t.queued = config.queue_bytes;
    sender.text(1, "old control", false, 1);
    sender.close(1, 1013, "audio-overflow", true);
    sender.pump(false, a::now_us() + config.stall_ms * 1000ull + 1);
    const auto closes = sender.take_closes();
    check(closes.size() == 1 && closes[0].code == 1013 && closes[0].reason == "audio-overflow" && t.texts.empty(),
        "overflow resync supersedes expired controls even on a full carrier");
  }
  {
    Fake t; t.threaded = true;
    a::Hub h({}, t); api.groups(nullptr, 0, 1); h.sender().add(1); h.opened(1);
    check(api.cue(1, id, key.data(), key.size(), "SFX", 3, 1234, 1, 1) == 1, "automatic worker cue accepted");
    // shutdown joins rs-audio and drains accepted producer work without a frame callback.
    h.shutdown();
    bool cue = false, worker = true;
    for (const auto &text : t.texts) { cue |= text.text.find("\"type\":\"cue\"") != std::string::npos; worker &= text.thread != std::this_thread::get_id(); }
    check(cue && worker, "rs-audio drains cue ring and sends without the main/frame thread");
  }
  running_loops(api);
  check(allocations == 0, "zero allocations on concurrent ring/ABI producers and refusal paths");
  std::printf("rs_audio_cue: %u passed, %u failed, allocations=%u\n", checks - failures, failures, allocations.load());
  return failures ? 1 : 0;
}
