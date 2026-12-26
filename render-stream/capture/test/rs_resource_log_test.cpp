// the texture hook log (rs_resource_log.h),
// driven through its taps with no engine: id assignment from one per-session
// counter, version bumps, update shape and layer rules, replace retiring the
// by-texture, free logging only known textures, the root-viewport flag, the
// exact line shape, and a fresh session restarting ids.
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "rs_mirror.h"
#include "rs_resource_log.h"

namespace {

int g_failures = 0;

#define EXPECT(cond)                                                     \
  do {                                                                   \
    if (!(cond)) {                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                      \
    }                                                                    \
  } while (0)

std::vector<std::string> split_lines(const std::string &text) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start < text.size()) {
    const std::size_t end = text.find('\n', start);
    lines.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  return lines;
}

bool has(const std::string &line, const std::string &fragment) {
  return line.find(fragment) != std::string::npos;
}

grc::rs::PayloadCopy rgba8(std::int64_t w, std::int64_t h, const char *hash) {
  grc::rs::PayloadCopy copy;
  copy.status = "ok";
  copy.format = 5;
  copy.width = w;
  copy.height = h;
  copy.mipmaps_known = true;
  copy.mipmaps = false;
  copy.data_bytes = w * h * 4;
  copy.payload_bytes = copy.data_bytes + 111;
  copy.hash = hash;
  copy.copy_ns = 1200;
  copy.hash_ns = 3400;
  return copy;
}


// VS2: a numeric key's value on a log line (-1: null or absent).
long long num_field(const std::string &line, const std::string &key) {
  const std::string k = "\"" + key + "\":";
  const std::size_t at = line.find(k);
  if (at == std::string::npos || line.compare(at + k.size(), 4, "null") == 0) return -1;
  return std::strtoll(line.c_str() + at + k.size(), nullptr, 10);
}

std::string str_field(const std::string &line, const std::string &key) {
  const std::string k = "\"" + key + "\":\"";
  const std::size_t at = line.find(k);
  if (at == std::string::npos) return "";
  const std::size_t end = line.find('"', at + k.size());
  return line.substr(at + k.size(), end - at - k.size());
}

// VS2 `log ids = mirror ids`: the same call sequence driven through a live Mirror and the log, as
// hooks.cpp drives them (viewport creates, adjacency/base/unresolved proxies, re-pointing, the node
// route, an adopted viewport with its default proxy, texture_replace redirecting a proxy, a viewport
// free, image creates around them); after it, every texture the mirror's snapshot carries has the
// same id, kind, status and version as the log's last line for that id, and the log holds no other.
void viewport_ids_match_mirror() {
  using grc::rs::Mirror;
  using grc::rs::ResourceLog;
  using grc::rs::TapContext;
  constexpr std::uint64_t kRoot = 0x1000, kRootCanvas = 0x2000;
  constexpr std::uint64_t kV1 = 0x3001, kV2 = 0x3002, kPh = 0x7001, kImg = 0x7002,
                          kImg2 = 0x7003;
  constexpr std::uint64_t kP1 = 0x8001, kP2 = 0x8002, kP3 = 0x8003, kP4 = 0x8004, kP5 = 0x8005;
  Mirror m;
  m.set_viewports(true);
  m.reset();
  m.set_root(kRoot, kRootCanvas, {1, 0, 0, 1, 0, 0});
  ResourceLog log;
  const TapContext ctx{3, 2000000, true};
  // The arm walk adopts before the log starts: its taps are held and replayed first by start().
  log.hold_viewports_until_start();
  Mirror::AdoptedViewport adopted;
  adopted.rid = kV2;
  adopted.default_proxy = kP5;
  m.adopt_viewport(adopted, 1);                       // texture 1 (viewport), 2 (its default proxy)
  log.viewport_adopt(ctx, kV2, kP5);
  log.start(1000000, kRoot);
  grc::rs::PayloadCopy refused;
  refused.status = "unsupported";
  refused.reason = "unsupported-format";
  refused.format = 11;
  refused.width = 4;
  refused.height = 4;
  refused.mipmaps_known = true;
  refused.data_bytes = 256;
  m.texture_2d_placeholder_create(kPh, 3);            // 3
  log.texture_2d_placeholder_create(ctx, kPh);
  m.viewport_create(kV1, 3);                          // 4
  log.viewport_create(ctx, kV1);
  m.viewport_get_texture(kV1, 0, 3);                  // the dummy's RID(): nothing mapped
  log.viewport_get_texture(ctx, kV1, 0);
  m.texture_proxy_create(kP1, 0, kV1, 3);             // 5: adjacency -> V1's texture
  log.texture_proxy_create(ctx, kP1, 0, kV1);
  m.texture_2d_create(kImg, refused, nullptr, 3);     // 6
  log.texture_2d_create(ctx, kImg, refused);
  m.texture_proxy_create(kP2, kImg, 0, 3);            // 7: by texture
  log.texture_proxy_create(ctx, kP2, kImg, 0);
  m.texture_proxy_create(kP3, 0, 0, 3);               // 8: unresolved
  log.texture_proxy_create(ctx, kP3, 0, 0);
  m.texture_proxy_update(kP3, kPh, 0, 3);             // v2: bound to the placeholder
  log.texture_proxy_update(ctx, kP3, kPh, 0);
  m.texture_proxy_update(kP3, kPh, 0, 3);             // unchanged: no new version
  log.texture_proxy_update(ctx, kP3, kPh, 0);
  m.texture_proxy_create(kP4, 0, 0, 3);               // 9: unresolved, then the node route
  log.texture_proxy_create(ctx, kP4, 0, 0);
  m.proxy_node_route_result(kP4, kV2, 3);             // v2 -> V2's texture
  log.proxy_node_route(ctx, kP4, kV2);
  m.texture_replace(kPh, kImg, 3);                    // P2 now reads through the placeholder: v2
  log.texture_replace(ctx, kPh, kImg);
  m.free_rid(kV1, 3);                                 // V1's texture: a tombstone (P1 names it)
  log.free_rid(ctx, kV1);
  m.texture_2d_create(kImg2, refused, nullptr, 3);    // 10
  log.texture_2d_create(ctx, kImg2, refused);

  struct Seen { long long version; std::string kind, status; };
  std::map<long long, Seen> logged;
  for (const std::string &line : split_lines(log.take_lines())) {
    const long long id = num_field(line, "id");
    if (id <= 0) continue;
    logged[id] = {num_field(line, "version"), str_field(line, "kind"), str_field(line, "status")};
  }
  // The texture_replace by-texture leaves the log; the mirror drops it too (nothing names it).
  logged.erase(6);
  const grc::rs2::Snapshot snap = m.snapshot(1, 3).state;
  EXPECT(snap.textures.size() == 9);
  for (const auto &t : snap.textures) {
    const auto it = logged.find(t.id);
    EXPECT(it != logged.end());
    if (it == logged.end()) continue;
    EXPECT(it->second.kind == grc::rs2::to_wire(t.kind));
    EXPECT(it->second.status == grc::rs2::to_wire(t.status));
    EXPECT(it->second.version == static_cast<long long>(t.version));
    logged.erase(it);
  }
  EXPECT(logged.empty());
}

}  // namespace

