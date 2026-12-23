// Count ordinary heap allocations in the synchronous diff only. Both transactions
// are destroyed outside the measurement, and snapshot construction is excluded.
#include <cstddef>
#include <cstdlib>
#include <new>

namespace {
std::size_t allocations = 0;
bool count_allocations = false;
}

void start_allocation_count() {
  allocations = 0;
  count_allocations = true;
}
std::size_t finish_allocation_count() {
  count_allocations = false;
  return allocations;
}

void *operator new(std::size_t size) {
  if (count_allocations) ++allocations;
  if (void *p = std::malloc(size == 0 ? 1 : size)) return p;
  throw std::bad_alloc();
}
void *operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }
