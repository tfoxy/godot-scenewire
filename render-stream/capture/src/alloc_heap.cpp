// Compiled as C. Keep the integration in the same object as upstream static.c
// so we can release its per-thread metadata on FreeLibrary. No malloc override.
#include "../vendor/mimalloc/src/static.c"

// Windows sends DLL_THREAD_DETACH only to images still loaded at thread exit.
// Keep track of heaps belonging to host threads that may outlive this image.
// No allocation, CRT destructor or FLS callback is needed for the list.
typedef struct HeapLink {
  mi_heap_t* heap;
  struct HeapLink* next;
  bool registered;
  ULONGLONG collected_ms;
#ifdef GRC_HEAP_ACCOUNTING
  _Atomic(size_t) bytes;
#endif
} HeapLink;
static __thread HeapLink current;
static HeapLink* live;
static SRWLOCK lock = SRWLOCK_INIT;

static void register_thread(void) {
  AcquireSRWLockExclusive(&lock);
  current.registered = true;
  current.next = live;
  live = &current;
  ReleaseSRWLockExclusive(&lock);
}

#ifdef GRC_HEAP_ACCOUNTING
// Only the owner writes its balance. A thread can free more than it allocates,
// so sum modulo size_t, including the balances of threads that already exited.
static size_t detached_bytes;

static void account(size_t delta) {
  const size_t bytes = mi_atomic_load_relaxed(&current.bytes);
  mi_atomic_store_relaxed(&current.bytes, bytes + delta);
}

size_t grc_heap_allocated_bytes(void) {
  AcquireSRWLockShared(&lock);
  size_t bytes = detached_bytes;
  for (HeapLink* link = live; link; link = link->next) {
    bytes += mi_atomic_load_relaxed(&link->bytes);
  }
  ReleaseSRWLockShared(&lock);
  return bytes;
}

void grc_deallocate(void* p) {
  if (!p) return;
  // A free-only thread needs a counter but no heap of its own.
  if (!current.registered) register_thread();
  account(0 - mi_usable_size(p));
  mi_free(p);
}
#endif

// Gives back what the calling thread's heap no longer uses, including blocks that other threads freed.
void grc_heap_collect(void) {
  if (!current.heap) return;
  current.collected_ms = GetTickCount64();
  mi_heap_collect(current.heap, true);
}

// Each thread keeps the pages it frees for its next update (see the purge delay below), and mimalloc 2.2.4
// extends that delay whenever the thread uses one of them again. This is what limits it: a thread that
// allocates gives everything unused back once a second. One that may sleep calls grc_heap_collect first.
void grc_heap_collect_when_due(void) {
  if (current.heap && GetTickCount64() - current.collected_ms >= 1000) grc_heap_collect();
}

void* grc_allocate(size_t size, size_t alignment) {
  if (current.heap == NULL) {
    mi_heap_t* heap = mi_heap_get_default();
    if (!mi_heap_is_initialized(heap)) return NULL;
    current.heap = heap;
    if (!current.registered) register_thread();
    current.collected_ms = GetTickCount64();
  }
  grc_heap_collect_when_due();
  void* p = alignment ? mi_heap_malloc_aligned(current.heap, size, alignment)
                      : mi_heap_malloc(current.heap, size);
#ifdef GRC_HEAP_ACCOUNTING
  if (p) account(mi_usable_size(p));
#endif
  return p;
}

static void NTAPI grc_heap_attach(PVOID module, DWORD reason, LPVOID reserved) {
  // Godot loads us on its main thread, which outlives this DLL. Upstream
  // mimalloc loads system DLLs under the loader lock during process attach.
  mi_win_main_attach(module, reason, reserved);
  if (reason == DLL_PROCESS_ATTACH) {
    // Each update frees and takes back the same pages of a segment. Returning them to Windows at once would
    // fault them in again for the next update, so keep them for a few updates. grc_heap_collect_when_due limits how
    // long that can last.
    mi_option_set(mi_option_purge_delay, 100);
    // Whole free segments still go back at once: 2.2.4 can lose track of an arena's delayed purge.
    mi_option_set(mi_option_arena_purge_mult, 0);
    mi_option_enable(mi_option_abandoned_page_purge);
  }
}

static void NTAPI grc_heap_detach(PVOID module, DWORD reason, LPVOID reserved) {
  if (reason != DLL_THREAD_DETACH) return;
  if (current.registered) {
    AcquireSRWLockExclusive(&lock);
#ifdef GRC_HEAP_ACCOUNTING
    detached_bytes += mi_atomic_load_relaxed(&current.bytes);
#endif
    HeapLink** link = &live;
    while (*link != &current) link = &(*link)->next;
    *link = current.next;
    current.registered = false;
    current.heap = NULL;
    ReleaseSRWLockExclusive(&lock);
  }
  mi_win_main_detach(module, reason, reserved);
}

void grc_heap_unload(void) {
  // destroy_on_exit must stay off. mi_process_done can also run earlier,
  // while static destructors still need both new and delete.
  mi_process_done();
  // FreeLibrary runs after the last call into capture. Static destructors have
  // finished, so no C++ block can cross this point. mi_process_done alone
  // collects just the calling heap. Drain other heaps' cross-thread frees too.
  // We use only backing heaps, whose storage in v2 is mi_thread_data_t except
  // for the static main heap (see mi_thread_data_zalloc in init.c).
  for (HeapLink* link = live; link; link = link->next) {
    if (!link->heap) continue;
    mi_heap_collect(link->heap, true);
    _mi_heap_unsafe_destroy_all(link->heap);
  }
  for (HeapLink* link = live; link; link = link->next) {
    if (link->heap && link->heap != &_mi_heap_main) mi_thread_data_free((mi_thread_data_t*)link->heap);
  }
  _mi_thread_data_collect();
  _mi_arena_unsafe_destroy_all();
  _mi_segment_map_unsafe_destroy();
}

// llvm-mingw ignores static.c's MSVC const_seg pragmas. Register the callbacks
// in this PE image, bracketing the CRT's own TLS callbacks.
__attribute__((section(".CRT$XLB"), used)) static const PIMAGE_TLS_CALLBACK on_attach = grc_heap_attach;
__attribute__((section(".CRT$XLY"), used)) static const PIMAGE_TLS_CALLBACK on_detach = grc_heap_detach;
