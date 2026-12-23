// Capture policy parsing, texture delivery and decode for protocol 24.

#include <cstdio>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "rs_canvas_texture_shim.h"
#include "rs_gate8_policy.h"
#include "rs_texture_delivery.h"
#include "rs_texture_decode.h"

namespace {

using grc::rs::Gate8Policy;

int g_failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", what);
    ++g_failures;
  }
}

bool parse(const char *version, const char *adopt, const char *decode, const char *formats,
           Gate8Policy *out, std::string *error) {
  return grc::rs::parse_gate8_policy(version, adopt, decode, formats, out, error);
}

void test_stream_policy() {
  Gate8Policy p;
  std::string error;
  for (const char *version : {static_cast<const char *>(nullptr), "", "24"}) {
    check(parse(version, nullptr, nullptr, nullptr, &p, &error) &&
              p.decode_engine && !p.adopt && !p.float_formats,
          "unset, empty and 24 use the same protocol 24 capture policy");
    const bool defaults_on = grc::rs::headless_defaults_apply("headless");
    check(grc::rs::resolve_headless_default(nullptr, defaults_on, "synthesize", "") == "synthesize" &&
              grc::rs::resolve_headless_default(nullptr, defaults_on, "1", "") == "1",
          "unset, empty and 24 enable the headless shims and pre-draw pump by default");
  }
  check(parse("24", "off", "off", "L8,RGBA8", &p, &error) &&
            !p.adopt && !p.float_formats && !p.decode_engine,
        "explicit off values leave policy disabled on the protocol 24 file sink");
  check(parse("24", "arm", nullptr, nullptr, &p, &error) && p.adopt,
        "GRC_ADOPT=arm enables the policy");
  check(parse("24", nullptr, "engine", nullptr, &p, &error) && p.decode_engine,
        "GRC_TEXTURE_DECODE=engine enables the policy");
  check(parse("24", nullptr, nullptr, "RGBA8,RGBAF", &p, &error) && p.float_formats,
        "a float format in GRC_RESOURCE_FORMATS enables the policy");
  check(!grc::rs::formats_name_float("RGBA8,RGBE9995,DXT1"), "non-float names are no policy");
  for (const char *name : {"RF", "RGF", "RGBF", "RGBAF", "RH", "RGH", "RGBH", "RGBAH"}) {
    check(grc::rs::formats_name_float(name), "each of the eight float formats is recognized");
  }
}

void test_decode_default() {
  Gate8Policy p;
  std::string error;
  for (const char *unset : {static_cast<const char *>(nullptr), ""}) {
    check(parse("24", nullptr, unset, nullptr, &p, &error) && p.decode_engine,
          "unset and empty decode use the engine default");
  }
  check(parse("24", "arm", "off", nullptr, &p, &error) && !p.decode_engine && p.adopt,
        "an explicit off overrides the engine default even with adoption on");
  check(parse("24", nullptr, "engine", nullptr, &p, &error) && p.decode_engine,
        "an explicit engine decode enables the policy");
}

void test_protocol_offer() {
  check(grc::rs::gate8_live_subprotocols() == std::vector<std::string>{"render-stream.24"},
        "protocol 24 is the only live view offer");
}

void test_invalid() {
  Gate8Policy p;
  std::string error;
  for (const char *version : {"23", "6", "abc", "024", " 24", "x", "25"}) {
    const std::string expected = std::string("invalid GRC_STREAM_VERSION=") + version +
        " (render-stream/24 is the only version; leave it unset or set 24)";
    check(!parse(version, nullptr, nullptr, nullptr, &p, &error) && error == expected,
          expected.c_str());
  }
  check(!parse("24", "on", nullptr, nullptr, &p, &error) &&
            error.find("GRC_ADOPT=on") != std::string::npos,
        "GRC_ADOPT=on is invalid");
  check(!parse("24", nullptr, "gpu", nullptr, &p, &error) &&
            error.find("GRC_TEXTURE_DECODE=gpu") != std::string::npos,
        "GRC_TEXTURE_DECODE=gpu is invalid");
  check(!p.adopt && !p.decode_engine && !p.float_formats,
        "a failed parse leaves the default policy");
}

