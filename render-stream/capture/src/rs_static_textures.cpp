#include "rs_static_textures.h"

#include "rs_command_digest.h"

#include <algorithm>
#include <cmath>

namespace grc::rs::stills {
namespace {
using Options = capture::Value::Object;

template <typename T>
const T *field(const Options &options, const char *name) {
  const auto it = options.find(name);
  return it == options.end() ? nullptr : std::get_if<T>(&it->second.data);
}

bool number(const Options &options, const char *name, double &out) {
  if (auto real = field<double>(options, name)) out = *real;
  else if (auto integer = field<std::int64_t>(options, name)) out = static_cast<double>(*integer);
  else return false;
  return std::isfinite(out);
}

float opacity(const Binding &binding, const rs2::MaterialEntry &material) {
  for (const auto &param : material.params) {
    if (param.name != binding.param || param.type != rs2::VariantType::Float ||
        param.floats.size() != 1) continue;
    const double value = param.floats.front();
    if (std::isfinite(value) && value >= binding.minimum) {
      return static_cast<float>(std::min(1.0, value / binding.full));
    }
  }
  return 0;
}

// A target may not have been adopted yet at registration. Once bound, a
// disappeared or re-keyed item must be explicitly registered again.
bool project_one(Binding &binding, const Ids &ids, rs2::Snapshot &state) {
  const auto *item = state.items.find(ids.item);
  if (!item) return !binding.published;
  if (binding.published && binding.published != ids.item) return false;
  const auto *material = state.materials.find(ids.material);
  const auto *shader = state.shaders.find(ids.shader);
  if (!item->has_material || item->use_parent_material || item->material != ids.material ||
      !material || !material->has_shader || material->shader != ids.shader || !shader ||
      !shader->has_source || shader->source != rs2::ShaderSource::Withheld ||
      shader->has_builtin || !shader->has_mode || shader->mode != rs2::ShaderMode::CanvasItem) {
    return false;
  }
  binding.published = ids.item;
  if (item->commands.empty()) return true;
  const auto &original = item->commands.front();
  if (item->commands.size() != 1 || original.kind != rs2::CommandKind::AddTextureRect ||
      !original.has_tex || original.tile || original.transpose) return false;

  // Ordinary capture owns the replacement image, including its worker and
  // publication hold-back. Never create a supplemental texture or reuse old bytes.
  auto row = *item;
  const auto *texture = state.textures.find(ids.texture);
  const float alpha = opacity(binding, *material);
  if (alpha > 0 && texture && texture->kind == rs2::TextureKind::Image &&
      texture->status == rs2::TextureStatus::Ok) {
    auto command = original;
    command.tex = ids.texture;
    command.rect = binding.rect;
    command.modulate[3] *= alpha;
    row.commands = {std::move(command)};
  } else {
    row.commands.clear();
  }
  row.content_version = command_list_digest(row.commands.vector());
  // The original draw was the only command. Its derived diagnostic would
  // contradict either the replacement image or the now-empty command list.
  auto &refs = state.unsupported;
  refs.erase(std::remove_if(refs.begin(), refs.end(), [&](const rs2::UnsupportedRef &ref) {
    return ref.has_item && ref.item == ids.item &&
           ref.reason == rs2::UnsupportedReason::UnsupportedTexture &&
           ref.op == "canvas_item_add_texture_rect";
  }), refs.end());
  state.items.set(std::move(row));
  return true;
}
}  // namespace

int Registry::set(rs2::ShaderPolicy policy, const Options &options, bool (*bind_host)(Binding &)) {
  if (policy != rs2::ShaderPolicy::ParametersOnly) return 3;
  if (options.empty()) {
    clear();
    return 0;
  }
  auto object = field<std::int64_t>(options, "object_id");
  if (!object || !*object) return 31;
  Binding binding;
  binding.object = static_cast<std::uint64_t>(*object);
  if (options.size() == 1) {
    entries_.erase(binding.object);
    return 0;
  }
  auto material = field<std::int64_t>(options, "material_id");
  auto texture = field<std::int64_t>(options, "texture_id");
  auto param = field<std::string>(options, "opacity_param");
  if (options.size() != 10 || !material || !*material || !texture || !param ||
      param->empty() || param->size() > 128 ||
      !number(options, "opacity_min", binding.minimum) ||
      !number(options, "opacity_full", binding.full) ||
      binding.minimum < 0 || binding.full <= 0 || binding.minimum > binding.full) return 31;
  binding.material = static_cast<std::uint64_t>(*material);
  binding.texture = static_cast<std::uint64_t>(*texture);
  binding.param = *param;
  std::size_t i = 0;
  for (const char *name : {"x", "y", "width", "height"}) {
    double value;
    if (!number(options, name, value) || std::abs(value) > 16384) return 31;
    binding.rect[i++] = static_cast<float>(value);
  }
  if (binding.rect[2] <= 0 || binding.rect[3] <= 0) return 31;
  if (entries_.size() >= 128 && !entries_.count(binding.object)) return 44;
  if (!bind_host(binding)) return 31;
  entries_.insert_or_assign(binding.object, std::move(binding));
  return 0;
}

void Registry::project(rs2::ShaderPolicy policy, rs2::Snapshot &state,
                       const std::function<std::optional<Ids>(const Binding &)> &resolve_host) {
  if (policy != rs2::ShaderPolicy::ParametersOnly) return;
  for (auto it = entries_.begin(); it != entries_.end();) {
    auto &binding = it->second;
    auto ids = resolve_host(binding);
    if (!ids || !project_one(binding, *ids, state)) it = entries_.erase(it);
    else ++it;
  }
}
}  // namespace grc::rs::stills
