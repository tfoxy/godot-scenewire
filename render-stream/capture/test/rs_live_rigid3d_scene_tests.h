// Included by rs_live_test.cpp after rs_live_rigid3d_materials_tests.h. The version 4 encoder,
// session and live coding against the vectors in rs-core/test/rigid3d/v4, which
// make_vectors_v4.py writes without them.
#pragma once

#include "rs_rigid3d_scene.h"

namespace {
namespace scn = grc::rs::rigid3d::scene;

template <typename T>
std::vector<std::uint8_t> packed(std::initializer_list<T> values) {
  std::vector<std::uint8_t> out(values.size() * sizeof(T));
  std::memcpy(out.data(), values.begin(), out.size());
  return out;
}

std::vector<scn::Surface> scene_block_surfaces() {
  return {{packed<float>({-6, 1, 0, 6, 1, 0, 6, -1, 0, -6, -1, 0}),
           packed<float>({-1, 0, 2.5f, 0, 2.5f, 1, -1, 1}),
           packed<std::uint32_t>({0, 1, 2, 0, 2, 3})},
          {packed<float>({0, 2, 0.5f, 1, 0, 0.5f, -1, 0, 0.5f}),
           packed<float>({0.5f, 0, 1, 1, 0, 1}), packed<std::uint32_t>({0, 1, 2})}};
}

constexpr rigid::Pose kIdentityPose{1,0,0, 0,1,0, 0,0,1, 0,0,0};
constexpr rigid::Pose kTurned{0,0,1, 0,1,0, -1,0,0, 0,0,0};  // a quarter turn about Y

rigid::Pose at(rigid::Pose pose, float x, float y, float z) {
  pose[9] = x, pose[10] = y, pose[11] = z;
  return pose;
}

struct SceneHost {
  scn::Resources resources;
  const char *why = "";
  std::int64_t block = resources.add(scn::make_mesh(scene_block_surfaces(), kMaxPayload, &why));
  std::int64_t panel = resources.add(scn::make_mesh(
      {{packed<float>({-1, 1, 0, 1, 1, 0, 1, -1, 0, -1, -1, 0}), packed<float>({0, 0, 1, 0, 1, 1, 0, 1}),
        packed<std::uint32_t>({0, 1, 2, 0, 2, 3})}}, kMaxPayload, &why));
  std::int64_t blocks = resources.add(mat::make_texture(64, 64, block_pixels()));
  std::int64_t small = resources.add(mat::make_texture(2, 2, std::vector<std::uint8_t>(16, 255)));

  // The vectors' first picture, or the second. Objects are listed out of order, and the second
  // still lists the material that its objects no longer use.
  scn::View view(bool second = false) const {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    scn::View v;
    v.fov = 65.5, v.near_clip = 0.05, v.far_clip = 4000;
    v.materials = {{{0.5f, 0.25f, 1, 1}, {0, 0}, {1, 1}, 0.5f, 0, false, false, 0, 0},
                   {{0.5f, 0.5f, 0.5f, 1}, {0.25f, 0.5f}, {4, -2}, 0.5f, blocks, true, true, 3, 0},
                   {{1, 1, 1, 0.75f}, {0, 0}, {1, 1}, 0.25f, small, false, false, 1, 1}};
    v.objects = {{4000000000, at({}, 0, 0, -3), block, {1, 0}}, {3, at(kTurned, 0, 0, -50), block, {0, 1}}};
    if (second) {
      v.camera = at(kTurned, 0, 41, 2.5f);
      v.objects.push_back({8, at(kIdentityPose, 0, 0, -4), block, {1, 1}});
      v.materials[2].color[0] = nan;  // not judged, because it is not sent
    } else {
      v.camera = at(kIdentityPose, 0, 40, 2.5f);
      v.objects.push_back({7, at({-2,0,0, 0,0.5f,0, 0,0,3}, 1, 2, 3), panel, {2}});
    }
    return v;
  }

