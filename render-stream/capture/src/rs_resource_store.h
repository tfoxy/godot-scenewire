// The content-addressed resource store directory (render-stream.md "Out-of-band resources").
//
//   <dir>/sha256/<hash>.grt     one render-stream-texture/1 payload per hash, written once
//                               (temporary file + rename)
//   <dir>/sha256/<hash>.grm one render-stream-mesh/1 payload per hash (G5e, render-stream.md "Mesh payload"), the same way
//   <dir>/sha256/<hash>.grp     one render-stream-shader/1 payload per hash (G55d,
//                               render-stream.md "Shader payload"), the same way
//   <dir>/index.jsonl           per hash, in the order they were stored:
//                               {"hash","bytes","type":"texture-2d","format","width","height",
//                               "mipmaps","first_frame"} or {"hash","bytes","type":"mesh-surface",
//                               "primitive","format","vertex_count","index_count","first_frame"}
//                               or {"hash","bytes","type":"shader-code","code_bytes",
//                               "first_frame"}
//
// The publisher (rs_publish.h) puts every `ok` image hash and (G5e) every `ok` mesh's surface
// hash of each published snapshot that the store lacks. A write failure is the caller's sticky `resource-store-failed`.
//
// The `wrong-hash` sabotage lives here: the first hash first stored at or after the sabotage
// frame is written with its first data byte flipped, under its true name, so a receiver that
// verifies the SHA-256 against the name refuses it (`resource-hash-mismatch`). G2c2 serves the
// same corrupted copy over HTTP.
//
// Engine-free; main thread only (the frame callback), no lock.
//
// ServedResources (render-stream.md "Out-of-band resources")
// is the live serving side: the set of
// payloads a live host answers `GET <http_path><hash>` with, as the rs_ws ResourceSource. A hash
// is retained (servable) while it is in the current captured state (the published snapshot's
// payloads) or in the last transaction sent on some connection (that connection's base); every
// other hash is retired, and its bytes released, at the end of the frame callback. Two phases per
// callback, so a receiver can never ask for a hash before it is servable:
//   1. pin()     before the live hub sends anything: every payload the hub may send this callback
//                (the published snapshot, and a stale-coalesce copy) becomes servable;
//   2. retire()  after the sends: retained := current ∪ ⋃ bases exactly; the rest is retired.
// The bytes are the shared payload pointers the mirror copied at the hook, never copied again
// (wrong-hash's corrupted copy excepted). Sabotages: `unpin` (from its frame on, retire() ignores
// the bases), `drop-resource` (the first hash first pinned at or after its frame answers 404
// while retained), `wrong-hash` (corrupt(): that hash is served with its first data byte
// flipped, the same bytes the store directory holds) and (G6s) `retain-superseded` (from its
// frame on, retire() retires nothing at all: every pinned hash stays servable forever, so a long
// soak's retained set and bytes grow without bound -- the sabotage residency-bounded must catch).
// lookup() runs on the server's I/O thread
// and only takes this object's own mutex; everything else runs on the main thread.
#ifndef GRC_RS_RESOURCE_STORE_H
#define GRC_RS_RESOURCE_STORE_H

#include "rs_page_allocator.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rs2_snapshot.h"
#include "rs_basis_demand.h"
#include "rs_captured.h"
#include "rs_file_writer.h"
#include "rs_payload_recipe.h"
#include "rs_payload_rest.h"
#include "rs_ws.h"

namespace grc {
namespace rs {

class ResourceStore {
 public:
  ResourceStore() = default;
  ~ResourceStore();
  ResourceStore(const ResourceStore &) = delete;
  ResourceStore &operator=(const ResourceStore &) = delete;

  // Creates `dir/sha256/` and truncates `dir/index.jsonl`. `dir` must be absolute.
  bool open(const std::string &dir, std::string *error);
  void close();
  bool is_open() const { return index_ != nullptr; }
  const std::string &dir() const { return dir_; }

  // wrong-hash sabotage: corrupt the first payload first stored at or after `frame` (0: off).
  void set_wrong_hash_frame(std::uint64_t frame) { wrong_hash_frame_ = frame; }

