#include "rs_live.h"

#if SCENEWIRE_DEV_PATHS
#include "rs_latency_probe.h"
#endif

#include "rs_platform.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "report.h"
#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_publish.h"
#include "rs_records.h"
#include "rs_ws.h"
#include "rs_payload_rest.h"
#include "rs_live_internal.h"

namespace grc {
namespace rs2 {

namespace {

// The meta's leading fields, exactly as encode_transaction writes them (rs2_codec.cpp), up to
// (not including) `,"status":`.
std::string tx_prefix(const TxMeta &meta, bool full) {
  std::string m = "{\"type\":\"transaction\",\"seq\":" + std::to_string(meta.seq) +
                  ",\"frame\":" + std::to_string(meta.frame) +
                  (meta.t_us ? ",\"t_us\":" + std::to_string(*meta.t_us) : std::string()) +
                  ",\"encoding\":\"" +
                  to_wire(full ? Encoding::Full : Encoding::Patch) + "\",\"base_seq\":" +
                  (full ? std::string("null") : std::to_string(meta.base_seq));
  return m;
}

void put_u32le(std::vector<std::uint8_t> &out, std::size_t at, std::uint32_t v) {
  out[at] = static_cast<std::uint8_t>(v);
  out[at + 1] = static_cast<std::uint8_t>(v >> 8);
  out[at + 2] = static_cast<std::uint8_t>(v >> 16);
  out[at + 3] = static_cast<std::uint8_t>(v >> 24);
}

std::uint32_t get_u32le(const std::vector<std::uint8_t> &b, std::size_t at) {
  return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8) |
         (static_cast<std::uint32_t>(b[at + 2]) << 16) |
         (static_cast<std::uint32_t>(b[at + 3]) << 24);
}

// `shared`'s record (u32 body length, u32 meta length, meta, blocks) with its meta prefix replaced
// by `meta`'s. False when the record does not start with the prefix its own meta implies (the
// caller then forms and encodes the transaction itself, so the bytes are never wrong).
bool restamp(const std::vector<std::uint8_t> &src, const TxMeta &src_meta, const TxMeta &meta,
             bool full, std::vector<std::uint8_t> *out) {
  if (src_meta.rigid3d != meta.rigid3d) return false;
  const std::string old_prefix = tx_prefix(src_meta, full);
  if (src.size() < 8 + old_prefix.size() ||
      std::memcmp(src.data() + 8, old_prefix.data(), old_prefix.size()) != 0) {
    return false;
  }
  static const char kStatus[] = ",\"status\":";
  if (src.size() < 8 + old_prefix.size() + sizeof(kStatus) - 1 ||
      std::memcmp(src.data() + 8 + old_prefix.size(), kStatus, sizeof(kStatus) - 1) != 0) {
    return false;
  }
  const std::string prefix = tx_prefix(meta, full);
  const std::uint32_t body = get_u32le(src, 0);
  const std::uint32_t meta_len = get_u32le(src, 4);
  if (static_cast<std::size_t>(body) + 4 != src.size() || meta_len < old_prefix.size()) {
    return false;
  }
  out->clear();
  out->reserve(src.size() + prefix.size() - old_prefix.size());
  out->resize(8);
  put_u32le(*out, 0, static_cast<std::uint32_t>(body - old_prefix.size() + prefix.size()));
  put_u32le(*out, 4, static_cast<std::uint32_t>(meta_len - old_prefix.size() + prefix.size()));
  out->insert(out->end(), prefix.begin(), prefix.end());
  out->insert(out->end(), src.begin() + 8 + static_cast<std::ptrdiff_t>(old_prefix.size()),
              src.end());
  return true;
}

}  // namespace

const Hub::InlineRecords &Hub::inline_records(
    const std::shared_ptr<const rs::Captured> &base,
    const std::shared_ptr<const rs::Captured> &target) {
  for (const auto &r : memo_->inline_plans) {
    if (r->base == base && r->target == target) {
      return *r;
    }
  }
  InlinePolicy policy;
  policy.inline_max_bytes = template_.resources.inline_max_bytes;
  auto r = std::make_unique<InlineRecords>();
  r->base = base;
  r->target = target;
  // HC4b: over the entries base and target do not share (rs_records.h).
  rs::RecordPlan plan = rs::plan_v11_records(base.get(), *target, policy);
  r->records = std::move(plan.records);
  r->inline_count = plan.inline_count;
  memo_->inline_plans.push_back(std::move(r));
  return *memo_->inline_plans.back();
}

std::shared_ptr<const std::vector<std::uint8_t>> Hub::coded_plain(
    std::uint64_t *coded_shared, std::uint64_t *coding_ns,
    const std::vector<std::uint8_t> &message, const std::string &memo_key) {
  // HC5: a non-empty memo_key reads the job runner's memo, so only a job passes one.
  if (!memo_key.empty()) {
    const auto found = memo_->records_coded.find(memo_key);
    if (found != memo_->records_coded.end()) {
      ++*coded_shared;
      return found->second;
    }
  }
  const std::uint64_t t0 = monotonic_ns();
  auto out = std::make_shared<std::vector<std::uint8_t>>();
  const bool ok = rs::live_coding::encode_plain(message.data(), message.size(), out.get());
  *coding_ns = saturating_add(*coding_ns, monotonic_ns() - t0);
  if (!ok) {
    return nullptr;
  }
  if (!memo_key.empty()) {
    memo_->records_coded[memo_key] = out;
  }
  return out;
}

namespace {

bool same_bytes(const std::shared_ptr<const std::vector<std::uint8_t>> &a,
                const std::shared_ptr<const std::vector<std::uint8_t>> &b) {
  if (a == b) {
    return true;
  }
  if (a == nullptr || b == nullptr || a->size() != b->size()) {
    return false;
  }
  return std::memcmp(a->data(), b->data(), a->size()) == 0;
}

}  // namespace

std::shared_ptr<const std::vector<std::uint8_t>> Hub::form_coded_tx(
    Job &job, const std::shared_ptr<const std::vector<std::uint8_t>> &message) {
  using rs::live_coding::Coding;
  FormState &f = *job.form;
  Counters &o = job.out;
  const std::uint64_t seq = job.meta.seq;
  const std::uint64_t frame = job.frame;
#if SCENEWIRE_DEV_PATHS
  const std::uint64_t now_ns = job.now_ns;
#endif
  const std::shared_ptr<const std::vector<std::uint8_t>> base =
      f.coding == Coding::ZstdBase ? f.last_tx : nullptr;
  // The base this patch names: the last transaction formed on the connection (its seq).
  const std::uint64_t base_seq = base != nullptr ? job.meta.base_seq : 0;
  if (base != nullptr) {
    ++o.coded_prefixed;
  }
  const bool sabotage = base != nullptr && config_.coding_wrong_prefix_frame != 0 &&
                        !wrong_prefix_done_ && frame >= config_.coding_wrong_prefix_frame;
  if (!sabotage) {
    for (const auto &m : memo_->coded) {
      if (m->seq == seq && m->base_seq == base_seq && same_bytes(m->target, message) &&
          same_bytes(m->base, base)) {
        ++o.coded_shared;
        return m->coded;
      }
    }
  }
  const std::uint64_t t0 = monotonic_ns();
  auto out = std::make_shared<std::vector<std::uint8_t>>();
  bool ok = rs::live_coding::encode_transaction(
      message->data(), message->size(), seq, base != nullptr ? base->data() : nullptr,
      base != nullptr ? base->size() : 0, base_seq, out.get());
  if (ok && sabotage) {
    // coding-wrong-prefix: the base plus one byte shifts every match into the prefix. Kept only
    // when it really decodes differently against the true base (else the next one is tried).
    std::vector<std::uint8_t> wrong(*base);
    wrong.push_back(0);
    auto bad = std::make_shared<std::vector<std::uint8_t>>();
    std::vector<std::uint8_t> decoded;
    std::uint64_t got_seq = 0;
    std::uint64_t got_base = 0;
    std::string error;
    if (rs::live_coding::encode_transaction(message->data(), message->size(), seq, wrong.data(),
                                            wrong.size(), base_seq, bad.get()) &&
        (!rs::live_coding::decode(bad->data(), bad->size(), base.get(), &decoded, &got_seq,
                                  &got_base, &error) ||
         decoded != *message)) {
      out = bad;
      wrong_prefix_done_ = true;
      o.wrong_prefix_seq = seq;
#if SCENEWIRE_DEV_PATHS
      job.lines.push_back(Line()
                              .num("frame", frame)
                              .num("t_us", now_ns / 1000)
                              .str("event", "sabotage")
                              .str("kind", "coding-wrong-prefix")
                              .num("seq", seq)
                              .num("base_seq", base_seq)
                              .take());
#endif
    }
  }
  o.coding_ns = saturating_add(o.coding_ns, monotonic_ns() - t0);
  if (!ok) {
    return nullptr;
  }
  if (!sabotage) {
    auto m = std::make_unique<CodedTx>();
    m->base = base;
    m->target = message;
    m->seq = seq;
    m->base_seq = base_seq;
    m->coded = out;
    memo_->coded.push_back(std::move(m));
  }
  return out;
}

namespace {
// W13f: `spare` back as writable storage when its last holder is `spare` itself, else a fresh one.
template <class T>
std::shared_ptr<T> reuse_or_make(std::shared_ptr<const T> *spare) {
  std::shared_ptr<const T> held = std::move(*spare);
  if (held != nullptr && held.use_count() == 1) {
    // The other holders may have let go on the main thread: see their writes first.
    std::atomic_thread_fence(std::memory_order_acquire);
    return std::const_pointer_cast<T>(std::move(held));
  }
  return std::make_shared<T>();
}
}  // namespace

void Hub::send_transaction(Conn &c, const std::shared_ptr<const rs::Captured> &target,
                           std::uint64_t frame, std::uint64_t now_ns, std::uint64_t epoch,
                           std::uint64_t snapshot_ns, bool first, [[maybe_unused]] std::uint64_t capture_ns,
                           std::uint64_t stale_from) {
  const rs::Captured &snapshot = *target;
  // Credit and pacing follow the delivery callback. A delayed picture and
  // its associated records must instead identify the original snapshot.
  // A resync still needs a strictly newer frame, even for a full send.
  // A coalescing test may substitute a held target after the callback's gate.
  if (c.rigid3d && !eligible_world(c, snapshot)) return;
  if ((config_.capture_selected || c.rigid3d) && c.base &&
      snapshot.state.frame <= c.base->state.frame) return;
  Job &job = batch_job(c);
  job.frame = frame;
  job.now_ns = now_ns;
  job.max_message_bytes = c.s.max_message_bytes;
  job.has_tx = true;
  job.target = target;
  job.snapshot_ns = snapshot_ns;
  job.stale_from = stale_from;
  job.reorder = config_.reorder_frame != 0 && frame >= config_.reorder_frame;
  // Send the target's newly named inline resources before its transaction. The keep-carried
  // sabotage deliberately tracks each hash for the lifetime of the connection.
  const std::shared_ptr<const rs::Captured> record_base = c.has_base ? c.base : nullptr;
  if (c.keep_carried != nullptr) {
    const std::vector<PayloadName> kept = c.keep_carried->next(
        record_base != nullptr ? &record_base->state : nullptr, snapshot.state);
    for (const PayloadName &name : kept) {
      job.given.push_back(name.hash);
    }
    c.carried_count = c.keep_carried->carried_count();
  } else {
    job.plan_inline = true;
    job.record_base = record_base;
  }
  TxMeta &meta = job.meta;
  meta.version = ProtocolVersion::V24;
  meta.seq = c.next_seq;
  meta.rigid3d = c.rigid3d;
  meta.frame = (config_.capture_selected || c.rigid3d) ? snapshot.state.frame : frame;
  if (c.client_tweens && snapshot.tweens) {
    meta.t_us = snapshot.tweens->t_us;
    job.tweens = tweens_.take(c.s.connection, *snapshot.tweens);
  } else if (c.flipbook_grant_epoch) {
    meta.t_us = snapshot.flipbook_time_us;
  }
  meta.base_seq = c.base_seq;
  // PM1 sabotage perturb-instance: a function of the frame, so lockstep viewers still share.
  meta.perturb_instance = config_.perturb_instance_frame != 0 &&
                          frame >= config_.perturb_instance_frame;
  // PM5 sabotage perturb-seed, likewise (a /12 connection only).
  meta.perturb_seed = config_.perturb_seed_frame != 0 &&
                      frame >= config_.perturb_seed_frame;
  const bool full = !c.has_base || c.resync;
  job.full = full;
  withdraw_hints(c, job, full ? nullptr : &c.base->state.textures, snapshot.state.textures);
  if (c.flipbook_grant_epoch && (snapshot.flipbooks || full)) {
    static const rs::flipbooks::Frame empty;
    job.flipbooks = flipbooks_.take(c.s.connection, snapshot.flipbooks ? *snapshot.flipbooks : empty, full);
  }
  job.tx_base = full ? nullptr : c.base;
  const bool drop = !first && config_.drop_message_frame != 0 && !drop_done_ &&
                    frame >= config_.drop_message_frame;
  job.drop = drop;
  job.send = !drop;
  job.meta_grant = c.meta_grant;  // TAG1
  if (c.echo != nullptr && !c.echo->entries.empty()) {
    // render-stream.md "Input echo": the tags delivered before the target was captured. A target
    // captured earlier (held or stale) does not gain later deliveries. Unacknowledged tags repeat
    // on every eligible transaction; per-viewer bytes, so the shared transaction is untouched.
    InputEchoRecord record;
    std::vector<InputEcho::Entry *> carried;
    for (InputEcho::Entry &entry : c.echo->entries) {
      if (entry.after_frame < snapshot.state.frame) carried.push_back(&entry);
    }
    std::sort(carried.begin(), carried.end(),
              [](const InputEcho::Entry *a, const InputEcho::Entry *b) { return a->seq < b->seq; });
    for (InputEcho::Entry *entry : carried) {
      record.ids.push_back(entry->seq);
      if (entry->verified) record.verified_ids.push_back(entry->seq);
      if (!drop && entry->carried_seq == 0) entry->carried_seq = meta.seq;
    }
    if (!record.ids.empty()) {
      record.seq_txn = meta.seq;
      record.frame = meta.frame;
      record.run = c.echo->run;
      job.echo = std::move(record);
    }
  }

  const std::uint64_t seq = meta.seq;
  const bool had_credit = c.credit;
  job.had_credit = had_credit;
  if (c.window_slots > 1 && c.has_base &&
      std::find(c.window.begin(), c.window.end(), c.base_seq) != c.window.end()) {
    // G7q: the last sent is still in flight, so its payloads stay pinned past this send.
    c.window_payloads[c.base_seq] = std::move(c.base);
  }
  c.base = target;
  c.base_seq = seq;
  c.has_base = true;
  c.resync = false;
  ++c.next_seq;
  c.epoch_sent = epoch;
  if (c.pending) {
    note_pending_age(c, frame, now_ns);  // the pending target is replaced by this send
    backlog_sent_frames_ =
        std::max(backlog_sent_frames_, frame - std::min(frame, c.pending_since_frame));
  }
  c.pending = false;
  if (stale_from != 0) {
    ++c.s.stale_sent;
  }
  if (drop) {
    // drop-message: formed, logged and tapped, never sent; the credit is restored at once.
    drop_done_ = true;
    ++c.s.dropped;
    c.credit = true;
  } else {
    ++c.s.sent;
    if (!had_credit) {
      ++c.s.sent_without_credit;  // ignore-credit
    }
    // One slot per send, retained up to the grant even when a sabotage exceeds w_eff.
    // Past the grant, ignore-credit and window-overrun evict the oldest slot; its late ack is stale.
    const bool isolated_patch = !full && c.window.empty();
    c.window.push_back(seq);
    while (c.window.size() > c.window_slots) {
      c.window_payloads.erase(c.window.front());
      c.window.pop_front();
    }
    c.credit = c.has_credit();
    c.uncredited.insert(seq);
#if SCENEWIRE_DEV_PATHS
    c.sent_at[seq] = Conn::Sent{now_ns, frame, 0, !full, isolated_patch, capture_ns};
#else
    c.sent_at[seq] = Conn::Sent{now_ns, frame, 0, !full, isolated_patch};
#endif
    c.s.max_in_flight = std::max<std::uint64_t>(c.s.max_in_flight, c.uncredited.size());
  }
}

void Hub::withdraw_hints(Conn &c, Job &job,
                         const SharedTable<TextureEntry> *previous,
                         const SharedTable<TextureEntry> &target) {
  std::vector<std::string> hashes;
  rs::hints::withdraw(&c.hint_sent, previous, target, &hashes);
  for (const std::string &hash : hashes) {
    job.withdrawals.push_back(
        std::make_shared<const std::vector<std::uint8_t>>(encode_resource_unhint(hash)));
    ++unhints_sent_;
#if SCENEWIRE_DEV_PATHS
    HintEvent e;
    e.connection = c.s.connection;
    e.frame = job.frame;
    e.unhint = true;
    e.hash = hash;
    hint_events_.push_back(std::move(e));
#endif
  }
}

std::shared_ptr<const std::vector<std::uint8_t>> Hub::form_predicted(
    Job &job, const std::shared_ptr<const std::vector<std::uint8_t>> &plain,
    const rs13::PredictMeta *predict) {
  FormState &f = *job.form;
  Counters &o = job.out;
  const TxMeta &meta = job.meta;
  const bool full = job.full;
  const std::uint64_t t0 = monotonic_ns();
  o.predict_plain_bytes += plain->size();
  auto take_spare_out = [](FormState &form) { return reuse_or_make(&form.spare_out); };
  // predict-stale: from its frame, the first patch whose stale coding differs from the honest one
  // (a patch with no predicted unit codes the same either way, and proves nothing).
  const bool stale = !full && config_.predict_stale_frame != 0 && !predict_stale_done_ &&
                     job.frame >= config_.predict_stale_frame;
  if (!stale) {
    for (const auto &p : memo_->predicted) {
      if (p->full == full && p->base == job.tx_base && p->target == job.target &&
          p->meta.frame == meta.frame && p->meta.rigid3d == meta.rigid3d &&
          p->meta.t_us == meta.t_us &&
          p->meta.perturb_instance == meta.perturb_instance &&
          p->meta.perturb_seed == meta.perturb_seed &&
          (full || rs13::same_history(p->before, f.predictor))) {
        std::shared_ptr<std::vector<std::uint8_t>> out = take_spare_out(f);
        if (restamp(*p->bytes, p->meta, meta, full, out.get())) {
          f.predictor = p->after;
          ++o.predict_shared;
          o.predict_bytes += out->size();
          o.predict_ns = saturating_add(o.predict_ns, monotonic_ns() - t0);
          return out;
        }
      }
    }
  }
  const rs13::Predictor before = f.predictor;  // shares H1 and H2: no copy of their bytes
  const rs13::ReuseStats stats0 = f.predictor.reuse_stats();
  std::shared_ptr<std::vector<std::uint8_t>> out = take_spare_out(f);
  auto code = [&](rs13::Predictor &p, std::vector<std::uint8_t> *into) {
    return predict != nullptr ? p.encode(*predict, plain->data(), plain->size(), into)
                              : p.encode(*plain, into);
  };
  if (code(f.predictor, out.get()) != rs13::Status::Ok) {
    return nullptr;  // never for a transaction encode_transaction wrote
  }
  const rs13::ReuseStats stats1 = f.predictor.reuse_stats();
  o.predict_states_reused += stats1.reused - stats0.reused;
  o.predict_states_made += stats1.made - stats0.made;
  bool sabotaged = false;
  if (stale) {
    rs13::Predictor wrong_predictor = before;
    wrong_predictor.predict_stale = config_.predict_zr == rs13::ZrSabotage::None;
    wrong_predictor.zr_overrun = config_.predict_zr == rs13::ZrSabotage::Overrun;
    wrong_predictor.zr_short_run = config_.predict_zr == rs13::ZrSabotage::ShortRun;
    std::vector<std::uint8_t> wrong;
    if (code(wrong_predictor, &wrong) == rs13::Status::Ok && wrong != *out) {
      *out = std::move(wrong);  // the history still advanced honestly (f.predictor)
      sabotaged = true;
      predict_stale_done_ = true;
      o.predict_stale_seq = meta.seq;
#if SCENEWIRE_DEV_PATHS
      job.lines.push_back(Line()
                              .num("frame", job.frame)
                              .num("t_us", job.now_ns / 1000)
                              .str("event", "sabotage")
                              .str("kind", config_.predict_zr == rs13::ZrSabotage::Overrun
                                               ? "zr-overrun"
                                           : config_.predict_zr == rs13::ZrSabotage::ShortRun
                                               ? "zr-short-run"
                                               : "predict-stale")
                              .num("seq", meta.seq)
                              .num("base_seq", meta.base_seq)
                              .take());
#endif
    }
  }
  if (!sabotaged) {
    auto p = std::make_unique<PredictedTx>();
    p->base = job.tx_base;
    p->target = job.target;
    p->meta = meta;
    p->full = full;
    p->before = before;
    p->after = f.predictor;
    p->bytes = out;
    memo_->predicted.push_back(std::move(p));
  }
  ++o.predict_formed;
  o.predict_bytes += out->size();
  o.predict_ns = saturating_add(o.predict_ns, monotonic_ns() - t0);
  return out;
}

bool Hub::form_deliver(Job &job, const std::vector<std::uint8_t> &message, bool send,
                       const std::vector<std::uint8_t> *wire) {
  FormState &f = *job.form;
  Counters &o = job.out;
#if SCENEWIRE_DEV_PATHS
  if (f.tap != nullptr) {
    // The tap holds the uncoded message (W11t), flushed at the callback's batch end.
    std::fwrite(message.data(), 1, message.size(), f.tap);
  }
#endif
  o.max_message_sent = std::max<std::uint64_t>(o.max_message_sent, message.size());
  if (!send) {
    return true;
  }
  const std::vector<std::uint8_t> &out = wire != nullptr ? *wire : message;
  if (wire != nullptr) {
    ++o.coded_messages;
    o.coded_input_bytes += message.size();
    o.coded_wire_bytes += wire->size();
  }
  o.bytes_sent += out.size();
#if SCENEWIRE_DEV_PATHS
  const std::uint64_t t0 = monotonic_ns();
#endif
  const bool ok = transport_->send_binary(f.id, out);
#if SCENEWIRE_DEV_PATHS
  o.enqueue_us.push_back((monotonic_ns() - t0) / 1000);  // Q3d enqueue_us (G6r)
#endif
  if (!ok) job.enqueue_failed = true;
  return ok;
}

void Hub::form_item_meta(Job &job, bool full,
                         std::shared_ptr<const std::vector<std::uint8_t>> *record,
                         std::shared_ptr<const std::vector<std::uint8_t>> *wire) {
  FormState &f = *job.form;
  Counters &o = job.out;
  std::unique_ptr<rs::item_meta::GrantTable> &slot =
      meta_tables_[rs::item_meta::grant_json(*job.meta_grant)];
  if (slot == nullptr) {
    slot = std::make_unique<rs::item_meta::GrantTable>();
    slot->grant = *job.meta_grant;
    slot->json = rs::item_meta::grant_json(slot->grant);
  }
  rs::item_meta::GrantTable &table = *slot;
  const rs2::Snapshot &target = job.target->state;
  const std::uint64_t to = target.frame;
  if (full) {
    // A full replaces the receiver's table: every row of the target, every string from 0.
    const bool skip = config_.item_meta_sabotage == "skip-full" && f.meta_fulls > 0;
    ++f.meta_fulls;
    f.meta_stamp = 0;
    f.meta_strings = 0;
    if (skip) {
      f.meta_stamp = to;  // sabotage skip-full: the receiver keeps its old table
      f.meta_strings = table.local.size();
      return;
    }
  }
  const std::uint64_t from = f.meta_stamp;
  Memo::MetaRecord *hit = nullptr;
  for (Memo::MetaRecord &m : memo_->item_meta) {
    if (m.table == &table && m.full == full && m.from == from &&
        m.strings_have == f.meta_strings && m.target == job.target) {
      hit = &m;
      break;
    }
  }
  if (hit == nullptr) {
    memo_->item_meta.emplace_back();
    hit = &memo_->item_meta.back();
    hit->table = &table;
    hit->full = full;
    hit->from = from;
    hit->strings_have = f.meta_strings;
    hit->target = job.target;
    const std::uint32_t offset = config_.item_meta_sabotage == "id-off-by-one" ? 1 : 0;
    if (!rs::item_meta::form(meta_store_, &table, full, from, to, f.meta_strings, target, offset,
                             &hit->formed)) {
      hit->formed.strings_after = f.meta_strings;  // an empty delta: nothing goes out
    }
    meta_store_.prune(target);
  } else if (hit->formed.bytes != nullptr) {
    ++o.item_meta_shared;
  }
  f.meta_stamp = std::max(f.meta_stamp, to);
  if (hit->formed.bytes == nullptr) {
    return;
  }
  f.meta_strings = hit->formed.strings_after;
  const std::vector<std::uint8_t> &bytes = *hit->formed.bytes;
  if (bytes.size() > job.max_message_bytes) {
    job.error = true;
    job.error_detail = "item_meta record is " + std::to_string(bytes.size()) +
                       " bytes, the cap is " + std::to_string(job.max_message_bytes);
    transport_->send_text(f.id, encode_error("message-too-large", job.error_detail));
    return;
  }
  *record = hit->formed.bytes;
  if (f.coding != rs::live_coding::Coding::Off) {
    // W11t: coded as a resource record is (one plain zstd frame), shared through the memo.
    if (hit->coded == nullptr) {
      hit->coded = coded_plain(&o.coded_shared, &o.coding_ns, bytes, "");
    } else {
      ++o.coded_shared;
    }
    *wire = hit->coded;
  }
  ++(full ? o.item_meta_full : o.item_meta_delta);
  o.item_meta_bytes += bytes.size();
  o.item_meta_rows += hit->formed.rows;
  o.record_bytes_total += bytes.size();
  o.max_record_bytes = std::max<std::uint64_t>(o.max_record_bytes, bytes.size());
}

bool Hub::has_preview_viewer() const { return preview_viewers_ != 0; }

namespace {

const Snapshot &preview_state(const rs::Captured &base) {
  return base.flipbook_unprojected_state ? *base.flipbook_unprojected_state : base.state;
}

bool preview_image(const TextureEntry &t, std::uint64_t inline_max) {
  return t.kind == TextureKind::Image && t.status == TextureStatus::Ok && t.has_hash &&
      t.width > 0 && t.height > 0 && t.payload_bytes > inline_max;
}

bool preview_named(const TextureEntry &t) {
  return t.kind == TextureKind::Image && t.status == TextureStatus::Ok && t.has_hash;
}

std::optional<std::uint32_t> preview_alias(const TextureEntry *t) {
  if (!t || t->status != TextureStatus::Ok) return std::nullopt;
  if (t->kind == TextureKind::Proxy && t->has_target) return t->target;
  if (t->kind == TextureKind::Canvas && t->has_canvas && t->canvas.has_diffuse) return t->canvas.diffuse;
  return std::nullopt;
}

bool preview_region_command(const Command &cmd) {
  return cmd.has_tex && (cmd.kind == CommandKind::AddTextureRectRegion ||
      cmd.kind == CommandKind::AddMsdfTextureRectRegion || cmd.kind == CommandKind::AddNinePatch);
}

bool same_preview_source(const rs::PreviewSource &s, const TextureEntry &t, const rs::PayloadPtr &body) {
  return s.body == body && s.version == t.version &&
      s.width == std::uint32_t(t.width) && s.height == std::uint32_t(t.height) &&
      s.logical_width == std::uint32_t(t.size_override_w ? t.size_override_w : t.width) &&
      s.logical_height == std::uint32_t(t.size_override_h ? t.size_override_h : t.height) &&
      s.hash == t.hash && s.format == t.format;
}

const rs::Captured &preview_base(const std::shared_ptr<const rs::Captured> &base) {
  static const rs::Captured kEmpty;
  return base ? *base : kEmpty;
}

// Applies a table's differing entries to its image count per hash. `moved` collects every hash
// that gained or lost an entry.
void count_preview_names(const SharedTable<TextureEntry> &before, const SharedTable<TextureEntry> &after,
                         std::unordered_map<std::string, std::uint32_t> *counts, std::set<std::string> *moved) {
  rs::records_detail::differing_entries(before, after,
      [&](const TextureEntry &t) {
        if (!preview_named(t)) return;
        const auto found = counts->find(t.hash);
        if (found != counts->end() && --found->second == 0) counts->erase(found);
        if (moved) moved->insert(t.hash);
      }, [&](const TextureEntry &t) {
        if (!preview_named(t)) return;
        ++(*counts)[t.hash];
        if (moved) moved->insert(t.hash);
      });
}

}  // namespace

std::optional<std::set<std::string>> Hub::refresh_preview_hints(Conn &c) {
  // A held hint's priority identifies its immutable source within a table, including when a
  // removed hash is re-added before its unhint reaches this connection.
  auto priority = [&](const std::string &hash) -> std::optional<std::uint64_t> {
    const auto *h = hints_ ? hints_->held(hash) : nullptr;
    return h ? std::optional<std::uint64_t>(h->hint.priority) : std::nullopt;
  };
  bool changed = c.preview_hint_table != hints_;
  auto old = c.preview_hints.begin();
  for (const auto &h : c.hint_sent.hinted) {
    if (h.second.spent) continue;
    if (old == c.preview_hints.end() || old->first != h.first || old->second != priority(h.first)) {
      changed = true;
      break;
    }
    ++old;
  }
  if (!changed && old == c.preview_hints.end()) return std::nullopt;
  std::set<std::string> names;
  for (const auto &h : c.preview_hints) names.insert(h.first);
  c.preview_hint_table = hints_;
  c.preview_hints.clear();
  for (const auto &h : c.hint_sent.hinted) if (!h.second.spent) {
    c.preview_hints.emplace(h.first, priority(h.first));
    names.insert(h.first);
  }
  return names;
}

Hub::PreviewClosed Hub::preview_closed(const Conn &c, const std::string &hash) const {
  const auto sent = c.previews_sent.find(hash);
  const auto held = previews_.find(hash);
  return {sent == c.previews_sent.end() ? nullptr : &sent->second, held == previews_.end() ? nullptr : &held->second};
}

bool Hub::preview_open(const PreviewClosed &closed, const PreviewRegion &region, std::uint32_t size) {
  if (!size) return false;
  if (closed.sent && (closed.sent->count(region) ||
      (region && closed.sent->size() - closed.sent->count(std::nullopt) >= kPreviewRegionsPerHash))) return false;
  return !closed.held || (!closed.held->values.count({region, size}) && !closed.held->values.count({region, 0}) &&
      (!region || closed.held->region_count(size) < kPreviewRegionsPerHash));
}

bool Hub::preview_open(const Conn &c, const std::string &hash, const PreviewRegion &region) const {
  return preview_open(preview_closed(c, hash), region, region ? c.loading_previews->region : c.loading_previews->page);
}

bool Hub::update_preview_inputs(Conn &c, bool names_changed) {
  if (c.session.resources.delivery == Delivery::Inline) return false;
  using Inputs = Conn::PreviewInputs;
  auto &in = c.preview_inputs;
  const auto &previous = preview_base(c.preview_demand_base);
  const auto &current = preview_base(c.base);
  const auto &before = preview_state(previous);
  const auto &after = preview_state(current);
  const auto inline_max = c.session.resources.inline_max_bytes;
  const bool regions_granted = c.loading_previews->region != 0;
  bool pages_changed = false, regions_stale = false;

  auto place = [&](std::uint32_t id, Inputs::Source next) {
    const auto held = in.sources.find(id);
    const Inputs::Source old = held == in.sources.end() ? nullptr : held->second;
    const bool open = next && preview_open(c, next->hash, std::nullopt);
    const auto page = in.pages.find(id);
    if (open || (page != in.pages.end() && preview_open(c, page->second->hash, std::nullopt))) pages_changed = true;
    if (open) in.pages[id] = next;
    else if (page != in.pages.end()) in.pages.erase(page);
    if (old && next && old->hash == next->hash && old->logical_width == next->logical_width &&
        old->logical_height == next->logical_height) {
      // The same regions resolve to it, so only a region still open carries the changed facts.
      regions_stale = regions_stale || in.region_sources.count(id);
    } else {
      regions_stale = regions_stale || in.drawn.count(id);
    }
    if (next) in.sources[id] = std::move(next);
    else in.sources.erase(id);
  };
  auto refresh = [&](const TextureEntry &t) {
    rs::PayloadPtr body;
    if (preview_image(t, inline_max)) {
      ++preview_counters_.body_lookups;
      if (const auto *entry = current.payloads.find_entry(t.hash)) body = entry->second;
    }
    const auto held = in.sources.find(t.id);
    if (!body) {
      if (held != in.sources.end()) place(t.id, nullptr);
      return;
    }
    if (held != in.sources.end() && same_preview_source(*held->second, t, body)) return;
    auto source = std::make_shared<rs::PreviewSource>();
    source->body = std::move(body); source->id = t.id; source->version = t.version;
    source->hash = t.hash; source->format = t.format;
    source->width = std::uint32_t(t.width); source->height = std::uint32_t(t.height);
    source->logical_width = t.size_override_w ? t.size_override_w : source->width;
    source->logical_height = t.size_override_h ? t.size_override_h : source->height;
    place(t.id, std::move(source));
  };

  count_preview_names(before.textures, after.textures, &in.hashes, nullptr);
  rs::records_detail::differing_entries(before.textures, after.textures,
      [&](const TextureEntry &t) {
        const auto *now = after.textures.find(t.id);
        if (preview_alias(&t) != preview_alias(now) && in.drawn.count(t.id)) regions_stale = true;
        if (!now && in.sources.count(t.id)) place(t.id, nullptr);
      }, [&](const TextureEntry &t) {
        if (!before.textures.find(t.id) && preview_alias(&t) && in.drawn.count(t.id)) regions_stale = true;
        refresh(t);
      });
  // A worker can attach a body without changing the texture table. Other payloads (meshes,
  // variants, shaders) have no influence on preview demand, however often they change.
  if (c.preview_demand_base && !previous.payloads.same(current.payloads)) {
    std::unordered_set<std::string_view> attached;
    auto visit = [&](const rs::PayloadMap::value_type &entry) {
      if (in.hashes.count(entry.first)) attached.insert(entry.first);
    };
    rs::diff_shared_maps(previous.payloads, current.payloads, visit, visit,
        [&](const rs::PayloadMap::value_type &a, const rs::PayloadMap::value_type &b) {
          if (a.second != b.second) visit(b);
        });
    if (!attached.empty()) for (const auto &t : after.textures)
      if (preview_named(t) && attached.count(t.hash)) refresh(t);
  }
  // A projected name can leave and return, reopening what was sent, while its readback entry
  // stays the same.
  const bool reopened = names_changed && current.flipbook_unprojected_state;
  if (reopened) {
    in.pages.clear();
    for (const auto &s : in.sources) if (preview_open(c, s.second->hash, std::nullopt)) in.pages.insert(s);
  }
  if (!regions_granted) return pages_changed;

  struct Resolved { const Inputs::Source *source = nullptr; PreviewClosed closed; };
  std::unordered_map<std::uint32_t, Resolved> resolved;
  auto resolve = [&](std::uint32_t tex) -> const Resolved & {
    const auto known = resolved.find(tex);
    if (known != resolved.end()) return known->second;
    Resolved result;
    auto id = tex;
    for (std::size_t depth = 0; depth <= after.textures.size(); ++depth) {
      in.drawn.insert(id);
      const auto found = in.sources.find(id);
      if (found != in.sources.end()) { result = {&found->second, preview_closed(c, found->second->hash)}; break; }
      const auto target = preview_alias(after.textures.find(id));
      if (!target) break;
      id = *target;
    }
    return resolved.emplace(tex, result).first->second;
  };
  auto draw_region = [&](const Inputs::Draw &draw) -> std::optional<Inputs::Region> {
    const auto &[source, closed] = resolve(draw.tex);
    if (!source) return std::nullopt;
    const auto region = rs::preview_region_key(draw.src[0], draw.src[1], draw.src[2], draw.src[3],
                                               (*source)->logical_width, (*source)->logical_height);
    if (!region || !preview_open(closed, region, c.loading_previews->region)) return std::nullopt;
    return Inputs::Region{*source, region};
  };
  // Whether an open region is drawn at a position where the two lists differ. Every differing
  // draw is resolved even after one is found: `drawn` must name all their textures.
  auto differing_open = [&](const std::vector<Inputs::Draw> &draws, const std::vector<Inputs::Draw> &other) {
    bool open = false;
    for (std::size_t i = 0; i < draws.size(); ++i) {
      if (i < other.size() && draws[i] == other[i]) continue;
      if (open) resolve(draws[i].tex);
      else open = draw_region(draws[i]).has_value();
    }
    return open;
  };
  using RegionId = std::pair<std::uint32_t, PreviewRegion>;
  auto distinct_open = [&](const std::vector<Inputs::Draw> &draws) {
    std::vector<RegionId> ordered;
    std::set<RegionId> met;
    for (const auto &draw : draws)
      if (const auto r = draw_region(draw); r && met.emplace(r->source->id, r->region).second)
        ordered.emplace_back(r->source->id, r->region);
    return ordered;
  };
  rs::records_detail::differing_entries(before.items, after.items,
      [&](const ItemState &item) {
        if (after.items.find(item.id)) return;
        const auto held = in.draws.find(item.id);
        if (held == in.draws.end()) return;
        regions_stale = regions_stale || differing_open(held->second, {});
        in.draws.erase(held);
      }, [&](const ItemState &item) {
        const auto *old = before.items.find(item.id);
        if (old && old->commands.shares(item.commands)) return;
        const auto held = in.draws.find(item.id);
        const std::size_t count = held == in.draws.end() ? 0 : held->second.size();
        std::size_t n = 0;
        bool same = true;
        for (const auto &cmd : item.commands) {
          if (!preview_region_command(cmd)) continue;
          if (n == count || !(held->second[n] == Inputs::Draw{cmd.tex, cmd.src})) { same = false; break; }
          ++n;
        }
        if (same && n == count) return;
        std::vector<Inputs::Draw> draws;
        for (const auto &cmd : item.commands) if (preview_region_command(cmd)) draws.push_back({cmd.tex, cmd.src});
        // Regions already sent or held cannot change the requests, however they are drawn, and
        // neither can draws that name the same open regions in the same first-draw order.
        if (!regions_stale) {
          const std::vector<Inputs::Draw> none;
          const auto &old_draws = held == in.draws.end() ? none : held->second;
          const bool was_open = differing_open(old_draws, draws);
          const bool is_open = differing_open(draws, old_draws);
          regions_stale = (was_open || is_open) && distinct_open(old_draws) != distinct_open(draws);
        }
        if (draws.empty()) in.draws.erase(item.id);
        else in.draws[item.id] = std::move(draws);
      });
  if (!regions_stale && !reopened && in.drawn.size() <= in.drawn_limit) return pages_changed;

  // Demand depends on the first occurrence of each distinct source and region across the whole
  // table, so an item's change may leave it as it was.
  ++preview_counters_.region_walks;
  std::vector<Inputs::Region> regions;
  std::set<RegionId> seen;
  in.drawn.clear();
  resolved.clear();
  for (const auto &item : in.draws) for (const auto &draw : item.second) {
    auto region = draw_region(draw);
    if (region && seen.emplace(region->source->id, region->region).second) regions.push_back(std::move(*region));
  }
  in.drawn_limit = 2 * in.drawn.size() + 256;
  auto old = in.regions.begin();
  bool same = true;
  for (const auto &r : regions) {
    while (old != in.regions.end() && !preview_open(c, old->source->hash, old->region)) ++old;
    if (old == in.regions.end() || old->source != r.source || old->region != r.region) { same = false; break; }
    ++old;
  }
  if (same) same = std::none_of(old, in.regions.end(), [&](const Inputs::Region &r) {
    return preview_open(c, r.source->hash, r.region);
  });
  in.regions = std::move(regions);
  in.index_regions();
  return pages_changed || !same;
}

void Hub::refresh_retained_previews(const std::vector<Conn *> &viewers) {
  auto &retained = preview_demand_.retained;
  auto named = [&](const std::string &hash) {
    return std::any_of(viewers.begin(), viewers.end(), [&](const Conn *c) {
      ++preview_counters_.connection_visits;
      return c->state == State::Streaming && c->preview_names.count(hash);
    });
  };
  bool changed = false;
  if (preview_retained_stale_) for (auto it = retained.begin(); it != retained.end();) {
    if (named(*it)) ++it;
    else { it = retained.erase(it); changed = true; }
  }
  for (const auto &hash : preview_retained_dirty_)
    changed = (named(hash) ? retained.insert(hash).second : retained.erase(hash) != 0) || changed;
  preview_retained_stale_ = false;
  preview_retained_dirty_.clear();
  if (changed || !preview_demand_.retained_revision) ++preview_demand_.retained_revision;
}

const rs::PreviewDemand &Hub::preview_demand() {
  sync();
  if (preview_demand_cached_epoch_ == preview_demand_epoch_) return preview_demand_;
  ++preview_counters_.demand_rebuilds;
  preview_demand_cached_epoch_ = preview_demand_epoch_;
  // Closed connections stay listed for the summaries, so look past them once.
  std::vector<Conn *> viewers;
  for (const auto &entry : conns_) if (entry.second->state != State::Closed && entry.second->loading_previews)
    viewers.push_back(entry.second.get());
  preview_counters_.connection_visits += conns_.size();
  refresh_retained_previews(viewers);
  auto &requests = preview_demand_.requests;
  requests.clear();
  if (!has_preview_viewer()) return preview_demand_;
  std::unordered_map<std::string, std::optional<std::uint64_t>> first_frames;
  auto first_frame = [&](const std::string &hash) {
    const auto [slot, added] = first_frames.try_emplace(hash);
    auto &first = slot->second;
    if (added) for (const auto *viewer : viewers) {
      ++preview_counters_.connection_visits;
      const auto found = viewer->preview_first_frame.find(hash);
      if (found != viewer->preview_first_frame.end()) first = std::min(first.value_or(found->second), found->second);
    }
    return first;
  };
  for (auto *viewer : viewers) {
    auto &c = *viewer;
    if (c.state != State::Streaming || !c.s.sent) continue;
    if (c.session.resources.delivery == Delivery::Inline) continue;
    auto add = [&](const rs::PreviewSource &source, const PreviewRegion &region) {
      const auto published = first_frame(source.hash);
      if (!published) return;
      const auto size = region ? c.loading_previews->region : c.loading_previews->page;
      rs::PreviewKey key{source.hash, region, size};
      auto request = requests.find(key);
      if (request == requests.end()) {
        if (region) {
          const auto held = previews_.find(key.hash);
          std::size_t count = held == previews_.end() ? 0 : held->second.region_count(size);
          for (auto r = requests.lower_bound({key.hash, std::nullopt, 0}); r != requests.end() && r->first.hash == key.hash; ++r)
            if (r->first.region && r->first.size == size) ++count;
          if (count >= kPreviewRegionsPerHash) return;
        }
        request = requests.emplace(std::move(key), std::vector<rs::PreviewSource>()).first;
      }
      auto &candidates = request->second;
      if (std::any_of(candidates.begin(), candidates.end(), [&](const rs::PreviewSource &candidate) {
            return std::tie(candidate.id, candidate.rid, candidate.version) ==
                   std::tie(source.id, source.rid, source.version);
          })) return;
      candidates.push_back(source);
      candidates.back().published_frame = *published;
    };
    // Preview readback resolves mirror ids. A grant may project different texture ids
    // onto the wire, while the hashes and resources of ordinary textures still match.
    // A key sent or held stays closed until its name leaves, which evaluates its source again.
    auto &pages = c.preview_inputs.pages;
    for (auto it = pages.begin(); it != pages.end();) {
      if (!preview_open(c, it->second->hash, std::nullopt)) { it = pages.erase(it); continue; }
      add(*it->second, std::nullopt);
      ++it;
    }
    auto &regions = c.preview_inputs.regions;
    if (std::erase_if(regions, [&](const Conn::PreviewInputs::Region &r) {
          return !preview_open(c, r.source->hash, r.region);
        })) c.preview_inputs.index_regions();
    for (const auto &r : regions) add(*r.source, r.region);
    if (hints_) for (const auto &named : c.hint_sent.hinted) {
      if (named.second.spent) continue;
      const auto *h = hints_->held(named.first);
      if (!h || !h->body || h->hint.width <= 0 || h->hint.height <= 0 ||
          h->hint.payload_bytes <= c.session.resources.inline_max_bytes ||
          !preview_open(c, h->hint.hash, std::nullopt)) continue;
      rs::PreviewSource source;
      source.body = h->body; source.rid = h->rid; source.hash = h->hint.hash; source.format = h->hint.format;
      source.width = source.logical_width = std::uint32_t(h->hint.width);
      source.height = source.logical_height = std::uint32_t(h->hint.height);
      add(source, std::nullopt);
    }
  }
  return preview_demand_;
}

std::vector<PreviewGrant> Hub::preview_grants() const {
  std::vector<PreviewGrant> grants;
  for (const auto &entry : conns_) {
    const auto &c = *entry.second;
    if (c.state == State::Closed || !c.loading_previews) continue;
    const auto &g = *c.loading_previews;
    if (std::none_of(grants.begin(), grants.end(), [&](const PreviewGrant &v) { return v.page == g.page && v.region == g.region; })) grants.push_back(g);
  }
  return grants;
}

std::size_t Hub::retained_preview_count() const {
  std::size_t n = 0;
  for (const auto &entry : previews_) n += entry.second.values.size();
  return n;
}

bool Hub::offer_preview(const std::string &hash, PreviewRegion region, std::uint32_t width, std::uint32_t height,
                        const std::vector<std::uint8_t> &rgba, std::uint32_t granted_size) {
  sync();
  if (!has_preview_viewer()) return false;
  if (hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != std::string::npos ||
      width == 0 || width > 64 || height == 0 || height > 64 || rgba.size() != width * height * 4) return false;
  if (region && ((*region)[2] == 0 || (*region)[3] == 0)) return false;
  const auto size = granted_size;
  const auto grants = preview_grants();
  if (std::none_of(grants.begin(), grants.end(), [&](const PreviewGrant &g) {
      return (size == 0 || (region ? g.region : g.page) == size) && (region ? g.region : g.page) >= std::max(width,height);
    })) return false;
  PreviewKey key{hash, region, size};
  auto &held = previews_[hash];
  const auto slot = std::make_pair(region, size);
  const bool new_region = region && !held.values.count(slot);
  if (new_region && held.region_count(size) >= kPreviewRegionsPerHash) return false;
  std::string rect = "null";
  if (region) { rect = "["; for (unsigned i=0;i<4;++i) { if(i) rect += ","; rect += std::to_string((*region)[i]); } rect += "]"; }
  const std::string meta = "{\"type\":\"loading_preview\",\"hash\":\"" + hash +
      "\",\"region\":" + rect + ",\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) +
      ",\"blocks\":[{\"name\":\"rgba8\",\"type\":\"u8\",\"count\":" + std::to_string(rgba.size()) + "}]}";
  std::vector<std::uint8_t> bytes;
  auto u32 = [&bytes](std::uint32_t n) { for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(n >> (8 * i))); };
  u32(static_cast<std::uint32_t>(4 + meta.size() + 4 + 4 + rgba.size()));
  u32(static_cast<std::uint32_t>(meta.size()));
  bytes.insert(bytes.end(), meta.begin(), meta.end()); u32(1); u32(static_cast<std::uint32_t>(rgba.size()));
  bytes.insert(bytes.end(), rgba.begin(), rgba.end());
  ++preview_demand_epoch_;
  if (new_region) ++held.regions[size];
  held.values[slot] = PreviewValue{width, height, std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes))};
  preview_prune_.insert(hash);
  for (auto &entry : conns_) {
    auto &c = *entry.second;
    if (c.state != State::Closed && c.loading_previews && c.preview_names.count(hash)) c.previews_pending.insert(key);
  }
  return true;
}

