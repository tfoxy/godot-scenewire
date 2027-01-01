// Every capture fact that depends on the engine build, in one place.
//
// An engine is chosen by its identity before anything in it is read through a layout or
// called through a slot. An identity without a profile is refused. Header-only, so that
// each test target sees the same data without listing another source file.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "engine_411_slots.h"
#include "engine_472_slots.h"
#include "engine_fork_slots.h"

namespace grc {

// Offsets from the start of a CowData allocation. The element pointer is `data` past it.
struct CowDataLayout {
  std::ptrdiff_t refcount;
  std::ptrdiff_t size;
  std::ptrdiff_t data;
  std::size_t width = 8;
};

// Field offsets inside a renderer's CanvasTexture storage.
struct CanvasStorageOffsets {
  std::uint64_t owner, stride, validator, diffuse, normal, specular, filter, repeat;
};

// Instruction prefixes that prove the CanvasTexture storage layout of a release template,
// and the offsets they prove. No addresses. rs_canvas_texture_derive.cpp says what each
// prefix covers; a compiler or layout change refuses the profile.
struct CanvasTextureCode {
  // Linux/GCC.
  std::array<unsigned char, 20> create_prologue;
  std::string_view rd_channel, rd_filter, rd_repeat, gl_channel, gl_filter, gl_repeat;
  // Windows/MinGW.
  std::array<unsigned char, 11> win_create_prologue{};
  std::string_view win_rd_channel{}, win_rd_filter{}, win_rd_repeat{};
  std::string_view win_gl_channel{}, win_gl_filter{}, win_gl_repeat{};
  std::string_view win_rd_allocation_head{}, win_rd_allocation_tail{};
  std::string_view win_gl_allocation_head{}, win_gl_allocation_tail{};
  CanvasStorageOffsets rd, gles3;

  // Whether the platform's patterns were recorded. An engine without them has its
  // CanvasTexture storage refused there: an empty pattern is never a match.
  constexpr bool has_linux() const {
    return !rd_channel.empty() && !rd_filter.empty() && !rd_repeat.empty() &&
           !gl_channel.empty() && !gl_filter.empty() && !gl_repeat.empty();
  }
  constexpr bool has_windows() const {
    return !win_rd_channel.empty() && !win_rd_filter.empty() && !win_rd_repeat.empty() &&
           !win_gl_channel.empty() && !win_gl_filter.empty() && !win_gl_repeat.empty() &&
           !win_rd_allocation_head.empty() && !win_rd_allocation_tail.empty() &&
           !win_gl_allocation_head.empty() && !win_gl_allocation_tail.empty();
  }
};

struct EngineProfile {
  std::string_view id;
  // Version checks. A runtime version string is accepted when it is `exact_version` or
  // `mono_version`, or contains `fork_version_prefix`. An empty one matches nothing: an
  // engine without either accepts only its exact version.
  std::string_view mono_version;
  std::string_view fork_version_prefix;
  std::string_view exact_version;
  // The audio driver hooks exist only for engines whose audio ABI was reproduced.
  bool audio_hooks;
  std::string_view audio_abi_version;

  CowDataLayout cowdata;
  // The official RenderingServer table: the slots inherited from Object ahead of the
  // class's own virtuals, and the total.
  std::int64_t object_prefix;
  std::int64_t slot_count;
  // Hooked signatures that differ between engines.
  bool viewport_size_has_view_count;
  bool particle_process_time_has_residual;
  // The rect, circle and multiline calls lack antialiased, and allocation lacks indirect.
  bool short_canvas_and_multimesh_calls = false;
  bool compact_surface = false;

  // Image::Format, in enum order without the FORMAT_ prefix, and the compressed ones.
  const char *const *image_formats;
  std::int64_t image_format_count;
  const std::int64_t *compressed_formats;
  std::size_t compressed_format_count;
  // The texture cache's params id for this engine's own decompression.
  const char *decode_params_id;

  const CanvasTextureCode *canvas_texture;

