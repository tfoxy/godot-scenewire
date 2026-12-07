#include "rs_flipbooks.h"

#include "rs_command_digest.h"
#include "rs2_diff.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <set>

namespace grc::rs::flipbooks {
namespace {
constexpr std::uint64_t kMaxExact = (1ULL << 53) - 1;

void count(std::uint64_t &value) {
  if (value < kMaxExact) ++value;
}

bool valid_rect(const rs2::Rect4 &rect) {
  return std::all_of(rect.begin(), rect.end(), [](float value) { return std::isfinite(value); }) &&
         rect[2] > 0 && rect[3] > 0;
}

Event cancel_event(std::int64_t id) {
  Event event;
  event.id = id;
  event.cancel = true;
  return event;
}

int roundtrip_neighbour(char *buf, int length, int precision, double value) {
  const char *e = std::find(buf, buf + length, 'e');
  const int exponent = std::atoi(e + 1);
  std::int64_t significand = 0;
  for (const char *digit = buf; digit != e; ++digit) {
    if (*digit != '.') significand = significand * 10 + (*digit - '0');
  }
  for (int step : {1, -1}) {
    const auto neighbour = significand + step;
    if (neighbour == 0) continue;
    auto candidate = std::to_string(neighbour);
    const int shift = static_cast<int>(candidate.size()) - (precision + 1);
    if (shift > 0) candidate.pop_back();  // A carry adds a trailing zero.
    if (candidate.size() > 1) candidate.insert(1, 1, '.');
    candidate += 'e';
    candidate += std::to_string(exponent + shift);
    if (std::strtod(candidate.c_str(), nullptr) == value) {
      return static_cast<int>(candidate.copy(buf, candidate.size()));
    }
  }
  return 0;
}

// /22 uses the JSON number spelling of ECMAScript. Start with a shortest round-trippable
// scientific spelling and use fixed point in the range where JSON.stringify does.
void number(std::string &out, double value) {
  if (value == 0) {
    out += '0';
    return;
  }
  if (value < 0) {
    out += '-';
    value = -value;
  }
  // The fewest significant digits that read back as `value`. Floating-point std::to_chars
  // needs macOS 13.3, above the capture's deployment target.
  char buf[32];
  int length = 0;
  for (int precision = 0; precision <= 16; ++precision) {
    length = std::snprintf(buf, sizeof(buf), "%.*e", precision, value);
    if (std::strtod(buf, nullptr) == value) break;
    // At a power of two, unequal double spacing can put only a neighbouring decimal
    // of this precision inside the round-trip interval.
    if (const int neighbour_length = roundtrip_neighbour(buf, length, precision, value)) {
      length = neighbour_length;
      break;
    }
  }
  const char *start = buf, *end = buf + length;
  const char *e = std::find(start, end, 'e');
  const int exponent = std::stoi(std::string(e + 1, end));
  if (exponent < -6 || exponent >= 21) {
    out.append(start, e + 1);
    if (exponent >= 0) out += '+';
    out += std::to_string(exponent);
    return;
  }
  std::string digits(start, e);
  if (digits.size() > 1) digits.erase(1, 1);
  const int point = exponent + 1;
  if (point <= 0) {
    out += "0.";
    out.append(static_cast<std::size_t>(-point), '0');
    out += digits;
  } else if (static_cast<std::size_t>(point) >= digits.size()) {
    out += digits;
    out.append(static_cast<std::size_t>(point) - digits.size(), '0');
  } else {
    digits.insert(static_cast<std::size_t>(point), 1, '.');
    out += digits;
  }
}

void u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
  for (unsigned i = 0; i < 32; i += 8) out.push_back(static_cast<std::uint8_t>(value >> i));
}

// Unchanged rows retain their shared storage. Transform only entries that the mirror changed.
template<class T, class Id, class Map>
void project_table(rs2::SharedTable<T> &previous, rs2::SharedTable<T> &projected,
                   const rs2::SharedTable<T> &current, Id id, Map map) {
  if (previous.shares(current)) return;
  for (const auto &entry : previous) {
    if (!current.find(entry.id)) projected.erase(id(entry.id));
  }
  for (auto it = current.begin(); it != current.end(); ++it) {
    if (previous.find(it->id) == &*it) continue;
    auto row = *it;
    row.id = id(row.id);
    map(row);
    projected.set(std::move(row));
  }
  previous = current;
}
}  // namespace

