#include "rs_texture_cache.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <set>
#include <sstream>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/file.h>
#endif

#include "rs_file.h"
#include "rs_http_coding.h"
#include "rs_platform.h"
#include "rs_sha256.h"

namespace grc {
namespace rs {

namespace fs = std::filesystem;

namespace {

// Lock a stable file because compaction replaces the index. Order is always the instance mutex,
// then this lock. Each acquisition opens the lock independently, including within one process.
class IndexLock {
 public:
  explicit IndexLock(const std::string &dir) {
    const auto path = dir + "/index-v1.lock";
#ifdef _WIN32
    handle_ = ::CreateFileW(fs_path(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ != INVALID_HANDLE_VALUE) {
      OVERLAPPED offset{};
      if (!::LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &offset)) {
        ::CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
      }
    }
#else
    file_.reset(open_file(path, "ab"));
    if (file_) {
      int rc;
      do {
        rc = ::flock(::fileno(file_.get()), LOCK_EX);
      } while (rc == -1 && errno == EINTR);
      if (rc != 0) file_.reset();
    }
#endif
  }

  ~IndexLock() {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) {
      OVERLAPPED offset{};
      ::UnlockFileEx(handle_, 0, 1, 0, &offset);
      ::CloseHandle(handle_);
    }
#endif
  }
  IndexLock(const IndexLock &) = delete;
  IndexLock &operator=(const IndexLock &) = delete;

  explicit operator bool() const {
#ifdef _WIN32
    return handle_ != INVALID_HANDLE_VALUE;
#else
    return static_cast<bool>(file_);
#endif
  }

