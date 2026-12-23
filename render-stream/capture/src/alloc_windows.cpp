// Linked only into images that own their C++ allocations. C malloc/free and
// the OS page allocator remain independent of these replaceable operators.
#include <cstddef>
#include <new>

#include <mimalloc.h>

extern "C" void *grc_allocate(std::size_t size, std::size_t alignment);

#ifdef GRC_HEAP_ACCOUNTING
extern "C" void grc_deallocate(void *p);
#endif

namespace {
void deallocate(void *p) noexcept {
#ifdef GRC_HEAP_ACCOUNTING
  grc_deallocate(p);
#else
  mi_free(p);
#endif
}

// The C build of mi_new aborts on failure. Keep the C++ new-handler contract.
void *allocate(std::size_t size, std::size_t alignment = 0) {
  if (!size) size = 1;
  for (;;) {
    void *p = grc_allocate(size, alignment);
    if (p) return p;
    const auto handler = std::get_new_handler();
    if (!handler) throw std::bad_alloc();
    handler();
  }
}

void *try_allocate(std::size_t size, std::size_t alignment = 0) noexcept {
  try {
    return allocate(size, alignment);
  } catch (...) {
    return nullptr;
  }
}
}  // namespace

void *operator new(std::size_t n) { return allocate(n); }
void *operator new[](std::size_t n) { return allocate(n); }
void *operator new(std::size_t n, const std::nothrow_t &) noexcept { return try_allocate(n); }
void *operator new[](std::size_t n, const std::nothrow_t &) noexcept { return try_allocate(n); }
void *operator new(std::size_t n, std::align_val_t a) { return allocate(n, static_cast<std::size_t>(a)); }
void *operator new[](std::size_t n, std::align_val_t a) { return allocate(n, static_cast<std::size_t>(a)); }
void *operator new(std::size_t n, std::align_val_t a, const std::nothrow_t &) noexcept {
  return try_allocate(n, static_cast<std::size_t>(a));
}
void *operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t &) noexcept {
  return try_allocate(n, static_cast<std::size_t>(a));
}

void operator delete(void *p) noexcept { deallocate(p); }
void operator delete[](void *p) noexcept { deallocate(p); }
void operator delete(void *p, std::size_t) noexcept { deallocate(p); }
void operator delete[](void *p, std::size_t) noexcept { deallocate(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { deallocate(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { deallocate(p); }
void operator delete(void *p, std::align_val_t) noexcept { deallocate(p); }
void operator delete[](void *p, std::align_val_t) noexcept { deallocate(p); }
void operator delete(void *p, std::size_t, std::align_val_t) noexcept { deallocate(p); }
void operator delete[](void *p, std::size_t, std::align_val_t) noexcept { deallocate(p); }
void operator delete(void *p, std::align_val_t, const std::nothrow_t &) noexcept { deallocate(p); }
void operator delete[](void *p, std::align_val_t, const std::nothrow_t &) noexcept { deallocate(p); }