void Hub::prune_previews(const rs::Captured *snapshot) {
  for (auto &entry : conns_) {
    auto &c = *entry.second;
    if (!c.loading_previews) continue;
    if (c.state == State::Closed && !c.preview_names.empty()) {
      preview_prune_.insert(c.preview_names.begin(), c.preview_names.end());
      c.preview_names.clear(); c.previews_pending.clear(); c.previews_sent.clear();
    }
  }
  std::set<std::string> current_names;
  if (!preview_prune_.empty() && snapshot != nullptr) for (const auto &t : snapshot->state.textures)
    if (t.kind == TextureKind::Image && t.status == TextureStatus::Ok && t.has_hash) current_names.insert(t.hash);
  std::set<std::string> waiting_names;
  for (const auto &hash : preview_prune_) {
    bool named = false;
    for (const auto &entry : conns_) if (entry.second->loading_previews && entry.second->preview_names.count(hash)) { named = true; break; }
    if (!named) {
      if (current_names.count(hash) || (hints_ != nullptr && hints_->held(hash) != nullptr)) {
        // Credit can delay the first transaction naming this result. Recheck only these waiting
        // hashes; connection-named results are reconsidered when their last sent name leaves.
        waiting_names.insert(hash);
      } else {
        previews_.erase(hash);
      }
    }
  }
  preview_prune_ = std::move(waiting_names);
}

void Hub::queue_previews(Conn &c, std::uint64_t frame, std::uint64_t now_ns) {
  const auto hints = refresh_preview_hints(c);
  const bool base_changed = c.preview_demand_base != c.base;
  // The delivered names use the wire texture table, while preview readback uses the
  // unprojected table.
  std::set<std::string> moved;
  if (hints) moved = *hints;
  if (base_changed) count_preview_names(preview_base(c.preview_demand_base).state.textures,
      preview_base(c.base).state.textures, &c.preview_inputs.names, &moved);
  bool names_changed = false;
  for (const auto &h : moved) {
    const bool named = c.preview_inputs.names.count(h) || c.preview_hints.count(h);
    if (named == (c.preview_names.count(h) != 0)) continue;
    names_changed = true;
    preview_retained_dirty_.insert(h);
    if (!named) {
      c.preview_names.erase(h);
      preview_prune_.insert(h);
      c.previews_sent.erase(h);
      c.preview_first_frame.erase(h);
    } else {
      c.preview_names.insert(h);
      const auto found = previews_.find(h);
      if (found != previews_.end()) for (const auto &p : found->second.values)
        c.previews_pending.insert(PreviewKey{h, p.first.first, p.first.second});
      c.preview_first_frame.emplace(h, frame);
    }
  }
  if (base_changed) ++preview_publication_epoch_;
  const bool inputs_changed = base_changed && update_preview_inputs(c, names_changed);
  if (names_changed || hints || inputs_changed) ++preview_demand_epoch_;
  c.preview_demand_base = c.base;
  if (c.previews_pending.empty()) return;
  // Index every matching entry, including duplicate hashes with different logical sizes or
  // inline eligibility. The immutable base owns all keys and values for this callback.
  std::unordered_multimap<std::string_view, const TextureEntry *> textures;
  if (c.base) {
    textures.reserve(c.base->state.textures.size());
    for (const auto &t : c.base->state.textures)
      if (t.kind == TextureKind::Image && t.status == TextureStatus::Ok && t.has_hash) textures.emplace(t.hash, &t);
  }
  std::size_t queued = 0;
  for (auto it = c.previews_pending.begin(); it != c.previews_pending.end();) {
    const auto &key = *it;
    const auto found = previews_.find(key.hash);
    if (!c.preview_names.count(key.hash) || found == previews_.end()) { it = c.previews_pending.erase(it); continue; }
    const auto value = found->second.values.find({key.region, key.size});
    if (value == found->second.values.end()) { it = c.previews_pending.erase(it); continue; }
    const auto &p = value->second;
    const auto max = key.region ? c.loading_previews->region : c.loading_previews->page;
    bool allowed = max >= std::max(p.width,p.height) && (key.size == 0 || max == key.size) && c.session.resources.delivery != Delivery::Inline;
    const auto sent = c.previews_sent.find(key.hash);
    if (sent != c.previews_sent.end()) {
      if (sent->second.count(key.region)) allowed = false;
      const auto regions = sent->second.size() - sent->second.count(std::nullopt);
      if (key.region && regions >= kPreviewRegionsPerHash) allowed = false;
    }
    const auto matches = textures.equal_range(key.hash);
    const bool resolved = matches.first != matches.second;
    for (auto texture = matches.first; texture != matches.second; ++texture) {
      const auto &t = *texture->second;
      if (t.payload_bytes <= c.session.resources.inline_max_bytes) allowed = false;
      if (key.region) {
        const auto &r = *key.region;
        const auto w = t.size_override_w ? t.size_override_w : t.width;
        const auto h = t.size_override_h ? t.size_override_h : t.height;
        if (std::uint64_t(r[0])+r[2] > std::uint64_t(w) || std::uint64_t(r[1])+r[3] > std::uint64_t(h)) allowed = false;
      }
    }
    if (c.hint_sent.contains(key.hash) && hints_ != nullptr) {
      const auto *h = hints_->held(key.hash);
      if (h && h->hint.payload_bytes <= c.session.resources.inline_max_bytes) allowed = false;
      if (h && !resolved && key.region && (std::uint64_t((*key.region)[0])+(*key.region)[2] > std::uint64_t(h->hint.width) ||
          std::uint64_t((*key.region)[1])+(*key.region)[3] > std::uint64_t(h->hint.height))) allowed = false;
    }
    if (!allowed || p.bytes->size() > c.s.max_message_bytes) { it = c.previews_pending.erase(it); continue; }
    if (queued + p.bytes->size() > kPreviewBytesPerFrame) break;
    Job &job = batch_job(c); job.frame = frame; job.now_ns = now_ns; job.max_message_bytes = c.s.max_message_bytes;
    ++preview_demand_epoch_;
    job.previews.push_back(p.bytes); c.previews_sent[key.hash].insert(key.region); queued += p.bytes->size();
    it = c.previews_pending.erase(it);
  }
}