// canvas2d (render-stream.md "Canvas texture maps"): maps and shading version the log's canvas
// texture as they do the mirror's, and a normal or specular channel is no refusal.
void canvas2d_ids_match_mirror() {
  using grc::rs::Mirror;
  using grc::rs::ResourceLog;
  using grc::rs::TapContext;
  Mirror m;
  m.set_canvas2d(true);
  m.reset();
  m.set_root(0x1000, 0x2000, {1, 0, 0, 1, 0, 0});
  ResourceLog log;
  log.set_canvas2d(true);
  log.start(1000000, 0x1000);
  const TapContext ctx{3, 2000000, true};
  const float nan = std::numeric_limits<float>::quiet_NaN();

  std::uint64_t seq = 0;
  const auto mirror_version = [&] {
    ++seq;
    const auto snapshot = m.snapshot(seq, seq).state;
    for (const auto &entry : snapshot.textures) {
      if (entry.id == 3) return static_cast<long long>(entry.version);
    }
    return -1LL;
  };
  // One call on both sides: the log's line, then the two versions.
  const auto expect_line = [&](long long log_version, long long version) {
    const auto lines = split_lines(log.take_lines());
    EXPECT(lines.size() == 1);
    if (lines.size() != 1) return;
    EXPECT(num_field(lines[0], "id") == 3);
    EXPECT(num_field(lines[0], "version") == log_version);
    EXPECT(str_field(lines[0], "status") == "ok");
    EXPECT(!has(lines[0], "canvas-texture-channel"));
    EXPECT(mirror_version() == version);
  };
  const auto channel = [&](std::int32_t c, std::uint64_t rid) {
    m.canvas_texture_set_channel(0x300, c, rid, 1);
    log.canvas_texture_set_channel(ctx, 0x300, c, rid);
  };
  const auto shading = [&](const grc::rs2::Color4 &color, float shininess) {
    m.canvas_texture_set_shading(0x300, color, shininess, 1);
    log.canvas_texture_set_shading(ctx, 0x300, color, shininess);
  };

  m.texture_2d_placeholder_create(0x200, 1);
  log.texture_2d_placeholder_create(ctx, 0x200);
  m.texture_2d_placeholder_create(0x201, 1);
  log.texture_2d_placeholder_create(ctx, 0x201);
  m.canvas_texture_create(0x300, 1);
  log.canvas_texture_create(ctx, 0x300);
  log.take_lines();

  channel(0, 0x200);
  expect_line(2, 2);
  channel(1, 0x201);
  expect_line(3, 3);
  channel(2, 0x200);
  expect_line(4, 4);
  shading({1.0f, 1.0f, 1.0f, 1.0f}, 1.0f);  // Godot's defaults: no change
  expect_line(4, 4);
  shading({0.5f, 0.25f, 0.0f, 1.0f}, 1.0f);
  expect_line(5, 5);
  shading({0.5f, 0.25f, 0.0f, 0.125f}, 1.0f);  // the colour's alpha is unused
  expect_line(5, 5);
  shading({0.5f, 0.25f, 0.0f, 1.0f}, 0.25f);
  expect_line(6, 6);
  shading({nan, 0.25f, 0.0f, 1.0f}, 0.25f);  // carried as 0
  expect_line(7, 7);
  shading({nan, 0.25f, 0.0f, 1.0f}, 0.25f);
  expect_line(7, 7);

  // A freed map: only the mirror moves, at the snapshot that resolves it to nothing.
  m.free_rid(0x201, 2);
  log.free_rid(ctx, 0x201);
  log.take_lines();
  EXPECT(mirror_version() == 8);
  channel(1, 0);  // already empty on both sides
  expect_line(7, 8);
  channel(1, 0x200);
  expect_line(8, 9);

  // An adopted canvas texture: the log replays the calls, then states the mirror's one entry.
  Mirror adopting;
  adopting.set_canvas2d(true);
  adopting.reset();
  adopting.set_root(0x1000, 0x2000, {1, 0, 0, 1, 0, 0});
  ResourceLog replay;
  replay.set_canvas2d(true);
  replay.start(1000000, 0x1000);
  adopting.texture_2d_placeholder_create(0x200, 1);
  replay.texture_2d_placeholder_create(ctx, 0x200);
  adopting.canvas_texture_adopt(0x300, 0x200, 0x200, 0, 0, 0, 1, {});
  replay.canvas_texture_create(ctx, 0x300);
  replay.canvas_texture_set_channel(ctx, 0x300, 0, 0x200);
  replay.canvas_texture_set_channel(ctx, 0x300, 1, 0x200);
  replay.take_lines();
  replay.canvas_texture_adopted(ctx, 0x300);
  const auto adopted = split_lines(replay.take_lines());
  EXPECT(adopted.size() == 1);
  if (adopted.size() == 1) {
    EXPECT(str_field(adopted[0], "op") == "adopt");
    EXPECT(str_field(adopted[0], "kind") == "canvas");
    EXPECT(num_field(adopted[0], "version") == 1);
  }
  adopting.canvas_texture_set_shading(0x300, {0.5f, 0.5f, 0.5f, 1.0f}, 0.5f, 2);
  replay.canvas_texture_set_shading(ctx, 0x300, {0.5f, 0.5f, 0.5f, 1.0f}, 0.5f);
  const auto shaded = split_lines(replay.take_lines());
  EXPECT(shaded.size() == 1 && num_field(shaded[0], "version") == 2);
  long long published = -1;
  for (const auto &entry : adopting.snapshot(1, 2).state.textures) {
    if (entry.id == 2) published = static_cast<long long>(entry.version);
  }
  EXPECT(published == 2);

  // A freed map leaves every canvas texture that draws with it, on both channels, and only those.
  const auto version_of = [&]() {
    const auto lines = split_lines(replay.take_lines());
    return lines.size() == 1 ? num_field(lines[0], "version") : -1LL;
  };
  const auto set = [&](std::uint64_t canvas, std::int32_t c, std::uint64_t rid) {
    replay.canvas_texture_set_channel(ctx, canvas, c, rid);
    return version_of();
  };
  for (const std::uint64_t rid : {0x202, 0x203}) replay.texture_2d_placeholder_create(ctx, rid);
  for (const std::uint64_t canvas : {0x301, 0x302, 0x303}) replay.canvas_texture_create(ctx, canvas);
  replay.take_lines();
  EXPECT(set(0x301, 1, 0x202) == 2);
  EXPECT(set(0x301, 2, 0x202) == 3);
  EXPECT(set(0x302, 2, 0x202) == 2);
  EXPECT(set(0x303, 1, 0x202) == 2);
  EXPECT(set(0x303, 1, 0x203) == 3);  // no longer draws with 0x202
  replay.free_rid(ctx, 0x302);        // and a canvas texture goes before its map
  replay.free_rid(ctx, 0x202);
  replay.take_lines();
  EXPECT(set(0x301, 1, 0) == 3);  // both channels are empty already
  EXPECT(set(0x301, 2, 0) == 3);
  EXPECT(set(0x303, 1, 0x203) == 3);  // the other map stays
  replay.free_rid(ctx, 0x203);
  replay.take_lines();
  EXPECT(set(0x303, 1, 0) == 3);

  // Without the switch: no shading line, and a normal map refuses the texture as before.
  ResourceLog plain;
  plain.start(1000000, 0x1000);
  plain.canvas_texture_create(ctx, 0x300);
  plain.take_lines();
  plain.canvas_texture_set_shading(ctx, 0x300, {0.5f, 0.5f, 0.5f, 1.0f}, 0.5f);
  EXPECT(plain.take_lines().empty());
  plain.canvas_texture_set_channel(ctx, 0x300, 1, 0x201);
  const auto lines = split_lines(plain.take_lines());
  EXPECT(lines.size() == 1 && has(lines[0], "\"reason\":\"canvas-texture-channel\""));
}

