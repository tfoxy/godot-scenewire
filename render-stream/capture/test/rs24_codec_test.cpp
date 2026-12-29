// Rebuild the current wire vectors from independent C++ snapshots and payloads.
// The Python fixtures pin the complete recording, including order, block offsets,
// predictor residuals, and accounting for inline bodies.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

#include "rs13_predict.h"
#include "rs_globals.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs2_golden_states.h"
#include "rs_root_query.h"
#include "rs_sha256.h"

namespace {
using namespace grc;
using namespace grc::rs2;
using Bytes = std::vector<std::uint8_t>;

int checks = 0;
int failures = 0;
void check(bool ok, const std::string &what) {
  ++checks;
  if (!ok) {
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
    ++failures;
  }
}

Bytes read_file(const std::string &path) {
  std::ifstream file(path, std::ios::binary);
  return Bytes(std::istreambuf_iterator<char>(file), {});
}

std::string fixture(std::string_view name) {
  return std::string(GRC_GOLDEN24_DIR) + "/" + std::string(name);
}

std::string payload_path(const std::string &hash, const char *ext) {
  return fixture("sha256/" + hash + ext);
}


// Content-addressed payloads used by the scene.
const std::string kHashDec = "71b311777cc9812b1443591ca77bc8a8186b5269adc10fca7aff5c4818f9e510";
const std::string kHashRgbaf = "9ecc93d4dea0bb489a9801d18d92f58d1095d88cc976d50029c1a21fd195f48e";
const std::string kHashRh = "d689749c279ef7eb9c13091e1703669d24a69332b06c8b93d8253dad122256a2";
const std::string kHashMesh1A = "42532dc3a4f775e3426da84ca155a52da8b598594a396e68f364e1b220aa933a";
const std::string kHashMesh1B = "4353a1d85e83235c0041d2563ae73b0e54dfe6f37f7a859a5acb88aedae49474";
const std::string kHashShader = "2c874800cd97ba181708fd009b2ec9ab5c49e666c285a39427cf5f8ccf761310";

const std::string kHashMip16 = "4285398666ce2fb9864bf79a22850c62f303b11d44f2f2811c96f77aa86f5501";
const std::string kHashDxt5x4 = "77810bae65da7b6d99e913b2c9a73d1f11d4d2fd4b4c4e2b3c36fccf20e1f6ba";
const std::string kHashDxt5x16m = "c5389bc4c39e22a05e572659b3a045dbc76d8d88bb19ce177a0cd61c3b8f48b6";
const std::string kHashKtx16 = "6fd80d9eb05486515b8bc16d087d412cf73d9ea7dbe033cc9b01a4d8a6683f22";
const std::string kHashKtx4 = "75fbf2c59e1204746839864e287467d049762bfbefd43add6a4eb2b7a1bd2203";
const char *const kParamsUastc = "basisu-1.60/uastc-l1/zstd6/linear";
TextureVariant block_variant(const std::string &hash, std::uint64_t bytes, const char *format) {
  TextureVariant v;
  v.encoding = VariantEncoding::Block;
  v.hash = hash;
  v.payload_bytes = bytes;
  v.has_format = true;
  v.format = format;
  return v;
}

TextureVariant uastc_variant(const std::string &hash, std::uint64_t bytes) {
  TextureVariant v;
  v.encoding = VariantEncoding::Uastc;
  v.hash = hash;
  v.payload_bytes = bytes;
  v.has_params = true;
  v.params = kParamsUastc;
  return v;
}

TextureEntry image(std::uint32_t id, const std::string &hash, const char *format, int w, int h,
                   bool mipmaps, std::uint64_t payload_bytes, std::uint64_t version = 1) {
  TextureEntry t;
  t.id = id;
  t.kind = TextureKind::Image;
  t.version = version;
  t.has_hash = true;
  t.hash = hash;
  t.has_format = true;
  t.format = format;
  t.width = w;
  t.height = h;
  t.mipmaps = mipmaps;
  t.payload_bytes = payload_bytes;
  return t;
}

TextureEntry adopt(TextureEntry t, AdoptedContent content) {
  t.origin = Origin::Adopted;
  t.adopted_content = content;
  return t;
}

TextureEntry decoded(TextureEntry t, const char *source_format) {
  t.has_source_format = true;
  t.source_format = source_format;
  return t;
}

CanvasState canvas2() {
  CanvasState c;
  c.id = 2;
  c.origin = Origin::Adopted;
  c.role = CanvasRole::None;
  c.attached = true;
  c.layer = 1;
  c.sublayer = 0;
  c.xform = {1.0f, 0.0f, 0.0f, 1.0f, 10.0f, 10.0f};
  c.items = {7};
  return c;
}

ItemState item6() {
  ItemState it;
  it.id = 6;
  it.origin = Origin::Adopted;
  it.parent = ParentRef{ParentKind::Canvas, 1};
  it.xform = {1.0f, 0.0f, 0.0f, 1.0f, 100.0f, 0.0f};
  it.draw_index = 5;
  it.content_version = 1;
  it.commands = {golden::add_texture_rect(true, 6, false, false, {0.0f, 0.0f, 16.0f, 16.0f}),
                 golden::add_texture_rect(true, 9, false, false, {16.0f, 0.0f, 8.0f, 8.0f})};
  return it;
}

ItemState item7() {
  ItemState it;
  it.id = 7;
  it.origin = Origin::Adopted;
  it.parent = ParentRef{ParentKind::Canvas, 2};
  it.xform = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 40.0f};
  it.draw_index = 0;
  it.content_version = 1;
  it.has_material = true;
  it.material = 1;
  it.commands = {golden::add_rect({0.0f, 0.0f, 24.0f, 24.0f}, {0.5f, 0.5f, 1.0f, 1.0f})};
  return it;
}

ItemState item8() {
  ItemState it;
  it.id = 8;
  it.parent = ParentRef{ParentKind::Canvas, 1};
  it.xform = {1.0f, 0.0f, 0.0f, 1.0f, 130.0f, 0.0f};
  it.draw_index = 6;
  it.content_version = 1;
  it.commands = {golden::add_texture_rect(true, 7, false, false, {0.0f, 0.0f, 8.0f, 8.0f}),
                 golden::add_texture_rect(true, 8, false, false, {8.0f, 0.0f, 8.0f, 8.0f}),
                 golden::add_texture_rect(true, 10, false, false, {16.0f, 0.0f, 8.0f, 8.0f}),
                 golden::add_mesh(1, kIdentityXform)};
  return it;
}

Snapshot delivery_state(int n) {
  const int m = n <= 6 ? n : 6;
  Snapshot s = golden::state(m <= 3 ? m : 3);
  s.version = ProtocolVersion::V24;
  s.seq = static_cast<std::uint64_t>(n);
  s.frame = static_cast<std::uint64_t>(n);
  if (m <= 3) {
    return s;
  }
  s.textures.push_back(adopt(image(6, golden::kHashA1, "RGBA8", 16, 16, false, 1135),
                             AdoptedContent::Creation));
  s.textures.push_back(decoded(image(7, kHashDec, "RGBA8", 4, 4, false, 171), "DXT5"));
  s.textures.push_back(image(8, kHashRgbaf, "RGBAF", 2, 2, false, 171));
  s.textures.push_back(adopt(image(9, kHashRh, "RH", 3, 2, true, 117), AdoptedContent::Current));
  s.textures.push_back(decoded(adopt(image(10, kHashDec, "RGBA8", 4, 4, false, 171),
                                     AdoptedContent::Creation),
                               "BPTC_RGBA"));
  MeshEntry mesh = golden::mesh_entry(
      MeshStatus::Ok, 1,
      {golden::mesh_surface(kHashMesh1A, 256, Primitive::Triangles, golden::kMesh1SurfaceAFormat,
                            3, 0)});
  mesh.id = 1;
  mesh.origin = Origin::Adopted;
  mesh.adopted_content = AdoptedContent::Creation;
  s.meshes = {mesh};
  ShaderEntry shader = golden::shader_entry(ShaderStatus::Ok, 1, kHashShader, 157);
  shader.id = 1;
  shader.origin = Origin::Adopted;
  s.shaders = {shader};
  MaterialEntry material = golden::material_entry(
      MaterialStatus::Ok, 1, true, 1,
      {golden::make_param("tex_a", VariantType::Rid, {}, 1, true, 6),
       golden::make_param("tint", VariantType::Color, {1.0, 0.5, 0.25, 1.0})});
  material.id = 1;
  material.origin = Origin::Adopted;
  s.materials = {material};
  s.items.push_back(item6());
  s.items.push_back(item7());
  s.items.push_back(item8());
  s.canvases = {golden::root_canvas({1, 2, 3, 4, 5, 6, 8}), canvas2()};
  if (m >= 5) {
    s.textures.mut(5).version = 2;
    s.textures.mut(5).hash = golden::kHashA2;
    s.textures.mut(5).payload_bytes = 1135;
    s.textures.mut(5).adopted_content = AdoptedContent::Current;
    s.meshes.mut(0).version = 2;
    s.meshes.mut(0).adopted_content = AdoptedContent::Current;
    s.meshes.mut(0).surfaces = {golden::mesh_surface(kHashMesh1B, 297, Primitive::Triangles,
                                                 golden::kMesh1SurfaceBFormat, 4, 6)};
  }
  if (m >= 6) {
    s.items.erase_if([](const ItemState &it) { return it.id == 6; });
    s.canvases.mut(0) = golden::root_canvas({1, 2, 3, 4, 5, 8});
    TextureEntry freed;
    freed.id = 10;
    freed.origin = Origin::Adopted;
    freed.adopted_content = AdoptedContent::Creation;
    freed.kind = TextureKind::Image;
    freed.status = TextureStatus::Freed;
    freed.version = 2;
    s.textures.mut(9) = freed;
  }
  if (n >= 7) {
    s.textures.mut(6).variants = {block_variant(kHashDxt5x4, 122, "DXT5")};
    TextureEntry mip = image(11, kHashMip16, "RGBA8", 16, 16, true, 1474);
    mip.variants = {block_variant(kHashDxt5x16m, 476, "DXT5")};
    s.textures.push_back(mip);
    ItemState it9;
    it9.id = 9;
    it9.parent = ParentRef{ParentKind::Canvas, 1};
    it9.xform = {1.0f, 0.0f, 0.0f, 1.0f, 160.0f, 0.0f};
    it9.draw_index = 7;
    it9.content_version = 1;
    it9.commands = {golden::add_texture_rect(true, 11, false, false, {0.0f, 0.0f, 16.0f, 16.0f})};
    s.items.push_back(it9);
    s.canvases.mut(0) = golden::root_canvas({1, 2, 3, 4, 5, 8, 9});
  }
  if (n >= 8) {
    s.textures.mut(6).variants = {block_variant(kHashDxt5x4, 122, "DXT5"), uastc_variant(kHashKtx4, 209)};
    s.textures.mut(10).variants = {block_variant(kHashDxt5x16m, 476, "DXT5"),
                               uastc_variant(kHashKtx16, 593)};
    s.textures.mut(5).version = 3;
    s.textures.mut(5).hash = golden::kHashA1;
    s.textures.mut(5).variants.clear();
    TextureEntry pending;
    pending.id = 12;
    pending.kind = TextureKind::Image;
    pending.status = TextureStatus::Unsupported;
    pending.has_reason = true;
    pending.reason = TextureReason::DeliveryPending;
    pending.version = 1;
    pending.width = 4;
    pending.height = 4;
    s.textures.push_back(pending);
  }
  return s;
}

Session delivery_session(Encoding encoding, const std::string &stream_id, const std::string &session_id,
                 Delivery delivery) {
  Session session = golden::golden_session_v6(encoding, stream_id, session_id, delivery);
  session.version = ProtocolVersion::V24;
  session.resources.permitted_formats = {"L8",   "LA8",  "R8",   "RG8",   "RGB8", "RGBA8",
                                         "RF",   "RGF",  "RGBF", "RGBAF", "RH",   "RGH",
                                         "RGBH", "RGBAH"};
  session.resources.decode = TextureDecode::Engine;
  session.resources.texture_delivery.mode = "basis-uastc";
  session.resources.texture_delivery.has_encoder = true;
  session.resources.texture_delivery.encoder = "basisu-1.60";
  session.adoption.present = true;
  session.adoption.frame = 12;
  return session;
}


// --------------------------------------------------------------------------- /10's two states

CanvasGroupState group(CanvasGroupMode mode, float clear_margin = 5.0f, bool fit_empty = false,
                       float fit_margin = 0.0f, bool blur_mipmaps = false) {
  CanvasGroupState g;
  g.mode = mode;
  g.clear_margin = clear_margin;
  g.fit_empty = fit_empty;
  g.fit_margin = fit_margin;
  g.blur_mipmaps = blur_mipmaps;
  return g;
}

ItemState bb_item(std::uint32_t id, ParentRef parent, std::vector<std::uint32_t> children, float x,
                  std::int32_t draw_index, std::vector<Command> commands) {
  ItemState it;
  it.id = id;
  it.parent = parent;
  it.children = std::move(children);
  it.xform = {1.0f, 0.0f, 0.0f, 1.0f, x, 64.0f};
  it.draw_index = draw_index;
  it.content_version = 1;
  it.commands = std::move(commands);
  return it;
}

ItemState *find(Snapshot &s, std::uint32_t id) {
  for (std::size_t i = 0; i < s.items.size(); ++i) {
    if (s.items[i].id == id) {
      return &s.items.mut(i);
    }
  }
  return nullptr;
}

// delivery_state()/backbuffer_state()).
Snapshot backbuffer_state(int n) {
  Snapshot s = delivery_state(n <= 8 ? n : 8);
  s.version = ProtocolVersion::V24;
  s.seq = static_cast<std::uint64_t>(n);
  s.frame = static_cast<std::uint64_t>(n);
  if (n <= 8) {
    return s;
  }
  ItemState owner = bb_item(10, ParentRef{ParentKind::Canvas, 1}, {11}, 0.0f, 8,
                            {golden::add_rect({0.0f, 0.0f, 32.0f, 32.0f}, {1.0f, 0.5f, 0.25f, 1.0f})});
  owner.canvas_group = group(CanvasGroupMode::ClipOnly);
  ItemState child = bb_item(11, ParentRef{ParentKind::Item, 10}, {}, 8.0f, 0,
                            {golden::add_rect({0.0f, 0.0f, 48.0f, 16.0f}, {0.25f, 0.5f, 1.0f, 1.0f})});
  child.canvas_group = group(CanvasGroupMode::ClipAndDraw);
  ItemState transparent = bb_item(12, ParentRef{ParentKind::Canvas, 1}, {}, 48.0f, 9, {});
  transparent.canvas_group = group(CanvasGroupMode::Transparent, 10.0f, true, 10.0f, true);
  ItemState rect_copy = bb_item(13, ParentRef{ParentKind::Canvas, 1}, {}, 96.0f, 10, {});
  rect_copy.copy_to_backbuffer = true;
  rect_copy.copy_to_backbuffer_rect = {-100.0f, -100.0f, 200.0f, 200.0f};
  ItemState full_copy = bb_item(14, ParentRef{ParentKind::Canvas, 1}, {}, 144.0f, 11,
                                {golden::add_rect({0.0f, 0.0f, 16.0f, 16.0f}, {0.5f, 1.0f, 0.5f, 1.0f})});
  full_copy.copy_to_backbuffer = true;
  full_copy.copy_to_backbuffer_rect = kZeroRect;
  s.items.push_back(owner);
  s.items.push_back(child);
  s.items.push_back(transparent);
  s.items.push_back(rect_copy);
  s.items.push_back(full_copy);
  s.canvases.mut(0) = golden::root_canvas({1, 2, 3, 4, 5, 8, 9, 10, 12, 13, 14});
  if (n >= 10) {
    find(s, 12)->canvas_group.fit_margin = 20.0f;
    ItemState *o = find(s, 10);
    o->canvas_group = CanvasGroupState();
    o->children.clear();
    ItemState *c = find(s, 13);
    c->copy_to_backbuffer = false;
    c->copy_to_backbuffer_rect = kZeroRect;
    ItemState *cleared = find(s, 14);
    cleared->content_version = 2;
    cleared->commands.clear();
    s.items.erase_if([](const ItemState &it) { return it.id == 11; });
  }
  return s;
}

// neither method is unobserved.
Session backbuffer_session(Encoding encoding, const std::string &stream_id, const std::string &session_id,
                  Delivery delivery) {
  Session session = delivery_session(encoding, stream_id, session_id, delivery);
  session.version = ProtocolVersion::V24;
  session.capture.hooks_planned.push_back("canvas_item_set_copy_to_backbuffer");
  session.capture.hooks_planned.push_back("canvas_item_set_canvas_group_mode");
  for (const char *name :
       {"canvas_item_set_canvas_group_mode", "canvas_item_set_copy_to_backbuffer"}) {
    auto &list = session.features.unobserved;
    const auto it = std::find(list.begin(), list.end(), name);
    check(it != list.end(), "the scene declares both setters unobserved");
    if (it != list.end()) {
      list.erase(it);
    }
  }
  return session;
}

