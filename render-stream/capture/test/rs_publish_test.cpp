// Unit tests for the protocol 24 publisher (src/rs_publish.cpp).
//
// Drives Publisher against two MemoryRecordSinks with snapshots taken from a real rs::Mirror,
// and checks decoded transactions byte for byte against the same snapshots
// encoded by rs2_codec/rs2_diff: both sinks start with the protocol 24 magic and their own session; the full sink holds only
// full transactions; the patch sink holds seq 1 full and patches with base_seq = seq - 1 after
// it, and resolving that patch chain reproduces every full state; the freeze-frame,
// perturb-transform and patch-drop-item sabotages; per-sink end stats; the parse_sabotage()
// accept/refuse matrix; and (G2b2) the store directory (content-addressed files, index,
// wrong-hash), inline resource records per sink, resource-store-missing and stale-texture.
// Byte-level golden compatibility of the codec and the diff themselves is rs24_codec_test's and
// rs2_diff_test's job.

#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#endif
#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#include <unistd.h>
#endif

#include "report.h"
#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_platform.h"
#include "test_paths.h"
#include "rs2_golden_states.h"
#include "rs2_snapshot.h"
#include "rs_hints.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_opacity.h"
#include "rs_shader_payload.h"
#include "rs_publish.h"
#include "rs_file_writer.h"
#include "rs_resource_store.h"
#include "rs_sha256.h"
#include "rs_texture_payload.h"

namespace {

using namespace grc::rs2;  // NOLINT
using grc::rs::Captured;
using grc::rs::Mirror;

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string &what) {
  ++g_checks;
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
    ++g_failures;
  }
}

constexpr std::uint64_t kRootViewport = 0x1000;
constexpr std::uint64_t kRootCanvas = 0x2000;
constexpr Rect4 kRect = {0, 0, 32, 16};
constexpr Color4 kRed = {1, 0, 0, 1};
constexpr Color4 kGreen = {0, 1, 0, 1};
constexpr Color4 kBlue = {0, 0, 1, 1};

const std::string kSessionId = "0123456789abcdef0123456789abcdef";

Session make_template() {
  // The golden session with an empty stream: the publisher fills `stream` per sink.
  Session tmpl = golden::golden_session_v6(Encoding::Full, std::string(), kSessionId,
                                        Delivery::OutOfBand);
  tmpl.features.unsupported_resources = {{"canvas_texture", "canvas-texture-headless"}};
  tmpl.stream = StreamInfo();
  return tmpl;
}

// The golden session's resource policy: out of band, 16 MiB payloads, the gate 2 formats.
ResourcePolicy golden_policy(std::uint64_t inline_max_bytes = 0) {
  ResourcePolicy policy;
  policy.permitted_formats = golden::kPermittedFormats;
  policy.max_payload_bytes = 16777216;
  policy.inline_max_bytes = inline_max_bytes;
  return policy;
}

Captured captured(Snapshot s) {
  Captured c;
  c.state = std::move(s);
  return c;
}

std::vector<std::uint8_t> nth_wire_write(const MemoryRecordSink &sink, std::size_t n) {
  std::size_t offset = 0;
  for (std::size_t i = 0; i < n && i < sink.writes.size(); ++i) {
    offset += sink.writes[i];
  }
  if (n >= sink.writes.size()) {
    return {};
  }
  return std::vector<std::uint8_t>(sink.bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                                   sink.bytes.begin() +
                                       static_cast<std::ptrdiff_t>(offset + sink.writes[n]));
}

bool contains(const std::vector<std::uint8_t> &bytes, const std::string &text) {
  return std::search(bytes.begin(), bytes.end(), text.begin(), text.end()) != bytes.end();
}

// Decode in file order so the predictor sees the same transaction history as a receiver.
std::vector<std::uint8_t> nth_write(const MemoryRecordSink &sink, std::size_t n) {
  auto result = nth_wire_write(sink, n);
  if (!contains(result, "\"type\":\"transaction\"")) {
    return result;
  }
  grc::rs13::Predictor predictor;
  for (std::size_t i = 2; i <= n; ++i) {
    const auto bytes = nth_wire_write(sink, i);
    if (contains(bytes, "\"type\":\"transaction\"") &&
        predictor.decode(bytes, &result) != grc::rs13::Status::Ok) {
      check(false, "decode file transaction at write " + std::to_string(i));
      return {};
    }
  }
  return result;
}