  enum class Put : std::uint8_t { Stored, Present, Failed };
  // Stores `payload` (a complete GRT1 payload whose SHA-256 is `entry.hash`) unless the store
  // already holds that hash. `entry` supplies the index line's shape.
  Put put(const rs2::TextureEntry &entry, const PayloadPtr &payload, std::uint64_t frame,
          std::string *error);
  // G8kp (render-stream.md "Textures and variants"): stores a `block` variant's GRT1 payload (its
  // SHA-256 is `variant.hash`) as `<hash>.grt`, the index line naming the variant's block format
  // and the entry's shape, as put() does.
  Put put_variant(const rs2::TextureEntry &entry, const rs2::TextureVariant &variant,
                  const PayloadPtr &payload, std::uint64_t frame, std::string *error);
  // Stores a complete GRM1 payload whose SHA-256 is `surface.hash` (G5e), as put() does.
  Put put_opacity(const std::string &hash, const PayloadPtr &payload,
                  std::uint64_t frame, std::string *error);
  Put put_mesh(const rs2::MeshSurface &surface, const PayloadPtr &payload, std::uint64_t frame,
               std::string *error);
  // Stores a complete GRP1 payload whose SHA-256 is `shader.hash` (G55d, render-stream.md "Shader payload"), as put() does: `<dir>/sha256/<hash>.grp`, index type "shader-code".
  Put put_shader(const rs2::ShaderEntry &shader, const PayloadPtr &payload, std::uint64_t frame,
                 std::string *error);

  // P3-CAP: queue the file I/O of every later put on `writer` (nullptr: write synchronously).
  // Stored then means "queued"; a failed write fails a later put (FileWriter is sticky), and
  // close() drains the writer first. The writer must outlive this store's open period.
  void set_writer(FileWriter *writer) { writer_ = writer; }

  bool has(const std::string &hash) const { return hashes_.count(hash) != 0; }
  std::uint64_t hashes() const { return hashes_.size(); }
  std::uint64_t bytes() const { return bytes_; }
  // The hash the wrong-hash sabotage corrupted, or "".
  const std::string &corrupted_hash() const { return corrupted_; }

  // The offset of a GRT1 payload's first data byte (magic, meta length, meta, data length), or
  // 0 when the payload is too short to say.
  static std::size_t first_data_offset(const PageBytes &payload);

 private:
  Put put_bytes(const std::string &hash, const char *extension, const std::string &index_fields,
                const PayloadPtr &payload, std::uint64_t frame, std::string *error);
  // The payload file (temp + rename) and its index line; runs on the writer thread when one is set.
  static bool write_payload_file(const std::string &final_path,
                                 const PageBytes &payload, bool corrupt,
                                 std::FILE *index, const std::string &line,
                                 const std::string &index_path, std::string *error);

  FileWriter *writer_ = nullptr;
  std::string dir_;
  std::FILE *index_ = nullptr;
  // P3-CAP: probed for every payload of every publication (hundreds of thousands of mesh hashes
  // in a long game session), never iterated: hashed, not ordered.
  std::unordered_set<std::string> hashes_;
  std::uint64_t bytes_ = 0;
  std::uint64_t wrong_hash_frame_ = 0;
  std::string corrupted_;
};

// One change to the servable set, for the hook log (rs_resource_log.h serve_event).
struct ServeEvent {
  const char *op = "pin";  // "pin" | "retire"
  std::string hash;
  std::uint64_t bytes = 0;
  const char *reason = "";  // pin: "current"; retire: "superseded" | "unpin"
  bool sabotage = false;    // drop-resource's pin of the dropped hash
};

// SERVED-MAP: the served set's key, fixed width and binary.
//
// The payload map's keys stay `std::string` (they are the wire hashes the mirror and its entries
// name). The served set is probed by every HTTP GET, every pin, every retirement candidate and the
// budget, so its key is a content hash's 32 bytes rather than its 64-character spelling: no
// allocation per node, none per lookup, and no string to copy. Only content hashes are served: a
// payload map never holds a dynamic surface's capture-local key (rs_captured.h Captured).
//
// The order is the `std::string` order the full walk's pin and retire events use: the digests in
// hexadecimal order.
class ServedKey {
 public:
  static constexpr std::size_t kDigestBytes = 32;

