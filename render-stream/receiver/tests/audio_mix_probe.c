/* LD_PRELOAD library for audio_play_selftest.gd (glibc). The adapter calls rs_audio_mix_probe at the
 * entry and the return of RsAudioPlayback._mix; every allocation and free that thread makes between
 * the two is counted. At exit it prints the counts, and how many audio network threads are left.
 *
 * Godot loads an extension with RTLD_DEEPBIND, under which the extension's own allocations would not
 * come here: this takes the flag off the adapter's load, and says whether it did.
 *
 *   cc -shared -fPIC -O2 -ftls-model=initial-exec -o mix_probe.so audio_mix_probe.c
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

extern void *__libc_malloc(size_t size);
extern void *__libc_calloc(size_t count, size_t size);
extern void *__libc_realloc(void *pointer, size_t size);
extern void *__libc_memalign(size_t alignment, size_t size);
extern void __libc_free(void *pointer);

static __thread int in_mix;
static atomic_ulong mixes;
static atomic_ulong allocations;
static atomic_int hooked;

void *dlopen(const char *file, int mode) {
  void *(*real)(const char *, int) = (void *(*)(const char *, int))dlsym(RTLD_NEXT, "dlopen");
  if (file != NULL && strstr(file, "librs_core_ext") != NULL) {
    mode &= ~RTLD_DEEPBIND;
    atomic_store(&hooked, 1);
  }
  return real(file, mode);
}

static void count(void) {
  if (in_mix) atomic_fetch_add(&allocations, 1);
}

void rs_audio_mix_probe(int entering) {
  in_mix = entering;
  if (!entering) atomic_fetch_add(&mixes, 1);
}

void *malloc(size_t size) {
  count();
  return __libc_malloc(size);
}

void *calloc(size_t n, size_t size) {
  count();
  return __libc_calloc(n, size);
}

void *realloc(void *pointer, size_t size) {
  count();
  return __libc_realloc(pointer, size);
}

void free(void *pointer) {
  count();
  __libc_free(pointer);
}

void *memalign(size_t alignment, size_t size) {
  count();
  return __libc_memalign(alignment, size);
}

void *aligned_alloc(size_t alignment, size_t size) {
  count();
  return __libc_memalign(alignment, size);
}

int posix_memalign(void **pointer, size_t alignment, size_t size) {
  count();
  void *made = __libc_memalign(alignment, size);
  if (made == NULL) return ENOMEM;
  *pointer = made;
  return 0;
}

static int audio_threads(void) {
  int found = 0;
  DIR *tasks = opendir("/proc/self/task");
  if (tasks == NULL) return -1;
  for (struct dirent *task = readdir(tasks); task != NULL; task = readdir(tasks)) {
    char path[300], name[32] = "";
    snprintf(path, sizeof path, "/proc/self/task/%s/comm", task->d_name);
    FILE *comm = fopen(path, "r");
    if (comm == NULL) continue;
    if (fgets(name, sizeof name, comm) != NULL && (strcmp(name, "rs-wt-audio\n") == 0 || strcmp(name, "rs-ws-audio\n") == 0))
      found++;
    fclose(comm);
  }
  closedir(tasks);
  return found;
}

__attribute__((destructor)) static void report(void) {
  if (atomic_load(&mixes) == 0) return; /* a process that played nothing, such as a shell */
  fprintf(stderr, "[mix-probe] hooked=%d mixes=%lu allocations=%lu audio_threads=%d\n", atomic_load(&hooked),
          atomic_load(&mixes), atomic_load(&allocations), audio_threads());
}
