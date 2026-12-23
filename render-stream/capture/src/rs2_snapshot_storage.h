// Shared storage for retained snapshot entries.
#ifndef GRC_RS2_SNAPSHOT_STORAGE_H
#define GRC_RS2_SNAPSHOT_STORAGE_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace grc {
namespace rs2 {

// True when all of `ptr`'s references are the caller's own `own` ones, so it may write the object.
// Another holder's drop is a release on the count; the fence orders its last reads before our writes.
template <typename T>
bool only_holder(const std::shared_ptr<T> &ptr, long own = 1) {
  if (ptr.use_count() != own) {
    return false;
  }
  std::atomic_thread_fence(std::memory_order_acquire);
#if defined(__SANITIZE_THREAD__)
  // ThreadSanitizer does not model fences. An increment of the same count acquires what it released.
  const std::shared_ptr<T> acquired = ptr;
#endif
  return true;
}

// an immutable, shared sequence with std::vector's read interface.
// Copying one copies a pointer, so a published table entry that holds one (MaterialEntry::params,
// and since HC2 ItemState::commands) costs O(1) to snapshot, compare against an unchanged base
// (`shares`) and release. A mutation (push_back, assigning a vector) never touches another holder's
// copy: it copies first unless this holder is the only one. Not synchronised: mutate only a copy no
// other thread can reach (another thread may hold and drop its own copy of the same sequence: the
// sole-holder test pairs with that drop through an acquire fence).
template <typename T>
class SharedVector {
 public:
  using value_type = T;
  using const_iterator = typename std::vector<T>::const_iterator;
  using iterator = const_iterator;
  using size_type = std::size_t;
  // The sequence is never a const object, so its sole holder may write it; readers get it const.
  using Storage = std::vector<T>;

  SharedVector() = default;
  SharedVector(std::vector<T> values)  // NOLINT(google-explicit-constructor): assigned like one
      : data_(values.empty() ? nullptr
                             : std::make_shared<Storage>(std::move(values))) {}
  SharedVector(std::initializer_list<T> values) : SharedVector(std::vector<T>(values)) {}

  const std::vector<T> &vector() const { return data_ != nullptr ? *data_ : empty_vector(); }
  std::size_t size() const { return data_ != nullptr ? data_->size() : 0; }
  std::size_t capacity() const { return data_ != nullptr ? data_->capacity() : 0; }
  bool empty() const { return size() == 0; }
  const T &operator[](std::size_t i) const { return (*data_)[i]; }
  const T &front() const { return data_->front(); }
  const T &back() const { return data_->back(); }
  const_iterator begin() const { return vector().begin(); }
  const_iterator end() const { return vector().end(); }
  // True when both hold the very same sequence (then they are equal without a comparison).
  bool shares(const SharedVector &other) const { return data_ == other.data_; }

  // HC2: by reference, so a large element (a 320-byte Command on every canvas_item_add_* hook) is
  // moved once, not twice.
  void push_back(const T &value) { own().push_back(value); }
  void push_back(T &&value) { own().push_back(std::move(value)); }
  // HC6: a default element built in place (filled by the caller); no move, no temporary.
  T &emplace_back() { return own().emplace_back(); }
  void reserve(std::size_t n) { own().reserve(n); }
  void replace(std::size_t i, T value) { own()[i] = std::move(value); }
  void clear() { data_.reset(); }
  // True when clear_for_rerecord can reuse this holder's storage: it has some and shares it with none.
  bool reusable() const { return data_ != nullptr && sole(); }
  // HC2: empty this holder's sequence for a re-record. A sole holder clears in place and keeps its
  // capacity. A shared sequence (a snapshot or a kept list holds it) is left to its other holders:
  // this one takes `spare` when it is a sequence nobody else holds (its capacity is reused, so a
  // steady re-record allocates nothing), else starts a fresh one sized like the old.
  void clear_for_rerecord(SharedVector *spare = nullptr) {
    if (data_ != nullptr && sole()) {
      data_->clear();
      return;
    }
    if (spare != nullptr && spare->data_ != nullptr && spare->sole()) {
      data_ = std::move(spare->data_);
      data_->clear();
      return;
    }
    if (data_ == nullptr) {
      return;
    }
    const std::size_t n = data_->size();
    auto fresh = std::make_shared<Storage>();
    fresh->reserve(n);
    data_ = std::move(fresh);
  }

