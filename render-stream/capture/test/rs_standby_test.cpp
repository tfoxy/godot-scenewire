// LS1 `standby-slot-census`: the standby table's set (rs_standby.cpp)
// against the hook sources, given in source-list order.
//
//   1. Every hook in the kSpecs table whose body reaches the late-arm registry (a
//      registry_note_*, registry_create, registry_param or registry_particles call) or a shim
//      (`_shim().`), directly or through pt_tap, is in the standby set; texture_set_path and draw
//      are in it by rule (D5, the shader clock); no other hook is. A new tracked hook that is not
//      added to rs_standby.cpp, or a standby entry whose hook no longer tracks, fails here.
//   2. The set equals the list written below, so an edit to it is deliberate.
//   3. GRC_STANDBY_FAULT: full-table puts every hook in, drop-tracked leaves out only
//      canvas_texture_create, no-draw only draw; an unknown value refuses.

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "rs_standby.h"

namespace {

int g_failures = 0;

void expect(bool ok, const std::string &what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++g_failures;
  }
}

// The body of the top-level function `name` (from its definition line at column 0 to the next
// line that is exactly "}"), or empty.
std::string body_of(const std::vector<std::string> &lines, const std::string &name) {
  const std::regex def("^[A-Za-z][^;/]*\\b" + name + "\\(");
  for (size_t i = 0; i < lines.size(); ++i) {
    if (!std::regex_search(lines[i], def) || lines[i].find(';') != std::string::npos) {
      continue;
    }
    std::string body;
    for (size_t j = i; j < lines.size(); ++j) {
      body += lines[j] + "\n";
      if (lines[j] == "}") {
        return body;
      }
    }
  }
  return std::string();
}

bool tracks(const std::string &body) {
  static const std::regex tap(
      "registry_note_[a-z_]+\\(|registry_create\\(|registry_param\\(|registry_particles\\(|"
      "_shim\\(\\)\\.|\\bpt_tap\\(");
  std::istringstream in(body);
  std::string line;
  while (std::getline(in, line)) {
    const size_t comment = line.find("//");
    if (comment != std::string::npos) {
      line.resize(comment);
    }
    if (std::regex_search(line, tap)) {
      return true;
    }
  }
  return false;
}

void census(int file_count, char **paths) {
  std::vector<std::string> lines;
  for (int i = 0; i < file_count; ++i) {
    std::ifstream file(paths[i]);
    expect(file.good(), std::string("cannot read ") + paths[i]);
    std::string line;
    while (std::getline(file, line)) {
      lines.push_back(line);
    }
  }
  // Each kSpecs entry points to an accessor that names the hook used by the attachment thunk.
  const std::regex accessor(
      R"(thunk_ptr<(k\w+)>\(\) \{ return as_ptr\(&AttachmentThunk<(k\w+), &(hook_\w+)>::call\); \})");
  std::map<std::string, std::string> hooks;  // HookId -> hook function
  for (const std::string &line : lines) {
    if (line.find("thunk_ptr<") == std::string::npos) {
      continue;
    }
    std::smatch match;
    if (std::regex_search(line, match, accessor)) {
      const std::string id = match[1].str();
      expect(id == match[2].str(), "thunk_ptr<" + id + "> names the matching AttachmentThunk");
      expect(hooks.emplace(id, match[3].str()).second, "one accessor for " + id);
    }
  }
  const auto start = std::find(lines.begin(), lines.end(), "const HookSpec kSpecs[] = {");
  const auto end = std::find(start, lines.end(), "};");
  expect(start != lines.end() && end != lines.end(), "kSpecs table found");
  if (start == lines.end() || end == lines.end()) {
    return;
  }
  const std::regex entry(R"spec(\{(k\w+),\s*"([a-z0-9_]+)",\s*thunk_ptr<(k\w+)>\(\)\})spec");
  std::map<std::string, std::string> specs;  // method name -> hook function
  for (auto it = start + 1; it != end; ++it) {
    std::smatch match;
    if (std::regex_search(*it, match, entry)) {
      const std::string id = match[1].str();
      expect(id == match[3].str(), "kSpecs entry for " + id + " names the matching accessor");
      const auto hook = hooks.find(id);
      expect(hook != hooks.end(), "accessor for " + id + " found");
      if (hook != hooks.end()) {
        specs[match[2].str()] = hook->second;
      }
    }
  }
  expect(specs.size() >= 149, "kSpecs parsed (" + std::to_string(specs.size()) + " hooks)");

  std::set<std::string> want;
  for (const auto &spec : specs) {
    const std::string body = body_of(lines, spec.second);
    expect(!body.empty(), "body of " + spec.second + " found");
    // VS2: instance_set_scenario keeps the hooks' scenario count via scenario_note.
    const bool by_rule = spec.first == "texture_set_path" || spec.first == "draw" ||
                         spec.first == "instance_set_scenario";
    if (by_rule || tracks(body)) {
      want.insert(spec.first);
    }
  }
  const std::vector<std::string> &have = grc::rs::standby_hook_names();
  const std::set<std::string> have_set(have.begin(), have.end());
  for (const std::string &name : want) {
    expect(have_set.count(name) == 1, name + " reaches the registry or a shim but is not in the standby set");
  }
  for (const std::string &name : have) {
    expect(specs.count(name) == 1, name + " is in the standby set but is no hook of kSpecs");
    expect(want.count(name) == 1, name + " is in the standby set but its hook neither tracks nor is a rule slot");
  }
  std::printf("rs_standby: %zu hooks, %zu in standby (census of %s, %d files)\n", specs.size(),
              want.size(), paths[0], file_count);
}