// --------------------------------------------------------------------------- /11's six states

std::vector<std::uint8_t> body_of(const std::vector<std::uint8_t> &payload) {
  if (payload.size() < 12) {
    return {};
  }
  const std::size_t meta_len = static_cast<std::size_t>(payload[8]) |
                               (static_cast<std::size_t>(payload[9]) << 8) |
                               (static_cast<std::size_t>(payload[10]) << 16) |
                               (static_cast<std::size_t>(payload[11]) << 24);
  if (12 + meta_len > payload.size()) {
    return {};
  }
  return std::vector<std::uint8_t>(payload.begin() + static_cast<long>(12 + meta_len),
                                   payload.end());
}

std::shared_ptr<const std::vector<std::uint8_t>> load_body(const std::string &path, bool grm) {
  const std::vector<std::uint8_t> bytes = read_file(path);
  check(!bytes.empty(), (path + " is readable").c_str());
  return std::make_shared<const std::vector<std::uint8_t>>(grm ? body_of(bytes) : bytes);
}

struct Bodies {
  std::shared_ptr<const std::vector<std::uint8_t>> mesh1_dyn, mesh1_tri, mesh2_tri, mesh2_v1,
      mesh2_v2;
};

const Bodies &bodies() {
  static const Bodies b = [] {
    Bodies out;
    const std::string dynamic = std::string(GRC_GOLDEN24_DIR) + "/dynamic/";
    out.mesh1_dyn = load_body(dynamic + "mesh1-dyn.body", false);
    out.mesh1_tri = load_body(dynamic + "mesh1-tri.body", false);
    out.mesh2_tri = load_body(dynamic + "mesh2-tri.body", false);
    out.mesh2_v1 = load_body(payload_path(golden::kHashMesh2V1, ".grm"), true);
    out.mesh2_v2 = load_body(payload_path(golden::kHashMesh2V2, ".grm"), true);
    return out;
  }();
  return b;
}

// make_golden.py dynamic_surface(): no hash, payload_bytes the body's length.
MeshSurface dynamic_surface(const std::shared_ptr<const std::vector<std::uint8_t>> &body,
                            std::int64_t format, std::int32_t vertex_count,
                            std::int32_t index_count) {
  MeshSurface s = golden::mesh_surface("", body->size(), Primitive::Triangles, format, vertex_count,
                                       index_count);
  s.body = body;
  return s;
}

constexpr std::int64_t kMesh1TriFormat = golden::kArrayFormatTexUv | golden::kArrayFlagUse2dVertices;

MeshEntry *find_mesh(Snapshot &s, std::uint32_t id) {
  for (MeshEntry &m : s.meshes.mut_refs()) {
    if (m.id == id) {
      return &m;
    }
  }
  return nullptr;
}

TextureEntry *find_texture(Snapshot &s, std::uint32_t id) {
  for (TextureEntry &t : s.textures.mut_refs()) {
    if (t.id == id) {
      return &t;
    }
  }
  return nullptr;
}

// --------------------------------------------------------------------------- PM1's five states

// make_golden.py mm1_buffer(s, n): colors and custom, stride 16.
std::shared_ptr<const std::vector<float>> mm1_buffer(int s, int n) {
  auto out = std::make_shared<std::vector<float>>();
  for (int i = 0; i < n; ++i) {
    const float fi = static_cast<float>(i);
    const float fs = static_cast<float>(s);
    for (float v : {1.0f, 0.0f, 0.0f, 10.0f * fi + fs, 0.0f, 1.0f, 0.0f, 5.0f * fi + 0.5f,
                    0.25f * (fi + 1.0f), 0.5f, 0.75f, 1.0f, fs, fi, 0.5f, 0.125f}) {
      out->push_back(v);
    }
  }
  return out;
}

// make_golden.py mm2_buffer(s, n): transforms only, stride 8.
std::shared_ptr<const std::vector<float>> mm2_buffer(int s, int n) {
  auto out = std::make_shared<std::vector<float>>();
  for (int i = 0; i < n; ++i) {
    const float fi = static_cast<float>(i);
    for (float v : {2.0f, 0.0f, 0.0f, 32.0f + 16.0f * fi, 0.0f, 2.0f, 0.0f,
                    static_cast<float>(s) + 0.5f * fi}) {
      out->push_back(v);
    }
  }
  return out;
}

Command add_multimesh(std::uint32_t id, bool has_tex = false, std::uint32_t tex = 0) {
  Command c;
  c.kind = CommandKind::AddMultimesh;
  c.multimesh = id;
  c.has_tex = has_tex;
  c.tex = tex;
  return c;
}

MultimeshEntry multimesh(std::uint32_t id, std::uint64_t version, std::int32_t instances,
                         bool colors, bool custom,
                         std::shared_ptr<const std::vector<float>> buffer, std::uint64_t serial) {
  MultimeshEntry m;
  m.id = id;
  m.version = version;
  m.instances = instances;
  m.colors = colors;
  m.custom = custom;
  m.buffer = std::move(buffer);
  m.buffer_serial = serial;
  return m;
}

MultimeshEntry *find_mm(Snapshot &s, std::uint32_t id) {
  for (MultimeshEntry &m : s.multimeshes) {
    if (m.id == id) {
      return &m;
    }
  }
  return nullptr;
}

UnsupportedRef mm_ref(std::uint32_t item, UnsupportedReason reason) {
  UnsupportedRef u;
  u.op = "canvas_item_add_multimesh";
  u.has_item = true;
  u.item = item;
  u.reason = reason;
  return u;
}

// make_golden.py state17() ... state21() on top of state 16. Buffer serials move exactly where
// make_golden.py's buffers change (multimesh 1 at 18 and 19; multimesh 2 never).
void add_multimesh_states(Snapshot *state, int n) {
  Snapshot &s = *state;
  MultimeshEntry mm1 = multimesh(1, 4, 3, true, true, mm1_buffer(17, 3), 1);
  mm1.has_mesh = true;
  mm1.mesh = 1;
  MultimeshEntry mm2 = multimesh(2, 5, 2, false, false, mm2_buffer(17, 2), 1);
  mm2.visible = 1;
  mm2.custom_aabb = {-4.0f, -4.0f, 0.0f, 72.0f, 40.0f, 0.0f};
  MultimeshEntry mm3 = multimesh(3, 2, 4, false, false, nullptr, 0);
  mm3.status = MultimeshStatus::Unsupported;
  mm3.has_reason = true;
  mm3.reason = MultimeshReason::Multimesh3d;
  mm3.format = MultimeshFormat::ThreeD;
  s.multimeshes = {mm1, mm2, mm3};
  s.items.push_back(bb_item(16, ParentRef{ParentKind::Canvas, 1}, {}, 192.0f, 12,
                            {add_multimesh(1, true, 1), add_multimesh(2), add_multimesh(3)}));
  s.items.push_back(bb_item(17, ParentRef{ParentKind::Canvas, 1}, {}, 208.0f, 13,
                            {golden::unsupported_cmd("canvas_item_add_multimesh",
                                                     UnsupportedCmdReason::UnknownMultimesh)}));
  s.canvases.mut(0) = golden::root_canvas({1, 2, 3, 4, 5, 8, 9, 10, 12, 13, 14, 16, 17});
  s.unsupported.push_back(mm_ref(16, UnsupportedReason::UnsupportedMultimesh));
  s.unsupported.push_back(mm_ref(17, UnsupportedReason::UnknownMultimesh));
  if (n >= 18) {
    // 18: multimesh 1's buffer moves; multimesh 2's custom AABB moves over equal floats.
    MultimeshEntry *m1 = find_mm(s, 1);
    m1->version = 5;
    m1->buffer = mm1_buffer(18, 3);
    m1->buffer_serial = 2;
    MultimeshEntry *m2 = find_mm(s, 2);
    m2->version = 6;
    m2->custom_aabb = {-8.0f, -8.0f, 0.0f, 80.0f, 48.0f, 0.0f};
  }
  if (n >= 19) {
    // 19: multimesh 1 re-allocated to five instances; multimesh 3 freed (a tombstone, still named).
    MultimeshEntry *m1 = find_mm(s, 1);
    m1->version = 7;
    m1->instances = 5;
    m1->buffer = mm1_buffer(19, 5);
    m1->buffer_serial = 3;
    MultimeshEntry freed;
    freed.id = 3;
    freed.status = MultimeshStatus::Freed;
    freed.version = 3;
    *find_mm(s, 3) = freed;
    s.unsupported.erase(s.unsupported.end() - 2);  // item 16's unsupported-multimesh entry
  }
  if (n >= 20) {
    // 20 (and 21, unchanged): item 16 draws multimesh 1 only; multimeshes 2 and 3 leave.
    s.multimeshes.erase(s.multimeshes.begin() + 1, s.multimeshes.end());
    ItemState *it = find(s, 16);
    it->content_version = 2;
    it->commands = {add_multimesh(1, true, 1)};
  }
}

// dynamic_state() ... state21()). Content serials move exactly where make_golden.py's bodies change.
Snapshot dynamic_state(int n) {
  Snapshot s = backbuffer_state(n <= 10 ? n : 10);
  s.version = ProtocolVersion::V24;
  s.seq = static_cast<std::uint64_t>(n);
  s.frame = static_cast<std::uint64_t>(n);
  if (n <= 10) {
    return s;
  }
  const Bodies &b = bodies();
  const Snapshot ten = backbuffer_state(10);
  // 11: mesh 1 turns dynamic with new bytes; mesh 2 is new, dynamic, two surfaces; item 15 draws it.
  MeshEntry *m1 = find_mesh(s, 1);
  m1->version = 3;
  m1->surfaces = {dynamic_surface(b.mesh1_dyn, golden::kMesh1SurfaceBFormat, 4, 6)};
  m1->dynamic = true;
  m1->content_serial = 1;
  MeshEntry m2 = golden::mesh_entry(
      MeshStatus::Ok, 1,
      {dynamic_surface(b.mesh2_v1, golden::kMesh2SurfaceFormat, 4, 6),
       dynamic_surface(b.mesh2_tri, golden::kMesh1SurfaceAFormat, 3, 0)});
  m2.id = 2;
  m2.dynamic = true;
  m2.content_serial = 1;
  s.meshes.push_back(m2);
  s.items.push_back(bb_item(15, ParentRef{ParentKind::Canvas, 1}, {}, 192.0f, 12,
                            {golden::add_mesh(2, kIdentityXform)}));
  s.canvases.mut(0) = golden::root_canvas({1, 2, 3, 4, 5, 8, 9, 10, 12, 13, 14, 15});
  if (n >= 12) {
    // 12: mesh 1's custom AABB changes with equal bytes; texture 5's hash F leaves.
    m1 = find_mesh(s, 1);
    m1->version = 4;
    m1->custom_aabb = {0.0f, 0.0f, 0.0f, 32.0f, 32.0f, 0.0f};
    TextureEntry *t5 = find_texture(s, 5);
    t5->version = 2;
    t5->hash = golden::kHashA2;
    t5->format = "RGBA8";
    t5->width = 16;
    t5->height = 16;
    t5->payload_bytes = 1135;
  }
  if (n >= 13) {
    // 13: F returns; mesh 2's first surface gets new bytes of the same shape.
    Snapshot ten_copy = ten;
    TextureEntry t5 = *find_texture(ten_copy, 5);
    t5.version = 3;
    *find_texture(s, 5) = t5;
    MeshEntry *mesh2 = find_mesh(s, 2);
    mesh2->version = 2;
    mesh2->surfaces = {dynamic_surface(b.mesh2_v2, golden::kMesh2SurfaceFormat, 4, 6),
                       dynamic_surface(b.mesh2_tri, golden::kMesh1SurfaceAFormat, 3, 0)};
    mesh2->content_serial = 2;
  }
  if (n >= 14) {
    // 14: mesh 1's shape changes; item 15 draws the unsupported texture 3 too.
    m1 = find_mesh(s, 1);
    m1->version = 5;
    m1->surfaces = {dynamic_surface(b.mesh1_tri, kMesh1TriFormat, 3, 0)};
    m1->content_serial = 2;
    ItemState *it = find(s, 15);
    it->content_version = 2;
    it->commands = {golden::add_mesh(2, kIdentityXform),
                    golden::add_texture_rect(true, 3, false, false, {0.0f, 0.0f, 4.0f, 4.0f})};
    UnsupportedRef u;
    u.op = "canvas_item_add_texture_rect";
    u.has_item = true;
    u.item = 15;
    u.reason = UnsupportedReason::UnsupportedTexture;
    s.unsupported.push_back(u);
  }
  if (n >= 15) {
    // 15 (and 16, unchanged): mesh 2 freed, item 15 removed, restore the unsupported list.
    MeshEntry freed = golden::mesh_entry(MeshStatus::Freed, 3);
    freed.id = 2;
    *find_mesh(s, 2) = freed;
    s.items.erase_if([](const ItemState &it) { return it.id == 15; });
    s.canvases.mut(0) = golden::root_canvas({1, 2, 3, 4, 5, 8, 9, 10, 12, 13, 14});
    s.unsupported = ten.unsupported;
  }
  if (n >= 17) {
    add_multimesh_states(&s, n);
  }
  if (n >= 22) {
    // UIT (make_golden.py state22()/state23()): item 18, a child of item 16, with
    // use_identity_transform true; at 23 it turns false (the key absent), nothing else.
    find(s, 16)->children = {18};
    ItemState it = bb_item(18, ParentRef{ParentKind::Item, 16}, {}, 8.0f, 0,
                           {golden::add_rect({0.0f, 0.0f, 8.0f, 8.0f}, {1.0f, 0.25f, 0.5f, 1.0f})});
    it.use_identity_transform = n == 22;
    s.items.push_back(it);
  }
  return s;
}

Session dynamic_session(Encoding encoding, const std::string &stream_id, const std::string &session_id,
                  Delivery delivery) {
  Session session = backbuffer_session(encoding, stream_id, session_id, delivery);
  session.version = ProtocolVersion::V24;
  observe_multimesh_features(&session.features);  // PM1 rule 8
  return session;
}

// make_golden.py HASH_PPM / len(PPM_PAYLOAD) (index.json "shader_payloads").
const std::string kHashPpm = "477a6be52f0d151257c48e814014c6dc0f0bfa4270151ed25322c44d18dda5c6";
constexpr std::uint64_t kPpmBytes = 486;
// make_golden.py xform3(): basis.rows[0..2] (xyz each), then origin.
std::vector<float> xform3(float ox, float oy, float oz, float dx = 1.0f, float dy = 1.0f,
                          float dz = 1.0f) {
  return {dx, 0.0f, 0.0f, 0.0f, dy, 0.0f, 0.0f, 0.0f, dz, ox, oy, oz};
}

// make_golden.py pt_floats() with its defaults.
struct PtFloats {
  float amount_ratio = 1.0f, lifetime = 1.0f, pre_process_time = 0.0f, explosiveness = 0.0f,
        randomness = 0.0f, speed_scale = 1.0f, collision_base_size = 1.0f, trail_length = 0.0f,
        interp_to_end = 0.0f, request_process_time = 0.0f;
  std::vector<float> custom_aabb = {-4.0f, -4.0f, -4.0f, 8.0f, 8.0f, 8.0f};
  std::vector<float> emission_transform = xform3(0.0f, 0.0f, 0.0f);
  std::vector<float> emitter_velocity = {0.0f, 0.0f, 0.0f};
  std::vector<std::vector<float>> trail_poses;

  std::shared_ptr<const std::vector<float>> build() const {
    auto out = std::make_shared<std::vector<float>>(std::vector<float>{
        amount_ratio, lifetime, pre_process_time, explosiveness, randomness, speed_scale,
        collision_base_size, trail_length, interp_to_end, request_process_time});
    out->insert(out->end(), custom_aabb.begin(), custom_aabb.end());
    out->insert(out->end(), emission_transform.begin(), emission_transform.end());
    out->insert(out->end(), emitter_velocity.begin(), emitter_velocity.end());
    for (const std::vector<float> &pose : trail_poses) {
      out->insert(out->end(), pose.begin(), pose.end());
    }
    return out;
  }
};

Command add_particles(std::uint32_t id, bool has_tex = false, std::uint32_t tex = 0) {
  Command c;
  c.kind = CommandKind::AddParticles;
  c.particles = id;
  c.has_tex = has_tex;
  c.tex = tex;
  return c;
}

UnsupportedRef pt_ref(std::uint32_t item, UnsupportedReason reason) {
  UnsupportedRef u;
  u.op = "canvas_item_add_particles";
  u.has_item = true;
  u.item = item;
  u.reason = reason;
  return u;
}

