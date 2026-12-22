// hints::Refresh against recomputing on every frame: the admissions, drops and pins must be the same
// after any change to an input, and nothing is recomputed while no input moves.
#include "rs_hints.h"

#include <cstdio>
#include <random>
#include <set>

using namespace grc;
using namespace grc::rs;

namespace {
int passed = 0, failed = 0;
#define EXPECT(c) do { if (c) ++passed; else { ++failed; std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); } } while (0)

PayloadPtr body(std::size_t bytes) { return std::make_shared<const PayloadBytes>(bytes); }
std::string name(unsigned i) { return "hash-" + std::to_string(i); }
hints::Source source(unsigned i, const PayloadPtr &bytes, const PayloadPtr &variant) {
  hints::Source s;
  s.hint.hash = name(i);
  s.hint.format = "RGBA8";
  s.body = bytes;
  if (variant != nullptr) s.variant_bodies.emplace_back("variant-" + std::to_string(i), variant);
  return s;
}

// One table and its sinks, refreshed either through Refresh or from scratch on every frame.
struct Side {
  bool memo = false;
  hints::Table table;
  hints::Refresh refresh;
  std::map<unsigned, hints::Sent> viewers;
  hints::Sent file;
  std::map<std::string, PayloadPtr> served;
  std::uint64_t dropped = 0;

