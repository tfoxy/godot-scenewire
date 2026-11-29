// Allocation instrumentation for rs_audio_slab_test. All replacement allocation
// and deallocation functions live together, separate from their callers.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

namespace grc::audio::test {
std::atomic<uint64_t> allocations{0};
bool counting = false;
}
void *operator new(size_t n) {
  if (grc::audio::test::counting) ++grc::audio::test::allocations;
  if (void *p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
void *operator new[](size_t n) { return ::operator new(n); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }
void operator delete[](void *p, size_t) noexcept { std::free(p); }
