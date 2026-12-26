// render-stream/15 resource hints, the host side (render-stream.md "Resource hint and unhint records").
//
// The table holds the payloads the host already keeps at rest and expects a later transaction to
// name: a texture created while armed once its decoded payload is coded at rest (cause `create`),
// and a pre-arm texture the late-arm warm pass prepared (cause `warm`). Each entry keeps the
// bodies it hints (the decoded payload and every variant body) alive while it is hinted, so the
// HTTP server can answer a GET for them before any transaction names them.
//
// Budget. GRC_RESOURCE_HINT_BUDGET_BYTES bounds the at-rest bytes (the held body, its sibling
// coding once made, the variant bodies) of the entries that are NOT in the current captured state.
// The walk goes in ascending priority and admits entries while they fit; from the first entry that
// does not fit on, every entry outside the state is dropped (a strict priority prefix). An entry in
// the state costs nothing and is always admitted. A dropped entry is unhinted wherever it was sent.
//
// Sinks. Each live /15 connection and the /15 file sinks keep a Sent set; diff() turns the table
// into that sink's records for one frame: first the unhints (sent hashes that left the table or the
// budget), then the hints of admitted entries not yet sent and not in the captured state (its
// transactions name those), in priority order, at most `max` in all.
// A hash stays servable from its hint until its unhint has been sent on every sink that hinted it
// (pinned()).
//
// Agreement (rs_hint_meta.h). No hint is left in force on a sink beside a texture its state holds
// that states something else. A live connection withdraws such a hint ahead of the transaction that
// brings the texture (withdraw()) and holds a new one back (diff(), Viewer::textures); the file
// publisher does both at publication (rs_publish.h). A withdrawn or held-back hash is `spent`.
//
// Engine-free and single-threaded: the frame callback owns the table and every Sent set.

#ifndef GRC_RS_HINTS_H
#define GRC_RS_HINTS_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "rs2_snapshot.h"
#include "rs_captured.h"
#include "rs_gate8_policy.h"
#include "rs_hint_meta.h"

