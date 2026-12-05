#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "rs_platform.h"

namespace grc::latency_probe {

// Keep the disabled path to one cached lookup and skip all timing and queue bookkeeping.
inline std::FILE *trace_file() {
  static std::FILE *const file = []() {
    const char *path = rs::env("GRC_LATENCY_TRACE");
    return path != nullptr && *path != '\0' ? std::fopen(path, "w") : nullptr;
  }();
  return file;
}

struct Transaction {
  std::uint64_t seq = 0;
  std::uint64_t frame = 0;
};

// Formation calls the built-in carrier's enqueue synchronously. Carry its identity across
// that call without parsing the coded message or adding fields to the carrier or wire contract.
inline thread_local Transaction sending;
class SendingTransaction {
 public:
  explicit SendingTransaction(Transaction tx) : previous_(sending) { sending = tx; }
  ~SendingTransaction() { sending = previous_; }
  SendingTransaction(const SendingTransaction &) = delete;
  SendingTransaction &operator=(const SendingTransaction &) = delete;

 private:
  Transaction previous_;
};

inline void trace(std::FILE *file, const char *event, std::uint64_t conn, Transaction tx,
                  std::uint64_t a, std::uint64_t b = 0) {
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);
  std::fprintf(file,
      "{\"event\":\"%s\",\"ns\":%llu,\"conn\":%llu,\"seq\":%llu,\"frame\":%llu,\"a\":%llu,\"b\":%llu}\n",
      event, static_cast<unsigned long long>(ns), static_cast<unsigned long long>(conn),
      static_cast<unsigned long long>(tx.seq), static_cast<unsigned long long>(tx.frame),
      static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
  std::fflush(file);
}

}  // namespace grc::latency_probe
