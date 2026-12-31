#include "rs_once_hold.h"
#include "rs2_diff.h"
#include "rs2_codec.h"
#include "rs13_predict.h"
#include "rs_records.h"
#include "rs_once_wire_test.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <random>
#include <tuple>

using namespace grc::rs;
using namespace grc::rs2;

namespace {

void check(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
  }
}

template <class T>
const T &find(const std::vector<T> &rows, std::uint32_t id) {
  const auto it = std::find_if(rows.begin(), rows.end(), [id](const auto &r) { return r.id == id; });
  check(it != rows.end(), "missing vector entry");
  return *it;
}

template <class T>
const T &find(const SharedTable<T> &rows, std::uint32_t id) {
  const auto *row = rows.find(id);
  check(row != nullptr, "missing shared entry");
  return *row;
}

struct Ids {
  std::array<std::uint32_t, static_cast<std::size_t>(OnceTable::Count)> next;
  Ids() { next.fill(1000); }
  std::uint32_t operator()(OnceTable t) { return next[static_cast<std::size_t>(t)]++; }
};

Snapshot picture(unsigned depth) {
  Snapshot s;
  // An attached canvas and an unrelated item must never be replaced by a hold.
  CanvasState root;
  root.id = 1;
  root.role = CanvasRole::Root;
  root.attached = true;
  root.items = {1};
  s.canvases.set(root);
  ItemState unrelated;
  unrelated.id = 1;
  unrelated.parent = {ParentKind::Canvas, 1};
  s.items.set(unrelated);
  for (unsigned i = 0; i < depth; ++i) {
    const std::uint32_t id = i + 2;
    ViewportEntry v;
    v.id = id;
    v.active = true;
    v.active_seq = depth - i;
    v.has_parent = true;
    v.parent = i == 0 ? 0 : id - 1;
    v.size_w = v.size_h = 32;
    v.update = i == 0 ? ViewportUpdate::Once : ViewportUpdate::Always;
    v.once_seq = i == 0 ? 1 : 0;
    v.canvas_cull_mask = 1;
    v.canvases = {{id, 0, 0, kIdentityXform}};
    s.viewports.push_back(v);

    TextureEntry vt;
    vt.id = id;
    vt.kind = TextureKind::Viewport;
    vt.viewport = id;
    vt.width = vt.height = 32;
    s.textures.set(vt);

    CanvasState c;
    c.id = id;
    c.items = {id * 10, id * 10 + 2};
    s.canvases.set(c);
    ItemState item;
    item.id = id * 10;
    item.parent = {ParentKind::Canvas, id};
    item.children = {id * 10 + 1};
    item.visibility_layer = 1;
    item.has_material = true;
    item.material = 1;
    item.skeleton = 1;
    Command cmd;
    cmd.kind = CommandKind::AddTextureRect;
    cmd.has_tex = true;
    cmd.tex = i + 1 < depth ? id + 1 : 20;
    cmd.rect = {1, 2, 3, 4};
    item.commands.push_back(cmd);
    cmd.kind = CommandKind::AddMesh;
    cmd.tex = 21;
    cmd.mesh = 1;
    item.commands.push_back(cmd);
    cmd.kind = CommandKind::AddMultimesh;
    cmd.multimesh = 1;
    item.commands.push_back(cmd);
    s.items.set(item);
    ItemState child;
    child.id = id * 10 + 1;
    child.parent = {ParentKind::Item, item.id};
    child.visibility_layer = 1;
    s.items.set(child);
    ItemState hidden;
    hidden.id = id * 10 + 2;
    hidden.parent = {ParentKind::Canvas, id};
    hidden.visibility_layer = 2;
    s.items.set(hidden);

    PointLightEntry light;
    light.id = id;
    light.order = i;
    light.canvas = id;
    light.texture = 21;
    s.lights.push_back(light);
  }
  TextureEntry image;
  image.id = 21;
  image.width = image.height = 16;
  image.has_hash = true;
  image.hash = std::string(64, 'a');
  s.textures.set(image);
  image.id = 22;
  image.hash = std::string(64, 'b');
  s.textures.set(image);
  image.id = 23;
  image.hash = std::string(64, 'c');
  s.textures.set(image);
  TextureEntry proxy;
  proxy.id = 24;
  proxy.kind = TextureKind::Proxy;
  proxy.has_target = true;
  proxy.target = 21;
  s.textures.set(proxy);
  TextureEntry canvas_texture;
  canvas_texture.id = 20;
  canvas_texture.kind = TextureKind::Placeholder;
  canvas_texture.has_canvas = true;
  canvas_texture.canvas.has_diffuse = true;
  canvas_texture.canvas.diffuse = 24;
  canvas_texture.canvas.has_maps = true;
  canvas_texture.canvas.normal = 22;
  canvas_texture.canvas.specular = 23;
  s.textures.set(canvas_texture);

  MeshEntry mesh;
  mesh.id = 1;
  mesh.custom_aabb = {1, 2, 3, 4, 5, 6};
  s.meshes.set(mesh);
  SkeletonEntry skeleton;
  skeleton.id = 1;
  skeleton.floats = {1, 0, 0, 1, 2, 3};
  s.skeletons.push_back(skeleton);
  MultimeshEntry mm;
  mm.id = 1;
  mm.has_mesh = true;
  mm.mesh = 1;
  mm.instances = 1;
  mm.buffer = std::make_shared<const std::vector<float>>(8, 1.0f);
  s.multimeshes.push_back(mm);

  ShaderEntry shader;
  shader.id = 1;
  shader.has_hash = true;
  shader.hash = std::string(64, 'd');
  shader.default_textures.push_back({"sample", 0, 24});
  s.shaders.set(shader);
  MaterialEntry mat;
  mat.id = 1;
  mat.has_shader = true;
  mat.shader = 1;
  Param p;
  p.name = "map";
  p.type = VariantType::Rid;
  p.has_tex = true;
  p.tex = 20;
  mat.params.push_back(p);
  s.materials.set(mat);
  return s;
}

bool empty_patch(const Snapshot &a, const Snapshot &b) {
  const auto p = make_patch(a, b);
  return p.canvases.empty() && p.items.empty() && p.textures.empty() && p.meshes.empty() &&
         p.materials.empty() && p.shaders.empty() && p.skeletons.empty() &&
         p.multimeshes.empty() && p.lights.empty() && p.viewports.empty() &&
         p.removed_canvases.empty() && p.removed_items.empty() && p.removed_textures.empty() &&
         p.removed_meshes.empty() && p.removed_materials.empty() && p.removed_shaders.empty() &&
         p.removed_skeletons.empty() && p.removed_multimeshes.empty() &&
         p.removed_lights.empty() && p.removed_viewports.empty();
}

bool visible(const ItemState &item, const ViewportEntry &v) {
  return item.visible && (item.visibility_layer & v.canvas_cull_mask);
}

// Compare the held graph from its references, independently of the allocation order and
// of the production traversal. Repeated references must pick the same version of a resource.
std::vector<std::uint32_t> receiver_order(const Snapshot &s);

class Compare {
 public:
  Compare(const Snapshot &expected, const Snapshot &actual) : old_(expected), now_(actual) {}

  void viewport(std::uint32_t old_id, std::uint32_t new_id, bool holder = false) {
    if (!bind(OnceTable::Viewport, old_id, new_id)) return;
    const auto &a = find(old_.viewports, old_id);
    const auto &b = find(now_.viewports, new_id);
    if (!holder) check(b.update == ViewportUpdate::Once && b.once_seq == 1, "inner viewport is once");
    check(a.canvas_cull_mask == b.canvas_cull_mask && a.global_xform == b.global_xform &&
          a.default_texture_filter == b.default_texture_filter &&
          a.default_texture_repeat == b.default_texture_repeat &&
          a.size_w == b.size_w && a.size_h == b.size_h, "viewport drawing fields frozen");
    check(a.canvases.size() == b.canvases.size(), "canvas row count");
    for (std::size_t j = 0; j < a.canvases.size(); ++j) {
      const auto &ar = a.canvases[j];
      const auto &br = b.canvases[j];
      check(ar.layer == br.layer && ar.sublayer == br.sublayer && ar.xform == br.xform, "canvas row values");
      const auto &ac = find(old_.canvases, ar.canvas);
      const auto &bc = find(now_.canvases, br.canvas);
      check(br.canvas >= 1000 && !bc.attached && bc.role == CanvasRole::None, "copied canvas is private");
      check(ac.modulate == bc.modulate && ac.xform == bc.xform, "canvas values frozen");
      std::vector<std::uint32_t> roots;
      for (auto id : ac.items) if (visible(find(old_.items, id), a)) roots.push_back(id);
      std::vector<std::uint32_t> actual;
      for (auto id : bc.items) if (visible(find(now_.items, id), b)) actual.push_back(id);
      check(roots.size() == actual.size(), "visible root count");
      for (std::size_t i = 0; i < roots.size(); ++i) item(roots[i], actual[i], a, b);
      std::vector<PointLightEntry> lights;
      for (const auto &light : now_.lights) if (light.canvas == br.canvas) lights.push_back(light);
      unsigned index = 0;
      std::vector<std::pair<std::uint32_t, std::uint32_t>> orders;
      for (const auto &light : old_.lights) {
        if (light.canvas != ar.canvas) continue;
        check(index < lights.size(), "missing light");
        auto copy = lights[index++];
        orders.emplace_back(light.order, copy.order);
        texture(light.texture, copy.texture);
        copy.id = light.id;
        copy.canvas = light.canvas;
        copy.texture = light.texture;
        copy.order = light.order;
        check(light_entries_equal(light, copy), "light values frozen");
      }
      check(index == lights.size(), "extra lights");
      std::sort(orders.begin(), orders.end());
      for (std::size_t i = 1; i < orders.size(); ++i)
        check(orders[i - 1].second < orders[i].second, "relative copied light order");
    }
  }

  void check_order() const {
    const auto &aliases = ids_[static_cast<std::size_t>(OnceTable::Viewport)];
    std::vector<std::uint32_t> expected, actual;
    for (auto id : receiver_order(old_)) {
      if (auto it = aliases.find(id); it != aliases.end()) expected.push_back(it->second);
    }
    for (auto id : receiver_order(now_)) {
      if (std::any_of(aliases.begin(), aliases.end(), [=](const auto &entry) { return entry.second == id; }))
        actual.push_back(id);
    }
    check(expected == actual, "model copied viewport order");
  }

 private:
  bool bind(OnceTable table, std::uint32_t old_id, std::uint32_t new_id) {
    auto &map = ids_[static_cast<std::size_t>(table)];
    auto [it, first] = map.emplace(old_id, new_id);
    check(it->second == new_id, "inconsistent alias");
    if (first) {
      for (const auto &[other, alias] : map) {
        check(other == old_id || alias != new_id, "two originals share alias");
      }
    }
    return first;
  }

  void texture(std::uint32_t a_id, std::uint32_t b_id) {
    if (!bind(OnceTable::Texture, a_id, b_id)) return;
    const auto &a = find(old_.textures, a_id);
    auto b = find(now_.textures, b_id);
    if (a.kind == TextureKind::Viewport) {
      viewport(a.viewport, b.viewport);
      b.viewport = a.viewport;
    }
    if (a.has_target) {
      texture(a.target, b.target);
      b.target = a.target;
    }
    if (a.has_canvas) {
      if (a.canvas.has_diffuse) texture(a.canvas.diffuse, b.canvas.diffuse);
      if (a.canvas.has_maps) {
        if (a.canvas.normal) texture(a.canvas.normal, b.canvas.normal);
        if (a.canvas.specular) texture(a.canvas.specular, b.canvas.specular);
      }
      b.canvas.diffuse = a.canvas.diffuse;
      b.canvas.normal = a.canvas.normal;
      b.canvas.specular = a.canvas.specular;
    }
    b.id = a.id;
    b.version = a.version;
    check(!texture_entry_difference(a, b), "texture values frozen");
  }

  void mesh(std::uint32_t a_id, std::uint32_t b_id) {
    if (!bind(OnceTable::Mesh, a_id, b_id)) return;
    const auto &a = find(old_.meshes, a_id);
    auto b = find(now_.meshes, b_id);
    b.id = a_id;
    check(!mesh_entry_difference(a, b), "mesh values frozen");
  }

  void multimesh(std::uint32_t a_id, std::uint32_t b_id) {
    if (!bind(OnceTable::Multimesh, a_id, b_id)) return;
    const auto &a = find(old_.multimeshes, a_id);
    auto b = find(now_.multimeshes, b_id);
    if (a.has_mesh) mesh(a.mesh, b.mesh);
    b.id = a_id;
    b.mesh = a.mesh;
    b.version = a.version;
    check(multimesh_entries_equal(a, b), "multimesh values frozen");
  }

  void material(std::uint32_t a_id, std::uint32_t b_id) {
    if (!bind(OnceTable::Material, a_id, b_id)) return;
    const auto &a = find(old_.materials, a_id);
    auto b = find(now_.materials, b_id);
    if (a.has_shader) {
      const auto &as = find(old_.shaders, a.shader);
      auto bs = find(now_.shaders, b.shader);
      check(as.default_textures.size() == bs.default_textures.size(), "shader default texture count");
      for (std::size_t i = 0; i < as.default_textures.size(); ++i) {
        texture(as.default_textures[i].tex, bs.default_textures[i].tex);
        bs.default_textures[i].tex = as.default_textures[i].tex;
      }
      bs.id = as.id;
      bs.version = as.version;
      check(!shader_entry_difference(as, bs), "shader values frozen");
      b.shader = a.shader;
    }
    check(a.params.size() == b.params.size(), "material param count");
    for (std::size_t i = 0; i < a.params.size(); ++i) {
      if (!a.params[i].has_tex) continue;
      texture(a.params[i].tex, b.params[i].tex);
      auto p = b.params[i];
      p.tex = a.params[i].tex;
      b.params.replace(i, p);
    }
    b.id = a_id;
    b.version = a.version;
    check(!material_entry_difference(a, b), "material values frozen");
  }

