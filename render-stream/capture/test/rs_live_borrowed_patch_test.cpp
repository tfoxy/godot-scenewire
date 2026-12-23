// Live formation borrows changed item fields from the held target snapshot.
#include <cstdio>
#include <cstddef>

#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs2_golden_states.h"
#include "rs_live_coding.h"

// Implemented in a separate test translation unit so GCC's inliner does not
// mistake the replacement delete's free() for a mismatched allocation.
void start_allocation_count();
std::size_t finish_allocation_count();

namespace {
using namespace grc;
using namespace grc::rs2;
using Bytes = std::vector<std::uint8_t>;

int checks = 0, failures = 0;
void check(bool condition, const char *label) {
  ++checks;
  if (!condition) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", label);
  }
}

void exercise(const char *label, const Snapshot &base, const Snapshot &target,
              std::uint32_t changed_id, bool commands_null) {
  TxMeta stamp;
  stamp.version = target.version;
  stamp.seq = target.seq;
  stamp.frame = target.frame;
  stamp.base_seq = base.seq;
  start_allocation_count();
  const Transaction owning = make_patch(base, target, stamp);
  const auto owning_allocations = finish_allocation_count();
  start_allocation_count();
  const TransactionForEncoding formed = make_patch_for_encoding(base, target, stamp);
  const auto borrowed_allocations = finish_allocation_count();
  std::printf("%s: diff allocations owning=%zu borrowed=%zu\n", label,
              owning_allocations, borrowed_allocations);
  check(borrowed_allocations < owning_allocations, "borrowing avoids nested item allocations");
  check(formed.transaction.items.empty(), "no owning item vector in live patch");
  check(formed.borrowed_items.size() == owning.items.size(), "same changed item count");
  bool found = false;
  for (const auto &entry : formed.borrowed_items) {
    check(entry.state == target.items.find(entry.state->id), "changed item borrows snapshot storage");
    if (entry.state->id == changed_id) {
      found = true;
      check(entry.commands_null == commands_null, "changed item command null flag");
    }
  }
  check(found, "specified changed item is present");
  const Bytes raw = encode_transaction(owning);
  const Bytes borrowed_raw = encode_transaction(formed);
  check(raw == borrowed_raw, "identical canonical bytes");

  rs13::Predictor writer;
  const Transaction full = make_full(base);
  const Bytes base_raw = encode_transaction(full);
  Bytes previous;
  check(writer.encode(full, base_raw, &previous) == rs13::Status::Ok, "predict base");
  rs13::Predictor borrowed_writer = writer;
  Bytes predicted, borrowed_predicted;
  check(writer.encode(owning, raw, &predicted) == rs13::Status::Ok, "predict owning patch");
  check(borrowed_writer.encode(formed.transaction, borrowed_raw, &borrowed_predicted) ==
            rs13::Status::Ok, "predict borrowed patch");
  check(predicted == borrowed_predicted, "identical predicted bytes");
  Bytes coded, borrowed_coded;
  check(rs::live_coding::encode_transaction(predicted.data(), predicted.size(), target.seq,
              previous.data(), previous.size(), base.seq, &coded), "code owning patch");
  check(rs::live_coding::encode_transaction(borrowed_predicted.data(), borrowed_predicted.size(),
              target.seq, previous.data(), previous.size(), base.seq, &borrowed_coded),
        "code borrowed patch");
  check(coded == borrowed_coded, "identical coded bytes");
}
}  // namespace

int main() {
  const Snapshot draw11 = golden::draw_state(11), draw12 = golden::draw_state(12);
  const ItemState *added = draw12.items.find(12);
  check(draw11.items.find(12) == nullptr && added != nullptr && added->instance_params.size() == 2,
        "draw transition adds item 12 with two instance parameters");
  exercise("draw sequence 11 to 12", draw11, draw12, 12, false);

  Snapshot base;
  base.seq = base.frame = 1;
  base.canvases = {golden::root_canvas({1})};
  ItemState parent;
  parent.id = 1;
  parent.parent = {ParentKind::Canvas, 1};
  parent.children = {2};
  parent.content_version = 1;
  ItemState child;
  child.id = 2;
  child.parent = {ParentKind::Item, 1};
  base.items = {parent, child};
  Snapshot target = base;
  target.seq = target.frame = 2;
  target.items.mut(0).xform[4] += 1.0f;
  exercise("parent transform with child", base, target, 1, true);
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures != 0;
}
