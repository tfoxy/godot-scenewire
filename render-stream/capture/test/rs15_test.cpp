// Unit tests for render-stream/24 on the host:
//
// - the codec: the GRSO magic and protocol string; resource_hint / resource_unhint bytes in the
//   spec's key order; a texture entry's size_override (after variants, before canvas, /24 only);
//   a /24 transaction with no override is /14's byte for byte (plain and predicted);
// - the hint table (src/rs_hints.{h,cpp}): priority order, the budget walk (a strict priority
//   prefix; in-state entries free), the per-sink diff (unhints first, the per-frame bound, a late
//   sink after its first transaction gets the table in priority order), unhint on removal and on a
//   budget drop, the pins (kept until every sink unhinted), the path rule and the three sabotages.

#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs_hints.h"
#include "rs_payload_rest.h"

namespace {

using namespace grc;
namespace hints = grc::rs::hints;

int g_failures = 0;

void check(bool ok, const std::string &what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++g_failures;
  }
}

std::string text_of(const std::vector<std::uint8_t> &bytes) {
  return std::string(bytes.begin(), bytes.end());
}

std::string hex64(char c) { return std::string(64, c); }

rs::PayloadPtr body_of(std::size_t n) {
  return std::make_shared<rs::PayloadBytes>(std::vector<std::uint8_t>(n, 7));
}

// The JSON text of a record with no blocks (the record is its u32 length, then the JSON's u32
// length and text, then the blocks descriptor's empty payload area): located by its braces.
std::string json_of(const std::vector<std::uint8_t> &record) {
  const std::string text = text_of(record);
  const std::size_t open = text.find('{');
  const std::size_t close = text.rfind('}');
  return open == std::string::npos ? std::string() : text.substr(open, close - open + 1);
}

rs2::ResourceHint sample_hint() {
  rs2::ResourceHint h;
  h.hash = hex64('a');
  h.format = "RGBA8";
  h.has_source_format = true;
  h.source_format = "DXT5";
  h.width = 3368;
  h.height = 2048;
  h.mipmaps = false;
  h.payload_bytes = 27590721;
  rs2::TextureVariant v;
  v.encoding = rs2::VariantEncoding::Block;
  v.hash = hex64('b');
  v.payload_bytes = 6897729;
  v.has_format = true;
  v.format = "DXT5";
  h.variants.push_back(v);
  h.has_path = true;
  h.path = "res://atlas/a.png";
  h.cause = rs2::HintCause::Warm;
  h.priority = 3;
  return h;
}

void test_codec() {
  const std::vector<std::uint8_t> magic = rs2::magic(rs2::ProtocolVersion::V24);
  check(magic == std::vector<std::uint8_t>({0x47, 0x52, 0x53, 0x4F, 0x0D, 0x0A, 0x1A, 0x0A}),
        "the /24 magic is GRSO");
  rs2::Session session;
  session.version = rs2::ProtocolVersion::V24;
  check(text_of(rs2::encode_session(session)).find("\"protocol\":\"render-stream/24\"") !=
            std::string::npos,
        "the /24 session names render-stream/24");

  const std::string hint = json_of(rs2::encode_resource_hint(sample_hint()));
  const std::string want =
      "{\"type\":\"resource_hint\",\"hash\":\"" + hex64('a') +
      "\",\"kind\":\"texture\",\"format\":\"RGBA8\",\"source_format\":\"DXT5\",\"width\":3368,"
      "\"height\":2048,\"mipmaps\":false,\"payload_bytes\":27590721,\"variants\":[{\"encoding\":"
      "\"block\",\"hash\":\"" + hex64('b') +
      "\",\"payload_bytes\":6897729,\"format\":\"DXT5\",\"params\":null}],\"path\":"
      "\"res://atlas/a.png\",\"cause\":\"warm\",\"priority\":3,\"blocks\":[]}";
  check(hint == want, "resource_hint bytes in the spec's key order:\n  " + hint + "\n  " + want);
  rs2::ResourceHint bare = sample_hint();
  bare.has_source_format = false;
  bare.has_path = false;
  bare.variants.clear();
  bare.cause = rs2::HintCause::Create;
  bare.priority = 0;
  const std::string bare_json = json_of(rs2::encode_resource_hint(bare));
  check(bare_json.find("\"source_format\":null") != std::string::npos &&
            bare_json.find("\"variants\":[],\"path\":null,\"cause\":\"create\",\"priority\":0,"
                           "\"blocks\":[]}") != std::string::npos,
        "a hint's null source_format and path, no variants: " + bare_json);
  check(json_of(rs2::encode_resource_unhint(hex64('c'))) ==
            "{\"type\":\"resource_unhint\",\"hash\":\"" + hex64('c') + "\",\"blocks\":[]}",
        "resource_unhint bytes");
  bool causes = true;
  const char *names[] = {"create", "warm", "predicted", "integrator"};
  for (int i = 0; i < 4; ++i) {
    causes = causes && std::string(rs2::to_wire(static_cast<rs2::HintCause>(i))) == names[i];
  }
  check(causes, "the cause enum's spelling order");

  // size_override is encoded after variants and before canvas.
  rs2::TextureEntry t;
  t.id = 1;
  t.has_hash = true;
  t.hash = hex64('d');
  t.has_format = true;
  t.format = "RGBA8";
  t.width = 3368;
  t.height = 2048;
  t.payload_bytes = 100;
  rs2::Transaction tx;
  tx.seq = 1;
  tx.frame = 1;
  tx.textures.push_back(t);
  tx.version = rs2::ProtocolVersion::V24;
  tx.textures[0].size_override_w = 3366;
  tx.textures[0].size_override_h = 2048;
  const std::string with = text_of(rs2::encode_transaction(tx));
  check(with.find("\"variants\":[],\"size_override\":[3366,2048],\"canvas\":null") !=
            std::string::npos,
        "size_override sits after variants and before canvas at /24");
}

