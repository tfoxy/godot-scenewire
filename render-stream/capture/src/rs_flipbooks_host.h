#pragma once

#include "rs_flipbooks.h"

namespace grc::rs::flipbooks {
std::string resolve_target(std::uint64_t object, Target &);
std::string resolve_source(const FrameRequest &, Source &);
bool source_alive(const Source &);
std::uint32_t texture_id(std::uint64_t rid);
ImageRead read_image(const Source &);
}  // namespace grc::rs::flipbooks