void expected_list() {
  const std::vector<std::string> expected = {
      "canvas_texture_create",
      "canvas_texture_set_channel",
      "canvas_texture_set_shading_parameters",
      "canvas_texture_set_texture_filter",
      "canvas_texture_set_texture_repeat",
      "draw",
      "free",
      "instance_set_scenario",
      "material_create",
      "material_create_from_shader",
      "material_set_next_pass",
      "material_set_param",
      "material_set_render_priority",
      "material_set_shader",
      "mesh_create",
      "mesh_create_from_surfaces",
      "multimesh_allocate_data",
      "multimesh_create",
      "multimesh_instance_set_color",
      "multimesh_instance_set_custom_data",
      "multimesh_instance_set_transform",
      "multimesh_instance_set_transform_2d",
      "multimesh_set_buffer",
      "multimesh_set_buffer_interpolated",
      "multimesh_set_custom_aabb",
      "multimesh_set_mesh",
      "multimesh_set_visible_instances",
      "particles_create",
      "particles_request_process",
      "particles_request_process_time",
      "particles_restart",
      "particles_set_amount",
      "particles_set_amount_ratio",
      "particles_set_collision_base_size",
      "particles_set_custom_aabb",
      "particles_set_draw_order",
      "particles_set_draw_pass_mesh",
      "particles_set_draw_passes",
      "particles_set_emission_transform",
      "particles_set_emitter_velocity",
      "particles_set_emitting",
      "particles_set_explosiveness_ratio",
      "particles_set_fixed_fps",
      "particles_set_fractional_delta",
      "particles_set_interp_to_end",
      "particles_set_interpolate",
      "particles_set_lifetime",
      "particles_set_mode",
      "particles_set_one_shot",
      "particles_set_pre_process_time",
      "particles_set_process_material",
      "particles_set_randomness_ratio",
      "particles_set_seed",
      "particles_set_speed_scale",
      "particles_set_subemitter",
      "particles_set_trail_bind_poses",
      "particles_set_trails",
      "particles_set_transform_align",
      "particles_set_use_local_coordinates",
      "shader_create",
      "shader_create_from_code",
      "shader_set_code",
      "shader_set_default_texture_parameter",
      "skeleton_create",
      "texture_2d_create",
      "texture_2d_placeholder_create",
      "texture_2d_update",
      "texture_proxy_create",
      "texture_proxy_update",
      "texture_replace",
      "texture_set_path",
      "texture_set_size_override",
      "viewport_create",
      "viewport_get_texture",
  };
  expect(grc::rs::standby_hook_names() == expected, "the standby set equals the expected list");
  expect(!grc::rs::standby_hook("canvas_item_add_rect"), "a draw command is hot");
  expect(!grc::rs::standby_hook("canvas_item_set_transform"), "an item setter is hot");
  expect(!grc::rs::standby_hook("canvas_item_set_material"), "set_material is hot (adoption only)");
  expect(!grc::rs::standby_hook("viewport_set_size"), "a viewport setter is hot (VS2)");
}