  std::shared_ptr<const scn::World> world(const scn::View &v) {
    return scn::World::make(v, resources, 1, kMaxPayload, &why);
  }
};

void test_scene_encoder() {
  SceneHost host;
  const auto vectors = materials_blocks("v4/replay.rs24");
  const auto first = host.world(host.view()), second = host.world(host.view(true));
  if (!first || !second || vectors.size() != 2) return check(false, std::string("scene worlds: ") + host.why);
  check(as_string(first->bytes()) == vectors[0] && as_string(second->bytes()) == vectors[1],
        "scene blocks match the vectors");
  check(as_string(*first->payloads()[0]->body) == rigid_vector("v4/block.grg2"), "GRG2 body matches the vector");
  check(first->payloads().size() == 4 && second->payloads().size() == 2, "a picture holds the bodies it names");

  // Two handles of one content are one entry, and a released handle names nothing.
  auto view = host.view();
  view.materials[2].texture = host.resources.add(mat::make_texture(64, 64, block_pixels()));
  const auto shared = host.world(view);
  check(shared && shared->payloads().size() == 3, "equal textures share an entry");
  host.resources.release(view.materials[2].texture);
  check(!host.world(view), "a released handle is refused");
  scn::Resources fresh;
  const auto mesh = fresh.add(scn::make_mesh(scene_block_surfaces(), kMaxPayload, &host.why));
  const auto texture = fresh.add(mat::make_texture(64, 64, block_pixels()));
  check(mesh != texture && fresh.release(texture) && fresh.release(mesh),
        "releasing a texture leaves the mesh added before it");

  const std::pair<const char *, std::function<void(scn::View &)>> bad[] = {
      {"rotation", [](scn::View &v) { v.camera[0] = 2; }},
      {"projection", [](scn::View &v) { v.far_clip = 0.01; }},
      {"numbers", [](scn::View &v) { v.objects[0].number = 3; }},
      {"numbers", [](scn::View &v) { v.objects[0].number = 1LL << 32; }},
      {"pose", [](scn::View &v) { v.objects[0].pose[4] = std::numeric_limits<float>::infinity(); }},
      {"registered mesh", [](scn::View &v) { v.objects[0].mesh = 0; }},
      {"registered texture", [](scn::View &v) { v.materials[1].texture = -1; }},
      {"one material per surface", [](scn::View &v) { v.objects[0].materials.pop_back(); }},
      {"material index", [](scn::View &v) { v.objects[0].materials[0] = 3; }},
      {"color", [](scn::View &v) { v.materials[0].color[2] = 1.5f; }},
      {"offset or scale", [](scn::View &v) { v.materials[0].uv_scale[1] = std::numeric_limits<float>::infinity(); }},
      {"cutout limit", [](scn::View &v) { v.materials[0].cutoff = 2; }},
      {"sampling", [](scn::View &v) { v.materials[0].sampling = 256; }},
      {"smooth", [](scn::View &v) { v.materials[0].transparency = 2; }},
  };
  for (const auto &[reason, change] : bad) {
    view = host.view();
    change(view);
    const bool refused = !host.world(view);
    check(refused && std::string(host.why).find(reason) != std::string::npos,
          std::string("refused scene: ") + reason + ", got " + host.why);
  }

  const std::pair<const char *, std::function<void(std::vector<scn::Surface> &)>> meshes[] = {
      {"surfaces", [](auto &m) { m.resize(17, m[0]); }},
      {"UV per vertex", [](auto &m) { m[1].uvs.resize(16); }},
      {"triangle list", [](auto &m) { m[1].indices.resize(8); }},
      {"finite", [](auto &m) { m[1].positions = packed<float>({0, 2, NAN, 1, 0, 0, -1, 0, 0}); }},
      {"vertex count", [](auto &m) { m[1].indices = packed<std::uint32_t>({0, 1, 3}); }},
  };
  for (const auto &[reason, change] : meshes) {
    auto surfaces = scene_block_surfaces();
    change(surfaces);
    check(!scn::make_mesh(surfaces, kMaxPayload, &host.why) &&
          std::string(host.why).find(reason) != std::string::npos, std::string("refused mesh: ") + reason);
  }
  const auto size = first->payloads()[0]->body->size();
  check(scn::make_mesh(scene_block_surfaces(), size, &host.why) &&
        !scn::make_mesh(scene_block_surfaces(), size - 1, &host.why), "the payload limit is inclusive");
}

// A browser with its own window and live coding, on a host whose window is stretched.
void test_scene_session() {
  const auto hello = rigid_vector("v4/hello.txt");
  const auto vectors = vector_records("v4/replay.rs24");
  if (hello.empty() || vectors.size() != 3) return check(false, "version 4 vectors");
  SceneHost host;
  auto picture = [&](bool second) {
    const MaterialAssets assets;
    auto p = materials_picture(assets, second ? '1' : '0', second ? 20 : 10, second ? 2 : 1);
    p.payloads.clear();
    rigid::attach_world(p, host.world(host.view(second)));
    return p;
  };
  LiveConfig cfg;
  cfg.rigid3d = 4;
  cfg.live_coding = grc::rs::live_coding::Coding::ZstdBase;  // a host's default
  Session session = materials_session();
  session.viewport.logical_size = {960, 540};
  session.viewport.presentation_size = session.viewport.host_window_size = {1280, 720};
  session.viewport.root_size_policy = RootSizePolicy::Presentation;
  session.viewport.stretch = {StretchMode::Viewport, StretchAspect::Keep, ScaleMode::Fractional};
  session.clear_color = {0.25f, 0.5f, 0.75f, 1};
  session.host_visible_rect = {0, 0, 960, 540};
  const float scale = static_cast<float>(4.0 / 3);
  session.host_final_xform = {scale, 0, 0, scale, 0, 0};
  FakeTransport t;
  Hub hub(&t, cfg, session);
  const auto sent = materials_run(hub, t, hello, {picture(false), picture(true)});
  std::vector<std::vector<std::uint8_t>> wire, plain;
  for (const auto &s : sent) wire.push_back(s.bytes);
  std::string why;
  std::uint64_t prefixed = 0;
  check(model_decode(wire, &plain, &why, &prefixed) && prefixed == 1 && plain.size() == 3,
        "the second picture is coded against the first: " + why);
  if (plain.size() != 3) return;
  check(as_string(plain[1]) == vectors[1] && as_string(plain[2]) == vectors[2],
        "decoded pictures match the vectors");
  auto decoded = sent;
  decoded[0].bytes = plain[0];
  check(first_message(hub, decoded) == as_string(magic(ProtocolVersion::V24)) + vectors[0],
        "the session matches the vector");

  // What the profile still fixes, and the offers of other versions.
  auto refused = [&](const char *from, const char *to) {
    auto offer = hello;
    offer.replace(offer.find(from), std::strlen(from), to);
    ControlMessage message;
    std::string error;
    return !parse_control(offer, &message, &error, ProtocolVersion::V24, false, 4);
  };
  check(!refused("3000", "1500") && refused("\"submitted\"", "\"applied\"") &&
        refused("\"rigid3d\":4", "\"rigid3d\":3") &&
        refused("\"live_coding\"", "\"input_echo\":true,\"live_coding\""), "version 4 profile");
  ControlMessage message;
  std::string error;
  auto coded_3 = rigid_vector("v3/hello.txt");
  coded_3 = with_live_coding(coded_3, "zstd-base");
  check(!parse_control(coded_3, &message, &error, ProtocolVersion::V24, false, 3),
        "version 3 still takes no live coding");
}

void test_rigid3d_scene() {
  test_scene_encoder();
  test_scene_session();
}
}  // namespace
