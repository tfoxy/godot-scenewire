// Preserve the drawing inputs of one-shot viewports in outgoing snapshots.
#ifndef GRC_RS_ONCE_HOLD_H
#define GRC_RS_ONCE_HOLD_H

#include "rs_captured.h"

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>

namespace grc::rs {

enum class OnceTable { Canvas, Item, Light, Viewport, Texture, Mesh, Skeleton, Multimesh, Material, Shader, Count };

class OnceHold {
 public:
  using Id = std::uint32_t;
  using Allocate = std::function<Id(OnceTable)>;
  using IdCounts = std::array<Id, static_cast<std::size_t>(OnceTable::Count)>;

  struct Counters {
    std::uint64_t drawings = 0;
    std::uint64_t engaged = 0;
    std::uint64_t released = 0;
    std::uint64_t given_up = 0;
  };

  // The input is the unprojected picture of this callback. Allocations must come from
  // the same ID sources as the mirror's live entries.
  void project(rs2::Snapshot &state, const Allocate &allocate);
  // Before an idle callback can return, record whether a drawing is due and trim
  // the previous drawing. The mirror supplies just its real viewport rows.
  bool prepare(const std::vector<rs2::ViewportEntry> &viewports);
  // Upper bound on new aliases in this callback, after prepare has trimmed drawings.
  IdCounts reservation_counts() const;
  using Resolve = std::function<void(Captured &)>;
  bool project(Captured &captured, const Allocate &allocate, const Resolve &resolve);
  std::vector<const Captured *> retained() const;
  bool reads_time() const { return reads_time_; }
  void clear();
  bool engaged() const;
  bool empty() const { return tracks_.empty(); }
  const Counters &counters() const { return counters_; }
  std::uint64_t budget_generation() const { return budget_generation_; }
  const std::set<Id> &particles() const { return particles_; }
  void give_up();

 private:
  using IdMap = std::map<Id, Id>;
  using IdMaps = std::array<IdMap, static_cast<std::size_t>(OnceTable::Count)>;

  struct Track {
    std::uint64_t honoured = 0;
    // Shared by all viewports drawn in a callback. Only trim once a drawing has stopped.
    std::shared_ptr<const Captured> drawing;
    std::optional<Captured> reached;
    std::vector<Id> drawing_order;
    bool engaged = false;
    IdMaps ids;
    rs2::Snapshot previous_copy;
  };

  void release(Track &track);
  void apply(Id holder, Track &track, Captured &captured, const Allocate &allocate);
  void project_copy(Id holder, Track &track, Captured &captured, const Allocate &allocate);
  std::vector<Id> drawn_;
  bool reads_time_ = false;

  std::map<Id, Track> tracks_;
  std::set<Id> particles_;
  Counters counters_;
  std::uint64_t budget_generation_ = 0;
};

}  // namespace grc::rs
#endif