  // The one platform the profile was examined on, as the process fingerprint names it.
  // Empty: any platform the capture runs on.
  std::string_view platform = {};
  // A build whose version string does not identify it is chosen by its GNU build ID too.
  // Empty: the engine is chosen by version alone.
  std::string_view build_id = {};
  // The slot of every call: a calibration that names another slot, or a call not listed, is
  // refused before anything is probed. Empty: the calibration's slots stand.
  const EngineSlot *slots = nullptr;
  std::size_t slot_total = 0;
  // For a build verified call by call: a calibration may not omit one of them either.
  bool every_slot_required = false;
  // Earlier records predate the optional canvas2d hooks.
  bool allow_pre_canvas2d_record = true;
  std::span<const std::string_view> absent_slots = {};
  // Why the live CanvasTexture storage lookup is refused. Empty: it is allowed.
  std::string_view canvas_storage_refusal = {};
  // Only admit stream features tested on this engine.
  int max_rigid3d_version = 0;
  bool canvas2d = true;
  // Scene queries and signal connections from before the newer viewport and resource APIs.
  bool legacy_scene_api = false;
  bool gdscript_warning_ignore_start = true;
  // canvas_item_set_mirroring draws the whole subtree again, moved in canvas space, and is kept on
  // the canvas's child entry (renderer_canvas_cull.h:128-134), so a reparent ends it. The copies
  // cannot be said by lists per item: the mirrored items are published once.
  bool canvas_entry_mirroring = false;
  // No frame callback after each iteration: process_frame, the draw and `sync` stand in for it.
  bool sync_hook = false;