void Hub::form_previews(Job &job) {
  for (const auto &record : job.previews) {
    std::shared_ptr<const std::vector<std::uint8_t>> wire;
    if (job.form->coding != rs::live_coding::Coding::Off) {
      wire = coded_plain(&job.out.coded_shared, &job.out.coding_ns, *record, "");
    }
    if (form_deliver(job, *record, job.send, wire.get())) {
      ++job.out.preview_records;
      job.out.preview_bytes += record->size();
    }
    job.out.record_bytes_total += record->size();
    job.out.max_record_bytes = std::max<std::uint64_t>(job.out.max_record_bytes, record->size());
  }
}

void Hub::form_hints(Job &job,
                     const std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> &records) {
  FormState &f = *job.form;
  Counters &o = job.out;
  for (const auto &record : records) {
    // One record per binary message, as resource records.
    std::shared_ptr<const std::vector<std::uint8_t>> wire;
    if (f.coding != rs::live_coding::Coding::Off) {
      wire = coded_plain(&o.coded_shared, &o.coding_ns, *record, "");
    }
    form_deliver(job, *record, true, wire.get());
    o.record_bytes_total += record->size();
    o.max_record_bytes = std::max<std::uint64_t>(o.max_record_bytes, record->size());
  }
}

void Hub::hint_sinks(std::vector<const rs::hints::Sent *> *out) const {
  for (const auto &entry : conns_) {
    const Conn &c = *entry.second;
    // Pin before on_frame_shared() can promote an accepted hello and send its first hints.
    if (c.state == State::Streaming || (c.state == State::AwaitHello && c.hello_received)) {
      out->push_back(&c.hint_sent);
    }
  }
}