  void item(std::uint32_t a_id, std::uint32_t b_id, const ViewportEntry &av, const ViewportEntry &bv) {
    check(bind(OnceTable::Item, a_id, b_id), "each tree item has one parent");
    check(b_id >= 1000, "item copied");
    const auto &a = find(old_.items, a_id);
    auto b = find(now_.items, b_id);
    if (a.has_material) material(a.material, b.material);
    if (a.skeleton) {
      const auto &as = find(old_.skeletons, a.skeleton);
      auto bs = find(now_.skeletons, b.skeleton);
      bs.id = as.id;
      check(skeleton_entries_equal(as, bs), "skeleton values frozen");
    }
    check(a.commands.size() == b.commands.size(), "command count");
    for (std::size_t i = 0; i < a.commands.size(); ++i) {
      const auto &ac = a.commands[i];
      auto bc = b.commands[i];
      if (ac.has_tex) texture(ac.tex, bc.tex);
      if (ac.kind == CommandKind::AddMesh) mesh(ac.mesh, bc.mesh);
      if (ac.kind == CommandKind::AddMultimesh) multimesh(ac.multimesh, bc.multimesh);
      bc.tex = ac.tex;
      bc.mesh = ac.mesh;
      bc.multimesh = ac.multimesh;
      b.commands.replace(i, bc);
    }
    std::vector<std::uint32_t> children, actual;
    for (auto id : a.children) if (visible(find(old_.items, id), av)) children.push_back(id);
    for (auto id : b.children) if (visible(find(now_.items, id), bv)) actual.push_back(id);
    check(children.size() == actual.size(), "visible child count");
    for (std::size_t i = 0; i < children.size(); ++i) {
      check(find(now_.items, actual[i]).parent.id == b_id, "copied child's parent");
      item(children[i], actual[i], av, bv);
    }
    b.children = a.children;
    b.id = a.id;
    b.parent = a.parent;
    b.material = a.material;
    b.skeleton = a.skeleton;
    b.content_version = a.content_version;
    check(!item_state_difference(a, b), "item values frozen");
  }

  const Snapshot &old_;
  const Snapshot &now_;
  std::array<std::map<std::uint32_t, std::uint32_t>, static_cast<std::size_t>(OnceTable::Count)> ids_;
};

void mutate(Snapshot &s, unsigned op) {
  switch (op % 17) {
    case 0: s.items.mut(s.items.index_of(20)).xform[4] += 3; break;
    case 1: s.items.mut(s.items.index_of(20)).visible = false; break;
    case 2: s.items.mut(s.items.index_of(20)).visibility_layer = 2; break;
    case 3: s.viewports.front().canvas_cull_mask = 0; break;
    case 4: s.canvases.mut(s.canvases.index_of(2)).modulate[0] = 0.3f; break;
    case 5: {
      auto &t = s.textures.mut(s.textures.index_of(21));
      t.hash[0] = 'e';
      ++t.version;
      break;
    }
    case 6: {
      auto &m = s.materials.mut(0);
      auto param = m.params[0];
      param.tex = 23;
      m.params.replace(0, param);
      ++m.version;
      break;
    }
    case 7: s.shaders.mut(0).default_textures[0].tex = 23; ++s.shaders.mut(0).version; break;
    case 8: s.meshes.mut(0).custom_aabb[0] += 7; ++s.meshes.mut(0).version; break;
    case 9: s.skeletons[0].floats[4] += 5; break;
    case 10: s.multimeshes[0].visible = 0; ++s.multimeshes[0].version; break;
    case 11: s.lights[0].floats[10] += 1; break;
    case 12:
      s.items.mut(s.items.index_of(20)).children.clear();
      s.items.erase(21);
      std::erase(s.canvases.mut(s.canvases.index_of(2)).items, 21u);
      break;
    case 13:
      s.items.mut(s.items.index_of(20)).commands.clear();
      ++s.items.mut(s.items.index_of(20)).content_version;
      break;
    case 14:
      s.items.mut(s.items.index_of(22)).visibility_layer = 1;
      break;
    case 15:
      if (s.items.find(21)) {
        auto &c = s.canvases.mut(s.canvases.index_of(2));
        if (std::find(c.items.begin(), c.items.end(), 21) == c.items.end()) {
          c.items.push_back(21);
          s.items.mut(s.items.index_of(20)).children.clear();
          s.items.mut(s.items.index_of(21)).parent = {ParentKind::Canvas, 2};
        }
      }
      break;
    case 16:
      s.viewports.front().global_xform[4] += 2;
      break;
  }
}

void publication_invariants(const Snapshot &s) {
  std::set<std::uint32_t> orders;
  for (const auto &light : s.lights) check(orders.insert(light.order).second, "unique light orders");
  const UnsupportedRef *previous = nullptr;
  for (const auto &ref : s.unsupported) {
    if (!ref.has_item) continue;
    if (previous) {
      const auto key = [](const UnsupportedRef &r) {
        return std::tuple(r.item, r.op, std::string(to_wire(r.reason)));
      };
      check(key(*previous) < key(ref), "strict diagnostic order");
    }
    previous = &ref;
  }
}

void lights_and_diagnostics(bool lights) {
  auto drawing = picture(2);
  drawing.viewports[1].update = ViewportUpdate::Once;
  drawing.viewports[1].once_seq = 1;
  if (lights) {
    PointLightEntry extra = drawing.lights.front();
    extra.id = 900;
    drawing.lights[0].order = 2;
    drawing.lights.push_back(extra);
  } else {
    drawing.lights.clear();
    auto &canvas = drawing.canvases.mut(drawing.canvases.index_of(2));
    canvas.items.clear();
    for (std::uint32_t id = 20; id < 24; ++id) {
      ItemState item;
      item.id = id;
      item.parent = {ParentKind::Canvas, 2};
      item.draw_index = id < 22 ? 1 : 0;
      item.visibility_layer = 1;
      Command cmd;
      cmd.kind = CommandKind::AddTextureRect;
      cmd.has_tex = true;
      cmd.tex = 21;
      item.commands.push_back(cmd);
      drawing.items.set(item);
      canvas.items.push_back(id);
    }
  }
  OnceHold hold;
  Ids ids;
  auto out = drawing;
  hold.project(out, std::ref(ids));
  mutate(drawing, 0);
  drawing.items.mut(drawing.items.index_of(30)).xform[4] += 3;
  out = drawing;
  hold.project(out, std::ref(ids));
  publication_invariants(out);
  if (lights) {
    PointLightEntry extra = drawing.lights.back();
    extra.id = 901;
    extra.order = 3;
    drawing.lights.push_back(extra);
  } else {
    UnsupportedRef ref;
    ref.has_item = true;
    ref.item = 2000;
    ItemState later;
    later.id = ref.item;
    later.parent = {ParentKind::Canvas, 1};
    drawing.items.set(later);
    drawing.canvases.mut(drawing.canvases.index_of(1)).items.push_back(later.id);
    ref.op = "later";
    drawing.unsupported.push_back(ref);
  }
  out = drawing;
  hold.project(out, std::ref(ids));
  publication_invariants(out);
  auto rest = drawing;
  hold.project(rest, std::ref(ids));
  check(empty_patch(out, rest), "multi-holder copy at rest");
}