  constexpr bool accepts_version(std::string_view version) const {
    return version == exact_version ||
           (!mono_version.empty() && version == mono_version) ||
           (!fork_version_prefix.empty() &&
            version.find(fork_version_prefix) != std::string_view::npos);
  }
  constexpr bool runs_on(std::string_view running) const {
    return platform.empty() || running == platform;
  }
  constexpr bool is_compressed(std::int64_t format) const {
    for (std::size_t i = 0; i < compressed_format_count; ++i) {
      if (compressed_formats[i] == format) return true;
    }
    return false;
  }
};

// GRC_RIGID3D as a rigid3d version, 1 to 3. 0 is off: unset, or a value that names none.
inline int rigid3d_version(std::string_view setting) {
  return setting == "1" ? 1 : setting == "2" ? 2 : setting == "3" ? 3 : 0;
}

// Why a capture that asks for rigid3d `version` (0: none) is refused on `profile`. Empty: it is
// not.
inline std::string rigid3d_refusal(const EngineProfile &profile, int version) {
  if (version <= profile.max_rigid3d_version) return {};
  if (profile.max_rigid3d_version != 0) {
    return "rigid3d version " + std::to_string(version) + " is not supported on engine " +
           std::string(profile.id);
  }
  return "rigid3d is not supported on engine " + std::string(profile.id);
}

inline std::string canvas2d_refusal(const EngineProfile &profile, int version) {
  if (version == 0 || profile.canvas2d) return {};
  return "canvas2d is not supported on engine " + std::string(profile.id);
}

// Whether rigid3d `version` has version 2's world: the block names its meshes and textures, which
// are served over HTTP. Version 3 differs in its hello and session alone.
constexpr bool rigid3d_named_world(int version) { return version >= 2; }

// Why GRC_RIGID3D_MISSING is refused beside rigid3d `version`; nullptr when it is not. It is what a
// version 3 receiver shows while a resource is missing. Unset is `omit`.
inline const char *rigid3d_missing_refusal(int version, std::string_view setting) {
  if (setting.empty()) return nullptr;
  if (version != 3) return "GRC_RIGID3D_MISSING requires GRC_RIGID3D=3";
  if (setting != "omit" && setting != "solid") {
    return "invalid GRC_RIGID3D_MISSING (expected omit or solid)";
  }
  return nullptr;
}

// Why the stream settings refuse rigid3d `version`; nullptr when they do not. Versions 2 and 3 name
// their bodies and serve them over HTTP to the token's holder, so token auth and out-of-line
// payloads are part of them. Their receivers read whole textures alone, so no texture may be
// published unfinished (GRC_TEXTURE_PENDING=publish).
inline const char *rigid3d_settings_refusal(int version, std::string_view live_auth,
                                            bool inline_off, bool publish_pending) {
  if (!rigid3d_named_world(version)) return nullptr;
  const bool v2 = version == 2;
  if (live_auth != "token") {
    return v2 ? "GRC_RIGID3D=2 requires GRC_LIVE_AUTH=token"
              : "GRC_RIGID3D=3 requires GRC_LIVE_AUTH=token";
  }
  if (!inline_off) {
    return v2 ? "GRC_RIGID3D=2 requires GRC_RESOURCE_INLINE_MAX_BYTES unset or 0"
              : "GRC_RIGID3D=3 requires GRC_RESOURCE_INLINE_MAX_BYTES unset or 0";
  }
  if (publish_pending) {
    return v2 ? "GRC_RIGID3D=2 requires GRC_TEXTURE_PENDING unset or hold"
              : "GRC_RIGID3D=3 requires GRC_TEXTURE_PENDING unset or hold";
  }
  return nullptr;
}

// --- Godot 4.5.1 (official, and the MegaDot fork of it) ---------------------------------

// core/io/image.h:75-114.
inline constexpr const char *kGodot451ImageFormats[] = {
    "L8",        "LA8",           "R8",          "RG8",           "RGB8",          "RGBA8",
    "RGBA4444",  "RGB565",        "RF",          "RGF",           "RGBF",          "RGBAF",
    "RH",        "RGH",           "RGBH",        "RGBAH",         "RGBE9995",      "DXT1",
    "DXT3",      "DXT5",          "RGTC_R",      "RGTC_RG",       "BPTC_RGBA",     "BPTC_RGBF",
    "BPTC_RGBFU", "ETC",          "ETC2_R11",    "ETC2_R11S",     "ETC2_RG11",     "ETC2_RG11S",
    "ETC2_RGB8", "ETC2_RGBA8",    "ETC2_RGB8A1", "ETC2_RA_AS_RG", "DXT5_RA_AS_RG", "ASTC_4x4",
    "ASTC_4x4_HDR", "ASTC_8x8",   "ASTC_8x8_HDR",
};

// Image::is_format_compressed: DXT1 (17) through ASTC_8x8_HDR (38).
inline constexpr std::int64_t kGodot451CompressedFormats[] = {
    17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38,
};

inline constexpr CanvasTextureCode kGodot451CanvasTextureCode{
    .create_prologue = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x55, 0x53,
                        0x48, 0x89, 0xfb, 0x48, 0x83, 0xec, 0x18, 0x48, 0x8b, 0x3d},
    .rd_channel =
        "4883ec084885f60f84b10000004189d089f08b97cc00000039d60f839e00000031d248c1ee20f7b7c8000000488bbfb8"
        "00000089d2488d14d248c1e204480314c74889d08b928800000039f275624183f80174544183f80274364585c0750348"
        "8908488b5068660fefc00f1140380f1140480f1140584885d27425488b707031ff4883c408ffe2660f1f840000000000"
        "48894810ebcc662e0f1f8400000000004883c408c30f1f0048894808ebb4",
    .rd_filter =
        "4883ec084889f14885f6745289d689c88b97cc00000039d1734431d248c1e920f7b7c8000000488bbfb800000089d248"
        "8d14d248c1e204480314c74889d08b928800000039ca750889702c4883c408c3",
    .rd_repeat =
        "4883ec084889f14885f6745289d689c88b97cc00000039d1734431d248c1e920f7b7c8000000488bbfb800000089d248"
        "8d14d248c1e204480314c74889d08b928800000039ca75088970304883c408c3",
    .gl_channel =
        "4883ec084885f6747b4189d089f08b979c00000039d6736c31d248c1ee20f7b798000000488bbf8800000089d248c1e2"
        "06480314c78b423839f0753c4183f80174264183f80274104585c0750348890a4883c408c30f1f0048894a104883c408"
        "c30f1f800000000048894a084883c408c3",
    .gl_filter =
        "4883ec084885f6744b89d189f08b979c00000039d6733d31d248c1ee20f7b798000000488bbf8800000089d248c1e206"
        "480314c78b423839f0750d894a2c4883c408c3",
    .gl_repeat =
        "4883ec084885f6744b89d189f08b979c00000039d6733d31d248c1ee20f7b798000000488bbf8800000089d248c1e206"
        "480314c78b423839f0750d894a304883c408c3",
    .win_create_prologue = {0x56, 0x48, 0x83, 0xec, 0x30, 0x48, 0x89, 0xce, 0x48, 0x8b, 0x0d},
    .win_rd_channel =
        "4883ec384885d20f84c50000008b81cc00000039d00f86b700000089d04989d231d2f7b1c800000049c1ea20488b89b8"
        "000000488b04c1488d0cd248c1e1048b9408880000004439d275494801c84889c14585c074164183f802740c4183f801"
        "750d488d4808eb04488d48104c8909",
    .win_rd_filter =
        "4883ec384885d20f84840000008b81cc00000039d0767a89d04989d131d2f7b1c800000049c1e920488b89b800000048"
        "8b04c1488d0cd248c1e1048b9408880000004439ca750c4801c84489402c4883c438c3",
    .win_rd_repeat =
        "4883ec384885d20f84840000008b81cc00000039d0767a89d04989d131d2f7b1c800000049c1e920488b89b800000048"
        "8b04c1488d0cd248c1e1048b9408880000004439ca750c4801c8448940304883c438c3",
    .win_gl_channel =
        "4883ec384885d20f84a30000008b819c00000039d00f869500000089d04989d231d2f7b19800000049c1ea20488b8988"
        "000000488b04c148c1e2068b4c10384439d1752e4801d04183f802741c4183f801740d4585c075034c89084883c438c3"
        "4c8948084883c438c34c8948104883c438c3",
    .win_gl_filter =
        "4883ec384885d2747d8b819c00000039d0767389d04989d131d2f7b19800000049c1e920488b8988000000488b04c148"
        "c1e2068b4c10384439c9750c4801d04489402c4883c438c3",
    .win_gl_repeat =
        "4883ec384885d2747d8b819c00000039d0767389d04989d131d2f7b19800000049c1e920488b8988000000488b04c148"
        "c1e2068b4c10384439c9750c4801d0448940304883c438c3",
    .win_rd_allocation_head = "4156565755534883ec604889ce488db9e00000004889f9ff15",
    .win_rd_allocation_tail =
        "8b86d00000003b86cc0000000f858800000085c00f848c00000031d2f7b6c800000089c33b9ed4000000",
    .win_gl_allocation_head = "4156565755534883ec604889ce488db9b00000004889f9ff15",
    .win_gl_allocation_tail =
        "8b86a00000003b869c0000000f858400000085c00f848700000031d2f7b69800000089c33b9ea4000000",
    .rd = {176, 144, 136, 0, 8, 16, 44, 48},
    .gles3 = {128, 64, 56, 0, 8, 16, 44, 48},
};

