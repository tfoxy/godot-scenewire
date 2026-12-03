// Standalone CPU microbench, deliberately outside CTest: run under quiet.sh exclusive.
// Build this same file against both source revisions in RelWithDebInfo, without LTO.
//   rs_audio_sender_bench [--batches N] [--ack-rate acknowledgements_per_second]
// Producer allocation/validation, Hub setup and fixture construction are outside the clock.
// The timed hand-off is Sender::pump through a synchronous, non-retaining carrier; it includes
// wire encoding, queue retirement and sender accounting, but no socket or receiver work.
#include "rs_audio_hub.h"
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace a = grc::audio;
namespace {
using Clock = std::chrono::steady_clock;
constexpr std::uint64_t at_us = 1000000;
constexpr std::uint64_t handoffs_per_second = 373;

void require(bool ok, const char *message) {
  if (!ok) throw std::runtime_error(message);
}

struct Carrier final : grc::rs2::LiveTransport, a::MediaTransport {
  bool threaded = false;
  std::uint64_t messages = 0, bytes = 0;
  bool send_binary(std::uint32_t, a::Bytes v) override {
    ++messages; bytes += v.size(); return true;
  }
  bool send_text(std::uint32_t, std::string) override { return true; }
  void close(std::uint32_t, std::uint16_t, std::string) override {}
  std::uint64_t queued_bytes(std::uint32_t) const override { return 0; }
  std::uint64_t max_queued_bytes(std::uint32_t) const override { return 0; }
  bool media_threaded(std::uint32_t) const override { return threaded; }
  bool send_media(std::uint32_t conn, std::uint8_t cls, std::uint32_t,
                  std::uint32_t, std::uint64_t, a::Bytes v) override {
    if (cls == 0) return true;
    return send_binary(conn, std::move(v));
  }
};

a::Block block(bool lane) {
  a::Block b;
  b.header.kind = lane ? 2 : 1; b.header.lane = lane ? 1 : 0;
  b.header.frames = lane ? 512 : 2048;
  b.header.made_us = at_us; b.header.due_us = at_us;
  b.payload.resize(b.header.frames * 4, 0x5a);
  return b;
}

double ns(Clock::duration duration) {
  return std::chrono::duration<double, std::nano>(duration).count();
}

void handoff(bool threaded, bool lane, unsigned batches) {
  Carrier carrier; carrier.threaded = threaded;
  a::Sender sender(a::Config{}, carrier, false); sender.add(1, "bench");
  const auto fixture = block(lane);
  // Keep the lane queue short: pump checks deadlines of every queued lane on each dequeue.
  const unsigned batch = lane ? 8 : 256;
  if (lane) batches *= 32;  // Equal hand-off counts for both kinds.
  constexpr unsigned warmup = 16;
  Clock::duration elapsed{};
  for (unsigned i = 0; i < batches + warmup; ++i) {
    for (unsigned j = 0; j < batch; ++j)
      require(sender.block(1, fixture, {}, at_us), "fixture block refused");
    const auto begin = Clock::now();
    sender.pump(threaded, at_us + 1);
    const auto end = Clock::now();
    if (i >= warmup) elapsed += end - begin;
  }
  const std::uint64_t total = std::uint64_t(batches + warmup) * batch;
  const auto stats = sender.stats(1);
  require(carrier.messages == total && carrier.bytes == total * (48 + fixture.payload.size()) &&
          stats.sent[lane ? 2 : 1] == total && stats.stalls == 0 &&
          stats.dropped[2] == 0 && sender.take_closes().empty(), "hand-off count/byte oracle");
  const auto measured = std::uint64_t(batches) * batch;
  const double per = ns(elapsed) / measured;
  std::printf("{\"metric\":\"unarmed_handoff\",\"path\":\"%s\",\"kind\":\"%s\","
              "\"handoffs\":%llu,\"wire_bytes\":%zu,\"elapsed_ns\":%.0f,\"ns_per_handoff\":%.6f,"
              "\"handoffs_per_s\":%llu,\"cpu_ns_per_s\":%.6f}\n",
              threaded ? "media" : "legacy", lane ? "lane" : "take",
              static_cast<unsigned long long>(measured), 48 + fixture.payload.size(), ns(elapsed), per,
              static_cast<unsigned long long>(handoffs_per_second), per * handoffs_per_second);
}

// The template lets the identical benchmark source compile against a revision without credit.
// Do not emulate ack parsing on that revision: report the unsupported row explicitly.
template<class Hub, class Sender>
void ack_parse(unsigned batches, double ack_rate) {
  if constexpr (requires(Sender &s) { s.credit(1, 65536); s.ack(1, 0); }) {
    Carrier carrier;
    Hub hub(a::Config{}, carrier, false, false, false);
    auto &sender = hub.sender(); sender.add(1, "ws"); hub.opened(1, 1, 65536);
    sender.pump(false, at_us + 1);
    const auto fixture = block(false);
    std::uint64_t cumulative = 0;
    Clock::duration elapsed{};
    constexpr unsigned warmup = 16;
    for (unsigned i = 0; i < batches + warmup; ++i) {
      for (unsigned j = 0; j < 8; ++j)
        require(sender.block(1, fixture, {}, at_us), "ack fixture block refused");
      sender.pump(false, at_us + 1);
      std::array<std::string, 4> texts;
      for (auto &text : texts) {
        cumulative += 2 * (48 + fixture.payload.size());
        text = "{\"type\":\"ack\",\"bytes\":" + std::to_string(cumulative) + "}";
      }
      bool accepted = true;
      const auto begin = Clock::now();
      for (const auto &text : texts) accepted &= hub.message(1, text);
      const auto end = Clock::now();
      require(accepted, "armed cumulative ack refused");
      if (i >= warmup) elapsed += end - begin;
    }
    const auto evidence = sender.evidence().at(1);
    require(evidence.acked_bytes == cumulative && carrier.bytes == cumulative &&
            evidence.stats.stalls == 0 && sender.take_closes().empty(), "ack byte/count oracle");
    const auto measured = std::uint64_t(batches) * 4;
    const double per = ns(elapsed) / measured;
    std::printf("{\"metric\":\"armed_ack_parse\",\"acks\":%llu,\"elapsed_ns\":%.0f,\"ns_per_ack\":%.6f,",
                static_cast<unsigned long long>(measured), ns(elapsed), per);
    if (ack_rate >= 0) std::printf("\"acks_per_s\":%.6f,\"cpu_ns_per_s\":%.6f}\n", ack_rate, per * ack_rate);
    else std::puts("\"acks_per_s\":null,\"cpu_ns_per_s\":null}");
  } else {
    (void)batches; (void)ack_rate;
    std::puts("{\"metric\":\"armed_ack_parse\",\"unsupported\":true}");
  }
}
}  // namespace

int main(int argc, char **argv) {
  unsigned batches = 4096;
  double ack_rate = -1;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if ((arg != "--batches" && arg != "--ack-rate") || i + 1 == argc) {
      std::fprintf(stderr, "usage: rs_audio_sender_bench [--batches N] [--ack-rate acks_per_second]\n");
      return 2;
    }
    const std::string_view value = argv[++i];
    if (arg == "--batches") {
      const auto result = std::from_chars(value.data(), value.data() + value.size(), batches);
      if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || !batches || batches > 1000000) return 2;
    } else {
      const auto result = std::from_chars(value.data(), value.data() + value.size(), ack_rate);
      if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || !std::isfinite(ack_rate) || ack_rate < 0) return 2;
    }
  }
  try {
    for (bool threaded : {false, true}) for (bool lane : {false, true}) handoff(threaded, lane, batches);
    ack_parse<a::Hub, a::Sender>(batches * 16, ack_rate);
  } catch (const std::exception &error) {
    std::fprintf(stderr, "rs_audio_sender_bench: %s\n", error.what()); return 1;
  }
}