std::vector<std::uint32_t> receiver_order(const Snapshot &s) {
  std::vector<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> active;
  constexpr std::uint32_t no_parent = UINT32_MAX;
  active.emplace_back(0, 0, no_parent);
  for (const auto &v : s.viewports) if (v.active)
    active.emplace_back(v.active_seq, v.id, v.has_parent ? v.parent : no_parent);
  std::sort(active.rbegin(), active.rend());
  std::vector<std::uint32_t> result;
  for (const auto &[seq, id, parent] : active) if (parent == no_parent) result.push_back(id);
  for (std::size_t i = 0; i < result.size(); ++i) {
    for (const auto &[seq, id, parent] : active)
      if (parent == result[i]) result.push_back(id);
  }
  std::reverse(result.begin(), result.end());
  return result;
}

void viewport_order() {
  for (unsigned variant = 0; variant < 4; ++variant) {
    auto drawing = picture(3);
    auto intermediate = drawing.viewports.back();
    intermediate.id = 5;
    intermediate.parent = variant == 1 ? 0 : 3;
    intermediate.active = variant != 2;
    intermediate.canvases.clear();
    drawing.viewports[2].parent = 5;
    drawing.viewports.push_back(intermediate);
    auto out = drawing;
    OnceHold hold;
    Ids ids;
    hold.project(out, std::ref(ids));
    auto live = drawing;
    mutate(live, 0);
    if (variant == 3) {
      live.viewports[0].has_parent = false;
      live.viewports[0].active_seq = 30;
    }
    out = live;
    hold.project(out, std::ref(ids));
    auto expected = receiver_order(drawing);
    std::erase_if(expected, [](auto id) { return id == 0 || id == 5; });
    auto actual = receiver_order(out);
    std::erase_if(actual, [](auto id) { return id != 2 && id < 1000; });
    for (auto &id : actual) if (id >= 1000) id -= 997;
    check(expected == actual, "copied viewports preserve drawing order");
  }
}

void budget_clock_projection() {
  Captured drawing;
  drawing.state = picture(1);
  drawing.state.shaders.mut(0).uses.push_back(ShaderUse::Time);
  drawing.state.shader_time = 1.0;
  OnceHold hold;
  Ids ids;
  const auto publish = [&](Captured &c) {
    hold.prepare(c.state.viewports);
    hold.project(c, std::ref(ids), [](Captured &) {});
  };
  publish(drawing);
  Captured live = drawing;
  live.state.items = {};
  live.state.canvases.mut(live.state.canvases.index_of(2)).items.clear();
  live.state.materials = {};
  live.state.shaders = {};
  live.state.shader_time.reset();
  live.once_shader_time = 2.0;
  publish(live);
  check(live.state.shader_time == 2.0, "projected held-only shader receives the clock");
  check(live.once_unprojected && !live.once_unprojected->state.shader_time,
        "budget restore has no clock without a live TIME shader");
  check(live.once_unprojected->state.shaders.empty(), "budget restore has no held shader");
}

void skipped_drawing() {
  OnceHold hold;
  Ids ids;
  auto drawing = picture(1);
  check(hold.prepare(drawing.viewports), "drawing is due on first callback");
  // The snapshot failed; the callback could publish nothing.
  mutate(drawing, 0);
  check(!hold.prepare(drawing.viewports), "a failed drawing callback cannot be recorded later");
  Captured later;
  later.state = drawing;
  hold.project(later, std::ref(ids), [](Captured &) {});
  check(hold.retained().empty(), "failed callback has no baseline");
}

// The stream of a game can carry a failure from its first frame to its last.
void unrelated_failure() {
  auto s = picture(2);
  s.failures.push_back({FailureReason::PreExistingObject, "rid=1 op=canvas_item_set_material frame=1"});
  OnceHold hold;
  Ids ids;
  Snapshot out = s;
  hold.project(out, std::ref(ids));
  auto live = s;
  mutate(live, 3);
  out = live;
  hold.project(out, std::ref(ids));
  check(hold.counters().engaged != 0, "a failure elsewhere does not stop the hold");
  Compare(s, out).viewport(2, 2, true);
}

void astc_settlement() {
  for (bool reduced : {false, true}) {
    for (unsigned disposition = 0; disposition < 3; ++disposition) {
      Captured drawing;
      drawing.state = picture(1);
      auto &image = drawing.state.textures.mut(drawing.state.textures.index_of(21));
      image.pending_astc = !reduced;
      image.pending_astc4096 = reduced;
      OnceHold hold;
      Ids ids;
      const auto publish = [&](Captured &c) {
        hold.prepare(c.state.viewports);
        hold.project(c, std::ref(ids), [](Captured &) {});
      };
      publish(drawing);
      auto live = drawing;
      auto &updated = live.state.textures.mut(live.state.textures.index_of(21));
      updated.pending_astc = updated.pending_astc4096 = false;
      TextureVariant variant;
      variant.encoding = reduced ? VariantEncoding::Astc4096 : VariantEncoding::Astc;
      variant.hash = std::string(64, 'f');
      if (disposition == 0) {
        updated.variants.push_back(variant);
        live.payloads.set(variant.hash, std::make_shared<PayloadBytes>(std::vector<std::uint8_t>(4)));
      } else if (disposition == 1) {
        live.state.textures.erase(21);
      } else {
        updated.hash[0] = 'e';
        ++updated.version;
      }
      auto out = live;
      publish(out);
      if (disposition == 0) {
        check(!hold.engaged(), "ASTC settlement alone does not engage");
        live.state.textures.erase(21);
        out = live;
        publish(out);
        check(out.payloads.count(variant.hash), "settled ASTC body retained after free");
      }
      check(hold.engaged(), "changed or freed image engages");
      for (const auto &t : out.state.textures) {
        check(!t.pending_astc && !t.pending_astc4096, "retained image cannot wait for absent producer");
      }
    }
  }
}

// A wire-valid subset of the model (the larger model deliberately exercises
// resource rows without constructing encoded resource bodies).
Snapshot wire_picture(unsigned depth) {
  auto drawing = picture(depth);
  drawing.root_view = RootView{};
  drawing.meshes = {};
  drawing.materials = {};
  drawing.shaders = {};
  drawing.multimeshes.clear();
  drawing.skeletons.clear();
  for (std::size_t i = 0; i < drawing.textures.size(); ++i) {
    auto &t = drawing.textures.mut(i);
    if (t.kind == TextureKind::Viewport) t.width = t.height = 0;
  }
  for (std::uint32_t id = 20; id <= 24; ++id) drawing.textures.erase(id);
  TextureEntry placeholder;
  placeholder.id = 20;
  placeholder.kind = TextureKind::Placeholder;
  drawing.textures.set(placeholder);
  for (std::size_t i = 0; i < drawing.items.size(); ++i) {
    auto &item = drawing.items.mut(i);
    item.has_material = false;
    item.material = item.skeleton = 0;
    if (!item.commands.empty()) {
      auto command = item.commands[0];
      item.commands.clear();
      item.commands.push_back(command);
    }
  }
  for (auto &light : drawing.lights) light.texture = 20;
  return drawing;
}


