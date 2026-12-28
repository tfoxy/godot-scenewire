// The official 4.7.2 profile driven through the armed hooks over a fake server: the eight 16-bit
// image formats it adds are refused by name, stay out of the compressed-texture release tier, and
// leave later textures working. Under 4.5.1 the same format numbers are out of range. Also writes
// the recording of a stream with a 4.7.2 view count, a particle residual and an R16 texture, for
// the decoders (scripts/check-engine-stream.ts).
//
//   rs_engine_stream_test [recording.rs24]
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "abi.h"
#include "calib.h"
#include "engine_profile.h"
#include "fake_godot_iface.h"
#include "hooks.h"
#include "hooks_internal.h"
#include "rs2_golden_states.h"
#include "rs_mirror.h"
#include "rs_publish.h"
#include "rs_resource_log.h"
#include "rs_texture_cache.h"
#include "rs_texture_decode.h"
#include "rs_texture_delivery.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"
#include "test_paths.h"
#include "vtable.h"

namespace {
using namespace grc;

int failures = 0;
void check(bool ok, const std::string &what) {
  if (!ok) {
    ++failures;
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
  }
}

// core/io/image.h: the formats after ASTC_8x8_HDR (38), and their bytes per pixel.
struct NewFormat {
  std::int64_t format;
  const char *name;
  int pixel_bytes;
};
constexpr NewFormat kNewFormats[] = {
    {39, "R16", 2},  {40, "RG16", 4},  {41, "RGB16", 6},  {42, "RGBA16", 8},
    {43, "R16I", 2}, {44, "RG16I", 4}, {45, "RGB16I", 6}, {46, "RGBA16I", 8},
};
constexpr std::int64_t kRgba8 = 5;
constexpr std::int64_t kDxt1 = 17;

// ---- the fake engine ------------------------------------------------------------------------

struct Image {
  std::int64_t format = 0;
  std::vector<std::uint8_t> data;
  std::int64_t width = 4, height = 4;
};
std::map<const void *, Image> g_images;
std::uint64_t g_next_rid = 1000;
const void *g_forwarded = nullptr;  // the image object the engine's texture_2d_create was given

RID item_create(void *) { return {g_next_rid++}; }
void set_parent(void *, RID, RID) {}
void add_texture_rect(void *, RID, const Rect2 *, RID, bool, const Color *, bool) {}
void viewport_size(void *, RID, int, int, int) {}
void process_time(void *, RID, float, float) {}
RID texture_create(void *, const Ref *image) {
  g_forwarded = image->object;
  return {g_next_rid++};
}

struct Server {
  void **vptr = nullptr;
  void *table[8] = {};
  ShadowVtable shadow;

  bool arm() {
    const char *const names[] = {"canvas_item_create",           "canvas_item_set_parent",
                                 "canvas_item_add_texture_rect", "texture_2d_create",
                                 "viewport_set_size",            "particles_request_process_time"};
    void *const methods[] = {
        reinterpret_cast<void *>(&item_create),      reinterpret_cast<void *>(&set_parent),
        reinterpret_cast<void *>(&add_texture_rect), reinterpret_cast<void *>(&texture_create),
        reinterpret_cast<void *>(&viewport_size),    reinterpret_cast<void *>(&process_time)};
    Calibration calib;
    for (int i = 0; i < 6; ++i) {
      table[2 + i] = methods[i];
      calib.slots.emplace_back(names[i], i);
    }
    vptr = table + 2;
    HookPlan plan;
    hooks_plan(calib, &plan);
    std::string error;
    return plan.replacements.size() == 6 && shadow.arm(this, 6, plan.replacements, &error);
  }
  template <typename Fn>
  Fn slot(int index) { return reinterpret_cast<Fn>(vptr[index]); }

