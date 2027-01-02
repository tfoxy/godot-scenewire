#pragma once
#include <functional>
#include <string>
#include "rs_capture_api.h"
#include "rs_tweens.h"
#include "rs_flipbooks.h"
#include "rs_rigid3d.h"
#include "rs_rigid3d_materials.h"
#include "rs_rigid3d_scene.h"

namespace grc::rs::capture {
using Invoke = std::function<Value(const std::string &, const Value::Object &)>;
// SCENE init, after iface_load. The Object class exists in every capture mode; the singleton
// is owned here only in standby and arm modes. All lifecycle and signal calls are main-only.
using TweenInvoke = std::function<void(const std::string &, const tweens::Value &)>;
using TweenEnabled = std::function<bool()>;
using FlipbookBegin = std::function<void(const std::optional<flipbooks::Request> &)>;
using FlipbookCancel = std::function<void(std::optional<std::int64_t>)>;
// Defer reading the argument until the caller has checked thread and arm state. One reader
// per version: the host reads the dictionary of the version it was started with, so the
// other version's is an invalid view.
struct ReadRigid3d {
  std::function<std::optional<rigid3d::View>()> v1;
  std::function<std::optional<rigid3d::materials::ViewData>()> v3;
  std::function<std::optional<rigid3d::scene::View>()> v4;
  std::function<std::optional<std::vector<rigid3d::scene::Surface>>()> mesh;
  std::function<std::optional<rigid3d::materials::TextureData>()> texture;
  std::function<std::int64_t()> handle;
};
// The methods set_rigid3d_view, add_rigid3d_mesh, add_rigid3d_texture and release_rigid3d_resource.
enum class Rigid3dCall { None, View, AddMesh, AddTexture, Release };
using SetRigid3d = std::int64_t (*)(Rigid3dCall, const ReadRigid3d &);
bool gd_capture_register(Invoke invoke, bool singleton, std::string *why,
                         TweenInvoke tween_invoke = {}, TweenEnabled tween_enabled = {},
                         FlipbookBegin flipbook_begin = {}, FlipbookCancel flipbook_cancel = {},
                         std::function<bool()> flipbook_enabled = {}, SetRigid3d set_rigid3d = nullptr,
                         int rigid3d_version = 0);
// Register signal targets on the singleton for engines without custom Callables.
std::uint64_t gd_capture_suppressed_signals();
void *gd_capture_object_callbacks(void (*node_added)(void *), void (*tree_exiting)(),
                                  void (*process_frame)(), void (*pre_draw)());
void gd_capture_unregister();
void gd_capture_emit(const Signal &signal);
}