namespace grc {
namespace rs {
namespace hints {

// Hints plus unhints a sink gets per frame callback (render-stream.md "Resource hint and unhint records":
// the host bounds how many it sends per frame).
inline constexpr std::size_t kPerFrame = 64;
// GRC_RESOURCE_HINT_BUDGET_BYTES' default: 256 MiB.
inline constexpr std::uint64_t kDefaultBudgetBytes = 268435456ull;

// Gate sabotages (GRC_HINT_SABOTAGE): `hint-unknown-hash` adds one hint of a random hash the host
// cannot serve; `hint-early-unhint` unhints every hint on the frame after it was sent while the
// texture stays; `hint-edited-path` sends the registry path even when the texture was edited.
enum class Sabotage : std::uint8_t { None, UnknownHash, EarlyUnhint, EditedPath };
bool parse_sabotage(const char *value, Sabotage *out, std::string *why);
const char *sabotage_name(Sabotage sabotage);

// sent only while the texture is pristine (the registry's `edited` bit
// clear), unless the hint-edited-path sabotage is on.
inline bool keep_path(bool edited, Sabotage sabotage) {
  return !edited || sabotage == Sabotage::EditedPath;
}

// Registry metadata for a ready create or warm source. An empty path means no registry path.
struct SourceCandidate {
  std::uint64_t rid;
  std::string path;
  bool edited;
  rs2::HintCause origin;
};

struct SelectedSource {
  std::size_t source_index;
  rs2::HintCause cause;
  std::size_t path_index;
};

// In integrator mode, mark listed paths seen (including edited sources) in the arm's
// path_seen vector, indexed by paths.index. Only pristine matches are selected.
std::vector<SelectedSource> select_sources(ResourceHintMode mode, const ResourceHintPaths &paths,
                                           const std::vector<SourceCandidate> &sources,
                                           std::vector<bool> &path_seen);

// One candidate. `hint.priority` is ignored (the table numbers entries in add order).
struct Source {
  rs2::ResourceHint hint;
  std::uint64_t rid = 0;
  rs2::HintCause origin = rs2::HintCause::Create;  // create or warm, for leavers
  PayloadPtr body;  // the decoded payload (null only for the unknown-hash sabotage's entry)
  std::vector<std::pair<std::string, PayloadPtr>> variant_bodies;  // (variant hash, body)
  GeneratedHold hold;  // Entry::hold
  std::uint64_t version = 0;  // Entry::version
};

struct Entry {
  rs2::ResourceHint hint;  // priority assigned
  std::uint64_t rid = 0;
  rs2::HintCause origin = rs2::HintCause::Create;  // create or warm, for leavers
  PayloadPtr body;
  std::vector<std::pair<std::string, PayloadPtr>> variant_bodies;
  // Bodies an earlier record of this entry named and the current one does not. A sink that got that
  // record can still fetch them, so they are pinned with the entry.
  std::vector<std::pair<std::string, PayloadPtr>> earlier_bodies;
  std::shared_ptr<const std::vector<std::uint8_t>> record;
  // The record without ASTC, for a viewer whose session has no such variant. The same object as
  // `record` when it lists none.
  std::shared_ptr<const std::vector<std::uint8_t>> passthrough_record;
  // What `record` and `passthrough_record` state (the same object when they are).
  std::shared_ptr<const rs2::ResourceHint> described;
  std::shared_ptr<const rs2::ResourceHint> passthrough_described;
  // The ASTC variants that may still come for this image. A viewer that would use one of them gets no
  // hint: it would fetch the decoded body for nothing.
  GeneratedHold hold;
  std::uint64_t version = 0;  // the texture version the variants and `hold` were read at, 0 before any
  bool in_state = false;  // the current captured state names `hint.hash`
  bool admitted = false;  // within the budget: hinted
  bool removed = false;   // freed, changed or disarmed: unhinted wherever it was sent
};

// The bytes an entry holds at rest: body, its sibling once made (in `sibling` coding), variants. A body
// only ASTC variants name is left out, so the budget admits the same hints as on a host that makes
// none. The texture table shares that body once the scene names the texture. Until then it is extra
// memory, at most the ASTC bodies and their proofs of each warm entry.
using SiblingBytes = std::function<std::uint64_t(const PayloadPtr &)>;
std::uint64_t at_rest_bytes(const Entry &entry, const SiblingBytes &sibling);

class Table {
 public:
  void configure(std::uint64_t budget_bytes) {
    budget_ = budget_bytes;
    ++revision_;
  }
  std::uint64_t budget() const { return budget_; }

  // Adds a candidate with the next priority. False when its hash is in the table already.
  bool add(Source source, Sabotage sabotage = Sabotage::None);
  // Gives an entry the variants and the hold its texture has at `version`. A sink that already has the hint
  // is not hinted again.
  void refresh(const std::string &hash, std::uint64_t version, const GeneratedHold &hold,
               std::vector<rs2::TextureVariant> variants,
               std::vector<std::pair<std::string, PayloadPtr>> bodies);
  // Removes a hash from the table (unhinted on every sink that hinted it). False when absent.
  bool remove(const std::string &hash);
  // Removes every entry (disarm).
  void clear();
  // Marks which entries the current captured state names.
  void set_in_state(const std::function<bool(const std::string &)> &in_state);
  // The budget walk. Returns how many admitted entries it dropped.
  std::uint64_t walk(const SiblingBytes &sibling = nullptr);
  // Drops removed entries no sink still references (and no live entry shares the hash of).
  void collect(const std::function<bool(const std::string &)> &referenced);

  // Live entries (not removed), ascending priority.
  std::vector<const Entry *> live() const;
  const Entry *find(const std::string &hash) const;  // live only
  // A live or removed entry still held for `hash` (the pin source).
  const Entry *held(const std::string &hash) const;
  std::size_t size() const { return by_hash_.size(); }
  // The admitted, not-in-state at-rest bytes after the last walk.
  std::uint64_t admitted_bytes() const { return admitted_bytes_; }
  std::uint64_t next_priority() const { return next_priority_; }
  // Moves whenever an entry joined, left, was refreshed or let go, an admission changed or the budget
  // was set.
  std::uint64_t revision() const { return revision_; }