ParticlesEntry *find_pt(Snapshot &s, std::uint32_t id) {
  for (ParticlesEntry &p : s.particles) {
    if (p.id == id) {
      return &p;
    }
  }
  return nullptr;
}

// make_golden.py _sorted_unsupported(): by (item, op).
void sort_unsupported(Snapshot *s) {
  std::stable_sort(s->unsupported.begin(), s->unsupported.end(),
                   [](const UnsupportedRef &a, const UnsupportedRef &b) {
                     if (a.item != b.item) {
                       return a.item < b.item;
                     }
                     return a.op < b.op;
                   });
}

ShaderEntry ppm_shader() {
  ShaderEntry s = golden::shader_entry(ShaderStatus::Ok, 1, kHashPpm, kPpmBytes);
  s.id = 2;
  s.mode = ShaderMode::Particles;
  s.has_ppm = true;
  s.ppm.emission_shape = 3;   // box
  s.ppm.textures = 1u << 8;   // PARAM_SCALE
  s.ppm.color_ramp = true;
  return s;
}

MaterialEntry ppm_material() {
  MaterialEntry m = golden::material_entry(
      MaterialStatus::Ok, 1, true, 2,
      {golden::make_param("color_ramp", VariantType::Rid, {}, 1, true, 2),
       golden::make_param("emission_box_extents", VariantType::Vector3, {8.0, 8.0, 0.0}),
       golden::make_param("scale_curve", VariantType::Rid, {}, 1, true, 1)});
  m.id = 2;
  return m;
}

PtFloats e1_floats22() {
  PtFloats f;
  f.lifetime = 2.0f;
  f.explosiveness = 0.25f;
  f.randomness = 0.5f;
  f.custom_aabb = {-64.0f, -64.0f, 0.0f, 128.0f, 128.0f, 0.0f};
  return f;
}

PtFloats e2_floats(float origin_x) {
  PtFloats f;
  f.lifetime = 0.5f;
  f.emission_transform = xform3(origin_x, 50.0f, 0.0f);
  f.emitter_velocity = {4.0f, 0.0f, 0.0f};
  return f;
}

ParticleEmit make_emit(std::uint32_t particles, std::uint64_t restarts, std::uint32_t flags,
                       const std::vector<float> &transform, std::vector<float> velocity,
                       std::vector<float> color, std::vector<float> custom) {
  ParticleEmit e;
  e.particles = particles;
  e.restarts = restarts;
  e.flags = flags;
  std::vector<float> all = transform;
  all.insert(all.end(), velocity.begin(), velocity.end());
  all.insert(all.end(), color.begin(), color.end());
  all.insert(all.end(), custom.begin(), custom.end());
  std::copy(all.begin(), all.end(), e.floats.begin());
  return e;
}

// State 23's emits, the only chunk of the golden emit log (frame 23).
std::shared_ptr<const EmitTail> golden_tail() {
  auto chunk = std::make_shared<EmitChunk>();
  chunk->frame = 23;
  chunk->emits = {
      make_emit(1, 1, 5, xform3(8.0f, 4.0f, 0.0f), {0.0f, -16.0f, 0.0f}, {1.0f, 1.0f, 1.0f, 1.0f},
                {0.0f, 0.0f, 0.0f, 0.0f}),
      make_emit(1, 1, 31, xform3(-8.0f, 4.0f, 0.0f, 2.0f, 2.0f, 1.0f), {0.0f, -32.0f, 0.0f},
                {1.0f, 0.5f, 0.25f, 1.0f}, {0.5f, 0.0f, 0.0f, 1.0f})};
  auto tail = std::make_shared<EmitTail>();
  tail->push_back(chunk);
  return tail;
}

Snapshot scene_state(int n) {
  Snapshot s = dynamic_state(n <= 21 ? n : 21);
  s.version = ProtocolVersion::V24;
  s.seq = static_cast<std::uint64_t>(n);
  s.frame = static_cast<std::uint64_t>(n);
  if (n <= 21) {
    return s;
  }
  // 22: shader 2, material 2, emitters 1 and 2, items 18 and 19.
  s.shaders.push_back(ppm_shader());
  s.materials.push_back(ppm_material());
  ParticlesEntry e1;
  e1.id = 1;
  e1.version = 14;
  e1.mode_2d = true;
  e1.emitting = true;
  e1.amount = 8;
  e1.fixed_fps = 30;
  e1.local = true;
  e1.seed = 1234;
  e1.process_material = 2;
  e1.draw_passes = {1};
  e1.floats = e1_floats22().build();
  ParticlesEntry e2;
  e2.id = 2;
  e2.version = 9;
  e2.mode_2d = true;
  e2.emitting = true;
  e2.amount = 4;
  e2.process_material = 2;
  e2.draw_passes = {0};
  e2.subemitter = 1;
  e2.floats = e2_floats(100.0f).build();
  s.particles = {e1, e2};
  s.items.push_back(bb_item(18, ParentRef{ParentKind::Canvas, 1}, {}, 224.0f, 14,
                            {add_particles(1, true, 1), add_particles(2)}));
  s.items.push_back(bb_item(19, ParentRef{ParentKind::Canvas, 1}, {}, 240.0f, 15,
                            {golden::unsupported_cmd("canvas_item_add_particles",
                                                     UnsupportedCmdReason::UnknownParticles)}));
  s.canvases.mut(0) = golden::root_canvas({1, 2, 3, 4, 5, 8, 9, 10, 12, 13, 14, 16, 17, 18, 19});
  s.unsupported.push_back(pt_ref(19, UnsupportedReason::UnknownParticles));
  sort_unsupported(&s);
  if (n >= 23) {
    // 23: emitter 2's emission origin moves; emitter 1 re-seeds, restarts and emits twice.
    ParticlesEntry *p2 = find_pt(s, 2);
    p2->version = 10;
    p2->floats = e2_floats(104.0f).build();
    ParticlesEntry *p1 = find_pt(s, 1);
    p1->version = 18;
    p1->seed = 4321;
    p1->restarts = 1;
    p1->emits = 2;
    s.emit_tail = golden_tail();
  }
  if (n >= 24) {
    // 24: emitter 1 gets trails (2 poses); emitter 3 (particles-3d) is new and drawn.
    ParticlesEntry *p1 = find_pt(s, 1);
    p1->version = 20;
    p1->trails = true;
    p1->trail_poses = 2;
    PtFloats f = e1_floats22();
    f.trail_length = 0.5f;
    f.trail_poses = {xform3(0.0f, 0.0f, 0.0f), xform3(0.0f, -4.0f, 0.0f)};
    p1->floats = f.build();
    ParticlesEntry e3;
    e3.id = 3;
    e3.status = ParticlesStatus::Unsupported;
    e3.has_reason = true;
    e3.reason = ParticlesReason::Particles3d;
    e3.version = 3;
    e3.emitting = true;
    e3.amount = 4;
    e3.floats = PtFloats().build();
    s.particles.push_back(e3);
    ItemState *it = find(s, 18);
    it->content_version = 2;
    it->commands = {add_particles(1, true, 1), add_particles(2), add_particles(3)};
    s.unsupported.push_back(pt_ref(18, UnsupportedReason::UnsupportedParticles));
    sort_unsupported(&s);
  }
  if (n >= 25) {
    // 25: emitter 3 freed while drawn (a tombstone); nothing names emitter 2 any more.
    ParticlesEntry *p3 = find_pt(s, 3);
    p3->status = ParticlesStatus::Freed;
    p3->has_reason = false;
    p3->version = 4;
    p3->process_material = 0;
    p3->draw_passes.clear();
    p3->subemitter = 0;
    p3->floats.reset();
    s.particles.erase(s.particles.begin() + 1);  // emitter 2
    ItemState *it = find(s, 18);
    it->content_version = 3;
    it->commands = {add_particles(1, true, 1), add_particles(3)};
    s.unsupported.erase(std::remove_if(s.unsupported.begin(), s.unsupported.end(),
                                       [](const UnsupportedRef &u) {
                                         return u.item == 18 &&
                                                u.op == "canvas_item_add_particles";
                                       }),
                        s.unsupported.end());
  }
  return s;
}

Session scene_session(Encoding encoding, const std::string &stream_id, const std::string &session_id,
                  Delivery delivery) {
  Session session = dynamic_session(encoding, stream_id, session_id, delivery);
  session.version = ProtocolVersion::V24;
  observe_particles_features(&session.features);
  return session;
}

constexpr std::uint32_t kNanQuiet = 0x7FC00000u;
constexpr std::uint32_t kNanPayload = 0xFFC00001u;
constexpr std::uint32_t kNegZero = 0x80000000u;
constexpr std::int64_t kArrayFormatBones = 1 << 10;
constexpr std::int64_t kArrayFormatWeights = 1 << 11;
constexpr std::int64_t kQuadFormat = golden::kArrayFormatColor | golden::kArrayFormatTexUv |
                                     golden::kArrayFormatIndex | golden::kArrayFlagUse2dVertices;
constexpr std::int64_t kTriFormat = golden::kArrayFormatTexUv | golden::kArrayFlagUse2dVertices;
constexpr std::int64_t kSkinFormat = golden::kArrayFormatTexUv | kArrayFormatBones |
                                     kArrayFormatWeights | golden::kArrayFormatIndex |
                                     golden::kArrayFlagUse2dVertices;

std::uint32_t f32_word(float v) {
  std::uint32_t w = 0;
  std::memcpy(&w, &v, 4);
  return w;
}

void put32(Bytes *out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out->push_back(static_cast<std::uint8_t>(value >> (8 * i)));
  }
}

struct BodyWriter {
  std::vector<std::uint8_t> out;
  void w32(std::uint32_t v) { put32(&out, v); }
  void f(float v) { w32(f32_word(v)); }
  void u16(std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
  }
  // build_mesh_payload()'s 40-byte geometry block: the AABB, then uv_scale [1, 1, 0, 0].
  void geometry(std::array<float, 6> aabb) {
    for (float v : aabb) {
      f(v);
    }
    for (float v : {1.0f, 1.0f, 0.0f, 0.0f}) {
      f(v);
    }
  }
  std::shared_ptr<const std::vector<std::uint8_t>> done() {
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(out));
  }
};

// make_golden.py _mesh1_quad().
MeshSurface mesh1_quad(float b, float y, std::array<std::uint8_t, 4> colour) {
  BodyWriter w;
  w.geometry({b, y, 0.0f, 16.0f, 16.0f, 0.0f});
  for (const auto &[x, yy] : std::vector<std::pair<float, float>>{
           {b, y}, {b + 16.0f, y}, {b + 16.0f, y + 16.0f}, {b, y + 16.0f}}) {
    w.f(x);
    w.f(yy);
  }
  for (const auto &[u, v] :
       std::vector<std::pair<float, float>>{{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}}) {
    w.out.insert(w.out.end(), colour.begin(), colour.end());
    w.f(u);
    w.f(v);
  }
  for (std::uint16_t i : {0, 1, 2, 0, 2, 3}) {
    w.u16(i);
  }
  return dynamic_surface(w.done(), kQuadFormat, 4, 6);
}

// make_golden.py _mesh1_tri().
MeshSurface mesh1_tri(float b) {
  BodyWriter w;
  w.geometry({b, 0.0f, 0.0f, 16.0f, 16.0f, 0.0f});
  for (float v : {b, 0.0f, b + 16.0f, 0.0f, b, 16.0f}) {
    w.f(v);
  }
  for (float v : {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f}) {
    w.f(v);
  }
  return dynamic_surface(w.done(), kTriFormat, 3, 0);
}

// make_golden.py _m2_positions().
std::vector<std::uint32_t> m2_positions(int s) {
  if (s == 1) {
    return {f32_word(0.0f), f32_word(0.0f), f32_word(32.0f),
            f32_word(0.0f), f32_word(0.0f), f32_word(32.0f)};
  }
  const std::map<int, float> x1 = {{2, 34.0f}, {3, 36.0f}, {4, 38.0f},
                                   {5, 38.0f}, {6, 40.0f}, {7, 42.0f}};
  return {kNanQuiet, kNegZero, f32_word(x1.at(s)), f32_word(0.0f), kNanPayload, f32_word(32.0f)};
}

// make_golden.py _mesh2_skin(): bones and weights (16 skin bytes a vertex).
MeshSurface mesh2_skin(const std::vector<std::uint32_t> &positions, int bones) {
  BodyWriter w;
  w.geometry({0.0f, 0.0f, 0.0f, 32.0f, 32.0f, 0.0f});
  for (std::uint32_t p : positions) {
    w.w32(p);
  }
  for (float v : {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f}) {
    w.f(v);
  }
  for (int k = 0; k < 3; ++k) {
    for (int v : {bones + k, 0, 0, 0, 65535, 0, 0, 0}) {
      w.u16(static_cast<std::uint16_t>(v));
    }
  }
  for (std::uint16_t i : {0, 1, 2}) {
    w.u16(i);
  }
  return dynamic_surface(w.done(), kSkinFormat, 3, 3);
}

const std::map<int, float> kM1B = {{1, 1.25f}, {2, 1.5f}, {3, 1.75f}, {4, 2.0f}, {5, 2.25f},
                                   {6, 2.5f},  {7, 3.0f}, {8, 3.5f},  {9, 4.0f}, {10, 4.0f}};
const std::map<int, int> kMm1N = {{1, 2}, {2, 2}, {3, 3}, {4, 3}, {5, 3},
                                  {6, 3}, {7, 3}, {8, 3}, {9, 3}, {10, 3}};
const std::map<int, int> kMm1S = {{1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5},
                                  {6, 5}, {7, 7}, {8, 8}, {9, 9}, {10, 10}};

// make_golden.py predict_states()[s - 1]. Content and buffer serials move exactly where the
// bodies and buffers change (mesh 1 not at 10, mesh 2 not at 5, multimesh 1 not at 6).
Snapshot predict_state(int s) {
  Snapshot st;
  st.version = ProtocolVersion::V24;
  st.seq = static_cast<std::uint64_t>(s);
  st.frame = static_cast<std::uint64_t>(s);
  MeshSurface m1_surface;
  if (s <= 3) {
    const std::array<std::uint8_t, 4> colour =
        s == 1 ? std::array<std::uint8_t, 4>{255, 102, 0, 255}
               : std::array<std::uint8_t, 4>{255, 103, 0, 255};
    m1_surface = mesh1_quad(kM1B.at(s), 0.5f - 0.25f * static_cast<float>(s), colour);
  } else {
    m1_surface = mesh1_tri(kM1B.at(s));
  }
  MeshEntry m1 = golden::mesh_entry(MeshStatus::Ok, static_cast<std::uint64_t>(s), {m1_surface});
  m1.id = 1;
  m1.dynamic = true;
  m1.content_serial = static_cast<std::uint64_t>(s == 10 ? 9 : s);
  const float fs = static_cast<float>(s);
  m1.custom_aabb = {64.0f + 2.0f * fs, -(32.0f + fs), 0.0f, 16.0f + fs / 4.0f, 16.0f, 0.0f};
  st.meshes.push_back(m1);
  if (s <= 7) {
    const int m2_seq = s == 5 ? 4 : s;
    MeshEntry m2 = golden::mesh_entry(MeshStatus::Ok, static_cast<std::uint64_t>(m2_seq),
                                      {mesh2_skin(m2_positions(m2_seq), 3)});
    m2.id = 2;
    m2.dynamic = true;
    m2.content_serial = static_cast<std::uint64_t>(m2_seq);
    m2.custom_aabb = {0.0f, 0.0f, 0.0f, 32.0f, 32.0f, 0.0f};
    st.meshes.push_back(m2);
  }
  std::vector<Command> commands;
  for (const MeshEntry &m : st.meshes) {
    commands.push_back(golden::add_mesh(m.id, kIdentityXform));
  }
  commands.push_back(add_multimesh(1));
  const int s1 = kMm1S.at(s);
  st.multimeshes.push_back(multimesh(1, static_cast<std::uint64_t>(s1), kMm1N.at(s), true, true,
                                     mm1_buffer(s1, kMm1N.at(s)), static_cast<std::uint64_t>(s1)));
  if (s >= 8) {
    commands.push_back(add_multimesh(2));
    st.multimeshes.push_back(multimesh(2, static_cast<std::uint64_t>(s), 1, false, false,
                                       mm2_buffer(s, 1), static_cast<std::uint64_t>(s)));
  }
  ItemState item = bb_item(1, ParentRef{ParentKind::Canvas, 1}, {}, 0.0f, 0, commands);
  item.content_version = s < 8 ? 1 : 2;
  st.items.push_back(item);
  st.canvases.push_back(golden::root_canvas({1}));
  return st;
}


