#include "rs_canvas_texture_derive.h"
#include <array>
#include <cstring>
#include <string_view>

#include "engine_profile.h"

namespace grc::rs {
namespace {
using Range = CanvasTextureImageRange;
bool extent(std::uint64_t a, std::size_t n) { return a && n <= UINT64_MAX - a; }
bool image(CanvasTextureDeriveReader &r, std::uint64_t a, void *p, std::size_t n, Range range) {
  return extent(a, n) && r.image(a, p, n, range);
}
bool word(CanvasTextureDeriveReader &r, std::uint64_t a, std::uint64_t *v) {
  return a % 8 == 0 && image(r, a, v, 8, Range::readonly);
}
bool pattern(CanvasTextureDeriveReader &r, std::uint64_t a, std::string_view hex) {
  std::array<unsigned char, 192> bytes{};
  const auto n = hex.size() / 2;
  if (hex.size() % 2 || n > bytes.size() || !image(r, a, bytes.data(), n, Range::code)) return false;
  const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
  for (std::size_t i = 0; i < n; ++i)
    if (bytes[i] != (digit(hex[2*i]) << 4 | digit(hex[2*i+1]))) return false;
  return true;
}
// The instruction prefixes are the engine profile's. They are complete: the channel prefix
// includes all three stores; sampling prefixes include typed owner lookup, stride, validator
// comparison and the store. Allocation spans exclude only the RIP-relative import-call
// displacement; neither its address nor its target establishes the layout.
CanvasTextureLayout layout_of(std::uint64_t vptr, const CanvasStorageOffsets &at) {
  return {vptr, at.owner, at.stride, at.validator, at.diffuse,
          at.normal, at.specular, at.filter, at.repeat};
}

bool windows_allocation_pattern(CanvasTextureDeriveReader &reader, const CanvasTextureCode &profile,
                                std::uint64_t address, bool rd) {
  const auto head = rd ? profile.win_rd_allocation_head : profile.win_gl_allocation_head;
  const auto tail = rd ? profile.win_rd_allocation_tail : profile.win_gl_allocation_tail;
  // The four bytes between head and tail are the displacement.
  const auto tail_offset = head.size() / 2 + 4;
  std::array<unsigned char, 96> code{};
  if (tail_offset + tail.size() / 2 > code.size() ||
      !image(reader, address, code.data(), tail_offset + tail.size() / 2, Range::code)) return false;
  const auto matches = [&](std::size_t offset, std::string_view hex) {
    const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (std::size_t i = 0; i < hex.size()/2; ++i)
      if (code[offset+i] != (digit(hex[2*i]) << 4 | digit(hex[2*i+1]))) return false;
    return true;
  };
  return matches(0, head) && matches(tail_offset, tail);
}

bool derive_windows(CanvasTextureDeriveReader &reader, const std::string &version,
                    std::uint64_t create_slot, CanvasTextureRecord *out, std::string *why) {
  auto fail = [&](const char *reason) { *why = reason; return false; };
  const EngineProfile *engine = engine_profile_for_version(version);
  if (!engine) return fail("derive-engine-version");
  if (!engine->canvas_texture || !engine->canvas_texture->has_windows()) {
    *why = "derive-canvas-unrecorded-windows-" + std::string(engine->id);
    return false;
  }
  const CanvasTextureCode &profile = *engine->canvas_texture;
  std::uint64_t create = 0;
  if (!word(reader, create_slot, &create)) return fail("derive-create-slot");
  // The create slot loads the storage global and dispatches allocation through its vptr.
  std::array<unsigned char, 20> code{};
  if (!image(reader, create, code.data(), code.size(), Range::code)) return fail("derive-create-code");
  const auto &prologue = profile.win_create_prologue;
  constexpr unsigned char dispatch[] = {0x48,0x8b,0x01,0xff,0x10};
  if (std::memcmp(code.data(), prologue.data(), prologue.size()) ||
      std::memcmp(code.data()+15, dispatch, sizeof(dispatch))) return fail("derive-create-pattern");
  std::int32_t disp = 0;
  std::memcpy(&disp, code.data()+11, 4);
  const auto next = create+15;
  const auto magnitude = disp < 0 ? std::uint64_t(-std::int64_t(disp)) : std::uint64_t(disp);
  if ((disp < 0 && magnitude >= next) || (disp >= 0 && magnitude > UINT64_MAX-next))
    return fail("derive-global-overflow");
  const auto global = disp < 0 ? next-magnitude : next+magnitude;
  std::uint64_t storage = 0, vptr = 0;
  if (global % 8 || !image(reader, global, &storage, 8, Range::writable))
    return fail("derive-global-range");
  if (!storage || storage % 8 || !extent(storage, 8) || !reader.storage_vptr(storage, &vptr))
    return fail("derive-storage-unreadable");
  std::uint64_t top = 1, typeinfo = 0, name = 0;
  if (vptr < 16 || !word(reader, vptr-16, &top) || top ||
      !word(reader, vptr-8, &typeinfo) || typeinfo > UINT64_MAX-8 ||
      !word(reader, typeinfo+8, &name)) return fail("derive-storage-rtti");
  std::array<char, 32> rtti{};
  // Match fixed-length NUL-terminated names, without an unbounded C-string read.
  constexpr char rd_name[] = "N10RendererRD14TextureStorageE";
  constexpr char gl_name[] = "N5GLES314TextureStorageE";
  bool rd = false;
  if (image(reader, name, rtti.data(), sizeof(rd_name), Range::readonly) &&
      !std::memcmp(rtti.data(), rd_name, sizeof(rd_name))) rd = true;
  else if (!image(reader, name, rtti.data(), sizeof(gl_name), Range::readonly) ||
           std::memcmp(rtti.data(), gl_name, sizeof(gl_name))) return fail("derive-storage-type");
  if (vptr > UINT64_MAX-56) return fail("derive-storage-table");
  std::uint64_t allocation = 0, channel = 0, filter = 0, repeat = 0;
  if (!word(reader, vptr, &allocation) || !word(reader, vptr+24, &channel) ||
      !word(reader, vptr+40, &filter) || !word(reader, vptr+48, &repeat)) return fail("derive-storage-table");
  if (!windows_allocation_pattern(reader, profile, allocation, rd))
    return fail("derive-allocation-pattern");
  if (!pattern(reader, channel, rd ? profile.win_rd_channel : profile.win_gl_channel) ||
      !pattern(reader, filter, rd ? profile.win_rd_filter : profile.win_gl_filter) ||
      !pattern(reader, repeat, rd ? profile.win_rd_repeat : profile.win_gl_repeat))
    return fail("derive-layout-pattern");
  CanvasTextureRecord record;
  record.global = global;
  // Only the backend whose code and RTTI passed is allowed. The other vptr stays zero.
  if (rd) record.rd = layout_of(vptr, profile.rd);
  else record.gles3 = layout_of(vptr, profile.gles3);
  *out = record;
  why->clear();
  return true;
}
}  // namespace

bool validate_canvas_texture_record(CanvasTextureDeriveReader &reader,
                                    const CanvasTextureRecord &record, std::string *why) {
  auto fail = [&](const char *reason) { *why = reason; return false; };
  std::uint64_t storage = 0, ignored = 0, vptr = 0;
  if (!word(reader, record.rd.vptr, &ignored) || !word(reader, record.gles3.vptr, &ignored) ||
      record.global % 8 || !image(reader, record.global, &storage, 8, Range::writable))
    return fail("record-outside-image");
  if (!storage || storage % 8 || !extent(storage, 8) || !reader.storage_vptr(storage, &vptr))
    return fail("storage-unreadable");
  if (vptr != record.rd.vptr && vptr != record.gles3.vptr)
    return fail("storage-vptr-mismatch");
  std::uint64_t top = 1, typeinfo = 0, name = 0;
  if (vptr < 16 || !word(reader, vptr - 16, &top) || top ||
      !word(reader, vptr - 8, &typeinfo) || typeinfo > UINT64_MAX - 8 ||
      !word(reader, typeinfo + 8, &name)) return fail("storage-rtti");
  constexpr char rd[] = "N10RendererRD14TextureStorageE";
  constexpr char gl[] = "N5GLES314TextureStorageE";
  std::array<char, sizeof(rd)> text{};
  const bool is_rd = vptr == record.rd.vptr;
  const auto bytes = is_rd ? sizeof(rd) : sizeof(gl);
  if (!image(reader, name, text.data(), bytes, Range::readonly) ||
      std::memcmp(text.data(), is_rd ? rd : gl, bytes)) return fail("storage-rtti");
  why->clear();
  return true;
}

bool derive_canvas_texture_record(CanvasTextureDeriveReader &reader, const std::string &platform,
                                  const std::string &version, std::uint64_t create_slot,
                                  CanvasTextureRecord *out, std::string *why) {
  *out = {};
  auto fail = [&](const char *s) { *why = s; return false; };
  if (platform == "windows-x86_64")
    return derive_windows(reader, version, create_slot, out, why);
  if (platform != "linux-x86_64") return fail("platform-unrecorded");
  const EngineProfile *engine = engine_profile_for_version(version);
  if (!engine) return fail("derive-engine-version");
  if (!engine->canvas_texture || !engine->canvas_texture->has_linux()) {
    *why = "derive-canvas-unrecorded-linux-" + std::string(engine->id);
    return false;
  }
  const CanvasTextureCode &profile = *engine->canvas_texture;
  std::uint64_t create = 0;
  if (!word(reader, create_slot, &create)) return fail("derive-create-slot");
  std::array<unsigned char, 29> code{};
  if (!image(reader, create, code.data(), code.size(), Range::code)) return fail("derive-create-code");
  const auto &prologue = profile.create_prologue;
  constexpr unsigned char dispatch[] = {0x48,0x8b,0x07,0xff,0x10};
  if (std::memcmp(code.data(), prologue.data(), prologue.size()) ||
      std::memcmp(code.data()+24, dispatch, sizeof(dispatch))) return fail("derive-create-pattern");
  std::int32_t disp = 0;
  std::memcpy(&disp, code.data()+20, 4);
  const auto next = create + 24;
  const auto magnitude = disp < 0 ? std::uint64_t(-std::int64_t(disp)) : std::uint64_t(disp);
  if ((disp < 0 && magnitude >= next) || (disp >= 0 && magnitude > UINT64_MAX-next))
    return fail("derive-global-overflow");
  const auto global = disp < 0 ? next-magnitude : next+magnitude;
  std::uint64_t storage = 0, vptr = 0;
  if (global % 8 || !image(reader, global, &storage, 8, Range::writable))
    return fail("derive-global-range");
  if (!storage || storage % 8 || !extent(storage, 8) || !reader.storage_vptr(storage, &vptr))
    return fail("derive-storage-unreadable");
  std::uint64_t top = 1, typeinfo = 0, name = 0;
  if (vptr < 16 || !word(reader, vptr-16, &top) || top ||
      !word(reader, vptr-8, &typeinfo) || typeinfo > UINT64_MAX-8 ||
      !word(reader, typeinfo+8, &name)) return fail("derive-storage-rtti");
  std::array<char, 32> rtti{};
  // Match fixed-length NUL-terminated names, without an unbounded C-string read.
  constexpr char rd_name[] = "N10RendererRD14TextureStorageE";
  constexpr char gl_name[] = "N5GLES314TextureStorageE";
  bool rd = false;
  if (image(reader, name, rtti.data(), sizeof(rd_name), Range::readonly) &&
      !std::memcmp(rtti.data(), rd_name, sizeof(rd_name))) rd = true;
  else if (!image(reader, name, rtti.data(), sizeof(gl_name), Range::readonly) ||
           std::memcmp(rtti.data(), gl_name, sizeof(gl_name))) return fail("derive-storage-type");
  if (vptr > UINT64_MAX-56) return fail("derive-storage-table");
  std::uint64_t channel = 0, filter = 0, repeat = 0;
  if (!word(reader, vptr+24, &channel) || !word(reader, vptr+40, &filter) ||
      !word(reader, vptr+48, &repeat)) return fail("derive-storage-table");
  if (!pattern(reader, channel, rd ? profile.rd_channel : profile.gl_channel) ||
      !pattern(reader, filter, rd ? profile.rd_filter : profile.gl_filter) ||
      !pattern(reader, repeat, rd ? profile.rd_repeat : profile.gl_repeat))
    return fail("derive-layout-pattern");
  CanvasTextureRecord record;
  record.global = global;
  // Only the backend whose code and RTTI passed is allowed. The other vptr stays zero.
  if (rd) record.rd = layout_of(vptr, profile.rd);
  else record.gles3 = layout_of(vptr, profile.gles3);
  *out = record;
  why->clear();
  return true;
}
}  // namespace grc::rs