 private:
  static const std::vector<T> &empty_vector() {
    static const std::vector<T> kEmpty;
    return kEmpty;
  }
  // True when no other SharedVector holds this sequence.
  bool sole() const { return only_holder(data_); }
  Storage &own() {
    if (data_ == nullptr || !sole()) {
      data_ = data_ != nullptr ? std::make_shared<Storage>(*data_) : std::make_shared<Storage>();
    }
    return *data_;
  }
  static_assert(!std::is_const_v<Storage>);
  std::shared_ptr<Storage> data_;
};

// a table of entries sorted by wire id, held as immutable
// shared entries in chunks of 64 consecutive ids. Copying a table is one refcount bump per chunk;
// a writer replaces one entry by copying its chunk's pointer array (in place while no other table
// holds the chunk). Two tables that share a chunk, or an entry, hold equal values there without a
// comparison (make_patch skips them). The read interface is std::vector's (size, operator[],
// begin/end yielding const T &, front, back, empty), so the readers compile unchanged. Entries are
// keyed by T::id: `set` replaces an entry of the same id (the last one wins, as IdIndex keeps the
// last of a repeated id), and iteration is always ascending by id.
template <typename T>
class SharedTable {
 public:
  static constexpr unsigned kChunkShift = 6;  // 64 ids a chunk
  using value_type = T;
  using size_type = std::size_t;
  using Ptr = std::shared_ptr<const T>;
  struct Chunk {
    std::uint32_t key = 0;     // id >> kChunkShift
    std::vector<Ptr> entries;  // ascending by id, never empty in a table
  };
  using ChunkPtr = std::shared_ptr<const Chunk>;

  class const_iterator {
   public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = T;
    using difference_type = std::ptrdiff_t;
    using pointer = const T *;
    using reference = const T &;
    const_iterator() = default;
    const_iterator(const std::vector<ChunkPtr> *chunks, std::size_t c, std::size_t e)
        : chunks_(chunks), c_(c), e_(e) {}
    const T &operator*() const { return *(*chunks_)[c_]->entries[e_]; }
    const T *operator->() const { return (*chunks_)[c_]->entries[e_].get(); }
    const Ptr &ptr() const { return (*chunks_)[c_]->entries[e_]; }
    const_iterator &operator++() {
      if (++e_ == (*chunks_)[c_]->entries.size()) {
        ++c_;
        e_ = 0;
      }
      return *this;
    }
    const_iterator operator++(int) {
      const_iterator old = *this;
      ++*this;
      return old;
    }
    bool operator==(const const_iterator &o) const { return c_ == o.c_ && e_ == o.e_; }
    bool operator!=(const const_iterator &o) const { return !(*this == o); }

   private:
    const std::vector<ChunkPtr> *chunks_ = nullptr;
    std::size_t c_ = 0;
    std::size_t e_ = 0;
  };
  using iterator = const_iterator;

  SharedTable() = default;
  SharedTable(const std::vector<T> &values) {  // NOLINT(google-explicit-constructor): assigned like one
    for (const T &value : values) {
      set(value);
    }
  }
  SharedTable(std::initializer_list<T> values) {
    for (const T &value : values) {
      set(value);
    }
  }