std::string frame_rects(std::int32_t width, std::int32_t height, const std::vector<AtlasRegion> &layers,
                        rs2::Rect4 &source, std::optional<rs2::Rect4> &destination) {
  source = {0, 0, static_cast<float>(width), static_cast<float>(height)};
  if (!valid_rect(source) || (destination && !valid_rect(*destination))) return "invalid-frame";

  std::vector<rs2::Rect4> regions;
  float logical_w = source[2], logical_h = source[3];
  if (destination) regions.reserve(layers.size());
  for (std::size_t i = 0; i < layers.size(); ++i) {
    const auto &layer = layers[i];
    auto region = layer.region;
    if (region[2] == 0) region[2] = destination ? logical_w : source[2];
    if (region[3] == 0) region[3] = destination ? logical_h : source[3];
    if (i > 0 && (layers[i - 1].margin != rs2::Rect4{} ||
                  region[0] < 0 || region[1] < 0 ||
                  region[0] + region[2] > source[2] || region[1] + region[3] > source[3])) {
      return "unsupported-nested-atlas";
    }
    if (!valid_rect(region)) return "invalid-frame";
    source = {source[0] + region[0], source[1] + region[1], region[2], region[3]};
    if (destination) {
      if (layer.region[2] != 0) logical_w = std::trunc(layer.region[2] + layer.margin[2]);
      if (layer.region[3] != 0) logical_h = std::trunc(layer.region[3] + layer.margin[3]);
      regions.push_back(region);
    }
  }

  if (destination && !layers.empty()) {
    // AtlasTexture::draw_rect starts with the logical size (including margins).
    // Each get_rect_region maps the surviving source to its underlying atlas.
    source = {0, 0, logical_w, logical_h};
    for (std::size_t i = layers.size(); i-- > 0;) {
      const auto &region = regions[i];
      auto &dst = *destination;
      if (!valid_rect(source)) return "invalid-frame";
      for (std::size_t axis = 0; axis < 2; ++axis) {
        const auto size = axis + 2;
        const float scale = dst[size] / source[size];
        const float start = source[axis] + (region[axis] - layers[i].margin[axis]);
        const float clipped = std::max(start, region[axis]);
        const float extent = std::min(start + source[size], region[axis] + region[size]) - clipped;
        dst[axis] += (clipped - start) * scale;
        dst[size] = extent * scale;
        source[axis] = clipped;
        source[size] = extent;
      }
    }
  }
  return valid_rect(source) && (!destination || valid_rect(*destination)) ? "" : "invalid-frame";
}

void Host::retire_idle(const ResolveTarget &resolve_target, const SourceAlive &source_alive) {
  if (on()) return;
  for (auto it = live_.begin(); it != live_.end();) {
    const auto &book = *it->second;
    Target target;
    if (resolve_target(book.object, target).empty() && target.item == book.target.item &&
        (book.awaiting_snapshot || !book.target.content || book.target.content == target.content) &&
        std::all_of(book.sources.begin(), book.sources.end(), source_alive)) {
      ++it;
      continue;
    }
    bindings_.erase(it->first);
    it = live_.erase(it);
    count(retired_);
  }
}

bool Host::bind(Book &book, Target target, std::uint64_t time) {
  // The command's size signs encode flips. The wire carries positive extents.
  target.destination[2] = std::abs(target.destination[2]);
  target.destination[3] = std::abs(target.destination[3]);
  if (target.content && !valid_rect(target.destination) &&
      std::any_of(book.sources.begin(), book.sources.end(),
                  [](const Source &source) { return !source.destination; })) return false;
  book.target = target;
  book.event.command = target.command;
  book.awaiting_snapshot = false;
  if (book.implicit_start) {
    book.event.begin_us = time;
    book.implicit_start = false;
  }
  return true;
}

