// The persisted host texture cache.
//
// GRC_TEXTURE_CACHE_DIR=<dir> (outside any repository) turns it on, GRC_TEXTURE_CACHE_MAX_BYTES
// bounds the files it keeps (LRU by last use, 0 or unset: unbounded). The layout is the store
// directory's own: `sha256/<hash>.<ext>` (grt, grt.zst, ktx2 or gom1) for the bytes and `index-v1.jsonl` mapping each key to
// the variant's hash and size. A key is (source key, encoding, params_id): the source key is the
// SHA-256 of the hooked image as a GRT1 payload in its own format (D7), the encoding one of
// decoded|block|uastc|etc1s|astc|opacity|preview, and params_id names the producer and every setting that changes the
// bytes (previews use the decoded payload hash as their source). Examples are
// `engine-decompress/4.5.1` for the host decode, `basisu-1.60/uastc-l2/zstd6/linear` for
// the Basis encoder. The cache is agnostic of what the bytes are.
//
// A `grt.zst` file is one zstd frame of the body: its name is still the SHA-256 of the body, its
// index row also carries the body's size (`identity`), and the byte budget counts the file.
//
// Rules (D8): encoded bytes are stored, never regenerated; every file is verified against its
// name before it is served; a corrupt file is deleted (with every row that named it) and the
// caller derives and puts it again; index rows are hints, never trusted without the file. With no
// directory set the cache is disabled and the capture behaves exactly as before.
//
// Pure C++17, no engine types: unit-testable without a Godot process (rs_texture_cache_test).
#ifndef GRC_RS_TEXTURE_CACHE_H
#define GRC_RS_TEXTURE_CACHE_H

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "rs_page_allocator.h"

namespace grc {
namespace rs {

struct CacheConfig {
  std::string dir;               // empty: disabled
  std::uint64_t max_bytes = 0;   // 0: unbounded
  std::vector<std::string> write_encodings = {};  // empty: all encodings
};

// Parses the cache environment (null means unset). False names the invalid variable.
bool parse_cache_config(const char *dir, const char *max_bytes, const char *encodings, CacheConfig *out,
                        std::string *error);

struct CacheKey {
  std::string source;    // 64 lowercase hex: source content hash (decoded hash for previews)
  std::string encoding;  // decoded | block | uastc | etc1s | astc | opacity | preview
  std::string params;    // [A-Za-z0-9._/+-]+
  bool operator<(const CacheKey &o) const {
    if (source != o.source) return source < o.source;
    if (encoding != o.encoding) return encoding < o.encoding;
    return params < o.params;
  }
};

bool cache_key_valid(const CacheKey &key);
bool cache_hash_valid(const std::string &hash);

struct CacheStats {
  std::int64_t hits = 0;
  std::int64_t misses = 0;
  std::int64_t corrupt = 0;   // cache reads that failed verify-against-name
  std::int64_t puts = 0;
  std::int64_t evicted = 0;   // files removed by the byte budget
  std::int64_t bytes_hit = 0;
  std::int64_t bytes_put = 0;
  std::int64_t entries = 0;   // index rows now
  std::int64_t files = 0;     // distinct files now
  std::int64_t bytes = 0;     // their total size
};

enum class CacheResult { Hit, Miss, Corrupt };

class TextureCache {
 public:
  // Creates the directory layout and loads (and, when it has grown, compacts) the index. False
  // with *error when the directory cannot be used.
  bool open(const CacheConfig &config, std::string *error);
  void close();
  bool enabled() const;

  // The verified bytes for `key`. Hit: *bytes and *hash set (the file's name, equal to the
  // SHA-256 of its content, after inflating a `grt.zst`). Corrupt: the file did not match its
  // name or size. Miss: no row or no
  // readable file. Missing and corrupt files are pruned from the index when they can be removed.
  CacheResult get(const CacheKey &key, std::vector<std::uint8_t> *bytes, std::string *hash);
  CacheResult get(const CacheKey &key, PageBytes *bytes, std::string *hash);

  // Stores the caller's bytes and SHA-256 under `key` and applies the byte budget. The first
  // writer keeps its row while its file is live. On success, `stored_hash` (if given) names that
  // row's file. Use get() to verify and serve a different writer's bytes. An encoding excluded
  // from writes succeeds without touching the index and returns the caller's hash.
  // `ext` names the file's type; `grt.zst` stores `data` compressed.
  bool put(const CacheKey &key, const std::string &hash, const std::uint8_t *data,
           std::size_t size, const std::string &ext, std::string *stored_hash = nullptr);

  // Index lookup only (a hint: the file is not read).
  bool has(const CacheKey &key) const;
  // Forgets that `key` maps to `hash`, a verified body the caller cannot use under this key, so the
  // next put() can store the right one. The file stays while another key names it.
  void reject(const CacheKey &key, const std::string &hash);

  CacheStats stats() const;
  std::string dir() const;

 private:
  struct Row {
    std::string hash;
    std::string ext;
    std::uint64_t bytes = 0;     // the file's size
    std::uint64_t identity = 0;  // `grt.zst` only: the body's size
    std::uint64_t use = 0;
    bool same_file(const Row &other) const { return hash == other.hash && ext == other.ext; }
  };
  std::string file_path(const std::string &hash, const std::string &ext) const;
  void reset_index() const;
  bool refresh_locked() const;
  static std::string row_text(const CacheKey &key, const Row &row);
  static std::string delete_text(const CacheKey &key);
  static CacheResult read_payload(const std::string &path, const Row &row, PageBytes *data);
  bool append_locked(const std::string &text);
  bool drop_file_locked(const Row &row);
  void evict_locked(const Row &keep);
  std::uint64_t total_bytes_locked() const;
  void compact_locked();

  mutable std::mutex mutex_;
  std::atomic<bool> enabled_{false};  // written under mutex_; enabled() reads it without waiting for file work
  CacheConfig config_;
  mutable std::map<CacheKey, Row> rows_;
  mutable std::uint64_t clock_ = 0;
  mutable std::uint64_t index_generation_ = 0;
  mutable std::int64_t index_offset_ = 0;
  mutable std::int64_t lines_ = 0;
  std::uint64_t tmp_counter_ = 0;
  CacheStats stats_;
};

// The capture's process-wide cache (entry.cpp opens it at arm from the environment).
TextureCache &texture_cache();

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_TEXTURE_CACHE_H