hints::Source source(char c, std::size_t bytes, std::uint64_t rid = 1) {
  hints::Source s;
  s.hint.hash = hex64(c);
  s.hint.format = "RGBA8";
  s.hint.width = 4;
  s.hint.height = 4;
  s.hint.payload_bytes = bytes;
  s.rid = rid;
  s.body = body_of(bytes);
  return s;
}

std::vector<std::string> hashes(const hints::Diff &d) {
  std::vector<std::string> out;
  for (const hints::Entry *e : d.hinted) {
    out.push_back(e->hint.hash);
  }
  return out;
}

void test_payload_ready_table() {
  hints::Table table;
  table.configure(250);
  // Sources enter only when ready to serve: younger RID 20 completed before older RID 10.
  // The table must not reserve an earlier number for the older, previously unfinished job.
  check(table.add(source('1', 100, 20)) && table.add(source('2', 100, 10)) &&
            table.add(source('3', 100, 30)),
        "three hints added");
  check(!table.add(source('1', 100)), "a hash already in the table is refused");
  check(table.find(hex64('1'))->hint.priority == 0 && table.find(hex64('2'))->hint.priority == 1 &&
            table.find(hex64('3'))->hint.priority == 2,
        "priorities pin payload-ready order: a younger completed job precedes an older unfinished one");
  check(table.walk() == 0, "the first walk drops nothing that was admitted");
  check(table.find(hex64('1'))->admitted && table.find(hex64('2'))->admitted &&
            !table.find(hex64('3'))->admitted && table.admitted_bytes() == 200,
        "the budget admits a priority prefix");
  // A strict prefix: a small entry after a misfit stays out.
  table.add(source('4', 10));
  table.walk();
  check(!table.find(hex64('4'))->admitted, "nothing after the first misfit is admitted");
  // In the state: free, so the next ones fit.
  table.set_in_state([](const std::string &h) { return h == hex64('1'); });
  table.walk();
  check(table.find(hex64('3'))->admitted && table.find(hex64('4'))->admitted &&
            table.admitted_bytes() == 210,
        "an in-state entry costs nothing");

  // A sink: unhints first, then hints in priority order, bounded per frame.
  hints::Sent sink;
  hints::Diff d;
  hints::diff(table, &sink, 10, hints::Sabotage::None, 2, &d);
  check(d.records.size() == 2 && hashes(d) == std::vector<std::string>({hex64('2'), hex64('3')}),
        "at most `max` records a frame, in priority order, none the state names");
  hints::diff(table, &sink, 11, hints::Sabotage::None, 64, &d);
  check(hashes(d) == std::vector<std::string>({hex64('4')}) && d.unhinted.empty(),
        "the rest the next frame");
  hints::diff(table, &sink, 12, hints::Sabotage::None, 64, &d);
  check(d.records.empty(), "nothing new: no records");

  // Leaving the state puts '1' back under the budget: '4' (lowest priority) is dropped.
  table.set_in_state([](const std::string &) { return false; });
  check(table.walk() == 2, "leaving the state drops the tail (3 and 4)");
  hints::diff(table, &sink, 13, hints::Sabotage::None, 64, &d);
  check(d.unhinted == std::vector<std::string>({hex64('3'), hex64('4')}) &&
            hashes(d) == std::vector<std::string>({hex64('1')}),
        "a budget drop is unhinted; an entry that left the state is hinted");
  table.remove(hex64('2'));  // freed: 3 and 4 fit again
  table.walk();
  hints::diff(table, &sink, 14, hints::Sabotage::None, 64, &d);
  check(d.unhinted == std::vector<std::string>({hex64('2')}) &&
            hashes(d) == std::vector<std::string>({hex64('3'), hex64('4')}) &&
            text_of(*d.records[0]).find("resource_unhint") != std::string::npos,
        "unhints first (the freed hash), then the re-admitted hints");
  check(sink.contains(hex64('3')) && !sink.contains(hex64('2')), "the sink tracks what it hinted");

  // Pins: admitted entries, plus whatever a sink still has hinted.
  hints::Sent lagging;
  lagging.hinted[hex64('2')] = hints::Sent::Hinted{1, false};
  std::map<std::string, rs::PayloadPtr> pins;
  hints::pinned(table, {&sink, &lagging}, &pins);
  check(pins.count(hex64('1')) == 1 && pins.count(hex64('3')) == 1 && pins.count(hex64('2')) == 1,
        "a removed hash stays pinned while a sink has not unhinted it");
  table.collect([&lagging](const std::string &h) { return lagging.contains(h); });
  check(table.held(hex64('2')) != nullptr, "collect keeps a referenced removed entry");
  lagging.hinted.clear();
  table.collect([](const std::string &) { return false; });
  hints::pinned(table, {&sink}, &pins);
  check(table.held(hex64('2')) == nullptr && pins.count(hex64('2')) == 0,
        "collect drops it once no sink references it");

  // A late sink gets the hints in effect, in priority order.
  hints::Sent late;
  hints::diff(table, &late, 14, hints::Sabotage::None, 64, &d);
  bool ordered = d.hinted.size() >= 2;
  for (std::size_t i = 1; i < d.hinted.size(); ++i) {
    ordered = ordered && d.hinted[i - 1]->hint.priority < d.hinted[i]->hint.priority;
  }
  check(ordered && d.unhinted.empty(), "a late sink gets every hint in effect, priority order");

  // Content change: the old hash leaves, the new one may be hinted under its own hash.
  table.remove(hex64('3'));
  table.add(source('5', 50));
  table.walk();
  hints::diff(table, &late, 15, hints::Sabotage::None, 64, &d);
  check(!d.unhinted.empty() && d.unhinted[0] == hex64('3'), "a changed texture's hash is unhinted");

  table.clear();
  hints::diff(table, &late, 16, hints::Sabotage::None, 64, &d);
  check(d.hinted.empty() && late.hinted.empty(), "clear() unhints everything");
}

