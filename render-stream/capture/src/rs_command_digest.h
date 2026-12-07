#pragma once

#include "rs2_codec.h"
#include "rs_sha256.h"

namespace grc::rs {

// /11 defines the stable content_version as the
// first 53 bits of the SHA-256 of its encoded command list (JSON, then the f32 and i32 blocks,
// each length-prefixed), never 0. 53 bits keep it an exact JSON number in every decoder; a
// collision between two lists one item holds at a base and a target is a 2^-53 event.
inline std::uint64_t command_list_digest(const std::vector<rs2::Command> &commands) {
  std::string json;
  std::vector<float> f32;
  std::vector<std::int32_t> i32;
  rs2::encode_command_list(commands, &json, &f32, &i32);
  Sha256 sha;
  const auto put_len = [&sha](std::uint64_t n) {
    std::uint8_t b[8];
    for (int k = 0; k < 8; ++k) {
      b[k] = static_cast<std::uint8_t>(n >> (8 * k));
    }
    sha.update(b, sizeof(b));
  };
  put_len(json.size());
  sha.update(json.data(), json.size());
  put_len(f32.size());
  if (!f32.empty()) {
    sha.update(f32.data(), f32.size() * sizeof(float));  // the host is little-endian (abi.h)
  }
  put_len(i32.size());
  if (!i32.empty()) {
    sha.update(i32.data(), i32.size() * sizeof(std::int32_t));
  }
  const std::array<std::uint8_t, 32> digest = sha.finish();
  std::uint64_t v = 0;
  for (int k = 0; k < 7; ++k) {
    v |= static_cast<std::uint64_t>(digest[static_cast<std::size_t>(k)]) << (8 * k);
  }
  v &= (std::uint64_t{1} << 53) - 1;
  return v == 0 ? 1 : v;
}

}  // namespace grc::rs