inline constexpr EngineProfile kGodot451{
    .id = "4.5.1",
    // No other official or custom build of 4.5.1 was examined.
    .mono_version = "Godot Engine v4.5.1.stable.mono.official",
    .fork_version_prefix = "MegaDot v4.5.1.",
    .exact_version = "Godot Engine v4.5.1.stable.official",
    .audio_hooks = true,
    .audio_abi_version = "4.5.1.stable.official",
    // core/templates/cowdata.h: reference count, element count, elements.
    .cowdata = {.refcount = 0, .size = 8, .data = 16},
    .object_prefix = 23,
    .slot_count = 588,
    .viewport_size_has_view_count = false,
    .particle_process_time_has_residual = false,
    .image_formats = kGodot451ImageFormats,
    .image_format_count = std::size(kGodot451ImageFormats),
    .compressed_formats = kGodot451CompressedFormats,
    .compressed_format_count = std::size(kGodot451CompressedFormats),
    .decode_params_id = "engine-decompress/4.5.1",
    .canvas_texture = &kGodot451CanvasTextureCode,
    .max_rigid3d_version = 3,
};

// --- Godot 4.1.1, official Linux template only -------------------------------------------

inline constexpr EngineProfile kGodot411{
    .id = "4.1.1",
    .mono_version = {},
    .fork_version_prefix = {},
    .exact_version = "Godot Engine v4.1.1.stable.official",
    .audio_hooks = false,
    .audio_abi_version = {},
    .cowdata = {.refcount = 0, .size = 4, .data = 8, .width = 4},
    .object_prefix = 21,
    .slot_count = 510,
    .viewport_size_has_view_count = false,
    .particle_process_time_has_residual = false,
    .short_canvas_and_multimesh_calls = true,
    .compact_surface = true,
    .image_formats = kGodot451ImageFormats,
    .image_format_count = std::size(kGodot451ImageFormats),
    .compressed_formats = kGodot451CompressedFormats,
    .compressed_format_count = std::size(kGodot451CompressedFormats),
    .decode_params_id = "engine-decompress/4.1.1",
    .canvas_texture = nullptr,
    .platform = "linux-x86_64",
    .slots = kGodot411Slots,
    .slot_total = std::size(kGodot411Slots),
    .every_slot_required = true,
    .allow_pre_canvas2d_record = false,
    .absent_slots = kGodot411AbsentSlots,
    .canvas_storage_refusal = "engine-not-examined",
    .max_rigid3d_version = 1,
    .canvas2d = false,
    .legacy_scene_api = true,
    .gdscript_warning_ignore_start = false,
    .canvas_entry_mirroring = true,
    .sync_hook = true,
};