void Host::bind_pending(std::uint64_t time, const ResolveTarget &resolve_target) {
  for (const auto id : bindings_) {
    auto &book = *live_.at(id);
    Target target;
    if (!resolve_target(book.object, target).empty() || target.item != book.target.item ||
        !bind(book, target, time)) {
      live_.erase(id);
      count(retired_);
    }
  }
  bindings_.clear();
}

void Host::reject_begin(const std::string &reason) {
  count(begins_dropped_);
  count(drops_[reason]);
}

void Host::begin(const Request &request, std::uint64_t now, const ResolveTarget &resolve_target,
                 const ResolveSource &resolve_source, const SourceAlive &source_alive) {
  retire_idle(resolve_target, source_alive);
  if (request.object == 0 || (request.started_us && (*request.started_us > now ||
                                                    *request.started_us > kMaxExact))) {
    reject_begin("invalid-record");
    return;
  }
  if (!std::isfinite(request.fps) || request.fps <= 0 || request.fps > 120) {
    reject_begin("invalid-fps");
    return;
  }
  if (request.frames.empty() || request.frames.size() > kMaxFrames) {
    reject_begin("invalid-frames");
    return;
  }
  Target target;
  const auto reason = resolve_target(request.object, target);
  if (!reason.empty()) {
    reject_begin(reason);
    return;
  }
  const auto same_id = live_.find(request.id);
  if (same_id != live_.end() && same_id->second->target.item != target.item) {
    reject_begin("duplicate-id");
    return;
  }
  auto book = std::make_shared<Book>();
  book->object = request.object;
  book->target = target;
  book->event.id = request.id;
  book->event.item = target.item;
  book->event.command = target.command;
  book->event.begin_us = request.started_us.value_or(now);
  book->awaiting_snapshot = true;
  book->implicit_start = on() && !request.started_us;
  book->event.fps = request.fps;
  book->event.loop = request.loop;
  book->sources.reserve(request.frames.size());
  for (const auto &frame : request.frames) {
    Source source;
    const auto problem = resolve_source(frame, source);
    if (!problem.empty() || !source.rid || !valid_rect(source.rect) ||
        (source.destination && !valid_rect(*source.destination))) {
      reject_begin(problem.empty() ? "invalid-frame" : problem);
      return;
    }
    book->sources.push_back(std::move(source));
  }
  const auto previous = std::find_if(live_.begin(), live_.end(), [&](const auto &entry) {
    return entry.second->target.item == target.item;
  });
  if (previous != live_.end()) {
    if (previous->first != request.id) queue(previous->first);
    bindings_.erase(previous->first);
    live_.erase(previous);
    count(replaced_);
  }
  live_[request.id] = book;
  bindings_.insert(request.id);
  queue(request.id, std::move(book));
  count(begins_);
}

void Host::cancel(std::optional<std::int64_t> id, const ResolveTarget &resolve_target,
                  const SourceAlive &source_alive) {
  retire_idle(resolve_target, source_alive);
  if (!id || !live_.erase(*id)) {
    count(cancels_dropped_);
    count(drops_["unknown-cancel"]);
    return;
  }
  bindings_.erase(*id);
  queue(*id);
  count(cancels_);
}

void Host::queue(std::int64_t id, std::shared_ptr<Book> begin) {
  if (on()) pending_.push_back({++serial_, std::move(begin), id});
}

std::uint64_t Host::grant(std::uint32_t connection) {
  if (!on()) cohort_epoch_ = grant_epoch_ + 1;
  viewers_.emplace(connection, Viewer{serial_});
  return ++grant_epoch_;
}

void Host::leave(std::uint32_t connection) {
  viewers_.erase(connection);
  prune_changes();
  if (!on()) {
    images_.clear();
    extra_ids_.clear();
    offsets_.clear();
    ordinary_max_ = 0;
    wire_max_ = 0;
    projection_source_ = {};
    projection_tables_ = {};
  }
}