void test_viewports_and_hints() {
  std::string error;
  // GRC_VIEWPORTS / GRC_VIEWPORT_SABOTAGE.
  using grc::rs::ViewportSabotage;
  using grc::rs::ViewportsPolicy;
  ViewportsPolicy v;
  check(grc::rs::parse_viewports_policy(nullptr, nullptr, &v, &error) && v.on &&
            v.sabotage == ViewportSabotage::None,
        "viewports: unset is on, no sabotage");
  check(grc::rs::parse_viewports_policy("", "", &v, &error) && v.on, "viewports: empty is on");
  check(grc::rs::parse_viewports_policy("on", nullptr, &v, &error) && v.on, "viewports: on");
  check(grc::rs::parse_viewports_policy("off", nullptr, &v, &error) && !v.on, "viewports: off");
  error.clear();
  check(!grc::rs::parse_viewports_policy("yes", nullptr, &v, &error) && v.on &&
            error == "invalid GRC_VIEWPORTS=yes (expected on or off)",
        "viewports: any other value refuses");
  const struct {
    const char *text;
    ViewportSabotage kind;
  } kinds[] = {{"no-adjacency", ViewportSabotage::NoAdjacency},
               {"no-node-route", ViewportSabotage::NoNodeRoute},
               {"wrong-order", ViewportSabotage::WrongOrder}};
  for (const auto &k : kinds) {
    check(grc::rs::parse_viewports_policy(nullptr, k.text, &v, &error) && v.sabotage == k.kind &&
              std::string(grc::rs::viewport_sabotage_name(v.sabotage)) == k.text,
          "viewport sabotage kinds");
  }
  error.clear();
  check(!grc::rs::parse_viewports_policy("off", "bogus", &v, &error) && v.on &&
            v.sabotage == ViewportSabotage::None &&
            error == "invalid GRC_VIEWPORT_SABOTAGE=bogus (expected no-adjacency, no-node-route or wrong-order)",
        "viewport sabotage: an unknown kind refuses and leaves the default");

  using grc::rs::ResourceHintMode;
  using grc::rs::parse_resource_hint_paths;
  using grc::rs::parse_resource_hints;
  ResourceHintMode hints = ResourceHintMode::Off;
  check(parse_resource_hints(nullptr, &hints, &error) && hints == ResourceHintMode::On,
        "hints: unset is on");
  check(parse_resource_hints("", &hints, &error) && hints == ResourceHintMode::On,
        "hints: empty is on");
  check(parse_resource_hints("off", &hints, &error) && hints == ResourceHintMode::Off,
        "hints: off");
  check(parse_resource_hints("on", &hints, &error) && hints == ResourceHintMode::On,
        "hints: on");
  check(parse_resource_hints("integrator", &hints, &error) &&
            hints == ResourceHintMode::Integrator,
        "hints: integrator");
  error.clear();
  check(!parse_resource_hints("0", &hints, &error) && hints == ResourceHintMode::On &&
            error == "invalid GRC_RESOURCE_HINTS=0 (expected on, off or integrator)",
        "hints: any other value refuses");

  const auto unset = parse_resource_hint_paths(nullptr);
  check(unset.index.empty() && unset.dropped == 0, "hint paths: unset");
  const auto empty = parse_resource_hint_paths("");
  check(empty.index.empty() && empty.dropped == 1, "hint paths: empty");
  const auto invalid = parse_resource_hint_paths(" ,user://a.png,https://a.png,");
  check(invalid.index.empty() && invalid.dropped == 4, "hint paths: all entries dropped");
  const auto paths = parse_resource_hint_paths(
      " res://b.png\t,\nres://a page.png ,res://b.png,\r, relative.png, res://c.png,");
  check(paths.dropped == 3, "hint paths: count all malformed entries");
  check(paths.index == decltype(paths.index){{"res://b.png", 0}, {"res://a page.png", 1},
                                            {"res://c.png", 2}},
        "hint paths: trim whitespace and index first occurrences in list order");
}

