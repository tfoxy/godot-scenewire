#pragma once

#include "rs2_snapshot.h"
#include "rs_capture_api.h"

namespace grc::rs::stills {

// Registrations own no Godot references or payloads. Engine instance IDs, server
// RIDs and per-arm wire IDs are separate namespaces.
struct Binding {
  std::uint64_t object = 0, material = 0, texture = 0;
  std::uint64_t item_rid = 0, material_rid = 0, shader_rid = 0, texture_rid = 0;
  rs2::Rect4 rect{};
  std::string param;
  double minimum = 0, full = 0;
  std::uint32_t published = 0;
};

struct Ids {
  std::uint32_t item = 0, material = 0, shader = 0, texture = 0;
};

class Registry {
 public:
  int set(rs2::ShaderPolicy, const capture::Value::Object &, bool (*bind)(Binding &));
  void project(rs2::ShaderPolicy, rs2::Snapshot &, const std::function<std::optional<Ids>(const Binding &)> &resolve);
  void clear() { entries_.clear(); }

 private:
  std::map<std::uint64_t, Binding> entries_;
};

}  // namespace grc::rs::stills
