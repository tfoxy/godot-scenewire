// The engine profile: which identities have one, and that the capture reads the selected
// profile's facts instead of compiled-in 4.5.1 values.
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "abi.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"

namespace {
int failures = 0;
void check(bool ok, const char *what) {
  if (!ok) {
    ++failures;
    std::fprintf(stderr, "FAIL %s\n", what);
  }
}

// core/templates/cowdata.h: each field at the next multiple of its alignment, the elements at the
// next multiple of max_align_t. 4.7.2 put a capacity between the reference count and the size.
constexpr std::size_t aligned(std::size_t offset, std::size_t alignment) {
  return (offset + alignment - 1) / alignment * alignment;
}

// An allocation of three elements as `profile`'s engine lays it out, read with the capture's readers.
void check_cowdata(const grc::EngineProfile &profile, bool has_capacity, const char *what) {
  constexpr std::size_t word = sizeof(std::uint64_t);
  const std::size_t capacity_at = aligned(word, alignof(std::uint64_t));
  const std::size_t size_at =
      has_capacity ? aligned(capacity_at + word, alignof(std::uint64_t)) : capacity_at;
  const std::size_t data_at = aligned(size_at + word, alignof(std::max_align_t));
  const std::uint64_t refcount = 7, capacity = 64, size = 3;
  // Padding and the bytes around the allocation are not zero, so a wrong offset reads neither.
  alignas(std::max_align_t) unsigned char buffer[160];
  std::memset(buffer, 0xee, sizeof(buffer));
  unsigned char *allocation = buffer + 64;
  std::memcpy(allocation, &refcount, word);
  if (has_capacity) std::memcpy(allocation + capacity_at, &capacity, word);
  std::memcpy(allocation + size_at, &size, word);
  grc::select_engine_profile(profile);
  check(grc::cowdata_size(allocation + data_at) == 3, what);
  check(grc::cowdata_refcount(allocation + data_at) == 7, what);
}
}  // namespace

