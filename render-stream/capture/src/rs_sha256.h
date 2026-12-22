// SHA-256 (FIPS 180-4), dependency-free.
//
// Texture payloads are content-addressed by the lowercase hex SHA-256 of their
// canonical `render-stream-texture/1` bytes (render-stream.md "Texture payload"). The capture hashes each payload on the thread that called the
// RenderingServer, right after copying it, so this is plain, allocation-free
// and reentrant: one Sha256 object per hash, no shared state.
//
// G8sha: the compression function's paths have bit-identical output. `portable` is the original
// plain C++; `sha_ni` uses the x86 SHA extensions (sha256rnds2/msg1/msg2); `avx2` vectorizes the
// message schedule for x86-64 CPUs that lack them. A default-constructed Sha256 uses
// sha256_default_path(): sha_ni when CPUID says the CPU has SHA, SSSE3 and SSE4.1, else avx2 when
// the CPU has AVX2 and BMI2 and the OS saves the wide registers, else portable, decided once per
// process, never failing.
// Apple arm64 uses ARMv8 SHA2 when compiled with __ARM_FEATURE_SHA2; its results match the
// portable path. Other builds retain their existing dispatch and baseline instruction set.
#ifndef GRC_RS_SHA256_H
#define GRC_RS_SHA256_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace grc {

enum class Sha256Path : std::uint8_t {
  portable,
  sha_ni,
  avx2,
#if defined(__APPLE__)
  arm_sha2,
#endif
#line 28
};

// Whether this CPU can run `path` (portable: always).
bool sha256_path_available(Sha256Path path);
// The path a default-constructed Sha256 uses (detected once, then cached).
Sha256Path sha256_default_path();
// "portable", "sha-ni" or "avx2".
const char *sha256_path_name(Sha256Path path);

class Sha256 {
 public:
  Sha256();
  // Forces a path (the tests and the bench). An unavailable path falls back to portable, so a
  // forced hash never faults; callers that must know check sha256_path_available() first.
  explicit Sha256(Sha256Path path);
  void update(const void *data, std::size_t size);
  // Finishes the hash. The object must not be updated afterwards.
  std::array<std::uint8_t, 32> finish();

  // Compresses `blocks` consecutive 64-byte blocks at `data` into `state`.
  using BlocksFn = void (*)(std::uint32_t state[8], const std::uint8_t *data, std::size_t blocks);

 private:
  BlocksFn blocks_;
  std::uint32_t state_[8];
  std::uint8_t buffer_[64];
  std::size_t buffered_ = 0;
  std::uint64_t total_bytes_ = 0;
};

// Lowercase hex of a digest.
std::string sha256_hex(const std::array<std::uint8_t, 32> &digest);

// One-shot lowercase hex SHA-256 of `size` bytes at `data`.
std::string sha256_hex(const void *data, std::size_t size);

}  // namespace grc

#endif  // GRC_RS_SHA256_H