void test_sabotages() {
  hints::Sabotage s = hints::Sabotage::None;
  std::string why;
  check(hints::parse_sabotage(nullptr, &s, &why) && s == hints::Sabotage::None, "unset: none");
  check(hints::parse_sabotage("hint-unknown-hash", &s, &why) && s == hints::Sabotage::UnknownHash &&
            hints::parse_sabotage("hint-early-unhint", &s, &why) &&
            s == hints::Sabotage::EarlyUnhint &&
            hints::parse_sabotage("hint-edited-path", &s, &why) && s == hints::Sabotage::EditedPath,
        "the three sabotage names");
  check(!hints::parse_sabotage("hint-other", &s, &why) && why.find("GRC_HINT_SABOTAGE") == 0,
        "an unknown sabotage refuses");

  {
    hints::Table table;
    table.add(source('1', 10), hints::Sabotage::UnknownHash);
    table.add(source('2', 10), hints::Sabotage::UnknownHash);
    table.walk();
    check(table.size() == 3, "hint-unknown-hash adds one extra entry, once");
    const std::vector<const hints::Entry *> live = table.live();
    check(live[1]->body == nullptr && live[1]->rid == 0 && live[1]->hint.hash != hex64('1') &&
              live[1]->hint.hash.size() == 64,
          "the extra entry has a random hash and no body");
    std::map<std::string, rs::PayloadPtr> pins;
    hints::Sent sink;
    hints::Diff d;
    hints::diff(table, &sink, 1, hints::Sabotage::UnknownHash, 64, &d);
    hints::pinned(table, {&sink}, &pins);
    check(d.hinted.size() == 3 && pins.size() == 2, "it is hinted but never pinned");
  }
  {
    hints::Table table;
    table.add(source('1', 10));
    table.walk();
    hints::Sent sink;
    hints::Diff d;
    hints::diff(table, &sink, 5, hints::Sabotage::EarlyUnhint, 64, &d);
    check(d.hinted.size() == 1, "early-unhint: hinted at frame 5");
    hints::diff(table, &sink, 5, hints::Sabotage::EarlyUnhint, 64, &d);
    check(d.records.empty(), "early-unhint: not in the frame it was sent");
    hints::diff(table, &sink, 6, hints::Sabotage::EarlyUnhint, 64, &d);
    check(d.unhinted.size() == 1 && d.hinted.empty() && table.find(hex64('1')) != nullptr,
          "early-unhint: unhinted the next frame while the entry stays");
    hints::diff(table, &sink, 7, hints::Sabotage::EarlyUnhint, 64, &d);
    check(d.records.empty(), "early-unhint: never hinted again");
  }
}