  ServedKey() = default;

  // A content hash (64 lowercase hex, the wire spelling) decodes to its 32 bytes. Any other text,
  // which a request may name, gives the default key: not a hash, and in no served set.
  static ServedKey from(std::string_view key) {
    ServedKey out;
    if (key.size() != 2 * kDigestBytes) {
      return out;
    }
    for (std::size_t i = 0; i < kDigestBytes; ++i) {
      const int hi = hex_value(key[2 * i]);
      const int lo = hex_value(key[2 * i + 1]);
      if (hi < 0 || lo < 0) {
        return ServedKey();
      }
      out.bytes_[1 + i] = static_cast<std::uint8_t>(hi << 4 | lo);
    }
    out.bytes_[0] = 1;
    return out;
  }

  // The key's wire spelling: 64 lowercase hex, or empty for a key that is not a hash.
  std::string wire() const {
    static const char kDigits[] = "0123456789abcdef";
    if (!is_hash()) {
      return std::string();
    }
    std::string out(2 * kDigestBytes, '\0');
    for (std::size_t i = 0; i < kDigestBytes; ++i) {
      out[2 * i] = kDigits[bytes_[1 + i] >> 4];
      out[2 * i + 1] = kDigits[bytes_[1 + i] & 0xf];
    }
    return out;
  }

  bool is_hash() const { return bytes_[0] != 0; }
  bool operator<(const ServedKey &other) const { return bytes_ < other.bytes_; }
  bool operator==(const ServedKey &other) const { return bytes_ == other.bytes_; }
  bool operator!=(const ServedKey &other) const { return bytes_ != other.bytes_; }

 private:
  static int hex_value(char c) {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    return -1;
  }

  // [0]: 1 for a content hash, 0 for none; [1..]: the digest.
  std::array<std::uint8_t, 1 + kDigestBytes> bytes_{};
};

class ServedResources : public live::ResourceSource {
 public:
  ServedResources() = default;
  // Viewers still counted leave with the set, so they cannot keep a later one from holding recipes.
  ~ServedResources() override;
  ServedResources(const ServedResources &) = delete;
  ServedResources &operator=(const ServedResources &) = delete;

  // Sabotage frames (0: off).
  void set_unpin_frame(std::uint64_t frame) { unpin_frame_ = frame; }
  void set_drop_frame(std::uint64_t frame) { drop_frame_ = frame; }
  // retain-superseded: from `frame` on, retire() stops retiring
  // superseded hashes (every hash it ever pinned stays servable, including `unpin`'s own
  // candidates), so the retained set and its bytes grow for as long as content keeps changing --
  // the host-side half of the soak's residency-bounded check.
  void set_retain_superseded_frame(std::uint64_t frame) { retain_superseded_frame_ = frame; }
  // wrong-hash: from now on `hash` is served with its first data byte flipped.
  void corrupt(const std::string &hash);
  // HC4b sabotage `serve-skip` (env GRC_HC_SABOTAGE, never on the wire): a map that differs from
  // the last retained one pins nothing new (from the first map on), so its new hashes answer 404.
  void set_serve_skip(bool on);
  // HC4b shadow oracle (GRC_HC_SHADOW=1): every retire() and retained_bytes_beyond() is also done
  // by the full walk and compared; the first difference is kept (shadow_failure()).
  void set_shadow(bool on);
  std::string shadow_failure() const;

  // Phase 1: every payload of `maps` becomes servable (reason "current"). Appends the new pins.
  void pin(const std::vector<const PayloadMap *> &maps, std::uint64_t frame,
           std::vector<ServeEvent> *events);
  // Phase 2: retained := `current` ∪ every base in `bases` (only `current` once the unpin
  // sabotage's frame is reached); everything else is retired. Appends the pins and retirements.
  void retire(const PayloadMap &current, const std::vector<const PayloadMap *> &bases,
              std::uint64_t frame, std::vector<ServeEvent> *events);