// --- Godot 4.7.2, official build only ----------------------------------------------------

// core/io/image.h:74-123: the 4.5.1 formats, then eight 16-bit ones.
inline constexpr const char *kGodot472ImageFormats[] = {
    "L8",        "LA8",           "R8",          "RG8",           "RGB8",          "RGBA8",
    "RGBA4444",  "RGB565",        "RF",          "RGF",           "RGBF",          "RGBAF",
    "RH",        "RGH",           "RGBH",        "RGBAH",         "RGBE9995",      "DXT1",
    "DXT3",      "DXT5",          "RGTC_R",      "RGTC_RG",       "BPTC_RGBA",     "BPTC_RGBF",
    "BPTC_RGBFU", "ETC",          "ETC2_R11",    "ETC2_R11S",     "ETC2_RG11",     "ETC2_RG11S",
    "ETC2_RGB8", "ETC2_RGBA8",    "ETC2_RGB8A1", "ETC2_RA_AS_RG", "DXT5_RA_AS_RG", "ASTC_4x4",
    "ASTC_4x4_HDR", "ASTC_8x8",   "ASTC_8x8_HDR", "R16",          "RG16",          "RGB16",
    "RGBA16",    "R16I",          "RG16I",       "RGB16I",        "RGBA16I",
};

// Recorded from the official 4.7.2 Linux release template; check-calibration-4.7.2.sh
// compares them with it. Only the owner displacements differ from 4.5.1. Windows was
// not examined, so its patterns are left empty.
inline constexpr CanvasTextureCode kGodot472CanvasTextureCode{
    .create_prologue = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x55, 0x53,
                        0x48, 0x89, 0xfb, 0x48, 0x83, 0xec, 0x18, 0x48, 0x8b, 0x3d},
    .rd_channel =
        "4883ec084885f60f84b10000004189d089f08b97f400000039d60f839e00000031d248c1ee20f7b7f0000000488bbfe0"
        "00000089d2488d14d248c1e204480314c74889d08b928800000039f275624183f80174544183f80274364585c0750348"
        "8908488b5068660fefc00f1140380f1140480f1140584885d27425488b707031ff4883c408ffe2660f1f840000000000"
        "48894810ebcc662e0f1f8400000000004883c408c30f1f0048894808ebb4",
    .rd_filter =
        "4883ec084889f14885f6745289d689c88b97f400000039d1734431d248c1e920f7b7f0000000488bbfe000000089d248"
        "8d14d248c1e204480314c74889d08b928800000039ca750889702c4883c408c3",
    .rd_repeat =
        "4883ec084889f14885f6745289d689c88b97f400000039d1734431d248c1e920f7b7f0000000488bbfe000000089d248"
        "8d14d248c1e204480314c74889d08b928800000039ca75088970304883c408c3",
    .gl_channel =
        "4883ec084885f6747b4189d089f08b97bc00000039d6736c31d248c1ee20f7b7b8000000488bbfa800000089d248c1e2"
        "06480314c78b423839f0753c4183f80174264183f80274104585c0750348890a4883c408c30f1f0048894a104883c408"
        "c30f1f800000000048894a084883c408c3",
    .gl_filter =
        "4883ec084885f6744b89d189f08b97bc00000039d6733d31d248c1ee20f7b7b8000000488bbfa800000089d248c1e206"
        "480314c78b423839f0750d894a2c4883c408c3",
    .gl_repeat =
        "4883ec084885f6744b89d189f08b97bc00000039d6733d31d248c1ee20f7b7b8000000488bbfa800000089d248c1e206"
        "480314c78b423839f0750d894a304883c408c3",
    .rd = {216, 144, 136, 0, 8, 16, 44, 48},
    .gles3 = {160, 64, 56, 0, 8, 16, 44, 48},
};

