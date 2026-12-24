// Bench (not a ctest): the browsers' gzip bodies over a directory of real texture bodies, each file
// named by the sha256 of its contents (other files, as a `.ndjson` list, are not bodies).
//   rs_gzip_bench DIR
// Two arms, one thread, at kSiblingGzipLevel and kSiblingBlockBytes: the control is the encoder as it
// was on zlib 1.3.1, the candidate is http_coding::gzip_parallel_pages. Two passes per arm, the arms
// alternating; each arm reports its cheaper pass: thread CPU time over every body, the total coded
// size, and the mean CPU time from the call to the first block. Fails unless every body of both arms
// decodes with zlib to the input, and the candidate's total size is at most the control's and its CPU
// time at most two thirds of the control's.
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "rs_http_coding.h"
#include "rs_payload_rest.h"
#include "rs_sha256.h"

namespace {

using grc::rs::PageBytes;
using grc::rs::http_coding::GzipParallel;

using Encoder = bool (*)(const std::uint8_t *, std::size_t, const GzipParallel &,
                         const std::function<void(PageBytes &&)> &, const std::atomic<bool> *);

// The control: gzip_parallel_pages on zlib 1.3.1, unchanged, so both arms allocate the same PageBytes
// and emit the same way. Do not tune it.
bool zlib_gzip_parallel_pages(const std::uint8_t *data, std::size_t size, const GzipParallel &config,
                              const std::function<void(PageBytes &&)> &emit, const std::atomic<bool> *cancel) {
  constexpr std::size_t kHeader = 10, kTrailer = 8, kWindow = 32768;
  // zlib takes 32-bit lengths. A block under a window primes the next with what precedes it.
  const std::size_t block = std::clamp<std::size_t>(config.block_bytes, 1, std::size_t{64} << 20);
  const std::size_t blocks = size == 0 ? 1 : (size + block - 1) / block;
  const int level = std::clamp(config.level, 1, 9);
  struct Done {
    PageBytes bytes;  // the block's chunk: header (first) + deflate + room for the trailer (last)
    uLong crc = 0;
    std::size_t len = 0;
    bool ready = false;
  };
  std::vector<Done> done(blocks);
  std::atomic<std::size_t> next{0};
  std::atomic<bool> failed{false};
  std::mutex release_mutex;
  std::size_t released = 0;     // under release_mutex
  uLong crc = crc32(0, Z_NULL, 0);  // of every released block, under release_mutex

  // Files block `i` and emits every block now ready in order (the last with the member's trailer).
  const auto release = [&](std::size_t i, Done &&d) {
    std::lock_guard<std::mutex> lock(release_mutex);
    done[i] = std::move(d);
    done[i].ready = true;
    while (released < blocks && done[released].ready && !failed.load(std::memory_order_acquire)) {
      Done &r = done[released];
      crc = crc32_combine(crc, r.crc, static_cast<z_off_t>(r.len));
      if (released + 1 == blocks) {
        std::uint8_t *t = r.bytes.data() + r.bytes.size() - kTrailer;
        const std::uint64_t isize = static_cast<std::uint64_t>(size);
        for (int k = 0; k < 4; ++k) {
          t[k] = static_cast<std::uint8_t>((crc >> (8 * k)) & 0xff);
          t[4 + k] = static_cast<std::uint8_t>((isize >> (8 * k)) & 0xff);
        }
      }
      emit(std::move(r.bytes));
      r.bytes = PageBytes();
      ++released;
    }
  };

  const auto work = [&] {
    z_stream z = {};
    bool init = false;
    PageBytes scratch;
    for (;;) {
      if (failed.load(std::memory_order_acquire)) break;
      if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        failed.store(true, std::memory_order_release);
        break;
      }
      const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
      if (i >= blocks) break;
      const std::size_t off = i * block;
      const std::size_t len = std::min(block, size - std::min(size, off));
      if (config.ready && !config.ready(off + len)) {
        failed.store(true, std::memory_order_release);
        break;
      }
      // Raw deflate (no zlib or gzip wrapper of its own): the member's header and trailer are ours.
      const int rc0 = init ? deflateReset(&z) : deflateInit2(&z, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
      init = init || rc0 == Z_OK;
      if (rc0 != Z_OK ||
          (off > 0 && deflateSetDictionary(&z, data + off - std::min(kWindow, off),
                                           static_cast<uInt>(std::min(kWindow, off))) != Z_OK)) {
        failed.store(true, std::memory_order_release);
        break;
      }
      const bool first = i == 0, last = i + 1 == blocks;
      const std::size_t head = first ? kHeader : 0, tail = last ? kTrailer : 0;
      // deflateBound covers a finished stream; a sync flush adds its empty stored block (5 bytes)
      // and the bits pending before it.
      const std::size_t room = deflateBound(&z, static_cast<uLong>(len)) + 16;
      if (scratch.size() < room) scratch.resize(room);
      z.next_in = const_cast<Bytef *>(data + off);
      z.avail_in = static_cast<uInt>(len);
      z.next_out = scratch.data();
      z.avail_out = static_cast<uInt>(room);
      const int rc = deflate(&z, last ? Z_FINISH : Z_SYNC_FLUSH);
      const bool ok = last ? rc == Z_STREAM_END : rc == Z_OK && z.avail_in == 0 && z.avail_out > 0;
      if (!ok) {
        failed.store(true, std::memory_order_release);
        break;
      }
      const std::size_t produced = room - z.avail_out;
      Done d;
      d.bytes.resize(head + produced + tail);  // exact: a chunk never holds the bound's slack
      if (first) {
        // ID1 ID2, CM deflate, no flags, MTIME 0, XFL (4: fastest, 2: best), OS unknown.
        const std::uint8_t header[kHeader] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0,
                                              static_cast<std::uint8_t>(level == 1 ? 4 : level == 9 ? 2 : 0),
                                              0xff};
        std::copy(header, header + kHeader, d.bytes.begin());
      }
      std::copy(scratch.begin(), scratch.begin() + static_cast<std::ptrdiff_t>(produced),
                d.bytes.begin() + static_cast<std::ptrdiff_t>(head));
      d.crc = crc32(0, data + off, static_cast<uInt>(len));
      d.len = len;
      release(i, std::move(d));
    }
    if (init) deflateEnd(&z);
  };