void test_mesh_dynamic_policy() {
  std::string error;
  using grc::rs2::MeshDynamicMode;
  using grc::rs2::MeshDynamicPolicy;
  MeshDynamicPolicy m;
  check(grc::rs::parse_mesh_dynamic_policy(nullptr, nullptr, nullptr, &m, &error) &&
            m.mode == MeshDynamicMode::Auto && m.frames == 4 && m.max_bytes == 65536,
        "GRC_MESH_DYNAMIC* unset: auto, 4 frames, 65536 bytes");
  check(grc::rs::parse_mesh_dynamic_policy("off", "1", "0", &m, &error) &&
            m.mode == MeshDynamicMode::Off && m.frames == 1 && m.max_bytes == 0,
        "off, 1 frame, 0 bytes parse");
  check(grc::rs::parse_mesh_dynamic_policy("all", "60", "", &m, &error) &&
            m.mode == MeshDynamicMode::All && m.frames == 60 && m.max_bytes == 65536,
        "all and 60 frames parse; an empty max is unset");
  check(!grc::rs::parse_mesh_dynamic_policy("dynamic", nullptr, nullptr, &m, &error) &&
            error.find("invalid GRC_MESH_DYNAMIC=dynamic") == 0 && m.mode == MeshDynamicMode::Auto,
        "an unknown mode is refused naming the variable");
  for (const char *frames : {"0", "61", "-1", "4x", " 4"}) {
    check(!grc::rs::parse_mesh_dynamic_policy(nullptr, frames, nullptr, &m, &error) &&
              error.find("invalid GRC_MESH_DYNAMIC_FRAMES=") == 0,
          "a bad GRC_MESH_DYNAMIC_FRAMES is refused");
  }
  check(!grc::rs::parse_mesh_dynamic_policy(nullptr, nullptr, "-5", &m, &error) &&
            error.find("invalid GRC_MESH_DYNAMIC_MAX_BYTES=") == 0,
        "a negative max is refused");
}

