// Unit tests for the persisted host texture cache (src/rs_texture_cache.*),
// with no engine: put/get across a reopen, verify-against-name, the delete of a
// corrupt file, the LRU byte budget (recency is the last use, a hit counts), hash sharing between
// keys, key validation, parallel gets, the config parser.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "rs_sha256.h"
#include "rs_texture_cache.h"
#include "test_paths.h"

namespace {

using grc::rs::CacheConfig;
using grc::rs::CacheKey;
using grc::rs::CacheResult;
using grc::rs::TextureCache;
namespace fs = std::filesystem;

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const char *what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::printf("FAIL: %s\n", what);
  }
}

std::string hex_of(char fill) { return std::string(64, fill); }

std::vector<std::uint8_t> bytes_of(std::size_t n, std::uint8_t seed) {
  std::vector<std::uint8_t> v(n);
  for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::uint8_t>(seed + i * 7);
  return v;
}

std::string hash_of(const std::vector<std::uint8_t> &v) {
  return grc::sha256_hex(v.data(), v.size());
}

CacheKey key_of(char source, const char *encoding = "decoded",
                const char *params = "engine-decompress/4.5.1") {
  return CacheKey{hex_of(source), encoding, params};
}

bool store(TextureCache &c, const CacheKey &k, const std::vector<std::uint8_t> &v,
           const char *ext = "grt") {
  return c.put(k, hash_of(v), v.data(), v.size(), ext);
}

void test_roundtrip_and_reopen(const std::string &dir) {
  TextureCache c;
  std::string err;
  check(c.open(CacheConfig{dir, 0}, &err), "open");
  const auto v = bytes_of(100, 1);
  check(store(c, key_of('a'), v), "put");
  std::vector<std::uint8_t> out;
  std::string h;
  check(c.get(key_of('a'), &out, &h) == CacheResult::Hit && out == v && h == hash_of(v), "hit");
  check(c.get(key_of('b'), &out, &h) == CacheResult::Miss, "miss on another source");
  check(c.get(key_of('a', "uastc", "basisu-1.60/uastc-l2/zstd6/linear"), &out, &h) ==
            CacheResult::Miss,
        "miss on another encoding and params");
  check(c.has(key_of('a')), "has");
  // The same bytes under a KTX2 key live in their own extension.
  const auto k2 = bytes_of(50, 9);
  check(store(c, key_of('a', "uastc", "basisu-1.60/uastc-l2/zstd6/linear"), k2, "ktx2"), "put ktx2");
  check(fs::exists(grc::rs::fs_path(dir + "/sha256/" + hash_of(k2) + ".ktx2")),
        "ktx2 file named by its hash");
  c.close();

  TextureCache d;
  check(d.open(CacheConfig{dir, 0}, &err), "reopen");
  check(d.get(key_of('a'), &out, &h) == CacheResult::Hit && out == v, "hit after reopen");
  check(d.get(key_of('a', "uastc", "basisu-1.60/uastc-l2/zstd6/linear"), &out, &h) ==
                CacheResult::Hit &&
            out == k2,
        "ktx2 hit after reopen");
  const auto s = d.stats();
  check(s.entries == 2 && s.files == 2 && s.bytes == 150, "stats after reopen");
}

