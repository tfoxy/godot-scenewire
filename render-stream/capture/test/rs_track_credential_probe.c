/* Test-only LD_PRELOAD probe for rs_track_credential_godot_test.sh. A GDScript cannot call the
 * audio cue C ABI, so it asks through the environment: OS.set_environment(RSTEST_CREDENTIAL_QUERY,
 * view_token) reaches this setenv, which calls the loaded capture's `credential` entry and puts the
 * answer in RSTEST_CREDENTIAL_ANSWER for OS.get_environment: the credential, "-" when the entry
 * returns 0, or "!<reason>" on an error. The capture is found with dlopen(RTLD_NOLOAD) on the path
 * in RSTEST_CAPTURE_LIBRARY, so the probe never loads a second copy. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include "grc_audio_cue.h"

typedef int (*setenv_fn)(const char *, const char *, int);

static int answer(setenv_fn real, const char *text) {
  return real("RSTEST_CREDENTIAL_ANSWER", text, 1);
}

int setenv(const char *name, const char *value, int overwrite) {
  static setenv_fn real;
  if (!real) real = (setenv_fn)dlsym(RTLD_NEXT, "setenv");
  if (!real) return -1;
  if (!name || strcmp(name, "RSTEST_CREDENTIAL_QUERY") != 0) return real(name, value, overwrite);
  const char *path = getenv("RSTEST_CAPTURE_LIBRARY");
  void *handle = path ? dlopen(path, RTLD_NOW | RTLD_NOLOAD) : NULL;
  if (!handle) return answer(real, "!not-loaded");
  int (*get)(grc_audio_cue_v1 *) = (int (*)(grc_audio_cue_v1 *))dlsym(handle, "grc_audio_cue_get_v1");
  grc_audio_cue_v1 table;
  memset(&table, 0, sizeof table);
  int rc;
  if (!get || get(&table) != 1 || table.abi_version != GRC_AUDIO_CUE_ABI_VERSION ||
      table.size != sizeof table || !table.credential) {
    rc = answer(real, "!abi");
  } else {
    char out[256];
    const size_t len = value ? strlen(value) : 0;
    const int n = table.credential(value, len, out, sizeof out - 1);
    if (n < 0) rc = answer(real, "!refused");
    else if (n == 0) rc = answer(real, "-");
    else { out[n] = '\0'; rc = answer(real, out); }
  }
  dlclose(handle);  /* drops only the reference NOLOAD took */
  return rc;
}
