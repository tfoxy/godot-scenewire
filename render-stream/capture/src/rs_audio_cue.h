#ifndef GRC_RS_AUDIO_CUE_H
#define GRC_RS_AUDIO_CUE_H
#include "grc_audio_cue.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
namespace grc::audio {
inline constexpr std::size_t cue_ring_slots = 1024, cue_group_slots = 64, cue_group_bytes = 64;
// Loops running at once, over all groups.
inline constexpr std::size_t cue_loop_slots = 128;
struct CueRecord {
  std::uint64_t t_us = 0, epoch = 0;
  std::array<std::uint8_t, 16> key_id{};
  std::uint32_t kind = 0; // 0: group update, 1..4: cue
  float pitch = 1, volume = 1;
  std::uint16_t key_len = 0, group_len = 0;
  bool snapshot = false;
  std::array<char, 512> key{};
  std::array<char, cue_group_bytes> group{};
};
// Single consumer; producers reserve a position before publishing its sequence.
// A delayed producer cannot be overtaken by the consumer or another producer.
class CueRing {
 public:
  CueRing();
  bool push(const CueRecord &record);
  bool pop(CueRecord &record, std::uint64_t *position = nullptr);
  std::uint64_t written() const { return write_.load(std::memory_order_relaxed); }
  std::uint64_t high_water() const { return high_water_.load(std::memory_order_relaxed); }
 private:
  struct alignas(64) Slot { std::atomic<std::uint64_t> sequence{0}; CueRecord record; };
  static_assert(sizeof(Slot) == 640);
  std::array<Slot, cue_ring_slots> slots_;
  alignas(64) std::atomic<std::uint64_t> write_{0};
  alignas(64) std::atomic<std::uint64_t> read_{0};
  std::atomic<std::uint64_t> high_water_{0};
};
class CueIngress {
 public:
  using Wake = void (*)(void *);
  void bind(void *self, Wake wake);
  void unbind();
  void connections(bool open);
  int cue(std::uint32_t kind, const std::uint8_t *id, const char *key, std::size_t key_len,
      const char *group, std::size_t group_len, std::uint64_t t_us, float pitch, float volume);
  int groups(const grc_audio_gain *gains, std::size_t n, int snapshot);
  // `position` is the record's place in the ring, to compare with running_loops().
  bool pop(CueRecord &record, std::uint64_t *position = nullptr);
  // What a listener that joins now is told: a loop-start for each running loop whose group is not
  // at gain 0, appended to `out` (reserve cue_loop_slots). Returns the ring position: a loop cue
  // popped from before it is already part of this answer.
  std::uint64_t running_loops(std::vector<CueRecord> &out) const;
  bool overflow(); // consumes the overflow and disables producers atomically
  std::string group_snapshot() const;
  std::uint64_t high_water() const { return ring_.high_water(); }
  std::uint64_t dropped_zero_gain() const { return dropped_zero_gain_.load(std::memory_order_relaxed); }
  std::uint64_t groups_full() const { return groups_full_.load(std::memory_order_relaxed); }
  std::uint64_t groups_refused() const { return groups_refused_.load(std::memory_order_relaxed); }
  std::uint64_t loops_full() const { return loops_full_.load(std::memory_order_relaxed); }
 private:
  struct Group { std::array<char, cue_group_bytes> name{}; std::size_t len = 0; float gain = 1; };
  // A group a loop cue has named. `cued`: since the arm, so its lanes follow its loops.
  struct LoopGroup { std::array<char, cue_group_bytes> name{}; std::size_t len = 0; bool cued = false; };
  struct Loop {
    std::array<std::uint8_t, 16> key_id{};
    std::uint16_t key_len = 0, group = 0;  // group indexes loop_groups_
    std::array<char, 512> key{};
  };
  bool enqueue(CueRecord record); // mu_ held: lifecycle and wake callback are protected
  // All mu_ held.
  bool muted(const char *group, std::size_t len) const;
  std::size_t loop_group(const char *name, std::size_t len) const;  // loop_group_count_ if unknown
  void track(const CueRecord &record);
  CueRecord loop_start(const Loop &loop, std::uint64_t t_us) const;
  bool reopen(const char *group, std::size_t len);
  mutable std::mutex mu_;
  std::array<Group, cue_group_slots> groups_{};
  std::size_t group_count_ = 0;
  std::array<LoopGroup, cue_group_slots> loop_groups_{};
  std::array<Loop, cue_loop_slots> loops_{};
  std::size_t loop_group_count_ = 0, loop_count_ = 0;
  void *self_ = nullptr;
  Wake wake_ = nullptr;
  bool open_ = false;
  std::uint64_t epoch_ = 0;
  CueRing ring_;
  std::atomic<bool> overflow_{false};
  std::atomic<std::uint64_t> groups_full_{0}, groups_refused_{0}, dropped_zero_gain_{0},
      loops_full_{0};
};
// The storage is allocated when the producer takes the table, or at the first grant if that comes
// first, so that loops started before the first arm are known. It is retained until library unload:
// a producer that loaded the dormant gate before teardown must never see freed memory.
CueIngress &grant_cues();
bool cue_attached();
int cue_key_id(const char *key, std::size_t len, std::uint8_t *out);
// The current arm's audio track credential, behind the ABI 2 `credential` entry. Fixed storage
// under a lock: set, clear and the ABI read never allocate. Set fails (and clears) when either
// value exceeds cue_credential_bytes.
inline constexpr std::size_t cue_credential_bytes = 128;
bool cue_credential_set(const char *view_token, std::size_t view_len, const char *credential,
                        std::size_t credential_len);
void cue_credential_clear();
int cue_credential(const char *view_token, std::size_t len, char *out, std::size_t cap);
std::string cue_text(const CueRecord &record);
std::string fmod_snapshot(const std::string &bankset, const std::string &groups,
                          const std::string &lanes);
} // namespace grc::audio
#endif