std::uint32_t u32(const std::uint8_t *p) {
  return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
         (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}

std::string metadata(const Bytes &record) {
  if (record.size() < 8 || u32(record.data() + 4) > record.size() - 8) {
    return {};
  }
  return std::string(reinterpret_cast<const char *>(record.data() + 8), u32(record.data() + 4));
}

bool is_transaction(const Bytes &record) {
  return metadata(record).starts_with(R"({"type":"transaction",)");
}

std::vector<Bytes> read_recording(const std::string &name) {
  const Bytes data = read_file(fixture(name));
  const Bytes header = magic(ProtocolVersion::V24);
  if (data.size() < header.size() || !std::equal(header.begin(), header.end(), data.begin())) {
    return {};
  }
  std::vector<Bytes> records{header};
  for (std::size_t offset = header.size(); offset < data.size();) {
    if (data.size() - offset < 8) {
      return {};
    }
    const std::size_t size = 4 + std::size_t(u32(data.data() + offset));
    if (size < 8 || size > data.size() - offset) {
      return {};
    }
    records.emplace_back(data.begin() + offset, data.begin() + offset + size);
    offset += size;
  }
  return records;
}

void compare_record(const Bytes &actual, const Bytes &expected, const std::string &label) {
  if (actual == expected) {
    ++checks;
    return;
  }
  const auto a = metadata(actual);
  const auto b = metadata(expected);
  const auto difference = std::mismatch(a.begin(), a.end(), b.begin(), b.end());
  std::fprintf(stderr, "  got %zu bytes, expected %zu\n  got %.140s\n  expected %.140s\n",
               actual.size(), expected.size(), a.c_str() + (difference.first - a.begin()),
               b.c_str() + (difference.second - b.begin()));
  check(false, label);
}

void compare_recording(const std::string &name, const std::vector<Bytes> &records) {
  const auto expected = read_recording(name);
  check(!expected.empty() && records.size() == expected.size(), name + " record count");
  for (std::size_t i = 0; i < std::min(records.size(), expected.size()); ++i) {
    compare_record(records[i], expected[i], name + " record " + std::to_string(i));
  }
}

Bytes read_payload(const PayloadName &payload) {
  for (const char *extension : {".grt", ".grm", ".grp", ".ktx2"}) {
    auto bytes = read_file(payload_path(payload.hash, extension));
    if (!bytes.empty()) {
      check(bytes.size() == payload.payload_bytes, payload.hash + " payload size");
      check(sha256_hex(bytes.data(), bytes.size()) == payload.hash, payload.hash + " payload hash");
      return bytes;
    }
  }
  check(false, payload.hash + " payload is readable");
  return {};
}

Session draw_session(Encoding encoding, const std::string &stream, const std::string &id,
                     Delivery delivery) {
  Session session = golden::golden_session_v6(encoding, stream, id, delivery);
  session.version = ProtocolVersion::V24;
  return session;
}

Snapshot mini_state(bool rect = true) {
  Snapshot state;
  state.version = ProtocolVersion::V24;
  state.seq = state.frame = 1;
  state.default_texture_filter = Filter::Nearest;
  state.default_texture_repeat = Repeat::Disabled;
  state.canvases = {golden::root_canvas({1})};
  ItemState item = bb_item(1, {ParentKind::Canvas, 1}, {}, 0.0f, 0, {});
  if (rect) {
    item.xform = kIdentityXform;
    item.commands = {golden::add_rect({0, 0, 4, 4}, {1, 1, 1, 1})};
  }
  state.items = {item};
  return state;
}

// Build complete recordings independently of the fixture parser. The reader must
// also recover the raw bytes originally produced by the ordinary transaction encoder.
void test_recording(const std::string &name, const Session &session,
                    const std::vector<Snapshot> &states, std::initializer_list<int> fulls = {},
                    bool stale = false, rs13::ZrSabotage sabotage = rs13::ZrSabotage::None) {
  rs13::Predictor writer, reader;
  writer.predict_stale = stale;
  writer.zr_overrun = sabotage == rs13::ZrSabotage::Overrun;
  writer.zr_short_run = sabotage == rs13::ZrSabotage::ShortRun;
  const bool check_round_trip = !stale && sabotage == rs13::ZrSabotage::None;
  RecordPlanner planner(ProtocolVersion::V24, {session.resources.inline_max_bytes, true});
  std::vector<Bytes> records{magic(ProtocolVersion::V24), encode_session(session)};
  const auto expected = read_recording(name);
  End end;
  end.transactions = states.size();
  end.reason = EndReason::Shutdown;
  end.stats.encode_ns_total = 250000;
  end.stats.snapshot_ns_total = 40000;
  const Snapshot *previous = nullptr;
  for (const Snapshot &state : states) {
    for (const PayloadName &name : planner.next(previous, state)) {
      auto body = read_payload(name);
      end.stats.resource_bytes += body.size();
      ++end.stats.resource_records;
      records.push_back(encode_resource({name.hash, std::move(body)}));
    }
    const bool full = fulls.size() == 0 || std::find(fulls.begin(), fulls.end(), state.seq) != fulls.end();
    end.stats.full_transactions += full;
    end.stats.patch_transactions += !full;
    Transaction tx = full ? make_full(state) : make_patch(*previous, state);
    // The draw fixtures serialize the unsupported list on every patch.
    if (!full && (name.starts_with("draw-") || name == "snap.rs24" ||
                  name == "rate-window2.rs24" || name == "unknown-items.rs24")) {
      tx.unsupported_as_base = false;
      tx.unsupported = state.unsupported;
    }
    const Bytes owning_plain = encode_transaction(tx);
    Bytes plain = owning_plain;
    if (!full) {
      TxMeta stamp;
      stamp.version = state.version;
      stamp.seq = state.seq;
      stamp.frame = state.frame;
      stamp.base_seq = previous->seq;
      auto formed = make_patch_for_encoding(*previous, state, stamp);
      formed.transaction.unsupported_as_base = tx.unsupported_as_base;
      formed.transaction.unsupported = tx.unsupported;
      plain = encode_transaction(formed);
      compare_record(plain, owning_plain, name + " borrowed patch " + std::to_string(state.seq));
    }
    Bytes wire;
    check(writer.encode(tx, plain, &wire) == rs13::Status::Ok, name + " predict");
    if (check_round_trip && records.size() < expected.size()) {
      Bytes decoded;
      const auto status = reader.decode(expected[records.size()], &decoded);
      const std::string label = name + " raw transaction " + std::to_string(state.seq);
      if (status == rs13::Status::Ok) {
        compare_record(plain, decoded, label);
      } else {
        check(false, label + " " + rs13::to_wire(status));
      }
    }
    records.push_back(std::move(wire));
    previous = &state;
  }
  end.stats.diff_ns_total = end.stats.patch_transactions ? 12345 : 0;
  end.stats.bytes_total = records.front().size();
  for (std::size_t i = 1; i < records.size(); ++i) {
    end.stats.bytes_total += records[i].size();
    end.stats.max_record_bytes = std::max<std::uint64_t>(end.stats.max_record_bytes, records[i].size());
  }
  records.push_back(encode_end(end));
  compare_recording(name, records);
}

const MeshEntry *patch_mesh(const Transaction &t, std::uint32_t id) {
  for (const MeshEntry &m : t.meshes) {
    if (m.id == id) {
      return &m;
    }
  }
  return nullptr;
}

bool held(const Transaction &t, std::uint32_t id) {
  return std::find(t.mesh_bodies_held.begin(), t.mesh_bodies_held.end(), id) !=
         t.mesh_bodies_held.end();
}

// make_patch()'s u8 rule over the golden states: the transition (11), equal bytes (12), a serial
// change (13), a shape change (14), a freed entry (15); and `unsupported_as_base`.
void test_patch_u8_rule() {
  const Transaction p11 = make_patch(scene_state(10), scene_state(11));
  check(patch_mesh(p11, 1) != nullptr && !held(p11, 1), "11: static to dynamic sends the bodies");
  check(patch_mesh(p11, 2) != nullptr && !held(p11, 2), "11: a new dynamic entry sends its bodies");
  const std::string t11 = metadata(encode_transaction(p11));
  check(t11.find("\"f\":0,\"u8\":0,\"surfaces\":[{\"hash\":null,\"payload_bytes\":116,") !=
            std::string::npos,
        "11: mesh 1 at u8 0 with a null hash and its body length");
  check(t11.find("\"u8\":116,\"surfaces\":[{\"hash\":null,") != std::string::npos,
        "11: mesh 2's bodies follow mesh 1's");
  check(t11.find("{\"name\":\"mesh_u8\",\"type\":\"u8\",\"count\":") != std::string::npos &&
            t11.find("{\"name\":\"mm_f32\",\"type\":\"f32\",\"count\":0}]") != std::string::npos,
        "11: mesh_u8 then an empty mm_f32 close the blocks");
  check(t11.find("\"unsupported\":null") != std::string::npos && p11.unsupported_as_base,
        "11: an unchanged unsupported list is null in a patch");
  const Transaction p12 = make_patch(scene_state(11), scene_state(12));
  check(patch_mesh(p12, 1) != nullptr && held(p12, 1), "12: an AABB change alone holds the bodies");
  check(metadata(encode_transaction(p12)).find("\"u8\":null,\"surfaces\":[{\"hash\":null,") !=
            std::string::npos,
        "12: u8 null on a dynamic entry");
  const Transaction p13 = make_patch(scene_state(12), scene_state(13));
  check(patch_mesh(p13, 1) == nullptr, "13: mesh 1 unchanged is not in the patch");
  check(patch_mesh(p13, 2) != nullptr && !held(p13, 2), "13: a serial change sends the bodies");
  Snapshot same_serial = scene_state(13);
  find_mesh(same_serial, 2)->content_serial = 1;
  Snapshot base12 = scene_state(12);
  const Transaction p13s = make_patch(base12, same_serial);
  check(patch_mesh(p13s, 2) != nullptr && held(p13s, 2),
        "a version move with the base's serial holds the bodies (the serial decides, not bytes)");
  find_mesh(same_serial, 2)->version = 1;
  check(patch_mesh(make_patch(base12, same_serial), 2) == nullptr,
        "an equal entry with an equal serial is not in the patch");
  Snapshot bumped = scene_state(12);
  bumped.seq = 13;
  find_mesh(bumped, 2)->content_serial = 7;
  check(patch_mesh(make_patch(base12, bumped), 2) != nullptr,
        "a serial change alone puts the entry in the patch");
  const Transaction p14 = make_patch(scene_state(13), scene_state(14));
  check(patch_mesh(p14, 1) != nullptr && !held(p14, 1), "14: a shape change sends the bodies");
  check(!p14.unsupported_as_base && metadata(encode_transaction(p14)).find("\"unsupported\":[") !=
                                       std::string::npos,
        "14: a changed unsupported list is complete");
  const Transaction p15 = make_patch(scene_state(14), scene_state(15));
  const MeshEntry *freed = patch_mesh(p15, 2);
  check(freed != nullptr && !held(p15, 2), "15: a freed entry is in the patch, nothing held");
  check(metadata(encode_transaction(p15)).find("\"f\":null,\"u8\":null,\"surfaces\":[]") !=
            std::string::npos,
        "15: a freed entry writes u8 null");
  check(make_full(scene_state(16)).mesh_bodies_held.empty() &&
            metadata(encode_transaction(make_full(scene_state(12)))).find("\"u8\":null,\"surfaces\":[{"
                                                                     "\"hash\":null") ==
                std::string::npos,
        "a full never holds a dynamic mesh's bodies");
  check(metadata(encode_transaction(make_full(scene_state(4)))).find("\"u8\":null,\"surfaces\":[{"
                                                                "\"hash\":\"") != std::string::npos,
        "a static mesh writes u8 null and its hash");
}

// Records from (B, T): inline(T) \ inline(B) in table order, and RecordPlanner's two modes.
void test_records_from_base_and_target() {
  InlinePolicy policy;
  policy.inline_max_bytes = 16777216;
  policy.inline_variants = true;
  const Snapshot s11 = scene_state(11);
  const Snapshot s12 = scene_state(12);
  const Snapshot s13 = scene_state(13);
  for (const PayloadName &n : payload_names(s11)) {
    check(n.hash != kHashMesh1B, "a dynamic mesh names no hash");
  }
  const std::vector<PayloadName> r13 = records_before(&s12, s13, policy);
  check(r13.size() == 1 && r13[0].hash == golden::kHashF, "13: F returns and is re-carried");
  check(records_before(&s13, s13, policy).empty(), "a repeated target carries nothing");
  check(records_before(&s11, s12, policy).empty(), "12: A2 is still named, nothing to carry");
  const std::vector<PayloadName> first = records_before(nullptr, s13, policy);
  const std::vector<PayloadName> all = inline_names(s13, policy);
  check(first.size() == all.size(), "a stream's first transaction carries inline(T)");
  InlinePolicy small = policy;
  small.inline_max_bytes = 200;
  for (const PayloadName &n : records_before(nullptr, s13, small)) {
    check(n.payload_bytes <= 200, "the inline decision is the payload size alone");
  }
  InlinePolicy no_variants = policy;
  no_variants.inline_variants = false;
  for (const PayloadName &n : inline_names(scene_state(8), no_variants)) {
    check(n.hash != kHashDxt5x4 && n.hash != kHashKtx4, "variants stay out of inline(S) by default");
  }
  RecordPlanner lifelong(ProtocolVersion::V24, policy, true);
  RecordPlanner by_base(ProtocolVersion::V24, policy, false);
  check(lifelong.lifelong() && !by_base.lifelong(),
        "keep-carried selects the lifelong set");
  const auto initial = scene_state(1);
  lifelong.next(nullptr, initial);
  lifelong.next(&initial, s12);
  check(lifelong.next(&s12, s13).empty(),
        "keep-carried omits F even after the previous state stopped naming it");
  const auto recalled = by_base.next(&s12, s13);
  check(recalled.size() == 1 && recalled.front().hash == golden::kHashF,
        "the ordinary planner sends F again when it returns");
}

void test_multimesh_patch_rules() {
  const auto mm_of = [](const Transaction &t, std::uint32_t id) -> const MultimeshEntry * {
    for (const MultimeshEntry &m : t.multimeshes) {
      if (m.id == id) {
        return &m;
      }
    }
    return nullptr;
  };
  const auto held_in = [](const Transaction &t, std::uint32_t id) {
    return std::binary_search(t.multimesh_buffers_held.begin(), t.multimesh_buffers_held.end(),
                              id);
  };
  const Transaction p18 = make_patch(scene_state(17), scene_state(18));
  check(mm_of(p18, 1) != nullptr && !held_in(p18, 1), "18: a serial change writes the buffer");
  check(mm_of(p18, 2) != nullptr && held_in(p18, 2), "18: an AABB change alone holds the floats");
  check(mm_of(p18, 3) == nullptr, "18: an unchanged entry is not in the patch");
  Snapshot same = scene_state(18);
  find_mm(same, 1)->buffer_serial = 1;  // the base's serial: the floats are the ones it holds
  const Transaction p18s = make_patch(scene_state(17), same);
  check(mm_of(p18s, 1) != nullptr && held_in(p18s, 1),
        "an equal serial holds the floats (the version still moved)");
  const Transaction p19 = make_patch(scene_state(18), scene_state(19));
  check(mm_of(p19, 1) != nullptr && !held_in(p19, 1), "19: a re-allocate writes the buffer");
  check(mm_of(p19, 3) != nullptr && mm_of(p19, 3)->status == MultimeshStatus::Freed,
        "19: the tombstone is in the patch");
  const Transaction p20 = make_patch(scene_state(19), scene_state(20));
  check(p20.multimeshes.empty() && p20.removed_multimeshes == std::vector<std::uint32_t>({2, 3}),
        "20: removed_multimeshes [2, 3], no entry");
  const std::string t20 = metadata(encode_transaction(p20));
  check(t20.find("\"removed_multimeshes\":[2,3]") != std::string::npos &&
            t20.find("\"multimeshes\"") == std::string::npos,
        "20: the key `multimeshes` is absent, removed_multimeshes present (rule 1)");
  check(make_patch(scene_state(20), scene_state(21)).multimeshes.empty(),
        "a repeated target carries no multimesh entry");
  // perturb-instance: +1.0 on the first buffer float (multimesh 1's, mm_f32 float 6).
  Transaction full17 = make_full(scene_state(17));
  const std::vector<std::uint8_t> plain = encode_transaction(full17);
  full17.perturb_instance = true;
  const std::vector<std::uint8_t> perturbed = encode_transaction(full17);
  std::size_t differing = 0;
  for (std::size_t i = 0; i < plain.size() && i < perturbed.size(); ++i) {
    differing += plain[i] != perturbed[i] ? 1 : 0;
  }
  const float first = (*mm1_buffer(17, 3))[0] + 1.0f;
  std::uint8_t want[4];
  std::memcpy(want, &first, 4);
  const std::size_t at = plain.size() - 4 * (82 - 6);  // mm_f32 is the last block (82 floats)
  check(plain.size() == perturbed.size() && differing > 0 && differing <= 4 &&
            std::memcmp(perturbed.data() + at, want, 4) == 0,
        "perturb-instance adds 1.0 to the first buffer float it writes, nothing else");
}

void test_draw_and_scene() {
  std::vector<Snapshot> draw, scene;
  for (int n = 1; n <= 19; ++n) {
    draw.push_back(golden::draw_state(n));
  }
  for (int n = 1; n <= 26; ++n) {
    scene.push_back(scene_state(n));
  }
  test_recording("draw-full.rs24", draw_session(Encoding::Full, golden::kFullStreamId,
                 golden::kFullSessionId, Delivery::OutOfBand), draw);
  test_recording("draw-patch.rs24", draw_session(Encoding::Patch, golden::kPatchStreamId,
                 golden::kPatchSessionId, Delivery::OutOfBand), draw, {1, 6});
  test_recording("draw-inline.rs24", draw_session(Encoding::Full, std::string(32, '3'),
                 std::string(32, '2'), Delivery::Inline), draw);
  test_recording("scene-full.rs24", scene_session(Encoding::Full, golden::kFullStreamId,
                 golden::kFullSessionId, Delivery::OutOfBand), scene);
  test_recording("scene-patch.rs24", scene_session(Encoding::Patch, golden::kPatchStreamId,
                 golden::kPatchSessionId, Delivery::OutOfBand), scene, {1, 5, 16, 21, 26});
  test_recording("scene-inline.rs24", scene_session(Encoding::Full, std::string(32, '3'),
                 std::string(32, '3'), Delivery::Inline), scene);
  auto mixed = scene_session(Encoding::Patch, std::string(32, '4'), std::string(32, '4'),
                             Delivery::OutOfBand);
  mixed.resources.delivery = Delivery::Mixed;
  mixed.resources.inline_max_bytes = 210;
  test_recording("scene-mixed.rs24", mixed, scene, {1, 5, 16, 21, 26});
}

void test_hand_built_draw_patches() {
  std::vector<Transaction> patches(4);
  for (std::size_t i = 0; i < patches.size(); ++i) {
    auto &patch = patches[i];
    patch.version = ProtocolVersion::V24;
    patch.seq = patch.frame = i + 2;
    patch.encoding = Encoding::Patch;
    patch.base_seq = i + 1;
    patch.unsupported = golden::kBaseUnsupported;
    patch.default_texture_filter = i < 2 ? Filter::Nearest : Filter::Linear;
    patch.default_texture_repeat = Repeat::Disabled;
  }
  patches[0].items = {{golden::item1_v2(), true}};
  patches[1].textures = {golden::texture_a(2, golden::kHashA2)};
  patches[2].textures = {golden::texture_p_replaced(), golden::texture_f_freed(), golden::texture_n()};
  patches[3].removed_textures = {5};
  patches[3].items = {{golden::item4_v2(), false}};

  rs13::Predictor predictor;
  std::size_t seq = 0;
  for (const auto &record : read_recording("draw-patch.rs24")) {
    if (metadata(record).find("\"type\":\"transaction\"") == std::string::npos) {
      continue;
    }
    if (++seq > patches.size() + 1) {
      break;
    }
    Bytes decoded;
    check(predictor.decode(record, &decoded) == rs13::Status::Ok,
          "draw patch sequence " + std::to_string(seq) + " decodes");
    if (seq > 1) {
      compare_record(encode_transaction(patches[seq - 2]), decoded,
                     "hand-built draw patch " + std::to_string(seq));
    }
  }
  check(seq == patches.size() + 2, "draw patch fixture includes all four hand-built patches and resync");
}

void test_uastc_opacity() {
  auto variant = uastc_variant(kHashKtx4, 209);
  variant.opacity_hash = "c515601ee375335e5568d8720162f6627c4dfa6bc716efd80f4fbd7994eae5c5";
  variant.opacity_payload_bytes = 18;
  const std::string opacity = R"("opacity":{"hash":")" + variant.opacity_hash +
                              R"(","payload_bytes":18})";
  auto texture = golden::texture_a(1, kHashDec);
  texture.variants = {variant};
  auto txn = make_full(mini_state());
  txn.textures = {texture};
  ResourceHint hint;
  hint.wire_version = ProtocolVersion::V24;
  hint.variants = {variant};

  const auto has_opacity = [&](const Bytes &record) {
    return metadata(record).find(opacity) != std::string::npos;
  };
  const auto recorded = read_recording("uastc-opacity-hinted.rs24");
  check(std::any_of(recorded.begin(), recorded.end(), [&](const Bytes &record) {
          return is_transaction(record) && has_opacity(record);
        }) && has_opacity(encode_transaction(txn)),
        "a transaction carries the pinned UASTC opacity reference");
  check(std::any_of(recorded.begin(), recorded.end(), [&](const Bytes &record) {
          return metadata(record).starts_with(R"({"type":"resource_hint",)") && has_opacity(record);
        }) && has_opacity(encode_resource_hint(hint)),
        "a resource hint carries the pinned UASTC opacity reference");
}

