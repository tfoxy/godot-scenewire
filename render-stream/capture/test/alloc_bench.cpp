// Identical workload for the private heap and the static libc++ default.
#define WIN32_LEAN_AND_MEAN
#define PSAPI_VERSION 2
#include <windows.h>
#include <psapi.h>
#include <realtimeapiset.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <numeric>
#include <thread>

namespace {
constexpr int frames = 600;
constexpr int per_frame = 2000;
constexpr std::array sizes{16, 24, 32, 32, 48, 64, 64, 80, 96, 128, 160, 192, 256, 512, 1024, 4096};
static_assert(per_frame % sizes.size() == 0);
using Frame = std::chrono::duration<int, std::ratio<1, 60>>;
using Clock = std::chrono::steady_clock;

PROCESS_MEMORY_COUNTERS_EX memory() {
  PROCESS_MEMORY_COUNTERS_EX info{};
  if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&info),
                            sizeof info)) std::abort();
  return info;
}

ULONG64 process_cycles() {
  ULONG64 cycles;
  if (!QueryProcessCycleTime(GetCurrentProcess(), &cycles)) std::abort();
  return cycles;
}

ULONG64 thread_cycles() {
  ULONG64 cycles;
  if (!QueryThreadCycleTime(GetCurrentThread(), &cycles)) std::abort();
  return cycles;
}

// Only size the unpaced run with this coarse clock. Never convert cycles
// to time using a nominal CPU frequency.
long long cpu_ticks() {
  FILETIME created, exited, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) std::abort();
  auto ticks = [](FILETIME t) { return (static_cast<long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
  return ticks(kernel) + ticks(user);
}

struct Totals {
  long long ticks = 0;
  long long process = 0;
  long long game = 0;
  long long encoder = 0;
  double seconds = 0;
};

// std::barrier can sleep for a whole system timer tick, longer than a frame's work. Spin instead. The
// per-thread cycles leave the waits out. The process total includes them.
class Phase {
 public:
  void arrive_and_wait() {
    const int turn = turn_.load(std::memory_order_acquire);
    if (arrived_.fetch_add(1, std::memory_order_acq_rel) == 1) {
      arrived_.store(0, std::memory_order_relaxed);
      turn_.store(turn + 1, std::memory_order_release);
      return;
    }
    while (turn_.load(std::memory_order_acquire) == turn) YieldProcessor();
  }

 private:
  std::atomic<int> arrived_{0};
  std::atomic<int> turn_{0};
};

// The control touches the same number of bytes and passes the same pointer
// slots between threads. Volatile keeps both delete loops in the control.
constexpr auto bytes = std::accumulate(sizes.begin(), sizes.end(), 0) * (per_frame / sizes.size());
char scratch[bytes];
void *volatile blocks[per_frame];

int run(bool paced, int minimum_batches) {
  Phase phase;
  bool allocate = false;
  bool stop = false;
  ULONG64 encoder_used = 0;
  std::thread encoder([&] {
    for (;;) {
      phase.arrive_and_wait();
      if (stop) return;
      encoder_used = 0;
      for (int frame = 0; frame < frames; ++frame) {
        phase.arrive_and_wait();
        const auto start = thread_cycles();
        for (int i = 1; i < per_frame; i += 2) {
          void *p = blocks[i];
          if (allocate) ::operator delete(p);
        }
        encoder_used += thread_cycles() - start;
        phase.arrive_and_wait();
      }
      phase.arrive_and_wait();
    }
  });

  auto batch = [&](bool real, Totals &sum) {
    allocate = real;
    const auto ticks = cpu_ticks();
    const auto process = process_cycles();
    ULONG64 game = 0;
    const auto start = Clock::now();
    phase.arrive_and_wait();
    for (int frame = 0; frame < frames; ++frame) {
      char *next = scratch;
      auto from = thread_cycles();
      for (int i = 0; i < per_frame; ++i) {
        // Rotate the mix so each size is freed on both threads.
        const auto size = sizes[(i + frame) % sizes.size()];
        void *p = real ? ::operator new(size) : next;
        next += size;
        blocks[i] = p;
        static_cast<volatile char *>(p)[size - 1] = 1;
      }
      game += thread_cycles() - from;
      phase.arrive_and_wait();
      from = thread_cycles();
      for (int i = 0; i < per_frame; i += 2) {
        void *p = blocks[i];
        if (real) ::operator delete(p);
      }
      game += thread_cycles() - from;
      phase.arrive_and_wait();
      if (paced) std::this_thread::sleep_until(start + std::chrono::duration_cast<Clock::duration>(Frame(frame + 1)));
    }
    phase.arrive_and_wait();
    sum.seconds += std::chrono::duration<double>(Clock::now() - start).count();
    sum.game += game;
    sum.process += process_cycles() - process;
    sum.ticks += cpu_ticks() - ticks;
    sum.encoder += encoder_used;
  };

  Totals work, control;
  const auto baseline = memory().PrivateUsage;
  int batches = 0;
  do {
    if (batches == 100) {
      std::fprintf(stderr, "CPU calibration failed after %d frames: work_ticks=%lld control_ticks=%lld\n",
                   batches * frames, work.ticks, control.ticks);
      std::exit(1);
    }
    batch(false, control);
    batch(true, work);
    ++batches;
    // Calibrate to 250 ms net CPU, allowing for tick rounding. Repeat the
    // same number of frames at 60 Hz where short bursts can miss every tick.
  } while (batches < minimum_batches || (!paced && work.ticks - control.ticks < 2500000));

  const auto end = memory();
  stop = true;
  phase.arrive_and_wait();
  encoder.join();
  if (!paced) {
    std::printf("allocator=%s calibration_net_cpu_ms=%.1f\n", ALLOCATOR_NAME, (work.ticks - control.ticks) / 1e4);
  }
  const auto total = batches * frames;
  const double pairs = total * per_frame;
  std::printf("allocator=%s mode=%s frames=%d allocations=%d remote_frees=%d elapsed_s=%.3f fps=%.2f "
              "process_cycles=%lld control_cycles=%lld process_cycles_per_pair=%.2f "
              "game_cycles_per_pair=%.2f encoder_cycles_per_pair=%.2f encoder_cycles_per_remote_free=%.2f "
              "baseline_bytes=%zu peak_bytes=%zu final_bytes=%zu retained_bytes=%lld\n",
              ALLOCATOR_NAME, paced ? "paced" : "unpaced", total, total * per_frame, total * per_frame / 2,
              work.seconds, total / work.seconds, work.process, control.process,
              (work.process - control.process) / pairs, (work.game - control.game) / pairs,
              (work.encoder - control.encoder) / pairs, (work.encoder - control.encoder) / (pairs / 2),
              baseline, end.PeakPagefileUsage, end.PrivateUsage,
              static_cast<long long>(end.PrivateUsage) - static_cast<long long>(baseline));
  std::fflush(stdout);
  return batches;
}
}  // namespace

int main(int argc, char **) {
  // Commit the control storage before taking either memory baseline.
  for (volatile char &c : scratch) c = 0;
  const int batches = run(false, 1);
  if (argc > 1) run(true, batches);  // any argument: the same work again at 60 Hz
}