void test_corrupt(const std::string &dir) {
  TextureCache c;
  std::string err;
  check(c.open(CacheConfig{dir, 0}, &err), "open corrupt");
  const auto v = bytes_of(64, 3);
  check(store(c, key_of('c'), v), "put c");
  check(store(c, key_of('d'), v), "put d, the same bytes under another key");
  const std::string path = dir + "/sha256/" + hash_of(v) + ".grt";
  {
    std::fstream f(grc::rs::fs_path(path), std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(10);
    char x = 0x55;
    f.write(&x, 1);
  }
  std::vector<std::uint8_t> out;
  std::string h;
  check(c.get(key_of('c'), &out, &h) == CacheResult::Corrupt, "a flipped byte is Corrupt");
  check(!fs::exists(grc::rs::fs_path(path)), "the corrupt file is deleted");
  check(!c.has(key_of('c')) && !c.has(key_of('d')), "every row naming it is gone");
  check(c.get(key_of('d'), &out, &h) == CacheResult::Miss, "the sibling key misses now");
  check(c.stats().corrupt == 1, "corrupt counted");
  check(store(c, key_of('c'), v), "re-derived and stored again");
  check(c.get(key_of('c'), &out, &h) == CacheResult::Hit && out == v, "hit after repair");

  // A truncated file and a missing one.
  const auto w = bytes_of(80, 5);
  check(store(c, key_of('e'), w), "put e");
  fs::resize_file(grc::rs::fs_path(dir + "/sha256/" + hash_of(w) + ".grt"), 40);
  check(c.get(key_of('e'), &out, &h) == CacheResult::Corrupt, "a truncated file is Corrupt");
  check(store(c, key_of('e'), w), "put e again");
  fs::remove(grc::rs::fs_path(dir + "/sha256/" + hash_of(w) + ".grt"));
  check(c.get(key_of('e'), &out, &h) == CacheResult::Miss, "a missing file is a Miss");
  check(!c.has(key_of('e')), "and its row is dropped");

  // The index survives a reopen after all that.
  c.close();
  TextureCache d;
  check(d.open(CacheConfig{dir, 0}, &err), "reopen after corruption");
  check(d.get(key_of('c'), &out, &h) == CacheResult::Hit, "repaired entry persisted");
  check(!d.has(key_of('d')) && !d.has(key_of('e')), "deleted rows stay deleted");
}

void test_compressed(const std::string &dir) {
  const auto astc = [](char source) { return key_of(source, "astc", "astcenc-5.3.0/4x4/ldr-linear/fastest"); };
  const auto path = [&dir](const std::string &hash) {
    return grc::rs::fs_path(dir + "/sha256/" + hash + ".grt.zst");
  };
  TextureCache c;
  std::string err;
  check(c.open(CacheConfig{dir, 0}, &err), "open compressed");
  // Rows written before this extension existed, beside the new one.
  const auto old = bytes_of(100, 1);
  check(store(c, key_of('a'), old) && store(c, key_of('a', "uastc", "p"), old, "ktx2"), "put plain bodies");
  std::vector<std::uint8_t> body(5000, 7);
  body[4321] = 9;
  check(store(c, astc('a'), body, "grt.zst"), "put a compressed body");
  const auto size = fs::file_size(path(hash_of(body)));
  check(size > 0 && size < 1000, "the file is smaller than the body");
  check(c.stats().bytes == static_cast<std::int64_t>(200 + size), "the budget counts the file, not the body");
  c.close();

  TextureCache d;
  check(d.open(CacheConfig{dir, 0}, &err), "reopen compressed");
  std::vector<std::uint8_t> out;
  std::string h;
  check(d.get(astc('a'), &out, &h) == CacheResult::Hit && out == body && h == hash_of(body),
        "a compressed body reads back under its own hash");
  check(d.get(key_of('a'), &out, &h) == CacheResult::Hit && out == old &&
            d.get(key_of('a', "uastc", "p"), &out, &h) == CacheResult::Hit && out == old,
        "plain entries are untouched");

  // A flipped payload byte and a frame header that claims another size.
  for (const std::streamoff at : {std::streamoff(size - 2), std::streamoff(5)}) {
    {
      std::fstream f(path(hash_of(body)), std::ios::in | std::ios::out | std::ios::binary);
      f.seekg(at);
      const char x = static_cast<char>(f.get() ^ 0xFF);
      f.seekp(at);
      f.put(x);
    }
    check(d.get(astc('a'), &out, &h) == CacheResult::Corrupt && !fs::exists(path(hash_of(body))),
          "a damaged frame is Corrupt and deleted");
    check(store(d, astc('a'), body, "grt.zst") && d.get(astc('a'), &out, &h) == CacheResult::Hit && out == body,
          "and can be stored again");
  }
  // A frame that inflates to other bytes of the same size.
  std::vector<std::uint8_t> other = body;
  other[10] = 1;
  check(store(d, astc('b'), other, "grt.zst"), "put another body");
  fs::copy_file(path(hash_of(other)), path(hash_of(body)), fs::copy_options::overwrite_existing);
  check(d.get(astc('a'), &out, &h) == CacheResult::Corrupt,
        "the identity hash is checked after inflating");

  // Two writers of one key: the first body stays, and the second learns its hash.
  TextureCache e;
  check(e.open(CacheConfig{dir, 0}, &err), "open the second writer");
  std::string stored;
  check(e.put(astc('b'), hash_of(body), body.data(), body.size(), "grt.zst", &stored) &&
            stored == hash_of(other) && e.get(astc('b'), &out, &h) == CacheResult::Hit && out == other,
        "the second writer adopts the first one's body");
}

void test_lru(const std::string &dir) {
  TextureCache c;
  std::string err;
  check(c.open(CacheConfig{dir, 250}, &err), "open lru");
  const auto a = bytes_of(100, 1), b = bytes_of(100, 2), cc = bytes_of(100, 3);
  check(store(c, key_of('a'), a), "put a");
  check(store(c, key_of('b'), b), "put b");
  std::vector<std::uint8_t> out;
  std::string h;
  check(c.get(key_of('a'), &out, &h) == CacheResult::Hit, "touch a: b is now the least recent");
  check(store(c, key_of('c'), cc), "put c: over budget");
  check(!c.has(key_of('b')), "b (least recently used) was evicted");
  check(c.has(key_of('a')) && c.has(key_of('c')), "a and c stay");
  check(!fs::exists(grc::rs::fs_path(dir + "/sha256/" + hash_of(b) + ".grt")), "b's file is gone");
  check(c.stats().evicted == 1 && c.stats().bytes == 200, "evicted counted, bytes within budget");
  // Recency survives a reopen.
  c.close();
  TextureCache d;
  check(d.open(CacheConfig{dir, 250}, &err), "reopen lru");
  const auto e = bytes_of(100, 4);
  check(store(d, key_of('e'), e), "put e");
  check(!d.has(key_of('a')) && d.has(key_of('c')) && d.has(key_of('e')),
        "after a reopen a (older than c) goes first");
  // A single entry over budget stays (nothing else to evict).
  const auto big = bytes_of(400, 8);
  check(store(d, key_of('f'), big), "put an entry over the whole budget");
  check(d.has(key_of('f')), "it is kept");
  check(!d.has(key_of('c')) && !d.has(key_of('e')), "and everything else went");
}

void test_sharing_and_validation(const std::string &dir) {
  TextureCache c;
  std::string err;
  check(c.open(CacheConfig{dir, 150}, &err), "open sharing");
  const auto v = bytes_of(100, 1);
  check(store(c, key_of('a'), v) && store(c, key_of('b'), v), "two keys, one file");
  check(c.stats().files == 1 && c.stats().bytes == 100 && c.stats().entries == 2,
        "one file counted once");
  const auto w = bytes_of(100, 2);
  check(store(c, key_of('c'), w), "put w over budget");
  check(!c.has(key_of('a')) && !c.has(key_of('b')) && c.has(key_of('c')),
        "evicting a shared file drops every key on it");

  check(!c.put(CacheKey{"nothex", "decoded", "p"}, hash_of(v), v.data(), v.size(), "grt"),
        "bad source refused");
  check(!c.put(key_of('a', "bogus"), hash_of(v), v.data(), v.size(), "grt"), "bad encoding refused");
  check(!c.put(key_of('a', "decoded", "has space"), hash_of(v), v.data(), v.size(), "grt"),
        "bad params refused");
  check(!c.put(key_of('a'), "short", v.data(), v.size(), "grt"), "bad hash refused");
  check(!c.put(key_of('a'), hash_of(v), v.data(), v.size(), "../x"), "bad ext refused");
  // A hash that is a traversal can never become a path: hex64 only.
  check(!c.put(key_of('a'), std::string(64, '/'), v.data(), v.size(), "grt"), "slash hash refused");
}

void test_parallel(const std::string &dir) {
  TextureCache c;
  std::string err;
  check(c.open(CacheConfig{dir, 0}, &err), "open parallel");
  std::vector<std::vector<std::uint8_t>> vs;
  for (int i = 0; i < 8; ++i) {
    vs.push_back(bytes_of(2000 + i, static_cast<std::uint8_t>(i)));
    check(store(c, key_of(static_cast<char>('0' + i)), vs.back()), "put parallel");
  }
  std::atomic<int> bad{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&]() {
      for (int round = 0; round < 50; ++round) {
        for (int i = 0; i < 8; ++i) {
          std::vector<std::uint8_t> out;
          std::string h;
          if (c.get(key_of(static_cast<char>('0' + i)), &out, &h) != CacheResult::Hit ||
              out != vs[static_cast<std::size_t>(i)]) {
            ++bad;
          }
        }
      }
    });
  }
  for (auto &t : threads) t.join();
  check(bad.load() == 0, "parallel gets all hit with the right bytes");
  check(c.stats().hits == 4 * 50 * 8, "hits counted");
}

