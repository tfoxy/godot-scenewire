#pragma once

#include "rs_captured.h"
#include "rs_capture_api.h"

#include <functional>
#include <map>
#include <set>

namespace grc::rs::flipbooks {

constexpr std::size_t kMaxFrames = 64;

struct FrameRequest {
  void *texture = nullptr;
  std::optional<rs2::Rect4> destination{};
};

struct Request {
  std::int64_t id = 0;
  std::uint64_t object = 0;
  std::optional<std::uint64_t> started_us;
  double fps = 0;
  bool loop = false;
  // Borrowed Godot objects, valid only for the duration of the method call.
  std::vector<FrameRequest> frames;
};

struct Target {
  std::uint32_t item = 0;
  std::uint32_t command = 0;
  std::optional<std::uint64_t> content;
  rs2::Rect4 destination{};
};

struct Source {
  std::uint64_t rid = 0;
  rs2::Rect4 rect{};
  std::int32_t width = 0, height = 0;
  // The caller owns the page. Resolve its instance ID only on the main thread.
  std::uint64_t instance = 0;
  std::optional<rs2::Rect4> destination{};
};

// Atlas layers in page-to-frame order. Both rectangles are in the layer's local pixels.
struct AtlasRegion {
  rs2::Rect4 region;
  rs2::Rect4 margin;
};
std::string frame_rects(std::int32_t width, std::int32_t height, const std::vector<AtlasRegion> &,
                        rs2::Rect4 &source, std::optional<rs2::Rect4> &destination);

struct Image {
  rs2::TextureEntry entry;
  PayloadMap payloads;
};

// A worker may still be producing the body. The initial image can be delivery-pending;
// poll returns the completed, newer entry once ready. Only the host owns the poll.
using PollImage = std::function<std::optional<Image>()>;
struct ImageRead {
  Image image;
  PollImage poll;
};

using ResolveTarget = std::function<std::string(std::uint64_t, Target &)>;
using ResolveSource = std::function<std::string(const FrameRequest &, Source &)>;
using SourceAlive = std::function<bool(const Source &)>;
using TextureId = std::function<std::uint32_t(std::uint64_t)>;
using ReadImage = std::function<ImageRead(const Source &)>;

struct FrameRef {
  std::uint32_t texture = 0;  // ordinary source id before projection, wire id after
  rs2::Rect4 source{};
  rs2::Rect4 destination{};
  std::uint64_t extra = 0;    // supplemental RID, only before projection
};
struct Event {
  std::int64_t id = 0;
  bool cancel = false;
  std::uint32_t item = 0, command = 0;
  std::uint64_t begin_us = 0;
  double fps = 0;
  bool loop = false;
  std::vector<FrameRef> frames;
};

struct Change {
  std::uint64_t serial = 0;
  Event event;
};

// Immutable, engine-free view of an observed capture frame (including when hold-back delays it).
struct Frame {
  std::uint64_t serial = 0;
  std::vector<Event> live;
  std::vector<Change> changes;
  std::map<std::uint64_t, Image> extras;
};

class Host {
 public:
  void begin(const Request &, std::uint64_t now, const ResolveTarget &, const ResolveSource &,
             const SourceAlive &);
  void retire_idle(const ResolveTarget &, const SourceAlive &);
  void reject_begin(const std::string &reason);
  void cancel(std::optional<std::int64_t>, const ResolveTarget &, const SourceAlive &);
  bool needs_binding() const { return !bindings_.empty(); }
  void bind_pending(std::uint64_t time, const ResolveTarget &);

  std::uint64_t grant(std::uint32_t connection);
  void leave(std::uint32_t connection);
  bool on() const { return !viewers_.empty(); }
  std::uint64_t grant_epoch() const { return grant_epoch_; }
  std::shared_ptr<const Frame> sample(const Captured &, std::uint64_t time, const TextureId &,
                                      const ReadImage &, const SourceAlive &);
  std::vector<Event> take(std::uint32_t connection, const Frame &, bool full);
  void sent(bool full);
  capture::Value::Object state() const;

  // Project only a granted, ready capture. Other viewers and the file publisher use the
  // original capture. IDs introduced by the view obey the normal texture high-water rule.
  std::shared_ptr<const Captured> project(const Captured &);

 private:
  struct Book {
    std::uint64_t object = 0;
    Target target;
    Event event;
    std::vector<Source> sources;
    bool awaiting_snapshot = false;
    bool implicit_start = false;
  };
  struct Pending {
    std::uint64_t serial;
    std::shared_ptr<Book> begin;
    std::int64_t id;
  };
  struct Viewer {
    std::uint64_t cursor;
    bool needs_full = true;
  };
  static bool bind(Book &, Target, std::uint64_t time);
  void queue(std::int64_t id, std::shared_ptr<Book> begin = {});
  void prune_changes();
  std::uint32_t wire_texture(std::uint32_t source) const;

  std::map<std::int64_t, std::shared_ptr<Book>> live_;
  std::map<std::uint32_t, Viewer> viewers_;
  std::set<std::int64_t> bindings_;
  std::vector<Pending> pending_;
  std::map<std::uint64_t, ImageRead> images_;
  std::uint64_t serial_ = 0, grant_epoch_ = 0, cohort_epoch_ = 0;
  std::map<std::string, std::uint64_t> drops_;
  std::uint64_t begins_ = 0, begins_dropped_ = 0, cancels_ = 0, cancels_dropped_ = 0;
  std::uint64_t replaced_ = 0, retired_ = 0, records_ = 0, replays_ = 0;
  std::uint64_t sampled_ = 0, texture_reads_ = 0;
  std::uint32_t ordinary_max_ = 0;
  std::uint32_t wire_max_ = 0;
  std::map<std::uint64_t, std::uint32_t> extra_ids_;
  // Ordinary ids keep their original values until the first supplemental entry.
  // Each breakpoint adds its offset to ordinary ids strictly above its key.
  std::map<std::uint32_t, std::uint32_t> offsets_;
  rs2::Snapshot projection_source_;
  rs2::Snapshot projection_tables_;
};

inline std::optional<std::uint32_t> command_index(const rs2::ItemState &item) {
  std::optional<std::uint32_t> found;
  for (std::size_t i = 0; i < item.commands.size(); ++i) {
    const auto kind = item.commands[i].kind;
    if (kind == rs2::CommandKind::AddTextureRect || kind == rs2::CommandKind::AddTextureRectRegion) {
      if (found) return {};
      found = static_cast<std::uint32_t>(i);
    }
  }
  return found;
}
std::vector<std::uint8_t> encode(const std::vector<Event> &, std::uint64_t seq,
                                 std::uint64_t frame, std::uint64_t t_us);

}  // namespace grc::rs::flipbooks