  std::vector<std::thread> helpers;
  const std::size_t want = std::min<std::size_t>(blocks, static_cast<std::size_t>(std::max(1, config.threads)));
  for (std::size_t t = 1; t < want; ++t) {
    try {
      helpers.emplace_back(work);
    } catch (const std::system_error &) {
      break;  // fewer threads: the blocks still all get done
    }
  }
  work();
  for (std::thread &t : helpers) t.join();
  std::lock_guard<std::mutex> lock(release_mutex);
  return !failed.load(std::memory_order_acquire) && released == blocks;
}

double thread_cpu_ms() {
#ifdef _WIN32
  FILETIME creation, exit, kernel, user;
  if (!::GetThreadTimes(::GetCurrentThread(), &creation, &exit, &kernel, &user)) return 0;
  const auto ticks = [](const FILETIME &t) {
    return (static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
  };
  return static_cast<double>(ticks(kernel) + ticks(user)) / 1e4;  // 100 ns ticks
#else
  timespec t = {};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) / 1e6;
#endif
}

// One gzip member holding exactly `body`, every input byte consumed.
bool zlib_reads_back(const std::vector<std::uint8_t> &member, const std::vector<std::uint8_t> &body) {
  z_stream z = {};
  if (inflateInit2(&z, 15 + 16) != Z_OK) return false;
  std::vector<std::uint8_t> back(body.size() + 1);  // room to notice a longer result
  z.next_in = const_cast<Bytef *>(member.data());
  z.avail_in = static_cast<uInt>(member.size());
  z.next_out = back.data();
  z.avail_out = static_cast<uInt>(back.size());
  const int rc = inflate(&z, Z_FINISH);
  const bool whole = rc == Z_STREAM_END && z.avail_in == 0 && z.total_out == body.size();
  inflateEnd(&z);
  return whole && std::equal(body.begin(), body.end(), back.begin());
}

struct Pass {
  double cpu_ms = 0;
  double first_ms = 0;  // mean over the bodies
  std::uint64_t bytes = 0;
};