void Hub::run_job(Job &job) {
  if (job.batch_end) {
    // P3-SP: the shared work lives for one callback; its snapshots are released by the main
    // thread (complete()), and the taps written this callback are flushed once.
    // W13f: /13's own state is released here, on the encode thread: the codings' histories
    // (which also lets each predictor's spare go back to it alone before its next coding), the
    // /13 messages and the typed metas. The snapshots stay for the main thread.
    for (const auto &p : memo_->predicted) {
      p->before.reset();
      p->after.reset();
      p->bytes = nullptr;
    }
    for (const auto &tx : memo_->txs) {
      tx->predict = nullptr;
    }
    job.retired = std::move(memo_);
    memo_ = std::make_unique<Memo>();
#if SCENEWIRE_DEV_PATHS
    for (std::FILE *tap : job.flush) {
      std::fflush(tap);
    }
#endif
    return;
  }
  for (const auto &batch : job.meta_batches) {
    meta_store_.apply(*batch);  // TAG1: this callback's identities, before its records
  }
  job.meta_batches.clear();
  FormState &f = *job.form;
  Counters &o = job.out;
  const bool coded = f.coding != rs::live_coding::Coding::Off;
  if (job.session != nullptr) {
    std::shared_ptr<const std::vector<std::uint8_t>> wire;
    if (coded) {
      wire = coded_plain(&o.coded_shared, &o.coding_ns, *job.session, "");  // W11t: coded too
    }
    form_deliver(job, *job.session, true, wire.get());
  }
  if (job.echo_ready != nullptr) {
    // Between transactions, outside any associated record sequence; it consumes no credit.
    std::shared_ptr<const std::vector<std::uint8_t>> wire;
    if (coded) {
      wire = coded_plain(&o.coded_shared, &o.coding_ns, *job.echo_ready, "");
    }
    form_deliver(job, *job.echo_ready, true, wire.get());
    o.record_bytes_total += job.echo_ready->size();
    o.max_record_bytes = std::max<std::uint64_t>(o.max_record_bytes, job.echo_ready->size());
  }
  if (!job.has_tx) {
    form_hints(job, job.hints);  // a frame with no transaction still sends its hints
    form_previews(job);
    return;
  }
  form_hints(job, job.withdrawals);  // ahead of every record associated with the transaction
  const rs::Captured &snapshot = *job.target;
#if SCENEWIRE_DEV_PATHS
  const std::uint64_t frame = job.frame;
  const std::uint64_t now_ns = job.now_ns;
#endif
  std::vector<const std::string *> to_send;
  if (job.plan_inline) {
    const InlineRecords &records = inline_records(job.record_base, job.target);
    for (const PayloadName &name : records.records) {
      to_send.push_back(&name.hash);
    }
    job.planned = true;
    job.inline_count = records.inline_count;
  } else {
    for (const std::string &hash : job.given) {
      to_send.push_back(&hash);
    }
  }
  // HC5 sabotage reorder: the records formed, but held until the transaction went out.
  struct Held {
    std::shared_ptr<const std::vector<std::uint8_t>> bytes;
    std::shared_ptr<const std::vector<std::uint8_t>> wire;
    const std::string *hash;
    std::uint64_t payload_size;
  };
  std::vector<Held> held;
  const auto deliver_record = [&](const Held &r) {
    form_deliver(job, *r.bytes, true, r.wire.get());
    ++o.resource_records;
    o.resource_bytes += r.payload_size;
    o.record_bytes_total += r.bytes->size();
    o.max_record_bytes = std::max<std::uint64_t>(o.max_record_bytes, r.bytes->size());
#if SCENEWIRE_DEV_PATHS
    job.lines.push_back(Line()
                            .num("frame", frame)
                            .num("t_us", now_ns / 1000)
                            .str("event", "resource")
                            .str("hash", *r.hash)
                            .num("bytes", r.payload_size)
                            .take());
#endif
  };
  for (const std::string *name : to_send) {
    const std::string &hash = *name;
    const auto payload = snapshot.payloads.find(hash);
    if (payload == snapshot.payloads.end() || payload->second == nullptr) {
      continue;  // never happens: a Captured holds every payload its tables name
    }
    std::shared_ptr<const std::vector<std::uint8_t>> &record_bytes = memo_->records[hash];
    if (record_bytes == nullptr) {
      ResourceRecord record;
      record.hash = hash;
      // TDR: the record carries the identity payload; a body coded at rest is inflated once
      // here (the memo keeps the encoded record for every connection of this callback).
      const auto identity =
          rs::identity_of(payload->second, rs::InflateSite::Inline);
      if (identity == nullptr) {
        // Only a failed allocation gets here (the host coded these bytes itself): end the
        // connection as for any record it cannot carry.
        job.error = true;
        job.error_detail = "resource " + hash + " could not be inflated";
        transport_->send_text(f.id, encode_error("message-too-large", job.error_detail));
        return;
      }
      record.payload.assign(identity->begin(), identity->end());
      record_bytes = std::make_shared<const std::vector<std::uint8_t>>(encode_resource(record));
    }
    if (record_bytes->size() > job.max_message_bytes) {
      job.error = true;
      job.error_detail = "resource " + hash + " is " + std::to_string(record_bytes->size()) +
                         " bytes, the cap is " + std::to_string(job.max_message_bytes);
      transport_->send_text(f.id, encode_error("message-too-large", job.error_detail));
      return;
    }
    Held r{record_bytes, nullptr, &hash, payload->second->identity_size()};
    if (coded) {
      r.wire = coded_plain(&o.coded_shared, &o.coding_ns, *record_bytes, hash);
    }
    if (job.reorder) {
      held.push_back(std::move(r));
    } else {
      deliver_record(r);
    }
  }
  const TxMeta &meta = job.meta;
  const bool full = job.full;
  if (job.echo) {
    // render-stream.md "Associated record order": input_echo, then flipbook, tween, item_meta.
    const auto bytes = encode_input_echo(*job.echo);
    if (bytes.size() > job.max_message_bytes) {
      job.error = true;
      job.error_detail = "input echo record exceeds message cap";
      transport_->send_text(f.id, encode_error("message-too-large", job.error_detail));
      return;
    }
    std::shared_ptr<const std::vector<std::uint8_t>> wire;
    if (coded) wire = coded_plain(&o.coded_shared, &o.coding_ns, bytes, "");
    form_deliver(job, bytes, job.send, wire.get());
    o.record_bytes_total += bytes.size();
    o.max_record_bytes = std::max<std::uint64_t>(o.max_record_bytes, bytes.size());
  }
  if (!job.flipbooks.empty()) {
    const auto bytes = rs::flipbooks::encode(job.flipbooks, meta.seq, meta.frame, *meta.t_us);
    if (bytes.size() > job.max_message_bytes) {
      job.error = true;
      job.error_detail = "flipbook record exceeds message cap";
      transport_->send_text(f.id, encode_error("message-too-large", job.error_detail));
      return;
    }
    std::shared_ptr<const std::vector<std::uint8_t>> wire;
    if (coded) wire = coded_plain(&o.coded_shared, &o.coding_ns, bytes, "");
    form_deliver(job, bytes, job.send, wire.get());
    o.record_bytes_total += bytes.size();
    o.max_record_bytes = std::max<std::uint64_t>(o.max_record_bytes, bytes.size());
  }
  if (!job.tweens.empty()) {
    const auto bytes = rs::tweens::encode(job.tweens,meta.seq,meta.frame,*meta.t_us);
    if (bytes.size() > job.max_message_bytes) {
      job.error = true; job.error_detail = "tween record exceeds message cap";
      transport_->send_text(f.id,encode_error("message-too-large",job.error_detail));
      return;
    }
    std::shared_ptr<const std::vector<std::uint8_t>> wire;
    if (coded) wire = coded_plain(&o.coded_shared,&o.coding_ns,bytes,"");
    form_deliver(job,bytes,job.send,wire.get());
    o.record_bytes_total += bytes.size();
    o.max_record_bytes = std::max<std::uint64_t>(o.max_record_bytes,bytes.size());
  }
  // the item_meta record goes after the resource records,
  // immediately before the transaction it describes.
  std::shared_ptr<const std::vector<std::uint8_t>> meta_record;
  std::shared_ptr<const std::vector<std::uint8_t>> meta_wire;
  if (job.meta_grant != nullptr && job.send) {
    form_item_meta(job, full, &meta_record, &meta_wire);
    if (job.error) {
      return;
    }
  }
  const bool meta_in_shared =
      meta_record != nullptr && config_.item_meta_sabotage == "in-shared";
  if (meta_record != nullptr && !meta_in_shared) {
    form_deliver(job, *meta_record, true, meta_wire.get());
  }
  // P3-SP: the same transaction already formed this callback (another connection in lockstep).
  SharedTx *shared = nullptr;
  for (const auto &tx : memo_->txs) {
    if (tx->full == full && tx->base == job.tx_base && tx->target == job.target &&
        tx->meta.frame == meta.frame && tx->meta.rigid3d == meta.rigid3d &&
        tx->meta.t_us == meta.t_us &&
        tx->meta.perturb_instance == meta.perturb_instance &&
        tx->meta.perturb_seed == meta.perturb_seed) {
      shared = tx.get();
      break;
    }
  }
  const std::uint64_t t0 = monotonic_ns();
  std::uint64_t t1 = t0;
  std::shared_ptr<const std::vector<std::uint8_t>> encoded;
  std::shared_ptr<const rs13::PredictMeta> predict;
  if (shared != nullptr) {
    auto out = std::make_shared<std::vector<std::uint8_t>>();
    if (restamp(*shared->bytes, shared->meta, meta, full, out.get())) {
      encoded = std::move(out);
      predict = shared->predict;
      ++o.shared_sends;
    }
  }
  if (encoded == nullptr) {
    const TransactionForEncoding formed = full
        ? TransactionForEncoding{make_full(snapshot.state, meta), {}}
        : make_patch_for_encoding(job.tx_base->state, snapshot.state, meta);
    t1 = monotonic_ns();
    encoded = std::make_shared<const std::vector<std::uint8_t>>(
        encode_transaction(formed, meta.rigid3d ? snapshot.rigid3d.get() : nullptr));
    std::shared_ptr<rs13::PredictMeta> typed = reuse_or_make(&f.spare_meta);  // W13f
    rs13::predict_meta(formed.transaction, typed.get());
    if (meta.rigid3d) typed->blocks.push_back(rs13::BlockName::Other);
    f.spare_meta = typed;
    predict = std::move(typed);
    if (shared == nullptr) {
      auto tx = std::make_unique<SharedTx>();
      tx->base = job.tx_base;
      tx->target = job.target;
      tx->meta = meta;
      tx->full = full;
      tx->bytes = encoded;
      tx->predict = predict;
      memo_->txs.push_back(std::move(tx));
    }
  }
  // Code the transaction against this connection's predictor history.
  encoded = form_predicted(job, encoded, predict.get());
  if (encoded == nullptr) {
    job.error = true;
    job.error_detail = "transaction " + std::to_string(meta.seq) + " has no /13 coding";
    job.error_reason = "protocol";
    transport_->send_text(f.id, encode_error(job.error_reason, job.error_detail));
    return;
  }
  const std::uint64_t t2 = monotonic_ns();
  const std::vector<std::uint8_t> &bytes = *encoded;
  if (bytes.size() > job.max_message_bytes) {
    job.error = true;
    job.error_detail = "transaction " + std::to_string(meta.seq) + " is " +
                       std::to_string(bytes.size()) + " bytes, the cap is " +
                       std::to_string(job.max_message_bytes);
    transport_->send_text(f.id, encode_error("message-too-large", job.error_detail));
    return;
  }
  std::shared_ptr<const std::vector<std::uint8_t>> wire;
  if (coded) {
    // W11t: coded against the last transaction formed here (its uncoded message), which is the
    // base this patch names; a full transaction has none.
    if (full) {
      f.last_tx = nullptr;
    }
    wire = form_coded_tx(job, encoded);
  }
  std::shared_ptr<const std::vector<std::uint8_t>> previous = std::move(f.last_tx);
  f.last_tx = encoded;
  f.spare_out = std::move(previous);  // W13f: the next /13 coding's buffer, once it is ours alone
  const auto deliver_transaction = [&](const std::vector<std::uint8_t> &message,
                                       const std::vector<std::uint8_t> *coded_message) {
#if SCENEWIRE_DEV_PATHS
    if (std::FILE *file = latency_probe::trace_file()) {
      const latency_probe::Transaction tx{meta.seq, meta.frame};
      latency_probe::trace(file, "formed", f.id, tx, job.now_ns);
      const latency_probe::SendingTransaction sending(tx);
      return form_deliver(job, message, job.send, coded_message);
    }
#endif
    return form_deliver(job, message, job.send, coded_message);
  };
  if (meta_in_shared) {
    // Sabotage meta-in-shared: the record rides inside the transaction's message, so this
    // viewer's transaction bytes are no longer the ones its opted-out lockstep peers get.
    std::vector<std::uint8_t> joined = *meta_record;
    joined.insert(joined.end(), bytes.begin(), bytes.end());
    std::shared_ptr<const std::vector<std::uint8_t>> joined_wire;
    if (coded) {
      joined_wire = coded_plain(&o.coded_shared, &o.coding_ns, joined, "");
    }
    deliver_transaction(joined, joined_wire.get());
  } else {
#if SCENEWIRE_DEV_PATHS
    if (!deliver_transaction(bytes, wire.get())) {
      job.lines.push_back(Line()
                              .num("frame", frame)
                              .num("t_us", now_ns / 1000)
                              .str("event", "error")
                              .str("reason", "send-failed")
                              .str("detail", "the transport refused seq " + std::to_string(meta.seq))
                              .take());
    }
#else
    deliver_transaction(bytes, wire.get());
#endif
  }
  for (const Held &r : held) {
    deliver_record(r);  // reorder: after the transaction that names them
  }
  form_hints(job, job.hints);  // never ahead of the frame's transaction
  form_previews(job);
  job.tx_formed = true;
  job.tx_bytes = bytes.size();
  job.diff_ns = full ? 0 : t1 - t0;
  job.encode_ns = (full ? t1 - t0 : 0) + (t2 - t1);
}