// canvas2d adds the root view's setters and the global shader parameter calls to standby, and only
// with the switch.
void canvas2d_list() {
  using grc::rs::StandbyFault;
  for (const char *name : {"viewport_set_canvas_cull_mask",
                           "viewport_set_snap_2d_transforms_to_pixel",
                           "viewport_set_snap_2d_vertices_to_pixel"}) {
    expect(!grc::rs::standby_hook(name), std::string(name) + " is hot without canvas2d");
    expect(grc::rs::standby_hook(name, true), std::string(name) + " is in canvas2d's standby");
    expect(grc::rs::standby_hook_under(name, StandbyFault::None, true) &&
               !grc::rs::standby_hook_under(name, StandbyFault::None),
           std::string(name) + " follows the switch under no fault");
  }
  expect(!grc::rs::standby_hook("viewport_set_size", true), "canvas2d adds no other setter");
  for (const char *name : {"global_shader_parameter_add", "global_shader_parameter_remove",
                           "global_shader_parameter_set",
                           "global_shader_parameter_set_override"}) {
    expect(!grc::rs::standby_hook(name), std::string(name) + " is hot without canvas2d");
    expect(grc::rs::standby_hook(name, true), std::string(name) + " is in canvas2d's standby");
  }
}

void faults() {
  using grc::rs::StandbyFault;
  StandbyFault f = StandbyFault::None;
  std::string why;
  expect(grc::rs::parse_standby_fault(nullptr, &f, &why) && f == StandbyFault::None, "unset");
  expect(grc::rs::parse_standby_fault("", &f, &why) && f == StandbyFault::None, "empty");
  expect(grc::rs::parse_standby_fault("full-table", &f, &why) && f == StandbyFault::FullTable,
         "full-table");
  expect(grc::rs::parse_standby_fault("drop-tracked", &f, &why) && f == StandbyFault::DropTracked,
         "drop-tracked");
  expect(grc::rs::parse_standby_fault("no-draw", &f, &why) && f == StandbyFault::NoDraw, "no-draw");
  expect(!grc::rs::parse_standby_fault("bogus", &f, &why) && !why.empty(), "bogus refuses");
  expect(grc::rs::standby_hook_under("canvas_item_add_rect", StandbyFault::FullTable),
         "full-table installs a hot hook");
  expect(!grc::rs::standby_hook_under("canvas_texture_create", StandbyFault::DropTracked),
         "drop-tracked leaves canvas_texture_create out");
  expect(grc::rs::standby_hook_under("texture_2d_create", StandbyFault::DropTracked),
         "drop-tracked keeps the rest");
  expect(!grc::rs::standby_hook_under("draw", StandbyFault::NoDraw), "no-draw leaves draw out");
  expect(grc::rs::standby_hook_under("free", StandbyFault::NoDraw), "no-draw keeps the rest");
  expect(!grc::rs::standby_hook_under("canvas_item_add_rect", StandbyFault::None),
         "no fault: hot hooks stay out");
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: rs_standby_test <capture/src/hooks*.cpp ...>\n");
    return 2;
  }
  census(argc - 1, argv + 1);
  expected_list();
  canvas2d_list();
  faults();
  if (g_failures != 0) {
    std::fprintf(stderr, "rs_standby: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("rs_standby: ok\n");
  return 0;
}
