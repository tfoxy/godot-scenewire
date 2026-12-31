#include "rs_tweens_host.h"
#include "abi.h"
#include "iface.h"
#include "rs_mirror.h"
#include <cmath>

namespace grc::rs::tweens {
namespace {
struct Class {
  const char *name;
  EngineLookup<void *> tag{};
};
struct Getter {
  const char *cls, *name;
  std::int64_t hash;
  EngineLookup<GDExtensionMethodBindPtr> bind{};
};
constinit Class g_canvas_item{"CanvasItem"}, g_control{"Control"}, g_node2d{"Node2D"},
    g_shader_material{"ShaderMaterial"};
constinit EngineLookup<void *> g_time;
constinit Getter g_ticks{"Time","get_ticks_usec",3905245786LL},
    g_rid{"Resource","get_rid",2944877500LL},
    g_item_rid{"CanvasItem","get_canvas_item",2944877500LL},
    g_modulate{"CanvasItem","get_modulate",3444240500LL},
    g_self_modulate{"CanvasItem","get_self_modulate",3444240500LL},
    g_top_level{"CanvasItem","is_set_as_top_level",36873697LL},
    g_global_transform{"CanvasItem","get_global_transform",3814499831LL},
    g_parent{"Node","get_parent",3160264692LL},
    g_pivot{"Control","get_pivot_offset",3341600327LL},
    g_skew{"Node2D","get_skew",1740695150LL};
// The three both node kinds have, each bound on its own class.
struct Placement { Getter position, scale, rotation; };
constinit Placement g_control_place{{"Control","get_position",3341600327LL},
    {"Control","get_scale",3341600327LL},{"Control","get_rotation",1740695150LL}};
constinit Placement g_node2d_place{{"Node2D","get_position",3341600327LL},
    {"Node2D","get_scale",3341600327LL},{"Node2D","get_rotation",1740695150LL}};

void *cast(void *node, Class &cls) {
  if (!node || !g_iface.classdb_get_class_tag || !g_iface.object_cast_to) return nullptr;
  void *tag = cls.tag.get([&] {
    StringName name(cls.name);
    return g_iface.classdb_get_class_tag(name.ptr());
  });
  return tag ? g_iface.object_cast_to(node, tag) : nullptr;
}
template<class T> bool read(void *node, Getter &getter, T *out) {
  const auto bind = getter.bind.get([&] { return method_bind(getter.cls,getter.name,getter.hash); });
  if (!bind || !g_iface.object_method_bind_ptrcall) return false;
  g_iface.object_method_bind_ptrcall(bind,node,nullptr,out);
  return true;
}
}
std::uint64_t ticks_usec() {
  std::int64_t ticks = 0;
  const auto time = g_time.get([] { return singleton_object("Time"); });
  if (time) read(time,g_ticks,&ticks);
  return static_cast<std::uint64_t>(ticks);
}
std::string resolve_material(std::uint64_t object, Material *out) {
  void *resource = !g_root_finalized && g_iface.object_get_instance_from_id
      ? g_iface.object_get_instance_from_id(object) : nullptr;
  if (!resource) return "unresolved-object";
  if (cast(resource,g_canvas_item)) return "node";
  if (!cast(resource,g_shader_material)) return "unsupported-target";
  std::uint64_t rid = 0;
  if (!read(resource,g_rid,&rid)) return "unpublished-material";
  const auto material = mirror_instance().tween_material(rid,true);
  if (!material) return "unpublished-material";
  *out = *material;
  return !out->published ? "pending-material" : out->supported ? "" : "unsupported-material";
}
std::string resolve_node(std::uint64_t object, Pose *out) {
  void *node = !g_root_finalized && g_iface.object_get_instance_from_id
      ? g_iface.object_get_instance_from_id(object) : nullptr;
  if (!node) return "unresolved-object";
  if (!cast(node,g_canvas_item)) return "non-canvas";
  const bool control = cast(node,g_control) != nullptr;
  if (!control && !cast(node,g_node2d)) return "unsupported-node";
  std::uint64_t rid = 0;
  if (!read(node,g_item_rid,&rid)) return "unpublished-item";
  const auto item = mirror_instance().published_item_id(rid);
  if (!item && !mirror_instance().knows_item(rid)) return "unpublished-item";
  Placement &place = control ? g_control_place : g_node2d_place;
  grc::Vector2 position{},scale{},pivot{};
  double rotation=0,skew=0;
  grc::Color modulate{},self_modulate{};
  bool ok = read(node,place.position,&position) &&
      read(node,place.scale,&scale) &&
      read(node,place.rotation,&rotation) &&
      read(node,g_modulate,&modulate) &&
      read(node,g_self_modulate,&self_modulate);
  if (control) ok = read(node,g_pivot,&pivot) && ok;
  else ok = read(node,g_skew,&skew) && ok;
  if (!ok) return "unsupported-node";
  // Failure to read alias context disables only global-position aliases.
  // Baseline sampling and canonical announcements retain their existing behavior.
  out->parent_global = {1,0,0,1,0,0};
  bool top_level=false;
  out->global_position_supported = read(node,g_top_level,&top_level);
  if (out->global_position_supported && !top_level) {
    void *parent=nullptr;
    out->global_position_supported = read(node,g_parent,&parent);
    if (out->global_position_supported && cast(parent,g_canvas_item)) {
      grc::Transform2D transform{};
      out->global_position_supported = read(parent,g_global_transform,&transform);
      if (out->global_position_supported) {
        const auto *c=transform.columns;
        out->parent_global = {c[0].x,c[0].y,c[1].x,c[1].y,c[2].x,c[2].y};
      }
    }
  }
  if (control && (rotation != 0 || scale.x != 1 || scale.y != 1))
    out->global_position_supported = false;
  out->item = item; out->kind = control ? Kind::Control : Kind::Node2D;
  out->below_repeat = mirror_instance().repeated_below_source(rid);
  out->f = {position.x,position.y,static_cast<float>(rotation),scale.x,scale.y,static_cast<float>(skew),
      pivot.x,pivot.y,modulate.r,modulate.g,modulate.b,modulate.a,
      self_modulate.r,self_modulate.g,self_modulate.b,self_modulate.a};
  for(float f : out->f) if (!std::isfinite(f)) return "invalid-record";
  return item ? "" : "pending-item";
}
}