// The entry and hint text this codec writes for the ASTC goldens' textures is the text they pin.
void test_astc_entries() {
  TextureVariant astc;
  astc.encoding = VariantEncoding::Astc;
  astc.hash = "9df8c6ef300618c4992f56bed1ef825632a143db1b960e8f50ce939b1c557156";
  astc.payload_bytes = 369;
  astc.has_format = astc.has_params = true;
  astc.format = "ASTC_4x4";
  astc.params = "astcenc-5.3.0/4x4/ldr-linear/fastest";
  TextureVariant proved = astc;
  proved.opacity_hash = "5abd2cefb9f1d2ddd8953685784baa825074975933883052c6e71f54b2e15ca4";
  proved.opacity_payload_bytes = 18;
  const auto plain = golden::texture_a(1, "524bb5df83fffab2bd29cd43f1a470032fbca3c70481bba9329e17ae4684a6a1");
  auto pending = plain;
  pending.pending_astc = true;
  auto mip = golden::texture_a(1, "bcc010178a1b6a9be042937b35b5213d1062f6a456202704ba21d7a4a3172d8d");
  mip.mipmaps = true;
  mip.payload_bytes = 1474;
  auto astc_mip = astc;
  astc_mip.hash = "9c0a5611dbcbc88a021171eda35f90e658c8a0adf1a73d51209e21ba7f3deec3";
  astc_mip.payload_bytes = 480;
  mip.variants = {block_variant(kHashDxt5x16m, 476, "DXT5"), astc_mip};
  auto sized = mip;
  sized.size_override_w = sized.size_override_h = 8;
  auto sized_pending = sized;
  sized_pending.variants.pop_back();
  sized_pending.pending_astc = true;
  const auto listed = [&](TextureVariant variant) {
    auto entry = plain;
    entry.variants = {std::move(variant)};
    return entry;
  };
  const std::vector<std::pair<const char *, std::vector<TextureEntry>>> cases = {
      {"astc-only", {listed(astc)}},
      {"astc-opacity", {listed(proved)}},
      {"astc-block", {mip}},
      {"astc-pending-ready", {pending, listed(astc)}},
      {"astc-pending-dropped", {pending, plain}},
      {"astc-pending-block", {sized_pending, sized}},
      {"astc-hinted", {listed(proved)}},
  };
  const auto textures = [](const Bytes &record) {
    const std::string meta = metadata(record);
    const auto a = meta.find("\"textures\":[");
    return meta.substr(a, meta.find("\"canvas\":null}]", a) - a);
  };
  for (const auto &[name, entries] : cases) {
    std::vector<std::string> pinned, written;
    for (const Bytes &record : read_recording(std::string(name) + ".rs24")) {
      if (is_transaction(record)) pinned.push_back(textures(record));
    }
    for (const TextureEntry &entry : entries) {
      auto txn = make_full(mini_state());
      txn.textures = {entry};
      written.push_back(textures(encode_transaction(txn)));
    }
    check(pinned == written, std::string(name) + ": the texture rows are the golden's");
  }
  ResourceHint hint;
  hint.hash = plain.hash;
  hint.format = plain.format;
  hint.width = hint.height = 16;
  hint.payload_bytes = plain.payload_bytes;
  hint.variants = {proved};
  hint.cause = HintCause::Warm;
  const auto recorded = read_recording("astc-hinted.rs24");
  check(std::find(recorded.begin(), recorded.end(), encode_resource_hint(hint)) != recorded.end(),
        "the hint record is the golden's");
  // Appearing, settling and disappearing at an equal version are changes a patch carries.
  check(texture_entry_difference(plain, pending) != nullptr && texture_entry_difference(pending, listed(astc)) != nullptr,
        "a pending key takes part in the entry's identity");
}

// The text of `key` in the JSON object `object`, up to the comma or bracket that ends it.
std::string json_field(const std::string &object, const std::string &key) {
  const std::string name = "\"" + key + "\":";
  const auto found = object.find(name);
  if (found == std::string::npos) return "";
  const auto begin = found + name.size();
  auto end = begin;
  bool quoted = false;
  for (int depth = 0; end < object.size(); ++end) {
    const char c = object[end];
    if (c == '"') quoted = !quoted;
    if (quoted) continue;
    if (depth == 0 && (c == ',' || c == '}' || c == ']')) break;
    depth += c == '{' || c == '[' ? 1 : c == '}' || c == ']' ? -1 : 0;
  }
  return object.substr(begin, end - begin);
}

std::string json_text(const std::string &object, const std::string &key) {
  const std::string value = json_field(object, key);
  return value.size() >= 2 && value.front() == '"' ? value.substr(1, value.size() - 2) : "";
}

std::vector<TextureVariant> parse_variants(const std::string &object) {
  std::vector<TextureVariant> out;
  const std::string list = json_field(object, "variants");
  for (auto at = list.find("{\"encoding\""); at != std::string::npos; at = list.find("{\"encoding\"", at + 1)) {
    const std::string row = list.substr(at, list.find("{\"encoding\"", at + 1) - at);
    TextureVariant v;
    const std::string encoding = json_text(row, "encoding");
    for (const auto e : {VariantEncoding::Block, VariantEncoding::Uastc, VariantEncoding::Etc1s, VariantEncoding::Astc,
                         VariantEncoding::Astc4096}) {
      if (encoding == to_wire(e)) v.encoding = e;
    }
    v.hash = json_text(row, "hash");
    v.payload_bytes = std::stoull(json_field(row, "payload_bytes"));
    v.format = json_text(row, "format");
    v.has_format = !v.format.empty();
    v.params = json_text(row, "params");
    v.has_params = !v.params.empty();
    const std::string opacity = json_field(row, "opacity");
    if (!opacity.empty()) {
      v.opacity_hash = json_text(opacity, "hash");
      v.opacity_payload_bytes = std::stoull(json_field(opacity, "payload_bytes"));
    }
    out.push_back(std::move(v));
  }
  return out;
}

// Every texture row and hint of every ASTC golden, read into the codec's own structs and written again,
// is the golden's text.
void test_astc_goldens() {
  std::size_t rows = 0, hints = 0, lists = 0;
  for (const char *name :
       {"astc-only", "astc-opacity", "astc-block", "astc-pending-ready", "astc-pending-dropped", "astc-pending-block",
        "astc-hinted", "astc-hinted-block", "astc-carried", "astc-delayed-carried", "astc-odd-mips",
        "astc-optional-blocks", "astc-optional-decoded", "astc4096-only", "astc4096-both", "astc4096-opacity",
        "astc4096-carried-mips", "astc4096-pending", "astc4096-pending-both", "astc4096-pending-dropped",
        "astc4096-hinted"}) {
    for (const Bytes &record : read_recording(std::string(name) + ".rs24")) {
      const std::string meta = metadata(record);
      if (meta.starts_with(R"({"type":"resource_hint",)")) {
        ResourceHint hint;
        hint.hash = json_text(meta, "hash");
        hint.format = json_text(meta, "format");
        hint.width = std::stoi(json_field(meta, "width"));
        hint.height = std::stoi(json_field(meta, "height"));
        hint.mipmaps = json_field(meta, "mipmaps") == "true";
        hint.payload_bytes = std::stoull(json_field(meta, "payload_bytes"));
        hint.variants = parse_variants(meta);
        hint.cause = HintCause::Warm;
        check(encode_resource_hint(hint) == record, std::string(name) + ": the hint is the golden's");
        ++hints;
        continue;
      }
      if (!is_transaction(record)) continue;
      const std::string list = json_field(meta, "textures");
      if (list == "[]") continue;
      const std::string row = list.substr(1, list.size() - 2);
      auto entry = golden::texture_a(1, json_text(row, "hash"));
      entry.width = std::stoi(json_field(row, "width"));
      entry.height = std::stoi(json_field(row, "height"));
      entry.mipmaps = json_field(row, "mipmaps") == "true";
      entry.version = std::stoull(json_field(row, "version"));
      entry.payload_bytes = std::stoull(json_field(row.substr(0, row.find("\"variants\"")), "payload_bytes"));
      entry.variants = parse_variants(row);
      const std::string pending = json_text(row, "pending");
      entry.pending_astc = pending == "astc" || pending == "astc,astc4096";
      entry.pending_astc4096 = pending == "astc4096" || pending == "astc,astc4096";
      lists += entry.pending_astc && entry.pending_astc4096;
      if (const std::string size = json_field(row, "size_override"); !size.empty()) {
        entry.size_override_w = static_cast<std::uint16_t>(std::stoi(size.substr(1)));
        entry.size_override_h = static_cast<std::uint16_t>(std::stoi(size.substr(size.find(',') + 1)));
      }
      auto txn = make_full(mini_state());
      txn.textures = {entry};
      check(json_field(metadata(encode_transaction(txn)), "textures") == list,
            std::string(name) + ": the texture row is the golden's");
      ++rows;
    }
  }
  check(rows == 29 && hints == 3 && lists == 2, "the ASTC goldens hold the rows this test expects");

  // The two pending names are separate parts of an entry's identity.
  const auto plain = golden::texture_a(1, "524bb5df83fffab2bd29cd43f1a470032fbca3c70481bba9329e17ae4684a6a1");
  auto full = plain, reduced = plain;
  full.pending_astc = true;
  reduced.pending_astc4096 = true;
  check(texture_entry_difference(plain, reduced) != nullptr && texture_entry_difference(full, reduced) != nullptr,
        "a pending astc4096 takes part in the entry's identity");
}

void test_refilled_session_viewport() {
  namespace root = grc::rs;
  Session session = draw_session(Encoding::Full, golden::kFullStreamId,
                                 golden::kFullSessionId, Delivery::OutOfBand);
  Session expected = session;
  root::RootInfo after;
  after.canvas_cull_mask = 7;
  after.logical_size[0] = 1920;
  after.logical_size[1] = 1080;
  after.content_scale_mode = 1;
  after.content_scale_aspect = 4;
  after.content_scale_stretch = 1;
  after.window_size[0] = 2520;
  after.window_size[1] = 1080;
  after.visible_rect = {0.0f, 0.0f, 2520.0f, 1080.0f};
  after.final_transform = {1.0f, 0.0f, 0.0f, 1.0f, 12.0f, 34.0f};
  after.canvas_xform = {1.0f, 0.0f, 0.0f, 1.0f, -8.0f, -4.0f};
  after.font_oversampling = 1.25f;
  after.snap_2d_transforms = true;
  after.content_scale_factor = 2.0;
  after.clear_color = {0.25f, 0.5f, 0.75f, 1.0f};

  expected.viewport.canvas_cull_mask = 7;
  expected.viewport.logical_size = {1920, 1080};
  expected.viewport.stretch = {StretchMode::CanvasItems, StretchAspect::Expand, ScaleMode::Integer};
  expected.viewport.root_size_policy = RootSizePolicy::Presentation;
  expected.viewport.presentation_size = {2520, 1080};
  expected.viewport.host_size_status = HostSizeStatus::Match;
  expected.viewport.host_window_size = {2520, 1080};
  expected.viewport.font_oversampling = 1.25f;
  expected.viewport.snap_2d = {true, false};
  expected.host_visible_rect = {0, 0, 2520, 1080};
  expected.host_final_xform = {1, 0, 0, 1, 12, 34};
  expected.root_canvas_xform = {1, 0, 0, 1, -8, -4};
  expected.content_scale_factor = 2;
  expected.clear_color = {0.25f, 0.5f, 0.75f, 1};

  check(root::fill_session_viewport(session, after, RootSizePolicy::Presentation, after.window_size,
                                    root::host_size_status(after, after.window_size)) &&
            encode_session(session) == encode_session(expected),
        "relayout refills all session viewport fields and blocks for a matching presentation");

  after.snap_2d_transforms = false;
  after.snap_2d_vertices = true;
  expected.viewport.root_size_policy = RootSizePolicy::Observe;
  expected.viewport.presentation_size = {1920, 1080};
  expected.viewport.host_size_status = HostSizeStatus::DegenerateVisible;
  expected.viewport.snap_2d = {false, true};
  expected.viewport.font_oversampling = 1.0f;
  for (const float oversampling : {0.0f, std::numeric_limits<float>::infinity(),
                                   std::numeric_limits<float>::quiet_NaN()}) {
    after.font_oversampling = oversampling;
    check(root::fill_session_viewport(session, after, RootSizePolicy::Observe, after.logical_size,
                                      root::host_size_status(after, after.logical_size)) &&
              encode_session(session) == encode_session(expected),
          "refilled observe session falls back to 1.0 for oversampling " +
              std::to_string(oversampling));
  }
}

