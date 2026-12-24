// Reload with live host threads, then exit child processes with both DLLs
// still loaded and the same threads still waiting.
#define WIN32_LEAN_AND_MEAN
#define PSAPI_VERSION 2
#include <windows.h>
#include <psapi.h>

#include <array>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "grc_carrier.h"

namespace {
constexpr int count = 3;
std::array<void *, count> blocks;
int iteration;
bool dll_last;
int completed;
int failures;

void require(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "cycle=%d last=%s failed at %s (Win32 %lu)\n",
                 iteration, dll_last ? "dll" : "host", what, GetLastError());
    std::exit(1);
  }
}

// Run in the host immediately after the probe releases its arenas. Querying
// after FreeLibrary returns can instead observe a different allocation.
void check_release() {
  if (completed != 1) return;
  completed = 2;
  for (int i = 0; i < count; ++i) {
    MEMORY_BASIC_INFORMATION info{};
    const auto bytes = VirtualQuery(blocks[i], &info, sizeof info);
    if (bytes && info.State == MEM_FREE) continue;
    std::fprintf(stderr, "cycle=%d last=%s failed at released heap thread=%d block=%p "
                         "base=%p allocation=%p region_bytes=%zu state=%#lx type=%#lx Win32=%lu\n",
                 iteration, dll_last ? "dll" : "host", i, blocks[i], info.BaseAddress, info.AllocationBase,
                 info.RegionSize, info.State, info.Type, bytes ? 0UL : GetLastError());
    ++failures;
  }
}

template <typename F>
F symbol(HMODULE dll, const char *name) {
  auto p = GetProcAddress(dll, name);
  require(p != nullptr, name);
  return reinterpret_cast<F>(p);
}

void unload(HMODULE dll, const wchar_t *name) {
  require(FreeLibrary(dll) && !GetModuleHandleW(name), "FreeLibrary");
}

void cycle(bool exit_loaded) {
  std::barrier phase(count + 1);
  std::array<std::thread, count> hosts;
  decltype(&grc_carrier_register) refuse = nullptr;
  void *(*allocate)(bool) = nullptr;
  void (*release)(void *) = nullptr;
  // Include host threads already running at LoadLibrary.
  for (int i = 0; i < count; ++i) {
    hosts[i] = std::thread([&, i] {
      phase.arrive_and_wait();
      blocks[i] = allocate(false);
      for (int n = 0; n < 32; ++n) require(refuse(nullptr) == -1, "carrier rejection");
      phase.arrive_and_wait();
      phase.arrive_and_wait();  // Let the host measure all live blocks.
      release(blocks[(i + 1) % count]);
      phase.arrive_and_wait();
      phase.arrive_and_wait();  // Wait for FreeLibrary or ExitProcess.
    });
  }
  constexpr auto capture = L"render_stream_capture.dll";
  constexpr auto probe = L"rs_alloc_probe.dll";
  HMODULE real = LoadLibraryW(capture);
  HMODULE test = LoadLibraryW(probe);
  require(real && test, "LoadLibrary");
  refuse = symbol<decltype(refuse)>(real, "grc_carrier_register");
  allocate = symbol<decltype(allocate)>(test, "allocate_block");
  release = symbol<decltype(release)>(test, "release_block");
  auto shutdown = symbol<void (*)(int *, void (*)())>(test, "shutdown_heap");

  // Grow capture's refusal vector on the host and reallocate it on other
  // threads. Its strings are freed by the DLL's static destructor.
  require(refuse(nullptr) == -1, "initial carrier rejection");
#if SCENEWIRE_DEV_PATHS
  auto heap_bytes = symbol<std::size_t (*)()>(test, "heap_bytes");
  auto block_bytes = symbol<std::size_t (*)(void *)>(test, "block_bytes");
  const auto baseline = heap_bytes();
#endif
  phase.arrive_and_wait();
  phase.arrive_and_wait();
#if SCENEWIRE_DEV_PATHS
  auto expected = baseline;
  for (auto p : blocks) expected += block_bytes(p);
  require(heap_bytes() == expected, "live thread usable bytes");
  // Both a positive and a negative balance must survive thread detach.
  void *extra = nullptr;
  std::thread([&] { extra = allocate(false); }).join();
  require(heap_bytes() == expected + block_bytes(extra), "detached allocating thread");
  std::thread([&] { release(extra); }).join();
  require(heap_bytes() == expected, "detached free-only thread");
#endif
  phase.arrive_and_wait();
  phase.arrive_and_wait();
#if SCENEWIRE_DEV_PATHS
  require(heap_bytes() == baseline, "cross-thread frees return to baseline");
#endif
  completed = 0;
  shutdown(&completed, check_release);
  release(allocate(dll_last));  // Last allocation on a joined DLL worker or the host.
  if (exit_loaded) ExitProcess(0);
  unload(test, probe);
  if (completed != 2) {
    std::fprintf(stderr, "cycle=%d last=%s late destructor / heap release stage=%d expected=2\n",
                 iteration, dll_last ? "dll" : "host", completed);
    ++failures;
  }
  unload(real, capture);
  phase.arrive_and_wait();
  for (auto &thread : hosts) thread.join();
}

SIZE_T private_bytes() {
  PROCESS_MEMORY_COUNTERS_EX info{};
  require(GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&info),
                               sizeof info), "GetProcessMemoryInfo");
  return info.PrivateUsage;
}

void child() {
  wchar_t path[MAX_PATH];
  const auto length = GetModuleFileNameW(nullptr, path, MAX_PATH);
  require(length && length < MAX_PATH, "GetModuleFileName");
  auto cmd = std::wstring(L"\"") + path + (dll_last ? L"\" dll " : L"\" host ") + std::to_wstring(iteration);
  STARTUPINFOW si{};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi{};
  require(CreateProcessW(path, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi), "CreateProcess");
  CloseHandle(pi.hThread);
  DWORD code = 1;
  require(WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0 &&
          GetExitCodeProcess(pi.hProcess, &code), "child exit");
  if (code != 0) {
    std::fprintf(stderr, "cycle=%d last=%s child exit code=%#lx\n", iteration, dll_last ? "dll" : "host", code);
    ++failures;
  }
  CloseHandle(pi.hProcess);
}
}  // namespace

void check_retained() {
  HMODULE test = LoadLibraryW(L"rs_alloc_probe.dll");
  require(test != nullptr, "LoadLibrary");
  const auto bytes = symbol<std::size_t (*)(void (*)())>(test, "retained_after_reuse")([] { Sleep(50); });
  std::printf("retained_after_reuse_bytes=%zu\n", bytes);
  if (bytes > (2u << 20)) ++failures;
  unload(test, L"rs_alloc_probe.dll");
}

int main(int argc, char **argv) {
  if (argc == 3) {
    iteration = std::atoi(argv[2]);
    dll_last = argv[1][0] == 'd';
    cycle(true);
    return 1;
  }
  check_retained();
  constexpr int iterations = 100;
  const auto before = private_bytes();
  for (iteration = 1; iteration <= iterations; ++iteration) {
    dll_last = iteration % 2;
    cycle(false);
  }
  const auto after = private_bytes();
  for (iteration = 1; iteration <= iterations; ++iteration) {
    dll_last = iteration % 2;
    child();
  }
  std::printf("reloads=%d child_exits=%d failures=%d private_before_bytes=%zu private_after_bytes=%zu\n",
              iterations, iterations, failures, before, after);
  return failures ? 1 : 0;
}