int main() {
  using namespace grc;
  // Every 4.5.1 identity the capture supports: official, official mono, and MegaDot.
  for (const char *supported :
       {"Godot Engine v4.5.1.stable.official", "Godot Engine v4.5.1.stable.mono.official",
        "MegaDot v4.5.1.m.12.mono.custom_build", "MegaDot v4.5.1.m.14.mono.custom_build"}) {
    check(engine_profile_for_version(supported) == &kGodot451, supported);
  }
  check(engine_profile_for_version("Godot Engine v4.7.2.stable.official") == &kGodot472,
        "official 4.7.2");
  // Both the offline-record and the live-table path choose the profile here. Only the official
  // 4.7.2 build has one, and the absent fork prefix of 4.7.2 must not match everything.
  for (const char *other : {"Godot Engine v4.5.stable.official", "Godot Engine v4.5.10.stable.official",
                            "Godot Engine v4.5.1.stable.custom_build",
                            "Godot Engine v4.5.1.stable.mono.custom_build",
                            "Godot Engine v4.5.1.rc1.official", "Godot Engine v4.5.1.stable.official.extra",
                            "Godot Engine v4.7.2.stable.custom_build",
                            "Godot Engine v4.7.2.stable.official.extra", "Godot Engine v4.7.2.rc1.official",
                            "Godot Engine v4.7.1.stable.official", "Godot Engine v4.6.stable.official",
                            "MegaDot v4.7.2.m.1.mono.custom_build", ""}) {
    check(engine_profile_for_version(other) == nullptr, other);
  }
  check(!kGodot472.accepts_version("anything") && !kGodot472.accepts_version(""),
        "an empty version or prefix matches nothing");
  check(kGodot472.canvas_texture->has_linux() && !kGodot472.canvas_texture->has_windows(),
        "4.7.2 canvas patterns are Linux only");
  check(kGodot451.canvas_texture->has_linux() && kGodot451.canvas_texture->has_windows(),
        "4.5.1 canvas patterns");
  check(!kGodot472.audio_hooks, "no audio hooks on 4.7.2");
  check(std::strcmp(kGodot472.decode_params_id, kGodot451.decode_params_id) != 0,
        "each engine has its own decode params id");

  // rigid3d is refused on every engine it was not tested on, naming both. The 4.5.1 profile's
  // other builds are not restricted, and a 2D capture is refused nowhere.
  for (const char *identity :
       {"Godot Engine v4.5.1.stable.official", "Godot Engine v4.5.1.stable.mono.official",
        "MegaDot v4.5.1.m.12.mono.custom_build"}) {
    check(rigid3d_refusal(*engine_profile_for_version(identity), true).empty(), identity);
  }
  check(kGodot411.canvas_entry_mirroring && !kGodot451.canvas_entry_mirroring &&
            !grc::kGodot472.canvas_entry_mirroring && !grc::kGodot472Fork.canvas_entry_mirroring,
        "only 4.1.1 keeps the mirroring on the canvas's child entry");
  check(rigid3d_refusal(kGodot411, 1).empty(), "rigid3d v1 on 4.1.1");
  check(rigid3d_refusal(kGodot411, 2) == "rigid3d version 2 is not supported on engine 4.1.1",
        "rigid3d v2 on 4.1.1");
  check(canvas2d_refusal(kGodot411, 1) == "canvas2d is not supported on engine 4.1.1" &&
            canvas2d_refusal(kGodot411, 0).empty() && canvas2d_refusal(kGodot451, 3).empty() &&
            canvas2d_refusal(kGodot472, 3).empty(), "canvas2d by engine");
  check(rigid3d_refusal(kGodot472, true) == "rigid3d is not supported on engine 4.7.2",
        "rigid3d on 4.7.2");
  const EngineProfile *fork = engine_profile_for_identity(
      kGodot472Fork.exact_version, kGodot472Fork.build_id, "linux-x86_64");
  check(fork == &kGodot472Fork &&
            rigid3d_refusal(*fork, true) == "rigid3d is not supported on engine 4.7.2-e8990dcbf06a",
        "rigid3d on the fork of 4.7.2");
  for (const EngineProfile *profile : kEngineProfiles) {
    check(rigid3d_refusal(*profile, false).empty(), "2D is refused by no engine profile");
  }
  // Version 2 is refused as version 1 is, from the GRC_RIGID3D value the capture reads.
  check(rigid3d_version("1") == 1 && rigid3d_version("2") == 2 && rigid3d_version("") == 0 &&
            rigid3d_version("3") == 3 && rigid3d_version("4") == 0,
        "GRC_RIGID3D values");
  check(rigid3d_refusal(kGodot451, rigid3d_version("2")).empty(), "rigid3d 2 on 4.5.1");
  check(rigid3d_refusal(kGodot472, rigid3d_version("2")) ==
            "rigid3d is not supported on engine 4.7.2",
        "rigid3d 2 on 4.7.2");
  check(fork && rigid3d_refusal(*fork, rigid3d_version("2")) ==
                    "rigid3d is not supported on engine 4.7.2-e8990dcbf06a",
        "rigid3d 2 on the fork of 4.7.2");
  // Version 2's stream settings. Version 1 and a stream without rigid3d take any of them.
  check(rigid3d_settings_refusal(2, "token", true, false) == nullptr, "rigid3d 2 settings");
  const char *publish = rigid3d_settings_refusal(2, "token", true, true);
  check(publish != nullptr &&
            std::strcmp(publish, "GRC_RIGID3D=2 requires GRC_TEXTURE_PENDING unset or hold") == 0,
        "rigid3d 2 refuses published unfinished textures");
  // Version 3 keeps every rule of version 2, and alone takes a mode for missing resources.
  check(rigid3d_refusal(kGodot451, 3).empty() && !rigid3d_refusal(kGodot411, 3).empty() &&
            !rigid3d_refusal(kGodot451, 4).empty(),
        "rigid3d 3 by engine");
  check(rigid3d_settings_refusal(3, "token", true, false) == nullptr &&
            rigid3d_settings_refusal(3, "none", true, false) != nullptr &&
            rigid3d_settings_refusal(3, "token", false, false) != nullptr &&
            rigid3d_settings_refusal(3, "token", true, true) != nullptr,
        "rigid3d 3 settings");
  for (const int version : {0, 1, 2, 3}) {
    check(grc::rigid3d_missing_refusal(version, "") == nullptr, "no mode is refused by no version");
    for (const char *mode : {"omit", "solid"}) {
      check((grc::rigid3d_missing_refusal(version, mode) == nullptr) == (version == 3), mode);
    }
  }
  check(grc::rigid3d_missing_refusal(3, "black") != nullptr, "an unknown mode is refused");
  for (const int version : {0, 1}) {
    check(rigid3d_settings_refusal(version, "none", false, true) == nullptr,
          "no settings refusal below rigid3d 2");
  }

  // The explicit list is the old range.
  for (std::int64_t format = -1; format < 64; ++format) {
    check(rs::release_tier(format) == (format > 16 && format < 39), "4.5.1 release tier");
  }
  check(rs::image_format_count() == 39, "4.5.1 format count");
  check(std::strcmp(rs::image_format_name(38), "ASTC_8x8_HDR") == 0, "last 4.5.1 format");
  check(rs::image_format_name(39) == nullptr, "past the 4.5.1 formats");

  // The committed records have the profile's table shape.
  for (const char *platform : {"linux", "windows", "macos-arm64", "macos-x86_64"}) {
    std::ifstream file(std::string(GRC_CALIBRATION_DIR) + "/godot-4.5.1-stable-" + platform +
                       "-release.json");
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    check(text.find("\"object_prefix\": " + std::to_string(kGodot451.object_prefix) + ",") !=
              std::string::npos, "record object_prefix");
    check(text.find("\"slot_count\": " + std::to_string(kGodot451.slot_count) + ",") !=
              std::string::npos, "record slot_count");
  }
  {
    std::ifstream file(std::string(GRC_CALIBRATION_DIR) + "/godot-4.7.2-stable-linux-release.json");
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    check(text.find("\"object_prefix\": " + std::to_string(kGodot472.object_prefix) + ",") !=
              std::string::npos, "4.7.2 record object_prefix");
    check(text.find("\"slot_count\": " + std::to_string(kGodot472.slot_count) + ",") !=
              std::string::npos, "4.7.2 record slot_count");
    check(text.find("\"version_string\": \"" + std::string(kGodot472.exact_version) + "\"") !=
              std::string::npos, "4.7.2 record version");
  }

  select_engine_profile(kGodot411);
  const std::uint32_t narrow[] = {0xeeeeeeee, 7, 3, 0xeeeeeeee};
  check(cowdata_size(narrow + 3) == 3, "4.1.1 size excludes element bytes");
  check(cowdata_refcount(narrow + 3) == 7, "4.1.1 refcount excludes size");
  check_cowdata(kGodot451, false, "the 4.5.1 CowData header");
  check_cowdata(kGodot472, true, "the 4.7.2 CowData header");

  // Another profile's facts are the ones read once it is selected.
  static constexpr std::int64_t compressed[] = {2};
  static constexpr const char *names[] = {"A", "B", "C"};
  static EngineProfile other = kGodot451;
  other.cowdata = {.refcount = 0, .size = 16, .data = 32};
  other.image_formats = names;
  other.image_format_count = 3;
  other.compressed_formats = compressed;
  other.compressed_format_count = 1;
  select_engine_profile(other);
  alignas(16) std::uint64_t cow[6] = {7, 100, 3, 0, 0, 0};  // refcount, capacity, size, pad, data
  check(cowdata_size(cow + 4) == 3, "size at the selected offset");
  check(cowdata_refcount(cow + 4) == 7, "refcount at the selected offset");
  check(rs::release_tier(2) && !rs::release_tier(17), "selected compressed list");
  check(rs::image_format_from_name("C") == 2 && rs::image_format_name(3) == nullptr,
        "selected format list");

  std::printf("%s\n", failures == 0 ? "rs_engine_profile: ok" : "rs_engine_profile: failed");
  return failures == 0 ? 0 : 1;
}