void Hub::complete(Job &job) {
  if (job.batch_end) {
    return;  // its memo (job.retired) is released with the job, on this thread
  }
  Conn &c = *job.conn;
  if (!job.error && job.send) {
    if (config_.capture_selected && job.tx_formed && !job.enqueue_failed) {
      config_.capture_selected(c.session, job.meta.frame, job.meta.seq);
    }
    tweens_.sent(job.tweens);
    if (!job.flipbooks.empty()) flipbooks_.sent(job.full);
  }
  const Counters &o = job.out;
  const std::uint64_t frame_saved = frame_;
  frame_ = job.frame;  // the close line of an error names the job's frame, as a sync send did
  c.s.bytes_sent += o.bytes_sent;
  c.s.max_message_sent = std::max(c.s.max_message_sent, o.max_message_sent);
  c.s.coded_messages += o.coded_messages;
  c.s.coded_prefixed += o.coded_prefixed;
  c.s.coded_shared += o.coded_shared;
  c.s.coded_input_bytes += o.coded_input_bytes;
  c.s.coded_wire_bytes += o.coded_wire_bytes;
  c.s.coding_ns = saturating_add(c.s.coding_ns, o.coding_ns);
  c.s.shared_sends += o.shared_sends;
  c.s.resource_records += o.resource_records;
  c.s.resource_bytes += o.resource_bytes;
  if (o.wrong_prefix_seq != 0) {
    c.s.wrong_prefix_seq = o.wrong_prefix_seq;
  }
  c.s.predict_plain_bytes += o.predict_plain_bytes;
  c.s.predict_bytes += o.predict_bytes;
  c.s.predict_ns = saturating_add(c.s.predict_ns, o.predict_ns);
  c.s.item_meta_full += o.item_meta_full;  // TAG1
  c.s.item_meta_delta += o.item_meta_delta;
  c.s.item_meta_bytes += o.item_meta_bytes;
  c.s.item_meta_rows += o.item_meta_rows;
  c.s.item_meta_shared += o.item_meta_shared;
  if (o.predict_stale_seq != 0) {
    c.s.predict_stale_seq = o.predict_stale_seq;
  }
  c.s.predict_states_reused += o.predict_states_reused;
  c.s.predict_states_made += o.predict_states_made;
  preview_counters_.records_sent += o.preview_records;
  preview_counters_.bytes_sent += o.preview_bytes;
  c.stats.resource_records += o.resource_records;
  c.stats.resource_bytes += o.resource_bytes;
  c.stats.bytes_total += o.record_bytes_total;
  c.stats.max_record_bytes = std::max(c.stats.max_record_bytes, o.max_record_bytes);
#if SCENEWIRE_DEV_PATHS
  for (const std::uint64_t us : o.enqueue_us) {
    enqueue_hist_.add(us);
  }
#endif
  if (job.planned) {
    c.carried_count = job.inline_count;
  }
#if SCENEWIRE_DEV_PATHS
  for (const std::string &line : job.lines) {
    log_line(c, line);
  }
#endif
  if (job.error) {
    // message-too-large: the job sent the error text after what it had delivered and nothing
    // more; the send it was formed for never happened.
    if (job.has_tx) {
      if (job.drop) {
        --c.s.dropped;
      } else {
        --c.s.sent;
        if (!job.had_credit) {
          --c.s.sent_without_credit;
        }
      }
      if (job.stale_from != 0) {
        --c.s.stale_sent;
      }
    }
    c.s.error_sent = job.error_reason;
#if SCENEWIRE_DEV_PATHS
    log_line(c, Line()
                    .num("frame", job.frame)
                    .num("t_us", job.now_ns / 1000)
                    .str("event", "error")
                    .str("reason", job.error_reason)
                    .str("detail", job.error_detail)
                    .take());
#endif
    host_close(c, job.error_reason == "protocol" ? 1011 : 1009, job.error_reason);
    frame_ = frame_saved;
    return;
  }
  // Counted only for a transaction that went out, so formed + shared == transactions holds
  // on a connection that closed with message-too-large.
  c.s.predict_formed += o.predict_formed;
  c.s.predict_shared += o.predict_shared;
  if (job.tx_formed) {
    ++c.s.transactions;
    if (job.full) {
      ++c.s.full;
      ++c.stats.full_transactions;
    } else {
      ++c.s.patch;
      ++c.stats.patch_transactions;
    }
    c.stats.bytes_total += job.tx_bytes;
    c.stats.max_record_bytes = std::max<std::uint64_t>(c.stats.max_record_bytes, job.tx_bytes);
    c.stats.encode_ns_total = saturating_add(c.stats.encode_ns_total, job.encode_ns);
    c.stats.diff_ns_total = saturating_add(c.stats.diff_ns_total, job.diff_ns);
    c.stats.snapshot_ns_total = saturating_add(c.stats.snapshot_ns_total, job.snapshot_ns);
#if SCENEWIRE_DEV_PATHS
    // Q3d encode_us / diff_us (G6r): the same costs, also sampled into the cross-connection
    // histograms perf.json reports distributions from.
    encode_hist_.add(job.encode_ns / 1000);
    if (!job.full) {
      diff_hist_.add(job.diff_ns / 1000);
    }
#endif
  }
  if (job.frame_line && c.state != State::Closed) {
#if SCENEWIRE_DEV_PATHS
    Line sent;
    sent.num("seq", job.meta.seq)
        .str("encoding", job.full ? "full" : "patch")
        .num("bytes", job.tx_bytes);
    if (job.meta.rigid3d) {
      sent.num("sample_frame", job.meta.frame).num("delivery_frame", job.frame);
    }
    if (job.drop) {
      sent.boolean("dropped", true);
    }
    if (job.stale_from != 0) {
      sent.num("stale_from", job.stale_from);
    }
    log_frame(c, job.frame, job.now_ns, job.credit_before, sent.take());
#else
    sample_queued_bytes(c);
#endif
  }
  frame_ = frame_saved;
}