void test_config() {
  CacheConfig cfg;
  std::string err;
  check(grc::rs::parse_cache_config(nullptr, nullptr, nullptr, &cfg, &err) && cfg.dir.empty(), "unset");
  check(grc::rs::parse_cache_config("/x", "1048576", nullptr, &cfg, &err) && cfg.max_bytes == 1048576,
        "dir and max");
  check(!grc::rs::parse_cache_config("/x", "12abc", nullptr, &cfg, &err) &&
            err.find("GRC_TEXTURE_CACHE_MAX_BYTES") != std::string::npos,
        "bad max named");
  check(!grc::rs::parse_cache_config(nullptr, "10", nullptr, &cfg, &err), "max without dir refused");
  check(grc::rs::parse_cache_config("", "", nullptr, &cfg, &err) && cfg.dir.empty(), "empty is unset");
  check(grc::rs::parse_cache_config("/x", nullptr, "astc,opacity", &cfg, &err) &&
            cfg.write_encodings == std::vector<std::string>{"astc", "opacity"},
        "astc is a cache encoding");
  check(grc::rs::parse_cache_config("/x", nullptr, "uastc,preview", &cfg, &err) &&
            cfg.write_encodings == std::vector<std::string>{"uastc", "preview"},
        "parse the cache write allowlist");
  check(!grc::rs::parse_cache_config("/x", nullptr, "uastc,", &cfg, &err) &&
            err.find("GRC_TEXTURE_CACHE_ENCODINGS") != std::string::npos,
        "reject an empty encoding in the allowlist");
}

