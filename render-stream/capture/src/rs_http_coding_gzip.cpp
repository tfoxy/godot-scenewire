// The parallel gzip encoder, on zlib-ng's native API (vendor/PROVENANCE.md): about half the CPU of
// zlib for gzip bodies of the same size. A translation unit of its own because zlib.h and zlib-ng.h
// cannot be included together; the rest of the coding (rs_http_coding.cpp) stays on zlib.
#include "rs_http_coding.h"

#include <zlib-ng.h>

#include <algorithm>
#include <mutex>
#include <system_error>
#include <thread>

namespace grc {
namespace rs {
namespace http_coding {

namespace {

struct Stream {
  zng_stream z = {};
  bool live = false;
  bool init(int level) {
    live = zng_deflateInit2(&z, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK;
    return live;
  }
  ~Stream() {
    if (live) zng_deflateEnd(&z);
  }
};

}  // namespace

bool gzip_parallel_pages(const std::uint8_t *data, std::size_t size, const GzipParallel &config,
                         const std::function<void(PageBytes &&)> &emit,
                         const std::atomic<bool> *cancel) {
  constexpr std::size_t kHeader = 10, kTrailer = 8, kWindow = 32768;
  // zlib-ng takes 32-bit lengths. A block under a window primes the next with what precedes it.
  const std::size_t block = std::clamp<std::size_t>(config.block_bytes, 1, std::size_t{64} << 20);
  const std::size_t blocks = size == 0 ? 1 : (size + block - 1) / block;
  const int level = std::clamp(config.level, 1, 9);
  struct Done {
    PageBytes bytes;  // the block's chunk: header (first) + deflate + room for the trailer (last)
    std::uint32_t crc = 0;
    std::size_t len = 0;
    bool ready = false;
  };
  std::vector<Done> done(blocks);
  std::atomic<std::size_t> next{0};
  std::atomic<bool> failed{false};
  std::mutex release_mutex;
  std::size_t released = 0;     // under release_mutex
  std::uint32_t crc = 0;  // of every released block, under release_mutex

  // Files block `i` and emits every block now ready in order (the last with the member's trailer).
  const auto release = [&](std::size_t i, Done &&d) {
    std::lock_guard<std::mutex> lock(release_mutex);
    done[i] = std::move(d);
    done[i].ready = true;
    while (released < blocks && done[released].ready && !failed.load(std::memory_order_acquire)) {
      Done &r = done[released];
      crc = zng_crc32_combine(crc, r.crc, static_cast<z_off64_t>(r.len));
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
      // A stream per block, never zng_deflateReset: zlib-ng hashes a byte past the dictionary, so a
      // reused window would make a block's bytes depend on the blocks its thread coded before.
      Stream stream;
      zng_stream &z = stream.z;
      if (!stream.init(level) ||
          (off > 0 && zng_deflateSetDictionary(&z, data + off - std::min(kWindow, off),
                                               static_cast<std::uint32_t>(std::min(kWindow, off))) != Z_OK)) {
        failed.store(true, std::memory_order_release);
        break;
      }
      const bool first = i == 0, last = i + 1 == blocks;
      const std::size_t head = first ? kHeader : 0, tail = last ? kTrailer : 0;
      // deflateBound covers a finished stream; a sync flush adds its empty stored block (5 bytes)
      // and the bits pending before it.
      const std::size_t room = zng_deflateBound(&z, static_cast<unsigned long>(len)) + 16;
      // Buffers are constructed at their size, never resized: an out-of-line resize() is a weak
      // std::vector symbol that the capture library would export.
      if (scratch.size() < room) scratch = PageBytes(room);
      z.next_in = data + off;
      z.avail_in = static_cast<std::uint32_t>(len);
      z.next_out = scratch.data();
      z.avail_out = static_cast<std::uint32_t>(room);
      const int rc = zng_deflate(&z, last ? Z_FINISH : Z_SYNC_FLUSH);
      const bool ok = last ? rc == Z_STREAM_END : rc == Z_OK && z.avail_in == 0 && z.avail_out > 0;
      if (!ok) {
        failed.store(true, std::memory_order_release);
        break;
      }
      const std::size_t produced = room - z.avail_out;
      Done d;
      d.bytes = PageBytes(head + produced + tail);  // exact: a chunk never holds the bound's slack
      if (first) {
        // ID1 ID2, CM deflate, no flags, MTIME 0, XFL (4: fastest, 2: best), OS unknown.
        const std::uint8_t header[kHeader] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0,
                                              static_cast<std::uint8_t>(level == 1 ? 4 : level == 9 ? 2 : 0),
                                              0xff};
        std::copy(header, header + kHeader, d.bytes.begin());
      }
      std::copy(scratch.begin(), scratch.begin() + static_cast<std::ptrdiff_t>(produced),
                d.bytes.begin() + static_cast<std::ptrdiff_t>(head));
      d.crc = zng_crc32(0, data + off, static_cast<std::uint32_t>(len));
      d.len = len;
      release(i, std::move(d));
    }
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

bool gzip_parallel(const std::uint8_t *data, std::size_t size, const GzipParallel &config,
                   const std::function<void(std::vector<std::uint8_t> &&)> &emit,
                   const std::atomic<bool> *cancel) {
  return gzip_parallel_pages(data, size, config, [&](PageBytes &&bytes) {
    emit(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
  }, cancel);
}

}  // namespace http_coding
}  // namespace rs
}  // namespace grc