void test_session_options() {
  auto off = scene_session(Encoding::Full, std::string(32, '5'), std::string(32, '5'),
                           Delivery::OutOfBand);
  off.adoption.present = false;
  off.resources.decode = TextureDecode::Off;
  off.resources.texture_delivery.mode = "rgba";
  off.resources.texture_delivery.has_encoder = false;
  test_recording("adoption-off.rs24", off, {mini_state(false)});

  auto presentation = draw_session(Encoding::Full, std::string(32, '4'), std::string(32, '4'),
                                   Delivery::OutOfBand);
  presentation.viewport.logical_size = {1920, 1080};
  presentation.viewport.host_window_size = presentation.viewport.presentation_size = {960, 540};
  presentation.viewport.root_size_policy = RootSizePolicy::Presentation;
  presentation.viewport.font_oversampling = 0.5;
  presentation.viewport.stretch.mode = StretchMode::CanvasItems;
  presentation.viewport.stretch.aspect = StretchAspect::Keep;
  presentation.host_visible_rect = {0, 0, 1920, 1080};
  presentation.host_final_xform = {0.5, 0, 0, 0.5, 0, 0};
  test_recording("presentation.rs24", presentation, {mini_state()});

  auto first = mini_state();
  first.unsupported = {UnsupportedRef{"viewport_set_snap_2d_transforms_to_pixel", false, 0,
                                      UnsupportedReason::Snap2d}};
  auto second = first;
  second.seq = second.frame = 2;
  auto snap = draw_session(Encoding::Patch, std::string(32, '5'), std::string(32, '5'),
                           Delivery::OutOfBand);
  snap.viewport.snap_2d = {true, true};
  test_recording("snap.rs24", snap, {first, second}, {1});

  first = mini_state();
  second = first;
  second.seq = second.frame = 2;
  auto third = first;
  third.seq = third.frame = 3;
  auto rate = draw_session(Encoding::Patch, std::string(32, '6'), std::string(32, '6'),
                           Delivery::OutOfBand);
  rate.stream.transport = Transport::Websocket;
  rate.stream.has_connection = true;
  rate.stream.connection = 1;
  rate.resources.fetch = Fetch::Http;
  rate.resources.has_http_path = true;
  rate.resources.http_path = "/resources/sha256/";
  rate.publication.mode = PublicationMode::Rate;
  rate.publication.has_target_fps = true;
  rate.publication.target_fps = 30;
  rate.publication.credit_window = 2;
  test_recording("rate-window2.rs24", rate, {first, second, third}, {1});

  auto skip = draw_session(Encoding::Patch, std::string(32, '1'), std::string(32, 'b'),
                           Delivery::OutOfBand);
  skip.unknown_item_policy = UnknownItemPolicy::Skip;
  first.unknown_items = {true, 1, 1, 2, 3};
  second.unknown_items = {true, 1, 1, 2, 4};
  test_recording("unknown-items.rs24", skip, {first, second}, {1});

  auto params = draw_session(Encoding::Full, std::string(32, '7'), std::string(32, '7'),
                             Delivery::OutOfBand);
  params.materials.shader_policy = ShaderPolicy::Params;
  first = mini_state();
  first.items.mut(0).has_material = true;
  first.items.mut(0).material = 1;
  auto shader = golden::shader_entry(ShaderStatus::Ok, 1,
      "2cddecf7b1807011d26b84efe026b9df11696cac8ee15cea238f4f90030d225b", 115);
  shader.id = 1;
  shader.source = ShaderSource::Withheld;
  first.shaders = {shader};
  auto material = golden::material_entry(MaterialStatus::Ok, 1, true, 1, {
      golden::make_param("gain", VariantType::Float, {1}),
      golden::make_param("tint", VariantType::Color, {1, 1, 1, 1}),
  });
  material.id = 1;
  first.materials = {material};
  test_recording("params.rs24", params, {first});
}

void test_input_echo_session() {
  auto session = draw_session(Encoding::Patch, std::string(32, '1'), std::string(32, '2'),
                              Delivery::OutOfBand);
  const auto ordinary = metadata(encode_session(session));
  check(ordinary.find("\"input_echo\"") == std::string::npos,
        "ordinary session omits the input echo grant");
  session.input_echo = true;
  const auto granted = metadata(encode_session(session));
  auto expected = ordinary;
  expected.insert(expected.find(",\"blocks\":"), ",\"input_echo\":true");
  check(granted == expected, "input echo grant alone precedes blocks");

  session.client_tweens = true;
  session.loading_previews = PreviewGrant{32, 16, R"({"page":32,"region":16})"};
  session.client_flipbooks = true;
  session.input_echo = false;
  expected = metadata(encode_session(session));
  check(expected.find(R"("client_tweens":true,"loading_previews":{"page":32,"region":16},"client_flipbooks":true,"blocks":)") != std::string::npos &&
            expected.find("\"input_echo\"") == std::string::npos,
        "session with other grants omits input echo when unrequested");
  expected.insert(expected.find(",\"loading_previews\":"), ",\"input_echo\":true");
  session.input_echo = true;
  check(metadata(encode_session(session)) == expected,
        "session encodes input echo between tween and preview grants, before flip-books");
}

// render-stream.md "Input echo": the ready record of input-echo-vectors.json `ready`, framed as
// every zero-block live record (length, meta length, meta, zero block count).
void test_input_echo_ready_record() {
  const std::string stream_id = "0123456789abcdef0123456789abcdef";
  const Bytes ready = encode_input_echo_ready(stream_id, 1);
  const std::string meta =
      R"({"type":"input_echo_ready","stream_id":"0123456789abcdef0123456789abcdef","run":1,"blocks":[]})";
  check(metadata(ready) == meta, "input echo ready meta matches the vector");
  check(ready.size() == meta.size() + 12 && u32(ready.data()) == meta.size() + 8 &&
            u32(ready.data() + 8 + meta.size()) == 0,
        "input echo ready is one zero-block record");
  check(metadata(encode_input_echo_ready(stream_id, 9007199254740991ULL)) ==
            R"({"type":"input_echo_ready","stream_id":"0123456789abcdef0123456789abcdef","run":9007199254740991,"blocks":[]})",
        "input echo ready spells the largest run as an integer");
}

// render-stream.md "Input echo": the per-viewer record of input-echo-vectors.json `echo`.
void test_input_echo_record() {
  InputEchoRecord record;
  record.seq_txn = 12;
  record.frame = 42;
  record.run = 1;
  record.ids = {1, 3};
  record.verified_ids = {3};
  const Bytes echo = encode_input_echo(record);
  const std::string meta =
      R"({"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[1,3],"verified_ids":[3],"blocks":[]})";
  check(metadata(echo) == meta, "input echo record meta matches the vector");
  check(echo.size() == meta.size() + 12 && u32(echo.data()) == meta.size() + 8 &&
            u32(echo.data() + 8 + meta.size()) == 0,
        "input echo record is one zero-block record");
  record.verified_ids.clear();
  record.ids = {9007199254740991ULL};
  check(metadata(encode_input_echo(record)) ==
            R"({"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[9007199254740991],"verified_ids":[],"blocks":[]})",
        "input echo record spells an empty verified list and the largest seq");
}

// The canonical JSON writers against a byte-by-byte spelling, at every length around their buffer's
// edges and with an escape or a replaced byte at every position.
void test_json_spelling() {
  const auto spelled = [](const std::string &value) {
    std::string out = "\"";
    for (const unsigned char c : value) {
      if (c == '"' || c == '\\') out += '\\';
      out += c >= 0x20 && c <= 0x7E ? static_cast<char>(c) : '?';
    }
    return out + "\"";
  };
  bool strings = true;
  for (std::size_t n = 0; n < 600; ++n) {
    for (const char odd : {'x', '"', '\\', '\n', '\xc3'}) {
      std::string value(n, 'a');
      for (std::size_t i = n % 7; i < n; i += 7) value[i] = odd;
      strings = strings && metadata(encode_resource_unhint(value)) ==
                               "{\"type\":\"resource_unhint\",\"hash\":" + spelled(value) + ",\"blocks\":[]}";
    }
  }
  check(strings, "strings are spelled the same whatever their length");
  bool lists = true;
  for (std::size_t n = 0; n < 200; ++n) {
    for (const std::uint64_t first : {std::uint64_t{0}, std::uint64_t{9}, ~std::uint64_t{0}}) {
      InputEchoRecord record;
      std::string want;
      for (std::size_t i = 0; i < n; ++i) {
        record.ids.push_back(first - i);
        want += (i == 0 ? "" : ",") + std::to_string(first - i);
      }
      lists = lists && metadata(encode_input_echo(record)).find("\"ids\":[" + want + "],") != std::string::npos;
    }
  }
  check(lists, "integer lists are spelled the same whatever their length");
}

void test_predictor() {
  auto session = scene_session(Encoding::Patch, std::string(32, 'e'), std::string(32, 'd'),
                               Delivery::OutOfBand);
  session.adoption.present = false;
  session.resources.decode = TextureDecode::Off;
  std::vector<Snapshot> states;
  for (int n = 1; n <= 10; ++n) {
    states.push_back(predict_state(n));
  }
  test_recording("predict.rs24", session, states, {1, 7});
  test_recording("invalid/predict-stale.rs24", session, states, {1, 7}, true);
  test_recording("invalid/zr-overrun.rs24", session, states, {1, 7}, false, rs13::ZrSabotage::Overrun);
  test_recording("invalid/zr-short-run.rs24", session, states, {1, 7}, false, rs13::ZrSabotage::ShortRun);
}

void test_predictor_refusal(const std::string &name, rs13::Status error, int seq,
                            bool no_reset = false) {
  rs13::Predictor decoder;
  decoder.no_reset = no_reset;
  auto result = rs13::Status::NotTransaction;
  int at = 0;
  for (const Bytes &record : read_recording(name)) {
    if (is_transaction(record)) {
      Bytes back;
      ++at;
      result = decoder.decode(record, &back);
      if (result != rs13::Status::Ok) {
        break;
      }
    }
  }
  check(at == seq && result == error, name + " fails " + rs13::to_wire(error) +
        " at transaction " + std::to_string(seq) + ", got " + rs13::to_wire(result) +
        " at " + std::to_string(at));
}

void test_invalid() {
  using S = rs13::Status;
  test_predictor_refusal("predict.rs24", S::PredictCheck, 7, true);
  test_predictor_refusal("scene-patch.rs24", S::PredictCheck, 16, true);
  for (const char *name : {"unknown-magic", "v23-magic"}) {
    const auto file = std::string("invalid/") + name + ".rs24";
    check(!read_file(fixture(file)).empty() && read_recording(file).empty(), file + " refused");
  }
  struct Vector { const char *name; S error; int seq; };
  for (const auto &v : {Vector{"predict-check-u8", S::PredictCheck, 3},
                        Vector{"predict-check-aabb", S::PredictCheck, 2},
                        Vector{"predict-check-mm", S::PredictCheck, 5},
                        Vector{"predict-check-raw", S::PredictCheck, 1},
                        Vector{"predict-stale", S::PredictCheck, 2},
                        Vector{"predict-check-missing", S::MetaSchema, 2},
                        Vector{"predict-check-upper", S::MetaSchema, 2},
                        Vector{"predict-check-short", S::MetaSchema, 2},
                        Vector{"zr-overrun", S::ZrLength, 1},
                        Vector{"zr-short-run", S::ZrNoncanonical, 1},
                        Vector{"zr-truncated", S::ZrLength, 2},
                        Vector{"zr-trailing", S::ZrLength, 2},
                        Vector{"zr-overlong", S::ZrNoncanonical, 2},
                        Vector{"zr-literal-run", S::ZrNoncanonical, 2},
                        Vector{"zr-split-run", S::ZrNoncanonical, 2},
                        Vector{"zr-plain-cap", S::ZrLength, 2},
                        Vector{"zr-plain-huge", S::ZrLength, 2},
                        Vector{"zr-uvarint-overflow", S::ZrLength, 2},
                        Vector{"zr-block-order", S::ZrNoncanonical, 2}}) {
    test_predictor_refusal(std::string("invalid/") + v.name + ".rs24", v.error, v.seq);
  }
}

std::vector<std::uint8_t> from_hex(const std::string &h) {
  std::vector<std::uint8_t> out;
  for (std::size_t i = 0; i + 1 < h.size(); i += 2) {
    out.push_back(static_cast<std::uint8_t>(std::stoi(h.substr(i, 2), nullptr, 16)));
  }
  return out;
}

std::vector<std::uint8_t> zr_of(const std::vector<std::uint8_t> &plain) {
  std::vector<std::uint8_t> out(rs13::zr_bound(plain.size()));
  out.resize(rs13::zr_encode(plain.data(), plain.size(), out.data()));
  return out;
}

// make_golden.py zr_encode() as plainly as it reads (min run 4), for the fuzz below.
std::vector<std::uint8_t> zr_reference(const std::vector<std::uint8_t> &c) {
  std::vector<std::uint8_t> out;
  auto uv = [&out](std::uint64_t v) {
    while (v >= 0x80) {
      out.push_back(static_cast<std::uint8_t>(v | 0x80));
      v >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(v));
  };
  std::size_t lit = 0, zeros = 0, k = 0;
  auto token = [&](std::size_t end) {
    uv(zeros);
    uv(end - lit);
    out.insert(out.end(), c.begin() + static_cast<long>(lit), c.begin() + static_cast<long>(end));
  };
  while (k < c.size()) {
    if (c[k] != 0) {
      ++k;
      continue;
    }
    std::size_t j = k;
    while (j < c.size() && c[j] == 0) {
      ++j;
    }
    if (j - k >= 4) {
      if (k > lit || zeros != 0) {
        token(k);
      }
      zeros = j - k;
      lit = j;
    }
    k = j;
  }
  if (c.size() > lit || zeros != 0) {
    token(c.size());
  }
  return out;
}

// The string value of `"key": "..."` on a line, or false when the line has no such key.
bool json_string_after(const std::string &line, const char *key, std::string *out) {
  const std::size_t i = line.find(std::string("\"") + key + "\": \"");
  if (i == std::string::npos) {
    return false;
  }
  const std::size_t a = i + std::strlen(key) + 5;
  *out = line.substr(a, line.find('"', a) - a);
  return true;
}