void test_compaction(const std::string &dir) {
  TextureCache c;
  std::string err;
  check(c.open(CacheConfig{dir, 0}, &err), "open compaction");
  const auto v = bytes_of(32, 1);
  check(store(c, key_of('a'), v), "put");
  std::vector<std::uint8_t> out;
  std::string h;
  for (int i = 0; i < 100; ++i) c.get(key_of('a'), &out, &h);  // 100 touch rows
  c.close();
  TextureCache d;
  check(d.open(CacheConfig{dir, 0}, &err), "reopen compacts");
  std::ifstream in(grc::rs::fs_path(dir + "/index-v1.jsonl"));
  int lines = 0;
  std::string line;
  while (std::getline(in, line)) ++lines;
  check(lines == 1, "the grown index was rewritten to one row per entry");
  check(d.get(key_of('a'), &out, &h) == CacheResult::Hit, "and still hits");
}

void test_shared_writers(const std::string &dir) {
  const CacheConfig config{dir, 0};
  TextureCache first, second;
  std::string error;
  check(first.open(config, &error) && second.open(config, &error), "open two cache writers");
  auto key = [](int i) {
    return key_of("0123456789ab"[i], "uastc", "basisu-1.60/uastc-l1/zstd6/linear");
  };
  std::vector<std::uint8_t> out;
  std::string hash;
  check(first.get(key(4), &out, &hash) == CacheResult::Miss &&
            second.get(key(4), &out, &hash) == CacheResult::Miss,
        "both encoders see the overlapping key cold");
  // Model independently encoded bytes: the same source and params can yield different hashes.
  std::atomic<int> failed_puts{0};
  auto write = [&](TextureCache &cache, int start, std::uint8_t seed) {
    for (int i = start; i < start + 8; ++i) {
      if (!store(cache, key(i), bytes_of(128 + i, seed), "ktx2")) ++failed_puts;
    }
  };
  std::thread a(write, std::ref(first), 0, 1);
  std::thread b(write, std::ref(second), 4, 2);
  a.join();
  b.join();
  check(failed_puts == 0, "both cache writers complete");
  {
    std::ifstream index(grc::rs::fs_path(dir + "/index-v1.jsonl"), std::ios::binary);
    std::string line;
    int rows = 0;
    bool intact = true;
    while (std::getline(index, line)) {
      ++rows;
      intact = intact && !index.eof() && line.rfind("{\"v\":1,\"source\":\"", 0) == 0 &&
               !line.empty() && line.back() == '}';
    }
    check(rows == 12 && intact, "shared index has one complete insertion per key");
  }
  const auto files = fs::directory_iterator(grc::rs::fs_path(dir + "/sha256"));
  check(std::distance(files, fs::directory_iterator()) == 12, "losing encodes leave no files");
  for (int i = 0; i < 12; ++i) {
    std::vector<std::uint8_t> peer_out;
    std::string peer_hash;
    check(first.get(key(i), &out, &hash) == CacheResult::Hit &&
              second.get(key(i), &peer_out, &peer_hash) == CacheResult::Hit &&
              out == peer_out && hash == peer_hash && hash == hash_of(out) &&
              ((i < 8 && out == bytes_of(128 + i, 1)) ||
               (i >= 4 && out == bytes_of(128 + i, 2))),
          "both open instances serve the same verified winner");
  }
  check(first.get(key(4), &out, &hash) == CacheResult::Hit, "read the overlapping key's winner");
  const auto different = bytes_of(180, 5);
  std::string stored_hash;
  check(second.put(key(4), hash_of(different), different.data(), different.size(), "ktx2",
                   &stored_hash) &&
            stored_hash == hash,
        "put reports the first writer's hash to the losing encoder");
  // These hits have grown the index past its compaction threshold.
  for (int i = 0; i < 8; ++i) first.get(key(0), &out, &hash);
  TextureCache compactor;
  check(compactor.open(config, &error) && compactor.stats().entries == 12,
        "compaction loads every writer's rows");
  {
    std::ifstream index(grc::rs::fs_path(dir + "/index-v1.jsonl"));
    std::string line;
    int rows = 0;
    while (std::getline(index, line)) ++rows;
    check(rows == 12, "compaction keeps all live rows");
  }
  // Regrow the compacted file beyond the stale readers' offsets before they refresh.
  const auto fresh = key_of('d', "uastc", "basisu-1.60/uastc-l1/zstd6/linear");
  const auto v = bytes_of(222, 3);
  check(store(compactor, fresh, v, "ktx2"), "append a new row just after compaction");
  for (int i = 0; i < 40; ++i) compactor.get(key(0), &out, &hash);
  check(first.get(fresh, &out, &hash) == CacheResult::Hit && out == v,
        "lookup reloads a compacted index that has already regrown");
}