// canvas2d: a global shader parameter call is one line naming the global and its value's type.
void global_shader_lines() {
  using grc::rs::GlobalShaderCall;
  grc::rs::ResourceLog log;
  const grc::rs::TapContext ctx{7, 5000000, true};
  log.start(1000000, 0x1000);
  log.take_lines();
  grc::rs::GlobalShaderRecord record;
  record.name = "wind_strength";
  record.value.type = "float";
  for (const GlobalShaderCall call : {GlobalShaderCall::Add, GlobalShaderCall::Remove,
                                      GlobalShaderCall::Set, GlobalShaderCall::SetOverride}) {
    record.call = call;
    log.global_shader_parameter(ctx, record);
    const auto lines = split_lines(log.take_lines());
    EXPECT(lines.size() == 1 && has(lines[0], "\"kind\":\"global\"") &&
           has(lines[0], "\"param\":\"wind_strength\"") &&
           has(lines[0], std::string("\"op\":\"") + grc::rs::global_shader_call_name(call) + "\""));
  }
}

int main() {
  global_shader_lines();
  using grc::rs::PayloadCopy;
  using grc::rs::ResourceLog;
  using grc::rs::TapContext;

  ResourceLog log;
  const TapContext main_ctx{7, 5000000, true};
  const TapContext other_ctx{7, 5002000, false};

  // Inactive: nothing is logged.
  log.texture_2d_create(main_ctx, 100, rgba8(16, 16, "aa"));
  EXPECT(log.take_lines().empty());

  log.start(1000000, 900);
  log.texture_2d_create(main_ctx, 100, rgba8(16, 16, "aa"));       // id 1
  log.texture_2d_placeholder_create(main_ctx, 101);                // id 2
  PayloadCopy refused;
  refused.status = "unsupported";
  refused.reason = "unsupported-format";
  refused.format = 11;
  refused.width = 4;
  refused.height = 4;
  refused.mipmaps_known = true;
  refused.data_bytes = 256;
  log.texture_2d_create(other_ctx, 102, refused);                  // id 3
  std::vector<std::string> lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 3);
  EXPECT(lines[0] ==
         "{\"frame\":7,\"t_us\":4000,\"thread\":\"main\",\"op\":\"texture_2d_create\",\"id\":1,"
         "\"by_id\":null,\"rid\":\"100\",\"version\":1,\"kind\":\"image\",\"status\":\"ok\","
         "\"reason\":null,\"format\":\"RGBA8\",\"width\":16,\"height\":16,\"mipmaps\":false,"
         "\"data_bytes\":1024,\"payload_bytes\":1135,\"hash\":\"aa\",\"copy_ns\":1200,"
         "\"hash_ns\":3400,\"conn\":null,\"http_status\":null,\"target\":null,\"ref_id\":null,"
         "\"value\":null,\"layer\":null,\"root_viewport\":null,\"surface\":null,\"buffer\":null,"
         "\"offset\":null,\"bytes\":null,\"primitive\":null,\"vertex_count\":null,"
         "\"index_count\":null,\"outcome\":null,\"mode\":null,\"source\":null,\"builtin\":null,"
         "\"uses\":null,\"scan_ns\":null,\"param\":null,\"type\":null,\"n\":null,"
         "\"decode_ns\":null,\"sublayer\":null,\"transform\":null,\"parent\":null,"
         "\"mirroring\":null,\"repeat\":null}");
  EXPECT(has(lines[1], "\"op\":\"texture_2d_placeholder_create\",\"id\":2,"));
  EXPECT(has(lines[1], "\"kind\":\"placeholder\",\"status\":\"ok\",\"reason\":null,\"format\":null"));
  EXPECT(has(lines[2], "\"thread\":\"other\""));
  EXPECT(has(lines[2], "\"id\":3,"));
  EXPECT(has(lines[2], "\"status\":\"unsupported\",\"reason\":\"unsupported-format\",\"format\":\"RGBAF\""));
  EXPECT(has(lines[2], "\"payload_bytes\":0,\"hash\":null,\"copy_ns\":null,\"hash_ns\":null"));
  EXPECT(log.texture_id(100) == 1 && log.texture_id(101) == 2 && log.texture_id(999) == 0);

  // Updates: same shape bumps the version and takes the payload; another shape or
  // a layer is refused; an unknown RID is counted and logged with a null id.
  log.texture_2d_update(main_ctx, 100, rgba8(16, 16, "bb"), 0);
  log.texture_2d_update(main_ctx, 100, rgba8(8, 8, "cc"), 0);
  log.texture_2d_update(main_ctx, 100, rgba8(8, 8, "cc"), 1);
  log.texture_2d_update(main_ctx, 555, rgba8(8, 8, "dd"), 0);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 4);
  EXPECT(has(lines[0], "\"id\":1,\"by_id\":null,\"rid\":\"100\",\"version\":2,\"kind\":\"image\",\"status\":\"ok\""));
  EXPECT(has(lines[0], "\"hash\":\"bb\""));
  EXPECT(has(lines[0], "\"layer\":0,"));
  EXPECT(has(lines[1], "\"version\":3,\"kind\":\"image\",\"status\":\"unsupported\",\"reason\":\"update-shape-mismatch\""));
  EXPECT(has(lines[2], "\"version\":4,\"kind\":\"image\",\"status\":\"unsupported\",\"reason\":\"layered-update\""));
  EXPECT(has(lines[3], "\"id\":null,"));
  EXPECT(has(lines[3], "\"reason\":\"unknown-texture\""));
  EXPECT(log.update_unknown() == 1);

  // Replace: ImageTexture::set_image's create + replace. The target keeps its id,
  // takes the new content (version + 1), and the temporary id leaves the log.
  log.texture_2d_create(main_ctx, 103, rgba8(32, 32, "ee"));       // id 4
  log.texture_replace(main_ctx, 100, 103);
  EXPECT(log.texture_id(103) == 0);
  log.texture_replace(main_ctx, 101, 101);                         // t == b: no-op
  log.texture_replace(main_ctx, 101, 777);                         // b unknown
  log.texture_replace(main_ctx, 778, 102);                         // t unknown: b retired
  EXPECT(log.texture_id(102) == 0);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 5);
  EXPECT(has(lines[0], "\"id\":4,"));
  EXPECT(has(lines[1], "\"op\":\"texture_replace\",\"id\":1,\"by_id\":4,\"rid\":\"100\",\"version\":5,\"kind\":\"image\",\"status\":\"ok\",\"reason\":null,\"format\":\"RGBA8\",\"width\":32"));
  EXPECT(has(lines[1], "\"target\":\"103\",\"ref_id\":4,"));
  EXPECT(has(lines[2], "\"id\":2,\"by_id\":2,\"rid\":\"101\",\"version\":1,"));
  EXPECT(has(lines[3], "\"id\":2,\"by_id\":null,\"rid\":\"101\",\"version\":2,\"kind\":\"placeholder\",\"status\":\"unsupported\",\"reason\":\"unknown-texture\""));
  EXPECT(has(lines[4], "\"id\":null,\"by_id\":3,\"rid\":\"778\""));

  // Free: logged for a known texture only, which then leaves the log.
  log.free_rid(main_ctx, 100);
  log.free_rid(main_ctx, 4242);  // a canvas item, say
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1);
  EXPECT(has(lines[0], "\"op\":\"free\",\"id\":1,\"by_id\":null,\"rid\":\"100\",\"version\":5,\"kind\":\"image\",\"status\":\"freed\""));
  EXPECT(log.texture_id(100) == 0);

  // Canvas textures share the id counter; setters bump on change only.
  log.canvas_texture_create(main_ctx, 200);                        // id 5
  log.canvas_texture_set_channel(main_ctx, 200, 0, 101);
  log.canvas_texture_set_channel(main_ctx, 200, 0, 101);
  log.canvas_texture_set_filter(main_ctx, 200, 1);
  log.canvas_texture_set_repeat(main_ctx, 200, 2);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 5);
  EXPECT(has(lines[0], "\"op\":\"canvas_texture_create\",\"id\":5,"));
  EXPECT(has(lines[0], "\"kind\":\"canvas\""));
  EXPECT(has(lines[1], "\"version\":2,"));
  EXPECT(has(lines[1], "\"target\":\"101\",\"ref_id\":2,\"value\":0,"));
  EXPECT(has(lines[2], "\"version\":2,"));
  EXPECT(has(lines[3], "\"op\":\"canvas_texture_set_texture_filter\",\"id\":5,"));
  EXPECT(has(lines[3], "\"version\":3,"));
  EXPECT(has(lines[4], "\"version\":4,"));
  EXPECT(has(lines[4], "\"value\":2,"));

  // A headless host: canvas_texture_create returned RID()
  // and the setters name RID(): each line is a typed refusal with no id, and no id is spent.
  log.canvas_texture_create(main_ctx, 0);
  log.canvas_texture_set_channel(main_ctx, 0, 0, 101);
  log.canvas_texture_set_filter(main_ctx, 0, 1);
  log.canvas_texture_set_repeat(main_ctx, 0, 2);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 4);
  for (const std::string &l : lines) {
    EXPECT(has(l, "\"id\":null,\"by_id\":null,\"rid\":null,\"version\":null,\"kind\":\"canvas\","
                  "\"status\":\"unsupported\",\"reason\":\"canvas-texture-headless\""));
  }
  EXPECT(has(lines[1], "\"target\":\"101\",\"ref_id\":2,\"value\":0,"));
  log.canvas_texture_create(main_ctx, 201);  // a real one afterwards takes the next id, 6
  lines = split_lines(log.take_lines());
  EXPECT(has(lines[0], "\"op\":\"canvas_texture_create\",\"id\":6,"));

  // Item and viewport defaults: no id; the root flag compares the viewport RID.
  log.canvas_item_set_default_texture_filter(main_ctx, 300, 2);
  log.canvas_item_set_default_texture_repeat(main_ctx, 300, 3);
  log.viewport_set_default_texture_filter(main_ctx, 900, 2);
  log.viewport_set_default_texture_repeat(main_ctx, 901, 1);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 4);
  EXPECT(has(lines[0], "\"op\":\"canvas_item_set_default_texture_filter\",\"id\":null,"));
  EXPECT(has(lines[0], "\"target\":\"300\",\"ref_id\":null,\"value\":2,\"layer\":null,\"root_viewport\":null,"));
  EXPECT(has(lines[1], "\"value\":3,"));
  EXPECT(has(lines[2], "\"op\":\"viewport_set_default_canvas_item_texture_filter\""));
  EXPECT(has(lines[2], "\"value\":2,\"layer\":null,\"root_viewport\":true,"));
  EXPECT(has(lines[3], "\"root_viewport\":false,"));

  // A fresh session restarts ids and forgets every texture.
  log.stop();
  log.texture_2d_placeholder_create(main_ctx, 400);
  EXPECT(log.take_lines().empty());
  log.start(0, 0);
  EXPECT(log.texture_id(101) == 0);
  log.texture_2d_placeholder_create(main_ctx, 400);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1 && has(lines[0], "\"id\":1,"));
  log.viewport_set_default_texture_filter(main_ctx, 0, 1);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1 && has(lines[0], "\"root_viewport\":false,"));

  // G2b2: an op the omit-op sabotage dropped is logged, marked, and leaves the registry alone.
  log.texture_2d_create(main_ctx, 500, rgba8(4, 4, "f0"));          // id 2
  log.texture_2d_update(main_ctx, 500, rgba8(4, 4, "f1"), 0, true);
  log.texture_replace(main_ctx, 500, 400, true);
  log.free_rid(main_ctx, 400, true);
  log.texture_2d_create(main_ctx, 501, rgba8(4, 4, "f2"), true);
  log.texture_2d_placeholder_create(main_ctx, 502, true);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 6);
  EXPECT(has(lines[1], "\"id\":2,\"by_id\":null,\"rid\":\"500\",\"version\":1,") &&
         has(lines[1], "\"hash\":\"f1\"") && has(lines[1], ",\"sabotage\":true,\"omitted\":true}"));
  EXPECT(has(lines[2], "\"id\":2,\"by_id\":1,\"rid\":\"500\",\"version\":1,") &&
         has(lines[2], "\"omitted\":true}"));
  EXPECT(has(lines[3], "\"op\":\"free\",\"id\":1,") && has(lines[3], "\"status\":\"ok\"") &&
         has(lines[3], "\"omitted\":true}"));
  EXPECT(has(lines[4], "\"op\":\"texture_2d_create\",\"id\":null,") &&
         has(lines[4], "\"omitted\":true}"));
  EXPECT(has(lines[5], "\"op\":\"texture_2d_placeholder_create\",\"id\":null,"));
  EXPECT(log.texture_id(500) == 2 && log.texture_id(400) == 1 && log.texture_id(501) == 0 &&
         log.texture_id(502) == 0);
  EXPECT(!has(lines[0], "sabotage"));
  // spurious-texture-update: version + 1, the same payload, marked sabotage (not omitted).
  log.spurious_update(main_ctx, 500);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1 && has(lines[0], "\"op\":\"texture_2d_update\",\"id\":2,") &&
         has(lines[0], "\"version\":2,") && has(lines[0], "\"hash\":\"f0\"") &&
         has(lines[0], "\"layer\":0,") && has(lines[0], ",\"sabotage\":true}"));
  // Publisher events.
  log.resource_event(main_ctx, "store", "abcd", 1135, "ok");
  log.resource_event(main_ctx, "inline", "abcd", 1135, "ok", 3);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 2);
  EXPECT(has(lines[0], "\"op\":\"store\",\"id\":null,") && has(lines[0], "\"status\":\"ok\"") &&
         has(lines[0], "\"format\":null,") && has(lines[0], "\"payload_bytes\":1135,\"hash\":\"abcd\"") &&
         has(lines[0], "\"conn\":null,"));
  EXPECT(has(lines[1], "\"op\":\"inline\"") && has(lines[1], "\"conn\":3,"));
  // a GET's http-get line is unchanged; a preflight's ends with
  // "method":"OPTIONS", the only line carrying `method`.
  log.serve_event(main_ctx, "http-get", "abcd", 10, nullptr, 2, 200, false);
  log.serve_event(main_ctx, "http-get", "abcd", 0, nullptr, 2, 204, false, "OPTIONS");
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 2);
  EXPECT(has(lines[0], "\"http_status\":200,") && !has(lines[0], "method") &&
         lines[0].back() == '}' && lines[0].find("\"repeat\":null}") != std::string::npos);
  EXPECT(has(lines[1], "\"http_status\":204,") && has(lines[1], "\"repeat\":null,\"method\":\"OPTIONS\"}"));

  // meshes have their own id counter, independent of textures'.
  using grc::rs::MeshSurfaceCopy;
  const auto ok_surface = [](const char *hash) {
    MeshSurfaceCopy s;
    s.status = "ok";
    s.primitive = 3;  // triangles
    s.format = (1ull << 25) | 1;  // USE_2D_VERTICES | VERTEX
    s.vertex_count = 3;
    s.index_count = 0;
    s.hash = hash;
    s.copy_ns = 10;
    s.hash_ns = 20;
    return s;
  };
  log.mesh_create(main_ctx, 600);  // id 1
  log.mesh_add_surface(main_ctx, 600, ok_surface("m0"));
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 2);
  EXPECT(has(lines[0], "\"op\":\"mesh_create\",") && has(lines[0], "\"id\":1,") &&
         has(lines[0], "\"rid\":\"600\",") && has(lines[0], "\"version\":1,") &&
         has(lines[0], "\"kind\":\"mesh\",\"status\":\"ok\"") &&
         has(lines[0], "\"outcome\":\"applied\""));
  EXPECT(has(lines[1], "\"op\":\"mesh_add_surface\",") && has(lines[1], "\"id\":1,") &&
         has(lines[1], "\"version\":2,\"kind\":\"mesh\",\"status\":\"ok\"") &&
         has(lines[1], "\"format\":33554433,\"width\":null,\"height\":null,\"mipmaps\":null,"
                       "\"data_bytes\":null,\"payload_bytes\":null,\"hash\":\"m0\","
                       "\"copy_ns\":10,\"hash_ns\":20,") &&
         has(lines[1], "\"surface\":0,\"buffer\":null,\"offset\":null,\"bytes\":null,"
                       "\"primitive\":\"triangles\",\"vertex_count\":3,\"index_count\":0,"
                       "\"outcome\":\"applied\""));
  EXPECT(log.mesh_id(600) == 1);

  // A refused surface makes the entry unsupported; a region update re-hashes it and bumps the
  // version; an update on an unknown mesh or out of range is "unknown" and changes nothing; a
  // rejected (out-of-bounds) update changes nothing either.
  MeshSurfaceCopy refused_surface;
  refused_surface.status = "unsupported";
  refused_surface.reason = "mesh-format";
  refused_surface.primitive = 3;
  log.mesh_add_surface(main_ctx, 600, refused_surface);  // surface 1, now unsupported
  log.take_lines();
  const MeshSurfaceCopy updated = ok_surface("m1");
  log.mesh_surface_update_region(main_ctx, 600, "vertex", 0, 0, 24, "applied", &updated);
  log.mesh_surface_update_region(main_ctx, 600, "vertex", 0, 0, 24, "rejected", nullptr);
  log.mesh_surface_update_region(main_ctx, 999, "vertex", 0, 0, 24, "unknown", nullptr);
  log.mesh_surface_update_region(main_ctx, 600, "attribute", 5, 0, 8, "unknown", nullptr);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 4);
  EXPECT(has(lines[0], "\"op\":\"mesh_surface_update_vertex_region\",") &&
         has(lines[0], "\"id\":1,") && has(lines[0], "\"version\":4,") &&
         has(lines[0], "\"status\":\"unsupported\",\"reason\":\"mesh-format\"") &&
         has(lines[0], "\"hash\":\"m1\",\"copy_ns\":10,\"hash_ns\":20,") &&
         has(lines[0], "\"surface\":0,\"buffer\":\"vertex\",\"offset\":0,\"bytes\":24,") &&
         has(lines[0], "\"outcome\":\"applied\""));
  EXPECT(has(lines[1], "\"version\":4,") && has(lines[1], "\"outcome\":\"rejected\""));
  EXPECT(has(lines[2], "\"id\":null,") && has(lines[2], "\"outcome\":\"unknown\""));
  EXPECT(has(lines[3], "\"id\":1,") && has(lines[3], "\"version\":4,") &&
         has(lines[3], "\"outcome\":\"unknown\""));

  // mesh_surface_remove renumbers; the remaining ok surface makes the entry ok again.
  log.mesh_surface_remove(main_ctx, 600, 1);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1);
  EXPECT(has(lines[0], "\"op\":\"mesh_surface_remove\",") && has(lines[0], "\"id\":1,") &&
         has(lines[0], "\"version\":5,\"kind\":\"mesh\",\"status\":\"ok\",\"reason\":null") &&
         has(lines[0], "\"surface\":1,") && has(lines[0], "\"outcome\":\"applied\""));

  // mesh_set_custom_aabb and mesh_clear bump the version; clear drops every surface.
  log.mesh_set_custom_aabb(main_ctx, 600);
  log.mesh_clear(main_ctx, 600);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 2);
  EXPECT(has(lines[0], "\"op\":\"mesh_set_custom_aabb\",") && has(lines[0], "\"id\":1,") &&
         has(lines[0], "\"version\":6,"));
  EXPECT(has(lines[1], "\"op\":\"mesh_clear\",") && has(lines[1], "\"id\":1,") &&
         has(lines[1], "\"version\":7,\"kind\":\"mesh\",\"status\":\"ok\","));

  // free logs a known mesh and it leaves the registry; an unknown free (an item, say) is silent.
  log.free_rid(main_ctx, 600);
  log.free_rid(main_ctx, 4343);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1);
  EXPECT(has(lines[0], "\"op\":\"free\",") && has(lines[0], "\"id\":1,") &&
         has(lines[0], "\"rid\":\"600\",") && has(lines[0], "\"version\":7,") &&
         has(lines[0], "\"kind\":\"mesh\",\"status\":\"freed\""));
  EXPECT(log.mesh_id(600) == 0);

  // mesh_create_from_surfaces classifies every surface at once and spends one id.
  log.mesh_create_from_surfaces(main_ctx, 601, {ok_surface("a"), ok_surface("b")});  // id 2
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1);
  EXPECT(has(lines[0], "\"op\":\"mesh_create_from_surfaces\",") && has(lines[0], "\"id\":2,") &&
         has(lines[0], "\"rid\":\"601\",") && has(lines[0], "\"version\":1,") &&
         has(lines[0], "\"kind\":\"mesh\",\"status\":\"ok\""));
  EXPECT(log.mesh_id(601) == 2);
  // ... and with several surfaces the line names none of them.
  EXPECT(has(lines[0], "\"hash\":null,") && has(lines[0], "\"surface\":null,"));

  // G5c: a creation with exactly one surface carries it, as a mesh_add_surface line does.
  log.mesh_create_from_surfaces(main_ctx, 602, {ok_surface("d")});  // id 3
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1);
  EXPECT(has(lines[0], "\"op\":\"mesh_create_from_surfaces\",") && has(lines[0], "\"id\":3,") &&
         has(lines[0], "\"version\":1,") && has(lines[0], "\"hash\":\"d\",") &&
         has(lines[0], "\"surface\":0,") && has(lines[0], "\"outcome\":\"applied\""));

  // omit-op: the line is marked and the registry is left untouched.
  log.mesh_add_surface(main_ctx, 601, ok_surface("c"), true);
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 1 && has(lines[0], "\"id\":2,") && has(lines[0], "\"version\":1,") &&
         has(lines[0], ",\"sabotage\":true,\"omitted\":true}"));

  // shaders and materials have their own id counters,
  // independent of textures' and meshes'.
  using grc::rs::MaterialParamCopy;
  using grc::rs::ShaderCopy;
  const auto ok_shader = [](const char *hash, const char *mode) {
    ShaderCopy copy;
    copy.status = "ok";
    copy.mode = mode;
    copy.hash = hash;
    copy.payload_bytes = 64;
    copy.copy_ns = 11;
    copy.hash_ns = 22;
    copy.scan_ns = 33;
    return copy;
  };
  log.shader_create(main_ctx, 700);  // id 1, no code yet
  log.shader_create_from_code(main_ctx, 701, ok_shader("s0", "canvas_item"));  // id 2
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 2);
  EXPECT(has(lines[0], "\"op\":\"shader_create\",\"id\":1,") &&
         has(lines[0], "\"rid\":\"700\",\"version\":1,\"kind\":\"shader\",\"status\":\"ok\"") &&
         has(lines[0], "\"mode\":null,\"source\":null,\"builtin\":null,\"uses\":null,"));
  EXPECT(has(lines[1], "\"op\":\"shader_create_from_code\",\"id\":2,") &&
         has(lines[1], "\"rid\":\"701\",\"version\":1,\"kind\":\"shader\",\"status\":\"ok\"") &&
         has(lines[1], "\"hash\":\"s0\",\"copy_ns\":11,\"hash_ns\":22,") &&
         has(lines[1], "\"mode\":\"canvas_item\",\"source\":\"payload\",\"builtin\":null,"
                       "\"uses\":[],\"scan_ns\":33,"));
  EXPECT(log.shader_id(700) == 1 && log.shader_id(701) == 2 && log.shader_id(9999) == 0);

  log.shader_set_code(main_ctx, 701, ok_shader("s1", "canvas_item"));
  log.shader_set_default_texture_parameter(main_ctx, 701, "pal", 950, 0);
  log.shader_set_code(main_ctx, 9999, ok_shader("s2", "canvas_item"));  // unknown shader
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 3);
  EXPECT(has(lines[0], "\"id\":2,") && has(lines[0], "\"version\":2,\"kind\":\"shader\"") &&
         has(lines[0], "\"hash\":\"s1\","));
  EXPECT(has(lines[1], "\"op\":\"shader_set_default_texture_parameter\",\"id\":2,") &&
         has(lines[1], "\"version\":3,\"kind\":\"shader\"") &&
         has(lines[1], "\"target\":\"950\",\"ref_id\":null,\"value\":0,") &&
         has(lines[1], "\"param\":\"pal\","));
  EXPECT(has(lines[2], "\"id\":null,") && has(lines[2], "\"outcome\":\"unknown\""));

  log.material_create(main_ctx, 800);  // id 1
  log.material_create_from_shader(main_ctx, 801, 701);  // id 2, shader known
  log.material_create_from_shader(main_ctx, 802, 12345);  // id 3, shader unknown
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 3);
  EXPECT(has(lines[0], "\"op\":\"material_create\",\"id\":1,") &&
         has(lines[0], "\"rid\":\"800\",\"version\":1,\"kind\":\"material\",\"status\":\"ok\""));
  EXPECT(has(lines[1], "\"op\":\"material_create_from_shader\",\"id\":2,") &&
         has(lines[1], "\"rid\":\"801\",\"version\":1,\"kind\":\"material\",\"status\":\"ok\"") &&
         has(lines[1], "\"target\":\"701\",\"ref_id\":2,"));
  EXPECT(has(lines[2], "\"id\":3,") &&
         has(lines[2], "\"rid\":\"802\",\"version\":1,\"kind\":\"material\","
                       "\"status\":\"unsupported\",\"reason\":\"unknown-shader\"") &&
         has(lines[2], "\"target\":\"12345\",\"ref_id\":null,"));
  EXPECT(log.material_id(800) == 1 && log.material_id(801) == 2 && log.material_id(802) == 3);

  log.material_set_shader(main_ctx, 800, 700);  // a known shader: ok
  log.material_set_shader(main_ctx, 999, 700);  // unknown material
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 2);
  EXPECT(has(lines[0], "\"op\":\"material_set_shader\",\"id\":1,") &&
         has(lines[0], "\"version\":2,\"kind\":\"material\",\"status\":\"ok\"") &&
         has(lines[0], "\"target\":\"700\",\"ref_id\":1,"));
  EXPECT(has(lines[1], "\"id\":null,") && has(lines[1], "\"outcome\":\"unknown\""));

  MaterialParamCopy applied;
  applied.type = "color";
  applied.n = 1;
  applied.outcome = "applied";
  applied.decode_ns = 15;
  MaterialParamCopy rejected;
  rejected.type = "object";
  rejected.outcome = "rejected";
  rejected.decode_ns = 5;
  log.material_set_param(main_ctx, 800, "tint", applied);
  log.material_set_param(main_ctx, 800, "bad", rejected);  // D6: no change
  log.material_set_param(main_ctx, 999, "tint", applied);  // unknown material
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 3);
  EXPECT(has(lines[0], "\"op\":\"material_set_param\",\"id\":1,") &&
         has(lines[0], "\"version\":3,\"kind\":\"material\"") &&
         has(lines[0], "\"param\":\"tint\",\"type\":\"color\",\"n\":1,\"decode_ns\":15,") &&
         has(lines[0], "\"outcome\":\"applied\""));
  EXPECT(has(lines[1], "\"id\":1,") &&
         has(lines[1], "\"version\":3,\"kind\":\"material\"") &&  // unchanged: OBJECT is rejected
         has(lines[1], "\"param\":\"bad\",\"type\":\"object\",") &&
         has(lines[1], "\"outcome\":\"rejected\""));
  EXPECT(has(lines[2], "\"id\":null,\"by_id\":null,\"rid\":\"999\",\"version\":null,") &&
         has(lines[2], "\"outcome\":\"applied\""));

  log.canvas_item_set_use_parent_material(main_ctx, 900, true);
  log.canvas_item_set_instance_shader_parameter(main_ctx, 900, "inst_color", applied);
  log.canvas_set_modulate(main_ctx, 1);
  log.canvas_light_attach_to_canvas(main_ctx, 10, 1);
  log.canvas_light_attach_to_canvas(main_ctx, 11, 0);  // detached: not a refusal
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 5);
  EXPECT(has(lines[0], "\"op\":\"canvas_item_set_use_parent_material\",") &&
         has(lines[0], "\"rid\":\"900\",") &&
         has(lines[0], "\"kind\":\"item-material\",") && has(lines[0], "\"value\":1,") &&
         has(lines[0], "\"outcome\":\"applied\""));
  EXPECT(has(lines[1], "\"op\":\"canvas_item_set_instance_shader_parameter\",") &&
         has(lines[1], "\"rid\":\"900\",") &&
         has(lines[1], "\"param\":\"inst_color\",\"type\":\"color\","));
  EXPECT(has(lines[2], "\"op\":\"canvas_set_modulate\",") && has(lines[2], "\"rid\":\"1\",") &&
         has(lines[2], "\"kind\":\"item-material\","));
  EXPECT(has(lines[3], "\"op\":\"canvas_light_attach_to_canvas\",") &&
         has(lines[3], "\"rid\":\"10\",") &&
         has(lines[3], "\"kind\":\"item-material\",\"status\":\"unsupported\","
                       "\"reason\":\"canvas-light\",") &&
         has(lines[3], "\"target\":\"1\","));
  EXPECT(has(lines[4], "\"rid\":\"11\",\"version\":null,\"kind\":\"item-material\","
                       "\"status\":null,\"reason\":null,") &&
         has(lines[4], "\"target\":null,"));

  // G6k (calibrator 9): canvas lines, decode only, no registry.
  const float global_transform[6] = {1.0f, 0.0f, 0.0f, 1.0f, 8.5f, 4.25f};
  const float mirroring[2] = {16.25f, 8.5f};
  const float repeat_size[2] = {32.5f, 24.25f};
  log.viewport_remove_canvas(main_ctx, 1000, 1001);
  log.viewport_remove_canvas(main_ctx, 0, 1002);  // null viewport: target absent
  log.viewport_set_global_canvas_transform(main_ctx, 1000, global_transform);
  log.viewport_set_canvas_stacking(main_ctx, 1000, 1001, 2, 0);
  log.canvas_set_item_mirroring(main_ctx, 1001, 1100, mirroring);
  log.canvas_set_item_repeat(main_ctx, 1100, repeat_size, 3);
  log.canvas_set_parent(main_ctx, 1001, 1003);
  log.canvas_set_parent(main_ctx, 1001, 0);  // RID(): parent absent
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 8);
  EXPECT(has(lines[0], "\"op\":\"viewport_remove_canvas\",") && has(lines[0], "\"rid\":\"1001\",") &&
         has(lines[0], "\"kind\":\"canvas\",") && has(lines[0], "\"target\":\"1000\","));
  EXPECT(has(lines[1], "\"rid\":\"1002\",") && has(lines[1], "\"target\":null,"));
  EXPECT(has(lines[2], "\"op\":\"viewport_set_global_canvas_transform\",") &&
         has(lines[2], "\"rid\":\"1000\",") &&
         has(lines[2], "\"transform\":[1,0,0,1,8.5,4.25],"));
  EXPECT(has(lines[3], "\"op\":\"viewport_set_canvas_stacking\",") &&
         has(lines[3], "\"rid\":\"1001\",") && has(lines[3], "\"target\":\"1000\",") &&
         has(lines[3], "\"layer\":2,") && has(lines[3], "\"sublayer\":0,"));
  EXPECT(has(lines[4], "\"op\":\"canvas_set_item_mirroring\",") &&
         has(lines[4], "\"rid\":\"1001\",") && has(lines[4], "\"target\":\"1100\",") &&
         has(lines[4], "\"mirroring\":[16.25,8.5],"));
  EXPECT(has(lines[5], "\"op\":\"canvas_set_item_repeat\",") && has(lines[5], "\"rid\":\"1100\",") &&
         has(lines[5], "\"repeat\":[32.5,24.25,3]}"));
  EXPECT(has(lines[6], "\"op\":\"canvas_set_parent\",") && has(lines[6], "\"rid\":\"1001\",") &&
         has(lines[6], "\"parent\":\"1003\","));
  EXPECT(has(lines[7], "\"rid\":\"1001\",") && has(lines[7], "\"parent\":null,"));
  for (const std::string &l : lines) {
    EXPECT(has(l, "\"kind\":\"canvas\",") && has(l, "\"status\":null,\"reason\":null,"));
  }

  // free: a known shader or material is logged and leaves the registry.
  log.free_rid(main_ctx, 700);
  log.free_rid(main_ctx, 800);
  log.free_rid(main_ctx, 54321);  // unknown: silent
  lines = split_lines(log.take_lines());
  EXPECT(lines.size() == 2);
  EXPECT(has(lines[0], "\"op\":\"free\",\"id\":1,") &&
         has(lines[0], "\"rid\":\"700\",\"version\":1,\"kind\":\"shader\",\"status\":\"freed\""));
  // G55d (D5): freeing shader 700 set material 800 (which named it) to no shader, version 3 -> 4,
  // with no line of its own; the material's own free then carries version 4.
  EXPECT(has(lines[1], "\"op\":\"free\",\"id\":1,") &&
         has(lines[1], "\"rid\":\"800\",\"version\":4,\"kind\":\"material\",\"status\":\"freed\""));
  EXPECT(log.shader_id(700) == 0 && log.material_id(800) == 0);

  // PM1 (rule 12): multimesh lines, their own shape; set_buffer's floats and SHA-256; `state`.
  {
    const float buf[2] = {1.0f, 2.5f};
    log.multimesh_call(main_ctx, "multimesh_set_buffer", 4242, 3, true, 7,
                       grc::rs::MultimeshArgs().buffer("floats", "sha256", buf, 2));
    log.multimesh_call(main_ctx, "multimesh_set_visible_instances", 4243, 0, false, 0,
                       grc::rs::MultimeshArgs().i64("visible", 5), false);
    log.multimesh_call(main_ctx, "multimesh_set_custom_aabb", 4242, 3, true, 8,
                       grc::rs::MultimeshArgs().floats("aabb", buf, 2), true);
    const std::vector<float> shadow = {1.0f, 2.5f};
    grc::rs::MultimeshState st;
    st.frame = 9;
    st.rid = 4242;
    st.id = 3;
    st.version = 8;
    st.instances = 1;
    st.buffer = &shadow;
    st.mesh = 2;
    log.multimesh_state(main_ctx, st);
    st.status = "unsupported";
    st.reason = "multimesh-3d";
    st.format = "3d";
    log.multimesh_state(main_ctx, st);
    lines = split_lines(log.take_lines());
    EXPECT(lines.size() == 5);
    // sha256 of the LE bytes of {1.0f, 2.5f}: 00 00 80 3f 00 00 20 40.
    const std::string sha = "\"sha256\":\"";
    EXPECT(has(lines[0], "{\"frame\":7,\"t_us\":") &&
           has(lines[0], ",\"thread\":\"main\",\"kind\":\"multimesh\","
                         "\"call\":\"multimesh_set_buffer\",\"rid\":\"4242\",\"id\":3,"
                         "\"accepted\":true,\"version\":7,\"floats\":2,\"sha256\":\""));
    EXPECT(has(lines[1], "\"rid\":\"4243\",\"id\":null,\"accepted\":false,\"version\":null,"
                         "\"visible\":5}"));
    EXPECT(has(lines[2], "\"aabb\":[1,2.5],\"omitted\":true}"));
    EXPECT(has(lines[3], "{\"frame\":9,") &&
           has(lines[3], "\"call\":\"state\",\"rid\":\"4242\",\"id\":3,\"version\":8,"
                         "\"instances\":1,\"format\":\"2d\",\"colors\":false,\"custom\":false,"
                         "\"visible\":-1,\"mesh\":2,\"status\":\"ok\",\"reason\":null,"
                         "\"buffer_sha256\":\""));
    const std::size_t a = lines[0].find(sha) + sha.size();
    const std::size_t b = lines[3].find("\"buffer_sha256\":\"") + 17;
    EXPECT(lines[0].substr(a, 64) == lines[3].substr(b, 64));
    EXPECT(has(lines[4], "\"format\":\"3d\",") &&
           has(lines[4], "\"status\":\"unsupported\",\"reason\":\"multimesh-3d\","
                         "\"buffer_sha256\":null}"));
  }
  // HC1 `hook-log-off-formats-nothing`: with keep_lines false the log formats and buffers no
  // line, but its registry moves exactly as with lines on (ids, versions, a free retiring ids).
  {
    ResourceLog on;
    ResourceLog off;
    on.start(1000000, 900, true);
    off.start(1000000, 900, false);
    EXPECT(!off.wants_lines() && on.wants_lines());
    for (ResourceLog *l : {&on, &off}) {
      l->texture_2d_create(main_ctx, 300, rgba8(8, 8, "bb"));
      l->texture_2d_update(main_ctx, 300, rgba8(8, 8, "cc"), 0);
      l->texture_2d_placeholder_create(main_ctx, 301);
      l->resource_event(main_ctx, "store", "bb", 100, "ok");
      l->serve_event(main_ctx, "pin", "bb", 100, "current", 0, -1, false);
      l->free_rid(main_ctx, 300);
    }
    EXPECT(on.lines_formatted() == 6);
    EXPECT(!on.take_lines().empty());
    EXPECT(off.lines_formatted() == 0);
    EXPECT(off.take_lines().empty() && off.deferred_lines() == 0);
    EXPECT(on.texture_id(301) == off.texture_id(301) && off.texture_id(301) == 2);
    EXPECT(off.texture_id(300) == on.texture_id(300));
    // A multimesh line (its buffer digest included) is not made either.
    grc::rs::MultimeshArgs args;
    args.buffer("floats", "sha256", nullptr, 0);
    EXPECT(args.text().empty() == !grc::rs::resource_log().wants_lines());
    off.multimesh_call(main_ctx, "multimesh_set_buffer", 5, 1, true, 2, args, false);
    EXPECT(off.lines_formatted() == 0 && off.take_lines().empty());
  }

  // A hook's own arguments are made only for a line that is written, and the line is the one the
  // ready-made arguments give.
  {
    const float values[3] = {1.5f, -0.1f, 1e-7f};
    int made = 0;
    const auto make = [&] {
      ++made;
      return grc::rs::MultimeshArgs().i64("index", 7).floats("transform", values, 3);
    };
    for (const bool keep : {false, true}) {
      ResourceLog lazy;
      ResourceLog eager;
      lazy.start(1000000, 900, keep);
      eager.start(1000000, 900, keep);
      made = 0;
      lazy.multimesh_call(main_ctx, "multimesh_instance_set_transform", 5, 1, true, 2, make);
      lazy.particles_call(main_ctx, "particles_emit", 6, 2, false, 3, make, true);
      EXPECT(made == (keep ? 2 : 0));
      eager.multimesh_call(main_ctx, "multimesh_instance_set_transform", 5, 1, true, 2, make());
      eager.particles_call(main_ctx, "particles_emit", 6, 2, false, 3, make(), true);
      const std::string text = lazy.take_lines();
      EXPECT(text == eager.take_lines() && text.empty() == !keep);
      EXPECT(lazy.lines_formatted() == eager.lines_formatted());
      lazy.stop();
      made = 0;
      lazy.multimesh_call(main_ctx, "multimesh_instance_set_transform", 5, 1, true, 2, make);
      EXPECT(made == 0);
    }
  }

  // PM5 ("Hook log and counters"): particles lines, the multimesh lines' shape.
  {
    const float f = 2.0f;
    log.particles_call(main_ctx, "particles_set_lifetime", 4300, 1, true, 3,
                       grc::rs::MultimeshArgs().floats("lifetime", &f, 1));
    log.particles_call(main_ctx, "particles_set_process_material", 4300, 1, true, 4,
                       grc::rs::MultimeshArgs().id("material", 2).rid("material_rid", 99));
    log.particles_state(main_ctx, 11, 0, 1,
                        "\"status\":\"freed\",\"reason\":null,\"version\":5,\"floats\":null");
    lines = split_lines(log.take_lines());
    EXPECT(lines.size() == 3);
    EXPECT(has(lines[0], ",\"kind\":\"particles\",\"call\":\"particles_set_lifetime\","
                         "\"rid\":\"4300\",\"id\":1,\"accepted\":true,\"version\":3,"
                         "\"lifetime\":[2]}"));
    EXPECT(has(lines[1], "\"material\":2,\"material_rid\":\"99\"}"));
    EXPECT(has(lines[2], "{\"frame\":11,") &&
           has(lines[2], "\"kind\":\"particles\",\"call\":\"state\",\"rid\":null,\"id\":1,"
                         "\"status\":\"freed\",\"reason\":null,\"version\":5,\"floats\":null}"));
  }

  viewport_ids_match_mirror();
  canvas2d_ids_match_mirror();

  if (g_failures != 0) {
    std::fprintf(stderr, "rs_resource_log_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("rs_resource_log_test: ok\n");
  return 0;
}