void test_path_rule() {
  check(hints::keep_path(false, hints::Sabotage::None), "a pristine texture's path is sent");
  check(!hints::keep_path(true, hints::Sabotage::None), "an edited texture's path is not");
  check(hints::keep_path(true, hints::Sabotage::EditedPath), "hint-edited-path sends it anyway");
}

void test_integrator_sources() {
  using grc::rs::ResourceHintMode;
  using rs2::HintCause;
  const grc::rs::ResourceHintPaths paths{{{"res://first.png", 0}, {"res://second.png", 1},
                                         {"res://edited.png", 2}, {"res://missing.png", 3}}};
  const std::vector<hints::SourceCandidate> sources{
      {1, "res://off-list.png", false, HintCause::Create},
      {2, "res://edited.png", true, HintCause::Warm},
      {3, "", false, HintCause::Create},
      {4, "res://second.png", false, HintCause::Create},
      {5, "res://first.png", false, HintCause::Warm},
      {6, "res://first.png", false, HintCause::Warm},
  };
  std::vector<bool> seen(paths.index.size());
  const auto selected = hints::select_sources(ResourceHintMode::Integrator, paths, sources, seen);
  check(selected.size() == 3 && selected[0].source_index == 4 &&
            selected[1].source_index == 5 && selected[2].source_index == 3,
        "integrator: keep only pristine listed sources, stably ordered by list index");
  bool integrator_causes = !selected.empty();
  for (const auto &selection : selected)
    integrator_causes = integrator_causes && selection.cause == HintCause::Integrator;
  check(integrator_causes, "integrator: all selected sources use the integrator cause");
  check(seen == std::vector<bool>{true, true, true, false},
        "integrator: an edited source is seen, an absent path is missing");

  const auto all = hints::select_sources(ResourceHintMode::On, paths, sources, seen);
  bool unchanged = all.size() == sources.size();
  for (std::size_t i = 0; i < all.size(); ++i)
    unchanged = unchanged && all[i].source_index == i && all[i].cause == sources[i].origin;
  check(unchanged, "on: all sources pass through in order with their original causes");
  check(hints::select_sources(ResourceHintMode::Off, paths, sources, seen).empty(),
        "off: no sources pass through");

  auto warm = source('1', 10);
  warm.hint.cause = HintCause::Integrator;
  warm.origin = HintCause::Warm;
  hints::Table table;
  check(table.add(std::move(warm)) && table.live()[0]->hint.cause == HintCause::Integrator &&
            table.live()[0]->origin == HintCause::Warm,
        "integrator: the table retains the source origin");
}