void Host::prune_changes() {
  auto cursor = serial_;
  for (const auto &viewer : viewers_) {
    if (!viewer.second.needs_full) cursor = std::min(cursor, viewer.second.cursor);
  }
  pending_.erase(pending_.begin(), std::upper_bound(pending_.begin(), pending_.end(), cursor,
      [](std::uint64_t seq, const Pending &entry) { return seq < entry.serial; }));
}

std::shared_ptr<const Frame> Host::sample(const Captured &capture, std::uint64_t time, const TextureId &texture_id,
                                         const ReadImage &read_image, const SourceAlive &source_alive) {
  if (!on() || (live_.empty() && pending_.empty() && images_.empty())) return {};
  const auto &state = capture.state;
  count(sampled_);
  auto frame = std::make_shared<Frame>();
  const auto matches = [&](Book &book) {
    Target &target = book.target;
    const auto *item = state.items.find(target.item);
    if (!item || !std::all_of(book.sources.begin(), book.sources.end(), source_alive)) return false;
    if (!book.awaiting_snapshot && target.content) {
      return *target.content == item->content_version;
    }
    const auto command = command_index(*item);
    if (!command) return false;
    return bind(book, {target.item, *command, item->content_version, item->commands[*command].rect}, time);
  };
  for (auto it = live_.begin(); it != live_.end();) {
    if (matches(*it->second)) {
      ++it;
      continue;
    }
    // Also release an owner whose changed picture was coalesced away.
    queue(it->first);
    it = live_.erase(it);
    count(retired_);
  }
  frame->serial = serial_;
  std::set<std::uint64_t> needed;
  const auto resolve = [&](const Book &book) {
    Event event = book.event;
    for (const Source &source : book.sources) {
      const auto normal = texture_id(source.rid);
      const auto *ordinary = normal ? state.textures.find(normal) : nullptr;
      const auto destination = source.destination.value_or(book.target.destination);
      if (!images_.count(source.rid) && ordinary) {
        event.frames.push_back({normal, source.rect, destination, 0});
        continue;
      }
      event.frames.push_back({0, source.rect, destination, source.rid});
      if (!needed.insert(source.rid).second) continue;
      auto [found, inserted] = images_.try_emplace(source.rid);
      if (inserted) {
        count(texture_reads_);
        found->second = read_image(source);
      }
      auto &image = found->second;
      if (ordinary && ordinary->kind == rs2::TextureKind::Image && ordinary->status == rs2::TextureStatus::Ok) {
        image.poll = {};
        auto row = *ordinary;
        row.id = 0;
        row.version = image.image.entry.version;
        row.origin = rs2::Origin::Adopted;
        row.adopted_content = rs2::AdoptedContent::Current;
        if (rs2::texture_entry_difference(row, image.image.entry)) {
          ++row.version;
          Image updated{std::move(row), {}};
          const auto add_payload = [&](const std::string &hash) {
            if (const auto *body = capture.payloads.find_entry(hash)) updated.payloads.set(hash, body->second);
          };
          if (updated.entry.has_hash) add_payload(updated.entry.hash);
          for (const auto &variant : updated.entry.variants) {
            add_payload(variant.hash);
            if (!variant.opacity_hash.empty()) add_payload(variant.opacity_hash);
          }
          image.image = std::move(updated);
        }
      } else if (image.poll) {
        if (auto current = image.poll()) {
          image.image = std::move(*current);
          image.poll = {};
        }
      }
      frame->extras.emplace(source.rid, image.image);
    }
    return event;
  };
  for (const auto &book : live_) {
    if (book.second->event.begin_us <= time) frame->live.push_back(resolve(*book.second));
  }
  for (const auto &entry : pending_) {
    if (!entry.begin) frame->changes.push_back({entry.serial, cancel_event(entry.id)});
    else if (matches(*entry.begin) && entry.begin->event.begin_us <= time) {
      frame->changes.push_back({entry.serial, resolve(*entry.begin)});
    }
  }
  bindings_.clear();
  for (auto it = images_.begin(); it != images_.end();) {
    if (needed.count(it->first)) ++it;
    else it = images_.erase(it);
  }
  return frame;
}