bool is_hex32(const std::string &id) {
  return id.size() == 32 && std::all_of(id.begin(), id.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

// Two states are the same exactly when their full transactions encode identically.
bool same_state(const Snapshot &a, const Snapshot &b) {
  Snapshot x = a;
  Snapshot y = b;
  x.seq = y.seq = 1;
  x.frame = y.frame = 1;
  return encode_transaction(make_full(x)) == encode_transaction(make_full(y));
}

Snapshot stamped(Snapshot s, std::uint64_t seq, std::uint64_t frame) {
  s.version = ProtocolVersion::V24;
  s.seq = seq;
  s.frame = frame;
  return s;
}

// A scripted scene driven through the mirror, one mutation set per frame:
//   1  A (100), B (101) on canvas 1 with one rect each, raised to indices 0, 1
//   2  A moves (transform only)
//   3  B freed, C (102) created on canvas 1 with a rect at index 2, A recoloured
//   4  nothing
//   5  C re-parented under A; D (103) created under A with a rect: C and D tie at index 0
//   6  D's draw index set to 1 (tie resolved), A's modulate changed
void drive_frame(Mirror *m, int frame) {
  const std::uint64_t f = static_cast<std::uint64_t>(frame);
  switch (frame) {
  case 1:
    m->canvas_item_create(100, f);
    m->canvas_item_create(101, f);
    m->set_parent(100, kRootCanvas, f);
    m->set_parent(101, kRootCanvas, f);
    m->add_rect(100, kRect, kRed, false, f);
    m->add_rect(101, kRect, kGreen, false, f);
    m->set_draw_index(100, 0, f);
    m->set_draw_index(101, 1, f);
    break;
  case 2:
    m->set_transform(100, {1, 0, 0, 1, 40, 20}, f);
    break;
  case 3:
    m->free_rid(101, f);
    m->canvas_item_create(102, f);
    m->set_parent(102, kRootCanvas, f);
    m->set_draw_index(102, 2, f);
    m->add_rect(102, kRect, kBlue, false, f);
    m->clear(100, f);
    m->add_rect(100, kRect, kBlue, true, f);
    break;
  case 4:
    break;
  case 5:
    m->set_parent(102, 100, f);
    m->set_draw_index(102, 0, f);
    m->canvas_item_create(103, f);
    m->set_parent(103, 100, f);
    m->add_rect(103, kRect, kRed, false, f);
    break;
  case 6:
    m->set_draw_index(103, 1, f);
    m->set_modulate(100, {0.5f, 0.5f, 0.5f, 1}, f);
    break;
  default:
    break;
  }
}

constexpr int kFrames = 6;

// Publishes kFrames frames of the scripted scene and returns the snapshots it fed (unstamped).
std::vector<Snapshot> publish_script(Publisher *publisher, std::uint64_t snapshot_ns = 0) {
  Mirror m;
  m.reset();
  m.set_root(kRootViewport, kRootCanvas, kIdentityXform);
  std::vector<Snapshot> fed;
  for (int frame = 1; frame <= kFrames; ++frame) {
    drive_frame(&m, frame);
    Captured s = m.snapshot(0, static_cast<std::uint64_t>(frame));
    fed.push_back(s.state);
    check(publisher->publish(s, static_cast<std::uint64_t>(frame), snapshot_ns),
          "publish frame " + std::to_string(frame));
  }
  return fed;
}

// ------------------------------------------------------------------------------------------ start

void test_start_two_sinks() {
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  Publisher publisher(&full, &patch, SabotageConfig(), golden_policy());
  const Session tmpl = make_template();
  check(publisher.start(tmpl), "start() with two sinks");

  const Session &fs = publisher.session(Encoding::Full);
  const Session &ps = publisher.session(Encoding::Patch);
  check(fs.session_id == kSessionId && ps.session_id == kSessionId,
        "both sinks carry the template's session_id");
  check(is_hex32(fs.stream.stream_id) && is_hex32(ps.stream.stream_id),
        "each stream_id is 32 lowercase hex");
  check(fs.stream.stream_id != ps.stream.stream_id, "each sink has its own stream_id");
  check(fs.stream.encoding == Encoding::Full && ps.stream.encoding == Encoding::Patch,
        "encodings full / patch");
  check(fs.stream.transport == Transport::File && ps.stream.transport == Transport::File &&
            !fs.stream.has_connection && !ps.stream.has_connection,
        "transport file, connection null");

  const std::vector<std::uint8_t> magic_bytes = magic(ProtocolVersion::V24);
  check(magic_bytes.size() == 8 && magic_bytes[3] == 'O', "the protocol 24 magic is GRSO");
  check(nth_write(full, 0) == magic_bytes && nth_write(patch, 0) == magic_bytes,
        "both sinks start with the protocol 24 magic");

  Session expected_full = tmpl;
  expected_full.stream.stream_id = fs.stream.stream_id;
  expected_full.stream.encoding = Encoding::Full;
  Session expected_patch = tmpl;
  expected_patch.stream.stream_id = ps.stream.stream_id;
  expected_patch.stream.encoding = Encoding::Patch;
  check(nth_write(full, 1) == encode_session(expected_full),
        "the full sink's session record is the template with its own stream");
  check(nth_write(patch, 1) == encode_session(expected_patch),
        "the patch sink's session record is the template with its own stream");
  check(contains(nth_write(full, 1), "\"encoding\":\"full\"") &&
            contains(nth_write(patch, 1), "\"encoding\":\"patch\""),
        "the session records say encoding full / patch");
  check(full.flush_count == 1 && patch.flush_count == 1, "one flush per sink at start");
}

void test_sink_presence() {
  {
    Publisher publisher(nullptr, nullptr);
    check(!publisher.start(make_template()), "start() with no sink fails");
  }
  {
    MemoryRecordSink full;
    full.open("memory://full-only");
    Publisher publisher(&full, nullptr);
    check(publisher.start(make_template()), "full sink only");
    check(publisher.last_published() == nullptr, "no last_published() before the first publish");
    const std::vector<Snapshot> fed_full = publish_script(&publisher);
    // The live adapter (G1c2) delivers the same published copy, kept even without a patch sink.
    const Captured *last = publisher.last_published();
    check(last != nullptr && last->state.seq == kFrames &&
              encode_transaction(make_full(last->state)) ==
                  encode_transaction(
                      make_full(stamped(fed_full.back(), kFrames, last->state.frame))),
          "last_published() is the last published copy, seq and frame stamped");
    check(publisher.finish(EndReason::Shutdown), "finish full only");
    check(publisher.has_sink(Encoding::Full) && !publisher.has_sink(Encoding::Patch),
          "has_sink full only");
    check(publisher.transactions(Encoding::Full) == kFrames, "full-only transactions");
    check(full.writes.size() == 2 + kFrames + 1, "magic, session, transactions, end");
  }
  {
    MemoryRecordSink patch;
    patch.open("memory://patch-only");
    Publisher publisher(nullptr, &patch);
    check(publisher.start(make_template()), "patch sink only");
    const std::vector<Snapshot> fed = publish_script(&publisher);
    check(publisher.finish(EndReason::Disarm), "finish patch only");
    check(publisher.transactions(Encoding::Patch) == kFrames &&
              publisher.stats(Encoding::Patch).full_transactions == 1 &&
              publisher.stats(Encoding::Patch).patch_transactions == kFrames - 1,
          "a patch-only publisher still diffs (it keeps its own base)");
    check(nth_write(patch, 3) ==
              encode_transaction(make_patch(stamped(fed[0], 1, 1), stamped(fed[1], 2, 2))),
          "patch-only seq 2 is the patch from seq 1");
  }
}

// ----------------------------------------------------------------------------- full / patch chain

void test_full_and_patch_chain() {
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  Publisher publisher(&full, &patch);
  publisher.start(make_template());
  const std::vector<Snapshot> fed = publish_script(&publisher, 7);

  check(publisher.transactions(Encoding::Full) == kFrames &&
            publisher.transactions(Encoding::Patch) == kFrames,
        "both sinks advance together");

  Snapshot resolved;
  for (int i = 0; i < kFrames; ++i) {
    const std::uint64_t seq = static_cast<std::uint64_t>(i + 1);
    const Snapshot expected = stamped(fed[static_cast<std::size_t>(i)], seq, seq);
    const std::vector<std::uint8_t> full_bytes = nth_write(full, 2 + static_cast<std::size_t>(i));
    const std::vector<std::uint8_t> patch_bytes =
        nth_write(patch, 2 + static_cast<std::size_t>(i));
    const std::string at = " (seq " + std::to_string(seq) + ")";

    check(full_bytes == encode_transaction(make_full(expected)),
          "the full sink writes make_full(snapshot) every frame" + at);
    check(contains(full_bytes, "\"encoding\":\"full\",\"base_seq\":null"),
          "every full-sink transaction is full" + at);

    Transaction txn;
    if (i == 0) {
      txn = make_full(expected);
      check(contains(patch_bytes, "\"encoding\":\"full\",\"base_seq\":null"),
            "the patch sink's first transaction is full");
    } else {
      const Snapshot base = stamped(fed[static_cast<std::size_t>(i - 1)], seq - 1, seq - 1);
      txn = make_patch(base, expected);
      check(txn.base_seq.has_value() && *txn.base_seq == seq - 1, "base_seq = seq - 1" + at);
      check(contains(patch_bytes, "\"encoding\":\"patch\",\"base_seq\":" + std::to_string(seq - 1)),
            "the patch record says encoding patch, base_seq seq - 1" + at);
    }
    check(patch_bytes == encode_transaction(txn),
          "the patch sink writes make_full first, then make_patch(previous, snapshot)" + at);
    resolved = resolve(resolved, txn);
    check(same_state(resolved, expected),
          "resolving the patch chain equals the published full snapshot" + at);
  }

  // Frame 4 changed nothing: an empty patch (render-stream.md "Transaction record").
  const Transaction unchanged = make_patch(stamped(fed[2], 3, 3), stamped(fed[3], 4, 4));
  check(unchanged.items.empty() && unchanged.canvases.empty() && unchanged.removed_items.empty() &&
            unchanged.removed_canvases.empty(),
        "an unchanged frame is an empty patch");
  check(nth_write(patch, 2 + 3) == encode_transaction(unchanged), "and that is what was written");
  // Frame 2 moved A only: one item entry, commands null.
  const Transaction moved = make_patch(stamped(fed[0], 1, 1), stamped(fed[1], 2, 2));
  check(moved.items.size() == 1 && moved.items[0].commands_null, "a transform-only patch");
  // Frame 5's tie is in the mirror's unsupported list and so on both sinks.
  check(contains(nth_write(full, 2 + 4), "\"reason\":\"draw-index-tie\"") &&
            contains(nth_write(patch, 2 + 4), "\"reason\":\"draw-index-tie\""),
        "the mirror's draw-index-tie entry reaches both sinks");
  check(!contains(nth_write(patch, 2 + 5), "draw-index-tie"), "and is gone once resolved");

  check(publisher.finish(EndReason::Shutdown), "finish()");
  check(full.was_closed && patch.was_closed, "finish() closes both sinks");
  check(publisher.finish(EndReason::Shutdown) && full.writes.size() == 2 + kFrames + 1,
        "a second finish() writes nothing");
}

// ----------------------------------------------------------------------------- stats

void check_stats(const MemoryRecordSink &sink, const Publisher &publisher, Encoding encoding,
                 std::uint64_t snapshot_ns_each) {
  const std::string name = encoding == Encoding::Full ? "full" : "patch";
  const EndStats &stats = publisher.stats(encoding);
  const std::size_t n = sink.writes.size();
  check(n == 2 + kFrames + 1, name + ": magic, session, one record per frame, end");
  check(stats.bytes_total == sink.bytes.size() - sink.writes[n - 1],
        name + ": bytes_total is every byte written minus the end record (magic included)");
  std::uint64_t max_record = 0;
  for (std::size_t i = 1; i + 1 < n; ++i) {
    max_record = std::max<std::uint64_t>(max_record, sink.writes[i]);
  }
  check(stats.max_record_bytes == max_record,
        name + ": max_record_bytes over the session and transaction records");
  check(stats.snapshot_ns_total == snapshot_ns_each * kFrames,
        name + ": snapshot_ns_total sums the shared copy time");
  check(stats.full_transactions + stats.patch_transactions == publisher.transactions(encoding),
        name + ": full + patch == transactions");
  check(sink.flush_count == 1 + kFrames + 1, name + ": one flush per record write");

  End end;
  end.transactions = publisher.transactions(encoding);
  end.reason = EndReason::Disarm;
  end.stats = stats;
  check(nth_write(sink, n - 1) == encode_end(end), name + ": the end record carries those stats");
}

void test_per_sink_stats() {
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  Publisher publisher(&full, &patch);
  publisher.start(make_template());
  publish_script(&publisher, 1000);
  publisher.finish(EndReason::Disarm);

  check_stats(full, publisher, Encoding::Full, 1000);
  check_stats(patch, publisher, Encoding::Patch, 1000);
  const EndStats &fs = publisher.stats(Encoding::Full);
  const EndStats &ps = publisher.stats(Encoding::Patch);
  check(fs.full_transactions == kFrames && fs.patch_transactions == 0,
        "full sink: every transaction full");
  check(ps.full_transactions == 1 && ps.patch_transactions == kFrames - 1,
        "patch sink: one full, then patches");
  check(fs.diff_ns_total == 0, "full sink: diff_ns_total 0");
  check(ps.diff_ns_total > 0, "patch sink: diff_ns_total measures make_patch");
  check(ps.bytes_total < fs.bytes_total, "the patch recording is smaller");
}

// ----------------------------------------------------------------------------- sabotage

// One top-level item with one rect whose origin.x is `x` (rs0_codec_test's publisher fixture).
Snapshot one_item(float x) {
  Snapshot s;
  CanvasState root;
  root.id = kRootCanvasId;
  root.origin = Origin::RootQuery;
  root.role = CanvasRole::Root;
  root.attached = true;
  root.items = {1};
  ItemState it;
  it.id = 1;
  it.parent = {ParentKind::Canvas, kRootCanvasId};
  it.xform = {1, 0, 0, 1, x, 0};
  Command c;
  c.rect = kRect;
  c.color = kRed;
  it.commands.push_back(c);
  it.content_version = 1;
  s.canvases = {root};
  s.items = {it};
  return s;
}

void test_freeze_frame() {
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  SabotageConfig sabotage;
  sabotage.kind = SabotageKind::FreezeFrame;
  sabotage.frame = 3;
  Publisher publisher(&full, &patch, sabotage);
  publisher.start(make_template());
  const float xs[] = {10.0f, 20.0f, 30.0f, 40.0f};
  for (std::uint64_t f = 1; f <= 4; ++f) {
    check(publisher.publish(captured(one_item(xs[f - 1])), f, 0), "freeze: publish");
  }
  // Frames 3 and 4 republish frame 2's content with a fresh seq/frame, on both sinks.
  for (std::uint64_t f = 1; f <= 4; ++f) {
    const Snapshot expected = stamped(one_item(f >= 3 ? xs[1] : xs[f - 1]), f, f);
    check(nth_write(full, 1 + f) == encode_transaction(make_full(expected)),
          "freeze: full sink frame " + std::to_string(f));
    if (f >= 2) {
      const Snapshot base = stamped(one_item(f - 1 >= 3 ? xs[1] : xs[f - 2]), f - 1, f - 1);
      check(nth_write(patch, 1 + f) == encode_transaction(make_patch(base, expected)),
            "freeze: patch sink frame " + std::to_string(f));
    }
  }
  check(make_patch(stamped(one_item(xs[1]), 3, 3), stamped(one_item(xs[1]), 4, 4)).items.empty(),
        "freeze: frozen frames are empty patches");
}

void test_perturb_transform() {
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  SabotageConfig sabotage;
  sabotage.kind = SabotageKind::PerturbTransform;
  sabotage.frame = 3;
  Publisher publisher(&full, &patch, sabotage);
  publisher.start(make_template());
  for (std::uint64_t f = 1; f <= 3; ++f) {
    publisher.publish(captured(one_item(static_cast<float>(f) * 10.0f)), f, 0);
  }
  Snapshot perturbed = stamped(one_item(30.0f), 3, 3);
  perturbed.items.mut(0).xform[4] += 1.0f;  // origin.x, from frame 3 on
  check(nth_write(full, 2) == encode_transaction(make_full(stamped(one_item(10.0f), 1, 1))) &&
            nth_write(full, 3) == encode_transaction(make_full(stamped(one_item(20.0f), 2, 2))),
        "perturb: frames before F unperturbed");
  check(nth_write(full, 4) == encode_transaction(make_full(perturbed)),
        "perturb: frame F origin.x shifted by +1.0 (full sink)");
  check(nth_write(patch, 4) ==
            encode_transaction(make_patch(stamped(one_item(20.0f), 2, 2), perturbed)),
        "perturb: the patch sink publishes the same perturbed copy");
}

void test_patch_drop_item() {
  constexpr std::uint64_t kDropFrame = 5;  // C re-parented and D created: several entries
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  SabotageConfig sabotage;
  sabotage.kind = SabotageKind::PatchDropItem;
  sabotage.frame = kDropFrame;
  Publisher publisher(&full, &patch, sabotage);
  publisher.start(make_template());
  const std::vector<Snapshot> fed = publish_script(&publisher);

  for (int i = 0; i < kFrames; ++i) {
    const std::uint64_t seq = static_cast<std::uint64_t>(i + 1);
    const Snapshot expected = stamped(fed[static_cast<std::size_t>(i)], seq, seq);
    const std::string at = " (frame " + std::to_string(seq) + ")";
    check(nth_write(full, 1 + seq) == encode_transaction(make_full(expected)),
          "patch-drop-item: the full sink is untouched" + at);
    Transaction txn = i == 0 ? make_full(expected)
                             : make_patch(stamped(fed[static_cast<std::size_t>(i - 1)], seq - 1,
                                                  seq - 1),
                                          expected);
    if (seq == kDropFrame) {
      check(txn.items.size() >= 2, "the drop frame's patch has several item entries");
      std::uint32_t highest = 0;
      for (const ItemEntry &e : txn.items) {
        highest = std::max(highest, e.state.id);
      }
      check(txn.items.back().state.id == highest, "the last entry is the highest id");
      check(highest == 4, "D (id 4) is the highest-id entry");
      txn.items.pop_back();
      check(nth_write(patch, 1 + seq) == encode_transaction(txn),
            "patch-drop-item: exactly the highest-id entry is left out at that frame");
    } else {
      check(nth_write(patch, 1 + seq) == encode_transaction(txn),
            "patch-drop-item: every other frame is the true patch" + at);
    }
  }
  // Frame 6 changes D (draw index), so the true diff carries D again; frame 6's patch is
  // against the true frame-5 snapshot, not the sabotaged transaction.
  const Transaction after = make_patch(stamped(fed[4], 5, 5), stamped(fed[5], 6, 6));
  bool has_d = false;
  for (const ItemEntry &e : after.items) {
    has_d = has_d || e.state.id == 4;
  }
  check(has_d, "the next patch is diffed against the true published snapshot");

  // A drop frame whose patch has no item entries drops nothing.
  MemoryRecordSink p2;
  p2.open("memory://patch-empty-drop");
  SabotageConfig empty_drop;
  empty_drop.kind = SabotageKind::PatchDropItem;
  empty_drop.frame = 4;  // frame 4 changes nothing
  Publisher publisher2(nullptr, &p2, empty_drop);
  publisher2.start(make_template());
  const std::vector<Snapshot> fed2 = publish_script(&publisher2);
  check(nth_write(p2, 1 + 4) ==
            encode_transaction(make_patch(stamped(fed2[2], 3, 3), stamped(fed2[3], 4, 4))),
        "patch-drop-item on an empty patch writes the empty patch");
}

// ----------------------------------------------------------------------------- parsing etc.

void test_parse_sabotage() {
  struct Case {
    const char *kind;
    const char *frame;
    const char *op;
    bool ok;
    SabotageKind expect;
    std::uint64_t expect_frame;
    const char *what;
  };
  const Case cases[] = {
      {nullptr, nullptr, nullptr, true, SabotageKind::None, 21, "unset kind: none"},
      {nullptr, "abc", "free", true, SabotageKind::None, 21, "unset kind ignores frame and op"},
      {"freeze-frame", nullptr, nullptr, true, SabotageKind::FreezeFrame, 21, "freeze-frame @21"},
      {"freeze-frame", "5", nullptr, true, SabotageKind::FreezeFrame, 5, "freeze-frame @5"},
      {"omit-update", "1", nullptr, true, SabotageKind::OmitUpdate, 1, "omit-update"},
      {"perturb-transform", "100", nullptr, true, SabotageKind::PerturbTransform, 100,
       "perturb-transform"},
      {"perturb-glyph", "41", nullptr, true, SabotageKind::PerturbGlyph, 41, "perturb-glyph"},
      {"perturb-vertex", "21", nullptr, true, SabotageKind::PerturbVertex, 21, "perturb-vertex"},
      {"perturb-vertex", "21", "canvas_item_add_line", false, SabotageKind::None, 0,
       "perturb-vertex with an op"},
      {"perturb-glyph", "41", "canvas_item_add_rect", false, SabotageKind::None, 0,
       "perturb-glyph with an op"},
      {"patch-drop-item", "51", nullptr, true, SabotageKind::PatchDropItem, 51, "patch-drop-item"},
      {"patch-drop-item", "51", "", true, SabotageKind::PatchDropItem, 51,
       "an empty op is no op"},
      {"omit-op", "81", "free", true, SabotageKind::OmitOp, 81, "omit-op free"},
      {"omit-op", nullptr, "canvas_item_set_visible", true, SabotageKind::OmitOp, 21,
       "omit-op canvas_item_set_visible @21"},
      {"omit-op", "81", nullptr, false, SabotageKind::None, 0, "omit-op without an op"},
      {"omit-op", "81", "", false, SabotageKind::None, 0, "omit-op with an empty op"},
      {"omit-op", "81", "Free", false, SabotageKind::None, 0, "omit-op op with uppercase"},
      {"omit-op", "81", "canvas-item", false, SabotageKind::None, 0, "omit-op op with '-'"},
      {"omit-op", "81", "free ", false, SabotageKind::None, 0, "omit-op op with a space"},
      {"freeze-frame", "5", "free", false, SabotageKind::None, 0, "op with freeze-frame"},
      {"omit-update", "5", "free", false, SabotageKind::None, 0, "op with omit-update"},
      {"patch-drop-item", "5", "free", false, SabotageKind::None, 0, "op with patch-drop-item"},
      {"drop-message", "5", nullptr, true, SabotageKind::DropMessage, 5, "drop-message @5 (live)"},
      {"ignore-credit", "480", nullptr, true, SabotageKind::IgnoreCredit, 480,
       "ignore-credit @480 (live)"},
      {"stale-coalesce", nullptr, nullptr, true, SabotageKind::StaleCoalesce, 21,
       "stale-coalesce @21 (live)"},
      {"ignore-credit", "5", "free", false, SabotageKind::None, 0, "op with ignore-credit"},
      {"stale-texture", "61", nullptr, true, SabotageKind::StaleTexture, 61, "stale-texture @61"},
      {"wrong-hash", "61", nullptr, true, SabotageKind::WrongHash, 61, "wrong-hash @61"},
      {"spurious-texture-update", "21", nullptr, true, SabotageKind::SpuriousTextureUpdate, 21,
       "spurious-texture-update @21"},
      {"wrong-hash", "61", "free", false, SabotageKind::None, 0, "op with wrong-hash"},
      {"drop-resource", "61", nullptr, true, SabotageKind::DropResource, 61,
       "drop-resource (G2c2)"},
      {"unpin", "361", nullptr, true, SabotageKind::Unpin, 361, "unpin (G2c2)"},
      {"perturb-instance", "31", nullptr, true, SabotageKind::PerturbInstance, 31,
       "perturb-instance (PM1)"},
      {"stale-buffer", "31", nullptr, true, SabotageKind::StaleBuffer, 31, "stale-buffer (PM1)"},
      {"perturb-seed", "31", nullptr, true, SabotageKind::PerturbSeed, 31, "perturb-seed (PM5)"},
      {"drop-restart", "31", nullptr, true, SabotageKind::DropRestart, 31, "drop-restart (PM5)"},
      {"not-a-real-kind", nullptr, nullptr, false, SabotageKind::None, 0, "unknown kind"},
      {"", nullptr, nullptr, false, SabotageKind::None, 0, "empty kind"},
      {"freeze-frame", "0", nullptr, false, SabotageKind::None, 0, "frame 0"},
      {"freeze-frame", "-3", nullptr, false, SabotageKind::None, 0, "negative frame"},
      {"freeze-frame", "+3", nullptr, false, SabotageKind::None, 0, "frame with '+'"},
      {"freeze-frame", "abc", nullptr, false, SabotageKind::None, 0, "non-numeric frame"},
      {"freeze-frame", "", nullptr, false, SabotageKind::None, 0, "empty frame"},
      {"freeze-frame", "3.5", nullptr, false, SabotageKind::None, 0, "fractional frame"},
      {"omit-op", "x", "free", false, SabotageKind::None, 0, "omit-op with a bad frame"},
  };
  for (const Case &c : cases) {
    const ParseResult r = parse_sabotage(c.kind, c.frame, c.op);
    const std::string what = std::string("parse_sabotage: ") + c.what;
    check(r.ok == c.ok, what + (c.ok ? " accepted" : " refused"));
    if (c.ok && r.ok) {
      check(r.config.kind == c.expect && r.config.frame == c.expect_frame, what + " (values)");
      const bool omit_op = c.expect == SabotageKind::OmitOp;
      check(omit_op ? r.config.op == c.op : r.config.op.empty(), what + " (op)");
    }
    if (!c.ok) {
      check(!r.error.empty(), what + " (error text)");
    }
  }
}

void test_generate_id() {
  const std::string a = generate_id();
  const std::string b = generate_id();
  check(is_hex32(a) && is_hex32(b), "generate_id() is 32 lowercase hex");
  check(a != b, "two generate_id() calls differ");
}

void test_immediate_geometry() {
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  Publisher publisher(&full, &patch, SabotageConfig(), golden_policy());
  Session tmpl = make_template();
  check(publisher.start(tmpl), "start() for immediate geometry");
  check(contains(nth_write(full, 1), "\"protocol\":\"render-stream/24\"") &&
            contains(nth_write(full, 1), "\"payloads\":[\"render-stream-mesh/1\"") &&
            contains(nth_write(full, 1), "\"add_msdf_texture_rect_region\""),
        "the session declares protocol 24, mesh payloads and MSDF draws");
  Mirror m;
  m.reset();
  m.set_root(0x1000, 0x2000, kIdentityXform);
  m.canvas_item_create(100, 1);
  m.set_parent(100, 0x2000, 1);
  m.add_set_transform(100, {2, 0, 0, 2, 4, 0}, 1);
  m.add_triangle_array(100, {0, 1, 2}, {{0, 0}, {8, 0}, {0, 8}}, {{1, 0, 0, 1}}, {}, false, 0, -1,
                       1);
  m.add_clip_ignore(100, true, 1);
  check(publisher.publish(m.snapshot(0, 1), 1, 0), "a snapshot with immediate geometry publishes");
  const std::vector<std::uint8_t> txn = nth_write(full, 2);
  check(contains(txn, "\"op\":\"add_set_transform\"") &&
            contains(txn, "\"op\":\"add_triangle_array\"") &&
            contains(txn, "\"op\":\"add_clip_ignore\",\"ignore\":true") &&
            contains(txn, "\"cmd_i32\"") && contains(txn, "\"meshes\":[]"),
        "the transaction carries the draw commands, cmd_i32 and an empty mesh table");
}

void test_resources_info() {
  const ResourcesInfo oob = resources_info(golden_policy(0), Fetch::Directory);
  check(oob.delivery == Delivery::OutOfBand && oob.fetch == Fetch::Directory &&
            !oob.has_http_path && oob.auth == Auth::None,
        "inline_max 0: out-of-band, directory");
  const ResourcesInfo mixed = resources_info(golden_policy(4096), Fetch::Directory);
  check(mixed.delivery == Delivery::Mixed && mixed.fetch == Fetch::Directory,
        "0 < inline_max < max_payload: mixed");
  const ResourcesInfo all_inline = resources_info(golden_policy(16777216), Fetch::Http);
  check(all_inline.delivery == Delivery::Inline && all_inline.fetch == Fetch::None &&
            !all_inline.has_http_path,
        "inline_max >= max_payload: inline, fetch none (no http path advertised)");
  const ResourcesInfo http = resources_info(golden_policy(0), Fetch::Http);
  check(http.fetch == Fetch::Http && http.has_http_path && http.http_path == "/resources/sha256/",
        "an out-of-band live stream advertises the http path");
  Session expected = golden::golden_session(Encoding::Full, std::string(32, '1'), kSessionId,
                                            Delivery::OutOfBand);
  Session built = expected;
  built.resources = oob;
  check(encode_session(built) == encode_session(expected),
        "the golden out-of-band session's resources object, byte for byte");
}

// ----------------------------------------------------------------------------- resources (G2b2)

grc::rs::PayloadCopy texture_copy(std::int64_t w, std::int64_t h, std::uint8_t value,
                                  grc::rs::PayloadPtr *bytes) {
  const std::vector<std::uint8_t> data(static_cast<std::size_t>(w * h * 4), value);
  grc::rs::PayloadCopy copy;
  copy.status = "ok";
  copy.format = 5;
  copy.width = w;
  copy.height = h;
  copy.mipmaps_known = true;
  copy.mipmaps = false;
  copy.data_bytes = static_cast<std::int64_t>(data.size());
  auto payload = std::make_shared<grc::rs::PayloadBytes>(
      grc::rs::encode_payload(5, w, h, false, data.data(), data.size()));
  copy.payload_bytes = static_cast<std::int64_t>(payload->size());
  copy.hash = grc::sha256_hex(payload->data(), payload->size());
  *bytes = payload;
  return copy;
}

// A textured scene: frame 1 creates A (4x4, 10s) and a 2x2 B (20s) drawn by one item each; frame
// 2 moves the A drawer (transform only); frame 3 updates A to 30s; frame 4 creates C (8x8) and
// draws it; frame 5 changes nothing.
struct TextureScene {
  Mirror m;
  std::string hash_a0, hash_a1, hash_b, hash_c;
  std::uint64_t bytes_a0 = 0, bytes_b = 0;

  TextureScene() {
    m.reset();
    m.set_root(kRootViewport, kRootCanvas, kIdentityXform);
  }
  Captured frame(int f) {
    const std::uint64_t u = static_cast<std::uint64_t>(f);
    grc::rs::PayloadPtr bytes;
    if (f == 1) {
      auto a = texture_copy(4, 4, 10, &bytes);
      hash_a0 = a.hash;
      bytes_a0 = bytes->size();
      m.texture_2d_create(500, a, bytes, u);
      auto b = texture_copy(2, 2, 20, &bytes);
      hash_b = b.hash;
      bytes_b = bytes->size();
      m.texture_2d_create(501, b, bytes, u);
      m.canvas_item_create(100, u);
      m.set_parent(100, kRootCanvas, u);
      m.add_texture_rect(100, kRect, 500, false, kRed, false, u);
      m.canvas_item_create(101, u);
      m.set_parent(101, kRootCanvas, u);
      m.set_draw_index(101, 1, u);
      m.add_texture_rect(101, kRect, 501, false, kRed, false, u);
    } else if (f == 2) {
      m.set_transform(100, {1, 0, 0, 1, 8, 0}, u);
    } else if (f == 3) {
      auto a1 = texture_copy(4, 4, 30, &bytes);
      hash_a1 = a1.hash;
      m.texture_2d_update(500, a1, bytes, 0, u);
    } else if (f == 4) {
      auto c = texture_copy(8, 8, 40, &bytes);
      hash_c = c.hash;
      m.texture_2d_create(502, c, bytes, u);
      m.add_texture_rect(101, kRect, 502, false, kRed, false, u);
    }
    return m.snapshot(0, u);
  }
};

std::string tmp_dir(const std::string &name) {
  const std::string dir = std::string(GRC_TEST_TMP_DIR) + "/" + name;
  check(grc::test::remove_tree(dir), "clean " + dir);
  return dir;
}

std::vector<std::uint8_t> read_bytes(const std::string &path) {
  std::ifstream in(grc::rs::fs_path(path), std::ios::binary);
  return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
}

std::string read_text(const std::string &path) {
  std::ifstream in(grc::rs::fs_path(path));
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

void test_tmp_dir_cleanup() {
  const std::string name = "évidence'á/ñ";
  const std::string dir = tmp_dir(name);
  check(grc::rs::make_directories(dir), "create a quoted non-ASCII temp directory");
  {
    std::ofstream out(grc::rs::fs_path(dir + "/marker.json"));
    out << "{}\n";
    check(out.good(), "write a marker in the temp directory");
  }
  check(read_text(dir + "/marker.json") == "{}\n", "read the temp directory marker");
  tmp_dir(name);
  check(!std::filesystem::exists(grc::rs::fs_path(dir)), "remove the temp directory recursively");
}

std::string sha_of(const std::vector<std::uint8_t> &bytes) {
  return grc::sha256_hex(bytes.data(), bytes.size());
}

void test_uastc_hint_file_store() {
  struct HintSink : MemoryRecordSink {
    std::string map_path;
    std::vector<std::uint8_t> map_at_hint;

    bool write(const std::vector<std::uint8_t> &bytes) override {
      if (contains(bytes, "\"type\":\"resource_hint\"")) {
        map_at_hint = read_bytes(map_path);
      }
      return MemoryRecordSink::write(bytes);
    }
  };

  const std::string fixtures = std::string(GRC_GOLDEN24_DIR) + "/sha256/";
  const auto decoded = read_bytes(fixtures + "71b311777cc9812b1443591ca77bc8a8186b5269adc10fca7aff5c4818f9e510.grt");
  const auto ktx2 = read_bytes(fixtures + "75fbf2c59e1204746839864e287467d049762bfbefd43add6a4eb2b7a1bd2203.ktx2");
  check(!decoded.empty() && !ktx2.empty(), "read /24 texture fixtures");
  const std::vector<std::uint8_t> rgba(4 * 4 * 4, 255);
  const auto opacity = grc::rs::encode_opacity(4, 4, rgba.data(), rgba.size(), 4, 3);

  TextureVariant variant;
  variant.encoding = VariantEncoding::Uastc;
  variant.hash = sha_of(ktx2);
  variant.payload_bytes = ktx2.size();
  variant.has_params = true;
  variant.params = "basisu-1.60/uastc-l1/zstd6/linear";
  variant.opacity_hash = sha_of(opacity);
  variant.opacity_payload_bytes = opacity.size();

  const auto payload = [](const std::vector<std::uint8_t> &bytes) {
    return std::make_shared<grc::rs::PayloadBytes>(bytes.begin(), bytes.end());
  };
  grc::rs::hints::Entry entry;
  entry.hint.hash = sha_of(decoded);
  entry.hint.format = "RGBA8";
  entry.hint.width = 4;
  entry.hint.height = 4;
  entry.hint.payload_bytes = decoded.size();
  entry.hint.variants = {variant};
  entry.body = payload(decoded);
  entry.variant_bodies = {{variant.hash, payload(ktx2)}, {variant.opacity_hash, payload(opacity)}};

  const std::string dir = tmp_dir("uastc-hint");
  grc::rs::FileWriter writer;
  grc::rs::ResourceStore store;
  std::string error;
  check(store.open(dir, &error), "open hint store: " + error);
  store.set_writer(&writer);
  HintSink full;
  full.map_path = dir + "/sha256/" + variant.opacity_hash + ".gom1";
  full.open("memory://full");
  MemoryRecordSink patch;
  patch.open("memory://patch");
  Publisher publisher(&full, &patch, SabotageConfig(), golden_policy(opacity.size()), &store);
  publisher.set_former(&writer);
  Session session = make_template();
  check(publisher.start(session), "start UASTC file hint recording");

  entry.hint.wire_version = ProtocolVersion::V24;
  const auto record =
      std::make_shared<const std::vector<std::uint8_t>>(encode_resource_hint(entry.hint));
  grc::rs::hints::Diff diff;
  diff.records.push_back(record);
  diff.hinted.push_back(&entry);
  publisher.add_hint_records(std::move(diff), 1,
      [](grc::rs::ResourceStore::Put put, const std::string &why) {
        check(put == grc::rs::ResourceStore::Put::Stored, "store hinted body: " + why);
      });
  check(publisher.publish(Captured(), 1, 0), "publish a frame without the hinted texture");
  check(writer.drain(&error), "write the hinted bodies and records: " + error);
  check(read_bytes(dir + "/sha256/" + entry.hint.hash + ".grt") == decoded &&
            read_bytes(dir + "/sha256/" + variant.hash + ".ktx2") == ktx2,
        "the file sink stores the decoded and UASTC bodies");
  check(full.map_at_hint == opacity,
        "the file sink can read the UASTC opacity body when it writes the hint");
  const auto hint = nth_write(full, 3);
  check(hint == *record && contains(hint, variant.opacity_hash),
        "published file hint references the stored opacity map");

  Captured frame;
  TextureEntry image;
  image.id = 1;
  image.has_hash = image.has_format = true;
  image.hash = entry.hint.hash;
  image.payload_bytes = decoded.size();
  image.format = entry.hint.format;
  image.width = image.height = 4;
  image.variants = {variant};
  frame.state.textures.push_back(image);
  frame.payloads.set(image.hash, entry.body);
  for (const auto &body : entry.variant_bodies) frame.payloads.set(body.first, body.second);
  check(publisher.publish(frame, 2, 0) && publisher.publish(frame, 3, 0),
        "publish the hinted texture twice");
  check(writer.drain(&error), "write the UASTC proof and transactions");
  const auto proof = encode_resource({variant.opacity_hash, opacity});
  check(nth_wire_write(full, 4) == proof && nth_wire_write(patch, 4) == proof &&
            publisher.stats(Encoding::Full).resource_records == 1 &&
            publisher.stats(Encoding::Patch).resource_records == 1,
        "both file sinks carry the proof once, just before the first transaction naming it");
  publisher.finish(EndReason::Shutdown);
}

// A stream with hints and no two textures of one hash that disagree keeps its bytes: the digest of
// every record of a fixed sequence, pinned from the publisher before it judged hints at all. Only
// the random stream ids and the end record's measured times are left out. Re-pin it only with a
// deliberate change to what these records say.
void test_file_hint_bytes_unchanged() {
  const std::string dir = tmp_dir("hint-bytes");
  grc::rs::ResourceStore store;
  std::string error;
  check(store.open(dir, &error), "open the hint store: " + error);
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  Publisher publisher(&full, &patch, SabotageConfig(), golden_policy(16), &store);
  check(publisher.start(make_template()), "start the pinned hint recording");
  const auto hash = [](int n) { return std::string(64, static_cast<char>('0' + n)); };
  const auto image = [&hash](int n, const char *source, std::size_t bytes) {
    TextureEntry entry;
    entry.id = static_cast<std::uint32_t>(n);
    entry.has_hash = entry.has_format = true;
    entry.hash = hash(n);
    entry.format = "RGBA8";
    entry.has_source_format = source != nullptr;
    if (source != nullptr) entry.source_format = source;
    entry.width = entry.height = 4;
    entry.payload_bytes = bytes;
    return entry;
  };
  const auto queue = [&](const std::vector<int> &unhinted, const std::vector<TextureEntry> &hinted) {
    grc::rs::hints::Diff diff;
    std::vector<grc::rs::hints::Entry> entries(hinted.size());
    for (const int n : unhinted) {
      diff.records.push_back(
          std::make_shared<const std::vector<std::uint8_t>>(encode_resource_unhint(hash(n))));
      diff.unhinted.push_back(hash(n));
    }
    for (std::size_t i = 0; i < hinted.size(); ++i) {
      ResourceHint &hint = entries[i].hint;
      hint.hash = hinted[i].hash;
      hint.format = hinted[i].format;
      hint.has_source_format = hinted[i].has_source_format;
      hint.source_format = hinted[i].source_format;
      hint.width = hinted[i].width;
      hint.height = hinted[i].height;
      hint.payload_bytes = hinted[i].payload_bytes;
      hint.priority = hinted[i].id;
      diff.records.push_back(
          std::make_shared<const std::vector<std::uint8_t>>(encode_resource_hint(hint)));
      diff.hinted.push_back(&entries[i]);
    }
    publisher.add_hint_records(std::move(diff), 1,
                               [](grc::rs::ResourceStore::Put, const std::string &) {});
  };
  std::uint64_t n = 0;
  const auto publish = [&](const std::vector<TextureEntry> &images) {
    Captured frame;
    for (const TextureEntry &entry : images) {
      frame.state.textures.push_back(entry);
      frame.payloads.set(entry.hash, std::make_shared<grc::rs::PayloadBytes>(
                                         static_cast<std::size_t>(entry.payload_bytes),
                                         static_cast<std::uint8_t>(entry.id)));
    }
    ++n;
    check(publisher.publish(std::move(frame), n, 0), "publish pinned frame " + std::to_string(n));
  };
  const TextureEntry first = image(1, "DXT5", 64);
  const TextureEntry second = image(2, nullptr, 64);
  const TextureEntry inline_one = image(3, nullptr, 8);
  queue({}, {first, second});
  publish({});
  publish({first, inline_one});
  queue({2}, {});
  queue({}, {image(4, nullptr, 64)});
  publish({first, inline_one});
  queue({1}, {});  // the entry leaves while the state still names it
  publish({first, second});
  queue({}, {second});  // and a hint of a texture the state already holds
  publish({second});
  check(publisher.finish(EndReason::Shutdown), "finish the pinned hint recording");
  std::string all;
  for (const MemoryRecordSink *sink : {&full, &patch}) {
    for (std::size_t i = 0; i < sink->writes.size(); ++i) {
      const std::vector<std::uint8_t> bytes = nth_wire_write(*sink, i);
      std::string record(bytes.begin(), bytes.end());
      if (const auto at = record.find("\"stream_id\":\""); at != std::string::npos) {
        record.replace(at + 13, 32, 32, '0');
      }
      if (record.find("\"type\":\"end\"") != std::string::npos) {
        record.erase(0, record.find('{'));
        for (const char *key :
             {"\"encode_ns_total\":", "\"snapshot_ns_total\":", "\"diff_ns_total\":"}) {
          const auto at = record.find(key);
          check(at != std::string::npos, std::string("the end record has ") + key);
          if (at == std::string::npos) continue;
          const auto from = at + std::strlen(key);
          record.erase(from, record.find_first_not_of("0123456789", from) - from);
        }
      }
      all += std::to_string(record.size()) + ":" + record;
    }
  }
  const std::string digest = sha_of(std::vector<std::uint8_t>(all.begin(), all.end()));
  check(digest == "976f51fa815e3bdbecc181df8b5289ea4b81595f3e4121e87719b28b9252a3a6", "the pinned hint recording's records: " + digest);
}

// Textures with equal decoded bytes share a hash and may differ in what a resource_hint states. A
// recording must never have a hint in force that disagrees with a texture its state holds
// (render-stream.md "Resource hint and unhint records"; both decoders refuse it, `hint-meta`). The
// hint records are fed by hand, as the frame callback's diffs are: this test links no rs_hints.cpp.
struct HintFile {
  grc::rs::ResourceStore store;
  MemoryRecordSink full;
  MemoryRecordSink patch;
  std::unique_ptr<Publisher> publisher;
  std::size_t read = 2;  // past the magic and the session
  std::vector<std::string> events;

  explicit HintFile(const std::string &name) {
    std::string error;
    check(store.open(tmp_dir(name), &error), "open the hint store: " + error);
    full.open("memory://full");
    patch.open("memory://patch");
    publisher = std::make_unique<Publisher>(&full, &patch, SabotageConfig(), golden_policy(16),
                                            &store);
    publisher->set_hint_events(
        [this](std::uint64_t frame, const std::string &hash, const ResourceHint *hint) {
          events.push_back((hint != nullptr ? "h" : "u") +
                           std::to_string(std::stoul(hash.substr(48), nullptr, 16)) +
                           (hint != nullptr && hint->has_source_format ? "c" : "") + "@" +
                           std::to_string(frame));
        });
    check(publisher->start(make_template()), "start " + name);
  }

  std::string logged() {
    std::string out;
    for (const std::string &event : events) out += (out.empty() ? "" : " ") + event;
    events.clear();
    return out;
  }

  static std::string hash(int n) {
    char out[65];
    std::snprintf(out, sizeof out, "%064x", n);
    return out;
  }

  // One callback's diff: the unhints, then a hint of each (n, source_format).
  void queue(const std::vector<int> &unhinted,
             const std::vector<std::pair<int, const char *>> &hinted, std::uint64_t frame) {
    grc::rs::hints::Diff diff;
    std::vector<grc::rs::hints::Entry> entries(hinted.size());
    for (const int n : unhinted) {
      diff.records.push_back(
          std::make_shared<const std::vector<std::uint8_t>>(encode_resource_unhint(hash(n))));
      diff.unhinted.push_back(hash(n));
    }
    for (std::size_t i = 0; i < hinted.size(); ++i) {
      ResourceHint &hint = entries[i].hint;
      hint.hash = hash(hinted[i].first);
      hint.format = "RGBA8";
      hint.has_source_format = hinted[i].second != nullptr;
      if (hint.has_source_format) hint.source_format = hinted[i].second;
      hint.width = hint.height = 4;
      hint.payload_bytes = 64;
      diff.records.push_back(
          std::make_shared<const std::vector<std::uint8_t>>(encode_resource_hint(hint)));
      diff.hinted.push_back(&entries[i]);
    }
    publisher->add_hint_records(std::move(diff), frame,
                                [](grc::rs::ResourceStore::Put, const std::string &) {});
  }

  // A state with one image of `bytes` per (id, n, source_format).
  struct Image {
    int id;
    int n;
    const char *source;
    std::size_t bytes = 64;
  };
  static Captured state(const std::vector<Image> &images) {
    Captured frame;
    for (const Image &image : images) {
      TextureEntry entry;
      entry.id = static_cast<std::uint32_t>(image.id);
      entry.has_hash = entry.has_format = true;
      entry.hash = hash(image.n);
      entry.format = "RGBA8";
      entry.has_source_format = image.source != nullptr;
      if (entry.has_source_format) entry.source_format = image.source;
      entry.width = entry.height = 4;
      entry.payload_bytes = image.bytes;
      frame.state.textures.push_back(entry);
      frame.payloads.set(entry.hash,
                         std::make_shared<grc::rs::PayloadBytes>(image.bytes, std::uint8_t{1}));
    }
    return frame;
  }

  // What the records written since the last call are: h<n> a hint (h<n>c with a source_format),
  // u<n> an unhint, r a resource record, T a transaction.
  std::string written() {
    std::string out;
    for (; read < full.writes.size(); ++read) {
      const std::vector<std::uint8_t> bytes = nth_wire_write(full, read);
      const std::string text(bytes.begin(), bytes.end());
      std::string token = "T";
      const bool unhint = contains(bytes, "\"type\":\"resource_unhint\"");
      if (unhint || contains(bytes, "\"type\":\"resource_hint\"")) {
        const std::size_t at = text.find("\"hash\":\"") + 8;
        token = (unhint ? "u" : "h") +
                std::to_string(std::stoul(text.substr(at + 48, 16), nullptr, 16));
        if (contains(bytes, "\"source_format\":\"")) token += "c";
      } else if (contains(bytes, "\"type\":\"resource\"")) {
        token = "r";
      }
      out += (out.empty() ? "" : " ") + token;
    }
    return out;
  }

  std::string publish(const Captured &frame, std::uint64_t n) {
    check(publisher->publish(frame, n, 0), "publish frame " + std::to_string(n));
    return written();
  }
};

std::string hint_tokens(char prefix, int from, int to) {
  std::string out;
  for (int n = from; n <= to; ++n) {
    out += (out.empty() ? "" : " ") + std::string(1, prefix) + std::to_string(n);
  }
  return out;
}

void expect_records(const std::string &got, const std::string &want, const std::string &what) {
  check(got == want, what + ": wrote '" + got + "', want '" + want + "'");
}

void test_file_hint_conflict() {
  using Image = HintFile::Image;
  for (const bool compressed_first : {true, false}) {
    for (const bool first_stays : {true, false}) {
      const std::string name = std::string("file hint meta ") +
                               (compressed_first ? "compressed first" : "plain first") +
                               (first_stays ? "" : ", the hinted texture freed");
      const char *first = compressed_first ? "DXT5" : nullptr;
      const char *second = compressed_first ? nullptr : "DXT5";
      const std::string c = compressed_first ? "c" : "";
      HintFile file("hint-meta-conflict");
      file.queue({}, {{1, first}}, 1);
      expect_records(file.publish(HintFile::state({}), 1), "T h1" + c, name);
      std::vector<Image> images;
      if (first_stays) {
        images.push_back({1, 1, first});
        expect_records(file.publish(HintFile::state(images), 2), "T", name + ": agreeing");
      }
      images.push_back({2, 1, second});
      images.push_back({3, 2, nullptr, 8});  // a new inline body, so a record precedes this T
      expect_records(file.publish(HintFile::state(images), 3), "u1 r T",
                     name + ": the unhint precedes the whole sequence");
      expect_records(file.publish(HintFile::state(images), 4), "T", name + ": once");
      expect_records(file.logged(), "h1" + c + "@1 u1@3",
                     name + ": the events: a mandatory unhint has the publication's frame");
      file.queue({1}, {}, 5);  // the entry leaves; the diff still holds the hash as hinted
      expect_records(file.publish(HintFile::state(images), 5), "T",
                     name + ": the ordinary unhint is dropped");
      file.queue({}, {{1, second}}, 6);
      expect_records(file.publish(HintFile::state(images), 6),
                     first_stays ? "T" : std::string("T h1") + (compressed_first ? "" : "c"),
                     name + ": a new entry's hint goes out only when the state agrees");
    }
  }
}

// A hint that is only queued when a disagreeing state is published goes out at no time: a
// publication held back and published later, and the one at the stream's end.
void test_file_hint_pending() {
  HintFile file("hint-meta-pending");
  file.queue({}, {{1, "DXT5"}}, 5);
  expect_records(file.publish(HintFile::state({{1, 1, nullptr}}), 3), "T",
                 "file hint meta: queued after the held snapshot");
  expect_records(file.publish(HintFile::state({}), 6), "T", "file hint meta: dropped, not delayed");
  file.queue({}, {{2, "DXT5"}}, 7);
  expect_records(file.publish(HintFile::state({{2, 2, nullptr}}), 4), "T",
                 "file hint meta: a held snapshot published at the end");
  expect_records(file.logged(), "", "file hint meta: nothing that was not written is an event");
  check(file.publisher->finish(EndReason::Shutdown), "finish");
}

// Several callbacks queue records while a publication is held back: a hint, its removal and a new
// hint of the same hash, with a full ordinary allowance.
void test_file_hint_queued() {
  std::vector<std::pair<int, const char *>> allowance = {{1, nullptr}};
  for (int n = 2; n <= 64; ++n) allowance.emplace_back(n, nullptr);
  const std::string others = hint_tokens('h', 2, 64);
  for (const bool agrees_with_new : {true, false}) {
    HintFile file("hint-meta-queued");
    file.queue({}, {{1, "DXT5"}}, 1);
    file.publish(HintFile::state({}), 1);
    file.queue({1}, {}, 10);
    file.queue({}, allowance, 11);
    file.logged();
    const char *source = agrees_with_new ? nullptr : "DXT5";
    expect_records(file.publish(HintFile::state({{1, 1, source}}), 9),
                   agrees_with_new ? "u1 T h1 " + others : "T u1 " + others,
                   std::string("file hint meta: queued over a written hint, the state agrees with ") +
                       (agrees_with_new ? "the new one" : "the written one"));
    // Queued records keep their callback's frame; the mandatory unhint has the publication's.
    const std::string log = file.logged();
    check(log.rfind(agrees_with_new ? "u1@9 h1@11 h2@11" : "u1@10 h2@11", 0) == 0,
          "file hint meta: the queued events: " + log.substr(0, 30));
  }
  for (const bool agrees_with_new : {true, false}) {
    HintFile file("hint-meta-queued");
    file.queue({}, {{1, "DXT5"}}, 10);
    file.queue({1}, {}, 11);
    file.queue({}, {{1, nullptr}}, 12);
    const char *source = agrees_with_new ? nullptr : "DXT5";
    expect_records(file.publish(HintFile::state({{1, 1, source}}), 9),
                   agrees_with_new ? "T h1" : "T h1c u1",
                   std::string("file hint meta: all queued, the state agrees with ") +
                       (agrees_with_new ? "the new hint" : "the removed one"));
  }
}

// Withdrawals are extra: no callback's allowance pays for them in a file.
void test_file_hint_many() {
  std::vector<std::pair<int, const char *>> first;
  std::vector<std::pair<int, const char *>> second;
  std::vector<std::pair<int, const char *>> later;
  std::vector<HintFile::Image> images;
  for (int n = 1; n <= 64; ++n) first.emplace_back(n, "DXT5");
  for (int n = 65; n <= 70; ++n) second.emplace_back(n, "DXT5");
  for (int n = 101; n <= 164; ++n) later.emplace_back(n, nullptr);
  for (int n = 1; n <= 70; ++n) images.push_back({n, n, nullptr});
  HintFile file("hint-meta-many");
  file.queue({}, first, 1);
  file.publish(HintFile::state({}), 1);
  file.queue({}, second, 2);
  file.publish(HintFile::state({}), 2);
  file.queue({}, later, 3);
  std::string want;
  for (int n = 1; n <= 70; ++n) want += "u" + std::to_string(n) + " ";
  want += "T";
  for (int n = 101; n <= 164; ++n) want += " h" + std::to_string(n);
  expect_records(file.publish(HintFile::state(images), 3), want,
                 "file hint meta: 70 unhints ahead of the transaction, a full allowance behind it");
}

// The record types of a sink's writes after magic and session: 'r' resource, 't' transaction.
std::string record_kinds(const MemoryRecordSink &sink) {
  std::string out;
  for (std::size_t i = 2; i < sink.writes.size(); ++i) {
    const std::vector<std::uint8_t> bytes = nth_wire_write(sink, i);
    out.push_back(contains(bytes, "\"type\":\"resource\"")      ? 'r'
                  : contains(bytes, "\"type\":\"transaction\"") ? 't'
                                                                  : 'e');
  }
  return out;
}

void test_store_directory() {
  const std::string dir = tmp_dir("store");
  grc::rs::ResourceStore store;
  std::string error;
  check(store.open(dir, &error), "store opens: " + error);
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  Publisher publisher(&full, &patch, SabotageConfig(), golden_policy(0), &store);
  std::vector<std::string> events;
  publisher.set_resource_events([&events](const char *op, const std::string &hash,
                                          std::uint64_t, bool ok, std::uint64_t frame) {
    events.push_back(std::string(op) + ":" + hash.substr(0, 8) + ":" + (ok ? "ok" : "failed") +
                     "@" + std::to_string(frame));
  });
  check(publisher.start(make_template()), "start with a store");
  TextureScene scene;
  for (int f = 1; f <= 5; ++f) {
    check(publisher.publish(scene.frame(f), static_cast<std::uint64_t>(f), 0),
          "publish with a store, frame " + std::to_string(f));
  }
  publisher.finish(EndReason::Shutdown);
  check(record_kinds(full) == "ttttte" && record_kinds(patch) == "ttttte",
        "out of band: no resource record in either sink");
  check(publisher.stats(Encoding::Full).resource_records == 0, "resource_records 0");
  check(store.hashes() == 4, "the store holds every ok hash ever published (A0, B, A1, C)");
  for (const std::string &hash : {scene.hash_a0, scene.hash_b, scene.hash_a1, scene.hash_c}) {
    const std::vector<std::uint8_t> file = read_bytes(dir + "/sha256/" + hash + ".grt");
    check(!file.empty() && sha_of(file) == hash, "store file " + hash.substr(0, 8) +
                                                     " hashes to its name");
  }
  const std::string index = read_text(dir + "/index.jsonl");
  check(index.find("{\"hash\":\"" + scene.hash_a0 + "\",\"bytes\":" +
                   std::to_string(scene.bytes_a0) +
                   ",\"type\":\"texture-2d\",\"format\":\"RGBA8\",\"width\":4,\"height\":4,"
                   "\"mipmaps\":false,\"first_frame\":1}") != std::string::npos,
        "index.jsonl names hash, bytes, type (G5e), shape and first frame");
  check(index.find("\"first_frame\":3}") != std::string::npos &&
            index.find("\"first_frame\":4}") != std::string::npos,
        "later hashes are stored at their first publication");
  check(events.size() == 4 && events[0] == "store:" + scene.hash_a0.substr(0, 8) + ":ok@1",
        "one store event per stored hash");
}

// The index describes each stored body: a variant reduced to 4096 has a size of its own.
void test_resource_store_reduced_variant() {
  const std::string dir = tmp_dir("store-reduced");
  std::string error;
  grc::rs::ResourceStore store;
  check(store.open(dir, &error), "store opens: " + error);
  grc::rs2::TextureEntry entry;
  entry.width = 5380;
  entry.height = 1320;
  const auto put = [&](grc::rs2::VariantEncoding encoding, char digit) {
    grc::rs2::TextureVariant variant;
    variant.encoding = encoding;
    variant.hash = std::string(64, digit);
    variant.has_format = true;
    variant.format = "ASTC_4x4";
    const auto body = std::make_shared<const grc::rs::PayloadBytes>(16, 1);
    check(store.put_variant(entry, variant, body, 7, &error) == grc::rs::ResourceStore::Put::Stored, "stored: " + error);
  };
  put(grc::rs2::VariantEncoding::Astc, 'a');
  put(grc::rs2::VariantEncoding::Astc4096, 'c');
  store.close();
  const std::string index = read_text(dir + "/index.jsonl");
  const auto line = [](char digit, const char *shape) {
    return "{\"hash\":\"" + std::string(64, digit) + "\",\"bytes\":16,\"type\":\"texture-2d\",\"format\":\"ASTC_4x4\"," + shape;
  };
  check(index.find(line('a', "\"width\":5380,\"height\":1320,")) != std::string::npos &&
            index.find(line('c', "\"width\":4096,\"height\":1005,")) != std::string::npos,
        "each line has its body's size");
}

void test_inline_records() {
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  // A threshold between B's payload and A's: mixed delivery, so B and nothing else goes inline,
  // and the larger payloads need a store.
  TextureScene probe;
  probe.frame(1);
  const std::uint64_t threshold = probe.bytes_b;
  check(probe.bytes_b < probe.bytes_a0, "B's payload is the smaller one");
  const std::string dir = tmp_dir("inline-store");
  grc::rs::ResourceStore store;
  std::string error;
  store.open(dir, &error);
  Publisher publisher(&full, &patch, SabotageConfig(), golden_policy(threshold), &store);
  publisher.start(make_template());
  check(publisher.session(Encoding::Full).resources.delivery == Delivery::Mixed,
        "a mixed session");
  TextureScene scene;
  for (int f = 1; f <= 5; ++f) {
    publisher.publish(scene.frame(f), static_cast<std::uint64_t>(f), 0);
  }
  publisher.finish(EndReason::Shutdown);
  check(record_kinds(full) == "rttttte" && record_kinds(patch) == "rttttte",
        "each sink carries B inline once, before the first transaction naming it");
  check(publisher.stats(Encoding::Full).resource_records == 1 &&
            publisher.stats(Encoding::Full).resource_bytes == probe.bytes_b &&
            publisher.stats(Encoding::Patch).resource_records == 1,
        "per-sink resource_records/resource_bytes");
  check(store.hashes() == 4, "the store still holds every hash (mixed: the store is complete)");

  // Every payload inline: no store needed, A1 and C arrive before their first transaction.
  MemoryRecordSink f2;
  f2.open("memory://inline");
  Publisher all_inline(&f2, nullptr, SabotageConfig(), golden_policy(16777216), nullptr);
  all_inline.start(make_template());
  TextureScene scene2;
  for (int f = 1; f <= 5; ++f) {
    check(all_inline.publish(scene2.frame(f), static_cast<std::uint64_t>(f), 0),
          "inline publish without a store");
  }
  all_inline.finish(EndReason::Shutdown);
  check(record_kinds(f2) == "rrttrtrtte", "A0, B; seq 1, 2; A1; seq 3; C; seq 4, 5; end");
  const EndStats &stats = all_inline.stats(Encoding::Full);
  check(stats.bytes_total == f2.bytes.size() - f2.writes.back() &&
            stats.resource_records == 4,
        "bytes_total counts resource records; resource_records 4");
  std::uint64_t max_record = 0;
  for (std::size_t i = 1; i + 1 < f2.writes.size(); ++i) {
    max_record = std::max<std::uint64_t>(max_record, f2.writes[i]);
  }
  check(stats.max_record_bytes == max_record, "max_record_bytes includes resource records");
  check(all_inline.session(Encoding::Full).resources.fetch == Fetch::None, "inline: fetch none");

  // Out of band with no store: resource-store-missing at the first publish.
  MemoryRecordSink f3;
  f3.open("memory://missing");
  Publisher missing(&f3, nullptr, SabotageConfig(), golden_policy(0), nullptr);
  missing.start(make_template());
  TextureScene scene3;
  check(!missing.publish(scene3.frame(1), 1, 0) &&
            missing.error().rfind("resource-store-missing", 0) == 0,
        "an out-of-band payload with no store is resource-store-missing");
}

// (render-stream.md "Mesh payload"): GRM1 surface payloads share
// the texture payloads' store, inline threshold and order. Frame 1 creates mesh 1 (one surface)
// and draws it; frame 2 updates its vertices (a new payload, no redraw); frame 3 changes nothing.
// HC3: a region write that turns a surface's payload into `to`'s (same size): the whole payload,
// from byte 0 -- the mirror writes any region the hook names. The pointer is valid until the next
// call (each test passes it straight to mesh_surface_update_region).
const grc::rs::MeshRegionWrite *whole(const grc::rs::MeshSurfaceInput &to) {
  static grc::rs::MeshRegionWrite write;
  write.offset = 0;
  write.data = to.bytes->data();
  write.size = to.bytes->size();
  return &write;
}

struct MeshScene {
  Mirror m;
  std::string hash_s0, hash_s1;
  std::uint64_t bytes_s0 = 0;

  MeshScene() {
    m.reset();
    m.set_root(kRootViewport, kRootCanvas, kIdentityXform);
  }
  static grc::rs::MeshSurfaceInput surface(float x0) {
    std::vector<std::uint8_t> vertices(24, 0);
    const float xy[6] = {x0, 0, x0 + 8, 0, x0, 8};
    std::memcpy(vertices.data(), xy, sizeof(xy));
    const std::uint64_t format = grc::rs::kArrayFormatVertex | grc::rs::kArrayFlagUse2dVertices;
    grc::rs::MeshSurfaceInput input;
    auto payload = std::make_shared<grc::rs::PayloadBytes>(grc::rs::encode_payload(
        3, format, 3, 0, grc::AABB{{x0, 0, 0}, {8, 8, 0}}, grc::Vector4{0, 0, 0, 0},
        vertices.data(), vertices.size(), nullptr, 0, nullptr, 0, nullptr, 0));
    input.copy.status = "ok";
    input.copy.primitive = 3;
    input.copy.format = format;
    input.copy.vertex_count = 3;
    input.copy.index_count = 0;
    input.copy.hash = grc::sha256_hex(payload->data(), payload->size());
    input.bytes = std::move(payload);
    return input;
  }
  Captured frame(int f) {
    const std::uint64_t u = static_cast<std::uint64_t>(f);
    if (f == 1) {
      const auto s0 = surface(0);
      hash_s0 = s0.copy.hash;
      bytes_s0 = s0.bytes->size();
      m.mesh_create(600, u);
      m.mesh_add_surface(600, s0, u);
      m.canvas_item_create(100, u);
      m.set_parent(100, kRootCanvas, u);
      m.add_mesh(100, 600, kIdentityXform, kRed, 0, u);
    } else if (f == 2) {
      const auto s1 = surface(4);
      hash_s1 = s1.copy.hash;
      m.mesh_surface_update_region(600, "mesh_surface_update_vertex_region", 0, true, whole(s1), u);
    }
    return m.snapshot(0, u);
  }
};

void test_mesh_payloads() {
  // Out of band: each surface version is a .grm file named by its hash, indexed as mesh-surface.
  const std::string dir = tmp_dir("mesh-store");
  grc::rs::ResourceStore store;
  std::string error;
  check(store.open(dir, &error), "open the mesh store");
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  Publisher publisher(&full, &patch, SabotageConfig(), golden_policy(0), &store);
  publisher.start(make_template());
  MeshScene scene;
  for (int f = 1; f <= 3; ++f) {
    check(publisher.publish(scene.frame(f), static_cast<std::uint64_t>(f), 0),
          "publish a mesh frame " + std::to_string(f));
  }
  publisher.finish(EndReason::Shutdown);
  check(store.hashes() == 2, "the store holds both surface versions");
  for (const std::string &hash : {scene.hash_s0, scene.hash_s1}) {
    const std::vector<std::uint8_t> file = read_bytes(dir + "/sha256/" + hash + ".grm");
    check(!file.empty() && sha_of(file) == hash, "store file " + hash.substr(0, 8) +
                                                     ".grm hashes to its name");
  }
  const std::string index = read_text(dir + "/index.jsonl");
  check(index.find("{\"hash\":\"" + scene.hash_s0 + "\",\"bytes\":" +
                   std::to_string(scene.bytes_s0) +
                   ",\"type\":\"mesh-surface\",\"primitive\":\"triangles\",\"format\":" +
                   std::to_string(grc::rs::kArrayFormatVertex |
                                  grc::rs::kArrayFlagUse2dVertices) +
                   ",\"vertex_count\":3,\"index_count\":0,\"first_frame\":1}") !=
            std::string::npos,
        "index.jsonl: a mesh-surface line with its shape and first frame");
  check(index.find("\"first_frame\":2}") != std::string::npos,
        "the updated surface is stored at frame 2");

  // Every payload inline: each surface version travels once, before its first transaction; the
  // frame-2 patch carries only the mesh entry (no item changed).
  MemoryRecordSink inline_full;
  MemoryRecordSink inline_patch;
  inline_full.open("memory://inline-full");
  inline_patch.open("memory://inline-patch");
  Publisher all_inline(&inline_full, &inline_patch, SabotageConfig(), golden_policy(16777216),
                       nullptr);
  all_inline.start(make_template());
  MeshScene scene2;
  for (int f = 1; f <= 3; ++f) {
    check(all_inline.publish(scene2.frame(f), static_cast<std::uint64_t>(f), 0),
          "inline mesh publish " + std::to_string(f));
  }
  all_inline.finish(EndReason::Shutdown);
  check(record_kinds(inline_full) == "rtrtte" && record_kinds(inline_patch) == "rtrtte",
        "s0; seq 1; s1; seq 2; seq 3; end -- in each sink");
  const std::vector<std::uint8_t> patch2 = nth_write(inline_patch, 5);
  check(contains(patch2, "\"meshes\":[{\"id\":1,") && contains(patch2, "\"items\":[]") &&
            contains(patch2, "\"version\":3"),
        "the frame-2 patch carries the mesh entry (version 3) and no item");
}

// W11b (render-stream.md "Resource record" and "Meshes"): a /11 file sink's
// records are inline(T) \ inline(B), a returning hash is re-carried (not under keep-carried), and a
// dynamic mesh's poses take no record and no store file.
struct V11Scene {
  Mirror m;
  explicit V11Scene() {
    m.reset();
    m.set_root(kRootViewport, kRootCanvas, kIdentityXform);
    grc::rs::Mirror::V11Options o;
    m.set_v11(o);
  }
  // Mesh 600 changes every frame from 2 (dynamic at 3); mesh 601 goes s(100) -> s(200) at 5 and
  // back to s(100) at 15 (two change frames 10 apart: static).
  Captured frame(int f) {
    const std::uint64_t u = static_cast<std::uint64_t>(f);
    if (f == 1) {
      m.mesh_create(600, u);
      m.mesh_add_surface(600, MeshScene::surface(0), u);
      m.mesh_create(601, u);
      m.mesh_add_surface(601, MeshScene::surface(100), u);
      m.canvas_item_create(100, u);
      m.set_parent(100, kRootCanvas, u);
      m.add_mesh(100, 600, kIdentityXform, kRed, 0, u);
      m.canvas_item_create(101, u);
      m.set_parent(101, kRootCanvas, u);
      m.add_mesh(101, 601, kIdentityXform, kRed, 0, u);
    }
    if (f >= 2 && f <= 4) {
      const auto s = MeshScene::surface(static_cast<float>(4 * (f - 1)));
      m.mesh_surface_update_region(600, "mesh_surface_update_vertex_region", 0, true, whole(s), u);
    }
    if (f == 5 || f == 15) {
      const auto s = MeshScene::surface(f == 5 ? 200.0f : 100.0f);
      m.mesh_surface_update_region(601, "mesh_surface_update_vertex_region", 0, true, whole(s), u);
    }
    // Every item redraws identically every frame (WB): content_version must not move.
    m.clear(100, u);
    m.add_mesh(100, 600, kIdentityXform, kRed, 0, u);
    return m.snapshot(0, u);
  }
};

void test_v11_file_sink() {
  for (const bool keep : {false, true}) {
    MemoryRecordSink full;
    MemoryRecordSink patch;
    full.open("memory://v11-full");
    patch.open("memory://v11-patch");
    SabotageConfig sabotage;
    if (keep) {
      sabotage.kind = SabotageKind::KeepCarried;
      sabotage.frame = 1;
    }
    Publisher publisher(&full, &patch, sabotage, golden_policy(16777216), nullptr);
    Session tmpl = make_template();
    tmpl.resources.mesh_dynamic.frames = 4;
    check(publisher.start(tmpl), "a /11 publisher starts");
    check(contains(nth_write(patch, 1),
                   "\"mesh_dynamic\":{\"mode\":\"auto\",\"frames\":4,\"max_bytes\":65536}"),
          "the /11 file session declares resources.mesh_dynamic");
    V11Scene scene;
    scene.m.set_dynamic_hash_readers(!keep);
    MemoryRecordSink baseline_full;
    MemoryRecordSink baseline_patch;
    baseline_full.open("memory://baseline-full");
    baseline_patch.open("memory://baseline-patch");
    Publisher baseline(&baseline_full, &baseline_patch, sabotage, golden_policy(16777216), nullptr);
    check(baseline.start(tmpl), "baseline publisher starts");
    for (int f = 1; f <= 16; ++f) {
      auto captured = scene.frame(f);
      auto raw_only = captured;
      raw_only.dynamic_only.clear();
      raw_only.serving_source.clear();
      raw_only.serving_map.clear();
      if (f == 3) {
        const auto &surface = captured.state.meshes.front().surfaces.front();
        const auto &hash = surface.hash;
        const auto serving = captured.serving_payloads();
        grc::rs::ServedResources old_pins;
        old_pins.pin({&captured.payloads}, f, nullptr);
        grc::rs::ServedResources pins;
        pins.pin({&serving}, f, nullptr);
        check(surface.hash_is_key == keep && captured.payloads.count(hash) == (keep ? 0u : 1u) &&
                  (old_pins.lookup(hash) != nullptr) == !keep && pins.lookup(hash) == nullptr,
              "a newly promoted mesh's GRM1 backing is raw only with a SHA, and never served");
        captured.names_valid = false;  // Exercise the planner's table-walk fallback as well.
      }
      check(baseline.publish(std::move(raw_only), static_cast<std::uint64_t>(f), 0) &&
                publisher.publish(std::move(captured), static_cast<std::uint64_t>(f), 0),
            "a /24 publish " + std::to_string(f));
    }
    const auto records_equal = [](const MemoryRecordSink &a, const MemoryRecordSink &b) {
      if (a.writes.size() != b.writes.size()) {
        return false;
      }
      for (std::size_t i = 2; i < a.writes.size(); ++i) {
        if (nth_write(a, i) != nth_write(b, i)) {
          return false;
        }
      }
      return true;
    };
    check(records_equal(full, baseline_full) && records_equal(patch, baseline_patch),
          "serving membership and invalidated names preserve full and patch bytes");
    baseline.finish(EndReason::Shutdown);
    publisher.finish(EndReason::Shutdown);
    // f1: s0, s100; f2: s4; f3, f4 (600 dynamic): none; f5: s200; f15: s100 again (not keep).
    const std::string expect = std::string("rrtrtttrt") + std::string(9, 't') +
                               (keep ? "t" : "rt") + "te";
    check(record_kinds(patch) == expect && record_kinds(full) == expect,
          std::string(keep ? "keep-carried" : "/11") + ": records are inline(T) \\ inline(B) (" +
              record_kinds(patch) + ")");
    if (keep) {
      continue;
    }
    // patch writes: 0 magic, 1 session, 2 r, 3 r, 4 t(1), 5 r, 6 t(2), 7 t(3), 8 t(4)
    const std::vector<std::uint8_t> t3 = nth_write(patch, 7);
    check(contains(t3, "\"meshes\":[{\"id\":1,") && contains(t3, "\"u8\":0,\"surfaces\":[{"
                                                                    "\"hash\":null") &&
              contains(t3, "\"name\":\"mesh_u8\",\"type\":\"u8\",\"count\":64}"),
          "seq 3: mesh 1 turns dynamic, its body (64 bytes) in mesh_u8");
    check(contains(t3, "\"items\":[]") && contains(t3, "\"unsupported\":null"),
          "seq 3: no item re-sent (stable content_version) and unsupported as the base");
    const std::vector<std::uint8_t> t4 = nth_write(patch, 8);
    check(contains(t4, "\"u8\":0,") && contains(t4, "\"items\":[]"),
          "seq 4: the changed dynamic body goes again, nothing else");
    const std::vector<std::uint8_t> t6 = nth_write(patch, 11);
    check(contains(t6, "\"meshes\":[]") && contains(t6, "\"count\":0}"),
          "seq 6: nothing changed, nothing sent, mesh_u8 empty");
  }

  // Out of band with a store: the dynamic poses are never stored.
  const std::string dir = tmp_dir("v11-store");
  grc::rs::ResourceStore store;
  std::string error;
  check(store.open(dir, &error), "open the /11 store");
  MemoryRecordSink patch;
  patch.open("memory://v11-store-patch");
  Publisher publisher(nullptr, &patch, SabotageConfig(), golden_policy(0), &store);
  Session tmpl = make_template();
  publisher.start(tmpl);
  V11Scene scene;
  for (int f = 1; f <= 6; ++f) {
    publisher.publish(scene.frame(f), static_cast<std::uint64_t>(f), 0);
  }
  publisher.finish(EndReason::Shutdown);
  // s0, s100, s4 (frames 1-2, static), s200 (frame 5); s8 and s12 were dynamic.
  check(store.hashes() == 4, "the store holds the static surfaces only (" +
                                 std::to_string(store.hashes()) + ")");
}

// File sinks alone: with nobody reading dynamic hashes the files are the same, byte for byte, and
// the budget still weighs the keyed surfaces of the last published snapshot.
void test_keyed_surfaces_file_only() {
  MemoryRecordSink full[2];
  MemoryRecordSink patch[2];
  for (int keyed = 0; keyed < 2; ++keyed) {
    full[keyed].open("memory://keyed-full");
    patch[keyed].open("memory://keyed-patch");
    Publisher publisher(&full[keyed], &patch[keyed], SabotageConfig(), golden_policy(16777216), nullptr);
    Session tmpl = make_template();
    tmpl.resources.mesh_dynamic.frames = 4;
    check(publisher.start(tmpl), "keyed files: the publisher starts");
    V11Scene scene;
    scene.m.set_hc_shadow(true);
    scene.m.set_dynamic_hash_readers(keyed == 0);
    const std::uint64_t pose = MeshScene::surface(0).bytes->size();
    bool weighed = true;
    for (int f = 1; f <= 16; ++f) {
      const Captured now = scene.frame(f);
      const Captured *last = publisher.last_published();
      const std::uint64_t beyond = grc::rs::keyed_snapshot_bytes({last, &now});
      // Mesh 600 is dynamic from frame 3 on.
      const std::uint64_t want = keyed == 0 || f < 3 ? 0 : f == 3 ? pose : 2 * pose;
      weighed = weighed && beyond == want &&
                now.payloads.size() == (keyed != 0 && f >= 3 ? 1u : 2u);
      check(publisher.publish(now, static_cast<std::uint64_t>(f), 0),
            "keyed files: publish " + std::to_string(f));
    }
    check(weighed, "keyed files: the budget weighs the current and the last published snapshot");
    check(scene.m.hc_shadow_failure().empty(), "keyed files: the full walk agrees");
    publisher.finish(EndReason::Shutdown);
  }
  // Write 1 is the session record, with a random stream id; the last one is the end record, whose
  // statistics carry times.
  const auto same = [](const MemoryRecordSink &a, const MemoryRecordSink &b) {
    bool out = a.writes.size() == b.writes.size() && a.writes.size() > 16;
    for (std::size_t i = 0; out && i + 1 < a.writes.size(); ++i) {
      out = i == 1 || nth_wire_write(a, i) == nth_wire_write(b, i);
    }
    return out;
  };
  check(same(full[0], full[1]) && same(patch[0], patch[1]),
        "keyed files: every record equals the hashed run's");
}

// A file sink carries the particles table from a real mirror. An
// identical emission transform re-set every frame costs nothing, a moved one writes its floats, an
// emit travels in its frame's transaction -- and perturb-seed adds 1 to the first entry's seed.
void test_particles_file_sink() {
  using PtOp = grc::rs::Mirror::ParticlesOp;
  for (const bool perturb : {false, true}) {
    MemoryRecordSink patch;
    patch.open("memory://pm5-patch");
    SabotageConfig sabotage;
    if (perturb) {
      sabotage.kind = SabotageKind::PerturbSeed;
      sabotage.frame = 3;
    }
    Publisher publisher(nullptr, &patch, sabotage, golden_policy(16777216), nullptr);
    Session tmpl = make_template();
    observe_multimesh_features(&tmpl.features);
    observe_particles_features(&tmpl.features);
    check(publisher.start(tmpl), "a particles publisher starts");
    check(nth_write(patch, 0) == magic(ProtocolVersion::V24),
          "the protocol 24 magic");
    check(contains(nth_write(patch, 1), "\"add_particles\"") &&
              contains(nth_write(patch, 1), "\"render-stream/24\""),
          "the session declares add_particles");
    Mirror m;
    m.reset();
    m.set_root(kRootViewport, kRootCanvas, kIdentityXform);
    grc::rs::Mirror::V11Options o;
    m.set_v11(o);
    grc::rs::Mirror::ParticlesOptions po;
    po.enabled = true;
    m.set_particles(po);
    std::vector<float> xf = {1, 0, 0, 0, 1, 0, 0, 0, 1, 10, 20, 0};
    for (int f = 1; f <= 4; ++f) {
      const std::uint64_t u = static_cast<std::uint64_t>(f);
      if (f == 1) {
        m.canvas_item_create(100, u);
        m.set_parent(100, kRootCanvas, u);
        m.particles_create(900, u);
        grc::rs::Mirror::ParticlesArgs mode;
        mode.i = 0;
        m.particles_call(900, PtOp::SetMode, mode, u);
      }
      if (f == 3) {
        xf[9] = 11.0f;  // the one move: frame 3
        grc::rs::Mirror::ParticlesArgs emit;
        emit.f.assign(23, 0.25f);
        emit.flags = 1;
        m.particles_call(900, PtOp::Emit, emit, u);
      }
      grc::rs::Mirror::ParticlesArgs a;
      a.f = xf;
      m.particles_call(900, PtOp::SetEmissionTransform, a, u);  // re-set every frame
      m.clear(100, u);
      m.add_particles(100, 900, 0, u);
      check(publisher.publish(m.snapshot(0, u), u, 0), "a particles publish");
    }
    publisher.finish(EndReason::Shutdown);
    const std::vector<std::uint8_t> t1 = nth_write(patch, 2);
    const std::vector<std::uint8_t> t2 = nth_write(patch, 3);
    const std::vector<std::uint8_t> t3 = nth_write(patch, 4);
    check(contains(t1, "\"particles\":[{\"id\":1,\"origin\":\"created\",\"status\":\"ok\","
                       "\"reason\":null,\"version\":3,\"mode\":\"2d\"") &&
              contains(t1, "{\"op\":\"add_particles\",\"particles\":1,\"tex\":null}") &&
              contains(t1, "\"name\":\"pt_f32\",\"type\":\"f32\",\"count\":31}"),
          "seq 1: the entry (create, mode, transform: version 3), the command, 31 floats");
    check(!contains(t2, "\"particles\"") && !contains(t2, "pt_f32") &&
              contains(t2, "\"items\":[]"),
          "seq 2: the same transform re-set and the same draw: nothing to send, no pt_f32");
    check(contains(t3, "\"version\":5,") && contains(t3, "\"particle_emits\":[{\"particles\":1,"
                                                     "\"restarts\":0,\"flags\":1,\"f\":31}]") &&
              contains(t3, "\"count\":54}"),
          "seq 3: the moved transform and the emit (31 + 23 floats)");
    check(contains(t3, perturb ? "\"seed\":1," : "\"seed\":0,") &&
              contains(t1, "\"seed\":0,"),
          perturb ? "perturb-seed: seed + 1 from its frame" : "no sabotage: seed 0");
  }
}

// PM1: a /11 file sink carries the multimesh table from a
// real mirror -- an idle buffer re-set costs nothing, a moved one writes its floats -- and
// perturb-instance adds 1.0 to the first buffer float of every transaction from its frame.
void test_v11_multimesh_file_sink() {
  for (const bool perturb : {false, true}) {
    MemoryRecordSink patch;
    patch.open("memory://pm1-patch");
    SabotageConfig sabotage;
    if (perturb) {
      sabotage.kind = SabotageKind::PerturbInstance;
      sabotage.frame = 3;
    }
    Publisher publisher(nullptr, &patch, sabotage, golden_policy(16777216), nullptr);
    Session tmpl = make_template();
    observe_multimesh_features(&tmpl.features);
    check(publisher.start(tmpl), "a /11 multimesh publisher starts");
    check(contains(nth_write(patch, 1), "\"add_multimesh\""), "the session declares add_multimesh");
    Mirror m;
    m.reset();
    m.set_root(kRootViewport, kRootCanvas, kIdentityXform);
    grc::rs::Mirror::V11Options o;
    m.set_v11(o);
    grc::rs::Mirror::MultimeshOptions mo;
    mo.enabled = true;
    m.set_multimesh(mo);
    std::vector<float> buffer(8, 0.0f);
    buffer[0] = 1.0f;
    buffer[5] = 1.0f;
    for (int f = 1; f <= 4; ++f) {
      const std::uint64_t u = static_cast<std::uint64_t>(f);
      if (f == 1) {
        m.canvas_item_create(100, u);
        m.set_parent(100, kRootCanvas, u);
        m.multimesh_create(700, u);
        m.multimesh_allocate_data(700, 1, 0, false, false, false, u);
      }
      if (f == 3) {
        buffer[3] = 7.0f;  // the one change: frame 3
      }
      m.multimesh_set_buffer(700, buffer.data(), buffer.size(), u);  // re-set every frame
      m.clear(100, u);
      m.add_multimesh(100, 700, 0, u);
      check(publisher.publish(m.snapshot(0, u), u, 0), "a /11 multimesh publish");
    }
    publisher.finish(EndReason::Shutdown);
    // writes: 0 magic, 1 session, 2-5 seqs 1-4, 6 end.
    const std::vector<std::uint8_t> t1 = nth_write(patch, 2);
    const std::vector<std::uint8_t> t2 = nth_write(patch, 3);
    const std::vector<std::uint8_t> t3 = nth_write(patch, 4);
    const std::vector<std::uint8_t> t4 = nth_write(patch, 5);
    check(contains(t1, "\"multimeshes\":[{\"id\":1,\"origin\":\"created\",\"status\":\"ok\","
                       "\"reason\":null,\"version\":3,\"mesh\":null,\"format\":\"2d\","
                       "\"colors\":false,\"custom\":false,\"instances\":1,\"visible\":-1,"
                       "\"aabb_f\":0,\"buffer_f\":6}]") &&
              contains(t1, "{\"op\":\"add_multimesh\",\"multimesh\":1,\"tex\":null}") &&
              contains(t1, "\"name\":\"mm_f32\",\"type\":\"f32\",\"count\":14}"),
          "seq 1: the entry (create, allocate, set_buffer: version 3), the command, 14 floats");
    check(!contains(t2, "\"multimeshes\"") && contains(t2, "\"count\":0}]") &&
              contains(t2, "\"items\":[]"),
          "seq 2: the same buffer re-set and the same draw: nothing to send");
    check(contains(t3, "\"version\":4,") && contains(t3, "\"buffer_f\":6}]"),
          "seq 3: the moved buffer writes its floats");
    check(!contains(t4, "\"multimeshes\""), "seq 4: idle again");
    // The first buffer float is mm_f32's float 6, the last 8 floats of the record but 2.
    const auto first_float = [](const std::vector<std::uint8_t> &t) {
      float v = 0.0f;
      std::memcpy(&v, t.data() + t.size() - 4 * 8, 4);
      return v;
    };
    check(first_float(t1) == 1.0f, "seq 1 (before the frame): the host's first float");
    check(first_float(t3) == (perturb ? 2.0f : 1.0f),
          perturb ? "perturb-instance: seq 3's first buffer float + 1.0"
                  : "seq 3: the host's first float");
  }
}

// W13b: a /13 file sink is the /12 sink's recording with
// each transaction coded by the sink's own predictor, in file order, formed on the writer
// (Publisher::set_former) or in publish(). A real mirror's multimesh buffer moves every frame
// (second order from seq 3 on the patch lane; never predicted on the full lane).
std::vector<std::vector<std::uint8_t>> predictive_sink_writes(bool former, bool full_lane) {
  MemoryRecordSink sink;
  sink.open("memory://w13");
  Publisher publisher(full_lane ? &sink : nullptr, full_lane ? nullptr : &sink, SabotageConfig(),
                      golden_policy(16777216), nullptr);
  grc::rs::FileWriter writer;
  if (former) {
    publisher.set_former(&writer);
  }
  Session tmpl = make_template();
  observe_multimesh_features(&tmpl.features);
  publisher.start(tmpl);
  Mirror m;
  m.reset();
  m.set_root(kRootViewport, kRootCanvas, kIdentityXform);
  grc::rs::Mirror::V11Options o;
  m.set_v11(o);
  grc::rs::Mirror::MultimeshOptions mo;
  mo.enabled = true;
  m.set_multimesh(mo);
  std::vector<float> buffer(16, 0.0f);
  for (int f = 1; f <= 8; ++f) {
    const std::uint64_t u = static_cast<std::uint64_t>(f);
    if (f == 1) {
      m.canvas_item_create(100, u);
      m.set_parent(100, kRootCanvas, u);
      m.multimesh_create(700, u);
      m.multimesh_allocate_data(700, 2, 0, false, false, false, u);
    }
    for (int i = 0; i < 2; ++i) {
      buffer[static_cast<std::size_t>(8 * i)] = 1.0f;
      buffer[static_cast<std::size_t>(8 * i + 5)] = 1.0f;
      buffer[static_cast<std::size_t>(8 * i + 3)] = 0.5f * static_cast<float>(f) + static_cast<float>(i);
      buffer[static_cast<std::size_t>(8 * i + 7)] = -0.25f * static_cast<float>(f);
    }
    m.multimesh_set_buffer(700, buffer.data(), buffer.size(), u);
    m.clear(100, u);
    m.add_multimesh(100, 700, 0, u);
    publisher.publish(m.snapshot(0, u), u, 0);
  }
  publisher.finish(EndReason::Shutdown);
  std::vector<std::vector<std::uint8_t>> writes;
  for (std::size_t n = 0; n < sink.writes.size(); ++n) {
    writes.push_back(nth_wire_write(sink, n));
  }
  return writes;
}

void test_predictive_file_sinks() {
  for (const bool full_lane : {false, true}) {
    const auto sync = predictive_sink_writes(false, full_lane);
    const auto formed = predictive_sink_writes(true, full_lane);
    const std::string lane = full_lane ? "full lane" : "patch lane";
    check(sync.size() == 11 && formed.size() == 11, lane + ": 11 writes");
    if (sync.size() != 11 || formed.size() != 11) {
      continue;
    }
    check(formed[0] == magic(ProtocolVersion::V24) &&
              contains(formed[1], "render-stream/24"),
          lane + ": protocol 24 session and magic");
    grc::rs13::Predictor predictor;
    std::uint64_t predicted = 0;
    for (std::size_t n = 2; n < 10; ++n) {
      check(sync[n] == formed[n], lane + ": writer and sync encode the same transaction");
      std::vector<std::uint8_t> plain;
      std::vector<grc::rs13::Unit> units;
      check(predictor.decode(formed[n], &plain, &units) == grc::rs13::Status::Ok,
            lane + ": transaction decodes in file order");
      for (const grc::rs13::Unit &unit : units) predicted += unit.order > 0 ? 1 : 0;
    }
    check(full_lane ? predicted == 0 : predicted >= 6,
          lane + ": predicted units " + std::to_string(predicted));
  }
}

void test_wrong_hash() {
  const std::string dir = tmp_dir("wrong-hash");
  grc::rs::ResourceStore store;
  std::string error;
  store.open(dir, &error);
  MemoryRecordSink full;
  full.open("memory://full");
  SabotageConfig sabotage;
  sabotage.kind = SabotageKind::WrongHash;
  sabotage.frame = 3;
  Publisher publisher(&full, nullptr, sabotage, golden_policy(0), &store);
  publisher.start(make_template());
  TextureScene scene;
  for (int f = 1; f <= 5; ++f) {
    publisher.publish(scene.frame(f), static_cast<std::uint64_t>(f), 0);
  }
  check(store.corrupted_hash() == scene.hash_a1,
        "wrong-hash corrupts the first hash first stored at or after the frame (A1)");
  const std::vector<std::uint8_t> a1 = read_bytes(dir + "/sha256/" + scene.hash_a1 + ".grt");
  const std::vector<std::uint8_t> c = read_bytes(dir + "/sha256/" + scene.hash_c + ".grt");
  check(!a1.empty() && sha_of(a1) != scene.hash_a1, "the corrupted file no longer hashes to its name");
  check(sha_of(c) == scene.hash_c, "later hashes are stored intact");
  const std::size_t offset = grc::rs::ResourceStore::first_data_offset(a1);
  check(offset > 12 && a1[offset] == static_cast<std::uint8_t>(30 ^ 0xFF) &&
            a1[offset + 1] == 30,
        "exactly the first data byte is flipped");
}

void test_stale_texture() {
  MemoryRecordSink full;
  full.open("memory://full");
  const std::string dir = tmp_dir("stale");
  grc::rs::ResourceStore store;
  std::string error;
  store.open(dir, &error);
  SabotageConfig sabotage;
  sabotage.kind = SabotageKind::StaleTexture;
  sabotage.frame = 3;
  Publisher publisher(&full, nullptr, sabotage, golden_policy(0), &store);
  publisher.start(make_template());
  TextureScene scene;
  std::vector<Captured> fed;
  for (int f = 1; f <= 5; ++f) {
    fed.push_back(scene.frame(f));
    publisher.publish(fed.back(), static_cast<std::uint64_t>(f), 0);
  }
  check(publisher.stale_texture_id() == 1, "stale-texture froze texture 1 (A, updated at frame 3)");
  const Captured *last = publisher.last_published();
  const TextureEntry &a = last->state.textures[0];
  check(a.id == 1 && a.version == 1 && a.hash == scene.hash_a0 &&
            last->payloads.count(scene.hash_a0) == 1 && last->payloads.count(scene.hash_a1) == 0,
        "the published copy keeps A's pre-change version, hash and payload");
  check(fed.back().state.textures[0].version == 2, "while the mirror itself moved on");
  check(!store.has(scene.hash_a1), "the stale version's successor is never stored");
}

// The rebuilt payload map keeps an opacity proof, which goes inline after its texture is named.
void test_stale_texture_keeps_proofs() {
  MemoryRecordSink full;
  full.open("memory://full");
  const std::string dir = tmp_dir("stale-proof");
  grc::rs::ResourceStore store;
  std::string error;
  store.open(dir, &error);
  SabotageConfig sabotage;
  sabotage.kind = SabotageKind::StaleTexture;
  sabotage.frame = 3;
  Publisher publisher(&full, nullptr, sabotage, golden_policy(18), &store);
  Session session = make_template();
  session.resources.texture_delivery.mode = "passthrough";
  publisher.start(session);
  const auto body = [](std::size_t n, std::uint8_t v) {
    return std::make_shared<grc::rs::PayloadBytes>(n, v);
  };
  const auto block = body(100, 7), proof = body(18, 9);
  grc::rs2::TextureVariant variant;
  variant.hash = grc::sha256_hex(block->data(), block->size());
  variant.payload_bytes = block->size();
  variant.has_format = true;
  variant.format = "BPTC_RGBA";
  variant.opacity_hash = grc::sha256_hex(proof->data(), proof->size());
  variant.opacity_payload_bytes = proof->size();
  TextureScene scene;
  bool published = true;
  for (int f = 1; f <= 5; ++f) {
    Captured captured = scene.frame(f);
    if (f >= 3) {
      TextureEntry b = *captured.state.textures.find(2);
      b.variants = {variant};
      captured.state.textures.set(b);
      captured.payloads.emplace(variant.hash, block);
      captured.payloads.emplace(variant.opacity_hash, proof);
      captured.names_valid = false;
    }
    published = publisher.publish(captured, static_cast<std::uint64_t>(f), 0) && published;
  }
  check(published, "a frozen texture beside a new inline proof still publishes: " + publisher.error());
  check(publisher.stale_texture_id() == 1, "texture A is the frozen one");
  grc::rs2::ResourceRecord expected;
  expected.hash = variant.opacity_hash;
  expected.payload.assign(proof->begin(), proof->end());
  const auto record = encode_resource(expected);
  std::size_t sent = 0;
  for (std::size_t i = 0; i < full.writes.size(); ++i) sent += nth_wire_write(full, i) == record;
  check(sent == 1, "the proof is written once, got " + std::to_string(sent));
}

}  // namespace

void test_session_presentation_and_shaders() {
  MemoryRecordSink full;
  full.open("memory://full");
  Publisher publisher(&full, nullptr, SabotageConfig(), golden_policy());
  Session tmpl = make_template();
  tmpl.materials.shader_policy = ShaderPolicy::Params;
  check(publisher.start(tmpl), "start() for shader and presentation declaration");
  const auto session = nth_write(full, 1);
  check(contains(session, "\"materials\":{\"shader_policy\":\"params\"}") &&
            contains(session, "\"render-stream-shader/1\""),
        "the session declares the shader policy and the GRP1 payload");
  check(contains(session, "\"canvas_state\":[\"layer\",\"modulate\",\"transform\"]") &&
            contains(session, "\"instance_params\"") && contains(session, "\"use_parent_material\""),
        "the session declares canvas layering and item material state");
  check(contains(session, "\"font_oversampling\":1,") &&
            contains(session, "\"snap_2d\":{\"transforms\":false,\"vertices\":false}") &&
            contains(session, "\"publication\":{\"mode\":\"every-frame\",\"target_fps\":null,\"credit_window\":1}"),
        "the session declares oversampling, snap and every-frame publication");
}

// G55d (render-stream.md "Shader payload"): GRP1 code payloads share the texture and mesh
// payloads' store, inline threshold and order; only `ok` shaders whose code travels ("payload").
struct ShaderScene {
  Mirror m;
  std::string hash_a, hash_b, hash_time;
  std::uint64_t bytes_a = 0;
  std::uint64_t code_a = 0;
  grc::rs2::ShaderPolicy policy = grc::rs2::ShaderPolicy::Source;

  explicit ShaderScene(grc::rs2::ShaderPolicy p = grc::rs2::ShaderPolicy::Source) : policy(p) {
    m.reset();
    m.set_root(kRootViewport, kRootCanvas, kIdentityXform);
    m.set_shader_policy(policy);
  }
  static grc::rs::ShaderCodeInput code(const std::string &text, const char *status = "ok",
                                       const char *reason = "") {
    grc::rs::ShaderCodeInput input;
    input.copy.status = status;
    input.copy.reason = reason;
    input.copy.mode = "canvas_item";
    auto payload = std::make_shared<grc::rs::PayloadBytes>(grc::rs::encode_payload(text));
    input.copy.hash = grc::sha256_hex(payload->data(), payload->size());
    input.copy.payload_bytes = static_cast<std::int64_t>(payload->size());
    input.copy.code_bytes = static_cast<std::int64_t>(text.size());
    input.bytes = std::move(payload);
    return input;
  }
  Captured frame(int f) {
    const std::uint64_t u = static_cast<std::uint64_t>(f);
    if (f == 1) {
      const auto a = code("shader_type canvas_item;\nvoid fragment() { COLOR = vec4(1.0); }\n");
      hash_a = a.copy.hash;
      bytes_a = a.bytes->size();
      code_a = static_cast<std::uint64_t>(a.copy.code_bytes);
      const auto t = code("shader_type canvas_item;\nvoid fragment() { COLOR.r = TIME; }\n",
                          "unsupported", "shader-time");
      hash_time = t.copy.hash;
      m.shader_create_from_code(700, a, u);
      m.shader_create_from_code(701, t, u);
      m.material_create_from_shader(800, 700, u);
      m.canvas_item_create(100, u);
      m.set_parent(100, kRootCanvas, u);
      m.add_rect(100, {0, 0, 8, 8}, kRed, false, u);
      m.set_material(100, 800, u);
    } else if (f == 2) {
      const auto b = code("shader_type canvas_item;\nvoid fragment() { COLOR = vec4(0.5); }\n");
      hash_b = b.copy.hash;
      m.shader_set_code(700, b, u);
    }
    return m.snapshot(0, u);
  }
};

void test_shader_payloads() {
  const std::string dir = tmp_dir("shader-store");
  grc::rs::ResourceStore store;
  std::string error;
  check(store.open(dir, &error), "open the shader store");
  MemoryRecordSink full;
  MemoryRecordSink patch;
  full.open("memory://full");
  patch.open("memory://patch");
  Session tmpl = make_template();
  Publisher publisher(&full, &patch, SabotageConfig(), golden_policy(0), &store);
  publisher.start(tmpl);
  ShaderScene scene;
  for (int f = 1; f <= 3; ++f) {
    check(publisher.publish(scene.frame(f), static_cast<std::uint64_t>(f), 0),
          "publish a shader frame " + std::to_string(f));
  }
  publisher.finish(EndReason::Shutdown);
  check(store.hashes() == 2, "the store holds both versions of the ok shader, never the TIME one");
  for (const std::string &hash : {scene.hash_a, scene.hash_b}) {
    const std::vector<std::uint8_t> file = read_bytes(dir + "/sha256/" + hash + ".grp");
    check(!file.empty() && sha_of(file) == hash,
          "store file " + hash.substr(0, 8) + ".grp hashes to its name");
  }
  const std::string index = read_text(dir + "/index.jsonl");
  check(index.find("{\"hash\":\"" + scene.hash_a + "\",\"bytes\":" +
                   std::to_string(scene.bytes_a) + ",\"type\":\"shader-code\",\"code_bytes\":" +
                   std::to_string(scene.code_a) + ",\"first_frame\":1}") != std::string::npos,
        "index.jsonl: a shader-code line with its code length and first frame");
  check(read_bytes(dir + "/sha256/" + scene.hash_time + ".grp").empty(),
        "an unsupported shader's code is not stored");

  // Every payload inline: each ok shader version travels once, before its first transaction; the
  // frame-2 patch carries only the shader entry.
  MemoryRecordSink inline_full;
  MemoryRecordSink inline_patch;
  inline_full.open("memory://inline-full");
  inline_patch.open("memory://inline-patch");
  Publisher all_inline(&inline_full, &inline_patch, SabotageConfig(), golden_policy(16777216),
                       nullptr);
  all_inline.start(tmpl);
  ShaderScene scene2;
  for (int f = 1; f <= 3; ++f) {
    check(all_inline.publish(scene2.frame(f), static_cast<std::uint64_t>(f), 0),
          "inline shader publish " + std::to_string(f));
  }
  all_inline.finish(EndReason::Shutdown);
  check(record_kinds(inline_full) == "rtrtte" && record_kinds(inline_patch) == "rtrtte",
        "a; seq 1; b; seq 2; seq 3; end -- in each sink");
  const std::vector<std::uint8_t> patch2 = nth_write(inline_patch, 5);
  check(contains(patch2, "\"shaders\":[{\"id\":1,") && contains(patch2, "\"items\":[]") &&
            contains(patch2, "\"materials\":[]"),
        "the frame-2 patch carries the shader entry and no item or material");

  // GRC_SHADER_POLICY=params: no code byte anywhere -- no store file, no resource record.
  const std::string pdir = tmp_dir("shader-store-params");
  grc::rs::ResourceStore pstore;
  check(pstore.open(pdir, &error), "open the params store");
  MemoryRecordSink pfull;
  pfull.open("memory://params-full");
  Session ptmpl = tmpl;
  ptmpl.materials.shader_policy = grc::rs2::ShaderPolicy::Params;
  Publisher params(&pfull, nullptr, SabotageConfig(), golden_policy(16777216), &pstore);
  params.start(ptmpl);
  ShaderScene scene3(grc::rs2::ShaderPolicy::Params);
  for (int f = 1; f <= 3; ++f) {
    params.publish(scene3.frame(f), static_cast<std::uint64_t>(f), 0);
  }
  params.finish(EndReason::Shutdown);
  check(pstore.hashes() == 0 && record_kinds(pfull) == "ttte",
        "params: no stored payload and no resource record");
  check(contains(nth_write(pfull, 2), "\"source\":\"withheld\""),
        "params: the shader entry is withheld");
}

// P3-CAP: the file sinks and the store through one FileWriter thread write exactly what the
// synchronous path writes -- recordings, payload files and index.jsonl -- in the same order; a
// failed task is sticky and fails the next publication; the queue bound throttles, never drops.
struct WriterRun {
  std::vector<std::uint8_t> full;
  std::vector<std::uint8_t> patch;
  std::string index;
  std::vector<std::string> stored;  // "<hash>.<ext>:<sha of the file>", in index order
  std::vector<std::string> events;  // the publisher's resource events, "<op> <hash> <bytes> <ok>"
  EndStats full_stats;
  EndStats patch_stats;
};

// HC5: `former` also forms both lanes on the writer (Publisher::set_former); `inline_max` > 0
// puts the payloads at or under it inline (records in both lanes).
WriterRun run_file_sinks(const std::string &name, bool threaded, bool former = false,
                         std::uint64_t inline_max = 0) {
  const std::string dir = tmp_dir(name);
  grc::rs::FileWriter writer;
  grc::rs::ResourceStore store;
  std::string error;
  check(store.open(dir + "/store", &error), "open the store: " + error);
  FileRecordSink full;
  FileRecordSink patch;
  check(full.open(dir + "/recording.rs24") && patch.open(dir + "/recording-patch.rs24"),
        "open both file sinks");
  if (threaded) {
    full.set_writer(&writer);
    patch.set_writer(&writer);
    store.set_writer(&writer);
  }
  SabotageConfig sabotage;
  sabotage.kind = SabotageKind::WrongHash;  // the corruption is decided at put(), not by the writer
  sabotage.frame = 3;
  Publisher publisher(&full, &patch, sabotage, golden_policy(inline_max), &store);
  WriterRun out;
  publisher.set_resource_events([&out](const char *op, const std::string &hash,
                                       std::uint64_t bytes, bool ok, std::uint64_t frame) {
    out.events.push_back(std::string(op) + " " + hash + " " + std::to_string(bytes) + " " +
                         (ok ? "ok" : "failed") + " " + std::to_string(frame));
  });
  if (former) {
    publisher.set_former(&writer);
  }
  check(publisher.start(make_template()), "start " + name);
  TextureScene textures;
  MeshScene meshes;
  for (int f = 1; f <= 5; ++f) {
    Captured frame = textures.frame(f);
    const Captured mesh = meshes.frame(f <= 3 ? f : 3);
    frame.state.meshes = mesh.state.meshes;
    frame.payloads.insert(mesh.payloads.begin(), mesh.payloads.end());
    check(publisher.publish(std::move(frame), static_cast<std::uint64_t>(f), 0),
          name + ": publish frame " + std::to_string(f));
  }
  check(writer.drain(), name + ": the writer drains without a failure");
  // Everything but the end record (its stats carry wall-clock timings).
  out.full = read_bytes(dir + "/recording.rs24");
  out.patch = read_bytes(dir + "/recording-patch.rs24");
  publisher.finish(EndReason::Shutdown);
  out.full_stats = publisher.stats(Encoding::Full);
  out.patch_stats = publisher.stats(Encoding::Patch);
  store.close();
  out.index = read_text(dir + "/store/index.jsonl");
  std::istringstream lines(out.index);
  std::string line;
  while (std::getline(lines, line)) {
    const std::string hash = line.substr(9, 64);
    const char *ext = line.find("mesh-surface") != std::string::npos ? ".grm" : ".grt";
    out.stored.push_back(hash + ext + ":" + sha_of(read_bytes(dir + "/store/sha256/" + hash + ext)));
  }
  return out;
}

// True when `a` and `b` have one length and differ only before the first transaction record (the
// session record: each run's lanes draw fresh stream ids).
bool equal_after_session(const std::vector<std::uint8_t> &a, const std::vector<std::uint8_t> &b) {
  if (a.empty() || a.size() != b.size()) {
    return false;
  }
  const std::string marker = "\"type\":\"transaction\"";
  const auto first_tx = std::search(a.begin(), a.end(), marker.begin(), marker.end());
  if (first_tx == a.end()) {
    return false;
  }
  const auto from = static_cast<std::size_t>(first_tx - a.begin());
  return std::equal(a.begin() + static_cast<long>(from), a.end(), b.begin() + static_cast<long>(from));
}

// HC5: the lanes formed on the writer (set_former) write what publish() forms itself: the same
// records and transactions, the same store files, resource events and end-stat counts.
void test_lane_former() {
  TextureScene probe;
  probe.frame(1);
  for (const std::uint64_t inline_max : {std::uint64_t{0}, probe.bytes_b, std::uint64_t{16777216}}) {
    const std::string tag = "inline " + std::to_string(inline_max);
    const WriterRun sync = run_file_sinks("former-sync-" + std::to_string(inline_max), false,
                                          false, inline_max);
    const WriterRun formed = run_file_sinks("former-writer-" + std::to_string(inline_max), true,
                                            true, inline_max);
    check(equal_after_session(sync.full, formed.full),
          "HC5 " + tag + ": full lane formed on the writer is byte-identical");
    check(equal_after_session(sync.patch, formed.patch),
          "HC5 " + tag + ": patch lane formed on the writer is byte-identical");
    check(sync.index == formed.index && sync.stored == formed.stored,
          "HC5 " + tag + ": the store's index and files are identical");
    check(!sync.events.empty() && sync.events == formed.events,
          "HC5 " + tag + ": the resource events are identical, in order (" +
              std::to_string(sync.events.size()) + ")");
    const auto same_counts = [](const EndStats &a, const EndStats &b) {
      return a.full_transactions == b.full_transactions &&
             a.patch_transactions == b.patch_transactions && a.bytes_total == b.bytes_total &&
             a.resource_records == b.resource_records && a.resource_bytes == b.resource_bytes &&
             a.max_record_bytes == b.max_record_bytes;
    };
    check(same_counts(sync.full_stats, formed.full_stats) &&
              same_counts(sync.patch_stats, formed.patch_stats),
          "HC5 " + tag + ": the lanes' end stats count the same records and bytes");
    if (inline_max != 0) {
      check(formed.full_stats.resource_records > 0 && formed.patch_stats.resource_records > 0,
            "HC5 " + tag + ": both lanes carried records");
    }
  }
}

void test_file_writer() {
  const WriterRun sync = run_file_sinks("writer-sync", false);
  const WriterRun threaded = run_file_sinks("writer-thread", true);
  check(equal_after_session(sync.full, threaded.full),
        "full sink: every transaction byte-identical through the writer thread");
  check(equal_after_session(sync.patch, threaded.patch),
        "patch sink: every transaction byte-identical through the writer thread");
  check(!sync.index.empty() && sync.index == threaded.index,
        "index.jsonl: identical lines in identical order");
  check(sync.stored.size() >= 6 && sync.stored == threaded.stored,
        "every payload file identical (the wrong-hash corruption included)");

  // Order and stickiness.
  grc::rs::FileWriter writer(16);  // a 16-byte bound: every submit beyond it waits
  std::vector<int> ran;
  for (int i = 0; i < 20; ++i) {
    check(writer.submit(
              [&ran, i](std::string *) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                ran.push_back(i);
                return true;
              },
              8, nullptr),
          "submit " + std::to_string(i));
  }
  check(writer.drain(), "drain after 20 tasks");
  bool in_order = ran.size() == 20;
  for (int i = 0; in_order && i < 20; ++i) {
    in_order = ran[static_cast<std::size_t>(i)] == i;
  }
  check(in_order, "tasks run once each, in submission order, under the queue bound");
  check(writer.submit([](std::string *error) {
          *error = "disk full";
          return false;
        },
                      0, nullptr),
        "a failing task is accepted");
  bool after = false;
  writer.submit([&after](std::string *) { return after = true; }, 0, nullptr);
  std::string error;
  check(!writer.drain(&error) && error == "disk full", "drain reports the first failure");
  check(!after, "a task queued behind a failure does not run");
  check(!writer.submit([](std::string *) { return true; }, 0, &error) && error == "disk full",
        "the failure is sticky: later submits are refused with its error");
  writer.stop();
  writer.stop();  // idempotent

  // A failed store write fails the next publication through the publisher.
  const std::string dir = tmp_dir("writer-fail");
  grc::rs::FileWriter failing;
  grc::rs::ResourceStore store;
  check(store.open(dir, &error), "open the failing store");
  store.set_writer(&failing);
  MemoryRecordSink full;
  full.open("memory://full");
  Publisher publisher(&full, nullptr, SabotageConfig(), golden_policy(0), &store);
  publisher.start(make_template());
  TextureScene scene;
  check(publisher.publish(scene.frame(1), 1, 0), "frame 1 queues its payloads");
  failing.drain();
  check(grc::test::remove_tree(dir + "/sha256"), "remove the store's payload directory");
  check(publisher.publish(scene.frame(3), 3, 0), "frame 3 queues A1 (the write fails later)");
  failing.drain();
  check(!publisher.publish(scene.frame(4), 4, 0) &&
            publisher.error().find("resource-store-failed: cannot create") == 0,
        "the next new payload's put reports the writer's failure: " + publisher.error());
  store.close();
}

#ifndef _WIN32
void check_writer_cloexec(const std::string &path) {
  struct stat target{};
  check(::stat(path.c_str(), &target) == 0, "writer file exists: " + path);
  int matches = 0;
  const auto check_fd = [&](int fd) {
    struct stat info{};
    if (::fstat(fd, &info) != 0 || info.st_dev != target.st_dev ||
        info.st_ino != target.st_ino) return;
    ++matches;
    const int flags = ::fcntl(fd, F_GETFD);
    check(flags >= 0 && (flags & FD_CLOEXEC), "writer FD_CLOEXEC: " + path);
  };
#ifdef __APPLE__
  const int bytes = ::proc_pidinfo(::getpid(), PROC_PIDLISTFDS, 0, nullptr, 0);
  check(bytes > 0, "enumerate writer descriptors");
  if (bytes <= 0) return;
  std::vector<proc_fdinfo> fds(static_cast<std::size_t>(bytes) / sizeof(proc_fdinfo) + 16);
  const int used = ::proc_pidinfo(::getpid(), PROC_PIDLISTFDS, 0, fds.data(),
                                 static_cast<int>(fds.size() * sizeof(proc_fdinfo)));
  check(used > 0 && used % sizeof(proc_fdinfo) == 0, "read writer descriptors");
  if (used <= 0) return;
  for (std::size_t i = 0; i < static_cast<std::size_t>(used) / sizeof(proc_fdinfo); ++i)
    check_fd(fds[i].proc_fd);
#else
  DIR *fds = ::opendir("/proc/self/fd");
  check(fds != nullptr, "enumerate writer descriptors");
  if (!fds) return;
  while (const auto *entry = ::readdir(fds)) {
    char *end = nullptr;
    const auto fd = std::strtol(entry->d_name, &end, 10);
    if (end == entry->d_name || *end || fd < 0) continue;
    check_fd(static_cast<int>(fd));
  }
  ::closedir(fds);
#endif
  check(matches == 1, "exactly one live writer descriptor: " + path);
}

void test_writer_cloexec() {
  const std::string dir = tmp_dir("cloexec");
  FileRecordSink sink;
  grc::rs::ResourceStore store;
  std::string error;
  check(sink.open(dir + "/recording.rs24"), "open inheritance test record sink");
  check(store.open(dir + "/store", &error), "open inheritance test resource index");
  check_writer_cloexec(dir + "/recording.rs24");
  check_writer_cloexec(dir + "/store/index.jsonl");
  sink.close();
  store.close();
}
#endif

int main() {
  grc::rs13::set_verify_meta(true);  // W13p: predict_meta() == the meta JSON
  test_tmp_dir_cleanup();
#ifndef _WIN32
  test_writer_cloexec();
#endif
  test_file_writer();
  test_lane_former();
  test_start_two_sinks();
  test_sink_presence();
  test_full_and_patch_chain();
  test_per_sink_stats();
  test_freeze_frame();
  test_perturb_transform();
  test_patch_drop_item();
  test_parse_sabotage();
  test_v11_multimesh_file_sink();
  test_predictive_file_sinks();
  // The predictor's optional typed-meta comparison omits the trailing pt_f32 descriptor.
  // Exercise the production encode/decode path and check the particle metadata and payload.
  grc::rs13::set_verify_meta(false);
  test_particles_file_sink();
  grc::rs13::set_verify_meta(true);
  test_generate_id();
  test_immediate_geometry();
  test_resources_info();
  test_store_directory();
  test_resource_store_reduced_variant();
  test_uastc_hint_file_store();
  test_file_hint_bytes_unchanged();
  test_file_hint_conflict();
  test_file_hint_pending();
  test_file_hint_queued();
  test_file_hint_many();
  test_inline_records();
  test_mesh_payloads();
  test_session_presentation_and_shaders();
  test_shader_payloads();
  test_wrong_hash();
  test_stale_texture();
  test_stale_texture_keeps_proofs();
  test_v11_file_sink();
  test_keyed_surfaces_file_only();
  if (g_failures != 0) {
    std::fprintf(stderr, "rs_publish_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("rs_publish_test: all %d checks passed\n", g_checks);
  return 0;
}