  std::size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  const_iterator begin() const { return const_iterator(&chunks_, 0, 0); }
  const_iterator end() const { return const_iterator(&chunks_, chunks_.size(), 0); }
  const T &front() const { return *chunks_.front()->entries.front(); }
  const T &back() const { return *chunks_.back()->entries.back(); }
  const T &operator[](std::size_t i) const { return *ptr_at(i); }
  const Ptr &ptr_at(std::size_t i) const {
    // starts_[c] is the index of chunk c's first entry.
    const auto it = std::upper_bound(starts_.begin(), starts_.end(), i);
    const std::size_t c = static_cast<std::size_t>(it - starts_.begin()) - 1;
    return chunks_[c]->entries[i - starts_[c]];
  }
  const std::vector<ChunkPtr> &chunks() const { return chunks_; }
  std::vector<T> vector() const {
    std::vector<T> out;
    out.reserve(size_);
    for (const T &value : *this) {
      out.push_back(value);
    }
    return out;
  }
  // The entry of `id`, null when absent.
  const T *find(std::uint32_t id) const {
    const Ptr *p = find_ptr(id);
    return p != nullptr ? p->get() : nullptr;
  }
  const Ptr *find_ptr(std::uint32_t id) const {
    const std::size_t c = chunk_index(id >> kChunkShift);
    if (c == chunks_.size() || chunks_[c]->key != (id >> kChunkShift)) {
      return nullptr;
    }
    const std::vector<Ptr> &entries = chunks_[c]->entries;
    const auto it = std::lower_bound(entries.begin(), entries.end(), id,
                                     [](const Ptr &p, std::uint32_t key) { return p->id < key; });
    return it != entries.end() && (*it)->id == id ? &*it : nullptr;
  }
  // True when both hold the very same chunk array (then they are equal without a comparison).
  bool shares(const SharedTable &other) const { return chunks_ == other.chunks_; }
  // HC4b: the index of `id`'s entry (as operator[] counts), or size() when absent.
  std::size_t index_of(std::uint32_t id) const {
    const std::size_t c = chunk_index(id >> kChunkShift);
    if (c == chunks_.size() || chunks_[c]->key != (id >> kChunkShift)) {
      return size_;
    }
    const std::vector<Ptr> &entries = chunks_[c]->entries;
    const auto it = std::lower_bound(entries.begin(), entries.end(), id,
                                     [](const Ptr &p, std::uint32_t key) { return p->id < key; });
    if (it == entries.end() || (*it)->id != id) {
      return size_;
    }
    return starts_[c] + static_cast<std::size_t>(it - entries.begin());
  }