void test_zero_runs() {
  // zero-runs.json, read line by line (g6.pretty: one key a line; `valid` entries plain then
  // coded, `invalid` entries coded, length, code).
  const std::vector<std::uint8_t> raw = read_file(fixture("zero-runs.json"));
  const std::string text(raw.begin(), raw.end());
  check(!text.empty(), "zero-runs.json is readable");
  std::string plain, coded, code;
  bool have_plain = false;
  long long length = -1;
  int valid = 0, invalid = 0;
  std::size_t at = 0;
  while (at < text.size()) {
    const std::size_t nl = text.find('\n', at);
    const std::string line = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
    at = nl == std::string::npos ? text.size() : nl + 1;
    if (json_string_after(line, "plain", &plain)) {
      have_plain = true;
      continue;
    }
    if (json_string_after(line, "coded", &coded)) {
      if (have_plain) {
        const std::vector<std::uint8_t> p = from_hex(plain), c = from_hex(coded);
        std::vector<std::uint8_t> back(p.size());
        const bool ok = zr_of(p) == c &&
                        rs13::zr_decode(c.data(), c.size(), back.data(), back.size()) ==
                            rs13::Status::Ok &&
                        back == p;
        if (!ok) {
          std::fprintf(stderr, "  zero-runs.json valid %d (plain %s)\n", valid, plain.c_str());
        }
        check(ok, "a zero-runs.json valid case codes and expands");
        ++valid;
        have_plain = false;
      }
      continue;
    }
    if (const std::size_t i = line.find("\"length\": "); i != std::string::npos) {
      length = std::stoll(line.substr(i + 10));
      continue;
    }
    if (json_string_after(line, "code", &code)) {
      const std::vector<std::uint8_t> c = from_hex(coded);
      // A length past the cap is refused without writing: a one-byte buffer proves it.
      std::vector<std::uint8_t> back(
          length > static_cast<long long>(rs13::kZrMaxPlain) ? 1 : static_cast<std::size_t>(length) + 1);
      const rs13::Status st =
          rs13::zr_decode(c.data(), c.size(), back.data(), static_cast<std::uint64_t>(length));
      if (code != rs13::to_wire(st)) {
        std::fprintf(stderr, "  zero-runs.json invalid %s/%lld: %s, expected %s\n", coded.c_str(),
                     length, rs13::to_wire(st), code.c_str());
      }
      check(code == rs13::to_wire(st), "a zero-runs.json invalid case fails with its code");
      ++invalid;
    }
  }
  check(valid >= 18 && invalid >= 23, "zero-runs.json lists its valid and invalid cases");
  // The decoder cap: past 2^28 is ZrLength with `out` untouched (a null buffer proves no write
  // and, with the caller's order, no sizing); the cap itself is a length like any other.
  {
    const std::uint8_t two[2] = {0x01, 0x00};
    check(rs13::zr_decode(two, 2, nullptr, rs13::kZrMaxPlain + 1) == rs13::Status::ZrLength,
          "zr_decode rejects 2^28 + 1");
    check(rs13::zr_decode(two, 2, nullptr, 6000000000ull) == rs13::Status::ZrLength,
          "zr_decode rejects 6e9");
    check(rs13::zr_decode(two, 2, nullptr, ~std::uint64_t{0}) == rs13::Status::ZrLength,
          "zr_decode rejects 2^64 - 1");
  }
  // The SSE2 scan against the plain loop: random buffers of runs of 0-40 zeros between 1-40
  // nonzero bytes (every alignment of the 16- and 32-byte steps), and a few long ones.
  std::uint64_t rng = 0x9E3779B97F4A7C15ull;
  auto next = [&rng](std::uint64_t m) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng % m;
  };
  int bad = 0;
  for (int round = 0; round < 4000; ++round) {
    std::vector<std::uint8_t> b;
    const std::size_t target = next(round < 3990 ? 300 : 70000);
    while (b.size() < target) {
      b.insert(b.end(), next(round % 7 == 0 ? 600 : 41), 0);
      for (std::size_t k = next(41); k > 0; --k) {
        b.push_back(static_cast<std::uint8_t>(next(3) == 0 ? 0 : 1 + next(255)));
      }
    }
    const std::vector<std::uint8_t> c = zr_of(b);
    std::vector<std::uint8_t> back(b.size());
    if (c != zr_reference(b) || c.size() > rs13::zr_bound(b.size()) ||
        rs13::zr_decode(c.data(), c.size(), back.data(), back.size()) != rs13::Status::Ok ||
        back != b) {
      ++bad;
    }
  }
  check(bad == 0, "the zero-run scan equals the plain loop on 4000 random buffers");
}

// --------------------------------------------------------------------------- (e) XXH64

void test_xxh64() {
  check(rs13::xxh64(nullptr, 0) == 0xef46db3751d8e999ull, "XXH64(\"\") is ef46db3751d8e999");
  const std::uint8_t a = 'a';
  check(rs13::xxh64(&a, 1) == 0xd24ec4f1a98c6e5bull, "XXH64(\"a\") is d24ec4f1a98c6e5b");
  check(rs13::check_hex(0xd24ec4f1a98c6e5bull) == "d24ec4f1a98c6e5b" &&
            rs13::check_hex(0x1ull) == "0000000000000001",
        "predict_check spells 16 lowercase hex digits");
}


void test_emit_windows() {
  Snapshot b = scene_state(22);
  Snapshot t = scene_state(24);
  t.frame = 30;
  const Transaction p = make_patch(b, t);
  check(p.particle_emits.size() == 2, "a patch from 22 to 30 lists frame 23's emits");
  const Transaction p2 = make_patch(scene_state(23), t);
  check(p2.particle_emits.empty(), "a patch from 23 lists no emit of frame 23");
  check(make_full(scene_state(23)).particle_emits.size() == 2 &&
            make_full(scene_state(24)).particle_emits.empty(),
        "a full lists the emits of its own frame only");
  Transaction f = make_full(scene_state(22));
  const std::string plain = metadata(encode_transaction(f));
  f.perturb_seed = true;
  const std::string perturbed = metadata(encode_transaction(f));
  check(plain.find("\"seed\":1234") != std::string::npos &&
            perturbed.find("\"seed\":1235") != std::string::npos &&
            perturbed.find("\"seed\":0,") != std::string::npos,
        "perturb-seed adds 1 to the first entry's seed only");
}


// The doubles of a plain record's block `index` (param_f64 is block 5).
std::vector<double> f64_block(const Bytes &record, std::size_t index) {
  std::size_t at = 8 + u32(record.data() + 4) + 4;
  for (std::size_t i = 0; i < index; ++i) at += 4 + u32(record.data() + at);
  std::vector<double> out(u32(record.data() + at) / sizeof(double));
  if (!out.empty()) std::memcpy(out.data(), record.data() + at + 4, out.size() * sizeof(double));
  return out;
}

// A global of every declared type as the host's table converts it (rs_globals.h), under names that
// sort in declaration order, and two samplers: one over texture `tex`, one over none.
std::vector<Param> typed_globals(std::uint32_t tex) {
  using grc::rs::GlobalType;
  using grc::rs::GlobalValue;
  using Kind = GlobalValue::Kind;
  const auto of = [](Kind kind, std::vector<double> f) {
    GlobalValue v;
    v.kind = kind;
    v.f = std::move(f);
    v.truthy = true;
    return v;
  };
  const auto number = [](Kind kind, std::int64_t i, double d, std::uint64_t rid = 0) {
    GlobalValue v;
    v.kind = kind;
    v.i = i;
    v.d = d;
    v.rid = rid;
    v.truthy = true;
    return v;
  };
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  GlobalValue four = of(Kind::Array, {});
  for (int i = 1; i <= 4; ++i) four.elements.push_back(number(Kind::Float, 0, i));
  four.size = 4;
  const GlobalValue minus = number(Kind::Int, -1, -1);
  const std::vector<double> nine = {1, 2, 3, 4, 5, 6, 7, 8, 9};
  const std::vector<double> twelve = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  const std::vector<std::pair<GlobalType, GlobalValue>> declared = {
      {GlobalType::Bool, minus}, {GlobalType::Bvec2, minus}, {GlobalType::Bvec3, minus},
      {GlobalType::Bvec4, minus}, {GlobalType::Int, minus},
      {GlobalType::Ivec2, of(Kind::Vector2i, {-1, 2})},
      {GlobalType::Ivec3, of(Kind::Vector3i, {-1, 2, 3})},
      {GlobalType::Ivec4, of(Kind::Vector4i, {-1, 2, 3, 4})},
      {GlobalType::Rect2i, of(Kind::Rect2i, {1, 2, 3, 4})}, {GlobalType::Uint, minus},
      {GlobalType::Uvec2, of(Kind::Vector2i, {-1, 2})},
      {GlobalType::Uvec3, of(Kind::Vector3i, {-1, 2, 3})},
      {GlobalType::Uvec4, of(Kind::Vector4i, {-1, 2, 3, 4})},
      {GlobalType::Float, number(Kind::Float, 0, nan)},
      {GlobalType::Vec2, of(Kind::Vector2, {0.5, -0.0})},
      {GlobalType::Vec3, of(Kind::Vector3, {0.5, 1.5, 2.5})},
      {GlobalType::Vec4, of(Kind::Vector4, {inf, -inf, nan, 1})},
      {GlobalType::Color, of(Kind::Color, {0.25, 0.5, 0.75, 1})},
      {GlobalType::Rect2, of(Kind::Rect2, {1, 2, 3, 4})}, {GlobalType::Mat2, four},
      {GlobalType::Mat3, of(Kind::Basis, nine)},
      {GlobalType::Mat4, of(Kind::Transform3D, twelve)},
      {GlobalType::Transform2d, of(Kind::Transform2D, {1, 2, 3, 4, 5, 6})},
      {GlobalType::Transform, of(Kind::Transform3D, twelve)},
      {GlobalType::Sampler2d, number(Kind::Rid, 0, 0, 77)},
      {GlobalType::Sampler2d, GlobalValue{}},
  };
  std::vector<grc::rs::GlobalsTable::Declaration> stated;
  for (std::size_t i = 0; i < declared.size(); ++i) {
    GlobalValue value = declared[i].second;
    if (value.kind == Kind::Unknown) value.kind = Kind::Nil;  // the sampler over no texture
    stated.push_back({std::string("g") + static_cast<char>('a' + i),
                      static_cast<std::int32_t>(declared[i].first), value});
  }
  grc::rs::GlobalsTable table;
  table.state_project(stated);
  std::vector<Param> out;
  for (const std::string &name : table.declared()) {
    const auto wire = table.value(name);
    if (!wire) continue;
    Param p;
    p.name = name;
    p.type = wire->type;
    p.n = wire->n;
    p.floats = wire->floats;
    p.has_tex = wire->tex_rid != 0;
    p.tex = p.has_tex ? tex : 0;
    out.push_back(std::move(p));
  }
  check(out.size() == declared.size(), "a global of every declared type has a wire value");
  return out;
}

// canvas2d (render-stream.md "Canvas 2D"): the session grant, root_view's place and the param_f64
// order. GRC_CANVAS2D_RECORDING=<path> also writes its states as a canvas2d recording without canvas
// textures, for `rs-core-check validate`.
Snapshot skeleton_state(bool vp) {
  Snapshot s = mini_state(false);
  s.root_view = RootView{0xffffffffu, false, false, {0.25f, 0.25f, 0.5f, 1}};
  s.canvases.mut(0).items = {1, 2};
  s.items.clear();
  for (unsigned i = 0; i < 2; ++i) {
    ItemState item;
    item.id = i + 1;
    item.parent = {ParentKind::Canvas, 1};
    item.draw_index = i;
    item.xform[5] = 64;
    item.skeleton = 7;
    item.use_identity_transform = i == 1;
    item.content_version = 1;
    item.commands = {golden::add_mesh(i + 1, kIdentityXform)};
    s.items.set(std::move(item));
  }
  auto tri = std::make_shared<Bytes>();
  const float points[] = {0,0,0,32,32,0,1,1,0,0, 0,0,32,0,0,32};
  const auto *p = reinterpret_cast<const std::uint8_t *>(points);
  tri->insert(tri->end(), p, p + sizeof(points));
  for (std::uint8_t bone : {1, 0, 1})
    tri->insert(tri->end(), {bone,0,99,0,0,0,0,0,255,255,0,0,0,0,0,0});
  s.meshes.clear();
  for (unsigned i = 0; i < 2; ++i) {
    MeshEntry mesh;
    mesh.id = i + 1;
    mesh.dynamic = true;
    mesh.surfaces = {i ? dynamic_surface(bodies().mesh2_tri, 33554440, 3, 0)
                       : dynamic_surface(tri, 33557504, 3, 0)};
    s.meshes.set(std::move(mesh));
  }
  if (vp) {
    TextureEntry t;
    t.id = 4;
    t.kind = TextureKind::Viewport;
    t.viewport = 1;
    s.textures = {t};
    auto &v = s.viewports.emplace_back();
    v.id = v.active_seq = 1;
    v.has_parent = v.active = true;
    v.size_w = 64;
    v.size_h = 48;
    v.update = ViewportUpdate::Always;
    v.default_texture_filter = Filter::Linear;
  }

  return s;
}

void test_skeletons(bool vp) {
  const auto name = vp ? "canvas2d/skeletons-viewports.rs24" : "canvas2d/skeletons.rs24";
  const std::string digit = vp ? "b" : "a";
  Session session = scene_session(Encoding::Patch, std::string(31, '0') + digit,
                                 std::string(29, '0') + "10" + digit, Delivery::OutOfBand);
  session.resources.decode = TextureDecode::Off;
  session.resources.texture_delivery = {};
  session.adoption = {};
  session.canvas2d = Canvas2dInfo{false, 4, -0.5f, 2};
  if (vp) session.viewports = ViewportsMode::On;
  auto bytes = magic(ProtocolVersion::V24);
  End end;
  end.transactions = 10;
  end.reason = EndReason::Shutdown;
  end.stats.encode_ns_total = 250000;
  end.stats.snapshot_ns_total = 40000;
  end.stats.diff_ns_total = 12345;
  end.stats.full_transactions = 2;
  end.stats.patch_transactions = 8;
  const auto append = [&](const Bytes &r) {
    bytes.insert(bytes.end(), r.begin(), r.end());
    end.stats.max_record_bytes = std::max<std::uint64_t>(end.stats.max_record_bytes, r.size());
  };
  append(encode_session(session));

  Snapshot s = skeleton_state(vp);

  rs13::Predictor writer, reader;
  Snapshot previous, first;
  int seq = 0;
  for (float x : {8,40,48,48,52,56,56,12,16,32}) {
    s.seq = s.frame = ++seq;
    s.skeletons.clear();
    if (seq >= 6) {
      s.items.mut(1).skeleton = 3;
      s.skeletons.push_back({3, {1,0,0,1,0,0}});
    }
    s.items.mut(0).skeleton = seq == 7 ? 0 : 7;
    if (seq != 7) {
      s.skeletons.push_back({7, {1,0,0,1,0,0, 1,0,0,1,x,0, 1,0,0,1,0,0}});
      if (seq >= 6) {
        auto &f = s.skeletons.back().floats;
        f.insert(f.end(), {1,0,0,1,0,0});
      }
    }
    if (seq == 1) first = s;
    const auto tx = seq == 1 || seq == 9 ? make_full(s) : make_patch(previous, s);
    if (seq == 4) {
      check(tx.skeletons.empty(), "resting pose omitted");
      check(make_patch(first, s).skeletons.size() == 1, "skipped publication compares with viewer");
      auto changed = s;
      changed.skeletons[0].floats[1] = -0.0f;
      check(make_patch(s, changed).skeletons.size() == 1, "signed zero changes the pose bits");
    }
    const auto plain = encode_transaction(tx);
    Bytes wire, recovered;
    check(writer.encode(tx, plain, &wire) == rs13::Status::Ok, "skeleton predict");
    check(reader.decode(wire.data(), wire.size(), &recovered) == rs13::Status::Ok &&
          recovered == plain, "skeleton prediction round trip");
    append(wire);
    previous = s;
  }
  end.stats.bytes_total = bytes.size();
  append(encode_end(end));
  const auto golden = read_file(fixture(name));
  if (golden != bytes) {
    const auto mismatch = std::mismatch(bytes.begin(), bytes.end(), golden.begin(), golden.end());
    std::fprintf(stderr, "%s first difference at %td, got %zu expected %zu bytes\n", name,
                 mismatch.first - bytes.begin(), bytes.size(), golden.size());
  }
  check(golden == bytes, name);
}

