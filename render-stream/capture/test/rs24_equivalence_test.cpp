#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs2_golden_states.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace grc::rs2;

using Bytes = std::vector<std::uint8_t>;

bool normalize_session(const Session &session, std::string_view expected_magic,
                       std::string_view expected_protocol, Bytes &normalized) {
  constexpr std::size_t framing_bytes = 8;
  constexpr std::string_view protocol_key = R"({"type":"session","protocol":")";
  const Bytes header = magic(session.version);
  normalized = encode_session(session);
  const std::string_view binary(reinterpret_cast<const char *>(normalized.data()),
                                normalized.size());
  const auto protocol_at = framing_bytes + protocol_key.size();
  if (binary.size() < protocol_at + expected_protocol.size() + 2 ||
      header.size() != expected_magic.size() ||
      !std::equal(header.begin(), header.end(), expected_magic.begin()) ||
      !binary.substr(framing_bytes).starts_with(protocol_key) ||
      !binary.substr(protocol_at).starts_with(expected_protocol) ||
      binary.substr(protocol_at + expected_protocol.size(), 2) != "\",") {
    return false;
  }

  // Keep the framing and every other field in the comparison.
  std::fill_n(normalized.begin() + protocol_at, expected_protocol.size(), 0);
  normalized.insert(normalized.begin(), header.size(), 0);
  return true;
}

}  // namespace

int main() {
  using namespace grc::rs2;

  constexpr auto versions = std::array{ProtocolVersion::V23, ProtocolVersion::V24};
  constexpr auto magics = std::array{"GRSN\r\n\x1a\n", "GRSO\r\n\x1a\n"};
  constexpr auto protocols = std::array{"render-stream/23", "render-stream/24"};
  constexpr int state_count = 19;

  for (Encoding encoding : {Encoding::Full, Encoding::Patch}) {
    const char *mode = encoding == Encoding::Full ? "full" : "patch";
    Session session = golden::golden_session_v6(encoding, golden::kFullStreamId,
                                                golden::kFullSessionId, Delivery::OutOfBand);
    std::array<Bytes, 2> sessions;
    for (std::size_t i = 0; i < versions.size(); ++i) {
      session.version = versions[i];
      if (!normalize_session(session, magics[i], protocols[i], sessions[i])) {
        std::fprintf(stderr, "FAIL %s %s session magic or protocol\n", mode, protocols[i]);
        return 1;
      }
    }
    if (sessions[0] != sessions[1]) {
      std::fprintf(stderr, "FAIL %s /23 and /24 session bytes after normalization\n", mode);
      return 1;
    }

    Snapshot previous;
    for (int n = 1; n <= state_count; ++n) {
      Snapshot current = golden::state(n);
      std::array<Bytes, 2> records;
      for (std::size_t i = 0; i < versions.size(); ++i) {
        previous.version = current.version = versions[i];
        const Transaction transaction = encoding == Encoding::Full
                                            ? make_full(current)
                                            : make_patch(previous, current);
        records[i] = encode_transaction(transaction);
      }
      if (records[0] != records[1]) {
        std::fprintf(stderr, "FAIL %s state %d /23 and /24 transaction bytes\n", mode, n);
        return 1;
      }
      previous = std::move(current);
    }
  }

  std::printf("/24 equivalence: %d states, full and patch\n", state_count);
  return 0;
}