  // I/O thread: the identity bytes to serve for `hash`, or null (404). TDR: a body coded at rest
  // is inflated for the caller (counted, rs_payload_rest.h `get`), outside the mutex. A recipe
  // without its bytes is never made or waited for here: null.
  std::shared_ptr<const PageBytes> lookup(std::string_view hash) override;
  // G8kz, TDR: the stored body of a retained payload when it is held coded with `coding` (made
  // once where it was built, rs_payload_rest.h), or its sibling body when `coding` is the host's
  // second coding and that is made; null otherwise, and that sibling is then started for a later
  // request (never on this thread). Never compresses or waits.
  std::shared_ptr<const PageBytes> lookup_coded(std::string_view hash,
                                                                live::Coding coding) override;
  // TDR: one probe for a GET: the stored body when `accepted` is its coding, the sibling body
  // when `accepted` is the second coding and it is made, or its encode as `stream` (started here when
  // this is the body's first such request), else the identity. Never codes or waits.
  live::ResourceBody lookup_body(std::string_view hash, live::Coding accepted) override;
  // Never inflates (the identity size is the held body's header); the sibling body as lookup_coded.
  bool lookup_coded_body(std::string_view hash, live::Coding coding, live::ResourceBody *out) override;
  // How sibling encodes reach the host's sibling pool (rs_payload_rest.h "Sibling coding"). Set
  // before the first pin; unset, no sibling is ever made (a gzip-only request gets the identity).
  // Called with no lock of this set held.
  void set_sibling_submit(SiblingSubmit submit) { siblings_ = make_sibling_queue(std::move(submit)); }
  // While there is one, a body's sibling is queued as the body becomes servable, not on demand; the
  // first queues every body already held.
  void whole_body_viewer(bool opened) override;
  bool contains(std::string_view hash) override;
  // render-stream.md "Resource hint and unhint records": the bodies hinted on some connection, servable besides
  // the retained set. retire() never touches them and they are not in retained_bytes() (they are
  // bodies the host holds at rest anyway, bounded by GRC_RESOURCE_HINT_BUDGET_BYTES). Replaces
  // the previous set; while a whole-body viewer is connected, each newly hinted body queues its
  // sibling encode behind the published ones.
  void set_hinted(std::map<std::string, PayloadPtr> hinted);
  std::uint64_t hinted() const;
  std::uint64_t hinted_siblings_queued() const;
  // served-at-rest: every retained body into `out` (each distinct body once, across `seen`).
  void census(RestCensus *out, std::unordered_set<const void *> *seen) const;

  // What the connected receivers need decoded (rs_payload_recipe.h). Every recipe held that a new need
  // covers is started here, the published ones first; one that becomes servable later is started then.
  void set_decoded_demand(const DecodedDemand &demand);
  // Whether whole-body viewers can be told of what is servable: every such body is made. Starts the
  // jobs that failed again.
  bool whole_bodies_ready();
  std::size_t awaited() const;  // the bodies it still waits for; none without a whole-body viewer
  // The bytes of the finished bodies the retained recipes hold, which no map weighs. Walks nothing.
  std::uint64_t materialized_bytes() const { return bytes_->made.load(); }