void test_point_lights(bool vp) {
  const char *name = vp ? "canvas2d/lights-viewports.rs24" : "canvas2d/lights.rs24";
  const std::string digit = vp ? "5" : "4";
  Session session = scene_session(Encoding::Patch, std::string(30, '0') + "1" + digit,
                                 std::string(29, '0') + "11" + digit, Delivery::OutOfBand);
  session.resources.decode = TextureDecode::Off;
  session.resources.texture_delivery = {};
  session.adoption = {};
  session.canvas2d = Canvas2dInfo{false, 4, -0.5f, 3};
  session.viewports = vp ? ViewportsMode::On : ViewportsMode::Off;
  auto bytes = magic(ProtocolVersion::V24);
  End end;
  end.transactions = 12;
  end.reason = EndReason::Shutdown;
  end.stats.encode_ns_total = 250000;
  end.stats.snapshot_ns_total = 40000;
  end.stats.diff_ns_total = 12345;
  end.stats.full_transactions = 2;
  end.stats.patch_transactions = 10;
  const auto append = [&](const Bytes &r) {
    bytes.insert(bytes.end(), r.begin(), r.end());
    end.stats.max_record_bytes = std::max<std::uint64_t>(end.stats.max_record_bytes, r.size());
  };
  append(encode_session(session));
  Snapshot s = vp ? skeleton_state(true) : mini_state(false);
  s.root_view = RootView{0xffffffffu, false, false, {0.25f, 0.25f, 0.5f, 1}};
  const auto rect = golden::add_texture_rect(true, 6, false, false, {0, 0, 32, 32});
  if (vp) {
    s.skeletons = {{7, {1,0,0,1,0,0, 1,0,0,1,8,0, 1,0,0,1,0,0}}};
    s.viewports[0].canvases = {{1, 0, 0}, {2, 1, 0}};
    s.unsupported = {{"viewport_attach_canvas", false, 0, UnsupportedReason::CanvasLightOrder}};
  } else {
    s.items.mut(0).commands = {rect};
    s.globals = std::make_shared<const std::vector<Param>>(std::vector<Param>{
        golden::make_param("g_float", VariantType::Float, {1.5}),
        golden::make_param("g_mat2", VariantType::PackedFloat32Array, {1, 0, 0, 1}, 4),
        golden::make_param("g_tex", VariantType::Rid, {}, 1, true, 12)});
    TextureEntry canvas;
    canvas.id = 4;
    canvas.kind = TextureKind::Canvas;
    canvas.has_canvas = true;
    canvas.canvas.has_maps = true;
    s.textures.set(canvas);
  }
  s.canvases.mut(0).items = {1, 2};
  CanvasState second;
  second.id = 2;
  second.attached = !vp;
  second.layer = 1;
  second.items = {3};
  s.canvases.set(second);
  s.items.mut(0).light_mask = 0;
  ItemState item = s.items[0];
  item.id = 2;
  item.draw_index = 1;
  item.skeleton = 0;
  item.light_mask = 2;
  s.items.set(item);
  item.id = 3;
  item.parent.id = 2;
  item.draw_index = 0;
  item.xform = kIdentityXform;
  item.commands = {rect};
  item.light_mask = 0xffffffffu;
  s.items.set(item);
  s.textures.set(image(1, golden::kHashA1, "RGBA8", 16, 16, false, 1135));
  TextureEntry unsupported;
  unsupported.id = 2;
  unsupported.status = TextureStatus::Unsupported;
  unsupported.has_reason = true;
  s.textures.set(unsupported);
  TextureEntry freed;
  freed.id = 3;
  freed.status = TextureStatus::Freed;
  s.textures.set(freed);
  constexpr const char *hash_p = "f6627c820b3e0bce58471b2441627478709cf7d6f4886776d91f01ced28d48f3";
  auto image5 = image(5, hash_p, "RGBA8", 8, 8, true, 447);
  if (vp) {
    TextureEntry proxy;
    proxy.id = 5;
    proxy.kind = TextureKind::Proxy;
    proxy.has_target = true;
    proxy.target = 8;
    s.textures.set(proxy);
  } else {
    s.textures.set(image5);
  }
  TextureEntry mapped;
  mapped.id = 6;
  mapped.kind = TextureKind::Canvas;
  mapped.has_canvas = true;
  mapped.canvas.has_diffuse = true;
  mapped.canvas.diffuse = 9;
  mapped.canvas.has_maps = true;
  mapped.canvas.normal = 5;
  mapped.canvas.specular = 1;
  mapped.canvas.shading = {0.5f, 0.5f, 0.5f, 4};
  s.textures.set(mapped);
  image5.id = 8;
  s.textures.set(image5);
  s.textures.set(image(9, golden::kHashA1, "RGBA8", 16, 16, false, 1135));
  s.textures.set(image(12, golden::kHashA2, "RGBA8", 16, 16, false, 1135));
  const auto light = [](std::uint32_t id, std::uint32_t canvas, std::uint32_t order,
                        std::uint32_t texture, int blend = 2) {
    PointLightEntry entry;
    entry.id = id;
    entry.canvas = canvas;
    entry.order = order;
    entry.texture = texture;
    entry.blend = blend;
    entry.item_mask = 0xffffffffu;
    entry.z = {-4096, 4096};
    entry.layers = {-2, 2};
    entry.floats = {1,0,0,1,16,16,1,0,0,1,1,2,1,0,0};
    return entry;
  };
  s.lights = {light(4, 1, vp ? 0 : 1, 9), light(7, 2, vp ? 1 : 0, 5)};
  s.lights[1].floats[6] = 0;
  s.lights[1].floats[7] = 1;
  rs13::Predictor writer, reader;
  Snapshot previous, first;
  for (int seq = 1; seq <= 12; ++seq) {
    s.seq = s.frame = seq;
    switch (seq) {
    case 2: s.lights[0].floats[4] = 20; break;
    case 3: s.lights[0].floats[4] = 25; break;
    case 4: s.lights[0].floats[7] = 0.5f; break;
    case 5:
      if (vp) s.lights[1].floats[4] = 18;
      else { s.lights[0].order = 0; s.lights[1].order = 1; }
      break;
    case 6: s.lights[0].texture = 12; break;
    case 7: s.lights.erase(s.lights.begin()); break;
    case 8: s.lights.insert(s.lights.begin(), light(4, 1, 0, 12, 1)); break;
    case 9:
      s.lights[0].blend = 0;
      s.lights[0].z = {1, -1};
      s.lights[0].layers = {2, -2};
      break;
    case 10: s.items.mut(0).light_mask = 1; break;
    case 12:
      s.lights[0].floats[4] = 32;
      s.lights.push_back(light(9, 2, 2, 9, 0));
      break;
    }
    if (seq == 1) first = s;
    const auto tx = seq == 1 || seq == 11 ? make_full(s) : make_patch(previous, s);
    const auto plain = encode_transaction(tx);
    if (seq == 10) {
      check(tx.lights.empty() && tx.removed_lights.empty() &&
            metadata(plain).find("light_f32") == std::string::npos, "light at rest omitted");
      check(make_patch(first, s).lights.size() == 2, "lights compare with viewer base");
      auto changed = s;
      changed.lights[0].floats[1] = -0.0f;
      check(make_patch(s, changed).lights.size() == 1, "signed zero changes light bits");
      check(tx.items.size() == 1 && tx.items[0].commands_null, "light mask is item state only");
    }
    const auto resolved = resolve(previous, tx);
    const auto rest = make_patch(resolved, s);
    check(rest.lights.empty() && rest.removed_lights.empty(), "light patch resolves snapshot");
    Bytes wire, recovered;
    check(writer.encode(tx, plain, &wire) == rs13::Status::Ok, "light predict");
    check(reader.decode(wire.data(), wire.size(), &recovered) == rs13::Status::Ok &&
          recovered == plain, "light prediction round trip");
    check(rs13::same_history(writer, reader), "light predictor histories agree");
    if (seq == 2) {
      auto history = writer.h1();
      history.lights.erase(4);
      check(!rs13::same_state(history, writer.h1()), "different light history cannot share prediction");
    }
    append(wire);
    previous = s;
  }
  end.stats.bytes_total = bytes.size();
  append(encode_end(end));
  const auto expected = read_file(fixture(name));
  if (expected != bytes) {
    const auto mismatch = std::mismatch(bytes.begin(), bytes.end(), expected.begin(), expected.end());
    std::fprintf(stderr, "%s first difference at %td, got %zu expected %zu bytes\n", name,
                 mismatch.first - bytes.begin(), bytes.size(), expected.size());
  }
  check(expected == bytes, name);
}

void test_canvas2d() {
  Session session = draw_session(Encoding::Patch, std::string(32, 'a'), std::string(32, 'b'),
                                 Delivery::OutOfBand);
  const std::string without = metadata(encode_session(session));
  check(without.find("canvas2d") == std::string::npos, "no grant without the switch");
  session.input_echo = true;
  session.canvas2d = Canvas2dInfo{true, 8, -0.5f};
  check(metadata(encode_session(session))
                .find(R"("input_echo":true,"canvas2d":{"version":1,"mipmap_blend":"nearest",)"
                      R"("anisotropy":8,"mipmap_bias":-0.5})") != std::string::npos,
        "the grant follows input_echo with its ordered keys");

  // Material parameters, instance parameters, map shading, the clear colour, then the shader time.
  const auto canvas_texture = [](std::uint32_t id, std::uint32_t normal, std::uint32_t specular,
                                 const std::array<float, 4> &shading, std::uint64_t version) {
    TextureEntry t;
    t.id = id;
    t.kind = TextureKind::Canvas;
    t.version = version;
    t.has_canvas = true;
    t.canvas.has_maps = true;
    t.canvas.normal = normal;
    t.canvas.specular = specular;
    t.canvas.shading = shading;
    return t;
  };
  Snapshot state = golden::draw_state(15);
  const Bytes plain = encode_transaction(make_full(state));
  {
    std::vector<TextureEntry> textures(state.textures.begin(), state.textures.end());
    textures.push_back(canvas_texture(1000, 1, 0, {0.5f, 0.125f, 0.0f, 8.0f}, 1));
    state.textures = SharedTable<TextureEntry>(textures);
  }
  state.root_view = RootView{19, false, true, {0.25f, 0.5f, 0.75f, 1.0f}};
  const Bytes rooted = encode_transaction(make_full(state));
  const std::vector<double> before = f64_block(plain, 5);
  const std::vector<double> after = f64_block(rooted, 5);
  const bool shaped = state.shader_time && before.size() > 1 && after.size() == before.size() + 8 &&
                      metadata(plain).find(R"("instance_params":[{"name":"glow")") != std::string::npos;
  check(shaped, "a state with instance parameters and shader time gains eight numbers");
  if (shaped) {
    const std::size_t shading_at = before.size() - 1;
    const std::size_t root_at = shading_at + 4;
    std::vector<double> expected(before.begin(), before.end() - 1);
    expected.insert(expected.end(), {0.5, 0.125, 0.0, 8.0, 0.25, 0.5, 0.75, 1.0, *state.shader_time});
    check(after == expected, "map shading, then the clear colour, then the shader time");
    check(metadata(rooted).find(R"("canvas":{"diffuse":null,"filter":"default","repeat":"default",)"
                                R"("normal":1,"specular":null,"f":)" + std::to_string(shading_at) + "}") !=
              std::string::npos,
          "the canvas object carries its maps and points at its own four numbers");
    check(metadata(rooted).find(R"("root_view":{"canvas_cull_mask":19,"snap_2d":[false,true],"f":)" +
                                std::to_string(root_at) + R"(},"shader_time":{"f":)" +
                                std::to_string(root_at + 4) + "}") != std::string::npos,
          "root_view precedes shader_time and points at its own four numbers");
  }

  // The globals: after the instance parameters, before the map shading; their keys before
  // root_view, and both absent when there is nothing to list.
  check(metadata(rooted).find("globals") == std::string::npos, "no globals key without a global");
  Param tint;
  tint.name = "tint";
  tint.type = VariantType::Float;
  tint.floats = {0.375};
  Transaction with_globals = make_full(state);
  with_globals.globals = {tint};
  with_globals.removed_globals = {"gone", "old"};
  with_globals.encoding = Encoding::Patch;
  with_globals.base_seq = with_globals.seq - 1;
  const Bytes global_bytes = encode_transaction(with_globals);
  const std::vector<double> listed = f64_block(global_bytes, 5);
  if (shaped && listed.size() == after.size() + 1) {
    std::vector<double> expected = after;
    expected.insert(expected.begin() + static_cast<std::ptrdiff_t>(before.size() - 1), 0.375);
    check(listed == expected, "a global's floats come before the map shading");
    check(metadata(global_bytes).find(
              R"("globals":[{"name":"tint","type":"float","n":1,"tex":null,"f":)" +
              std::to_string(before.size() - 1) + R"(}],"removed_globals":["gone","old"],"root_view":)") !=
              std::string::npos,
          "globals and removed_globals come before root_view");
  } else {
    check(false, "a listed global adds its numbers");
  }

  session.input_echo = false;
  std::vector<Snapshot> states(5, mini_state());
  for (std::size_t i = 0; i < states.size(); ++i) {
    states[i].seq = states[i].frame = i + 1;
    states[i].root_view = RootView{};
  }
  states[1].root_view->canvas_cull_mask = 3;
  states[2].root_view = states[1].root_view;
  states[2].root_view->snap_2d_transforms = true;
  states[2].unsupported = {{"viewport_set_snap_2d_transforms_to_pixel", false, 0,
                            UnsupportedReason::Snap2d}};
  states[3].root_view = states[1].root_view;
  states[3].root_view->clear_color = {0.25f, 0.5f, 0.75f, 1.0f};
  states[4].root_view = states[3].root_view;
  // Two images and a canvas texture whose normal map, shading and specular map change in turn; the
  // last state has a map that cannot be delivered.
  const std::array<float, 4> white = {1.0f, 1.0f, 1.0f, 1.0f};
  const std::array<float, 4> shaded = {0.5f, 0.25f, 0.0f, 0.125f};
  const TextureEntry entries[] = {canvas_texture(3, 0, 0, white, 1), canvas_texture(3, 1, 0, white, 2),
                                  canvas_texture(3, 1, 0, shaded, 3), canvas_texture(3, 1, 2, shaded, 4),
                                  canvas_texture(3, 0, 2, shaded, 5)};
  for (std::size_t i = 0; i < states.size(); ++i) {
    states[i].textures = SharedTable<TextureEntry>(std::vector<TextureEntry>{
        image(1, std::string(64, 'a'), "RGBA8", 2, 2, false, 33),
        image(2, std::string(64, 'b'), "RGBA8", 2, 2, false, 33), entries[i]});
  }
  states[4].unsupported = {{"canvas_texture_set_channel", false, 0,
                            UnsupportedReason::CanvasTextureChannel}};
  // The globals: every declared type; a changed and an added one, which lifts a shader; that one
  // and another removed, which refuses it again; then the other back.
  const std::vector<Param> typed = typed_globals(1);
  std::vector<Param> changed = typed;
  changed[13].floats = {0.5};
  Param late = changed[13];
  late.name = "late";
  changed.push_back(late);
  std::vector<Param> removed = changed;
  removed.pop_back();
  removed.erase(removed.begin() + 13);
  std::vector<Param> returned = removed;
  returned.insert(returned.begin() + 13, changed[13]);
  const auto shader = [](bool ok, std::uint64_t version) {
    ShaderEntry s = golden::shader_entry(ok ? ShaderStatus::Ok : ShaderStatus::Unsupported, version,
                                         std::string(64, 'c'), 157, !ok,
                                         ShaderReason::ShaderGlobalUniform, false, {},
                                         {ShaderUse::GlobalUniform});
    s.id = 1;
    return s;
  };
  const std::pair<std::vector<Param>, ShaderEntry> turns[] = {
      {typed, shader(false, 1)}, {changed, shader(true, 2)}, {removed, shader(false, 3)},
      {returned, shader(true, 4)}};
  for (const auto &turn : turns) {
    Snapshot next = states.back();
    next.seq = next.frame = states.size() + 1;
    next.globals = std::make_shared<const std::vector<Param>>(turn.first);
    next.shaders = SharedTable<ShaderEntry>(std::vector<ShaderEntry>{turn.second});
    states.push_back(next);
  }
  {
    const Transaction patch = make_patch(states[states.size() - 4], states[states.size() - 3]);
    check(patch.globals.size() == 2 && patch.removed_globals.empty() && patch.shaders.size() == 1,
          "the vector's second patch changes one global, adds one and lifts the shader");
    const Transaction gone = make_patch(states[states.size() - 3], states[states.size() - 2]);
    check(gone.globals.empty() && gone.removed_globals.size() == 2, "the third removes two");
  }
  std::vector<Bytes> records{magic(ProtocolVersion::V24), encode_session(session)};
  End end;
  end.transactions = states.size();
  end.reason = EndReason::Shutdown;
  rs13::Predictor writer;
  for (std::size_t i = 0; i < states.size(); ++i) {
    const Transaction tx = i == 0 ? make_full(states[i]) : make_patch(states[i - 1], states[i]);
    Bytes wire;
    check(writer.encode(tx, encode_transaction(tx), &wire) == rs13::Status::Ok, "canvas2d predict");
    records.push_back(std::move(wire));
  }
  end.stats.full_transactions = 1;
  end.stats.patch_transactions = states.size() - 1;
  for (const Bytes &record : records) {
    end.stats.bytes_total += record.size();
    if (&record != &records.front()) {
      end.stats.max_record_bytes = std::max<std::uint64_t>(end.stats.max_record_bytes, record.size());
    }
  }
  records.push_back(encode_end(end));
  const char *path = std::getenv("GRC_CANVAS2D_RECORDING");
  if (path == nullptr) return;
  std::ofstream out(path, std::ios::binary);
  for (const Bytes &record : records) {
    out.write(reinterpret_cast<const char *>(record.data()),
              static_cast<std::streamsize>(record.size()));
  }
  check(out.good(), "the canvas2d recording is written");
}

}  // namespace

int main() {
  test_skeletons(false);
  test_skeletons(true);
  test_point_lights(false);
  test_point_lights(true);
  test_canvas2d();
  test_draw_and_scene();
  test_hand_built_draw_patches();
  test_uastc_opacity();
  test_astc_entries();
  test_astc_goldens();
  test_patch_u8_rule();
  test_records_from_base_and_target();
  test_multimesh_patch_rules();
  test_session_options();
  test_input_echo_session();
  test_input_echo_ready_record();
  test_input_echo_record();
  test_json_spelling();
  test_refilled_session_viewport();
  test_predictor();
  test_invalid();
  test_zero_runs();
  test_xxh64();
  test_emit_windows();
  std::printf("rs24_codec: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