  void frame(std::uint64_t n, hints::Sabotage sabotage, const std::set<std::string> &state,
             std::uint64_t state_revision, const std::map<const void *, std::uint64_t> &siblings,
             std::uint64_t sibling_generation, const void *holder) {
    const auto in_state = [&](const std::string &hash) { return state.count(hash) != 0; };
    const auto sibling = [&](const PayloadPtr &b) -> std::uint64_t {
      const auto it = siblings.find(b.get());
      return it == siblings.end() ? 0 : it->second;
    };
    if (memo) {
      dropped += refresh.walk(&table, in_state, state_revision, sibling, sibling_generation);
    } else {
      table.set_in_state(in_state);
      dropped += table.walk(sibling);
    }
    hints::Diff d;
    hints::diff(table, &file, n, sabotage, hints::kPerFrame, &d);
    std::vector<const hints::Sent *> sinks;
    for (const auto &v : viewers) sinks.push_back(&v.second);
    std::map<std::string, PayloadPtr> pins;
    if (memo) {
      if (refresh.pins(table, sinks, holder, &pins)) served = std::move(pins);
    } else {
      if (!sinks.empty()) hints::pinned(table, sinks, &pins);
      served = std::move(pins);
    }
    sinks.push_back(&file);
    table.collect([&](const std::string &hash) {
      for (const auto *s : sinks) if (s->contains(hash)) return true;
      return false;
    });
    for (auto &v : viewers) {  // the hub's own diff, after the pins
      hints::diff(table, &v.second, n, sabotage, 3, &d);
      for (const auto &r : d.records) records.push_back(*r);
    }
  }
  std::vector<std::vector<std::uint8_t>> records;
};

bool same(const Side &a, const Side &b) {
  const auto x = a.table.live(), y = b.table.live();
  if (x.size() != y.size() || a.served != b.served || a.records != b.records ||
      a.dropped != b.dropped || a.table.admitted_bytes() != b.table.admitted_bytes()) return false;
  for (std::size_t i = 0; i < x.size(); ++i) {
    if (x[i]->hint.hash != y[i]->hint.hash || x[i]->admitted != y[i]->admitted ||
        x[i]->in_state != y[i]->in_state || x[i]->hint.priority != y[i]->hint.priority) return false;
  }
  return true;
}

void random_sessions() {
  for (const auto sabotage : {hints::Sabotage::None, hints::Sabotage::EarlyUnhint}) {
    for (unsigned seed = 0; seed < 40; ++seed) {
      std::mt19937 rng(seed);
      Side memo, plain;
      memo.memo = true;
      for (Side *s : {&memo, &plain}) s->table.configure(4000);
      std::set<std::string> state;
      std::map<const void *, std::uint64_t> siblings;
      std::vector<PayloadPtr> bodies;
      std::uint64_t state_revision = 0, sibling_generation = 0;
      unsigned next_viewer = 0;
      bool ok = true;
      for (std::uint64_t n = 1; n <= 300; ++n) {
        const unsigned i = rng() % 24;
        switch (rng() % 14) {  // about half the frames change nothing
        case 0: case 1: {
          const auto b = body(100 + rng() % 900), v = rng() % 2 ? body(rng() % 300) : nullptr;
          bodies.push_back(b);
          for (Side *s : {&memo, &plain}) s->table.add(source(i, b, v));
          break;
        }
        case 2: for (Side *s : {&memo, &plain}) s->table.remove(name(i)); break;
        case 3: if (!state.erase(name(i))) state.insert(name(i)); ++state_revision; break;
        case 4: if (!bodies.empty()) {
          siblings[bodies[rng() % bodies.size()].get()] = rng() % 500; ++sibling_generation; } break;
        case 5: for (Side *s : {&memo, &plain}) s->viewers[next_viewer]; ++next_viewer; break;
        case 6: if (!memo.viewers.empty()) {
          const auto gone = memo.viewers.begin()->first;
          for (Side *s : {&memo, &plain}) s->viewers.erase(gone); } break;
        case 7: if (rng() % 8 == 0) for (Side *s : {&memo, &plain}) s->table.clear(); break;
        case 8: {  // the texture settled: other variants of the same content
          const auto v = body(rng() % 300);
          const auto late = "late-" + std::to_string(rng() % 6);
          for (Side *s : {&memo, &plain}) s->table.refresh(name(i), n, {}, {}, {{late, v}});
          break;
        }
        default: break;
        }
        for (Side *s : {&memo, &plain}) s->frame(n, sabotage, state, state_revision, siblings, sibling_generation, &state);
        ok = ok && same(memo, plain);
      }
      EXPECT(ok);
      EXPECT(memo.refresh.walks() < 300);
    }
  }
}

// Every input on its own: one more walk or pin build, and none while nothing moves.
void each_input() {
  Side s;
  s.memo = true;
  s.table.configure(1000);
  std::set<std::string> state;
  std::map<const void *, std::uint64_t> siblings;
  std::uint64_t n = 0, state_revision = 0, generation = 0;
  int holders[2];
  const void *holder = &holders[0];
  // Returns the walks and pin builds of one frame, after letting the previous change settle.
  const auto frame = [&] {
    const auto w = s.refresh.walks(), p = s.refresh.pin_builds();
    s.frame(++n, hints::Sabotage::None, state, state_revision, siblings, generation, holder);
    return std::make_pair(s.refresh.walks() - w, s.refresh.pin_builds() - p);
  };
  const auto settle = [&] { for (int i = 0; i < 4; ++i) frame(); EXPECT(frame() == std::make_pair(std::uint64_t{0}, std::uint64_t{0})); };
  const auto a = body(400), b = body(400), c = body(400);
  settle();
  s.viewers[0]; EXPECT(frame().second == 1); settle();
  s.table.add(source(1, a, nullptr)); s.table.add(source(2, b, nullptr)); s.table.add(source(3, c, nullptr));
  EXPECT(frame() == std::make_pair(std::uint64_t{1}, std::uint64_t{1}));
  EXPECT(s.served.size() == 2 && s.table.admitted_bytes() == 800); settle();
  siblings[a.get()] = 300; ++generation;
  EXPECT(frame() == std::make_pair(std::uint64_t{1}, std::uint64_t{1}));
  EXPECT(s.dropped == 1 && s.table.admitted_bytes() == 700); settle();
  EXPECT(s.served.size() == 1);
  state.insert(name(1)); ++state_revision; EXPECT(frame().first == 1);
  EXPECT(s.served.size() == 3); settle();
  s.table.configure(500); EXPECT(frame().first == 1); settle();
  EXPECT(s.served.size() == 2);
  // A refreshed entry pins its new variant, and the one an earlier record named.
  s.table.refresh(name(1), 2, {}, {}, {{"late", b}}); EXPECT(frame() == std::make_pair(std::uint64_t{1}, std::uint64_t{1}));
  s.table.refresh(name(1), 3, {}, {}, {{"later", c}}); EXPECT(frame().second == 1); settle();
  EXPECT(s.served.count("late") == 1 && s.served.count("later") == 1);
  s.table.remove(name(1)); EXPECT(frame().first == 1); settle();
  s.viewers[1]; EXPECT(frame().second == 1); settle();
  s.viewers.erase(0); EXPECT(frame().second == 1); settle();
  holder = &holders[1]; EXPECT(frame().second == 1); settle();
  s.viewers.clear(); EXPECT(frame().second == 1 && s.served.empty()); settle();
  // Without a viewer nothing is pinned, so a table change builds no pins either.
  s.table.add(source(4, body(1), nullptr)); EXPECT(frame().second == 0 && s.served.empty()); settle();
  s.table.clear(); EXPECT(frame().first == 1); settle();
}

// Two variants can name one hash, such as a shared opacity proof, with a body each. The budget and the
// server must use the same one, or a sibling made beside the served body is not counted.
void shared_variant_hash() {
  hints::Table table;
  table.configure(1000);
  const auto counted = body(100), other = body(100);
  auto s = source(0, body(100), nullptr);
  s.variant_bodies = {{"proof", counted}, {"proof", other}};
  table.add(s);
  table.set_in_state([](const std::string &) { return false; });
  table.walk([](const PayloadPtr &) { return std::uint64_t{0}; });
  std::map<std::string, PayloadPtr> pins;
  hints::pinned(table, {}, &pins);
  EXPECT(pins.at("proof") == counted);
}
}  // namespace

int main() {
  random_sessions();
  each_input();
  shared_variant_hash();
  std::printf("rs_hints: %d passed, %d failed\n", passed, failed);
  return failed ? 1 : 0;
}
