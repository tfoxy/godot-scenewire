// TDR: payload bodies compressed at rest (rs_payload_rest.h).
#include "rs_page_allocator.h"
#include "rs_dev_paths.h"
#include "rs_payload_rest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>

#include "rs_http_coding.h"
#include "rs_payload_recipe.h"
#include "rs_texture_source.h"

namespace grc {
namespace rs {

namespace {

std::atomic<std::uint8_t> g_coding{static_cast<std::uint8_t>(RestCoding::Identity)};
std::atomic<std::uint8_t> g_sibling{static_cast<std::uint8_t>(RestCoding::Identity)};
// Every PayloadBytes::sibling, and each RestSibling's fields.
std::mutex g_sibling_mutex;
std::atomic<bool> g_keep_identity{false};
std::atomic<std::thread::id> g_main_thread{};

struct AtomicInflate {
  std::atomic<std::uint64_t> count{0};
  std::atomic<std::uint64_t> coded_bytes{0};
  std::atomic<std::uint64_t> identity_bytes{0};
  std::atomic<std::uint64_t> ns{0};
};

struct AtomicStats {
  std::atomic<std::uint64_t> coded{0};
  std::atomic<std::uint64_t> not_smaller{0};
  std::atomic<std::uint64_t> in_bytes{0};
  std::atomic<std::uint64_t> out_bytes{0};
  std::atomic<std::uint64_t> code_ns{0};
  std::atomic<std::uint64_t> code_main_thread{0};
  AtomicInflate inflate[static_cast<std::size_t>(InflateSite::kCount)];
  std::atomic<std::uint64_t> inflate_failed{0};
  std::atomic<std::uint64_t> sib_made{0};
  std::atomic<std::uint64_t> sib_not_smaller{0};
  std::atomic<std::uint64_t> sib_failed{0};
  std::atomic<std::uint64_t> sib_dropped{0};
  std::atomic<std::uint64_t> sib_in_bytes{0};
  std::atomic<std::uint64_t> sib_out_bytes{0};
  std::atomic<std::uint64_t> sib_ns{0};
  std::atomic<std::uint64_t> sib_misses{0};
  std::atomic<std::uint64_t> sib_streamed{0};
};

AtomicStats &stats() {
  static AtomicStats s;
  return s;
}

std::uint64_t now_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

constexpr std::uint8_t kGrt1[8] = {0x47, 0x52, 0x54, 0x31, 0x0D, 0x0A, 0x1A, 0x0A};

}  // namespace

void set_rest_config(const RestConfig &config) {
  g_coding.store(static_cast<std::uint8_t>(config.coding), std::memory_order_release);
  g_sibling.store(static_cast<std::uint8_t>(config.sibling), std::memory_order_release);
  g_keep_identity.store(config.keep_identity, std::memory_order_release);
}

RestConfig rest_config() {
  RestConfig out;
  out.coding = static_cast<RestCoding>(g_coding.load(std::memory_order_acquire));
  out.sibling = static_cast<RestCoding>(g_sibling.load(std::memory_order_acquire));
  out.keep_identity = g_keep_identity.load(std::memory_order_acquire);
  return out;
}

const char *rest_coding_token(RestCoding coding) {
  switch (coding) {
    case RestCoding::Zstd:
      return "zstd";
    case RestCoding::Gzip:
      return "gzip";
    case RestCoding::Identity:
      break;
  }
  return "identity";
}

bool parse_rest_fault(const char *value, bool *keep_identity, std::string *error) {
  *keep_identity = false;
  if (value == nullptr || value[0] == '\0') {
    return true;
  }
#if SCENEWIRE_DEV_PATHS
  if (std::strcmp(value, "keep-identity") == 0) {
    *keep_identity = true;
    return true;
  }
  *error = std::string("GRC_AT_REST_FAULT must be keep-identity or unset, got '") + value + "'";
  return false;
#else
  // Release builds read no fault switch (GRC_TEST_SWITCH), so `value` is always unset there.
  (void)error;
  return true;
#endif
}

bool rest_codable(const std::uint8_t *data, std::size_t size) {
  constexpr std::uint8_t gom1[8] = {0x47, 0x4F, 0x4D, 0x31, 0x0D, 0x0A, 0x1A, 0x0A};
  return data != nullptr && size > sizeof(kGrt1) + 64 &&
      (std::equal(kGrt1, kGrt1 + 8, data) || std::equal(gom1, gom1 + 8, data));
}

void code_at_rest(PayloadPtr *bytes) {
  if (bytes == nullptr || *bytes == nullptr || (*bytes)->coded() || (*bytes)->recipe != nullptr) {
    return;
  }
  const RestCoding coding = static_cast<RestCoding>(g_coding.load(std::memory_order_acquire));
  if (coding == RestCoding::Identity) {
    return;  // GRC_HTTP_ENCODING=off: nothing is coded, nothing is counted
  }
  const PayloadPtr identity = *bytes;
  identity->rest_tried = true;
  if (!rest_codable(identity->data(), identity->size())) {
    return;
  }
  AtomicStats &s = stats();
  const std::uint64_t t0 = now_ns();
  PageBytes out;
  bool ok;
  if (coding == RestCoding::Zstd) {
    const bool grt1 = std::equal(kGrt1, kGrt1 + sizeof(kGrt1), identity->data());
    ok = grt1 ? http_coding::zstd_compress_grt1_at_rest(identity->data(), identity->size(), &out)
              : http_coding::zstd_compress(identity->data(), identity->size(), &out);
  } else {
    ok = http_coding::gzip_compress(identity->data(), identity->size(), &out);
  }
  s.code_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
  if (std::this_thread::get_id() == g_main_thread.load(std::memory_order_relaxed)) {
    s.code_main_thread.fetch_add(1, std::memory_order_relaxed);
  }
  if (!ok || out.size() >= identity->size()) {
    s.not_smaller.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  // An exact-size copy: the coder's buffer has ZSTD_compressBound (about the identity size) of
  // capacity, and keeping it would hold the identity's memory under a coded size.
  auto coded = std::make_shared<PayloadBytes>(out.begin(), out.end());
  out = PageBytes();
  coded->rest = coding;
  coded->identity_bytes = identity->size();
  coded->rest_tried = true;
  coded->decoded_from = identity->decoded_from;
  if (g_keep_identity.load(std::memory_order_acquire)) {
    coded->kept_identity = identity;  // the sabotage: the identity body stays held beside it
  }
  s.coded.fetch_add(1, std::memory_order_relaxed);
  s.in_bytes.fetch_add(identity->size(), std::memory_order_relaxed);
  s.out_bytes.fetch_add(coded->size(), std::memory_order_relaxed);
  *bytes = std::move(coded);
}

const char *inflate_site_name(InflateSite site) {
  switch (site) {
    case InflateSite::Get:
      return "get";
    case InflateSite::Store:
      return "store";
    case InflateSite::Inline:
      return "inline";
    case InflateSite::Basis:
      return "basis";
    case InflateSite::Sabotage:
      return "sabotage";
    case InflateSite::Restore:
      return "restore";
    case InflateSite::Sibling:
      return "sibling";
    case InflateSite::Preview:
      return "preview";
    case InflateSite::kCount:
      break;
  }
  return "?";
}

std::shared_ptr<const PageBytes> identity_of(const PayloadPtr &body,
                                                             InflateSite site) {
  if (body != nullptr && body->recipe != nullptr) {
    const PayloadPtr made = settled(body);
    return made != body ? identity_of(made, site) : nullptr;
  }
  if (body == nullptr || !body->coded()) {
    return body;
  }
  if (body->kept_identity != nullptr) {
    return body->kept_identity;
  }
  AtomicStats &s = stats();
  const std::uint64_t t0 = now_ns();
  auto out = std::make_shared<PageBytes>();
  out->reserve(static_cast<std::size_t>(body->identity_bytes));
  const bool ok = body->rest == RestCoding::Zstd
                      ? http_coding::zstd_decompress(body->data(), body->size(), out.get())
                      : http_coding::gzip_decompress(body->data(), body->size(), out.get());
  if (!ok || out->size() != body->identity_bytes) {
    s.inflate_failed.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  AtomicInflate &slot = s.inflate[static_cast<std::size_t>(site)];
  slot.count.fetch_add(1, std::memory_order_relaxed);
  slot.coded_bytes.fetch_add(body->size(), std::memory_order_relaxed);
  slot.identity_bytes.fetch_add(out->size(), std::memory_order_relaxed);
  slot.ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
  return out;
}

IdentityFront identity_front(
    const PayloadPtr &body, InflateSite site,
    const std::function<std::size_t(const std::uint8_t *data, std::size_t ready)> &needed) {
  if (body != nullptr && body->recipe != nullptr) {
    const PayloadPtr made = settled(body);
    return made != body ? identity_front(made, site, needed) : IdentityFront{};
  }
  IdentityFront out;
  const std::size_t size = body != nullptr ? static_cast<std::size_t>(body->identity_size()) : 0;
  if (body == nullptr || body->rest != RestCoding::Zstd || body->kept_identity != nullptr ||
      !http_coding::zstd_frame_whole(body->data(), body->size(), size)) {
    const std::shared_ptr<const PageBytes> whole = identity_of(body, site);
    if (whole != nullptr) {
      out = {whole, whole->data(), whole->size(), whole->size()};
    }
    return out;
  }
  AtomicStats &s = stats();
  const std::uint64_t t0 = now_ns();
  // Raw pages, not a vector: only the pages the inflate reaches are ever touched.
  const std::shared_ptr<std::uint8_t> bytes(
      PageAllocator<std::uint8_t>().allocate(size),
      [size](std::uint8_t *p) { PageAllocator<std::uint8_t>().deallocate(p, size); });
  std::size_t ready = 0;
  bool enough = false;
  const bool whole = http_coding::zstd_decompress_progressive(
      body->data(), body->size(), bytes.get(), size, [&](std::size_t written) {
        ready = written;
        enough = written >= needed(bytes.get(), written);
        return !enough;
      });
  if (!whole && !enough) {
    s.inflate_failed.fetch_add(1, std::memory_order_relaxed);
    return out;
  }
  AtomicInflate &slot = s.inflate[static_cast<std::size_t>(site)];
  slot.count.fetch_add(1, std::memory_order_relaxed);
  slot.coded_bytes.fetch_add(body->size(), std::memory_order_relaxed);
  slot.identity_bytes.fetch_add(ready, std::memory_order_relaxed);
  slot.ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
  out = {bytes, bytes.get(), size, ready};
  return out;
}

RestStats rest_stats() {
  const AtomicStats &s = stats();
  RestStats out;
  out.coded = s.coded.load(std::memory_order_relaxed);
  out.not_smaller = s.not_smaller.load(std::memory_order_relaxed);
  out.in_bytes = s.in_bytes.load(std::memory_order_relaxed);
  out.out_bytes = s.out_bytes.load(std::memory_order_relaxed);
  out.code_ns = s.code_ns.load(std::memory_order_relaxed);
  out.code_main_thread = s.code_main_thread.load(std::memory_order_relaxed);
  for (std::size_t i = 0; i < static_cast<std::size_t>(InflateSite::kCount); ++i) {
    out.inflate[i].count = s.inflate[i].count.load(std::memory_order_relaxed);
    out.inflate[i].coded_bytes = s.inflate[i].coded_bytes.load(std::memory_order_relaxed);
    out.inflate[i].identity_bytes = s.inflate[i].identity_bytes.load(std::memory_order_relaxed);
    out.inflate[i].ns = s.inflate[i].ns.load(std::memory_order_relaxed);
  }
  out.inflate_failed = s.inflate_failed.load(std::memory_order_relaxed);
  out.sibling.made = s.sib_made.load(std::memory_order_relaxed);
  out.sibling.not_smaller = s.sib_not_smaller.load(std::memory_order_relaxed);
  out.sibling.failed = s.sib_failed.load(std::memory_order_relaxed);
  out.sibling.dropped = s.sib_dropped.load(std::memory_order_relaxed);
  out.sibling.in_bytes = s.sib_in_bytes.load(std::memory_order_relaxed);
  out.sibling.out_bytes = s.sib_out_bytes.load(std::memory_order_relaxed);
  out.sibling.ns = s.sib_ns.load(std::memory_order_relaxed);
  out.sibling.misses = s.sib_misses.load(std::memory_order_relaxed);
  out.sibling.streamed = s.sib_streamed.load(std::memory_order_relaxed);
  return out;
}

void reset_rest_stats() {
  AtomicStats &s = stats();
  s.coded.store(0);
  s.not_smaller.store(0);
  s.in_bytes.store(0);
  s.out_bytes.store(0);
  s.code_ns.store(0);
  s.code_main_thread.store(0);
  for (AtomicInflate &slot : s.inflate) {
    slot.count.store(0);
    slot.coded_bytes.store(0);
    slot.identity_bytes.store(0);
    slot.ns.store(0);
  }
  s.inflate_failed.store(0);
  for (std::atomic<std::uint64_t> *n : {&s.sib_made, &s.sib_not_smaller, &s.sib_failed, &s.sib_dropped,
                                        &s.sib_in_bytes, &s.sib_out_bytes, &s.sib_ns, &s.sib_misses,
                                        &s.sib_streamed}) {
    n->store(0);
  }
}

namespace {

std::atomic<bool> g_sibling_cancel{false};
std::atomic<int> g_sibling_level{kSiblingGzipLevel};
std::atomic<std::size_t> g_sibling_block{kSiblingBlockBytes};
std::atomic<int> g_sibling_threads{0};  // 0: default_sibling_threads()
std::atomic<std::uint64_t> g_sibling_generation{0};

// Ends a sibling encode: Ready with `bytes`, or Failed (none kept, never retried for this body).
// The stream's readers are left to the caller (they finish their copy either way).
void sibling_end(const std::shared_ptr<RestSibling> &sib, std::shared_ptr<const PageBytes> bytes) {
  std::lock_guard<std::mutex> lock(g_sibling_mutex);
  sib->bytes = std::move(bytes);
  sib->state = sib->bytes != nullptr ? RestSibling::State::Ready : RestSibling::State::Failed;
  sib->stream.reset();  // readers already following it keep their own reference
  g_sibling_generation.fetch_add(1, std::memory_order_release);
}

struct Observers {
  std::mutex mutex;
  std::vector<SiblingObserver *> list;
};
Observers &observers() {
  static auto *all = new Observers();  // never destroyed: an observer may be a static
  return *all;
}

void count_inflate(InflateSite site, std::uint64_t coded_bytes, std::uint64_t identity_bytes, std::uint64_t ns) {
  AtomicInflate &slot = stats().inflate[static_cast<std::size_t>(site)];
  slot.count.fetch_add(1, std::memory_order_relaxed);
  slot.coded_bytes.fetch_add(coded_bytes, std::memory_order_relaxed);
  slot.identity_bytes.fetch_add(identity_bytes, std::memory_order_relaxed);
  slot.ns.fetch_add(ns, std::memory_order_relaxed);
}

// The streamed gzip encode of a zstd body: one thread inflates the identity into a buffer while
// the parallel deflate follows it block by block, each chunk going to the readers as it is done.
// Returns whether a whole member was emitted; `*inflated` whether the identity was whole.
bool stream_gzip_of_zstd(const PayloadBytes &body, const std::function<void(PageBytes &&)> &emit,
                         bool *inflated) {
  const std::size_t n = static_cast<std::size_t>(body.identity_bytes);
  const std::size_t capacity = n > 0 ? n : 1;
  const auto release = [capacity](std::uint8_t *p) {
    PageAllocator<std::uint8_t>{}.deallocate(p, capacity);
  };
  std::unique_ptr<std::uint8_t, decltype(release)> identity(nullptr, release);
  try {
    identity.reset(PageAllocator<std::uint8_t>{}.allocate(capacity));
  } catch (const std::bad_alloc &) {
    *inflated = false;
    return false;
  }
  std::mutex m;
  std::condition_variable cv;
  std::size_t avail = 0;  // leading identity bytes inflated, under m
  bool source_ended = false;
  bool source_ok = false;
  const auto inflate = [&] {
    const std::uint64_t t0 = now_ns();
    const bool ok = http_coding::zstd_decompress_progressive(
        body.data(), body.size(), identity.get(), n, [&](std::size_t written) {
          if (g_sibling_cancel.load(std::memory_order_acquire)) return false;
          {
            std::lock_guard<std::mutex> lock(m);
            avail = written;
          }
          cv.notify_all();
          return true;
        });
    if (ok) count_inflate(InflateSite::Sibling, body.size(), n, now_ns() - t0);
    {
      std::lock_guard<std::mutex> lock(m);
      source_ended = true;
      source_ok = ok;
    }
    cv.notify_all();
  };
  std::thread inflater;
  try {
    inflater = std::thread(inflate);
  } catch (const std::system_error &) {
    inflate();  // no thread to spare: inflate first, then encode
  }
  http_coding::GzipParallel config;
  config.level = g_sibling_level.load(std::memory_order_relaxed);
  config.block_bytes = g_sibling_block.load(std::memory_order_relaxed);
  config.threads = g_sibling_threads.load(std::memory_order_relaxed);
  if (config.threads <= 0) config.threads = default_sibling_threads();
  config.ready = [&](std::size_t end) {
    std::unique_lock<std::mutex> lock(m);
    cv.wait(lock, [&] { return avail >= end || source_ended; });
    return avail >= end;
  };
  const bool coded = http_coding::gzip_parallel_pages(identity.get(), n, config, emit, &g_sibling_cancel);
  if (inflater.joinable()) inflater.join();
  if (!source_ok) stats().inflate_failed.fetch_add(1, std::memory_order_relaxed);
  *inflated = source_ok;
  return coded && source_ok;
}

// One sibling encode as queued. Destroyed without having run (the pool dropped it at stream end,
// or refused it), it ends the encode as failed: its body's readers keep getting the identity, and
// a reader already following the stream is ended (its response is cut short).
struct SiblingTask {
  PayloadPtr body;
  std::shared_ptr<RestSibling> sib;
  std::shared_ptr<BodyStream> stream;
  bool ran = false;
  SiblingTask() = default;
  SiblingTask(const SiblingTask &) = delete;
  SiblingTask &operator=(const SiblingTask &) = delete;
  ~SiblingTask() {
    if (!ran && sib != nullptr) {
      stats().sib_dropped.fetch_add(1, std::memory_order_relaxed);
      sibling_end(sib, nullptr);
      stream->finish(false);
    }
  }
  void run() {
    ran = true;
    AtomicStats &s = stats();
    std::atomic<std::uint64_t> *outcome = &s.sib_failed;  // inflate or coder failed
    std::shared_ptr<const PageBytes> kept;
    std::uint64_t identity_size = body->identity_size();
    const std::uint64_t t0 = now_ns();
    bool whole = false;  // the stream's chunks are a whole member in sib->coding
    {
      std::vector<BodyStream::Chunk> chunks;
      std::uint64_t total = 0;
      const auto emit = [&](PageBytes &&bytes) {
        auto chunk = std::make_shared<const PageBytes>(std::move(bytes));
        total += chunk->size();
        chunks.push_back(chunk);
        stream->append(std::move(chunk));
      };
      if (body->rest == RestCoding::Zstd && sib->coding == RestCoding::Gzip) {
        bool inflated = false;
        whole = stream_gzip_of_zstd(*body, emit, &inflated);
        if (!whole && g_sibling_cancel.load(std::memory_order_acquire)) {
          outcome = &s.sib_dropped;  // cut short by the stream's end
        }
      } else {
        // Any other pair (a gzip body with a zstd sibling): one inflate, one coder, one chunk.
        const std::shared_ptr<const PageBytes> identity = identity_of(body, InflateSite::Sibling);
        if (identity != nullptr) {
          PageBytes out;
          whole = sib->coding == RestCoding::Zstd
                      ? http_coding::zstd_compress(identity->data(), identity->size(), &out)
                      : http_coding::gzip_compress(identity->data(), identity->size(), &out);
          if (whole) emit(PageBytes(out.begin(), out.end()));  // exact size
        }
      }
      s.sib_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
      if (whole && total >= identity_size) {
        outcome = &s.sib_not_smaller;  // its readers still get a whole (larger) member
      } else if (whole) {
        // The at-rest copy: the chunks spliced once into one exact-size body.
        auto joined = std::make_shared<PageBytes>();
        joined->reserve(static_cast<std::size_t>(total));
        for (const BodyStream::Chunk &c : chunks) joined->insert(joined->end(), c->begin(), c->end());
        kept = std::move(joined);
        outcome = &s.sib_made;
      }
    }
    const std::uint64_t kept_size = kept != nullptr ? kept->size() : 0;
    sibling_end(sib, std::move(kept));
    if (kept_size != 0) {
      std::lock_guard<std::mutex> lock(observers().mutex);
      for (SiblingObserver *observer : observers().list) observer->sibling_made(body);
    }
    stream->finish(whole);
    // Counted after the body is visible: a reader that sees `made` also gets the body.
    if (outcome == &s.sib_made) {
      s.sib_in_bytes.fetch_add(identity_size, std::memory_order_relaxed);
      s.sib_out_bytes.fetch_add(kept_size, std::memory_order_relaxed);
    }
    outcome->fetch_add(1, std::memory_order_relaxed);
    body.reset();  // the pool may keep the closure a while; the body is not its to hold
  }
};

}  // namespace

// `waiting` is guarded by g_sibling_mutex. A task leaves it under the mutex and is run or destroyed
// outside it, because both take the mutex again.
class SiblingQueue {
 public:
  using Task = std::shared_ptr<SiblingTask>;
  explicit SiblingQueue(SiblingSubmit s) : submit(std::move(s)) {}

  void promote_locked(const RestSibling &sib, SiblingPriority priority) {
    for (std::size_t p = static_cast<std::size_t>(priority) + 1; p < kSiblingPriorities; ++p) {
      if (Task task = take_locked(p, sib)) {
        waiting[static_cast<std::size_t>(priority)].push_back(std::move(task));
        return;
      }
    }
  }
  Task take_best_locked() {
    for (std::deque<Task> &tasks : waiting) {
      if (tasks.empty()) continue;
      Task task = std::move(tasks.front());
      tasks.pop_front();
      return task;
    }
    return nullptr;
  }
  Task take_locked(const RestSibling &sib) {
    for (std::size_t p = 0; p < kSiblingPriorities; ++p) {
      if (Task task = take_locked(p, sib)) return task;
    }
    return nullptr;
  }

  const SiblingSubmit submit;
  std::array<std::deque<Task>, kSiblingPriorities> waiting;

 private:
  Task take_locked(std::size_t priority, const RestSibling &sib) {
    std::deque<Task> &tasks = waiting[priority];
    const auto it = std::find_if(tasks.begin(), tasks.end(), [&sib](const Task &t) { return t->sib.get() == &sib; });
    if (it == tasks.end()) return nullptr;
    Task task = std::move(*it);
    tasks.erase(it);
    return task;
  }
};

namespace {

// One submitted turn. There is one per waiting encode, so a turn destroyed without having run must
// take an encode with it: its own, or any other when an earlier turn already ran its own. The turn
// only watches its own sibling: a promoted encode may finish, and its body retire, long before the
// turn runs, and the coded bytes are not the turn's to hold.
struct SiblingTurn {
  SiblingTurn(std::shared_ptr<SiblingQueue> q, const std::shared_ptr<RestSibling> &s)
      : queue(std::move(q)), own(s) {}
  SiblingTurn(const SiblingTurn &) = delete;
  SiblingTurn &operator=(const SiblingTurn &) = delete;
  ~SiblingTurn() {
    if (ran) return;
    SiblingQueue::Task dropped;
    const std::shared_ptr<RestSibling> sib = own.lock();  // a waiting encode keeps it alive
    {
      std::lock_guard<std::mutex> lock(g_sibling_mutex);
      if (sib != nullptr) dropped = queue->take_locked(*sib);
      if (dropped == nullptr) dropped = queue->take_best_locked();
    }
  }
  void run() {
    ran = true;
    SiblingQueue::Task task;
    {
      std::lock_guard<std::mutex> lock(g_sibling_mutex);
      task = queue->take_best_locked();
    }
    if (task != nullptr) task->run();
  }
  std::shared_ptr<SiblingQueue> queue;
  std::weak_ptr<RestSibling> own;
  bool ran = false;
};

}  // namespace

int default_sibling_threads() {
  const unsigned hw = std::thread::hardware_concurrency();
  return static_cast<int>(std::clamp<unsigned>(hw > 1 ? hw - 1 : 1, 1, 4));
}

void set_sibling_tuning(int level, std::size_t block_bytes, int threads) {
  g_sibling_level.store(level > 0 ? level : kSiblingGzipLevel, std::memory_order_relaxed);
  g_sibling_block.store(block_bytes > 0 ? block_bytes : kSiblingBlockBytes, std::memory_order_relaxed);
  g_sibling_threads.store(threads, std::memory_order_relaxed);
}

void set_sibling_cancel(bool cancel) { g_sibling_cancel.store(cancel, std::memory_order_release); }

std::shared_ptr<SiblingQueue> make_sibling_queue(SiblingSubmit submit) {
  return submit ? std::make_shared<SiblingQueue>(std::move(submit)) : nullptr;
}

bool start_sibling(const PayloadPtr &body, const std::shared_ptr<SiblingQueue> &queue,
                   SiblingPriority priority) {
  const RestCoding coding = static_cast<RestCoding>(g_sibling.load(std::memory_order_acquire));
  if (queue == nullptr || body == nullptr || !body->coded() || coding == RestCoding::Identity ||
      coding == body->rest) {
    return false;
  }
  std::shared_ptr<RestSibling> sib;
  {
    std::lock_guard<std::mutex> lock(g_sibling_mutex);
    if (body->sibling != nullptr) {
      // Already made, being made, or failed: one encode per body.
      if (body->sibling->state == RestSibling::State::Pending) queue->promote_locked(*body->sibling, priority);
      return false;
    }
    auto task = std::make_shared<SiblingTask>();
    sib = std::make_shared<RestSibling>();
    sib->coding = coding;
    sib->stream = std::make_shared<BodyStream>();
    body->sibling = sib;
    task->sib = sib;
    task->stream = sib->stream;
    task->body = body;
    queue->waiting[static_cast<std::size_t>(priority)].push_back(std::move(task));
  }
  // Outside the mutex: a refused turn is destroyed here, which marks an encode failed.
  auto turn = std::make_shared<SiblingTurn>(queue, sib);
  sib.reset();
  return queue->submit([turn] { turn->run(); });
}

void add_sibling_observer(SiblingObserver *observer) {
  std::lock_guard<std::mutex> lock(observers().mutex);
  observers().list.push_back(observer);
}

void remove_sibling_observer(SiblingObserver *observer) {
  std::lock_guard<std::mutex> lock(observers().mutex);
  std::erase(observers().list, observer);
}

void note_held_change() {
  std::lock_guard<std::mutex> lock(g_sibling_mutex);
  g_sibling_generation.fetch_add(1, std::memory_order_release);
}

std::uint64_t sibling_generation() {
  // Under the mutex, so a body sibling_held_bytes() would already count has moved the generation.
  std::lock_guard<std::mutex> lock(g_sibling_mutex);
  return g_sibling_generation.load(std::memory_order_acquire);
}

std::uint64_t sibling_held_bytes(const PayloadPtr &body) {
  if (body == nullptr) {
    return 0;
  }
  if (body->recipe != nullptr) {
    const PayloadPtr made = settled(body);
    return made != body ? made->held_bytes() + sibling_held_bytes(made) : 0;
  }
  std::lock_guard<std::mutex> lock(g_sibling_mutex);
  const std::shared_ptr<RestSibling> &sib = body->sibling;
  return sib != nullptr && sib->state == RestSibling::State::Ready ? sib->bytes->size() : 0;
}

std::shared_ptr<const PageBytes> sibling_body(const PayloadPtr &body, RestCoding coding,
                                                              std::shared_ptr<BodyStream> *stream) {
  if (body == nullptr || coding == RestCoding::Identity) {
    return nullptr;
  }
  std::shared_ptr<const PageBytes> out;
  bool following = false;
  {
    std::lock_guard<std::mutex> lock(g_sibling_mutex);
    const std::shared_ptr<RestSibling> &sib = body->sibling;
    if (sib != nullptr && sib->coding == coding) {
      if (sib->state == RestSibling::State::Ready) {
        out = sib->bytes;
      } else if (sib->state == RestSibling::State::Pending && stream != nullptr && sib->stream != nullptr) {
        *stream = sib->stream;
        following = true;
      }
    }
  }
  if (following) {
    stats().sib_streamed.fetch_add(1, std::memory_order_relaxed);
  } else if (out == nullptr && body->coded() && coding != body->rest &&
             coding == static_cast<RestCoding>(g_sibling.load(std::memory_order_acquire))) {
    stats().sib_misses.fetch_add(1, std::memory_order_relaxed);  // none to give: identity instead
  }
  return out;
}

std::shared_ptr<const PageBytes> sibling_bytes(const PayloadPtr &body, RestCoding coding) {
  return sibling_body(body, coding, nullptr);
}

void set_rest_main_thread() { g_main_thread.store(std::this_thread::get_id()); }

void RestCensus::add(const PayloadPtr &body, std::unordered_set<const void *> *seen) {
  if (body == nullptr || !seen->insert(body.get()).second) {
    return;
  }
  if (body->recipe != nullptr) {
    ++recipes;
    if (body->decoded_from->previews != nullptr) preview_bytes += body->decoded_from->previews->bytes();
    const PayloadPtr made = settled(body);
    if (made == body) return;
    add(made, seen);
    if (body->decoded_from->previews != nullptr) preview_bytes -= body->decoded_from->previews->bytes();
    return;
  }
  if (!body->coded() && !rest_codable(body->data(), body->size())) {
    return;  // not a GRT1 body the coding applies to (short): nothing to judge
  }
  ++bodies;
  held_bytes += body->held_bytes();
  capacity_slack_bytes += body->capacity() - body->size();
  identity_bytes += body->identity_size();
  if (body->decoded_from != nullptr && body->decoded_from->previews != nullptr) {
    preview_bytes += body->decoded_from->previews->bytes();
  }
  {
    std::lock_guard<std::mutex> lock(g_sibling_mutex);
    if (body->sibling != nullptr && body->sibling->state == RestSibling::State::Ready) {
      ++siblings;
      sibling_bytes += body->sibling->bytes->size();
    }
  }
  if (body->coded()) {
    ++coded;
    if (body->kept_identity != nullptr) {
      identity_bytes_held += body->kept_identity->size();
    }
  } else if (body->rest_tried) {
    ++not_smaller;
  } else {
    ++untried;
    identity_bytes_held += body->size();
  }
}

}  // namespace rs
}  // namespace grc
