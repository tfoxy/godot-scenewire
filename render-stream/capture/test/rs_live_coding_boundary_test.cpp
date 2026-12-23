#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "rs_live_coding.h"

namespace lc = grc::rs::live_coding;
namespace {
using Bytes = std::vector<std::uint8_t>;

void write_message(std::ofstream &out, const Bytes &message) {
  const auto n = static_cast<std::uint32_t>(message.size());
  const char size[] = {static_cast<char>(n), static_cast<char>(n >> 8),
                       static_cast<char>(n >> 16), static_cast<char>(n >> 24)};
  out.write(size, sizeof(size));
  out.write(reinterpret_cast<const char *>(message.data()), message.size());
}

bool round_trip(const Bytes &message, const Bytes *base, const Bytes &coded,
                std::uint64_t seq, std::uint64_t base_seq) {
  Bytes decoded;
  std::uint64_t got_seq = 0, got_base = 0;
  std::string error;
  if (!lc::decode(coded.data(), coded.size(), base, &decoded, &got_seq, &got_base, &error)) {
    std::fprintf(stderr, "decode failed: %s\n", error.c_str());
    return false;
  }
  return decoded == message && got_seq == seq && got_base == base_seq;
}
}  // namespace

int main(int argc, char **argv) {
  // Optional streams for the independent rs-core-check live-decode cross-check.
  std::ofstream stream, empty_stream;
  if (argc == 3) {
    stream.open(argv[1], std::ios::binary);
    empty_stream.open(argv[2], std::ios::binary);
    if (!stream || !empty_stream) return 2;
  }
  std::mt19937 rng(137);
  constexpr std::size_t large = 3 * 1024 * 1024 + 17;
  using Sizes = std::array<std::size_t, 2>;
  std::vector<Sizes> cases{{1, 1}, {1, 4096}, {4096, 1}, {4096, 61},
                           {large, 1}, {7, large}, {large, large + 1},
                           {large, 128 * 1024 + 1}};
  for (int i = 0; i < 64; ++i) {
    cases.push_back({1 + rng() % 131072, 1 + rng() % 131072});
  }
  std::uint64_t seq = 1;
  Bytes coded;
  int checks = 0;
  for (const auto &[base_size, size] : cases) {
    Bytes base(base_size), target(size);
    for (auto &b : base) b = static_cast<std::uint8_t>(rng());
    for (std::size_t i = 0; i < target.size(); ++i) {
      target[i] = i % 97 < 90 ? base[(base.size() / 2 + i) % base.size()]
                               : static_cast<std::uint8_t>(rng());
    }
    if (!lc::encode_transaction(base.data(), base.size(), seq, nullptr, 0, 0, &coded) ||
        !round_trip(base, nullptr, coded, seq, 0)) {
      std::fprintf(stderr, "full failed for base size %zu\n", base_size);
      return 1;
    }
    ++checks;
    if (stream.is_open()) write_message(stream, coded);
    if (!lc::encode_transaction(target.data(), target.size(), seq + 1, base.data(), base.size(),
                                seq, &coded) ||
        !round_trip(target, &base, coded, seq + 1, seq)) {
      std::fprintf(stderr, "patch failed for base size %zu, target size %zu\n", base_size, size);
      return 1;
    }
    ++checks;
    if (stream.is_open()) write_message(stream, coded);
    seq += 2;
  }
  // The whole base must stay searchable at any size: an update that repeats it codes to almost nothing.
  for (const std::size_t size : {1u << 16, (1u << 19) - 1, 1u << 19, (1u << 19) + 1, 700u << 10, 1u << 20}) {
    Bytes base(size);
    for (auto &b : base) b = static_cast<std::uint8_t>(rng());
    Bytes target = base;
    target[0] ^= 1;
    if (!lc::encode_transaction(target.data(), target.size(), seq + 1, base.data(), base.size(), seq, &coded) ||
        !round_trip(target, &base, coded, seq + 1, seq) || coded.size() > 4096) {
      std::fprintf(stderr, "a repeat of a %zu byte base took %zu bytes\n", size, coded.size());
      return 1;
    }
    ++checks;
    seq += 2;
  }
  const std::uint8_t dummy = 0;
  if (!lc::encode_transaction(&dummy, 0, 1, nullptr, 0, 0, &coded)) return 1;
  Bytes decoded;
  std::uint64_t got_seq = 0, got_base = 0;
  std::string error;
  if (lc::decode(coded.data(), coded.size(), nullptr, &decoded, &got_seq, &got_base, &error)) {
    std::fprintf(stderr, "empty message accepted\n");
    return 1;
  }
  ++checks;
  if (empty_stream.is_open()) write_message(empty_stream, coded);
  std::printf("rs_live_coding_boundary: %d checks, 0 failures\n", checks);
}