  RID create_item(RID parent) {
    const RID item = slot<decltype(&item_create)>(0)(this);
    slot<decltype(&set_parent)>(1)(this, item, parent);
    return item;
  }
  void draw(RID item, RID texture) {
    const Rect2 rect{{0, 0}, {8, 8}};
    const Color white{1, 1, 1, 1};
    slot<decltype(&add_texture_rect)>(2)(this, item, &rect, texture, false, &white, false);
  }
  // A 4x4 image without mipmaps, through the hooked texture_2d_create.
  RID create_texture(fake::Object &object, std::int64_t format, int pixel_bytes) {
    Image &image = g_images[&object];
    image.format = format;
    image.data.assign(static_cast<std::size_t>(16 * pixel_bytes), 7);
    const Ref ref{&object};
    g_forwarded = nullptr;
    return slot<decltype(&texture_create)>(3)(this, &ref);
  }
};

void install_images() {
  fake::install();
  g_iface.image_ptr = [](GDExtensionObjectPtr object) -> const std::uint8_t * {
    return g_images.at(object).data.data();
  };
  auto bind = [](const char *method, std::int64_t (*value)(const Image &)) {
    const std::string &key = fake::intern((std::string("Image.") + method).c_str());
    fake::world().overrides[key] = [value](fake::Object *self, const GDExtensionConstTypePtr *,
                                           void *ret) {
      fake::put_int(ret, value(g_images.at(self)));
    };
    return static_cast<GDExtensionMethodBindPtr>(const_cast<std::string *>(&key));
  };
  auto &binds = hooks_impl::g_image_binds;
  binds.get_width = bind("get_width", [](const Image &i) { return i.width; });
  binds.get_height = bind("get_height", [](const Image &i) { return i.height; });
  binds.get_format = bind("get_format", [](const Image &i) { return i.format; });
  binds.get_data_size = bind("get_data_size", [](const Image &i) {
    return static_cast<std::int64_t>(i.data.size());
  });
  binds.has_mipmaps = bind("has_mipmaps", [](const Image &) -> std::int64_t { return 0; });
  binds.available = true;
  binds.payload_available = true;
}

void start_stream() {
  rs::FormatPolicy policy;
  std::string error;
  check(rs::parse_format_policy(nullptr, &policy, &error), "the default format policy");
  hooks_set_resource_policy(policy, rs::kDefaultMaxPayloadBytes);
  auto &m = rs::mirror_instance();
  rs::mirror_enable(true);
  m.set_root(1, 2, rs2::kIdentityXform);
  rs::resource_log().start(0, 1, false);
}

// ---- the profiles' format facts -------------------------------------------------------------

void formats_451() {
  select_engine_profile(kGodot451);
  for (const NewFormat &f : kNewFormats) {
    const std::string what = std::string("4.5.1 has no ") + f.name;
    check(rs::image_format_name(f.format) == nullptr, what);
    check(rs::image_format_from_name(f.name) == -1, what + " by name");
    check(!rs::release_tier(f.format), what + " in the release tier");
  }
}

void formats_472() {
  select_engine_profile(kGodot472);
  rs::ReleaseInputs in;
  in.logging = in.streaming = in.copy_ok = in.has_content = true;
  in.format = kDxt1;
  check(rs::release_decision(in, rs::TextureReleaseFault::None) == rs::ReleaseSkip::None,
        "control: DXT1 is released");
  for (const NewFormat &f : kNewFormats) {
    const std::string name = f.name;
    const char *named = rs::image_format_name(f.format);
    check(named != nullptr && name == named, "4.7.2 names " + name);
    check(!rs::release_tier(f.format), name + " is not compressed");
    in.format = f.format;
    for (const auto fault :
         {rs::TextureReleaseFault::None, rs::TextureReleaseFault::IgnorePredicate}) {
      check(rs::release_decision(in, fault) == rs::ReleaseSkip::Format,
            name + " is never released");
    }
    rs::FormatPolicy policy;
    std::string error;
    check(!rs::parse_format_policy(f.name, &policy, &error) &&
              error.find("\"" + name + "\"") != std::string::npos,
          "the format policy refuses " + name);
  }
  check(rs::image_format_name(47) == nullptr, "past the 4.7.2 formats");
}

// ---- the stream -----------------------------------------------------------------------------

void stop_stream() {
  rs::mirror_enable(false);
  rs::mirror_release();
  rs::resource_log().release();
}

const rs2::TextureEntry *texture_entry(const rs::Captured &captured, std::uint32_t id) {
  for (const auto &entry : captured.state.textures) {
    if (entry.id == id) return &entry;
  }
  return nullptr;
}

// Every new format through the hook, then an ordinary texture. `decode` runs the host-decode
// policy too, which must not turn a refusal into a decode.
void run_stream(Server &s, bool decode) {
  select_engine_profile(kGodot472);
  rs::texture_decode_set_enabled(decode);
  start_stream();
  // Release is armed and asked about the tier alone, so the game's image reaches the engine only
  // when its format is outside the tier.
  static int placeholder;
  rs::texture_release_configure(rs::kReleaseActive | rs::kReleaseFaultIgnorePredicate);
  rs::texture_release_set_placeholder(&placeholder);
  const std::string mode = decode ? " (decode on)" : "";
  std::vector<fake::Object *> objects;
  for (std::size_t i = 0; i <= std::size(kNewFormats); ++i) {
    objects.push_back(&fake::world().make({"Object", "Resource", "Image"}));
  }
  const RID item = s.create_item({2});
  for (std::size_t i = 0; i < std::size(kNewFormats); ++i) {
    const NewFormat &f = kNewFormats[i];
    s.draw(item, s.create_texture(*objects[i], f.format, f.pixel_bytes));
    check(g_forwarded == objects[i], std::string("the engine gets the game's ") + f.name + mode);
  }
  s.draw(item, s.create_texture(*objects.back(), kRgba8, 4));
  check(g_forwarded == objects.back(), "the engine gets the game's RGBA8" + mode);
  // Control: the armed release does swap a compressed image.
  fake::Object &dxt = fake::world().make({"Object", "Resource", "Image"});
  s.create_texture(dxt, kDxt1, 1);
  check(g_forwarded == &placeholder, "control: DXT1 is released" + mode);

  const rs::Captured captured = rs::mirror_instance().snapshot(1, 1);
  check(captured.state.textures.size() == std::size(kNewFormats) + 2,
        "every texture is listed" + mode);
  for (std::size_t i = 0; i < std::size(kNewFormats); ++i) {
    const std::string what = std::string(kNewFormats[i].name) + mode;
    const auto *entry = texture_entry(captured, static_cast<std::uint32_t>(i + 1));
    check(entry != nullptr && entry->status == rs2::TextureStatus::Unsupported &&
              entry->has_reason && entry->reason == rs2::TextureReason::UnsupportedFormat,
          "unsupported-format: " + what);
    check(entry != nullptr && entry->has_format && entry->format == kNewFormats[i].name &&
              !entry->has_hash,
          "named, without a payload: " + what);
  }
  const auto *last =
      texture_entry(captured, static_cast<std::uint32_t>(std::size(kNewFormats) + 1));
  check(last != nullptr && last->status == rs2::TextureStatus::Ok && last->has_hash &&
            last->format == "RGBA8",
        "the following RGBA8 texture is carried" + mode);

  stop_stream();
  rs::texture_decode_set_enabled(false);
  rs::texture_release_configure(0);
  rs::texture_release_set_placeholder(nullptr);
}

// ---- the decode cache under a smaller payload limit -----------------------------------------

// The engine's decompress: RGBA8 of the source's shape.
bool fake_decode(void *image, rs::DecodedImage *out) {
  auto data = std::make_shared<std::vector<std::uint8_t>>(4 * 4 * 4, g_images.at(image).data[0]);
  out->format = kRgba8;
  out->width = out->height = 4;
  out->data = data->data();
  out->data_size = static_cast<std::int64_t>(data->size());
  out->hold = std::move(data);
  return true;
}

// One stream that draws a 4x4 DXT5 image: the texture entry it publishes.
rs2::TextureEntry decoded_entry(Server &s, std::uint64_t limit, bool limit_cached) {
  start_stream();
  rs::FormatPolicy policy;
  std::string error;
  check(rs::parse_format_policy(nullptr, &policy, &error), "the default format policy");
  hooks_set_resource_policy(policy, limit, limit_cached);
  fake::Object &image = fake::world().make({"Object", "Resource", "Image"});
  s.draw(s.create_item({2}), s.create_texture(image, 19, 1));
  const rs::Captured captured = rs::mirror_instance().snapshot(1, 1);
  rs2::TextureEntry out;
  check(captured.state.textures.size() == 1, "the DXT5 texture is listed");
  for (const auto &entry : captured.state.textures) out = entry;
  stop_stream();
  return out;
}

void cached_decodes_under_a_limit(Server &s) {
  select_engine_profile(kGodot451);
  rs::texture_decode_set_backend(&fake_decode);
  rs::texture_decode_set_enabled(true);
  const std::string dir = grc::test::temp_directory("rs-engine-stream-cache");
  std::string error;
  check(rs::texture_cache().open({dir, 0}, &error), "open the decode cache: " + error);
  constexpr std::uint64_t kSmall = 128;  // below 64 decoded bytes and their GRT1 header
  const auto same = [](const rs2::TextureEntry &a, const rs2::TextureEntry &b) {
    return a.status == b.status && a.has_reason == b.has_reason && a.reason == b.reason &&
           a.has_hash == b.has_hash && a.format == b.format && a.payload_bytes == b.payload_bytes;
  };
  const rs2::TextureEntry empty = decoded_entry(s, kSmall, true);
  check(empty.status == rs2::TextureStatus::Unsupported &&
            empty.reason == rs2::TextureReason::PayloadTooLarge,
        "an empty cache: payload-too-large");
  const rs2::TextureEntry filled = decoded_entry(s, rs::kDefaultMaxPayloadBytes, true);
  check(filled.status == rs2::TextureStatus::Ok && filled.payload_bytes > kSmall &&
            rs::texture_cache().stats().entries == 1,
        "a large limit fills the cache");
  check(same(decoded_entry(s, kSmall, true), empty),
        "a cached decode above the limit is not taken");
  const rs2::TextureEntry other = decoded_entry(s, kSmall, false);
  check(other.status == rs2::TextureStatus::Ok && other.hash == filled.hash,
        "any other stream takes the cached decode");
  check(same(decoded_entry(s, rs::kDefaultMaxPayloadBytes, true), filled),
        "a cached decode within the limit is taken");
  rs::texture_cache().close();
  grc::test::remove_tree(dir);
  rs::texture_decode_set_enabled(false);
  rs::texture_decode_set_backend(nullptr);
}

// ---- the recording --------------------------------------------------------------------------

// Two transactions: an R16 texture drawn by a game that also passes a view count of 2 and a nonzero
// particle residual, then an ordinary texture drawn after all three. The two calls name a viewport
// that is not the root and a 2D emitter a draw refers to, so the recording carries what they set.
void record_stream(Server &s, const char *path) {
  select_engine_profile(kGodot472);
  auto &m = rs::mirror_instance();
  m.set_viewports(true);
  m.set_particles({.enabled = true});
  start_stream();
  const RID viewport{5000}, emitter{5001};
  m.viewport_create(viewport.id, 0);
  m.particles_create(emitter.id, 0);
  m.particles_call(emitter.id, rs::Mirror::ParticlesOp::SetMode, {.i = 0, .f = {}}, 0);  // 2D
  rs2::ResourcePolicy policy;
  policy.permitted_formats = rs2::golden::kPermittedFormats;
  policy.max_payload_bytes = 1 << 20;
  policy.inline_max_bytes = policy.max_payload_bytes;
  rs2::MemoryRecordSink sink;
  sink.open("memory://engine-472");
  rs2::Publisher publisher(nullptr, &sink, rs2::SabotageConfig(), policy);
  rs2::Session session = rs2::golden::golden_session_v6(rs2::Encoding::Patch, std::string(),
                                                       rs2::golden::kFullSessionId,
                                                       rs2::Delivery::Inline);
  session.viewports = rs2::ViewportsMode::On;
  rs2::observe_particles_features(&session.features);
  check(publisher.start(session), "the recording starts");

  fake::Object &r16 = fake::world().make({"Object", "Resource", "Image"});
  fake::Object &rgba8 = fake::world().make({"Object", "Resource", "Image"});
  const RID item = s.create_item({2});
  s.slot<decltype(&viewport_size)>(4)(&s, viewport, 640, 480, 2);
  s.slot<decltype(&process_time)>(5)(&s, emitter, 1.5f, 0.25f);
  m.add_particles(item.id, emitter.id, 0, 0);
  s.draw(item, s.create_texture(r16, 39, 2));
  check(publisher.publish(rs::mirror_instance().snapshot(1, 1), 1, 0), "the first transaction");

  s.draw(s.create_item({2}), s.create_texture(rgba8, kRgba8, 4));
  check(publisher.publish(rs::mirror_instance().snapshot(2, 2), 2, 0), "the later transaction");
  check(publisher.finish(rs2::EndReason::Shutdown), "the recording ends");

  const std::string counters = hooks_counters_json(0, 0);
  check(counters.find("\"viewport_view_count_other\": 1") != std::string::npos,
        "the view count of 2 is counted");
  check(counters.find("\"particle_residual_nonzero\": 1") != std::string::npos,
        "the nonzero residual is counted");
  if (path != nullptr) {
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char *>(sink.bytes.data()),
               static_cast<std::streamsize>(sink.bytes.size()));
    check(file.good(), "the recording is written");
  }
  stop_stream();
  m.set_viewports(false);
  m.set_particles({});
}