  // Writers. Each is copy-on-write of one chunk (in place while no other table holds it).
  void set(Ptr value) {
    const std::uint32_t id = value->id;
    const std::uint32_t key = id >> kChunkShift;
    const std::size_t c = chunk_index(key);
    if (c == chunks_.size() || chunks_[c]->key != key) {
      auto chunk = std::make_shared<Chunk>();
      chunk->key = key;
      chunk->entries.push_back(std::move(value));
      chunks_.insert(chunks_.begin() + static_cast<std::ptrdiff_t>(c), std::move(chunk));
      ++size_;
      restart(c);
      return;
    }
    std::vector<Ptr> &entries = own(c);
    const auto it = std::lower_bound(entries.begin(), entries.end(), id,
                                     [](const Ptr &p, std::uint32_t k) { return p->id < k; });
    if (it != entries.end() && (*it)->id == id) {
      *it = std::move(value);
      return;
    }
    entries.insert(it, std::move(value));
    ++size_;
    restart(c);
  }
  void set(const T &value) { set(std::make_shared<const T>(value)); }
  void set(T &&value) { set(std::make_shared<const T>(std::move(value))); }
  void push_back(const T &value) { set(value); }
  void push_back(T &&value) { set(std::move(value)); }
  void reserve(std::size_t) {}
  bool erase(std::uint32_t id) {
    const std::size_t c = chunk_index(id >> kChunkShift);
    if (c == chunks_.size() || chunks_[c]->key != (id >> kChunkShift)) {
      return false;
    }
    const std::vector<Ptr> &held = chunks_[c]->entries;
    const auto found = std::lower_bound(held.begin(), held.end(), id,
                                        [](const Ptr &p, std::uint32_t k) { return p->id < k; });
    if (found == held.end() || (*found)->id != id) {
      return false;
    }
    const std::size_t at = static_cast<std::size_t>(found - held.begin());
    if (held.size() == 1) {
      chunks_.erase(chunks_.begin() + static_cast<std::ptrdiff_t>(c));
    } else {
      std::vector<Ptr> &entries = own(c);
      entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(at));
    }
    --size_;
    restart(c);
    return true;
  }
  void clear() {
    chunks_.clear();
    starts_.clear();
    size_ = 0;
  }
  // Mutable access to entry i (tests): its chunk and the entry are copied first. Writing a
  // different `id` through it is not supported.
  T &mut(std::size_t i) {
    const auto it = std::upper_bound(starts_.begin(), starts_.end(), i);
    const std::size_t c = static_cast<std::size_t>(it - starts_.begin()) - 1;
    std::vector<Ptr> &entries = own(c);
    Ptr &slot = entries[i - starts_[c]];
    auto copy = std::make_shared<T>(*slot);
    T *raw = copy.get();
    slot = std::move(copy);
    return *raw;
  }
  // HC4b: mutable references to every entry (tests), ascending by id. Every chunk and entry is
  // copied first; writing a different `id` through one is not supported.
  std::vector<std::reference_wrapper<T>> mut_refs() {
    std::vector<std::reference_wrapper<T>> out;
    out.reserve(size_);
    for (std::size_t c = 0; c < chunks_.size(); ++c) {
      for (Ptr &slot : own(c)) {
        auto copy = std::make_shared<T>(*slot);
        T *raw = copy.get();
        slot = std::move(copy);
        out.emplace_back(*raw);
      }
    }
    return out;
  }
  // Applies `fn` to a copy of every entry for which `pred` holds and stores it (its id unchanged).
  template <typename Pred, typename Fn>
  void mutate_if(Pred pred, Fn fn) {
    for (std::size_t c = 0; c < chunks_.size(); ++c) {
      bool any = false;
      for (const Ptr &p : chunks_[c]->entries) {
        if (pred(static_cast<const T &>(*p))) {
          any = true;
          break;
        }
      }
      if (!any) {
        continue;
      }
      for (Ptr &slot : own(c)) {
        if (pred(static_cast<const T &>(*slot))) {
          auto copy = std::make_shared<T>(*slot);
          fn(*copy);
          slot = std::move(copy);
        }
      }
    }
  }
  template <typename Fn>
  void mutate_each(Fn fn) {
    mutate_if([](const T &) { return true; }, fn);
  }
  template <typename Pred>
  void erase_if(Pred pred) {
    std::vector<std::uint32_t> ids;
    for (const T &value : *this) {
      if (pred(value)) {
        ids.push_back(value.id);
      }
    }
    for (std::uint32_t id : ids) {
      erase(id);
    }
  }

 private:
  std::size_t chunk_index(std::uint32_t key) const {
    const auto it = std::lower_bound(chunks_.begin(), chunks_.end(), key,
                                     [](const ChunkPtr &c, std::uint32_t k) { return c->key < k; });
    return static_cast<std::size_t>(it - chunks_.begin());
  }
  // A writable chunk c: copied first when another table still holds it.
  std::vector<Ptr> &own(std::size_t c) {
    if (!only_holder(chunks_[c])) {
      chunks_[c] = std::make_shared<Chunk>(*chunks_[c]);  // not a const object: written below
    }
    return const_cast<Chunk &>(*chunks_[c]).entries;
  }
  // Recomputes the chunk start indexes from chunk c on (after an insert or an erase).
  void restart(std::size_t c) {
    starts_.resize(chunks_.size());
    std::size_t at = c == 0 ? 0 : starts_[c - 1] + chunks_[c - 1]->entries.size();
    for (std::size_t i = c; i < chunks_.size(); ++i) {
      starts_[i] = at;
      at += chunks_[i]->entries.size();
    }
  }
  std::vector<ChunkPtr> chunks_;
  std::vector<std::size_t> starts_;
  std::size_t size_ = 0;
};

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS2_SNAPSHOT_STORAGE_H