 private:
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  File file_;
#endif
};

bool write_file(const std::string &path, const char *mode, const void *data, std::size_t size) {
  auto *file = open_file(path, mode);
  if (!file) return false;
  const bool written = std::fwrite(data, 1, size, file) == size;
  return std::fclose(file) == 0 && written;
}

bool hex64(const std::string &s) {
  if (s.size() != 64) return false;
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool params_ok(const std::string &s) {
  if (s.empty() || s.size() > 128) return false;
  for (char c : s) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '/' || c == '+' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool encoding_ok(const std::string &s) {
  return s == "decoded" || s == "block" || s == "uastc" || s == "etc1s" || s == "astc" ||
         s == "opacity" || s == "preview";
}

constexpr const char *kCompressedExt = "grt.zst";
// No body is larger, so a damaged index row cannot ask for an absurd allocation.
constexpr std::uint64_t kMaxIdentityBytes = 1ull << 30;

bool ext_ok(const std::string &s) {
  return s == "grt" || s == "ktx2" || s == "gom1" || s == kCompressedExt;
}

// The little JSON the index needs: flat objects of strings and non-negative integers, written by
// this file only. Unknown or malformed rows are skipped (index rows are hints).
bool parse_row(const std::string &line, std::map<std::string, std::string> *out) {
  out->clear();
  std::size_t i = 0;
  auto skip = [&]() {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
  };
  skip();
  if (i >= line.size() || line[i] != '{') return false;
  ++i;
  while (true) {
    skip();
    if (i < line.size() && line[i] == '}') return true;
    if (i >= line.size() || line[i] != '"') return false;
    const std::size_t k0 = ++i;
    while (i < line.size() && line[i] != '"') ++i;
    if (i >= line.size()) return false;
    const std::string key = line.substr(k0, i - k0);
    ++i;
    skip();
    if (i >= line.size() || line[i] != ':') return false;
    ++i;
    skip();
    std::string value;
    if (i < line.size() && line[i] == '"') {
      const std::size_t v0 = ++i;
      while (i < line.size() && line[i] != '"') ++i;
      if (i >= line.size()) return false;
      value = line.substr(v0, i - v0);
      ++i;
    } else {
      const std::size_t v0 = i;
      while (i < line.size() && line[i] != ',' && line[i] != '}') ++i;
      value = line.substr(v0, i - v0);
      while (!value.empty() && value.back() == ' ') value.pop_back();
    }
    (*out)[key] = value;
    skip();
    if (i < line.size() && line[i] == ',') ++i;
  }
}

bool parse_u64(const std::string &s, std::uint64_t *out) {
  if (s.empty()) return false;
  std::uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    const auto digit = static_cast<std::uint64_t>(c - '0');
    if (v > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) return false;
    v = v * 10 + digit;
  }
  *out = v;
  return true;
}

}  // namespace

bool cache_hash_valid(const std::string &hash) { return hex64(hash); }

bool cache_key_valid(const CacheKey &key) {
  return hex64(key.source) && encoding_ok(key.encoding) && params_ok(key.params);
}

bool parse_cache_config(const char *dir, const char *max_bytes, const char *encodings, CacheConfig *out,
                        std::string *error) {
  *out = CacheConfig();
  const std::string d = dir != nullptr ? dir : "";
  const std::string m = max_bytes != nullptr ? max_bytes : "";
  if (!m.empty()) {
    std::uint64_t v = 0;
    if (!parse_u64(m, &v)) {
      *error = "GRC_TEXTURE_CACHE_MAX_BYTES must be a non-negative integer (bytes), got '" + m + "'";
      return false;
    }
    if (d.empty()) {
      *error = "GRC_TEXTURE_CACHE_MAX_BYTES needs GRC_TEXTURE_CACHE_DIR";
      return false;
    }
    out->max_bytes = v;
  }
  const std::string list = encodings != nullptr ? encodings : "";
  if (!list.empty()) {
    if (d.empty()) {
      *error = "GRC_TEXTURE_CACHE_ENCODINGS needs GRC_TEXTURE_CACHE_DIR";
      return false;
    }
    std::size_t start = 0;
    for (;;) {
      const std::size_t comma = list.find(',', start);
      const std::string encoding = list.substr(start, comma - start);
      if (!encoding_ok(encoding)) {
        *error = "invalid encoding in GRC_TEXTURE_CACHE_ENCODINGS: '" + encoding + "'";
        return false;
      }
      out->write_encodings.push_back(encoding);
      if (comma == std::string::npos) break;
      start = comma + 1;
    }
  }
  out->dir = d;
  return true;
}

CacheResult TextureCache::read_payload(const std::string &path, const Row &row, PageBytes *data) {
  data->clear();
  File in(open_file(path, "rb"));
  if (!in) return CacheResult::Miss;
  if (!file_read_all(in.get(), data)) return CacheResult::Miss;
  in.reset();  // Close the file before hashing, so it can be evicted during verification.
  if (data->size() != row.bytes) return CacheResult::Corrupt;
  if (row.ext == kCompressedExt) {
    PageBytes body(static_cast<std::size_t>(row.identity));
    if (!http_coding::zstd_decompress_progressive(data->data(), data->size(), body.data(), body.size(),
                                                  [](std::size_t) { return true; })) {
      return CacheResult::Corrupt;
    }
    *data = std::move(body);
  }
  return sha256_hex(data->data(), data->size()) == row.hash ? CacheResult::Hit : CacheResult::Corrupt;
}

std::string TextureCache::file_path(const std::string &hash, const std::string &ext) const {
  return config_.dir + "/sha256/" + hash + "." + ext;
}

bool TextureCache::open(const CacheConfig &config, std::string *error) {
  std::lock_guard<std::mutex> lock(mutex_);
  enabled_ = false;
  stats_ = CacheStats();
  reset_index();
  index_generation_ = 0;
  config_ = config;
  if (config.dir.empty()) {
    return true;
  }
  std::error_code ec;
  fs::create_directories(fs_path(config.dir) / "sha256", ec);
  if (ec) {
    *error = "GRC_TEXTURE_CACHE_DIR '" + config.dir + "' is not usable: " + ec.message();
    return false;
  }
  const IndexLock index_lock(config.dir);
  if (!index_lock || !refresh_locked()) {
    *error = "GRC_TEXTURE_CACHE_DIR '" + config.dir + "' cannot lock or load its index";
    return false;
  }
  if (lines_ > static_cast<std::int64_t>(rows_.size()) * 2 + 16) compact_locked();
  enabled_ = true;
  return true;
}

void TextureCache::reset_index() const {
  rows_.clear();
  clock_ = 0;
  lines_ = 0;
  index_offset_ = 0;
}

bool TextureCache::refresh_locked() const {
#ifdef _WIN32
  const auto seek = ::_fseeki64;
  const auto tell = ::_ftelli64;
#else
  const auto seek = ::fseeko;
  const auto tell = ::ftello;
#endif
  std::uint64_t generation = 0;
  {
    File marker(open_file(config_.dir + "/index-v1.generation", "rb"));
    if (marker) {
      std::string line;
      if (!file_getline(marker.get(), &line) || !parse_u64(line, &generation)) return false;
    } else if (errno != ENOENT) {
      return false;
    }
  }
  if (generation != index_generation_) {
    reset_index();
    index_generation_ = generation;
  }
  const std::string index = config_.dir + "/index-v1.jsonl";
  File in(open_file(index, "rb"));
  if (!in) {
    if (errno != ENOENT) return false;
    reset_index();
    return true;
  }
  if (seek(in.get(), 0, SEEK_END) != 0) return false;
  const auto end = tell(in.get());
  if (end < 0) return false;
  if (end < index_offset_) reset_index();
  if (end == index_offset_) return true;
  if (seek(in.get(), index_offset_, SEEK_SET) != 0) return false;

  std::string line;
  std::map<std::string, std::string> f;
  while (file_getline(in.get(), &line) && !std::feof(in.get()) && !std::ferror(in.get())) {
    index_offset_ += static_cast<std::int64_t>(line.size()) + 1;
    if (line.empty()) continue;
    ++lines_;
    if (!parse_row(line, &f)) continue;
    CacheKey key{f["source"], f["encoding"], f["params"]};
    if (!cache_key_valid(key)) continue;
    if (f.count("del") != 0) {
      rows_.erase(key);
      continue;
    }
    Row row;
    row.hash = f["hash"];
    row.ext = f["ext"];
    if (!hex64(row.hash) || !ext_ok(row.ext) || !parse_u64(f["bytes"], &row.bytes) ||
        !parse_u64(f["use"], &row.use)) {
      continue;
    }
    if (row.ext == kCompressedExt && (!parse_u64(f["identity"], &row.identity) || row.identity == 0 ||
                                      row.identity > kMaxIdentityBytes)) {
      continue;
    }
    clock_ = std::max(clock_, row.use);
    rows_[key] = row;
  }
  if (std::ferror(in.get())) return false;
  if (index_offset_ != end) {
    // A writer can exit mid-row. Discard its unterminated suffix before the next append.
    in.reset();
    std::error_code ec;
    fs::resize_file(fs_path(index), static_cast<std::uintmax_t>(index_offset_), ec);
    if (ec) return false;
  }
  return true;
}

void TextureCache::close() {
  std::lock_guard<std::mutex> lock(mutex_);
  enabled_ = false;
  reset_index();
}

// The hooks ask on the game's thread, and mutex_ is held across file reads and writes.
bool TextureCache::enabled() const { return enabled_.load(std::memory_order_acquire); }

std::string TextureCache::dir() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return config_.dir;
}

std::string TextureCache::row_text(const CacheKey &key, const Row &row) {
  std::ostringstream out;
  out << "{\"v\":1,\"source\":\"" << key.source << "\",\"encoding\":\"" << key.encoding
      << "\",\"params\":\"" << key.params << "\",\"hash\":\"" << row.hash << "\",\"bytes\":"
      << row.bytes << ",\"ext\":\"" << row.ext << "\",\"use\":" << row.use;
  if (row.identity != 0) out << ",\"identity\":" << row.identity;
  out << "}\n";
  return out.str();
}

bool TextureCache::append_locked(const std::string &text) {
  if (!write_file(config_.dir + "/index-v1.jsonl", "ab", text.data(), text.size())) return false;
  index_offset_ += static_cast<std::int64_t>(text.size());
  ++lines_;
  return true;
}

void TextureCache::compact_locked() {
  const std::string index = config_.dir + "/index-v1.jsonl";
  const std::string marker = config_.dir + "/index-v1.generation";
  const std::string suffix = ".tmp." + std::to_string(process_id());
  const std::string tmp = index + suffix;
  const std::string marker_tmp = marker + suffix;
  File file(open_file(tmp, "wb"));
  if (!file) return;
  std::int64_t size = 0;
  bool written = true;
  for (const auto &kv : rows_) {
    const auto text = row_text(kv.first, kv.second);
    if (std::fwrite(text.data(), 1, text.size(), file.get()) != text.size()) {
      written = false;
      break;
    }
    size += static_cast<std::int64_t>(text.size());
  }
  written = (std::fclose(file.release()) == 0) && written;
  const auto next = std::to_string(index_generation_ + 1) + "\n";
  // Change the generation before replacing the index. If interrupted between renames, peers
  // reload the old index once. A replacement can never be mistaken for an append.
  if (!written || !write_file(marker_tmp, "wb", next.data(), next.size()) ||
      !replace_file(marker_tmp, marker) || !replace_file(tmp, index)) {
    remove_file(tmp);
    remove_file(marker_tmp);
    return;
  }
  ++index_generation_;
  index_offset_ = size;
  lines_ = static_cast<std::int64_t>(rows_.size());
}

std::string TextureCache::delete_text(const CacheKey &key) {
  std::ostringstream out;
  out << "{\"v\":1,\"del\":1,\"source\":\"" << key.source << "\",\"encoding\":\"" << key.encoding
      << "\",\"params\":\"" << key.params << "\"}\n";
  return out.str();
}

bool TextureCache::drop_file_locked(const Row &row) {
  std::error_code ec;
  fs::remove(fs_path(file_path(row.hash, row.ext)), ec);
  // Windows can refuse deletion while another process is reading. Keep its rows in that case
  // so a later eviction can retry it.
  if (ec) return false;
  for (auto it = rows_.begin(); it != rows_.end();) {
    if (!it->second.same_file(row)) {
      ++it;
      continue;
    }
    if (!append_locked(delete_text(it->first))) return false;
    it = rows_.erase(it);
  }
  return true;
}

using FileKey = std::pair<std::string, std::string>;

std::uint64_t TextureCache::total_bytes_locked() const {
  std::set<FileKey> seen;
  std::uint64_t total = 0;
  for (const auto &kv : rows_) {
    if (seen.emplace(kv.second.hash, kv.second.ext).second) total += kv.second.bytes;
  }
  return total;
}

void TextureCache::evict_locked(const Row &keep) {
  if (config_.max_bytes == 0) return;
  while (total_bytes_locked() > config_.max_bytes) {
    // The least recently used file: a file's recency is the newest use among its rows.
    std::map<FileKey, Row> newest;
    for (const auto &kv : rows_) {
      const Row &row = kv.second;
      if (row.same_file(keep)) continue;
      auto &latest = newest[{row.hash, row.ext}];
      if (latest.hash.empty() || row.use > latest.use) latest = row;
    }
    const auto victim = std::min_element(newest.begin(), newest.end(), [](const auto &a, const auto &b) {
      return a.second.use < b.second.use;
    });
    if (victim == newest.end() || !drop_file_locked(victim->second)) return;
    ++stats_.evicted;
  }
}

bool TextureCache::has(const CacheKey &key) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!enabled_) return false;
  const IndexLock index_lock(config_.dir);
  return index_lock && refresh_locked() && rows_.count(key) != 0;
}