std::vector<Event> Host::take(std::uint32_t connection, const Frame &frame, bool full) {
  auto &viewer = viewers_.at(connection);
  std::vector<Event> events;
  if (full) {
    events = frame.live;
    viewer.needs_full = false;
  } else {
    for (const auto &change : frame.changes) {
      if (change.serial > viewer.cursor) events.push_back(change.event);
    }
  }
  viewer.cursor = std::max(viewer.cursor, frame.serial);
  prune_changes();
  return events;
}

void Host::sent(bool full) {
  count(records_);
  if (full) count(replays_);
}

capture::Value::Object Host::state() const {
  capture::Value::Object reasons;
  for (const auto &drop : drops_) reasons.emplace(drop.first, static_cast<std::int64_t>(drop.second));
  return {{"begins_accepted", static_cast<std::int64_t>(begins_)},
          {"begins_dropped", static_cast<std::int64_t>(begins_dropped_)},
          {"cancels_accepted", static_cast<std::int64_t>(cancels_)},
          {"cancels_dropped", static_cast<std::int64_t>(cancels_dropped_)},
          {"drops_by_reason", std::move(reasons)},
          {"claims_replaced", static_cast<std::int64_t>(replaced_)},
          {"retired", static_cast<std::int64_t>(retired_)},
          {"records_sent", static_cast<std::int64_t>(records_)},
          {"replays_sent", static_cast<std::int64_t>(replays_)},
          {"snapshots_sampled", static_cast<std::int64_t>(sampled_)},
          {"texture_reads", static_cast<std::int64_t>(texture_reads_)},
          {"live_flipbooks", static_cast<std::int64_t>(live_.size())}};
}

std::uint32_t Host::wire_texture(std::uint32_t source) const {
  const auto offset = offsets_.lower_bound(source);
  return offset == offsets_.begin() ? source : source + std::prev(offset)->second;
}