// ---- variants under a payload limit ---------------------------------------------------------

bool fake_decode_texel(void *, rs::DecodedImage *out) {
  auto data = std::make_shared<std::vector<std::uint8_t>>(4, 9);
  out->format = kRgba8;
  out->width = out->height = 1;
  out->data = data->data();
  out->data_size = 4;
  out->hold = std::move(data);
  return true;
}

// A 1x1 DXT5 image is 110 bytes decoded and 122 as its own block: `limit` 0 is any stream but
// rigid3d version 2.
void block_variant_under_a_limit(Server &s, std::uint64_t limit) {
  select_engine_profile(kGodot451);
  rs::texture_decode_set_backend(&fake_decode_texel);
  rs::texture_decode_set_enabled(true);
  rs::texture_delivery_set_block(true);
  start_stream();
  rs::FormatPolicy policy;
  std::string error;
  check(rs::parse_format_policy(nullptr, &policy, &error), "the default format policy");
  hooks_set_resource_policy(policy, 115);
  rs::texture_delivery_set_payload_limit(limit);
  fake::Object &object = fake::world().make({"Object", "Resource", "Image"});
  g_images[&object].width = g_images[&object].height = 1;
  s.draw(s.create_item({2}), s.create_texture(object, 19, 1));
  const rs::Captured captured = rs::mirror_instance().snapshot(1, 1);
  const std::string what = limit != 0 ? " (version 2)" : " (other streams)";
  check(captured.state.textures.size() == 1, "the 1x1 DXT5 texture is listed" + what);
  for (const auto &entry : captured.state.textures) {
    check(entry.status == rs2::TextureStatus::Ok && entry.payload_bytes == 110,
          "the decoded entry stays" + what);
    check(captured.payloads.count(entry.hash) == 1, "the decoded body is served" + what);
    check(entry.variants.size() == (limit != 0 ? 0u : 1u), "the block variant" + what);
    for (const auto &variant : entry.variants) {
      check(variant.payload_bytes == 122 && captured.payloads.count(variant.hash) == 1,
            "the block body is served" + what);
    }
    check(captured.payloads.size() == 1 + entry.variants.size(), "no other body is served" + what);
  }
  stop_stream();
  rs::texture_delivery_set_payload_limit(0);
  rs::texture_delivery_set_block(false);
  rs::texture_decode_set_enabled(false);
  rs::texture_decode_set_backend(nullptr);
}