inline constexpr EngineProfile kGodot472{
    .id = "4.7.2",
    // The official build alone: "4.7.2.stable.custom_build" is another engine.
    .mono_version = {},
    .fork_version_prefix = {},
    .exact_version = "Godot Engine v4.7.2.stable.official",
    // The audio driver ABI was not reproduced on 4.7.2.
    .audio_hooks = false,
    .audio_abi_version = {},
    // core/templates/cowdata.h: reference count, capacity, element count, elements.
    .cowdata = {.refcount = 0, .size = 16, .data = 32},
    .object_prefix = 22,
    .slot_count = 603,
    .viewport_size_has_view_count = true,
    .particle_process_time_has_residual = true,
    .image_formats = kGodot472ImageFormats,
    .image_format_count = std::size(kGodot472ImageFormats),
    // The same formats as 4.5.1: the new ones are uncompressed.
    .compressed_formats = kGodot451CompressedFormats,
    .compressed_format_count = std::size(kGodot451CompressedFormats),
    .decode_params_id = "engine-decompress/4.7.2",
    .canvas_texture = &kGodot472CanvasTextureCode,
    // Neither the Windows nor the macOS builds were examined.
    .platform = "linux-x86_64",
    .slots = kGodot472Slots,
    .slot_total = std::size(kGodot472Slots),
};

// --- A fork of Godot 4.7.2, one build ------------------------------------------------------

// Its version string is what any custom build of 4.7.2 reports, so the build ID chooses it.
// It shares 4.7.2's layouts, signatures and formats, and adds four RenderingServer calls.
// verify-fork-calibration.sh shows each of these from the engine file, and names what it
// cannot show; those features are refused here.
constexpr EngineProfile fork_of_472() {
  EngineProfile fork = kGodot472;
  fork.id = "4.7.2-e8990dcbf06a";
  fork.exact_version = "Godot Engine v4.7.2.stable.custom_build";
  fork.build_id = "e8990dcbf06af83ac5afcfef1d5a0bc494eed6c1";
  fork.slot_count = 607;
  fork.slots = kForkSlots;
  fork.slot_total = std::size(kForkSlots);
  fork.every_slot_required = true;
  // Its canvas_texture_create wrapper is not the one the lookup reads.
  fork.canvas_storage_refusal = "canvas-create-unproven";
  return fork;
}
inline constexpr EngineProfile kGodot472Fork = fork_of_472();

inline constexpr const EngineProfile *kEngineProfiles[] = {&kGodot451, &kGodot472,
                                                           &kGodot472Fork, &kGodot411};

// The largest Image::FORMAT_MAX of any profile, for arrays indexed by format.
constexpr std::int64_t max_image_format_count() {
  std::int64_t max = 0;
  for (const EngineProfile *profile : kEngineProfiles) {
    if (profile->image_format_count > max) max = profile->image_format_count;
  }
  return max;
}
inline constexpr std::int64_t kMaxImageFormatCount = max_image_format_count();

// The profile of the engines chosen by version string alone, or nullptr. It says nothing
// about the platform: to admit a running engine use engine_profile_for_identity.
constexpr const EngineProfile *engine_profile_for_version(std::string_view version) {
  for (const EngineProfile *profile : kEngineProfiles) {
    if (profile->build_id.empty() && profile->accepts_version(version)) return profile;
  }
  return nullptr;
}

// The profile of the running engine, from its version string, the build ID of its own
// image and its platform, or nullptr: the engine is unsupported. A build ID a profile names
// belongs to that build alone, so it is refused under any other version string.
constexpr const EngineProfile *engine_profile_for_identity(std::string_view version,
                                                           std::string_view build_id,
                                                           std::string_view platform) {
  const EngineProfile *engine = engine_profile_for_version(version);
  for (const EngineProfile *profile : kEngineProfiles) {
    if (!profile->build_id.empty() && profile->build_id == build_id) {
      engine = version == profile->exact_version ? profile : nullptr;
    }
  }
  return engine != nullptr && engine->runs_on(platform) ? engine : nullptr;
}

// The running engine's profile. The arm path selects it before any hook is installed; it
// does not change afterwards.
inline const EngineProfile *g_engine_profile = &kGodot451;
inline const EngineProfile &engine_profile() { return *g_engine_profile; }
inline void select_engine_profile(const EngineProfile &profile) { g_engine_profile = &profile; }

}  // namespace grc
