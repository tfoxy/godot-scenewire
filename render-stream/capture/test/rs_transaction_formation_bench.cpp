// Replay the independently built draw-patch golden snapshots through the encoder thread's
// transaction formation phases. Each replay starts with fresh history; scratch/output buffers
// are reused between updates, as on a single live connection.
#include <algorithm>
#include <array>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <vector>

#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs2_golden_states.h"
#include "rs_live_coding.h"

namespace {
using namespace grc;
using namespace grc::rs2;
using Bytes = std::vector<std::uint8_t>;
// The encoder is single-threaded. CPU time keeps scheduler wait out of this benchmark.
using Tick = std::clock_t;

std::uint32_t u32(const std::uint8_t *p) {
  return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
         (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}

std::vector<Bytes> golden_transactions() {
  std::ifstream file(std::string(GRC_GOLDEN24_DIR) + "/draw-patch.rs24", std::ios::binary);
  Bytes recording(std::istreambuf_iterator<char>(file), {});
  std::vector<Bytes> txs;
  for (std::size_t at = 8; at + 8 <= recording.size();) {
    const std::size_t size = 4 + u32(recording.data() + at);
    if (size > recording.size() - at) std::abort();
    const std::string_view meta(reinterpret_cast<const char *>(recording.data() + at + 8),
                                u32(recording.data() + at + 4));
    if (meta.starts_with("{\"type\":\"transaction\"")) {
      txs.emplace_back(recording.begin() + at, recording.begin() + at + size);
    }
    at += size;
  }
  return txs;
}

}  // namespace

int main(int argc, char **argv) {
  const int repeats = argc > 1 ? std::atoi(argv[1]) : 200;
  if (repeats <= 0) return 2;
  std::vector<Snapshot> states;
  for (int n = 1; n <= 19; ++n) states.push_back(golden::draw_state(n));
  const auto expected = golden_transactions();
  if (expected.size() != states.size()) return 2;
  std::array<Tick, 5> total{};
  std::uint64_t coded_bytes = 0;
  for (int r = 0; r < repeats + 1; ++r) {
    rs13::Predictor predictor;
    rs13::PredictMeta meta;
    Bytes previous, predicted, coded;
    for (std::size_t i = 0; i < states.size(); ++i) {
      const bool full = i == 0 || states[i].seq == 6;
      const auto t0 = std::clock();
      Transaction tx = full ? make_full(states[i]) : make_patch(states[i - 1], states[i]);
      // The golden draw recording writes the unsupported list on every patch.
      if (!full) {
        tx.unsupported_as_base = false;
        tx.unsupported = states[i].unsupported;
      }
      const auto t1 = std::clock();
      const Bytes raw = encode_transaction(tx);
      const auto t2 = std::clock();
      rs13::predict_meta(tx, &meta);
      const auto t3 = std::clock();
      if (predictor.encode(meta, raw.data(), raw.size(), &predicted) != rs13::Status::Ok) {
        return 1;
      }
      const auto t4 = std::clock();
      if (!rs::live_coding::encode_transaction(
              predicted.data(), predicted.size(), tx.seq, full ? nullptr : previous.data(),
              full ? 0 : previous.size(), full ? 0 : *tx.base_seq, &coded)) {
        return 1;
      }
      const auto t5 = std::clock();
      if (r == 0) {
        if (predicted != expected[i]) {
          std::fprintf(stderr, "golden mismatch at transaction %zu\n", i + 1);
          return 1;
        }
      } else {
        const std::array times{t1 - t0, t2 - t1, t3 - t2, t4 - t3, t5 - t4};
        for (std::size_t k = 0; k < total.size(); ++k) total[k] += times[k];
        coded_bytes += coded.size();
      }
      previous.swap(predicted);
    }
  }
  const double updates = repeats * states.size();
  const double ns_per_tick = 1e9 / CLOCKS_PER_SEC;
  const double diff = total[0] * ns_per_tick / updates;
  const double encode = total[1] * ns_per_tick / updates;
  const double typed = total[2] * ns_per_tick / updates;
  const double predict = total[3] * ns_per_tick / updates;
  const double coding = total[4] * ns_per_tick / updates;
  std::printf("updates=%.0f diff_ns=%.1f encode_ns=%.1f typed_ns=%.1f predict_ns=%.1f coding_ns=%.1f "
              "total_ns=%.1f coded_bytes=%llu\n",
              updates, diff, encode, typed, predict, coding, diff + encode + typed + predict + coding,
              static_cast<unsigned long long>(coded_bytes / repeats));
}
