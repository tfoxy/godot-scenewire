// The storage of draw command lists that nothing publishes any more, kept for the next re-record.
#ifndef GRC_RS_COMMAND_POOL_H
#define GRC_RS_COMMAND_POOL_H

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>

#include "rs2_snapshot_canvas.h"

namespace grc::rs {

// What one allocation of `bytes` takes from the heap at most: a header, then rounding up to a block size.
// Allocators keep as few as four sizes from one power of two to the next.
inline std::size_t heap_block_bytes(std::size_t bytes) {
  if (bytes == 0) return 0;
  const std::size_t needed = std::max<std::size_t>(32, bytes + 8);
  const std::size_t step = std::max<std::size_t>(16, std::bit_floor(needed - 1) / 4);
  return (needed + step - 1) / step * step;
}

// What a list allocates: its commands by capacity, and the geometry and name inside each of them.
inline std::size_t command_list_bytes(const rs2::SharedVector<rs2::Command> &list) {
  static const std::size_t kInlineName = std::string().capacity();
  std::size_t bytes = heap_block_bytes(list.capacity() * sizeof(rs2::Command));
  for (const rs2::Command &c : list) {
    bytes += heap_block_bytes(c.points.capacity() * sizeof(rs2::Point2)) +
             heap_block_bytes(c.colors.capacity() * sizeof(rs2::Color4)) +
             heap_block_bytes(c.uvs.capacity() * sizeof(rs2::Point2)) +
             heap_block_bytes(c.indices.capacity() * sizeof(std::int32_t)) +
             (c.name.capacity() > kInlineName ? heap_block_bytes(c.name.capacity() + 1) : 0);
  }
  return bytes;
}

// One pool serves every item, so its bound is the bound of the whole mirror. A list a snapshot still
// holds counts in full: once that snapshot is gone, the pool alone keeps the list alive.
// Only a list that fills its storage is kept, and only an item that would allocate exactly that much
// gets it, so an item never holds more than a fresh list would. Guarded by the mirror's lock.
class CommandPool {
 public:
  static constexpr std::size_t kMaxBytes = 464u << 10;
  static constexpr std::uint64_t kStaleAfter = 8;

  // `unshared`: no snapshot has ever seen the list. It is emptied here, geometry included, so the
  // hook that takes it finds nothing to destroy.
  void put(rs2::SharedVector<rs2::Command> list, bool unshared) {
    const std::size_t capacity = list.capacity();
    if (capacity == 0 || capacity != list.size() ||
        capacity > kMaxBytes / 2 / sizeof(rs2::Command)) {
      return;
    }
    if (unshared) {
      list.clear_for_rerecord();
    }
    const std::size_t bytes = command_list_bytes(list) + kEntryBytes;
    if (bytes > kMaxBytes / 2) {
      return;  // one list must not push out all the others
    }
    // A full pool turns the newcomer away: the lists already in it are free sooner. Only those that
    // found no use for some publications make room.
    for (std::deque<Entry> *lists : {&free_, &held_}) {
      while (bytes_ + bytes > kMaxBytes && !lists->empty() &&
             publication_ - lists->front().publication > kStaleAfter) {
        remove(lists, 0);
      }
    }
    if (bytes_ + bytes > kMaxBytes) {
      return;
    }
    bytes_ += bytes;
    (unshared ? free_ : held_).push_back({std::move(list), capacity, bytes, publication_});
  }

  void next_publication() { ++publication_; }

  // A list of exactly `count` commands' storage that nobody else holds, or an empty one.
  rs2::SharedVector<rs2::Command> take(std::size_t count) {
    for (std::size_t i = 0; i < free_.size(); ++i) {
      if (free_[i].capacity == count) {
        return remove(&free_, i);
      }
    }
    // Oldest first: the list whose snapshots are most likely gone.
    for (std::size_t i = 0, tries = 0; i < held_.size() && tries < 8; ++i) {
      if (held_[i].capacity == count) {
        if (held_[i].list.reusable()) {
          return remove(&held_, i);
        }
        ++tries;
      }
    }
    return {};
  }

  void clear() { *this = CommandPool(); }

  // Counted again from the lists themselves.
  std::size_t retained_bytes() const {
    std::size_t bytes = 0;
    for (const std::deque<Entry> *lists : {&free_, &held_}) {
      for (const Entry &entry : *lists) {
        bytes += command_list_bytes(entry.list) + kEntryBytes;
      }
    }
    return bytes;
  }

 private:
  struct Entry {
    rs2::SharedVector<rs2::Command> list;
    std::size_t capacity, bytes;
    std::uint64_t publication;  // when it came in
  };
  // The entry, the vector's own header and the allocator's and the reference count's share.
  static constexpr std::size_t kEntryBytes = sizeof(Entry) + 64;

  rs2::SharedVector<rs2::Command> remove(std::deque<Entry> *from, std::size_t at) {
    bytes_ -= (*from)[at].bytes;
    rs2::SharedVector<rs2::Command> list = std::move((*from)[at].list);
    if (at == 0) {
      from->pop_front();
    } else {
      from->erase(from->begin() + static_cast<std::ptrdiff_t>(at));
    }
    return list;
  }

  std::deque<Entry> free_;  // never published
  std::deque<Entry> held_;  // published once: snapshots may hold them
  std::size_t bytes_ = 0;
  std::uint64_t publication_ = 0;
};

}  // namespace grc::rs

#endif  // GRC_RS_COMMAND_POOL_H
