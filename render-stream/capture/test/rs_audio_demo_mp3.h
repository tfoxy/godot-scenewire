// The live host's MP3 sample (rs_live_host --audio-demo-mp3), beside the demo's looping WAV: a
// self-made 2250 Hz tone at -12 dBFS, 3 s of joint-stereo 64 kbit/s MP3 at 48 kHz, and the WAV
// variant announced after it, which a client that takes the original never asks for.
#ifndef GRC_RS_AUDIO_DEMO_MP3_H
#define GRC_RS_AUDIO_DEMO_MP3_H
#include <cstdint>
#include <string>
#include <vector>

#include "rs_audio_hub.h"

namespace demo_mp3 {

// One MPEG-1 layer III frame of the tone, from lame 3.100 without a bit reservoir or a Xing frame,
// and the zeros that fill its 192 bytes left out. The frame stands alone and the tone has whole
// cycles in each of its two granules, so the frame repeated is the tone.
inline constexpr std::uint8_t kFrame[] = {
    0xff, 0xfb, 0x54, 0x64, 0x00, 0x0f, 0xf0, 0x6c, 0x0e, 0xc3, 0x00, 0x20,
    0xba, 0x40, 0x00, 0x00, 0x0d, 0x20, 0x00, 0x00, 0x01, 0x01, 0xb0, 0x3b,
    0x0c, 0x00, 0x82, 0xe9, 0x00, 0x00, 0x00, 0x34, 0x80, 0x00, 0x00, 0x04,
    0xff, 0xa8, 0x47, 0xbf, 0x80, 0x65, 0x19, 0x3f, 0xff, 0xff, 0xff, 0xff,
    0xfe, 0xaf, 0xfa, 0x84, 0x7b, 0xf8, 0x06, 0x51, 0x93, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xea, 0x4c, 0x41, 0x4d, 0x45, 0x33, 0x2e, 0x31, 0x30, 0x30};
inline constexpr std::size_t kFrameBytes = 192;
inline constexpr unsigned kFrames = 125;  // of 1152 samples each

inline std::vector<std::uint8_t> mp3() {
  std::vector<std::uint8_t> out(kFrames * kFrameBytes, 0);
  for (unsigned i = 0; i < kFrames; ++i)
    for (std::size_t j = 0; j < sizeof kFrame; ++j) out[i * kFrameBytes + j] = kFrame[j];
  return out;
}

/// The demo's 100 ms sample thirty times over: a canonical WAV of the MP3's length.
inline std::vector<std::uint8_t> wav() {
  const auto one = grc::audio::Hub::synthetic_sample_wav();
  std::vector<std::uint8_t> out(one.begin(), one.begin() + 44);
  for (unsigned i = 0; i < 30; ++i) out.insert(out.end(), one.begin() + 44, one.end());
  const auto size_at = [&](std::size_t at, std::size_t value) {
    for (unsigned i = 0; i < 4; ++i) out[at + i] = (value >> (i * 8)) & 255;
  };
  size_at(4, out.size() - 8);
  size_at(40, out.size() - 44);
  return out;
}

/// The members of its `sample` message: the original first, each variant under its file's SHA-256.
inline std::string members(const std::string &mp3_hash, std::size_t mp3_bytes, const std::string &wav_hash,
                           std::size_t wav_bytes) {
  const auto variant = [](const char *codec, const std::string &hash, std::size_t bytes) {
    return std::string("{\"codec\":\"") + codec + "\",\"hash\":\"" + hash + "\",\"bytes\":" + std::to_string(bytes) +
           "}";
  };
  return ",\"variants\":[" + variant("mp3", mp3_hash, mp3_bytes) + "," + variant("wav", wav_hash, wav_bytes) +
         "],\"channels\":2,\"rate\":48000,\"length_ms\":3000,"
         "\"loop\":{\"mode\":\"disabled\",\"begin\":0,\"end\":0},\"store\":true";
}

}  // namespace demo_mp3
#endif