void wire_model(const std::string &path) {
  auto drawing = wire_picture(3);
  OnceHold hold;
  Ids ids;
  auto out = drawing;
  hold.project(out, std::ref(ids));
  std::vector<Snapshot> snapshots{out};
  std::mt19937 rng(20391);
  const std::array<unsigned, 6> changes{0, 1, 2, 3, 4, 16};
  auto live = drawing;
  for (unsigned i = 0; i < 12; ++i) {
    mutate(live, changes[rng() % changes.size()]);
    out = live;
    hold.project(out, std::ref(ids));
    publication_invariants(out);
    Compare(drawing, out).viewport(2, 2, true);
    snapshots.push_back(out);
  }
  once_test::write_once_wire(path, snapshots);
}

Snapshot order_picture(unsigned variant) {
  auto s = wire_picture(2);
  s.viewports[0].active_seq = 3;
  s.viewports[1].active_seq = 2;
  s.viewports[1].parent = 0;
  auto extra = s.viewports[1];
  extra.id = 4;
  extra.active_seq = 4;
  extra.canvases.clear();
  s.viewports.push_back(extra);
  auto texture = find(s.textures, 3);
  texture.id = texture.viewport = 4;
  s.textures.set(texture);
  if (variant == 2) s.viewports[1].parent = 4;
  return s;
}

void order_only(unsigned variant, const std::string &path = {}) {
  const auto drawing = order_picture(variant);
  auto out = drawing;
  OnceHold hold;
  Ids ids;
  hold.project(out, std::ref(ids));
  std::vector<Snapshot> snapshots{out};
  auto live = drawing;
  switch (variant) {
    case 0: live.viewports[0].parent = 4; break;
    case 1: live.viewports[0].active_seq = 1; break;
    case 2: live.viewports[2].has_parent = false; break;
    case 3: live.viewports[0].active_seq = 8; break;
    case 4: live.viewports[0].active = false; break;
  }
  for (int frame = 0; frame < 3; ++frame) {
    out = live;
    hold.project(out, std::ref(ids));
    check(hold.engaged() == (variant < 3), "order-only change engages exactly when drawing order changes");
    if (variant < 3) {
      Compare comparison(drawing, out);
      comparison.viewport(2, 2, true);
      comparison.check_order();
    } else {
      check(empty_patch(live, out), "unchanged order or inactive holder publishes live state");
      if (variant == 3) {
        auto expected = receiver_order(drawing), actual = receiver_order(out);
        std::erase_if(expected, [](auto id) { return id != 2 && id != 3; });
        std::erase_if(actual, [](auto id) { return id != 2 && id != 3; });
        check(expected == actual, "unengaged order unchanged");
      }
    }
    if (frame) check(empty_patch(snapshots.back(), out), "order-only copy at rest");
    snapshots.push_back(out);
  }
  if (!path.empty()) once_test::write_once_wire(path, snapshots);
}

void pending_release(bool freed, bool two, const std::string &path = {}) {
  Captured drawing;
  drawing.state = wire_picture(two ? 2 : 1);
  auto image = drawing.state.textures[ drawing.state.textures.index_of(20) ];
  image.kind = TextureKind::Image;
  image.has_hash = image.has_format = true;
  image.format = "RGBA8";
  image.width = image.height = 8;
  image.payload_bytes = 256;
  drawing.state.textures.set(image);
  if (two) {
    drawing.state.viewports[1].update = ViewportUpdate::Once;
    drawing.state.viewports[1].once_seq = 1;
    auto &item = drawing.state.items.mut(drawing.state.items.index_of(20));
    auto cmd = item.commands[0];
    cmd.tex = 20;
    item.commands.replace(0, cmd);
  }
  drawing.pending.push_back({drawing.state.textures.index_of(20), nullptr, {}});
  OnceHold hold;
  Ids ids;
  bool ready = false;
  const auto publish = [&](Captured &c) {
    hold.prepare(c.state.viewports);
    hold.project(c, std::ref(ids), [&](Captured &held) {
      if (!ready) return;
      for (const auto &p : held.pending) held.state.textures.mut(p.index).hash = std::string(64, 'a');
      held.pending.clear();
    });
  };
  auto out = drawing;
  publish(out);
  auto live = drawing;
  mutate(live.state, 0);
  if (two) live.state.items.mut(live.state.items.index_of(30)).xform[4] += 2;
  if (freed) {
    live.state.textures.erase(20);
    live.pending.clear();
    for (std::size_t i = 0; i < live.state.items.size(); ++i) live.state.items.mut(i).commands.clear();
    live.state.lights.clear();
  }
  out = live;
  publish(out);
  check(hold.engaged(), "pending hold engages before worker finishes");
  ready = true;
  if (!freed) {
    live.state.textures.mut(live.state.textures.index_of(20)).hash = std::string(64, 'a');
    live.pending.clear();
  }
  std::vector<Snapshot> snapshots;
  for (int frame = 0; frame < 2; ++frame) {
    out = live;
    publish(out);
    check(out.pending.empty(), "pending copy resolves");
    const auto &t = find(out.state.textures, 20);
    check(t.version == 1 && t.hash == std::string(64, 'a'), "first published hold-mode texture keeps its version");
    snapshots.push_back(out.state);
  }
  for (auto &vp : live.state.viewports) ++vp.once_seq;
  out = live;
  publish(out);
  check(!hold.engaged(), "redraw releases settled hold");
  if (!freed) check(find(out.state.textures, 20).version == 1, "release keeps shared texture version");
  snapshots.push_back(out.state);
  if (!path.empty()) once_test::write_once_wire(path, snapshots);
}

void forgotten_emitter(bool another, const std::string &path = {}) {
  auto drawing = wire_picture(1);
  auto texture = find(drawing.textures, 20);
  texture.kind = TextureKind::Image;
  texture.status = TextureStatus::Unsupported;
  texture.has_reason = true;
  drawing.textures.set(texture);
  ParticlesEntry emitter;
  emitter.id = 1;
  emitter.status = ParticlesStatus::Freed;
  drawing.particles.push_back(emitter);
  auto &item = drawing.items.mut(drawing.items.index_of(20));
  Command cmd;
  cmd.kind = CommandKind::AddParticles;
  cmd.particles = 1;
  cmd.has_tex = true;
  cmd.tex = 20;
  item.commands.clear();
  item.commands.push_back(cmd);
  if (another) {
    emitter.id = 2;
    drawing.particles.push_back(emitter);
    cmd.particles = 2;
    item.commands.push_back(cmd);
  }
  drawing.unsupported.push_back({"canvas_item_add_particles", true, 20, UnsupportedReason::UnsupportedTexture});
  drawing.lights.clear();
  OnceHold hold;
  Ids ids;
  auto out = drawing;
  hold.project(out, std::ref(ids));
  std::vector<Snapshot> snapshots{out};
  auto live = drawing;
  live.particles.erase(live.particles.begin());
  live.items.mut(live.items.index_of(20)).commands.clear();
  ++live.items.mut(live.items.index_of(20)).content_version;
  live.unsupported.clear();
  out = live;
  hold.project(out, std::ref(ids));
  check(hold.engaged(), "forgotten particle drawing engages");
  check(out.unsupported.size() == (another ? 1u : 0u), "forgotten particle texture diagnostic removed only if no remaining command needs it");
  snapshots.push_back(out);
  if (!path.empty()) once_test::write_once_wire(path, snapshots);
}