  // Any thread (locked).
  std::uint64_t retained() const;
  std::uint64_t retained_bytes() const;  // materialized_bytes() included
  std::set<std::string> retained_hashes() const;
  // The bytes every retained hash holds (budget accounting).
  PayloadMap retained_payloads() const;
  // P3-CAP: the bytes of the retained hashes none of `known` holds -- payload_union_bytes()'s
  // share of this set, without copying it. With the finished bodies of the recipes in known[0] that this
  // set does not hold yet, which neither those maps nor materialized_bytes() count.
  std::uint64_t retained_bytes_beyond(const std::vector<const PayloadMap *> &known) const;
  // Exceptional budget recount: skip the given-up copy-only hashes, including
  // their materialized recipe bodies. Includes materialized bytes of all other
  // served recipes and of the current map's unserved, finished recipes.
  std::uint64_t budget_bytes_excluding(const std::vector<const PayloadMap *> &known,
                                       const std::set<std::string> &excluded) const;
  // Recount an over-budget publication after its supplemental textures have left the view.
  std::uint64_t recount_after_flipbooks(const std::vector<const PayloadMap *> &known,
      const std::vector<const PayloadMap *> &bases, std::uint64_t retained_bytes,
      std::uint64_t limit, std::uint64_t frame, bool publishing_extras);
  struct Totals {
    std::uint64_t pinned = 0;            // pin events
    std::uint64_t retired = 0;           // retire events
    std::uint64_t retired_unpinned = 0;  // of which the unpin sabotage forced
    std::uint64_t retained_max = 0;
    std::uint64_t retained_bytes_max = 0;
  };
  Totals totals() const;
  std::string dropped_hash() const;

 private:
  PayloadPtr held_locked(std::string_view hash) const;
  bool add_locked(const std::string &hash, const PayloadPtr &payload, std::uint64_t frame,
                  std::vector<ServeEvent> *events);
  void note_max_locked();
  // A body joined served_ or hinted_: the whole-body viewers connected wait for it.
  void await_locked(const PayloadPtr &body);
  void retire_locked(const PayloadMap &current, const std::vector<const PayloadMap *> &bases,
                     std::uint64_t frame, std::vector<ServeEvent> *events);
  // Queues what became servable while a whole-body viewer is connected. Never under mutex_.
  void start_siblings(const std::vector<PayloadPtr> &published, const std::vector<PayloadPtr> &hinted);
  // every hash of
  // `map` is servable after this, added over its differences from the last retained current map.
  void add_map_locked(const PayloadMap &map, std::uint64_t frame, std::vector<ServeEvent> *events);
  bool known_locked(const PayloadMap &map) const;
  std::uint64_t beyond_full_locked(const std::vector<const PayloadMap *> &known) const;

  mutable std::mutex mutex_;
  // retained hash -> the bytes it is served with (SERVED-MAP: a fixed-width binary key, not its
  // 64-character spelling).
  // TDR: the body is the one the mirror holds, coded at rest when that shrank it; no second
  // (identity or coded) copy is kept here.
  std::map<ServedKey, PayloadPtr> served_;
  std::set<std::string> seen_;                // every hash ever pinned (drop-resource)
  const std::shared_ptr<HeldBytes> bytes_ = std::make_shared<HeldBytes>();  // of served_
  std::uint64_t unpin_frame_ = 0;
  std::uint64_t drop_frame_ = 0;
  std::uint64_t retain_superseded_frame_ = 0;
  std::string dropped_;
  ServedKey dropped_key_;  // `dropped_` as a key, so lookup() compares without spelling it out
  std::string corrupt_;
  Totals totals_;
  // HC4b: while `known_valid_`, served_ holds exactly every hash of `last_current_` and of each
  // of `last_bases_` (the maps the last retire() kept), plus `extras_`, the hashes pin() added
  // beyond them since; `pinned_` are maps known to be held whole since that retire(). Pin,
  // retire and the budget then walk only the maps' differences from those.
  bool known_valid_ = false;
  PayloadMap last_current_;
  std::vector<PayloadMap> last_bases_;
  std::vector<PayloadMap> pinned_;
  std::set<std::string> extras_;
  bool serve_skip_ = false;
  bool shadow_ = false;
  std::string shadow_failure_;
  std::shared_ptr<SiblingQueue> siblings_;  // set before serving, then only read
  std::int64_t whole_body_viewers_ = 0;
  std::vector<PayloadPtr> newly_served_;  // to queue once mutex_ is released (whole-body viewers)
  std::map<ServedKey, PayloadPtr> hinted_;  // set_hinted()
  std::uint64_t hinted_siblings_ = 0;       // sibling encodes queued for hinted bodies
  std::vector<PayloadPtr> awaited_;         // recipes to be made; empty without a whole-body viewer
};

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_RESOURCE_STORE_H