void test_shared_eviction(const std::string &dir) {
  TextureCache reader, writer;
  std::string error;
  const auto a = key_of('a'), b = key_of('b'), c = key_of('c');
  const auto v = bytes_of(100, 1);
  check(reader.open({dir, 200}, &error) && store(reader, a, v) &&
            writer.open({dir, 200}, &error) && store(writer, b, bytes_of(100, 2)),
        "open a bounded shared cache");
  std::vector<std::uint8_t> out;
  std::string hash;
  check(reader.get(a, &out, &hash) == CacheResult::Hit && store(writer, c, bytes_of(100, 3)),
        "evict using the other instance's most recent use");
  check(reader.get(a, &out, &hash) == CacheResult::Hit && out == v &&
            reader.get(b, &out, &hash) == CacheResult::Miss,
        "a stale reader misses the evicted row and still serves the retained one");
  check(store(reader, b, bytes_of(100, 2)) &&
            writer.get(b, &out, &hash) == CacheResult::Hit && out == bytes_of(100, 2),
        "another instance serves verified bytes after eviction and re-encode");

  // Evict b again, then store a different encode for b and reuse b's old file under f.
  const auto replacement = bytes_of(100, 6);
  check(store(writer, key_of('d'), bytes_of(100, 4)) &&
            store(writer, key_of('e'), bytes_of(100, 5)) && !writer.has(b) &&
            store(writer, b, replacement) && store(writer, key_of('f'), bytes_of(100, 2)),
        "replace an evicted entry while reusing its old file for a different key");
  check(reader.get(b, &out, &hash) == CacheResult::Hit && out == replacement,
        "a stale row cannot win over a newer entry even if its old file exists");
}

void test_interrupted_append(const std::string &dir) {
  TextureCache first, second;
  std::string error;
  const auto a = key_of('a'), b = key_of('b');
  const auto v = bytes_of(100, 1);
  check(first.open({dir, 0}, &error) && store(first, a, v), "seed index before interrupted append");
  {
    std::ofstream index(grc::rs::fs_path(dir + "/index-v1.jsonl"), std::ios::binary | std::ios::app);
    index << "{\"v\":1,\"source\":\"torn";
  }
  check(second.open({dir, 0}, &error) && store(second, b, v), "append after an interrupted writer");
  first.close();
  std::vector<std::uint8_t> out;
  std::string hash;
  check(first.open({dir, 0}, &error) && first.get(b, &out, &hash) == CacheResult::Hit && out == v,
        "a torn final line cannot swallow the next writer's insertion");
}

}  // namespace

int main() {
  const std::string root = grc::test::temp_directory("rs_texture_cache-évidence'á");
  test_config();
  test_roundtrip_and_reopen(root + "/rt");
  test_corrupt(root + "/corrupt");
  test_compressed(root + "/compressed");
  test_lru(root + "/lru");
  test_sharing_and_validation(root + "/share");
  test_parallel(root + "/par");
  test_compaction(root + "/compact");
  test_shared_writers(root + "/shared-writers");
  test_shared_eviction(root + "/shared-eviction");
  test_interrupted_append(root + "/interrupted-append");
  check(grc::test::remove_tree(root), "remove the temp directory recursively");
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