// Build the name index independently from the entire snapshot, as the
// mirror does on its first publication.
void full_index(Captured &c) {
  c.names = {};
  c.names_valid = true;
  c.names_inline_max = 32;
  c.inline_count = c.inline_count_without_astc = c.inline_count_variants = 0;
  c.keyed_bytes = 0;
  c.dynamic_only = {};
  const auto add = [&](const std::string &hash, std::uint64_t bytes, NameKind kind) {
    const auto *old = c.names.find_entry(hash);
    NameCount count = old ? old->second : NameCount{};
    count.payload_bytes = bytes;
    if (kind == NameKind::Variant) ++count.variant;
    else ++count.main;
    if (kind == NameKind::AstcProof) ++count.astc_proof;
    c.names.set(hash, count);
    if (!c.payloads.count(hash))
      c.payloads.set(hash, std::make_shared<PayloadBytes>(std::vector<std::uint8_t>(bytes)));
  };
  for (const auto &t : c.state.textures) texture_entry_names(t, add);
  for (const auto &m : c.state.meshes) mesh_entry_names(m, add);
  for (const auto &sh : c.state.shaders) shader_entry_names(sh, add);
  for (const auto &m : c.state.meshes) {
    for (const auto &surface : m.surfaces) {
      if (surface.hash_is_key) c.keyed_bytes += surface.payload_bytes;
      else if (m.dynamic && !c.names.count(surface.hash)) {
        c.dynamic_only.set(surface.hash, true);
        if (!c.payloads.count(surface.hash))
          c.payloads.set(surface.hash, std::make_shared<PayloadBytes>(std::vector<std::uint8_t>(surface.payload_bytes)));
      }
    }
  }
  c.keyed_surfaces = c.keyed_bytes != 0;
  for (const auto &name : c.names) {
    const auto &count = name.second;
    if (count.payload_bytes > c.names_inline_max) continue;
    c.inline_count += count.main != 0;
    c.inline_count_without_astc += count.main > count.astc_proof;
    c.inline_count_variants += count.main != 0 || count.variant != 0;
  }
  c.serving_source = c.payloads;
  c.serving_map = c.payloads;
  for (const auto &name : c.dynamic_only) c.serving_map.erase(name.first);
}

void check_index(const Captured &actual, const Captured &base) {
  check(actual.names_valid, "copy projection keeps the mirror name index valid");
  auto expected = actual;
  full_index(expected);
  check(actual.names.size() == expected.names.size(), "projected name count");
  for (const auto &name : expected.names) {
    const auto *at = actual.names.find_entry(name.first);
    const auto &e = name.second;
    check(at && at->second.main == e.main && at->second.variant == e.variant &&
          at->second.astc_proof == e.astc_proof && at->second.payload_bytes == e.payload_bytes,
          "projected name multiplicities equal the full walk");
  }
  check(actual.inline_count == expected.inline_count &&
        actual.inline_count_without_astc == expected.inline_count_without_astc &&
        actual.inline_count_variants == expected.inline_count_variants,
        "projected inline counts equal the full walk");
  check(actual.keyed_bytes == expected.keyed_bytes && actual.keyed_surfaces == expected.keyed_surfaces,
        "projected keyed bytes equal the full walk");
  const auto serving = actual.serving_payloads();
  const auto want = expected.serving_payloads();
  check(serving.size() == want.size(), "projected serving count equals full walk");
  for (const auto &name : want) check(serving.count(name.first), "projected serving name");
  for (bool variants : {false, true}) {
    InlinePolicy policy{actual.names_inline_max, variants};
    const auto indexed = plan_v11_records(&base, actual, policy);
    const auto walk = records_before(&base.state, actual.state, policy);
    check(indexed.indexed && indexed.records.size() == walk.size() &&
          indexed.inline_count == inline_names(actual.state, policy).size(), "indexed record plan equals full walk");
    for (std::size_t i = 0; i < walk.size(); ++i) {
      check(indexed.records[i].hash == walk[i].hash &&
            indexed.records[i].payload_bytes == walk[i].payload_bytes, "indexed record name and order");
    }
  }
}

MeshEntry dynamic_mesh(std::uint32_t id, const std::string &hash, bool keyed) {
  MeshEntry mesh;
  mesh.id = id;
  mesh.dynamic = true;
  mesh.content_serial = 1;
  MeshSurface surface;
  surface.hash = hash;
  surface.hash_is_key = keyed;
  surface.payload_bytes = 8;
  surface.body = std::make_shared<const std::vector<std::uint8_t>>(8);
  mesh.surfaces.push_back(std::move(surface));
  return mesh;
}

void name_index_projection() {
  Captured drawing;
  drawing.state = picture(1);
  auto &image = drawing.state.textures.mut(drawing.state.textures.index_of(21));
  image.payload_bytes = 8;
  TextureVariant variant;
  variant.encoding = VariantEncoding::Astc;
  variant.hash = std::string(64, 'f');
  variant.payload_bytes = 8;
  variant.opacity_hash = std::string(64, '7');
  variant.opacity_payload_bytes = 8;
  image.variants.push_back(variant);
  auto &shader = drawing.state.shaders.mut(0);
  shader.has_source = true;
  shader.source = ShaderSource::Payload;
  shader.payload_bytes = 8;
  drawing.state.meshes.set(dynamic_mesh(1, "held-key", true));
  full_index(drawing);
  OnceHold hold;
  Ids ids;
  const auto publish = [&](Captured &c) {
    hold.prepare(c.state.viewports);
    hold.project(c, std::ref(ids), [](Captured &) {});
  };
  publish(drawing);
  auto live = drawing;
  const auto old_hash = image.hash;
  auto &replacement = live.state.textures.mut(live.state.textures.index_of(21));
  replacement.hash = std::string(64, '8');
  replacement.variants.clear();
  ++replacement.version;
  live.state.meshes.erase(1);
  live.state.meshes.set(dynamic_mesh(2, old_hash, false));
  live.state.meshes.set(dynamic_mesh(3, std::string(64, '9'), false));
  live.state.meshes.set(dynamic_mesh(4, "live-key", true));
  full_index(live);
  auto projected = live;
  publish(projected);
  check(hold.engaged(), "index test engages a copy");
  check(live.dynamic_only.count(old_hash) && !projected.dynamic_only.count(old_hash),
        "named held texture promotes dynamic backing");
  check_index(projected, live);
  auto rest = live;
  publish(rest);
  check_index(rest, projected);
  check(empty_patch(projected.state, rest.state), "indexed resting state has empty patch");
  for (const auto &t : projected.state.textures) {
    check(*projected.state.textures.find_ptr(t.id) == *rest.state.textures.find_ptr(t.id),
          "resting copy reuses texture entry pointers");
  }
}

