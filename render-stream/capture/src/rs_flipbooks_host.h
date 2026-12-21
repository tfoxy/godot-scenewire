#pragma once

#include "rs_flipbooks.h"
#include "rs_static_textures.h"

namespace grc::rs::flipbooks {
std::string resolve_target(std::uint64_t object, Target &);
std::string resolve_source(const FrameRequest &, Source &);
bool source_alive(const Source &);
std::uint32_t texture_id(std::uint64_t rid);
ImageRead read_image(const Source &);
bool bind_static_texture(stills::Binding &);
std::optional<stills::Ids> resolve_static_texture(const stills::Binding &);
}  // namespace grc::rs::flipbooks