// A refreshed hint can name fewer bodies than the record a sink already has.
void test_refresh_keeps_sent_bodies() {
  hints::Table table;
  hints::Source source;
  source.hint.hash = hex64('d');
  source.body = body_of(100);
  source.variant_bodies.emplace_back(hex64('a'), body_of(64));
  check(table.add(std::move(source)), "add the hint");
  table.walk();
  table.refresh(hex64('d'), 2, {}, {}, {});
  table.refresh(hex64('d'), 3, {}, {}, {{hex64('a'), body_of(64)}});
  table.refresh(hex64('d'), 4, {}, {}, {});
  std::map<std::string, rs::PayloadPtr> pins;
  hints::pinned(table, {}, &pins);
  check(pins.size() == 2 && pins.count(hex64('a')) == 1, "a body an earlier record named stays servable");
}

void test_at_rest_bytes() {
  hints::Entry e;
  e.body = body_of(100);
  e.variant_bodies.emplace_back(hex64('v'), body_of(30));
  check(hints::at_rest_bytes(e, nullptr) == 130, "body plus variants");
  check(hints::at_rest_bytes(e, [](const rs::PayloadPtr &) -> std::uint64_t { return 5; }) == 140,
        "plus each body's sibling once made");
  // A block and an ASTC variant that share one proof.
  const auto variant = [](rs2::VariantEncoding encoding, char hash) {
    rs2::TextureVariant out;
    out.encoding = encoding;
    out.hash = hex64(hash);
    out.opacity_hash = hex64('p');
    return out;
  };
  e.hint.variants = {variant(rs2::VariantEncoding::Block, 'v'), variant(rs2::VariantEncoding::Astc, 'a')};
  e.variant_bodies.emplace_back(hex64('p'), body_of(18));
  e.variant_bodies.emplace_back(hex64('a'), body_of(64));
  e.variant_bodies.emplace_back(hex64('p'), body_of(18));
  check(hints::at_rest_bytes(e, nullptr) == 148, "a shared proof counts once, an ASTC body not at all");
}

// The budget walk's probe is not a request: it sees a made sibling's bytes, and however often it
// runs it starts no encode and counts no miss or follower.
void test_sibling_size_probe() {
  rs::RestConfig config;
  config.coding = rs::RestCoding::Zstd;
  config.sibling = rs::RestCoding::Gzip;
  rs::set_rest_config(config);
  rs::reset_rest_stats();
  std::vector<std::uint8_t> grt1 = {'G', 'R', 'T', '1', '\r', '\n', 0x1a, '\n', 2, 0, 0, 0, '{', '}', 0, 0x20, 0, 0};
  grt1.resize(grt1.size() + 0x2000, 7);
  rs::PayloadPtr body = std::make_shared<rs::PayloadBytes>(grt1);
  rs::code_at_rest(&body);
  check(body->coded(), "probe: the body is coded at rest");
  auto hinted = source('5', 10);
  hinted.body = body;
  hinted.variant_bodies.clear();
  hints::Table table;
  table.configure(1 << 20);
  check(table.add(std::move(hinted)), "probe: the entry is added");
  for (int i = 0; i < 5; ++i) table.walk(rs::sibling_held_bytes);
  const rs::RestStats before = rs::rest_stats();
  check(table.admitted_bytes() == body->held_bytes() && body->sibling == nullptr && before.sibling.misses == 0 &&
            before.sibling.streamed == 0 && before.sibling.made == 0,
        "probe: repeated walks start nothing and count nothing");
  int submits = 0;
  const auto queue = rs::make_sibling_queue([&submits](std::function<void()> work) {
    ++submits;
    work();
    return true;
  });
  check(rs::start_sibling(body, queue, rs::SiblingPriority::Hinted), "probe: the sibling is made");
  for (int i = 0; i < 5; ++i) table.walk(rs::sibling_held_bytes);
  const rs::RestStats after = rs::rest_stats();
  check(submits == 1 && after.sibling.made == 1 && after.sibling.misses == 0 && after.sibling.streamed == 0 &&
            table.admitted_bytes() == body->held_bytes() + after.sibling.out_bytes,
        "probe: a made sibling's bytes count toward the budget");
  rs::set_rest_config(rs::RestConfig());
}

}  // namespace

int main() {
  test_codec();
  test_payload_ready_table();
  test_sabotages();
  test_path_rule();
  test_integrator_sources();
  test_refresh_keeps_sent_bodies();
  test_at_rest_bytes();
  test_sibling_size_probe();
  if (g_failures == 0) {
    std::printf("rs15: all checks passed\n");
  }
  return g_failures == 0 ? 0 : 1;
}
