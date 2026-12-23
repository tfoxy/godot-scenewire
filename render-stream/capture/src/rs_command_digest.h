#pragma once

#include "rs2_codec.h"
#include "rs_sha256.h"

namespace grc::rs {

// /11 defines the stable content_version as the
// first 53 bits of the SHA-256 of its encoded command list (JSON, then the f32 and i32 blocks,
// each length-prefixed), never 0. 53 bits keep it an exact JSON number in every decoder; a
// collision between two lists one item holds at a base and a target is a 2^-53 event.
// `scratch` keeps the encoding's storage between calls. A buffer that grew past kKeepBytes is let go
// before the call returns, so one huge list does not pin its encoding.
struct CommandDigestScratch {
  static constexpr std::size_t kKeepBytes = 16u << 10;  // each
  static constexpr std::size_t kMaxBytes = 3 * kKeepBytes;
  std::string json;
  std::vector<float> f32;
  std::vector<std::int32_t> i32;

  std::size_t bytes() const {
    return json.capacity() + f32.capacity() * sizeof(float) + i32.capacity() * sizeof(std::int32_t);
  }
  void trim(std::size_t keep = kKeepBytes) {
    // Swapped, not assigned: a string keeps its storage when a short one is moved into it.
    if (json.capacity() > keep) std::string().swap(json);
    if (f32.capacity() > keep / sizeof(float)) std::vector<float>().swap(f32);
    if (i32.capacity() > keep / sizeof(std::int32_t)) std::vector<std::int32_t>().swap(i32);
  }
  void release() { trim(0); }
};

inline std::uint64_t command_list_digest(const std::vector<rs2::Command> &commands,
                                         CommandDigestScratch *scratch) {
  auto &[json, f32, i32] = *scratch;
  json.clear();
  f32.clear();
  i32.clear();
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
  scratch->trim();
  const std::array<std::uint8_t, 32> digest = sha.finish();
  std::uint64_t v = 0;
  for (int k = 0; k < 7; ++k) {
    v |= static_cast<std::uint64_t>(digest[static_cast<std::size_t>(k)]) << (8 * k);
  }
  v &= (std::uint64_t{1} << 53) - 1;
  return v == 0 ? 1 : v;
}

inline std::uint64_t command_list_digest(const std::vector<rs2::Command> &commands) {
  CommandDigestScratch scratch;
  return command_list_digest(commands, &scratch);
}

}  // namespace grc::rs