void generated_variant_under_a_limit() {
  const rs::DeliveryPolicy saved = rs::texture_delivery_policy();
  rs::texture_delivery_set_policy({"basis-uastc", true});
  rs::VariantRequest request;
  request.hash = std::string(64, 'a');
  const auto variants = [&](std::uint64_t bytes, std::uint64_t opacity, std::uint64_t limit) {
    request.generated[rs::GeneratedKind::Full] = {std::string(64, 'b'), "params", bytes,
                                                  std::string(64, 'c'), opacity};
    rs::texture_delivery_set_payload_limit(limit);
    return rs::texture_variants(request);
  };
  check(variants(116, 100, 115).empty(), "a generated variant above the limit is left out");
  check(variants(116, 100, 0).size() == 1, "other streams keep the generated variant");
  check(variants(115, 100, 115).size() == 1 && variants(115, 100, 115)[0].opacity_hash.size() == 64,
        "a generated variant and its map at the limit stay");
  const auto large_map = variants(115, 116, 115);
  check(large_map.size() == 1 && large_map[0].opacity_hash.empty() &&
            large_map[0].opacity_payload_bytes == 0,
        "an opacity map above the limit is left off");
  const auto other = variants(115, 116, 0);
  check(other.size() == 1 && other[0].opacity_payload_bytes == 116,
        "other streams keep the opacity map");
  rs::texture_delivery_set_payload_limit(0);
  rs::texture_delivery_set_policy(saved);
}

}  // namespace

int main(int argc, char **argv) {
  install_images();
  hooks_set_main_thread();
  Server server;
  select_engine_profile(kGodot472);
  if (!server.arm()) {
    std::fprintf(stderr, "FAIL the fake server's table arms\n");
    return 1;
  }
  hooks_attachment_open();
  formats_451();
  formats_472();
  cached_decodes_under_a_limit(server);
  run_stream(server, false);
  run_stream(server, true);
  record_stream(server, argc > 1 ? argv[1] : nullptr);
  block_variant_under_a_limit(server, 115);
  block_variant_under_a_limit(server, 0);
  generated_variant_under_a_limit();
  hooks_attachment_close();
  std::printf("rs_engine_stream: %s\n", failures == 0 ? "ok" : "failed");
  return failures == 0 ? 0 : 1;
}