Captured benchmark_scene(unsigned n, bool once) {
  Captured c;
  c.state = picture(1);
  c.state.shaders = {};
  c.state.materials = {};
  c.state.meshes = {};
  c.state.multimeshes.clear();
  c.state.skeletons.clear();
  c.state.lights.clear();
  c.state.textures.erase(20);
  c.state.textures.erase(22);
  c.state.textures.erase(23);
  c.state.textures.erase(24);
  auto &item = c.state.items.mut(c.state.items.index_of(20));
  item.children.clear();
  item.has_material = false;
  item.material = item.skeleton = 0;
  auto command = item.commands[0];
  command.tex = 21;
  item.commands.clear();
  item.commands.push_back(command);
  c.state.items.erase(21);
  c.state.items.erase(22);
  c.state.canvases.mut(c.state.canvases.index_of(2)).items = {20};
  if (!once) {
    c.state.viewports.front().update = ViewportUpdate::Always;
    c.state.viewports.front().once_seq = 0;
  }
  auto &root = c.state.canvases.mut(c.state.canvases.index_of(1));
  for (unsigned i = 0; i < n; ++i) {
    const auto id = 10000 + i;
    const auto suffix = std::to_string(id);
    TextureEntry texture;
    texture.id = id;
    texture.has_hash = true;
    texture.hash = std::string(64 - suffix.size(), '0') + suffix;
    texture.payload_bytes = 8;
    c.state.textures.set(texture);
    MeshEntry mesh;
    mesh.id = id;
    MeshSurface surface;
    surface.hash = std::string(64 - suffix.size(), '1') + suffix;
    surface.payload_bytes = 8;
    mesh.surfaces.push_back(std::move(surface));
    c.state.meshes.set(mesh);
    ItemState outside;
    outside.id = id;
    outside.parent = {ParentKind::Canvas, 1};
    root.items.push_back(id);
    c.state.items.set(outside);
  }
  c.state.meshes.set(dynamic_mesh(9999, std::string(64, '2'), false));
  full_index(c);
  return c;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
std::uint64_t measure_step(OnceHold &hold, Ids &ids, Captured &live, Captured &previous) {
  live.state.items.mut(0).xform[4] += 1;
  auto out = live;
  hold.prepare(out.state.viewports);
  hold.project(out, std::ref(ids), [](Captured &) {});
  const auto plan = plan_v11_records(&previous, out, {32, false});
  const auto serving = out.serving_payloads();
  const auto patch = make_patch(previous.state, out.state);
  previous = std::move(out);
  return plan.inline_count + serving.size() + patch.items.size();
}

void index_benchmark(unsigned n, unsigned repeats, const std::string &mode) {
  const bool once = mode != "live";
  const bool chain = mode == "chain" || mode == "held-chain";
  const bool engage = mode == "held" || mode == "held-chain";
  auto live = benchmark_scene(n, once);
  if (chain) {
    auto inner = live.state.viewports.front();
    inner.id = 3;
    inner.parent = 2;
    inner.update = ViewportUpdate::Always;
    inner.once_seq = 0;
    inner.canvases = {{3, 0, 0, kIdentityXform}};
    live.state.viewports.push_back(inner);
    CanvasState canvas;
    canvas.id = 3;
    live.state.canvases.set(canvas);
    auto target = *live.state.textures.find(2);
    target.id = target.viewport = 3;
    live.state.textures.set(target);
    auto &commands = live.state.items.mut(live.state.items.index_of(20)).commands;
    auto draw = commands[0];
    draw.tex = 3;
    commands.clear();
    commands.push_back(draw);
  }
  OnceHold hold;
  Ids ids;
  auto previous = live;
  hold.prepare(previous.state.viewports);
  hold.project(previous, std::ref(ids), [](Captured &) {});
  if (engage) live.state.items.mut(live.state.items.index_of(20)).xform[4] = 3;
  previous = live;
  hold.prepare(previous.state.viewports);
  hold.project(previous, std::ref(ids), [](Captured &) {});
  check(hold.engaged() == engage, "benchmark engagement");
  std::uint64_t checksum = 0;
  for (unsigned i = 0; i < repeats; ++i) checksum += measure_step(hold, ids, live, previous);
  std::cout << "index bench N=" << n << " repeats=" << repeats << " mode=" << mode << " checksum=" << checksum << '\n';
}

void model() {
  std::mt19937 rng(20391);
  for (unsigned trial = 0; trial < 170; ++trial) {
    order_only(rng() % 5);
    if (trial % 10 == 0) pending_release(rng() % 2, rng() % 2);
    Snapshot drawing = picture(1 + rng() % 4);
    if (drawing.viewports.size() > 1 && trial % 3 == 0) {
      auto intermediate = drawing.viewports[1];
      intermediate.id = 90;
      intermediate.parent = trial % 2 == 0 ? 0 : 2;
      intermediate.active = trial % 4 != 0;
      intermediate.canvases.clear();
      drawing.viewports[1].parent = intermediate.id;
      drawing.viewports.push_back(intermediate);
    }
    PointLightEntry light = drawing.lights.front();
    light.id = 90;
    drawing.lights.front().order = drawing.lights.size();
    drawing.lights.push_back(light);
    OnceHold hold;
    Ids ids;
    auto out = drawing;
    hold.project(out, std::ref(ids));
    check(empty_patch(drawing, out), "drawing is unchanged");
    out = drawing;
    hold.project(out, std::ref(ids));
    check(empty_patch(drawing, out), "unchanged drawing inputs publish unchanged bytes");
    auto live = drawing;
    mutate(live, trial);
    const unsigned redraw_at = rng() % 6;
    for (unsigned frame = 0; frame <= redraw_at; ++frame) {
      out = live;
      hold.project(out, std::ref(ids));
      publication_invariants(out);
      Compare comparison(drawing, out);
      comparison.viewport(2, 2, true);
      comparison.check_order();
      check(hold.counters().engaged == 1, "engagement happens once");
      check(!canvas_state_difference(find(live.canvases, 1), find(out.canvases, 1)), "live canvas preserved");
      for (const auto &item : live.items) check(!item_state_difference(item, find(out.items, item.id)), "live item preserved");
      auto rest = live;
      hold.project(rest, std::ref(ids));
      check(empty_patch(out, rest), "resting copy is an empty patch");
      auto resolved = resolve(drawing, make_patch(drawing, rest));
      check(empty_patch(resolved, rest), "early patch and late full resolve identically");
      mutate(live, rng());
      // Repeated frees and missing items are avoided by the bounded input generator.
      if (!live.items.find(21)) live = drawing;
      if (frame == redraw_at) {
        ++live.viewports.front().once_seq;
        drawing = live;
        out = live;
        hold.project(out, std::ref(ids));
        check(empty_patch(out, live), "redrawing drops all copies for this holder");
        mutate(live, 3);
        if (live.viewports.front().canvas_cull_mask == drawing.viewports.front().canvas_cull_mask) {
          mutate(live, 4);
        }
        break;
      }
    }
    check(hold.counters().released == 1, "redraw releases previous engagement");
  }
}

void release_and_chain() {
  auto drawing = picture(4);
  OnceHold hold;
  Ids ids;
  auto out = drawing;
  hold.project(out, std::ref(ids));
  auto live = drawing;
  live.viewports.resize(1);
  for (unsigned id = 3; id <= 5; ++id) {
    live.textures.erase(id);
    live.canvases.erase(id);
    for (unsigned i = 0; i < 3; ++i) live.items.erase(id * 10 + i);
  }
  live.lights.resize(1);
  live.textures.erase(21);
  live.meshes.clear();
  live.skeletons.clear();
  live.multimeshes.clear();
  live.materials.clear();
  live.shaders.clear();
  // Only the outer viewport and root stay live.
  live.items.erase(20);
  live.items.erase(21);
  live.items.erase(22);
  live.canvases.mut(live.canvases.index_of(2)).items.clear();
  out = live;
  hold.project(out, std::ref(ids));
  Compare(drawing, out).viewport(2, 2, true);
  check(out.viewports.size() == 4, "freed chain kept");
  live.viewports.front().size_w = 64;
  out = live;
  hold.project(out, std::ref(ids));
  check(empty_patch(live, out), "render target reallocation drops copy");
  check(hold.counters().released == 1, "reallocation release counted");
}

void nested_hold() {
  auto live = picture(3);
  live.viewports[0].update = ViewportUpdate::Disabled;
  live.viewports[0].once_seq = 0;
  live.viewports[1].update = ViewportUpdate::Once;
  live.viewports[1].once_seq = 1;
  OnceHold hold;
  Ids ids;
  auto out = live;
  hold.project(out, std::ref(ids));
  live.items.mut(live.items.index_of(30)).modulate[2] = 0.5f;
  out = live;
  hold.project(out, std::ref(ids));
  check(hold.counters().engaged == 1, "inner engages");
  live.viewports[0].update = ViewportUpdate::Once;
  live.viewports[0].once_seq = 1;
  out = live;
  hold.project(out, std::ref(ids));
  const Snapshot drawn = out;
  // The outer drawing saw the published, held picture of the inner viewport.
  live.viewports.erase(live.viewports.begin() + 1, live.viewports.end());
  live.textures.erase(3);
  live.textures.erase(4);
  for (auto id : {30u, 31u, 32u, 40u, 41u, 42u}) live.items.erase(id);
  live.canvases.erase(3);
  live.canvases.erase(4);
  live.lights.resize(1);
  live.items.mut(live.items.index_of(20)).commands.clear();
  ++live.items.mut(live.items.index_of(20)).content_version;
  out = live;
  hold.project(out, std::ref(ids));
  Compare(drawn, out).viewport(2, 2, true);
  check(hold.counters().engaged == 2 && hold.counters().released == 1, "outer holds released inner");
  auto rest = live;
  hold.project(rest, std::ref(ids));
  check(empty_patch(out, rest), "nested hold stays at rest");
}

void late_collision() {
  auto drawing = picture(1);
  OnceHold hold;
  Ids ids;
  auto out = drawing;
  hold.project(out, std::ref(ids));
  auto live = drawing;
  mutate(live, 0);
  out = live;
  hold.project(out, std::ref(ids));
  auto copied_item = find(out.canvases, out.viewports.front().canvases[0].canvas).items[0];
  check(find(out.items, copied_item).commands[1].tex == 21, "equal resource keeps original ID");
  mutate(live, 5);
  auto after = live;
  hold.project(after, std::ref(ids));
  check(find(after.canvases, after.viewports.front().canvases[0].canvas).items[0] == copied_item,
        "late resource collision keeps item identity");
  const auto &old_item = find(out.items, copied_item);
  const auto &new_item = find(after.items, copied_item);
  check(new_item.commands[1].tex != 21 && new_item.content_version > old_item.content_version,
        "late resource collision renames texture and advances command serial");
  Compare(drawing, after).viewport(2, 2, true);
  auto rest = live;
  hold.project(rest, std::ref(ids));
  check(empty_patch(after, rest), "late collision is stable");
}

void no_once() {
  auto state = picture(4);
  for (auto &v : state.viewports) {
    v.update = ViewportUpdate::Always;
    v.once_seq = 0;
  }
  auto out = state;
  OnceHold hold;
  Ids ids;
  hold.project(out, std::ref(ids));
  check(empty_patch(state, out) && hold.empty(), "no once viewports is a no op");
  state.viewports.front().update = ViewportUpdate::Once;
  state.viewports.front().once_seq = 1;
  state.viewports.front().clear = ViewportClear::NextFrame;
  out = state;
  hold.project(out, std::ref(ids));
  mutate(state, 0);
  out = state;
  hold.project(out, std::ref(ids));
  check(empty_patch(out, state) && hold.counters().engaged == 0, "accumulation is not held");
}

void delayed_draw() {
  auto s = picture(1);
  s.viewports.front().active = false;
  OnceHold hold;
  Ids ids;
  auto out = s;
  hold.project(out, std::ref(ids));
  check(hold.counters().drawings == 0, "inactive viewport has not drawn");
  s.viewports.front().active = true;
  s.viewports.front().update = ViewportUpdate::Disabled;
  out = s;
  hold.project(out, std::ref(ids));
  check(hold.counters().drawings == 1, "disabled owed drawing honoured");
  auto live = s;
  mutate(live, 3);
  out = live;
  hold.project(out, std::ref(ids));
  Compare(s, out).viewport(2, 2, true);
  hold.give_up();
  out = live;
  hold.project(out, std::ref(ids));
  check(empty_patch(live, out), "give up preserves honoured sequence");
  check(hold.counters().given_up == 1, "give up counted");
}

}  // namespace

