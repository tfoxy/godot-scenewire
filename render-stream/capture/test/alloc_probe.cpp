// Exercise the same operators and shutdown code as capture without adding
// test-only exports to the production image.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <thread>

#include <mimalloc.h>

namespace {
constexpr auto alignment = std::align_val_t{256};
void (*after_release)();

void *make_block() {
  void *p = ::operator new[](513, alignment, std::nothrow);
  if (!p || reinterpret_cast<std::uintptr_t>(p) % 256 || !mi_is_in_heap_region(p)) {
    std::fprintf(stderr, "expected private 256-byte aligned block, got %p private=%d\n",
                 p, p && mi_is_in_heap_region(p));
    std::abort();
  }
  return p;
}

struct Late {
  void *block = nullptr;
  int *completed = nullptr;
  ~Late() {
    if (!completed) return;
    ::operator delete[](block, alignment);
    ::operator delete[](make_block(), alignment);
    *completed = 1;
  }
} late;
}  // namespace

extern "C" __declspec(dllexport) void *allocate_block(bool worker) {
  if (!worker) return make_block();
  void *p = nullptr;
  std::thread([&] { p = make_block(); }).join();
  return p;
}

extern "C" __declspec(dllexport) void release_block(void *p) {
  ::operator delete[](p, alignment);
}

#ifdef GRC_HEAP_ACCOUNTING
extern "C" std::size_t grc_heap_allocated_bytes();

extern "C" __declspec(dllexport) std::size_t heap_bytes() {
  return grc_heap_allocated_bytes();
}

extern "C" __declspec(dllexport) std::size_t block_bytes(void *p) {
  return mi_usable_size(p);
}
#endif

extern "C" __declspec(dllexport) void shutdown_heap(int *completed, void (*check)()) {
  void *p = std::malloc(64);
  if (!p || mi_is_in_heap_region(p)) {
    std::fprintf(stderr, "expected system malloc block, got %p private=%d\n", p, p && mi_is_in_heap_region(p));
    std::abort();
  }
  std::free(p);
  late.block = make_block();
  late.completed = completed;
  after_release = check;
  mi_process_done();  // Deliberately precedes Late::~Late.
}

// Called from the probe entry point after CRT teardown. Only the host can
// use its runtime here. Check before returning to the loader for address reuse.
void check_unloaded_heap() {
  if (after_release) after_release();
}
