// The loader can send the TLS detach notification before DllMain. Even
// DllMain itself runs before the MinGW CRT has called static destructors.
// Forward every notification to the normal startup routine, then release
// the private heap only on explicit unload, after the CRT has returned.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern "C" BOOL WINAPI DllMainCRTStartup(HINSTANCE, DWORD, LPVOID);
extern "C" void grc_heap_unload();
#ifdef rs_alloc_probe_EXPORTS
void check_unloaded_heap();
#endif

extern "C" BOOL WINAPI grc_dll_startup(HINSTANCE module, DWORD reason, LPVOID reserved) {
  const BOOL result = DllMainCRTStartup(module, reason, reserved);
  // ExitProcess may have terminated other threads without valid TLS. Let
  // Windows discard the address space after the last destructor runs.
  if (reason == DLL_PROCESS_DETACH && !reserved) {
    grc_heap_unload();
#ifdef rs_alloc_probe_EXPORTS
    check_unloaded_heap();
#endif
  }
  return result;
}