void Hub::submit_batch() {
  if (batch_.empty()) {
    return;
  }
  auto end = std::make_unique<Job>();
  end->batch_end = true;
  for (const auto &job : batch_) {
    job->conn->job = nullptr;
#if SCENEWIRE_DEV_PATHS
    if (job->form != nullptr && job->form->tap != nullptr) {
      end->flush.push_back(job->form->tap);
    }
#endif
  }
  if (!meta_batches_.empty()) {
    batch_.front()->meta_batches = std::move(meta_batches_);  // TAG1: before any record
    meta_batches_.clear();
  }
  batch_.push_back(std::move(end));
  std::vector<std::unique_ptr<Job>> jobs;
  std::swap(jobs, batch_);
  if (former_ == nullptr) {
    for (auto &job : jobs) {
      run_job(*job);
    }
    for (auto &job : jobs) {
      complete(*job);
    }
    return;
  }
  for (const auto &job : jobs) {
    for (const auto *held : {&job->target, &job->record_base, &job->tx_base}) {
      if (*held != nullptr && std::find(forming_.begin(), forming_.end(), *held) == forming_.end()) {
        forming_.push_back(*held);
      }
    }
  }
  former_->submit(std::move(jobs));
  if (config_.formation_wait) {
    sync();
  }
}

}  // namespace rs2
}  // namespace grc