void TextureCache::reject(const CacheKey &key, const std::string &hash) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!enabled_) return;
  const IndexLock index_lock(config_.dir);
  if (!index_lock || !refresh_locked()) return;
  const auto it = rows_.find(key);
  if (it == rows_.end() || it->second.hash != hash) return;
  const Row row = it->second;
  const auto shared = std::count_if(rows_.begin(), rows_.end(),
                                    [&row](const auto &kv) { return kv.second.same_file(row); }) > 1;
  if (!shared) drop_file_locked(row);
  else if (append_locked(delete_text(key))) rows_.erase(it);
}

CacheResult TextureCache::get(const CacheKey &key, std::vector<std::uint8_t> *bytes,
                              std::string *hash) {
  PageBytes mapped;
  const auto result = get(key, &mapped, hash);
  if (result == CacheResult::Hit) bytes->assign(mapped.begin(), mapped.end());
  return result;
}

CacheResult TextureCache::get(const CacheKey &key, PageBytes *bytes,
                              std::string *hash) {
  Row row;
  std::string path;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_ || !cache_key_valid(key)) {
      ++stats_.misses;
      return CacheResult::Miss;
    }
    auto it = rows_.find(key);
    if (it == rows_.end()) {
      const IndexLock index_lock(config_.dir);
      if (index_lock && refresh_locked()) it = rows_.find(key);
      if (it == rows_.end()) {
        ++stats_.misses;
        return CacheResult::Miss;
      }
    }
    row = it->second;
    path = file_path(row.hash, row.ext);
  }
  // Workers can read and verify cache hits in parallel.
  PageBytes data;
  auto result = read_payload(path, row, &data);
  std::lock_guard<std::mutex> lock(mutex_);
  if (enabled_ && path == file_path(row.hash, row.ext)) {
    const IndexLock index_lock(config_.dir);
    if (index_lock && refresh_locked()) {
      auto it = rows_.find(key);
      if (it != rows_.end() && (result != CacheResult::Hit || !it->second.same_file(row))) {
        // A peer may have repaired or replaced the file since the first read. Only remove
        // a file that still fails verification while writers are excluded.
        row = it->second;
        const auto current = file_path(row.hash, row.ext);
        result = read_payload(current, row, &data);
        std::error_code ec;
        if (result == CacheResult::Corrupt ||
            (result == CacheResult::Miss && !fs::exists(fs_path(current), ec) && !ec)) {
          drop_file_locked(row);
          it = rows_.end();
        }
      }
      if (result == CacheResult::Hit && it != rows_.end() && it->second.same_file(row)) {
        Row touched = it->second;
        touched.use = ++clock_;
        if (append_locked(row_text(key, touched))) it->second = touched;
      }
    }
  }
  if (result != CacheResult::Hit) {
    if (result == CacheResult::Corrupt) ++stats_.corrupt;
    else ++stats_.misses;
    return result;
  }
  ++stats_.hits;
  stats_.bytes_hit += static_cast<std::int64_t>(row.bytes);
  *bytes = std::move(data);
  *hash = row.hash;
  return CacheResult::Hit;
}

