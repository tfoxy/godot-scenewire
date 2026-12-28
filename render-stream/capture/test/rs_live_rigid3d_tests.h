// Included by rs_live_test.cpp to use the same fake transport and frame helpers.
#pragma once

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <condition_variable>
#include <cstdlib>
#include <limits>

#include "rs_rigid3d.h"
#include "rs_rigid3d_materials.h"

namespace grc::rs2 {
struct Rigid3dTestAccess {
  static const Hub::Conn &conn(Hub &hub) { return *hub.conns_.at(1); }
};
}  // namespace grc::rs2

namespace {
namespace rigid = grc::rs::rigid3d;

std::string rigid_vector(const char *name) {
  const auto bytes = read_file(std::string(GRC_GOLDEN24_DIR) + "/../../rs-core/test/rigid3d/" + name);
  check(!bytes.empty(), std::string("read rigid3d vector ") + name);
  return bytes;
}

Session rigid_session() {
  auto s = make_template(Delivery::Inline);
  s.clear_color = {0, 0, 0, 1};
  s.capture.calibrator_version = 8;
  s.capture.hooks_planned = {"canvas_item_add_rect"};
  s.materials.shader_policy = ShaderPolicy::ParametersOnly;
  s.features = {};
  s.features.ops = {"add_rect"};
  s.features.publication = "snapshot-or-patch";
  return s;
}

LiveConfig rigid_config() {
  LiveConfig cfg;
  cfg.rigid3d = 1;
  return cfg;
}

rigid::View rigid_view(int step = 1) {
  const rigid::Pose identity{1,0,0, 0,1,0, 0,0,1, 0,0,0};
  auto mesh = [&](float x, float z, float h, std::uint8_t color) {
    rigid::Mesh m;
    m.pose = identity;
    m.pose[9] = x;
    m.pose[11] = z;
    m.vertices = {-h,h,0, h,h,0, h,-h,0, -h,-h,0};
    m.indices = {0,1,2,0,2,3};
    m.color = color;
    return m;
  };
  rigid::View v;
  v.camera = identity;
  v.camera[6] = -0.0f;  // The vector uses -sin(yaw).
  v.camera[9] = step >= 3 ? 0.5f : 0;
  v.fov = 90;
  v.near_clip = 0.1f;
  v.far_clip = 20;
  if (step < 4) v.meshes[v.count++] = mesh(step == 1 ? 0 : 0.75f, -2, 0.5f, 1);
  v.meshes[v.count++] = mesh(0, -4, 2, 2);
  return v;
}

Captured rigid_picture(int step, std::uint64_t frame, std::uint64_t generation = 1) {
  Captured result;
  result.rigid3d = rigid::World::make(rigid_view(step), generation);
  result.state.frame = frame;
  CanvasState canvas;
  canvas.id = 1;
  canvas.origin = Origin::RootQuery;
  canvas.role = CanvasRole::Root;
  canvas.attached = true;
  canvas.items = {1};
  result.state.canvases.push_back(canvas);
  ItemState hud;
  hud.id = 1;
  hud.parent = {ParentKind::Canvas, 1};
  hud.content_version = step == 1 ? 1 : step == 4 ? 3 : 2;
  hud.commands = {golden::add_rect({308, 148, 24, 12},
                                   {step == 1 ? 0.f : 1.f, 1, step == 4 ? 1.f : 0.f, 1})};
  result.state.items.push_back(hud);
  return result;
}

void rigid_open(Hub &hub, const std::string &hello, std::uint64_t frame = 1,
                const std::string &carrier = "ws", std::uint32_t id = 1) {
  auto event = opened(id);
  event.carrier = carrier;
  hub.on_event(event, frame);
  hub.on_event(text(id, hello), frame);
}

void rigid_frame(Hub &hub, const Captured &picture, std::uint64_t delivery) {
  hub.on_frame(delivery, delivery * 16000000, &picture, picture.state.frame, 1000);
}

void test_rigid_world() {
  auto v = rigid_view();
  auto frozen = rigid::World::make(v, 1);
  check(frozen && frozen->bytes().size() == 267, "two-mesh world");
  v.count = 0;
  v.camera[9] = -32;
  v.camera[10] = 32;
  auto empty = rigid::World::make(v, 2);
  check(empty && empty->bytes().size() == 61 && frozen && frozen->bytes().size() == 267,
        "empty world, inclusive position bounds and immutable earlier registration");
  v = rigid_view();
  v.camera[0] = 1.000049f;
  check(bool(rigid::World::make(v, 1)), "basis inside tolerance");
  for (int i = 0; i < 14; ++i) {
    v = rigid_view();
    switch (i) {
      case 0: v.count = 3; break;
      case 1: v.camera[9] = 32.001f; break;
      case 2: v.camera[0] = 1.000051f; break;
      case 3: v.meshes[0].pose[0] = -1; break;
      case 4: v.camera[5] = std::numeric_limits<float>::quiet_NaN(); break;
      case 5: v.meshes[1].pose[11] = std::numeric_limits<float>::infinity(); break;
      case 6: v.meshes[0].indices[1] = 2; break;
      case 7: v.meshes[1].vertices[2] = 1; break;
      case 8: v.meshes[0].color = 3; break;
      case 9: v.near_clip = 0.11f; break;
      case 10: v.far_clip = 21; break;
      case 11: v.fov = 89; break;
      case 12: v.camera[0] = v.camera[4] = v.camera[8] = 1.00004f; break;
      case 13: v.camera[1] = 0.001f; break;
    }
    check(!rigid::World::make(v, 1), "invalid world " + std::to_string(i));
  }
  v = rigid_view();
  const double yaw = std::acos(-1.) / 18;
  v.camera[0] = v.camera[8] = static_cast<float>(std::cos(yaw));
  v.camera[2] = static_cast<float>(std::sin(yaw));
  v.camera[6] = -v.camera[2];
  auto rotated = rigid::World::make(v, 1);
  auto bytes = rigid_vector("yaw.rs24");
  check(rotated && bytes.size() >= 267 &&
        !std::memcmp(bytes.data() + bytes.size() - 267, rotated->bytes().data(), 267),
        "yaw block matches independent row-major vector");
}

void test_rigid_negotiation(const std::string &hello) {
  auto reject = [](std::string offer, LiveConfig config, Session session, std::string carrier) {
    FakeTransport t;
    Hub hub(&t, config, session);
    hub.set_rigid3d_generation(1);
    rigid_open(hub, offer, 1, carrier);
    rigid_frame(hub, rigid_picture(1, 10), 10);
    const auto closes = t.of(Sent::Close);
    check(t.of(Sent::Binary).empty() && closes.size() == 1 && closes[0].code == 1002 &&
          closes[0].text == "protocol", "terminal refusal before session: " + offer);
  };
  reject(hello, LiveConfig{}, rigid_session(), "ws");
  reject(hello, rigid_config(), rigid_session(), "wt");
  auto bad = rigid_session();
  bad.clear_color[3] = 0;
  reject(hello, rigid_config(), bad, "ws");
  bad = rigid_session();
  bad.viewport.presentation_size[0] = 641;
  reject(hello, rigid_config(), bad, "ws");
  void (*const window_changes[])(Session &) = {
      [](Session &s) { s.viewport.logical_size[0] = 641; },
      [](Session &s) { s.viewport.host_window_size[1] = 361; },
      [](Session &s) { s.viewport.stretch.mode = StretchMode::CanvasItems; },
      [](Session &s) { s.content_scale_factor = 2; },
      [](Session &s) { s.host_visible_rect[0] = 1; },
      [](Session &s) { s.root_canvas_xform[4] = 1; },
      [](Session &s) { s.host_final_xform[5] = std::numeric_limits<float>::quiet_NaN(); }};
  for (const auto change : window_changes) {
    bad = rigid_session();
    change(bad);
    reject(hello, rigid_config(), bad, "ws");
  }
  // Version 2 answers to the same window rule. Its session here is granted on the plain window,
  // so each change alone refuses it.
  auto granted = rigid_session();
  granted.resources.fetch = Fetch::Http;
  granted.resources.has_http_path = true;
  granted.resources.http_path = "/resources/sha256/";
  granted.resources.auth = Auth::Bearer;
  granted.resources.inline_max_bytes = 0;
  auto config_2 = rigid_config();
  config_2.rigid3d = 2;
  const auto hello_2 = rigid_vector("v2/hello.txt");
  rigid::materials::View empty;
  empty.camera = rigid_view().camera;
  empty.fov = 90;
  empty.near_clip = 0.1f;
  empty.far_clip = 20;
  auto picture = rigid_picture(1, 10);
  rigid::attach_world(picture, rigid::materials::World::make(empty, 1,
                                                             granted.resources.max_payload_bytes));
  auto offer_2 = [&](const Session &session, bool plain) {
    FakeTransport t;
    Hub hub(&t, config_2, session);
    hub.set_rigid3d_generation(1);
    rigid_open(hub, hello_2);
    rigid_frame(hub, picture, 10);
    const auto closes = t.of(Sent::Close);
    const auto errors = t.of(Sent::Text);
    if (plain) {
      check(t.of(Sent::Binary).size() == 2 && closes.empty() && errors.empty(),
            "version 2 is granted on the plain window");
    } else {
      check(t.of(Sent::Binary).empty() && closes.size() == 1 && closes[0].code == 1002 &&
            errors.size() == 1 && has(errors[0].text, "rigid3d requires a plain 640x360 window"),
            "version 2 gets no session on another window");
    }
  };
  offer_2(granted, true);
  std::vector<void (*)(Session &)> refused_2(std::begin(window_changes), std::end(window_changes));
  refused_2.push_back([](Session &s) { s.viewport.presentation_size[0] = 641; });
  refused_2.push_back([](Session &s) { s.clear_color[3] = 0; });
  for (const auto change : refused_2) {
    auto other = granted;
    change(other);
    offer_2(other, false);
  }
  const std::pair<std::string, std::string> changes[] = {
      {R"(,"rigid3d":1)", ""}, {R"("rigid3d":1)", R"("rigid3d":1,"rigid3d":1)"},
      {R"("rigid3d":1)", R"("rigid3d":true)"}, {R"("rigid3d":1)", R"("rigid3d":"1")"},
      {R"("rigid3d":1)", R"("rigid3d":2)"}, {"native", "web-export"}, {"submitted", "applied"},
      {"window\":1", "window\":2"}, {"640", "641"}, {"css_h\":360", "css_h\":361"},
      {"1000", "1001"}, {"decoded", "block"}, {"none", "etc2"},
      {R"("gpu_formats":"none","rigid3d":1)", R"("rigid3d":1,"gpu_formats":"none")"},
      {R"("rigid3d")", R"("input_echo":true,"rigid3d")"},
      {R"("rigid3d")", R"("live_coding":"zstd","rigid3d")"},
      {R"("rigid3d")", R"("item_meta":{"fields":["class"],"groups":[],"meta_keys":[]},"rigid3d")"}};
  for (const auto &change : changes) {
    auto offer = hello;
    const auto pos = offer.find(change.first);
    check(pos != std::string::npos, "hello mutation " + change.first);
    if (pos != std::string::npos)
      reject(offer.replace(pos, change.first.size(), change.second), rigid_config(), rigid_session(), "ws");
  }
}

std::string repeated(const char *text, int count) {
  std::string out;
  while (count-- > 0) out += text;
  return out;
}

// The limit counts decoded UTF-8 bytes. Escapes are longer on the wire and
// shorter in the parsed name, which keeps one '?' per non-ASCII escape.
void test_rigid_receiver_name(const std::string &hello) {
  struct Name {
    const char *label;
    std::string wire;
    std::string parsed;
    bool fits;
  };
  const Name names[] = {
      {"64 ASCII", repeated("a", 64), repeated("a", 64), true},
      {"32 two-byte escapes", repeated("\\u00e9", 32), repeated("?", 32), true},
      {"16 surrogate pairs", repeated("\\ud83d\\ude00", 16), repeated("?", 32), true},
      {"32 raw two-byte characters", repeated("\xc3\xa9", 32), repeated("\xc3\xa9", 32), true},
      {"65 ASCII", repeated("a", 65), repeated("a", 65), false},
      {"33 two-byte escapes", repeated("\\u00e9", 33), repeated("?", 33), false},
      {"17 surrogate pairs", repeated("\\ud83d\\ude00", 17), repeated("?", 34), false},
  };
  for (const auto &name : names) {
    for (const bool mode : {true, false}) {
      const auto label = std::string(mode ? "rigid3d" : "ordinary") + " receiver name, " + name.label;
      std::string offer = mode ? hello : kHelloSubmitted;
      const std::string old = mode ? R"("receiver":"godot-receiver")" : R"("receiver":"t")";
      const auto pos = offer.find(old);
      check(pos != std::string::npos, label + ": hello mutation");
      if (pos == std::string::npos) continue;
      offer.replace(pos, old.size(), R"("receiver":")" + name.wire + '"');
      FakeTransport t;
      Hub hub(&t, mode ? rigid_config() : LiveConfig{}, rigid_session());
      hub.set_rigid3d_generation(1);
      rigid_open(hub, offer);
      rigid_frame(hub, rigid_picture(1, 10), 10);
      const auto closes = t.of(Sent::Close);
      if (mode && !name.fits) {
        check(t.of(Sent::Binary).empty(), label + ": no binary message");
        check(closes.size() == 1 && closes[0].code == 1002 && closes[0].text == "protocol",
              label + ": closed with 1002");
      } else {
        check(t.of(Sent::Binary).size() == 2 && closes.empty(), label + ": session and picture");
        check(hub.summaries().front().receiver == name.parsed, label + ": parsed name");
      }
    }
  }
}

void check_vector_transactions(const std::vector<Sent> &bin, const char *name, std::size_t count) {
  const auto raw = rigid_vector(name);
  const std::vector<std::uint8_t> bytes(raw.begin(), raw.end());
  check(bin.size() == count + 1 && bytes.size() >= 12, "session and all expected pictures");
  if (bin.size() != count + 1 || bytes.size() < 12) return;
  const auto session = meta_at(bin[0].bytes, 8);
  check(has(session, R"("credit_window":1)") && has(session, R"("rigid3d":1,"blocks":)"),
        "granted session suffix and one credit");
  std::size_t offset = 12 + u32le(bytes, 8);
  for (std::size_t i = 1; i <= count; ++i) {
    if (offset + 4 > bytes.size()) break;
    const auto end = offset + 4 + u32le(bytes, offset);
    check(end <= bytes.size() && bin[i].bytes.size() == end - offset &&
              std::equal(bin[i].bytes.begin(), bin[i].bytes.end(), bytes.begin() + offset),
          std::string("complete transaction matches ") + name + " #" + std::to_string(i));
    offset = end;
  }
  check(offset == bytes.size(), "all vector records consumed");
}

void test_rigid_delivery(const std::string &hello) {
  FakeTransport t;
  auto cfg = rigid_config();
  cfg.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/rigid-delivery";
  std::vector<std::uint64_t> selected;
  cfg.capture_selected = [&](const Session &s, std::uint64_t frame, std::uint64_t) {
    check(s.rigid3d, "selection requires grant");
    selected.push_back(frame);
  };
  Hub hub(&t, cfg, rigid_session());
  hub.set_rigid3d_generation(1);
  rigid_open(hub, hello, 8);
  rigid_frame(hub, rigid_picture(1, 7), 8);
  auto failed = rigid_picture(1, 9);
  failed.state.failures.push_back({});
  rigid_frame(hub, failed, 9);
  failed.state.failures.clear();
  failed.rigid3d.reset();
  rigid_frame(hub, failed, 10);
  check(t.sent.empty(), "pre-hello, failed or incomplete captures cannot start delivery");
  auto first = rigid_picture(1, 10);
  const auto second = rigid_picture(2, 20);
  rigid_frame(hub, first, 21);  // A newer pose already exists.
  const auto stream = hub.summaries().front().stream_id;
  auto submit = [&](int seq) { hub.on_event(text(1, ack(stream, seq, "submitted")), seq * 10 + 12); };
  rigid_frame(hub, rigid_picture(4, 18), 22);
  rigid_frame(hub, second, 23);
  check(t.of(Sent::Binary).size() == 2 && hub.summaries().front().coalesced == 2,
        "coalesce to the latest world while out of credit");
  submit(1);
  rigid_frame(hub, first, 24);
  rigid_frame(hub, second, 25);
  submit(2);
  rigid_frame(hub, rigid_picture(3, 30), 30);
  submit(3);
  rigid_frame(hub, rigid_picture(4, 40), 40);
  check(selected == std::vector<std::uint64_t>{10,20,30,40}, "selected original frames only");
  const auto bin = t.of(Sent::Binary);
  check_vector_transactions(bin, "replay.rs24", 4);
  check(has(read_file(cfg.tap_dir + "/live-1.jsonl"), R"("sample_frame":10,"delivery_frame":21)"),
        "delivery trace distinguishes held frame from callback");
  if (const char *path = std::getenv("GRC_RIGID3D_TEST_STREAM")) {
    std::ofstream file(path, std::ios::binary);
    for (const auto &s : bin)
      file.write(reinterpret_cast<const char *>(s.bytes.data()), s.bytes.size());
    file.close();
    check(file.good(), "write rigid3d stream for independent validator");
  }
  hub.on_event(text(1, resync(stream, 4)), 41);
  hub.set_rigid3d_generation(0);
  auto held = rigid_picture(1, 42);
  rigid_frame(hub, held, 42);
  hub.set_rigid3d_generation(2);
  rigid_frame(hub, held, 43);
  check(t.of(Sent::Binary).size() == 5, "invalidation survives restoration and held delivery");
  rigid_frame(hub, rigid_picture(4, 44, 2), 44);
  check(hub.summaries().front().full == 2, "fresh generation can resync full");
  hub.on_event(closed(1, 1000), 45);
  const auto &gone = Rigid3dTestAccess::conn(hub);
  check(!gone.base && !gone.form->last_tx && !gone.form->spare_out,
        "disconnect releases the picture and coded bytes");
  t.sent.clear();
  rigid_open(hub, hello, 48, "ws", 2);
  rigid_frame(hub, rigid_picture(4, 47, 2), 49);
  check(t.sent.empty(), "reconnect waits for a new sample");
  rigid_frame(hub, rigid_picture(4, 50, 2), 50);
  check_vector_transactions(t.of(Sent::Binary), "reconnect.rs24", 1);
}

void test_rigid_sharing(const std::string &hello) {
  FakeTransport t;
  auto cfg = rigid_config();
  cfg.auth_token = std::string(64, 'a');
  auto offer = hello;
  offer.replace(offer.find("null"), 4, "\"" + cfg.auth_token + "\"");
  offer.replace(offer.find("null"), 4, "\"" + std::string(64, 'b') + "\"");
  Hub hub(&t, cfg, rigid_session());
  hub.set_rigid3d_generation(1);
  rigid_open(hub, offer);
  rigid_open(hub, offer, 1, "ws", 2);
  rigid_frame(hub, rigid_picture(1, 10), 12);
  const auto bin = t.of(Sent::Binary);
  const auto s = hub.summaries();
  check(bin.size() == 4 && bin[1].bytes == bin[3].bytes &&
        has(meta_at(bin[1].bytes, 0), R"("name":"rigid3d")") &&
        s.size() == 2 && s[0].predict_shared + s[1].predict_shared == 1 &&
        s[0].shared_sends + s[1].shared_sends == 1,
        "authenticated viewers share the granted full and predicted bytes");
}

void test_rigid_stale(const std::string &hello) {
  FakeTransport t;
  auto cfg = rigid_config();
  cfg.stale_coalesce_frame = 1;
  Hub hub(&t, cfg, rigid_session());
  hub.set_rigid3d_generation(1);
  rigid_open(hub, hello);
  rigid_frame(hub, rigid_picture(1, 10), 10);
  rigid_frame(hub, rigid_picture(2, 20), 20);
  const auto &c = Rigid3dTestAccess::conn(hub);
  check(bool(c.stale), "old target is held before invalidation");
  hub.set_rigid3d_generation(0);
  hub.set_rigid3d_generation(2);
  hub.on_event(text(1, ack(c.s.stream_id, 1, "submitted")), 21);
  rigid_frame(hub, rigid_picture(3, 30, 2), 30);
  const auto bin = t.of(Sent::Binary);
  check(!c.stale && !c.stale_held && bin.size() == 3 &&
        has(meta_at(bin.back().bytes, 0), R"("frame":30,)"), "retire stale target on invalidation");
}

void test_rigid_disabled() {
  auto encode = [](bool attached) {
    FakeTransport t;
    Hub hub(&t, LiveConfig{}, rigid_session());
    rigid_open(hub, kHelloSubmitted);
    auto picture = rigid_picture(1, 10);
    if (!attached) picture.rigid3d.reset();
    rigid_frame(hub, picture, 12);
    const auto bin = t.of(Sent::Binary);
    check(bin.size() == 2, "ordinary session and full");
    if (bin.size() != 2) return std::string();
    std::string bytes;
    for (const auto &s : bin) bytes.append(s.bytes.begin(), s.bytes.end());
    const auto id = bytes.find(hub.summaries().front().stream_id);
    if (id != std::string::npos) bytes.replace(id, 32, 32, '0');
    check(!has(bytes, "rigid3d") && has(bytes, R"("frame":12,)"), "ordinary wire and frame");
    return bytes;
  };
  check(encode(true) == encode(false), "ordinary bytes ignore an attached world");
}

// Block the worker inside enqueue. Only sync() can complete the job's selection
// on the main thread, so this remains deterministic even on a fast worker.
void test_rigid_outstanding(const std::string &hello) {
  struct BlockingTransport : FakeTransport {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered = false, proceed = false;
    bool send_binary(std::uint32_t id, std::vector<std::uint8_t> bytes) override {
      std::unique_lock<std::mutex> lock(mutex);
      entered = true;
      cv.notify_all();
      cv.wait(lock, [&] { return proceed; });
      return FakeTransport::send_binary(id, std::move(bytes));
    }
  } t;
  auto cfg = rigid_config();
  cfg.formation = Formation::Thread;
  cfg.formation_wait = false;
  int selected = 0;
  cfg.capture_selected = [&](const Session &, std::uint64_t, std::uint64_t) { ++selected; };
  Hub hub(&t, cfg, rigid_session());
  hub.set_rigid3d_generation(1);
  rigid_open(hub, hello);
  rigid_frame(hub, rigid_picture(1, 10), 10);
  {
    std::unique_lock<std::mutex> lock(t.mutex);
    check(t.cv.wait_for(lock, std::chrono::seconds(5), [&] { return t.entered; }) && !selected,
          "formation is outstanding at invalidation");
    t.proceed = true;
    t.cv.notify_all();
  }
  hub.set_rigid3d_generation(0);
  check(selected == 1, "invalidation completed pending selection before returning");
  hub.on_event(text(1, ack(hub.summaries().front().stream_id, 1, "submitted")), 11);
  rigid_frame(hub, rigid_picture(2, 12), 12);
  hub.sync();
  check(t.of(Sent::Binary).size() == 2 && selected == 1, "no enqueue after invalidation");
}

void check_closing_ack(Hub &hub, const std::string &label, std::uint64_t ignored) {
  const auto &c = Rigid3dTestAccess::conn(hub);
  check(c.s.acks_ignored == ignored && !c.s.acks[0] && !c.s.acks[1] && !c.s.acks[2] &&
        !c.s.resyncs && !c.s.credits && !c.credit && !c.resync &&
        c.window == std::deque<std::uint64_t>{1} && c.uncredited.count(1) &&
        !c.acked_frame && !c.has_rtt && c.credit_rtt.empty() &&
        c.sent_at.count(1) && !c.sent_at.at(1).acked && c.latency[2].empty(),
        label + " ignores queued control without credit, release, counters or latency");
}

void check_closing_log(const std::string &dir, const std::string &label, int expected) {
  int traces = 0;
  for (const auto &line : read_lines(dir + "/live-1.jsonl")) {
    if (has(line, R"("event":"ack")") && has(line, R"("credited":false,"ignored":"closing")"))
      ++traces;
  }
  check(traces == expected, label + " ignored trace count");
}

void test_rigid_hub_close(const std::string &hello, bool mode, bool error) {
  const std::string label = std::string(mode ? "rigid" : "ordinary") + (error ? "-error" : "-finish");
  FakeTransport t;
  auto cfg = LiveConfig{};
  cfg.rigid3d = mode;
  cfg.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/" + label;
  Hub hub(&t, cfg, rigid_session());
  if (mode) hub.set_rigid3d_generation(1);
  rigid_open(hub, mode ? hello : kHelloSubmitted);
  rigid_frame(hub, rigid_picture(1, 10), 10);
  const auto id = hub.summaries().front().stream_id;
  const auto queued = text(1, ack(id, 1, "submitted"));
  if (error) hub.on_event(text(1, "{}"), 11);
  else hub.finish(EndReason::Shutdown, 11, 11000000);
  const auto &c = Rigid3dTestAccess::conn(hub);
  const auto base = c.base;
  const auto pins = c.window_payloads;
  const auto writes = t.sent.size();
  hub.on_event(queued, 12);
  if (mode) {
    check_closing_ack(hub, label, 1);
    hub.on_event(text(1, resync(id, 1)), 12);
    hub.on_event(text(1, ack(id, 100, "applied")), 12);
    check_closing_ack(hub, label, 3);
    check(c.base == base && c.window_payloads == pins && t.sent.size() == writes,
          label + " no picture release or further protocol error");
  } else {
    check(c.s.acks_ignored == 0 && c.s.credits == (error ? 0u : 1u) &&
          c.s.acks[2] == (error ? 0u : 1u), label + " ordinary handling unchanged");
  }
  hub.on_event(closed(1, 1000), 13);
  check_closing_log(cfg.tap_dir, label, mode ? 3 : 0);
}

void test_rigid_enqueue_close(const std::string &hello) {
  struct ClosingTransport : FakeTransport {
    bool closing = false;
    bool host_closing(std::uint32_t) const override { return closing; }
    bool send_binary(std::uint32_t id, std::vector<std::uint8_t> bytes) override {
      if (sent.empty()) return FakeTransport::send_binary(id, std::move(bytes));
      closing = true;
      return false;
    }
  } t;
  auto cfg = rigid_config();
  cfg.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/rigid-enqueue";
  bool selected = false;
  cfg.capture_selected = [&](const Session &, std::uint64_t, std::uint64_t) { selected = true; };
  Hub hub(&t, cfg, rigid_session());
  hub.set_rigid3d_generation(1);
  rigid_open(hub, hello);
  const auto queued = text(1, ack(hub.summaries().front().stream_id, 1, "submitted"));
  rigid_frame(hub, rigid_picture(1, 10), 10);
  check(!selected && t.closing, "failed enqueue closes without selection");
  hub.on_event(queued, 11);
  check_closing_ack(hub, "failed enqueue", 1);
  hub.on_event(closed(1, 1008), 11);
  check_closing_log(cfg.tap_dir, "failed enqueue", 1);
}

// Pass through the upgrade and messages, then fail the TLS write of the
// tagged pong or close reply. Both replies follow the queued acknowledgement
// even if TCP splits the two inbound frames across separate reads.
struct FailReplyTls : grc::live::TlsContext {
  struct Session : grc::live::TlsSession {
    std::string in, out;
    bool first = true;
    std::int64_t feed(const std::uint8_t *data, std::size_t len) override {
      const auto skip = first ? 1u : 0u;  // TLS sniff byte
      first = false;
      in.append(reinterpret_cast<const char *>(data + skip), len - skip);
      return len;
    }
    static std::int64_t drain(std::string &bytes, std::uint8_t *dst, std::size_t cap) {
      const auto n = bytes.copy(reinterpret_cast<char *>(dst), cap);
      bytes.erase(0, n);
      return n;
    }
    std::int64_t read(std::uint8_t *dst, std::size_t cap) override { return drain(in, dst, cap); }
    std::int64_t write(const std::uint8_t *data, std::size_t len) override {
      out.append(reinterpret_cast<const char *>(data), len);
      if (out.ends_with("fail-reply")) {
        out.clear();
        return -1;
      }
      return len;
    }
    std::int64_t take(std::uint8_t *dst, std::size_t cap) override { return drain(out, dst, cap); }
    std::uint32_t state() const override { return 0; }
    std::string error() const override { return "failed reply"; }
    void close_notify() override {}
  };
  std::unique_ptr<grc::live::TlsSession> new_session(std::string *) override {
    return std::make_unique<Session>();
  }
  std::string cert_sha256() const override { return std::string(64, 'a'); }
};

// The acknowledgement and the frame that begins closure travel together.
// Reading EOF is the barrier: process the queued events only after Closed.
void test_rigid_socket_close(const std::string &hello, bool mode, bool peer_first, bool abrupt) {
  const std::string label = std::string(mode ? "rigid" : "ordinary") +
                            (peer_first ? "-peer" : "-server") + (abrupt ? "-tls" : "");
  FailReplyTls tls;
  grc::live::ServerConfig server;
  if (abrupt) server.tls = &tls;
  grc::live::CarrierSet carriers(1, {});
  auto ws = std::make_unique<grc::live::WsCarrier>(server, nullptr, 0);
  auto *listener = ws.get();
  std::string error;
  const bool started = carriers.add(grc::live::kCarrierWs, std::move(ws), &error) &&
                       carriers.start(&error);
  check(started, label + " ws start " + error);
  if (!started) return;
  struct Socket {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    ~Socket() { if (fd >= 0) ::close(fd); }
  } socket;
  const int fd = socket.fd;
  const timeval timeout{5, 0};
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(listener->port());
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (fd < 0 || ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
      ::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address))) {
    check(false, label + " ws connect");
    return;
  }
  auto send_all = [&](const std::string &bytes) {
    std::size_t pos = 0;
    while (pos < bytes.size()) {
      const auto n = ::send(fd, bytes.data() + pos, bytes.size() - pos, 0);
      if (n <= 0) return false;
      pos += static_cast<std::size_t>(n);
    }
    return true;
  };
  const std::string request =
      "GET /render-stream HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(listener->port()) +
      "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Protocol: render-stream.24\r\n\r\n";
  check(send_all(abrupt ? "\x16" + request : request), label + " ws upgrade request");
  std::string reply;
  char buf[4096];
  while (!has(reply, "\r\n\r\n") && reply.size() < 8192) {
    const auto n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    reply.append(buf, n);
  }
  const auto opened_events = carriers.take_events();
  if (!has(reply, "101 ") || opened_events.size() != 1 ||
      opened_events.front().kind != grc::live::Event::Opened) {
    check(false, label + " ws upgrade " + reply);
    return;
  }
  auto cfg = LiveConfig{};
  cfg.rigid3d = mode;
  cfg.tap_dir = std::string(GRC_TEST_TMP_DIR) + "/" + label;
  Hub hub(&carriers, cfg, rigid_session());
  if (mode) hub.set_rigid3d_generation(1);
  hub.on_event(to_live_event(opened_events.front()), 1);
  hub.on_event(text(1, mode ? hello : kHelloSubmitted), 1);
  rigid_frame(hub, rigid_picture(1, 10), 10);
  const auto id = hub.summaries().front().stream_id;
  const auto submitted = ack(id, 1, "submitted");
  check(submitted.size() < 126, "short submitted frame");
  std::string pair{char(0x81), char(0x80 | submitted.size())};
  pair.append(4, '\0');  // masked with zeros
  pair += submitted;
  // Peer CLOSE, ping to trigger a failed pong, or unsupported binary.
  pair += char(peer_first ? 0x88 : abrupt ? 0x89 : 0x82);
  std::string payload;
  if (abrupt) {
    if (peer_first) payload = "\x03\xe8";  // 1000
    payload += "fail-reply";
  }
  pair += char(0x80 | payload.size());
  pair.append(4, '\0');
  pair += payload;
  check(send_all(pair), label + " queue ack and close trigger");
  ssize_t n;
  do {
    n = ::recv(fd, buf, sizeof(buf), 0);
  } while (n > 0);
  check(n == 0, label + " socket drained");
  if (abrupt) check(listener->tls_stats().tls_failed == 1, label + " TLS write failed");
  const auto events = carriers.take_events();
  if (events.size() != 2 || events[0].kind != grc::live::Event::Text ||
      events[1].kind != grc::live::Event::Closed) {
    check(false, label + " expected queued acknowledgement then Closed");
    return;
  }
  check(carriers.host_closing(1) == !peer_first, label + " close origin survives socket removal");
  hub.on_event(to_live_event(events[0]), 11);
  if (mode && !peer_first) {
    check_closing_ack(hub, label, 1);
    check(bool(Rigid3dTestAccess::conn(hub).base), label + " retains in-flight picture");
  } else {
    const auto s = hub.summaries().front();
    check(s.credits == 1 && s.acks[2] == 1 && !s.acks_ignored, label + " still credits queued ack");
  }
  hub.on_event(to_live_event(events[1]), 11);
  check_closing_log(cfg.tap_dir, label, mode && !peer_first ? 1 : 0);
  carriers.take_events();
  check(!carriers.host_closing(1), label + " forget close after next drain");
}

void test_rigid3d() {
  const auto hello = rigid_vector("hello.txt");
  if (hello.empty()) return;
  test_rigid_world();
  test_rigid_negotiation(hello);
  test_rigid_receiver_name(hello);
  test_rigid_delivery(hello);
  test_rigid_sharing(hello);
  test_rigid_stale(hello);
  test_rigid_enqueue_close(hello);
  test_rigid_disabled();
  test_rigid_outstanding(hello);
  for (bool mode : {false, true}) {
    for (bool flag : {false, true}) {
      test_rigid_hub_close(hello, mode, flag);
      test_rigid_socket_close(hello, mode, flag, false);
      test_rigid_socket_close(hello, mode, flag, true);
    }
  }
}
}  // namespace