// Encodes every body; the decode check runs outside the timed part.
bool run_pass(Encoder encode, const std::vector<std::vector<std::uint8_t>> &bodies, Pass *out) {
  GzipParallel config;
  config.level = grc::rs::kSiblingGzipLevel;
  config.block_bytes = grc::rs::kSiblingBlockBytes;
  config.threads = 1;  // every block on this thread, so its CPU clock holds all of the work
  *out = Pass();
  for (std::size_t i = 0; i < bodies.size(); ++i) {
    const std::vector<std::uint8_t> &body = bodies[i];
    std::vector<PageBytes> chunks;
    chunks.reserve(body.size() / grc::rs::kSiblingBlockBytes + 1);
    double first = -1;
    const double t0 = thread_cpu_ms();
    const bool ok = encode(body.data(), body.size(), config,
                           [&](PageBytes &&chunk) {
                             if (first < 0) first = thread_cpu_ms() - t0;
                             chunks.push_back(std::move(chunk));
                           },
                           nullptr);
    out->cpu_ms += thread_cpu_ms() - t0;
    std::vector<std::uint8_t> member;
    for (const PageBytes &c : chunks) member.insert(member.end(), c.begin(), c.end());
    if (!ok || !zlib_reads_back(member, body)) {
      std::fprintf(stderr, "FAIL body %zu (%zu bytes) does not come back from zlib\n", i, body.size());
      return false;
    }
    out->first_ms += first;
    out->bytes += member.size();
  }
  out->first_ms /= static_cast<double>(bodies.size());
  return true;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: rs_gzip_bench DIR\n");
    return 2;
  }
  std::vector<std::filesystem::path> paths;
  std::error_code ec;
  for (const auto &entry : std::filesystem::directory_iterator(argv[1], ec)) {
    if (entry.is_regular_file() && entry.path().extension() != ".ndjson") paths.push_back(entry.path());
  }
  if (ec || paths.empty()) {
    std::fprintf(stderr, "FAIL no bodies in %s\n", argv[1]);
    return 1;
  }
  std::sort(paths.begin(), paths.end());
  std::vector<std::vector<std::uint8_t>> bodies;
  std::uint64_t total = 0;
  std::size_t big = 0;
  for (const auto &path : paths) {
    std::ifstream in(path, std::ios::binary);
    std::vector<std::uint8_t> body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (grc::sha256_hex(body.data(), body.size()) != path.filename().string()) {
      std::fprintf(stderr, "FAIL %s is not named by its sha256\n", path.string().c_str());
      return 1;
    }
    total += body.size();
    if (body.size() > grc::rs::kSiblingBlockBytes) ++big;
    bodies.push_back(std::move(body));
  }
  std::printf("%zu bodies, %llu bytes, %zu over one block; level %d, block %zu, 1 thread, names match contents\n",
              bodies.size(), static_cast<unsigned long long>(total), big, grc::rs::kSiblingGzipLevel,
              grc::rs::kSiblingBlockBytes);

  const Encoder encoders[2] = {zlib_gzip_parallel_pages, grc::rs::http_coding::gzip_parallel_pages};
  const char *names[2] = {"zlib 1.3.1 (control)", "gzip_parallel_pages"};
  Pass best[2];
  for (int pass = 0; pass < 2; ++pass) {
    for (int arm = 0; arm < 2; ++arm) {
      Pass p;
      if (!run_pass(encoders[arm], bodies, &p)) return 1;
      std::printf("pass %d %-20s cpu_ms=%8.1f bytes=%llu first_block_ms=%.2f\n", pass + 1, names[arm], p.cpu_ms,
                  static_cast<unsigned long long>(p.bytes), p.first_ms);
      std::fflush(stdout);
      if (pass == 0 || p.cpu_ms < best[arm].cpu_ms) best[arm] = p;
    }
  }
  std::printf("\n%-20s %9s %12s %15s\n", "best of two passes", "cpu_ms", "bytes", "first_block_ms");
  for (int arm = 0; arm < 2; ++arm) {
    std::printf("%-20s %9.1f %12llu %15.2f\n", names[arm], best[arm].cpu_ms,
                static_cast<unsigned long long>(best[arm].bytes), best[arm].first_ms);
  }
  const double cpu_ratio = best[1].cpu_ms / best[0].cpu_ms;
  const bool size_ok = best[1].bytes <= best[0].bytes;
  const bool cpu_ok = best[1].cpu_ms * 3 <= best[0].cpu_ms * 2;
  std::printf("size %+.2f%% (limit: no larger) %s; cpu %.3f of the control (limit 0.667) %s\n",
              (static_cast<double>(best[1].bytes) / static_cast<double>(best[0].bytes) - 1) * 100,
              size_ok ? "ok" : "FAIL", cpu_ratio, cpu_ok ? "ok" : "FAIL");
  return size_ok && cpu_ok ? 0 : 1;
}
