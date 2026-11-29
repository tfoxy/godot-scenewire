#include "grc_fmod.h"
#include <stdio.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static const char *config(void *host, const char *key) {
  (void)host;
  (void)key;
  return NULL;
}

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: grc_fmod_smoke MODULE\n");
    return 2;
  }
#if defined(_WIN32)
  HMODULE library = LoadLibraryA(argv[1]);
  if (!library) {
    fprintf(stderr, "LoadLibrary failed: %lu\n", GetLastError());
    return 1;
  }
  FARPROC symbol = GetProcAddress(library, "grc_fmod_get_v1");
#else
  void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    fprintf(stderr, "dlopen failed: %s\n", dlerror());
    return 1;
  }
  void *symbol = dlsym(library, "grc_fmod_get_v1");
#endif
  int (*get_v1)(grc_fmod_v1 *) = NULL;
  _Static_assert(sizeof(get_v1) == sizeof(symbol), "loader pointer size");
  memcpy(&get_v1, &symbol, sizeof(get_v1));
  if (!get_v1) {
    fprintf(stderr, "missing grc_fmod_get_v1\n");
    return 1;
  }
  grc_fmod_v1 api = {0};
  if (get_v1(NULL) != 0 || get_v1(&api) != 1 ||
      api.abi_version != GRC_FMOD_ABI_VERSION || api.size != sizeof(api) ||
      !api.self || !api.start || !api.state || !api.seat_open || !api.seat_close ||
      !api.link_in || !api.observe || !api.take_get || !api.take_index ||
      !api.release || !api.stop) {
    fprintf(stderr, "invalid grc_fmod_v1 table\n");
    return 1;
  }
  char reason[256] = {0};
  if (api.state(api.self, reason, sizeof(reason)) != 0 || strcmp(reason, "not-started")) {
    fprintf(stderr, "unexpected initial state: %s\n", reason);
    return 1;
  }
  const grc_fmod_host_v1 host = {GRC_FMOD_ABI_VERSION, sizeof(host), NULL, config, NULL, NULL};
  if (api.start(api.self, &host, NULL, reason, sizeof(reason)) != 0 ||
      strcmp(reason, "fmod-not-loaded")) {
    fprintf(stderr, "unexpected no-FMOD start: %s\n", reason);
    return 1;
  }
  memset(reason, 0, sizeof(reason));
  if (api.state(api.self, reason, sizeof(reason)) != 0 || strcmp(reason, "fmod-not-loaded")) {
    fprintf(stderr, "unexpected no-FMOD state: %s\n", reason);
    return 1;
  }
  /* The table and module remain loaded for process life; never dlclose here. */
  puts("PASS FMOD smoke: v1 table; start/state off with fmod-not-loaded");
  return 0;
}