 private:
  std::uint64_t budget_ = kDefaultBudgetBytes;
  std::uint64_t next_priority_ = 0;
  std::uint64_t revision_ = 0;
  std::uint64_t admitted_bytes_ = 0;
  std::vector<std::shared_ptr<Entry>> order_;  // ascending priority, removed ones included
  std::unordered_map<std::string, std::shared_ptr<Entry>> by_hash_;  // live
  std::unordered_map<std::string, std::shared_ptr<Entry>> removed_;  // removed, still held
};

// One sink's hinted hashes.
struct Sent {
  struct Hinted {
    std::uint64_t frame = 0;  // the frame callback the hint went out in
    // Unhinted (hint-early-unhint, withdraw()) or held back by diff(): not in force, and never
    // hinted here while the table holds the entry.
    bool spent = false;
    std::shared_ptr<const rs2::ResourceHint> described{};  // as sent to this sink
  };
  std::map<std::string, Hinted> hinted;
  // 0 while nothing was ever hinted; otherwise a value no other change of any Sent has, so equal
  // revisions mean equal hashes. diff() and withdraw(), the writers of `hinted`, move it.
  std::uint64_t revision = 0;
  bool contains(const std::string &hash) const {
    const auto it = hinted.find(hash);
    return it != hinted.end() && !it->second.spent;
  }
};

struct Diff {
  std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> records;  // in send order
  std::vector<const Entry *> hinted;   // the entries hinted by this diff, in order
  std::vector<std::string> unhinted;   // the hashes unhinted by this diff, in order
};

// What a sink may be hinted. The default is a file sink, which gets every variant at once.
struct Viewer {
  bool astc = true;           // its session is of mode `astc`, or the host makes no ASTC
  BasisDemand demand;
  // The textures it holds once this callback's transaction, if any, reached it: a hint that
  // disagrees with one is held back. Null: not judged here (the file sinks' publisher does).
  const rs2::SharedTable<rs2::TextureEntry> *textures = nullptr;
};

// One sink's records for frame callback `frame`: unhints first, then hints in priority order, at
// most `max` records in all; `sent` is updated as if they were all delivered.
void diff(const Table &table, Sent *sent, std::uint64_t frame, Sabotage sabotage, std::size_t max,
          Diff *out, Viewer viewer = {});

// Before a sink that holds `previous` (null: judge every texture) gets a transaction to `target`:
// each hint in force there that a texture of `target` contradicts goes spent and its hash is
// appended to `out`, once, for the caller to unhint ahead of that transaction's records.
void withdraw(Sent *sent, const rs2::SharedTable<rs2::TextureEntry> *previous,
              const rs2::SharedTable<rs2::TextureEntry> &target, std::vector<std::string> *out);

// Every hash a GET must find now: each admitted live entry's hash and variant hashes, and each
// hash still hinted on one of `sinks` (removed or dropped entries until their unhint goes out),
// with the body to serve. Entries with no body (the unknown-hash sabotage) are left out.
void pinned(const Table &table, const std::vector<const Sent *> &sinks,
            std::map<std::string, PayloadPtr> *out);

// The budget walk and the pins, recomputed only when one of their inputs moved. One per table.
class Refresh {
 public:
  // table->set_in_state(in_state) and table->walk(sibling). `state_revision` moves whenever
  // `in_state` may answer differently, `sibling_generation` (read before the call) whenever
  // `sibling` may. Only Table::refresh() changes an entry's own bodies. Returns the admitted entries it dropped.
  std::uint64_t walk(Table *table, const std::function<bool(const std::string &)> &in_state,
                     std::uint64_t state_revision, const SiblingBytes &sibling,
                     std::uint64_t sibling_generation);
  // pinned() into `out` for the holder `holder`, or false (and `out` untouched) when that holder
  // was given the same pins by the last call.
  bool pins(const Table &table, const std::vector<const Sent *> &sinks, const void *holder,
            std::map<std::string, PayloadPtr> *out);
  std::uint64_t walks() const { return walks_; }
  std::uint64_t pin_builds() const { return pin_builds_; }

 private:
  bool walked_ = false;
  std::uint64_t walk_table_ = 0;
  std::uint64_t walk_state_ = 0;
  std::uint64_t walk_siblings_ = 0;
  std::uint64_t walks_ = 0;
  const void *pin_holder_ = nullptr;
  std::uint64_t pin_table_ = 0;
  std::vector<std::uint64_t> pin_sinks_;
  std::uint64_t pin_builds_ = 0;
};

}  // namespace hints
}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_HINTS_H