std::shared_ptr<const Captured> Host::project(const Captured &capture) {
  if (!on() || capture.flipbook_grant_epoch < cohort_epoch_) return {};
  const auto &state = capture.state;
  if (!state.textures.empty()) ordinary_max_ = std::max(ordinary_max_, state.textures.back().id);
  if (offsets_.empty() && (!capture.flipbooks || capture.flipbooks->extras.empty())) return {};
  wire_max_ = std::max(wire_max_, wire_texture(ordinary_max_));
  const auto &frame = capture.flipbooks;
  for (auto it = extra_ids_.begin(); it != extra_ids_.end();) {
    if (frame && frame->extras.count(it->first)) ++it;
    else it = extra_ids_.erase(it);
  }
  if (frame) {
    for (const auto &extra : frame->extras) {
      if (!extra_ids_.count(extra.first)) {
        extra_ids_.emplace(extra.first, ++wire_max_);
        offsets_[ordinary_max_] = wire_max_ - ordinary_max_;
      }
    }
  }
  const auto id = [this](std::uint32_t value) { return wire_texture(value); };
  const auto same = [](std::uint32_t value) { return value; };
  const auto map_param = [&](rs2::Param &param) {
    if (param.has_tex) param.tex = id(param.tex);
  };
  project_table(projection_source_.textures, projection_tables_.textures, state.textures, id,
                [&](rs2::TextureEntry &row) {
    if (row.has_target) row.target = id(row.target);
    if (row.has_canvas && row.canvas.has_diffuse) row.canvas.diffuse = id(row.canvas.diffuse);
  });
  project_table(projection_source_.items, projection_tables_.items, state.items, same,
                [&](rs2::ItemState &row) {
    for (auto &param : row.instance_params) map_param(param);
    if (std::any_of(row.commands.begin(), row.commands.end(), [&](const auto &cmd) {
          return cmd.has_tex && cmd.tex != id(cmd.tex);
        })) {
      auto commands = row.commands.vector();
      for (auto &cmd : commands) if (cmd.has_tex) cmd.tex = id(cmd.tex);
      row.content_version = command_list_digest(commands);
      row.commands = std::move(commands);
    }
  });
  project_table(projection_source_.materials, projection_tables_.materials, state.materials, same,
                [&](rs2::MaterialEntry &row) {
    if (std::any_of(row.params.begin(), row.params.end(), [&](const auto &param) {
          return param.has_tex && param.tex != id(param.tex);
        })) {
      auto params = row.params.vector();
      for (auto &param : params) map_param(param);
      row.params = std::move(params);
    }
  });
  project_table(projection_source_.shaders, projection_tables_.shaders, state.shaders, same,
                [&](rs2::ShaderEntry &row) {
    for (auto &ref : row.default_textures) ref.tex = id(ref.tex);
  });
  auto view = std::make_shared<Captured>(capture);
  view->flipbook_unprojected_state = std::make_shared<const rs2::Snapshot>(state);
  view->state.textures = projection_tables_.textures;
  view->state.items = projection_tables_.items;
  view->state.materials = projection_tables_.materials;
  view->state.shaders = projection_tables_.shaders;
  if (!frame) return view;
  auto wire_frame = std::make_shared<Frame>();
  wire_frame->serial = frame->serial;
  wire_frame->live = frame->live;
  wire_frame->changes = frame->changes;
  const auto map_event = [&](Event &event) {
    for (auto &ref : event.frames) {
      ref.texture = ref.extra ? extra_ids_.at(ref.extra) : id(ref.texture);
      ref.extra = 0;
    }
  };
  for (auto &event : wire_frame->live) map_event(event);
  for (auto &change : wire_frame->changes) map_event(change.event);
  view->flipbooks = std::move(wire_frame);
  for (const auto &extra : frame->extras) {
    auto entry = extra.second.entry;
    entry.id = extra_ids_.at(extra.first);
    view->state.textures.set(std::move(entry));
    for (const auto &payload : extra.second.payloads) view->payloads.set(payload.first, payload.second);
  }
  if (!frame->extras.empty()) view->names_valid = false;
  return view;
}

std::vector<std::uint8_t> encode(const std::vector<Event> &events, std::uint64_t seq,
                                 std::uint64_t frame, std::uint64_t t_us) {
  std::string json = "{\"type\":\"flipbook\",\"seq\":" + std::to_string(seq) +
      ",\"frame\":" + std::to_string(frame) + ",\"t_us\":" + std::to_string(t_us) + ",\"events\":[";
  for (std::size_t i = 0; i < events.size(); ++i) {
    if (i) json += ',';
    const auto &event = events[i];
    json += event.cancel ? "{\"op\":\"cancel\",\"flipbook_id\":\"" : "{\"op\":\"begin\",\"flipbook_id\":\"";
    json += std::to_string(event.id) + '"';
    if (!event.cancel) {
      json += ",\"item\":" + std::to_string(event.item) +
              ",\"command\":" + std::to_string(event.command) +
              ",\"begin_us\":" + std::to_string(event.begin_us) + ",\"fps\":";
      number(json, event.fps);
      json += event.loop ? ",\"loop\":true,\"frames\":[" : ",\"loop\":false,\"frames\":[";
      for (std::size_t f = 0; f < event.frames.size(); ++f) {
        if (f) json += ',';
        json += '[' + std::to_string(event.frames[f].texture);
        for (const auto &rect : {event.frames[f].source, event.frames[f].destination}) {
          for (float value : rect) {
            json += ',';
            number(json, value);
          }
        }
        json += ']';
      }
      json += ']';
    }
    json += '}';
  }
  json += "],\"blocks\":[]}";
  std::vector<std::uint8_t> bytes;
  bytes.reserve(json.size() + 12);
  u32(bytes, static_cast<std::uint32_t>(json.size() + 8));
  u32(bytes, static_cast<std::uint32_t>(json.size()));
  bytes.insert(bytes.end(), json.begin(), json.end());
  u32(bytes, 0);
  return bytes;
}

}  // namespace grc::rs::flipbooks