int main(int argc, char **argv) {
  if (argc == 5 && std::string(argv[1]) == "bench") {
    index_benchmark(std::stoul(argv[2]), std::stoul(argv[3]), argv[4]);
    return 0;
  }
  if (argc == 2) {
    const std::string test = argv[1];
    if (test == "lights") lights_and_diagnostics(true);
    else if (test == "diagnostics") lights_and_diagnostics(false);
    else if (test == "order") viewport_order();
    else if (test == "astc") astc_settlement();
    else if (test == "skipped") skipped_drawing();
    else if (test == "failure") unrelated_failure();
    else if (test == "index") name_index_projection();
    else if (test == "order-only") order_only(0);
    else if (test == "pending-release") pending_release(false, false);
    else if (test == "pending-freed") pending_release(true, false);
    else if (test == "forgotten-emitter") forgotten_emitter(false);
    else return 2;
    return 0;
  }
  lights_and_diagnostics(true);
  lights_and_diagnostics(false);
  viewport_order();
  astc_settlement();
  budget_clock_projection();
  skipped_drawing();
  unrelated_failure();
  name_index_projection();
  model();
  const char *path = std::getenv("RS_ONCE_MODEL_OUT");
  if (path) wire_model(path);
  for (unsigned variant = 0; variant < 5; ++variant)
    order_only(variant, path ? std::string(path) + "-order-" + std::to_string(variant) : "");
  for (bool freed : {false, true}) for (bool two : {false, true})
    pending_release(freed, two, path ? std::string(path) + "-pending-" + std::to_string(freed) + std::to_string(two) : "");
  for (bool another : {false, true}) forgotten_emitter(another, path ? std::string(path) + "-emitter-" + std::to_string(another) : "");
  release_and_chain();
  delayed_draw();
  nested_hold();
  late_collision();
  no_once();
  std::cout << "once hold: 170 model trials and twenty-four focused cases passed\n";
}
