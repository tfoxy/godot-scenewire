// Included by rs_live_test.cpp after rs_live_rigid3d_tests.h. The version 2 encoder and session
// against the vectors in rs-core/test/rigid3d, which its make_vectors*.py write without them.
#pragma once

#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <sstream>
#include <unordered_set>

#include "rs_resource_log.h"
#include "rs_resource_store.h"
#include "rs_rigid3d_materials.h"

namespace {
namespace mat = grc::rs::rigid3d::materials;

struct MeshArrays {
  std::vector<std::array<float, 3>> positions;
  std::vector<std::array<float, 2>> uvs;
  std::vector<std::uint32_t> indices;
  std::shared_ptr<const mat::Mesh> make() const { return mat::make_mesh(positions, uvs, indices); }
};

// The vectors' plate: two panels facing +Z, the right one 0.5 nearer, UV over the whole plate.
MeshArrays plate_arrays() {
  MeshArrays a;
  const float panels[2][3] = {{-1.5f, 0, 0}, {0, 1.5f, 0.5f}};
  for (const auto &[x0, x1, z] : panels) {
    a.positions.insert(a.positions.end(),
                       {{x0, 1.5f, z}, {x1, 1.5f, z}, {x1, -1.5f, z}, {x0, -1.5f, z}});
  }
  for (const auto &p : a.positions) {
    a.uvs.push_back({static_cast<float>((double(p[0]) + 1.5) / 3),
                     static_cast<float>((1.5 - double(p[1])) / 3)});
  }
  a.indices = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
  return a;
}

// The vectors' 64x64 texture: sixteen blocks, two of them transparent magenta.
std::vector<std::uint8_t> block_pixels() {
  static constexpr std::uint32_t hole = 0xFF00FF00;  // RGBA
  static constexpr std::uint32_t blocks[4][4] = {
      {0xFF8000FF, 0x00FF00FF, 0x8000FFFF, 0xFFFF00FF},
      {0x0080FFFF, 0xFF0080FF, hole, 0xFFFFFFFF},
      {0x80FF00FF, 0xFF00FFFF, 0x00FF80FF, 0xC0C0C0FF},
      {hole, 0x0000FFFF, 0xFF4040FF, 0x4040FFFF}};
  std::vector<std::uint8_t> pixels;
  for (int y = 0; y < 64; ++y) {
    for (int x = 0; x < 64; ++x) {
      const std::uint32_t rgba = blocks[y / 16][x / 16];
      for (int shift = 24; shift >= 0; shift -= 8)
        pixels.push_back(static_cast<std::uint8_t>(rgba >> shift));
    }
  }
  return pixels;
}

struct MaterialAssets {
  std::shared_ptr<const mat::Mesh> plate = plate_arrays().make();
  std::shared_ptr<const mat::Texture> blocks = mat::make_texture(64, 64, block_pixels());
};

// The scene's states '0' to '4' and 'R', the camera yawed about world Y.
mat::View materials_view(const MaterialAssets &assets, char state, double yaw_degrees = 0) {
  const rigid::Pose identity{1,0,0, 0,1,0, 0,0,1, 0,0,0};
  mat::View v;
  v.camera = identity;
  if (yaw_degrees != 0) {
    const double yaw = yaw_degrees * std::acos(-1.) / 180;
    v.camera[0] = v.camera[8] = static_cast<float>(std::cos(yaw));
    v.camera[2] = static_cast<float>(std::sin(yaw));
    v.camera[6] = -v.camera[2];
  }
  v.fov = 90;
  v.near_clip = 0.1f;
  v.far_clip = 20;
  auto add = [&](float x, float z, bool textured, std::array<float, 3> color) {
    mat::Object &o = v.objects[v.count++];
    o.pose = identity;
    o.pose[9] = x;
    o.pose[11] = z;
    o.mesh = assets.plate;
    o.kind = textured ? mat::Kind::Cutout : mat::Kind::Flat;
    o.color = color;
    if (textured) o.texture = assets.blocks;
  };
  const bool a_textured = state == '1' || state == '2';
  const bool b_textured = state == '2' || state == '3';
  if (state != '3' && state != '4')
    add(0, -3, a_textured, a_textured ? std::array<float, 3>{1, 1, 1} : std::array<float, 3>{1, 0, 0});
  add(2, -5, b_textured, b_textured ? std::array<float, 3>{0, 1, 1} : std::array<float, 3>{0, 0, 1});
  return v;
}

// The rigid3d block of each transaction in a vector: the last block of its record.
std::vector<std::string> materials_blocks(const char *name) {
  const auto raw = rigid_vector(name);
  const std::vector<std::uint8_t> bytes(raw.begin(), raw.end());
  const std::string tag = R"({"name":"rigid3d","type":"u8","count":)";
  std::vector<std::string> blocks;
  for (std::size_t at = 8; at + 8 <= bytes.size();) {
    const std::size_t end = at + 4 + u32le(bytes, at);
    if (end > bytes.size()) break;
    const auto meta = meta_at(bytes, at);
    if (const auto pos = meta.find(tag); pos != std::string::npos) {
      const auto count = std::strtoull(meta.c_str() + pos + tag.size(), nullptr, 10);
      if (count <= end - at) blocks.push_back(raw.substr(end - count, count));
    }
    at = end;
  }
  return blocks;
}

template <typename Bytes>
std::string as_string(const Bytes &bytes) {
  return std::string(bytes.begin(), bytes.end());
}

void test_materials_vectors() {
  const MaterialAssets assets;
  check(assets.plate && assets.blocks, "plate and texture encode");
  if (!assets.plate || !assets.blocks) return;
  check(as_string(*assets.plate->body) == rigid_vector("v2/plate.grg1"), "GRG1 body matches vector");
  check(as_string(*assets.blocks->body) == rigid_vector("v2/texture.grt1"), "GRT1 body matches vector");
  const auto small = mat::make_texture(2, 2, std::vector<std::uint8_t>(16, 255));
  check(small && as_string(*small->body) == rigid_vector("v2/small.grt1"), "small GRT1 body");

  auto compare = [&](const char *file, std::size_t at, char state, double yaw = 0) {
    const auto label = std::string(file) + " #" + std::to_string(at) + " state " + state;
    const auto blocks = materials_blocks(file);
    const auto world = mat::World::make(materials_view(assets, state, yaw), 1, 16777216);
    check(at < blocks.size() && world && as_string(world->bytes()) == blocks[at],
          "block matches " + label);
  };
  const char replay[] = "01234", retire[] = "01R";
  for (std::size_t i = 0; i < 5; ++i) compare("v2/replay.rs24", i, replay[i]);
  for (std::size_t i = 0; i < 3; ++i) compare("v2/retire.rs24", i, retire[i]);
  compare("v2/late.rs24", 0, '2');
  compare("v2/yaw.rs24", 0, '1', 10);
  auto empty_view = materials_view(assets, '4');
  empty_view.count = 0;
  const auto empty = mat::World::make(empty_view, 1, 16777216);
  const auto bounds = materials_blocks("v2/bounds.rs24");
  check(bounds.size() == 2 && bounds[0].size() == 467 && empty && empty->bytes().size() == 63 &&
        as_string(empty->bytes()) == bounds[1] && empty->payloads().empty(), "empty world");
}

void test_materials_tables() {
  const MaterialAssets assets;
  auto shifted = plate_arrays();
  shifted.positions[0][2] = 0.25f;
  const auto second = shifted.make();
  const auto copy = plate_arrays().make();
  const auto small = mat::make_texture(2, 2, std::vector<std::uint8_t>(16, 255));
  check(second && copy && small && copy->hash == assets.plate->hash &&
        second->hash != assets.plate->hash, "one name per content");
  if (!assets.plate || !assets.blocks || !second || !copy || !small) return;
  check(assets.plate->hash == grc::sha256_hex(assets.plate->body->data(), assets.plate->body->size()),
        "name is the hex SHA-256 of the body");

  auto view = materials_view(assets, '2');
  auto world = mat::World::make(view, 7, 16777216);
  check(world && world->generation == 7 && world->payloads().size() == 2 &&
        world->payloads()[0]->hash == assets.plate->hash &&
        world->payloads()[1]->hash == assets.blocks->hash, "shared mesh and texture listed once");

  // Equal content in separate registrations is one entry; a table follows first use.
  view.objects[0].mesh = second;
  view.objects[1].mesh = assets.plate;
  view.objects[1].texture = small;
  view.objects[2] = view.objects[0];
  view.objects[3] = view.objects[1];
  view.objects[3].mesh = copy;
  view.objects[3].texture = assets.blocks;
  view.count = 4;
  world = mat::World::make(view, 1, 16777216);
  check(world && world->bytes().size() == 467 && world->payloads().size() == 4 &&
        world->payloads()[0]->hash == second->hash &&
        world->payloads()[1]->hash == assets.plate->hash &&
        world->payloads()[2]->hash == assets.blocks->hash &&
        world->payloads()[3]->hash == small->hash, "largest block in order of first use");
  if (!world || world->bytes().size() != 467) return;
  const auto &b = world->bytes();
  const std::size_t first = 60 + 1 + 2 * 36 + 1 + 2 * 40 + 1;
  const int expected[4][2] = {{0, 0}, {1, 1}, {0, 0}, {1, 0}};
  bool indices = true;
  for (std::size_t n = 0; n < 4; ++n) {
    indices = indices && b[first + 63 * n + 48] == expected[n][0] &&
              b[first + 63 * n + 62] == expected[n][1];
  }
  check(indices, "object indices name the table entries");
}

void test_materials_refusals() {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  auto shifted = plate_arrays();
  shifted.positions[0][2] = 0.25f;
  const auto second = shifted.make();
  shifted.positions[0][2] = 0.5f;
  const auto third = shifted.make();
  const auto small = mat::make_texture(2, 2, std::vector<std::uint8_t>(16, 255));
  const auto other = mat::make_texture(1, 1, std::vector<std::uint8_t>(4, 255));
  const float nan = std::numeric_limits<float>::quiet_NaN();

  const std::pair<const char *, std::function<void(mat::View &)>> views[] = {
      {"five objects", [](mat::View &v) { v.count = 5; }},
      {"camera pose", [](mat::View &v) { v.camera[9] = 32.001f; }},
      {"field of view", [](mat::View &v) { v.fov = 89; }},
      {"near plane", [](mat::View &v) { v.near_clip = 0.11f; }},
      {"far plane", [](mat::View &v) { v.far_clip = 21; }},
      {"object pose", [](mat::View &v) { v.objects[1].pose[0] = -1; }},
      {"no mesh", [](mat::View &v) { v.objects[1].mesh.reset(); }},
      {"material kind 0", [](mat::View &v) { v.objects[1].kind = mat::Kind{0}; }},
      {"material kind 3", [](mat::View &v) { v.objects[1].kind = mat::Kind{3}; }},
      {"flat with a texture", [](mat::View &v) { v.objects[1].kind = mat::Kind::Flat; }},
      {"cutout without a texture", [](mat::View &v) { v.objects[1].texture.reset(); }},
      {"color above 1", [](mat::View &v) { v.objects[1].color[0] = 1.001f; }},
      {"color below 0", [](mat::View &v) { v.objects[1].color[1] = -0.001f; }},
      {"color not a number", [&](mat::View &v) { v.objects[1].color[2] = nan; }},
      {"third mesh", [&](mat::View &v) {
         v.objects[1].mesh = second;
         v.objects[2] = v.objects[0];
         v.objects[2].mesh = third;
         v.count = 3;
       }},
      {"third texture", [&](mat::View &v) {
         v.objects[1].texture = small;
         v.objects[2] = v.objects[0];
         v.objects[2].texture = other;
         v.count = 3;
       }},
  };
  check(bool(mat::World::make(materials_view(assets, '2'), 1, 16777216)), "unchanged view accepted");
  check(!mat::World::make(materials_view(assets, '2'), 0, 16777216), "refused: no generation");
  for (const auto &[label, change] : views) {
    auto view = materials_view(assets, '2');
    change(view);
    check(!mat::World::make(view, 1, 16777216), std::string("refused: ") + label);
  }

  const auto mesh_bytes = assets.plate->body->size();
  const auto texture_bytes = assets.blocks->body->size();
  check(mat::World::make(materials_view(assets, '0'), 1, mesh_bytes) &&
        !mat::World::make(materials_view(assets, '0'), 1, mesh_bytes - 1),
        "mesh body against max_payload_bytes, inclusive");
  check(mat::World::make(materials_view(assets, '1'), 1, texture_bytes) &&
        !mat::World::make(materials_view(assets, '1'), 1, texture_bytes - 1),
        "texture body against max_payload_bytes, inclusive");

  MeshArrays largest;
  largest.positions.assign(1024, {4, -4, 4});
  largest.uvs.assign(1024, {0, 1});
  largest.indices.assign(3072, 1023);
  MeshArrays smallest;
  smallest.positions = {{0, 1, 0}, {1, 0, 0}, {-1, 0, 0}};
  smallest.uvs = {{0, 0}, {1, 0}, {0, 1}};
  smallest.indices = {0, 1, 2};
  const auto big = largest.make();
  check(big && big->body->size() == 16 + 20 * 1024 + 4 * 3072 && smallest.make(),
        "mesh count and value limits are inclusive");
  const std::pair<const char *, std::function<void(MeshArrays &)>> meshes[] = {
      {"2 vertices", [](MeshArrays &m) { m.positions.resize(2); m.uvs.resize(2); m.indices = {0, 1, 0}; }},
      {"1025 vertices", [](MeshArrays &m) { m.positions.resize(1025); m.uvs.resize(1025); }},
      {"one UV short", [](MeshArrays &m) { m.uvs.pop_back(); }},
      {"no indices", [](MeshArrays &m) { m.indices.clear(); }},
      {"3075 indices", [](MeshArrays &m) { m.indices.resize(3075); }},
      {"4 indices", [](MeshArrays &m) { m.indices = {0, 1, 2, 0}; }},
      {"position outside 4", [](MeshArrays &m) { m.positions[2][1] = -4.001f; }},
      {"position not a number", [&](MeshArrays &m) { m.positions[2][0] = nan; }},
      {"UV above 1", [](MeshArrays &m) { m.uvs[1][0] = 1.001f; }},
      {"UV below 0", [](MeshArrays &m) { m.uvs[1][1] = -0.001f; }},
      {"UV not a number", [&](MeshArrays &m) { m.uvs[1][1] = nan; }},
      {"index past the vertices", [](MeshArrays &m) { m.indices[2] = 3; }},
  };
  for (const auto &[label, change] : meshes) {
    MeshArrays arrays = smallest;
    change(arrays);
    check(!arrays.make(), std::string("refused mesh: ") + label);
  }

  auto texture = [](std::uint32_t w, std::uint32_t h, std::size_t bytes) {
    return mat::make_texture(w, h, std::vector<std::uint8_t>(bytes, 255));
  };
  check(texture(1, 1, 4) && texture(256, 256, 4 * 256 * 256), "texture side limits are inclusive");
  check(!texture(0, 1, 0) && !texture(1, 0, 0) && !texture(257, 1, 1028) && !texture(1, 257, 1028),
        "refused texture: side outside 1..256");
  check(!texture(2, 2, 15) && !texture(2, 2, 17), "refused texture: data length");
}

constexpr std::uint64_t kMaxPayload = 16777216;

// The session the version 2 vectors announce, without the stream fields a connection fills in.
Session materials_session() {
  Session s;
  s.version = ProtocolVersion::V24;
  s.session_id = std::string(32, '2');
  s.engine = {"Godot Engine v4.5.1.stable.official", std::string(64, '0'), "headless", "opengl3",
              "gl_compatibility"};
  s.capture.calibrator_version = 8;
  s.capture.hooks_planned = {"canvas_item_add_rect"};
  s.viewport.logical_size = s.viewport.presentation_size = s.viewport.host_window_size = {640, 360};
  s.viewport.stretch = {StretchMode::Disabled, StretchAspect::Ignore, ScaleMode::Fractional};
  s.viewport.host_size_status = HostSizeStatus::Match;
  s.resources.max_payload_bytes = kMaxPayload;
  s.resources.permitted_formats = {"RGBA8"};
  s.resources.fetch = Fetch::Http;
  s.resources.has_http_path = true;
  s.resources.http_path = "/resources/sha256/";
  s.resources.auth = Auth::Bearer;
  s.resources.mesh_dynamic = {MeshDynamicMode::Off, 4, 0};
  s.materials.shader_policy = ShaderPolicy::ParametersOnly;
  s.features.ops = {"add_rect"};
  s.features.publication = "snapshot-or-patch";
  s.viewports = ViewportsMode::Off;
  s.clear_color = {0, 0, 0, 1};
  s.root_canvas_xform = s.host_final_xform = {1, 0, 0, 1, 0, 0};
  s.host_visible_rect = {0, 0, 640, 360};
  return s;
}

LiveConfig materials_config() {
  LiveConfig cfg;
  cfg.rigid3d = 2;
  return cfg;
}

Captured materials_picture(const MaterialAssets &assets, char state, std::uint64_t frame,
                           std::uint64_t version, double yaw = 0,
                           std::uint64_t max_payload_bytes = kMaxPayload,
                           const grc::rs::PayloadMap &mirror = {}) {
  Captured result = rigid_picture(1, frame);
  result.payloads = mirror;  // the 2D side's bodies, which the snapshot holds before its world
  rigid::attach_world(result,
                      mat::World::make(materials_view(assets, state, yaw), 1, max_payload_bytes));
  const std::string states = "01234R";
  const Color4 hud[] = {{0, 1, 0, 1}, {1, 1, 0, 1}, {0, 1, 1, 1},
                        {1, 1, 1, 1}, {1, 0, 1, 1}, {1, 128.f / 255, 0, 1}};
  ItemState item = result.state.items.front();
  item.content_version = version;
  item.commands = {golden::add_rect({308, 148, 24, 12}, hud[states.find(state)])};
  result.state.items.set(item);
  return result;
}

// The records of a vector file, each with its length prefix, after the file magic.
std::vector<std::string> vector_records(const char *name) {
  const auto raw = rigid_vector(name);
  const std::vector<std::uint8_t> bytes(raw.begin(), raw.end());
  std::vector<std::string> records;
  for (std::size_t at = 8; at + 4 <= bytes.size();) {
    const std::size_t end = at + 4 + u32le(bytes, at);
    if (end > bytes.size()) break;
    records.push_back(raw.substr(at, end - at));
    at = end;
  }
  return records;
}

// A connection's first message, its stream id replaced by the one the vectors use.
std::string first_message(const Hub &hub, const std::vector<Sent> &sent) {
  if (sent.empty()) return {};
  std::string bytes = as_string(sent[0].bytes);
  const auto at = bytes.find(hub.summaries().front().stream_id);
  if (at != std::string::npos) bytes.replace(at, 32, std::string(31, '0') + "1");
  return bytes;
}

// Sends `pictures` one at a time, each after the last was submitted. Returns what was sent.
std::vector<Sent> materials_run(Hub &hub, FakeTransport &t, const std::string &hello,
                                const std::vector<Captured> &pictures) {
  hub.set_rigid3d_generation(1);
  rigid_open(hub, hello);
  std::uint64_t seq = 0;
  for (const auto &picture : pictures) {
    rigid_frame(hub, picture, picture.state.frame);
    hub.on_event(text(1, ack(hub.summaries().front().stream_id, ++seq, "submitted")),
                 picture.state.frame + 1);
  }
  return t.of(Sent::Binary);
}

// The fixture's registration as a host hands it over: both objects on one plate, A flat red and
// B textured.
mat::ViewData registration_data() {
  const auto plate = plate_arrays();
  mat::ViewData data;
  data.camera = {1,0,0, 0,1,0, 0,0,1, 0,0,0};
  data.fov = 90;
  data.near_clip = 0.1f;
  data.far_clip = 20;
  data.meshes = {{plate.positions, plate.uvs, plate.indices}};
  data.textures = {{64, 64, block_pixels()}};
  data.objects.resize(2);
  data.objects[0] = {{1,0,0, 0,1,0, 0,0,1, 0,0,-3}, 0, {1, 0, 0, 1}, -1};
  data.objects[1] = {{1,0,0, 0,1,0, 0,0,1, 2,0,-5}, 0, {0, 1, 1, 1}, 0};
  return data;
}

void test_materials_registration() {
  constexpr std::uint64_t limit = 16777216;
  const std::vector<std::string> formats{"L8", "RGBA8"};
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  const auto data = registration_data();
  const auto world = mat::register_world(data, 7, limit, formats, nullptr);
  auto expected_view = materials_view(assets, '0');
  expected_view.objects[1] = materials_view(assets, '2').objects[1];
  const auto expected = mat::World::make(expected_view, 7, limit);
  check(world && expected && world->version == 2 && world->generation == 7 &&
        world->max_payload_bytes == limit && world->bytes() == expected->bytes() &&
        world->payloads().size() == 2, "registration makes the block of its view");
  if (!world || world->payloads().size() != 2) return;

  // Replacements keep the objects of the bodies they still name.
  auto moved = data;
  moved.camera[9] = 1;
  moved.objects[0].pose[9] = 1;
  const auto next = mat::register_world(moved, 7, limit, formats, world.get());
  check(next && next->bytes() != world->bytes() && next->payloads() == world->payloads(),
        "unchanged mesh and texture stay one object across a replacement");
  auto repainted = data;
  repainted.textures[0].data[0] = 0;
  const auto painted = mat::register_world(repainted, 7, limit, formats, world.get());
  check(painted && painted->payloads().size() == 2 &&
        painted->payloads()[0] == world->payloads()[0] &&
        painted->payloads()[1] != world->payloads()[1] &&
        painted->payloads()[1]->hash != world->payloads()[1]->hash,
        "a changed texture is a new body beside the kept mesh");
  auto reshaped = data;
  reshaped.meshes[0].vertices[0][2] = 0.25f;
  const auto shaped = mat::register_world(reshaped, 7, limit, formats, world.get());
  check(shaped && shaped->payloads().size() == 2 &&
        shaped->payloads()[0] != world->payloads()[0] &&
        shaped->payloads()[1] == world->payloads()[1],
        "a changed mesh is a new body beside the kept texture");
  const auto fresh = mat::register_world(data, 7, limit, formats, nullptr);
  check(fresh && fresh->bytes() == world->bytes() && fresh->payloads()[0] != world->payloads()[0],
        "without a current world the bodies are made anew");
  // A version 1 world names no body, so there is nothing to take from it.
  rigid::View quads;
  quads.camera = data.camera;
  quads.fov = 90;
  quads.near_clip = 0.1f;
  quads.far_clip = 20;
  const auto version_1 = rigid::World::make(quads, 7);
  check(version_1 && mat::register_world(data, 7, limit, formats, version_1.get()),
        "a version 1 world as the current one");

  const auto texture_bytes = world->payloads()[1]->body->identity_size();
  const auto mesh_bytes = world->payloads()[0]->body->identity_size();
  check(mat::register_world(data, 7, texture_bytes, formats, nullptr) &&
        !mat::register_world(data, 7, texture_bytes - 1, formats, nullptr),
        "registration refuses a texture above max_payload_bytes");
  auto plain = data;
  plain.textures.clear();
  plain.objects[1].texture = -1;
  check(mat::register_world(plain, 7, mesh_bytes, formats, nullptr) &&
        !mat::register_world(plain, 7, mesh_bytes - 1, formats, nullptr),
        "registration refuses a mesh above max_payload_bytes");
  check(!mat::register_world(data, 7, texture_bytes - 1, formats, world.get()),
        "a reused body is held to the limit too");

  // World textures are sent as RGBA8, so a session without it takes flat views only.
  const std::vector<std::string> no_rgba8{"L8", "RGB8"};
  check(!mat::register_world(data, 7, limit, no_rgba8, nullptr) &&
        !mat::register_world(data, 7, limit, {}, nullptr),
        "registration refuses a texture without RGBA8");
  const auto flat = mat::register_world(plain, 7, limit, no_rgba8, nullptr);
  check(flat && flat->payloads().size() == 1, "a flat view needs no RGBA8");
  check(!mat::register_world(data, 7, limit, no_rgba8, flat.get()) &&
        !mat::register_world(data, 7, limit, no_rgba8, world.get()),
        "no texture without RGBA8 after a flat view, nor a reused one");

  mat::ViewData none = data;
  none.meshes.clear();
  none.textures.clear();
  none.objects.clear();
  const auto empty = mat::register_world(none, 7, limit, formats, world.get());
  check(empty && empty->bytes().size() == 63 && empty->payloads().empty(), "empty registration");

  auto two = data;
  two.meshes.push_back(reshaped.meshes[0]);
  two.textures.push_back(repainted.textures[0]);
  two.objects.push_back(two.objects[1]);
  two.objects.push_back(two.objects[1]);
  two.objects[2].mesh = 1;
  two.objects[3].texture = 1;
  const auto full = mat::register_world(two, 7, limit, formats, nullptr);
  check(full && full->payloads().size() == 4, "two meshes, two textures, four objects");

  const std::pair<const char *, std::function<void(mat::ViewData &)>> refusals[] = {
      {"three meshes", [](mat::ViewData &v) {
         v.meshes.resize(3, v.meshes[0]);
         v.objects.resize(3, v.objects[0]);
         v.objects[1].mesh = 1;
         v.objects[2].mesh = 2;
       }},
      {"three textures", [](mat::ViewData &v) {
         v.textures.resize(3, v.textures[0]);
         v.objects.resize(3, v.objects[1]);
         v.objects[0].texture = 1;
         v.objects[2].texture = 2;
       }},
      {"five objects", [](mat::ViewData &v) { v.objects.resize(5, v.objects[0]); }},
      {"mesh index below 0", [](mat::ViewData &v) { v.objects[1].mesh = -1; }},
      {"mesh index past the list", [](mat::ViewData &v) { v.objects[1].mesh = 1; }},
      {"texture index below -1", [](mat::ViewData &v) { v.objects[0].texture = -2; }},
      {"texture index past the list", [](mat::ViewData &v) { v.objects[0].texture = 1; }},
      {"unused mesh", [](mat::ViewData &v) { v.meshes.push_back(v.meshes[0]); }},
      {"unused texture", [](mat::ViewData &v) { v.objects[1].texture = -1; }},
      {"mesh without objects", [](mat::ViewData &v) { v.textures.clear(); v.objects.clear(); }},
      {"color alpha below 1", [](mat::ViewData &v) { v.objects[1].color[3] = 0.5f; }},
      {"color alpha above 1", [](mat::ViewData &v) { v.objects[0].color[3] = 1.001f; }},
      {"color component", [](mat::ViewData &v) { v.objects[0].color[2] = 2; }},
      {"mesh rule", [](mat::ViewData &v) { v.meshes[0].indices[0] = 8; }},
      {"UV count", [](mat::ViewData &v) { v.meshes[0].uvs.pop_back(); }},
      {"pixel length", [](mat::ViewData &v) { v.textures[0].data.pop_back(); }},
      {"texture side", [](mat::ViewData &v) { v.textures[0].width = 0; }},
      {"object pose", [](mat::ViewData &v) { v.objects[1].pose[0] = 2; }},
      {"field of view", [](mat::ViewData &v) { v.fov = 89; }},
  };
  for (const auto &[label, change] : refusals) {
    auto view = registration_data();
    change(view);
    check(!mat::register_world(view, 7, limit, formats, world.get()),
          std::string("registration refused: ") + label);
  }
  check(!mat::register_world(data, 0, limit, formats, nullptr), "registration refused: no generation");
}

void test_materials_session_records() {
  const std::pair<const char *, std::uint32_t> files[] = {
      {"v2/replay.rs24", 1}, {"v2/late.rs24", 2}, {"v2/yaw.rs24", 3}, {"v2/retire.rs24", 4}};
  for (const auto &[file, connection] : files) {
    Session s = materials_session();
    s.rigid3d = 2;
    s.stream = {std::string(31, '0') + std::to_string(connection), true, connection,
                Transport::Websocket, Encoding::Patch};
    const auto records = vector_records(file);
    check(!records.empty() && as_string(encode_session(s)) == records[0],
          std::string("whole version 2 session record matches ") + file);
  }

  // Without the grant the same session differs by the key and the fourth payload name only.
  Session s = materials_session();
  s.stream = {std::string(31, '0') + "1", true, 1, Transport::Websocket, Encoding::Patch};
  const auto records = vector_records("v2/replay.rs24");
  if (records.empty()) return;
  const std::vector<std::uint8_t> granted(records[0].begin(), records[0].end());
  std::string expected = meta_at(granted, 0);
  for (const std::string removed : {R"("render-stream-mesh3d/1",)", R"(,"rigid3d":2)"}) {
    const auto at = expected.find(removed);
    check(at != std::string::npos, "vector session holds " + removed);
    if (at != std::string::npos) expected.erase(at, removed.size());
  }
  const auto plain = encode_session(s);
  check(meta_at(plain, 0) == expected, "ordinary session keeps its three payload names");
  s.rigid3d = 1;
  check(has(meta_at(encode_session(s), 0),
            R"(["render-stream-mesh/1","render-stream-shader/1","render-stream-texture/1"])"),
        "version 1 session keeps its three payload names");
}

void test_materials_version_1_session(const std::string &hello) {
  Session s = materials_session();
  s.session_id = std::string(32, '1');
  s.resources.delivery = Delivery::Inline;
  s.resources.inline_max_bytes = kMaxPayload;
  s.resources.fetch = Fetch::None;
  s.resources.has_http_path = false;
  s.resources.http_path.clear();
  s.resources.auth = Auth::None;
  FakeTransport t;
  Hub hub(&t, rigid_config(), s);
  const auto sent = materials_run(hub, t, hello, {rigid_picture(1, 10)});
  const std::string magic_bytes = as_string(magic(ProtocolVersion::V24));
  const auto records = vector_records("replay.rs24");
  check(sent.size() == 2 && !records.empty() && first_message(hub, sent) == magic_bytes + records[0],
        "version 1 session record matches its vector");
}

void test_materials_delivery(const std::string &hello) {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  struct File {
    const char *name;
    const char *states;
    double yaw;
  };
  const File files[] = {{"v2/replay.rs24", "01234", 0}, {"v2/retire.rs24", "01R", 0},
                        {"v2/late.rs24", "2", 0}, {"v2/yaw.rs24", "1", 10}};
  for (const auto &file : files) {
    std::vector<Captured> pictures;
    for (std::size_t i = 0; file.states[i]; ++i)
      pictures.push_back(materials_picture(assets, file.states[i], 10 * (i + 1), i + 1, file.yaw));
    FakeTransport t;
    Hub hub(&t, materials_config(), materials_session());
    const auto sent = materials_run(hub, t, hello, pictures);
    const auto records = vector_records(file.name);
    const std::string label = std::string(" matches ") + file.name;
    check(sent.size() == pictures.size() + 1 && records.size() == pictures.size() + 1,
          "session and transactions only" + label);
    if (sent.size() != records.size() || sent.empty()) continue;
    // The session's connection number is the hub's own; test_materials_session_records
    // compares the records of the other files.
    if (std::string(file.name) == "v2/replay.rs24") {
      check(first_message(hub, sent) == as_string(magic(ProtocolVersion::V24)) + records[0],
            "session message" + label);
    }
    for (std::size_t i = 1; i < sent.size(); ++i)
      check(as_string(sent[i].bytes) == records[i],
            "transaction " + std::to_string(i) + label);
    check(hub.summaries().front().resource_records == 0, "no resource record" + label);
  }
}

void test_materials_negotiation(const std::string &hello_1, const std::string &hello_2) {
  auto refused = [](const std::string &offer, int host, const std::string &detail) {
    FakeTransport t;
    LiveConfig cfg;
    cfg.rigid3d = host;
    Hub hub(&t, cfg, materials_session());
    hub.set_rigid3d_generation(1);
    rigid_open(hub, offer);
    rigid_frame(hub, rigid_picture(1, 10), 10);
    const auto closes = t.of(Sent::Close);
    const auto errors = t.of(Sent::Text);
    const auto label = "host " + std::to_string(host) + " refuses " + offer;
    check(t.of(Sent::Binary).empty() && closes.size() == 1 && closes[0].code == 1002 &&
          closes[0].text == "protocol", label);
    check(errors.size() == 1 && has(errors[0].text, detail), label + ": " + detail);
  };
  auto with = [](std::string offer, const std::string &from, const std::string &to) {
    const auto at = offer.find(from);
    check(at != std::string::npos, "hello mutation " + from);
    if (at != std::string::npos) offer.replace(at, from.size(), to);
    return offer;
  };
  const std::string key_2 = R"("rigid3d":2)";
  const std::string expect_1 = "rigid3d must be integer 1 and last";
  const std::string expect_2 = "rigid3d must be integer 2 and last";
  refused(hello_2, 1, expect_1);
  refused(hello_1, 2, expect_2);
  refused(with(hello_2, key_2, R"("rigid3d":3)"), 1, expect_1);
  for (const char *value : {"3", "0", "true", R"("2")"})
    refused(with(hello_2, key_2, std::string(R"("rigid3d":)") + value), 2, expect_2);
  refused(with(hello_2, key_2, key_2 + "," + key_2), 2, "");
  refused(with(hello_2, R"("gpu_formats":"none",)" + key_2, key_2 + R"(,"gpu_formats":"none")"),
          2, expect_2);
  refused(with(hello_2, "," + key_2, ""), 2, "incompatible rigid3d hello");
  refused(with(hello_2, key_2, R"("input_echo":true,)" + key_2), 2, "incompatible rigid3d hello");
  refused(hello_2, 0, "rigid3d");
  for (const auto &[offer, host] : {std::pair{hello_1, 1}, std::pair{hello_2, 2}})
    refused(with(offer, R"("native")", R"("gsw-canvas")"), host, "incompatible rigid3d hello");
  refused(hello_2, 3, "rigid3d must be integer 3 and last");

  for (int version : {1, 2}) {
    ControlMessage message;
    std::string error;
    check(parse_control(version == 1 ? hello_1 : hello_2, &message, &error, ProtocolVersion::V24,
                        false, version) && message.rigid3d == version,
          "the parsed offer is the version " + std::to_string(version) + " " + error);
  }
}

std::string hello_version_3(std::string hello_2, const std::string &kind = "native") {
  hello_2.replace(hello_2.find(R"("rigid3d":2)"), 11, R"("rigid3d":3)");
  hello_2.replace(hello_2.find(R"("native")"), 8, "\"" + kind + "\"");
  return hello_2;
}

// Version 3 goes to both kinds of receiver, with version 2's pictures. Its session states what the
// host set for missing resources.
void test_materials_version_3(const std::string &hello_2) {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  const auto grants = vector_records("v2/v3-grants.rs24");
  const auto pictures = vector_records("v2/replay.rs24");
  if (grants.size() != 2 || pictures.size() < 3) return check(false, "version 3 vectors");
  for (const char *kind : {"native", "gsw-canvas", "web-export"}) {
    for (const bool solid : {false, true}) {
      const std::string label = std::string(kind) + (solid ? " solid" : " omit");
      LiveConfig cfg;
      cfg.rigid3d = 3;
      Session session = materials_session();
      session.rigid3d_missing_solid = solid;
      FakeTransport t;
      Hub hub(&t, cfg, session);
      const auto sent = materials_run(hub, t, hello_version_3(hello_2, kind),
                                      {materials_picture(assets, '0', 10, 1),
                                       materials_picture(assets, '1', 20, 2)});
      if (std::string(kind) == "web-export") {
        check(sent.empty() && t.of(Sent::Close).size() == 1, "version 3 refuses " + label);
        continue;
      }
      check(sent.size() == 3 &&
                first_message(hub, sent) == as_string(magic(ProtocolVersion::V24)) + grants[solid],
            "version 3 session of " + label);
      for (std::size_t i = 1; i < sent.size(); ++i)
        check(as_string(sent[i].bytes) == pictures[i], "version 3 picture for " + label);
    }
  }
}

// A session of version 2 or 3 cannot be granted by a host whose resources would travel in the stream,
// or could not be fetched with a token. Other sessions keep their present checks.
void test_materials_session_resources(const std::string &hello_1, const std::string &hello_2) {
  const std::pair<const char *, std::function<void(Session &)>> changes[] = {
      {"an inline limit of 1", [](Session &s) { s.resources.inline_max_bytes = 1; }},
      {"no bearer auth", [](Session &s) { s.resources.auth = Auth::None; }},
      {"no HTTP fetch", [](Session &s) { s.resources.fetch = Fetch::Directory; }}};
  for (const auto &[label, change] : changes) {
    for (int version : {1, 2, 3}) {
      Session session = materials_session();
      change(session);
      FakeTransport t;
      LiveConfig cfg;
      cfg.rigid3d = version;
      Hub hub(&t, cfg, session);
      hub.set_rigid3d_generation(1);
      rigid_open(hub, version == 1 ? hello_1 : version == 2 ? hello_2 : hello_version_3(hello_2));
      const MaterialAssets assets;
      rigid_frame(hub, version == 1 ? rigid_picture(1, 10) : materials_picture(assets, '0', 10, 1),
                  10);
      const auto errors = t.of(Sent::Text);
      if (version == 1) {
        check(t.of(Sent::Binary).size() == 2 && errors.empty(),
              std::string("version 1 is granted with ") + label);
      } else {
        check(t.of(Sent::Binary).empty() && t.of(Sent::Close).size() == 1 && errors.size() == 1 &&
              has(errors[0].text, "rigid3d " + std::to_string(version) +
                                      " requires HTTP resources, bearer auth and no inline payloads"),
              "version " + std::to_string(version) + " is refused with " + label);
      }
    }
  }
}

// A missing world, one of the other version and one checked against another payload limit are
// not sent, before the session and after it.
void test_materials_world_match(const std::string &hello_1, const std::string &hello_2) {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  for (int version : {1, 2}) {
    auto own = [&](std::uint64_t frame) {
      return version == 1 ? rigid_picture(1, frame) : materials_picture(assets, '0', frame, 1);
    };
    std::vector<std::pair<const char *, Captured>> wrong;
    wrong.push_back({"no world", rigid_picture(1, 0)});
    wrong.back().second.rigid3d.reset();
    wrong.push_back({"the other version", version == 1 ? materials_picture(assets, '0', 0, 1)
                                                       : rigid_picture(1, 0)});
    if (version == 2) {
      wrong.push_back({"a lower limit", materials_picture(assets, '0', 0, 1, 0, kMaxPayload - 1)});
      wrong.push_back({"a higher limit", materials_picture(assets, '0', 0, 1, 0, kMaxPayload + 1)});
    }
    FakeTransport t;
    LiveConfig cfg;
    cfg.rigid3d = version;
    Hub hub(&t, cfg, materials_session());
    hub.set_rigid3d_generation(1);
    rigid_open(hub, version == 1 ? hello_1 : hello_2);
    std::uint64_t frame = 10;
    auto offer_wrong = [&](std::size_t expected, const char *when) {
      for (auto &[label, picture] : wrong) {
        picture.state.frame = ++frame;
        rigid_frame(hub, picture, frame);
        check(t.of(Sent::Binary).size() == expected && t.of(Sent::Close).empty(),
              "version " + std::to_string(version) + " does not send " + label + " " + when);
      }
    };
    offer_wrong(0, "before the session");
    ++frame;
    rigid_frame(hub, own(frame), frame);
    check(t.of(Sent::Binary).size() == 2, "its own world is sent");
    hub.on_event(text(1, ack(hub.summaries().front().stream_id, 1, "submitted")), frame);
    offer_wrong(2, "after it");
    ++frame;
    rigid_frame(hub, own(frame), frame);
    check(t.of(Sent::Binary).size() == 3, "its next own world is sent");
  }
}

std::vector<const grc::rs::PayloadMap *> map_refs(const std::vector<grc::rs::PayloadMap> &maps) {
  std::vector<const grc::rs::PayloadMap *> out;
  for (const auto &map : maps) out.push_back(&map);
  return out;
}

// Frame callbacks over the real hub and store, in entry_frame.cpp's order: take a snapshot while
// somebody reads the stream, pin what may be sent, let the hub send, then retire what neither the
// current picture nor an outstanding one names. Serve events become resource log rows as there.
struct MaterialServe {
  const MaterialAssets &assets;
  const std::string hello;
  FakeTransport t;
  Hub hub;
  grc::rs::ServedResources served;
  std::uint64_t frame = 9;
  std::string budget_shadow;
  std::map<std::uint32_t, std::uint64_t> sent;  // by connection