bool TextureCache::put(const CacheKey &key, const std::string &hash, const std::uint8_t *data,
                       std::size_t size, const std::string &ext, std::string *stored_hash) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (!enabled_ || !cache_key_valid(key) || !hex64(hash) || !ext_ok(ext) || data == nullptr) {
    return false;
  }
  const auto &encodings = config_.write_encodings;
  if (!encodings.empty() && std::find(encodings.begin(), encodings.end(), key.encoding) == encodings.end()) {
    if (stored_hash) *stored_hash = hash;
    return true;
  }
  PageBytes compressed;
  std::uint64_t identity = 0;
  if (ext == kCompressedExt) {
    if (size == 0 || size > kMaxIdentityBytes) return false;
    lock.unlock();  // other workers keep reading while this one compresses
    if (!http_coding::zstd_compress(data, size, &compressed)) return false;
    lock.lock();
    if (!enabled_) return false;
    identity = size;
    data = compressed.data();
    size = compressed.size();
  }
  const IndexLock index_lock(config_.dir);
  if (!index_lock || !refresh_locked()) return false;

  std::error_code ec;
  auto existing = rows_.find(key);
  if (existing != rows_.end()) {
    const Row winner = existing->second;
    const auto winner_path = fs_path(file_path(winner.hash, winner.ext));
    if (fs::file_size(winner_path, ec) == winner.bytes && !ec) {
      if (stored_hash) *stored_hash = winner.hash;
      return true;
    }
    if (!drop_file_locked(winner)) return false;
  }

  const std::string path = file_path(hash, ext);
  if (fs::file_size(fs_path(path), ec) != size || ec) {
    const std::string tmp = path + ".tmp." + std::to_string(process_id()) + "." +
                            std::to_string(++tmp_counter_);
    if (!write_file(tmp, "wb", data, size) || !replace_file(tmp, path)) {
      remove_file(tmp);
      return false;
    }
  }
  const Row row{hash, ext, size, identity, ++clock_};
  if (!append_locked(row_text(key, row))) return false;
  rows_[key] = row;
  ++stats_.puts;
  stats_.bytes_put += static_cast<std::int64_t>(size);
  evict_locked(row);
  if (stored_hash) *stored_hash = hash;
  return true;
}

CacheStats TextureCache::stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (enabled_) {
    const IndexLock index_lock(config_.dir);
    if (index_lock) refresh_locked();
  }
  CacheStats s = stats_;
  s.entries = static_cast<std::int64_t>(rows_.size());
  std::set<FileKey> files;
  for (const auto &kv : rows_) files.emplace(kv.second.hash, kv.second.ext);
  s.files = static_cast<std::int64_t>(files.size());
  s.bytes = static_cast<std::int64_t>(total_bytes_locked());
  return s;
}

TextureCache &texture_cache() {
  static TextureCache cache;
  return cache;
}

}  // namespace rs
}  // namespace grc