void test_delivery_seam() {
  grc::rs::DeliveryPolicy d;
  std::string error;
  check(grc::rs::parse_delivery_policy(nullptr, &d, &error) && d.mode == "passthrough" && !d.set,
        "GRC_TEXTURE_DELIVERY unset is passthrough (live-swap-design.md Q5 TDP)");
  check(grc::rs::parse_delivery_policy("", &d, &error) && d.mode == "passthrough" && !d.set,
        "GRC_TEXTURE_DELIVERY empty is unset");
  for (const char *mode : {"rgba", "passthrough", "basis-uastc", "basis-etc1s", "astc"}) {
    check(grc::rs::parse_delivery_policy(mode, &d, &error) && d.mode == mode && d.set,
          "each delivery mode parses");
  }
  check(!grc::rs::parse_delivery_policy("zstd", &d, &error) &&
            error.find("invalid GRC_TEXTURE_DELIVERY=zstd") == 0 && d.mode == "passthrough",
        "an invalid delivery mode is refused naming the variable");
  grc::rs::parse_delivery_policy("basis-uastc", &d, &error);
  const grc::rs2::TextureDeliveryDeclaration declared = grc::rs::declare_texture_delivery(d);
  check(declared.mode == "basis-uastc" && declared.has_encoder && declared.encoder == "basisu-1.60",
        "basis-uastc declares the mode and the basisu encoder (G8ku)");
  grc::rs::parse_delivery_policy("basis-etc1s", &d, &error);
  check(!grc::rs::declare_texture_delivery(d).has_encoder,
        "basis-etc1s declares a null encoder until G8ke");
  grc::rs::VariantRequest request;
  request.hash = std::string(64, 'a');
  check(grc::rs::texture_variants(request).empty(), "no block bytes, no variant");

  // G8kp: passthrough offers `block`, the Basis modes are refused typed at /9.
  std::string why;
  grc::rs::parse_delivery_policy("passthrough", &d, &error);
  check(grc::rs::delivery_mode_implemented(d, &why), "passthrough is implemented");
  grc::rs::parse_delivery_policy("rgba", &d, &error);
  check(grc::rs::delivery_mode_implemented(d, &why), "rgba is implemented");
  grc::rs::parse_delivery_policy("basis-uastc", &d, &error);
  check(grc::rs::delivery_mode_implemented(d, &why), "basis-uastc is implemented (G8ku)");
  for (const char *mode : {"basis-etc1s"}) {
    grc::rs::parse_delivery_policy(mode, &d, &error);
    why.clear();
    check(!grc::rs::delivery_mode_implemented(d, &why) &&
              why.find("texture-delivery-unimplemented: GRC_TEXTURE_DELIVERY=") == 0,
          "basis-etc1s is refused typed until G8ke");
  }
  check(grc::rs::mode_offers_block("passthrough") && grc::rs::mode_offers_block("basis-uastc") &&
            !grc::rs::mode_offers_block("rgba") && !grc::rs::mode_offers_block("basis-etc1s"),
        "D1: block in passthrough and basis-uastc only");
  check(std::string(grc::rs::block_format_family("DXT5")) == "s3tc" &&
            std::string(grc::rs::block_format_family("BPTC_RGBA")) == "bptc" &&
            std::string(grc::rs::block_format_family("RGTC_RG")) == "rgtc" &&
            std::string(grc::rs::block_format_family("ETC2_RGBA8")) == "etc2" &&
            std::string(grc::rs::block_format_family("ASTC_8x8")) == "astc" &&
            grc::rs::block_format_family("DXT5_RA_AS_RG") == nullptr &&
            grc::rs::block_format_family("BPTC_RGBFU") == nullptr &&
            grc::rs::block_format_family("RGBA8") == nullptr,
        "block families follow Godot's feature names");
  // render-stream.md "Texture payload": 64x64 DXT1 = 2048 B; DXT5 with mips 64..1 =
  // 4096+1024+256+64+16+16+16 = 5488; ASTC_8x8 10x10 = 2x2 blocks of 16 B = 64.
  check(grc::rs::block_data_bytes("DXT1", 64, 64, false) == 2048 &&
            grc::rs::block_data_bytes("DXT5", 64, 64, true) == 5488 &&
            grc::rs::block_data_bytes("ASTC_8x8", 10, 10, false) == 64 &&
            grc::rs::block_data_bytes("RGBA8", 4, 4, false) == -1,
        "block data sizes are Godot's");
  grc::rs::parse_delivery_policy("passthrough", &d, &error);
  grc::rs::texture_delivery_set_policy(d);
  request.block.hash = std::string(64, 'b');
  request.block.format = "DXT5";
  request.block.payload_bytes = 100;
  const std::vector<grc::rs2::TextureVariant> offered = grc::rs::texture_variants(request);
  check(offered.size() == 1 && offered[0].encoding == grc::rs2::VariantEncoding::Block &&
            offered[0].hash == request.block.hash && offered[0].has_format &&
            offered[0].format == "DXT5" && !offered[0].has_params &&
            offered[0].payload_bytes == 100,
        "passthrough offers the hooked bytes as one block variant");
  request.block.hash = request.hash;
  check(grc::rs::texture_variants(request).empty(), "never a variant repeating the base hash");
  request.block.hash = std::string(64, 'b');
  grc::rs::parse_delivery_policy("rgba", &d, &error);
  grc::rs::texture_delivery_set_policy(d);
  check(grc::rs::texture_variants(request).empty(), "rgba offers no variant");

  // G8ku: basis-uastc lists block then uastc, the uastc one only once its encode is attached.
  grc::rs::parse_delivery_policy("basis-uastc", &d, &error);
  grc::rs::texture_delivery_set_policy(d);
  check(grc::rs::texture_variants(request).size() == 1, "basis-uastc before an encode: block only");
  auto &made = request.generated[grc::rs::GeneratedKind::Full];
  made.hash = std::string(64, 'c');
  made.payload_bytes = 77;
  made.params = "basisu-1.60/uastc-l1/zstd6/linear";
  const std::vector<grc::rs2::TextureVariant> both = grc::rs::texture_variants(request);
  check(both.size() == 2 && both[0].encoding == grc::rs2::VariantEncoding::Block &&
            both[1].encoding == grc::rs2::VariantEncoding::Uastc && !both[1].has_format &&
            both[1].has_params && both[1].params == made.params &&
            both[1].payload_bytes == 77,
        "basis-uastc lists block, then the attached uastc variant");
  made.hash = request.hash;
  check(grc::rs::texture_variants(request).size() == 1, "never a uastc variant repeating the base hash");
  grc::rs::parse_delivery_policy("passthrough", &d, &error);
  grc::rs::texture_delivery_set_policy(d);
  made.hash = std::string(64, 'c');
  check(grc::rs::texture_variants(request).size() == 1, "passthrough never lists uastc");
  grc::rs::texture_delivery_set_policy(grc::rs::DeliveryPolicy());

  // astc: the same pipeline, an ASTC_4x4 GRT1 variant listed last with both format and params.
  grc::rs::parse_delivery_policy("astc", &d, &error);
  const auto astc_declared = grc::rs::declare_texture_delivery(d);
  check(grc::rs::delivery_mode_implemented(d, &why) && grc::rs::mode_offers_block("astc") &&
            astc_declared.mode == "astc" && astc_declared.has_encoder &&
            astc_declared.encoder == "astcenc-5.3.0",
        "astc is implemented, offers block and declares its encoder");
  grc::rs::texture_delivery_set_policy(d);
  made = {std::string(64, 'd'), "astcenc-5.3.0/4x4/ldr-linear/fastest", 88, std::string(64, 'e'), 18};
  const auto astc_listed = grc::rs::texture_variants(request);
  check(astc_listed.size() == 2 && astc_listed[0].encoding == grc::rs2::VariantEncoding::Block &&
            astc_listed[1].encoding == grc::rs2::VariantEncoding::Astc &&
            std::string(grc::rs2::to_wire(astc_listed[1].encoding)) == "astc" &&
            astc_listed[1].has_format && astc_listed[1].format == "ASTC_4x4" &&
            astc_listed[1].has_params && astc_listed[1].params == made.params &&
            astc_listed[1].payload_bytes == 88 && astc_listed[1].opacity_hash == std::string(64, 'e') &&
            astc_listed[1].opacity_payload_bytes == 18,
        "astc lists block, then the generated variant");
  // The reduced variant is last, with or without the full one, and only in this mode.
  auto &reduced = request.generated[grc::rs::GeneratedKind::Reduced];
  reduced = {std::string(64, 'f'), "astcenc-5.3.0/4x4/ldr-linear/fastest/max4096", 44, "", 0};
  const auto all_listed = grc::rs::texture_variants(request);
  check(all_listed.size() == 3 && std::string(grc::rs2::to_wire(all_listed[2].encoding)) == "astc4096" &&
            all_listed[2].has_format && all_listed[2].format == "ASTC_4x4" &&
            all_listed[2].params == reduced.params && all_listed[2].payload_bytes == 44,
        "astc lists the reduced variant after the full one");
  const auto full = std::exchange(made, {});
  const auto alone = grc::rs::texture_variants(request);
  check(alone.size() == 2 && alone[1].encoding == grc::rs2::VariantEncoding::Astc4096,
        "the reduced variant needs no full one");
  made = full;
  reduced = {};
  made.hash = request.block.hash;
  check(grc::rs::texture_variants(request).size() == 1, "never an astc variant repeating the block hash");
  grc::rs::texture_delivery_set_policy(grc::rs::DeliveryPolicy());
  grc::rs::BasisConfig codec;
  check(grc::rs::select_generated_codec("basis-uastc", &codec, &error) &&
            codec.codec == grc::rs::GeneratedCodec::Uastc &&
            grc::rs::select_generated_codec("astc", &codec, &error) &&
            codec.codec == grc::rs::GeneratedCodec::Astc,
        "the codec follows the mode");
  codec.fault_corrupt = true;
  check(grc::rs::select_generated_codec("basis-uastc", &codec, &error) &&
            !grc::rs::select_generated_codec("astc", &codec, &error) &&
            error.find("the corrupt-ktx2 encode fault") == 0,
        "the KTX2 fault is refused under astc");

  // G8ku: the Basis knobs and D12.
  grc::rs::BasisConfig b;
  check(grc::rs::parse_basis_config(nullptr, nullptr, nullptr, nullptr, nullptr, &b, &error) &&
            b.uastc_level == grc::rs::kDefaultUastcLevel && b.min_px == 16384 &&
            b.encode_workers == 2 && b.wait_frame == 0 && !b.fault_perturb,
        "Basis defaults: level 1, 128x128, 2 encode workers, no wait, no fault");
  check(grc::rs::parse_basis_config("2", "1", "4", "30", "perturb-ktx2", &b, &error) &&
            b.uastc_level == 2 && b.min_px == 1 && b.encode_workers == 4 && b.wait_frame == 30 &&
            b.fault_perturb,
        "Basis knobs parse");
  check(grc::rs::parse_basis_config(nullptr, nullptr, nullptr, nullptr, "corrupt-ktx2", &b, &error) &&
            b.fault_corrupt && !b.fault_perturb &&
            grc::rs::parse_basis_config(nullptr, nullptr, nullptr, nullptr, "perturb-ktx2", &b, &error) &&
            b.fault_perturb && !b.fault_corrupt,
        "corrupt-ktx2 and perturb-ktx2 are separate fault knobs");
  check(!grc::rs::parse_basis_config("5", nullptr, nullptr, nullptr, nullptr, &b, &error) &&
            error.find("invalid GRC_TEXTURE_UASTC_LEVEL=5") == 0,
        "a UASTC level above 4 is refused naming the variable");
  check(grc::rs::parse_basis_config(nullptr, nullptr, "0", nullptr, nullptr, &b, &error) &&
            b.encode_workers == 0,
        "zero encode workers selects lookup-only mode");
  check(grc::rs::parse_basis_config(nullptr, nullptr, "64", nullptr, nullptr, &b, &error) &&
            b.encode_workers == 64,
        "a prepare instance can use up to 64 encode workers");
  check(!grc::rs::parse_basis_config(nullptr, nullptr, "-1", nullptr, nullptr, &b, &error) &&
            !grc::rs::parse_basis_config(nullptr, nullptr, "65", nullptr, nullptr, &b, &error) &&
            !grc::rs::parse_basis_config(nullptr, nullptr, nullptr, nullptr, "flip", &b, &error),
        "bad encode workers and an unknown fault are refused");
  check(!b.drain, "GRC_TEXTURE_ENCODE_DRAIN is off by default");
  check(grc::rs::parse_basis_config(nullptr, nullptr, nullptr, nullptr, nullptr, &b, &error, "1") &&
            b.drain &&
            grc::rs::parse_basis_config(nullptr, nullptr, nullptr, nullptr, nullptr, &b, &error, "0") &&
            !b.drain &&
            !grc::rs::parse_basis_config(nullptr, nullptr, nullptr, nullptr, nullptr, &b, &error, "yes") &&
            error.find("invalid GRC_TEXTURE_ENCODE_DRAIN=yes") == 0,
        "GRC_TEXTURE_ENCODE_DRAIN parses 0/1 and refuses anything else naming the variable");
  using grc::rs::basis_decline;
  using grc::rs::BasisResult;
  check(basis_decline("RGBA8", 128, 128, false, 16384) == BasisResult::Pending &&
            basis_decline("RGB8", 256, 64, false, 16384) == BasisResult::Pending &&
            basis_decline("RGBA8", 128, 128, true, 16384) == BasisResult::Updated &&
            basis_decline("LA8", 256, 256, false, 16384) == BasisResult::Format &&
            basis_decline("RGBAF", 256, 256, false, 16384) == BasisResult::Format &&
            basis_decline("RGBF", 128, 1, true, 16384) == BasisResult::Format &&
            basis_decline("RGBA8", 127, 128, false, 16384) == BasisResult::Small,
        "D12: updated, format and size decide, in that order");
  // A 2x1 RGB8 GRT1 with mipmaps (levels 2x1, 1x1): RGB8 gains alpha 255.
  {
    std::vector<std::uint8_t> p = {0x47, 0x52, 0x54, 0x31, 0x0D, 0x0A, 0x1A, 0x0A, 2, 0, 0, 0, '{', '}', 9, 0, 0, 0,
                                   1, 2, 3, 4, 5, 6, 7, 8, 9};
    std::vector<grc::rs::PageBytes> levels;
    check(grc::rs::grt1_rgba8_levels(p, "RGB8", 2, 1, true, &levels) && levels.size() == 2 &&
              levels[0] == std::vector<std::uint8_t>({1, 2, 3, 255, 4, 5, 6, 255}) &&
              levels[1] == std::vector<std::uint8_t>({7, 8, 9, 255}),
          "a GRT1's levels become straight RGBA8");
    check(!grc::rs::grt1_rgba8_levels(p, "RGB8", 2, 1, false, &levels) && levels.empty(),
          "a payload longer than its shape is refused");
  }
}

void test_seams() {
  check(!grc::rs::texture_decode_enabled(), "texture decode is off by default");
  grc::rs::texture_decode_set_enabled(true);
  check(grc::rs::texture_decode_enabled(), "texture decode can be enabled");
  grc::rs::DecodeRequest request;
  request.format = 17;  // DXT1
  check(!grc::rs::texture_decode(request).handled, "with no engine the decode seam declines");
  grc::rs::texture_decode_set_enabled(false);
}

}  // namespace

int main() {
  test_stream_policy();
  test_decode_default();
  test_invalid();
  test_protocol_offer();
  test_viewports_and_hints();
  test_mesh_dynamic_policy();
  test_delivery_seam();
  test_seams();
  if (g_failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("rs_gate8_policy_test: all checks passed\n");
  return 0;
}