  MaterialServe(const MaterialAssets &a, std::string offer)
      : assets(a), hello(std::move(offer)), hub(&t, config(), materials_session()) {
    hub.set_rigid3d_generation(1);
    served.set_shadow(true);
    grc::rs::resource_log().start(0, 1);
  }
  ~MaterialServe() { grc::rs::resource_log().stop(); }
  static LiveConfig config() {
    LiveConfig cfg = materials_config();
    cfg.auth_token = std::string(64, 'a');
    return cfg;
  }
  void open(std::uint32_t id) {
    auto offer = hello;
    offer.replace(offer.find("null"), 4, "\"" + config().auth_token + "\"");
    rigid_open(hub, offer, frame, "ws", id);
  }
  // One callback with `state` as the host's current one, on the 2D payloads `mirror`.
  void step(char state, const grc::rs::PayloadMap &mirror = {}) {
    ++frame;
    const std::uint64_t now = frame * 100000000ULL;  // every callback is due under the rate
    std::shared_ptr<const Captured> current;
    std::vector<grc::rs::ServeEvent> events;
    if (hub.has_viewer()) {
      const bool wanted = hub.wants_snapshot(frame, now);
      const auto taken = std::make_shared<const Captured>(
          materials_picture(assets, state, frame, frame, 0, kMaxPayload, mirror));
      if (wanted) current = taken;
      const auto held = hub.held_serving_payloads();
      auto sendable = map_refs(held);
      const auto payloads = taken->serving_payloads();
      sendable.insert(sendable.begin(), &payloads);
      served.pin(sendable, frame, &events);
      std::uint64_t bytes = 0;
      check(publication_fits(*taken, nullptr, &hub, &served, ~0ULL, bytes, &budget_shadow),
            "the budget takes the picture");
      hub.on_frame_shared(frame, now, current, frame, 1000);
      const auto outstanding = hub.outstanding_serving_payloads();
      served.retire(payloads, map_refs(outstanding), frame, &events);
    } else {
      hub.on_frame_shared(frame, now, nullptr, frame, 0);
    }
    grc::rs::TapContext ctx;
    ctx.frame = frame;
    for (const auto &e : events)
      grc::rs::resource_log().serve_event(ctx, e.op, e.hash, e.bytes, e.reason, 0, -1, e.sabotage);
  }
  // Submits the connection's `seq`th transaction.
  void submit(std::uint32_t id, std::uint64_t seq) {
    for (const auto &s : hub.summaries()) {
      if (s.connection == id) hub.on_event(text(id, ack(s.stream_id, seq, "submitted")), frame);
    }
  }
  std::size_t transactions(std::uint32_t id) const {
    std::size_t count = 0;
    for (const auto &m : t.of(Sent::Binary))
      if (m.conn == id) ++count;
    return count == 0 ? 0 : count - 1;  // less the session
  }
  // The log's pin and retire rows since the last call, as "op name frame reason bytes".
  std::vector<std::string> rows() {
    std::istringstream lines(grc::rs::resource_log().take_lines());
    std::vector<std::string> out;
    auto field = [](const std::string &line, const std::string &key) {
      auto at = line.find("\"" + key + "\":");
      if (at == std::string::npos) return std::string();
      at += key.size() + 3;
      if (line[at] == '"') return line.substr(at + 1, line.find('"', at + 1) - at - 1);
      return line.substr(at, line.find_first_of(",}", at) - at);
    };
    for (std::string line; std::getline(lines, line);) {
      const auto hash = field(line, "hash");
      const std::string name = hash == assets.plate->hash    ? "P"
                               : hash == assets.blocks->hash ? "T"
                                                             : hash;
      out.push_back(field(line, "op") + " " + name + " " + field(line, "frame") + " " +
                    field(line, "reason") + " " + field(line, "payload_bytes"));
    }
    std::sort(out.begin(), out.end(), row_order);  // one callback's events come in hash order
    return out;
  }
  // By frame, then text.
  static bool row_order(const std::string &a, const std::string &b) {
    auto at = [](const std::string &row) { return std::stoull(row.substr(row.find(' ', row.find(' ') + 1) + 1)); };
    return std::pair(at(a), a) < std::pair(at(b), b);
  }
  std::string row(const char *op, const char *name, std::uint64_t at) const {
    const auto &body = std::string(name) == "P" ? assets.plate->body : assets.blocks->body;
    return std::string(op) + " " + name + " " + std::to_string(at) + " " +
           (std::string(op) == "pin" ? "current" : "superseded") + " " +
           std::to_string(body->identity_size());
  }
  // What a GET gets: 404 is a null body that is not unavailable.
  bool answers(const std::string &hash) {
    return served.lookup_body(hash, grc::live::Coding::Identity).bytes != nullptr;
  }
  bool gone(const std::string &hash) {
    const auto body = served.lookup_body(hash, grc::live::Coding::Identity);
    return body.bytes == nullptr && !body.unavailable && !served.contains(hash);
  }
  bool clean() const { return budget_shadow.empty() && served.shadow_failure().empty(); }
};

using Rows = std::vector<std::string>;

void test_materials_attach() {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  const auto first = materials_picture(assets, '1', 10, 1);
  const auto second = materials_picture(assets, '2', 11, 2);
  check(first.payloads.size() == 2 && second.payloads.size() == 2, "a picture holds P and T once");
  for (const auto *picture : {&first, &second}) {
    const auto p = picture->payloads.find(assets.plate->hash);
    const auto t = picture->payloads.find(assets.blocks->hash);
    check(p != picture->payloads.end() && p->second == assets.plate->body &&
          t != picture->payloads.end() && t->second == assets.blocks->body,
          "every picture holds the world's own body objects");
    check(picture->serving_payloads().same(picture->payloads), "the serving view holds them");
  }
  check(materials_picture(assets, '0', 10, 1).payloads.size() == 1, "an untextured picture holds P");

  // The 2D side's body under the same hash stays, and names other bodies as they were.
  const auto two_d = std::make_shared<grc::rs::PayloadBytes>(
      std::vector<std::uint8_t>(assets.blocks->body->begin(), assets.blocks->body->end()));
  const grc::rs::PayloadMap mirror = {{assets.blocks->hash, two_d}, {kH1, two_d}};
  const auto both = materials_picture(assets, '1', 10, 1, 0, kMaxPayload, mirror);
  const auto kept = both.payloads.find(assets.blocks->hash);
  check(both.payloads.size() == 3 && mirror.size() == 2 && kept != both.payloads.end() &&
        kept->second == two_d, "a body the 2D side holds stays as it is; its map is untouched");

  // Dynamic mesh backing stays out of the serving view; the world's bodies are in it.
  Captured dynamic;
  dynamic.payloads = {{kH1, two_d}, {kH2, two_d}};
  dynamic.serving_source = dynamic.payloads;
  dynamic.serving_map = {{kH2, two_d}};
  dynamic.dynamic_only.emplace(kH1, true);
  rigid::attach_world(dynamic, first.rigid3d);
  const auto view = dynamic.serving_payloads();
  check(view.size() == 3 && view.count(kH1) == 0 && view.count(assets.plate->hash) == 1 &&
        view.count(assets.blocks->hash) == 1, "the serving view beside dynamic backing");

  Captured version_1 = rigid_picture(1, 10);
  const auto world = version_1.rigid3d;
  const grc::rs::PayloadMap before = {{kH1, two_d}};
  version_1.payloads = before;
  rigid::attach_world(version_1, world);
  check(version_1.rigid3d == world && version_1.payloads.same(before),
        "a version 1 world leaves the payload map as it was");
  rigid::attach_world(version_1, nullptr);
  check(!version_1.rigid3d && version_1.payloads.same(before), "and so does no world");
}

// The store and the HTTP answer for the two body kinds.
void test_materials_bodies(const std::string &hello) {
  using grc::live::Coding;
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  const auto vector_p = rigid_vector("v2/plate.grg1");
  const auto vector_t = rigid_vector("v2/texture.grt1");
  check(!assets.plate->body->coded() && assets.blocks->body->coded() &&
        assets.blocks->body->size() < vector_t.size() &&
        assets.blocks->body->identity_size() == vector_t.size(),
        "the texture is coded at rest and the mesh is not");
  grc::rs::RestCensus census;
  MaterialServe host(assets, hello);
  host.open(1);
  host.step('1');
  std::unordered_set<const void *> seen;
  host.served.census(&census, &seen);
  check(census.bodies == 1 && census.coded == 1 && census.untried == 0,
        "the at-rest census finds the texture coded");

  for (const Coding accepted : {Coding::Identity, Coding::Zstd, Coding::Gzip}) {
    const auto p = host.served.lookup_body(assets.plate->hash, accepted);
    check(p.bytes && p.coding == Coding::Identity && as_string(*p.bytes) == vector_p &&
          p.identity_bytes == vector_p.size(), "P is served as it is");
  }
  const auto zstd = host.served.lookup_body(assets.blocks->hash, Coding::Zstd);
  check(zstd.bytes == assets.blocks->body && zstd.coding == Coding::Zstd &&
        zstd.identity_bytes == vector_t.size(), "a zstd GET of T gets the stored body");
  // No sibling pool here, so a gzip GET gets the identity, as for any texture body.
  for (const Coding accepted : {Coding::Identity, Coding::Gzip}) {
    const auto body = host.served.lookup_body(assets.blocks->hash, accepted);
    check(body.bytes && body.coding == Coding::Identity && as_string(*body.bytes) == vector_t,
          "an identity GET of T gets the vector's bytes");
  }
  check(host.gone(kH1), "an unknown hash answers 404");
}

void test_materials_retire(const std::string &hello) {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  MaterialServe host(assets, hello);
  host.open(1);
  host.step('0');  // frame 10
  host.submit(1, 1);
  host.step('1');  // frame 11, seq 2, left unacknowledged
  check(host.transactions(1) == 2, "state 1 was sent");
  check(host.rows() == Rows{host.row("pin", "P", 10), host.row("pin", "T", 11)},
        "rows: P then T pinned");
  for (int n = 0; n < 35; ++n) host.step('R');
  check(host.transactions(1) == 2 && host.answers(assets.blocks->hash) &&
        host.answers(assets.plate->hash) && host.rows().empty(),
        "T is served over 35 captured frames without it, while state 1 is unacknowledged");
  std::uint64_t bytes = 0;
  const auto without = materials_picture(assets, 'R', host.frame, host.frame);
  publication_fits(without, nullptr, &host.hub, &host.served, ~0ULL, bytes, &host.budget_shadow);
  check(bytes == assets.plate->body->held_bytes() + assets.blocks->body->held_bytes(),
        "the budget counts P and T once each, as held");
  check(!publication_fits(without, nullptr, &host.hub, &host.served, bytes - 1, bytes, nullptr),
        "and T is part of the limit while it is held");
  host.submit(1, 2);
  check(host.answers(assets.blocks->hash), "an acknowledged picture still names T");
  host.step('R');  // frame 47: state R replaces state 1
  check(host.transactions(1) == 3 && host.gone(assets.blocks->hash) &&
        host.answers(assets.plate->hash), "T answers 404 and P 200 once state 1 is replaced");
  check(host.rows() == Rows{host.row("retire", "T", 47)}, "rows: T retired when replaced");
  check(host.clean(), "the store and the budget agree with the full walk");
}

void test_materials_never_sent(const std::string &hello) {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  MaterialServe host(assets, hello);
  host.step('1');  // no viewer: no snapshot is taken
  check(host.served.retained() == 0 && host.rows().empty(), "nothing is pinned without a viewer");
  host.open(1);
  host.step('0');  // frame 11, unacknowledged: nothing newer can be sent
  host.step('1');
  host.step('2');
  check(host.answers(assets.blocks->hash), "the current picture's T is served before it is sent");
  host.step('0');  // frame 14
  check(host.transactions(1) == 1 && host.gone(assets.blocks->hash) &&
        host.served.retained() == 1, "a world never sent leaves nothing pinned");
  check(host.rows() == Rows{host.row("pin", "P", 11), host.row("pin", "T", 12),
                            host.row("retire", "T", 14)}, "rows: T came and went unsent");
  check(host.clean(), "the store and the budget agree with the full walk");
}

void test_materials_shared(const std::string &hello) {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  MaterialServe host(assets, hello);
  host.open(1);
  host.open(2);
  host.step('1');  // frame 10, seq 1 to both
  host.submit(2, 1);
  host.step('2');  // frame 11: connection 2 takes state 2, connection 1 keeps state 1
  check(host.transactions(1) == 1 && host.transactions(2) == 2 && host.served.retained() == 2,
        "two connected states and two objects share one T");
  check(host.rows() == Rows{host.row("pin", "P", 10), host.row("pin", "T", 10)},
        "rows: one pin each");
  host.submit(2, 2);
  host.step('R');  // frame 12: only connection 1 names T
  host.step('R');
  check(host.transactions(2) == 3 && host.answers(assets.blocks->hash) && host.rows().empty(),
        "T is served while one connection's last picture names it");
  host.hub.on_event(closed(1, 1000), host.frame);
  host.step('R');  // frame 14
  check(host.gone(assets.blocks->hash) && host.answers(assets.plate->hash),
        "a disconnect lets go of T");
  check(host.rows() == Rows{host.row("retire", "T", 14)}, "rows: T retired after the disconnect");

  // With no viewer left nothing is retired until the next one, as for every payload.
  host.submit(2, 3);
  host.step('1');  // frame 15
  host.hub.on_event(closed(2, 1000), host.frame);
  host.step('R');
  check(host.answers(assets.blocks->hash), "no viewer: the last set stays");
  host.open(3);
  host.step('R');  // frame 17
  check(host.gone(assets.blocks->hash), "the next viewer's first callback retires it");
  check(host.rows() == Rows{host.row("pin", "T", 15), host.row("retire", "T", 17)},
        "rows: across the gap between viewers");
  check(host.clean(), "the store and the budget agree with the full walk");
}

// T named by the 2D side and by the world goes only when both have let go.
void test_materials_with_2d(const std::string &hello) {
  const MaterialAssets assets;
  if (!assets.plate || !assets.blocks) return;
  const auto vector_t = rigid_vector("v2/texture.grt1");
  const grc::rs::PayloadMap two_d = {{assets.blocks->hash, std::make_shared<grc::rs::PayloadBytes>(
      std::vector<std::uint8_t>(vector_t.begin(), vector_t.end()))}};
  MaterialServe host(assets, hello);
  host.open(1);
  std::uint64_t seq = 0;
  auto shown = [&](char state, const grc::rs::PayloadMap &mirror) {
    host.step(state, mirror);
    host.submit(1, ++seq);
    check(host.transactions(1) == seq, "each picture is sent");
  };
  shown('1', two_d);  // frame 10: both
  shown('R', two_d);  // the world lets go
  check(host.answers(assets.blocks->hash), "the 2D side alone keeps T");
  shown('1', two_d);
  shown('1', {});  // the 2D side lets go
  check(host.answers(assets.blocks->hash), "the world alone keeps T");
  shown('R', {});  // frame 14: both
  check(host.gone(assets.blocks->hash) && host.answers(assets.plate->hash),
        "T goes when both have let go");
  const auto rows = host.rows();
  check(rows.size() == 3 && rows.back() == host.row("retire", "T", 14),
        "rows: one pin and one retirement of T");
  check(host.clean(), "the store and the budget agree with the full walk");
}

void test_materials_serving(const std::string &hello) {
  grc::rs::RestConfig config;
  config.coding = grc::rs::RestCoding::Zstd;  // a host's default at-rest coding
  grc::rs::set_rest_config(config);
  test_materials_attach();
  test_materials_bodies(hello);
  test_materials_retire(hello);
  test_materials_never_sent(hello);
  test_materials_shared(hello);
  test_materials_with_2d(hello);
  grc::rs::set_rest_config(grc::rs::RestConfig());
}

void test_rigid3d_materials() {
  test_materials_vectors();
  test_materials_tables();
  test_materials_refusals();
  test_materials_registration();
  const auto hello_1 = rigid_vector("hello.txt");
  const auto hello_2 = rigid_vector("v2/hello.txt");
  if (hello_1.empty() || hello_2.empty()) return;
  test_materials_session_records();
  test_materials_version_1_session(hello_1);
  test_materials_delivery(hello_2);
  test_materials_negotiation(hello_1, hello_2);
  test_materials_version_3(hello_2);
  test_materials_session_resources(hello_1, hello_2);
  test_materials_world_match(hello_1, hello_2);
  test_materials_serving(hello_2);
}
}  // namespace
