#pragma once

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
#include <optional>
#include <set>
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

#pragma GCC visibility push(hidden)

namespace grc {
namespace rs2 {

namespace rs_live_impl {

constexpr std::uint64_t kMaxInteger = 9007199254740991ULL;  // 2^53 - 1

inline std::uint64_t monotonic_ns() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

inline std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) {
  const std::uint64_t sum = a + b;
  return sum > kMaxInteger ? kMaxInteger : sum;
}

// ------------------------------------------------------------------ compact JSON lines

inline void append_escaped(std::string &out, const std::string &value) {
  out.push_back('"');
  for (const char ch : value) {
    const unsigned char c = static_cast<unsigned char>(ch);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20 || c > 0x7E) {
          out.push_back('?');  // printable ASCII only, as the record meta
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out.push_back('"');
}

// A one-line JSON object builder: {"k":v,...}.
class Line {
 public:
  Line() { out_.push_back('{'); }
  Line &str(const char *key, const std::string &value) {
    sep(key);
    append_escaped(out_, value);
    return *this;
  }
  Line &num(const char *key, std::uint64_t value) {
    sep(key);
    out_ += std::to_string(value);
    return *this;
  }
  Line &snum(const char *key, std::int64_t value) {
    sep(key);
    out_ += std::to_string(value);
    return *this;
  }
  Line &boolean(const char *key, bool value) {
    sep(key);
    out_ += value ? "true" : "false";
    return *this;
  }
  Line &null(const char *key) {
    sep(key);
    out_ += "null";
    return *this;
  }
  Line &raw(const char *key, const std::string &json) {
    sep(key);
    out_ += json;
    return *this;
  }
  std::string take() {
    out_.push_back('}');
    return std::move(out_);
  }

 private:
  void sep(const char *key) {
    if (out_.size() > 1) {
      out_.push_back(',');
    }
    append_escaped(out_, key);
    out_.push_back(':');
  }
  std::string out_;
};

}  // namespace rs_live_impl

using namespace rs_live_impl;

// render-stream.md "Input echo": one connection's active positive run. Allocated by the run
// control and freed by run 0, close or session replacement; it holds only the client's integers
// and the host's own times, never input contents.
struct Hub::InputEcho {
  std::uint64_t run = 0;
  bool ready_sent = false;  // the run's one ready record is queued
  struct Entry {
    std::uint64_t seq = 0;
    bool verified = false;
    // The newest frame callback when the game delivered the tag: only a snapshot captured at a
    // later frame can show it, so a held or stale target never gains it.
    std::uint64_t after_frame = 0;
    std::uint64_t marked_ns = 0;
    // The first sent transaction whose echo record carried it (0: none yet). An applied or
    // submitted acknowledgement at or past it drops the tag; until then every eligible
    // transaction repeats it.
    std::uint64_t carried_seq = 0;
  };
  std::deque<Entry> entries;  // delivery order, at most kInputEchoMaxIds
};

struct Hub::Conn {
  std::uint32_t id = 0;
  ConnectionSummary s;
  rs::hints::Sent hint_sent;  // the hashes hinted on this /15 connection
  ProtocolVersion version = ProtocolVersion::V24;
  State state = State::AwaitHello;
  std::uint64_t opened_ns = 0;
  bool hello_received = false;
  rs::BasisDemand basis_demand;
  rs::DecodedDemand decoded_demand;
  bool whole_bodies = false;  // its carrier fetches whole bodies and cannot wait for one
  bool astc = false;  // the session is of delivery mode `astc` (only on a host of that mode)
  bool websocket = false;
  int rigid3d = 0;  // the granted version, 0 when off
  std::uint64_t hello_frame = 0;
  AckStage credit_stage = AckStage::Submitted;
  bool client_tweens = false;
  bool input_echo = false;
  std::unique_ptr<InputEcho> echo;  // null: no active run (nothing allocated)
  std::uint64_t echo_last_run = 0;  // the newest positive run; repeating it never re-activates
  std::optional<PreviewGrant> loading_previews;
  std::uint64_t flipbook_grant_epoch = 0;
  std::map<std::string, std::set<PreviewRegion>> previews_sent;
  std::set<PreviewKey> previews_pending;
  std::set<std::string> preview_names;
  std::shared_ptr<const rs::Captured> preview_demand_base;
  const rs::hints::Table *preview_hint_table = nullptr;
  std::map<std::string, std::optional<std::uint64_t>> preview_hints;
  std::map<std::string, std::uint64_t> preview_first_frame;
  // Preview facts of `preview_demand_base`, updated from the entries that change between bases.
  struct PreviewInputs {
    using Source = std::shared_ptr<const rs::PreviewSource>;  // replaced only when a fact changes
    struct Draw {
      std::uint32_t tex = 0;
      decltype(Command::src) src{};
      bool operator==(const Draw &o) const { return tex == o.tex && src == o.src; }
    };
    struct Region { Source source; PreviewRegion region; };
    std::unordered_map<std::string, std::uint32_t> names;   // image entries per hash, wire table
    std::unordered_map<std::string, std::uint32_t> hashes;  // the same for the readback table
    std::map<std::uint32_t, Source> sources;
    std::map<std::uint32_t, std::vector<Draw>> draws;  // region draws of each item having any
    // Every texture id met while resolving `draws`, including aliases and missing targets.
    std::unordered_set<std::uint32_t> drawn;
    std::size_t drawn_limit = 256;  // resolve everything again beyond this, dropping old ids
    // Requests open when last evaluated; entries sent or held since are filtered on use.
    std::map<std::uint32_t, Source> pages;
    std::vector<Region> regions;  // distinct, in first-draw order
    std::unordered_set<std::uint32_t> region_sources;  // the source ids of `regions`
    void index_regions() {
      region_sources.clear();
      for (const auto &r : regions) region_sources.insert(r.source->id);
    }
  };
  PreviewInputs preview_inputs;
  Session session;
  std::uint64_t next_seq = 1;
  // The credit window: the sent seqs that
  // hold one of the connection's `window_slots` (its granted credit_window), oldest first. A send
  // takes a slot; its credit-stage ack, or a resync (which also frees every later slot), returns
  // it. `credit` is "below the effective window" (or the hello's credit for seq 1). At window
  // 1 this is exactly the single in-flight seq it replaced: the window-1 transcripts pin it
  // (test/rs_live_window_test.cpp).
  std::deque<std::uint64_t> window;
  std::uint64_t window_slots = 1;
  std::set<std::uint64_t> uncredited;  // sent seqs whose credit has not returned
  bool credit = false;
  // Adaptation is independent of the grant and of the declared publication rate. Use the
  // frame callback's clock, including callbacks that cannot send, rather than send intervals.
  bool has_rtt = false;
  double srtt_ns = 0;  // telemetry; includes time queued at the receiver
  double period_ns = 0;
  // Estimate outstanding receiver work from patch RTT above the lowest measured RTT.
  // Drain once at startup, and again after a sustained rise in patch RTT.
  std::optional<double> min_rtt_ns;
  std::optional<double> recent_min_rtt_ns;
  std::uint64_t high_rtt_since_ns = 0;
  std::uint64_t adaptive_window = 2;
  std::uint64_t credits_since_change = 0;
  double queue_delay_ns = 0;
  bool probe_rtt = false;
  bool credit_limited = false;

  void update_window_estimates(bool patch, bool isolated_patch, std::uint64_t now_ns, double rtt) {
    if (window_slots <= 2 || !patch) return;
    constexpr std::uint64_t high_rtt_duration_ns = 10000000000ULL;
    if (probe_rtt && isolated_patch) {
      min_rtt_ns = std::min(rtt, recent_min_rtt_ns.value_or(rtt));
      recent_min_rtt_ns.reset();
      probe_rtt = false;
      queue_delay_ns = 0;
      credits_since_change = 0;
      return;
    }
    if (!min_rtt_ns) {
      probe_rtt = true;
      return;
    }
    min_rtt_ns = std::min(*min_rtt_ns, rtt);
    queue_delay_ns += (rtt - *min_rtt_ns - queue_delay_ns) / 8;
    credits_since_change = std::min(credits_since_change + 1, adaptive_window);
    if (credits_since_change >= adaptive_window) {
      if (queue_delay_ns > 3 * period_ns && adaptive_window > 2) {
        --adaptive_window;
        credits_since_change = 0;
      } else if (queue_delay_ns < 1.5 * period_ns && credit_limited && adaptive_window < window_slots) {
        ++adaptive_window;
        credits_since_change = 0;
      }
      if (credits_since_change == 0) credit_limited = false;
    }
    if (probe_rtt) {
      // Preserve the lowest sample while the outstanding patches drain.
      recent_min_rtt_ns = std::min(recent_min_rtt_ns.value_or(rtt), rtt);
    } else if (rtt > 1.25 * *min_rtt_ns && rtt - *min_rtt_ns > period_ns) {
      if (!recent_min_rtt_ns) high_rtt_since_ns = now_ns;
      recent_min_rtt_ns = std::min(recent_min_rtt_ns.value_or(rtt), rtt);
      if (now_ns >= high_rtt_since_ns + high_rtt_duration_ns) probe_rtt = true;
    } else {
      recent_min_rtt_ns.reset();
    }
  }

  bool callback_seen = false;
  std::uint64_t callback_ns = 0;
  double next_period(std::uint64_t now_ns) const {
    if (!callback_seen || now_ns <= callback_ns) {
      return period_ns;
    }
    const double sample = static_cast<double>(now_ns - callback_ns);
    return period_ns == 0 ? sample : period_ns + (sample - period_ns) / 8;
  }
  std::uint64_t effective_window() const { return std::min(window_slots, adaptive_window); }
  bool has_credit() const {
    return probe_rtt ? window.empty() : window.size() < effective_window();
  }
  // Window >= 2 only: the snapshot of every in-window seq other than the last one sent (that one
  // is `base`), so every in-flight transaction's payloads stay pinned (D7, Q2).
  std::map<std::uint64_t, std::shared_ptr<const rs::Captured>> window_payloads;
  // The last snapshot sent (shared with every connection that sent it, P3-SP) and its seq here;
  // its payloads are the pin (G2c2, D7).
  std::shared_ptr<const rs::Captured> base;
  std::uint64_t base_seq = 0;
  bool has_base = false;
  bool resync = false;
  std::uint64_t epoch_sent = 0;
  bool pending = false;
  std::uint64_t pending_since_frame = 0;  // the callback that made the current target pending
  std::uint64_t pending_since_ns = 0;
  // stale-coalesce: the first missed target since the last send
  std::shared_ptr<const rs::Captured> stale;
  std::uint64_t carried_count = 0;
  // W11b: a /11 connection's carried set is inline(base) (L2), never held; only the keep-carried
  // sabotage gives it a lifelong RecordPlanner. `carried_count` then reports |inline(base)|.
  std::unique_ptr<RecordPlanner> keep_carried;
  // W11t: the connection's live coding (negotiated at the hello, /11 only). The uncoded message
  // of the last transaction formed on it (the next patch's prefix) is `form->last_tx` (HC5).
  rs::live_coding::Coding coding = rs::live_coding::Coding::Off;
  // HC5: the connection's formation-side state (stable: the job runner holds a pointer), and the
  // job this frame callback is building for it (null outside on_frame_shared).
  std::unique_ptr<FormState> form;
  Job *job = nullptr;
  // TAG1: the grant this connection's item_meta records carry (null: not asked, or refused).
  std::shared_ptr<const rs::item_meta::Request> meta_grant;
  std::uint64_t stale_frame = 0;
  std::uint64_t stale_ns = 0;  // the frame callback's time when `stale` was captured (G6r Q3c)
  // G7q, stale-coalesce at window >= 2: the stale target just sent stays the target of every
  // send made while its seq still holds a window slot, so a receiver folding those sends into one
  // apply still draws it (the sabotage's sets stay window 1's). Never set at window 1, where
  // nothing is sent while a seq is in flight.
  std::shared_ptr<const rs::Captured> stale_held;
  std::uint64_t stale_held_seq = 0;
  std::uint64_t stale_held_frame = 0;
  std::uint64_t stale_held_ns = 0;
  // Rate control (G6r): the schedule starts at this connection's first send; `started` is false
  // until then, so that very first send (right after the hello) is never rate-gated.
  bool schedule_started = false;
  std::uint64_t t0_ns = 0;
  std::uint64_t next_due_ns = 0;
  EndStats stats;
  struct Sent {
    std::uint64_t ns = 0;
    std::uint64_t frame = 0;
    unsigned acked = 0;  // bit per stage already timed
    bool patch = false;
    bool isolated_patch = false;
#if SCENEWIRE_DEV_PATHS
    // G6r Q3c "Staleness": the frame callback's time the sent snapshot was captured at (equal to
    // `ns` except for a stale-coalesce send, which carries an earlier capture).
    std::uint64_t capture_ns = 0;
#endif
  };
  std::map<std::uint64_t, Sent> sent_at;
  std::uint64_t acked_frame = 0;  // LF1: the newest frame an applied or submitted ack named
  std::vector<std::uint64_t> credit_rtt;
#if SCENEWIRE_DEV_PATHS
  std::vector<std::uint64_t> latency[3];
  std::vector<std::uint64_t> credit_frames;
  std::FILE *tap = nullptr;
  std::FILE *log = nullptr;
#endif
};

// The records before `target` relative to the last sent snapshot `base` (null for the first
// transaction). The plan also counts the inline resources held after the transaction.
struct Hub::InlineRecords {
  std::shared_ptr<const rs::Captured> base;
  std::shared_ptr<const rs::Captured> target;
  std::vector<PayloadName> records;
  std::uint64_t inline_count = 0;
};

// P3-SP: a transaction one connection formed and encoded in this frame callback. Another connection
// sending the same transaction (the same base snapshot, or none for a full one, the same target and
// version) re-stamps its meta's leading fields instead of forming and encoding it again.
struct Hub::SharedTx {
  std::shared_ptr<const rs::Captured> base;  // null: a full transaction
  std::shared_ptr<const rs::Captured> target;
  TxMeta meta;  // the fields the encode was stamped with
  bool full = false;
  std::shared_ptr<const std::vector<std::uint8_t>> bytes;
  // W13p: at /13, the transaction's typed meta keys for the predictor (rs13::predict_meta()).
  std::shared_ptr<const rs13::PredictMeta> predict;
};

// HC5 (rs_live.h header, "Formation"): a connection's state on the formation side, touched only
// by whichever thread runs the jobs (the main thread creates it at open, and clears `tap` only
// after a sync, when no job is outstanding).
struct Hub::FormState {
  std::uint32_t id = 0;  // the transport connection id
#if SCENEWIRE_DEV_PATHS
  std::FILE *tap = nullptr;
#endif
  rs::live_coding::Coding coding = rs::live_coding::Coding::Off;
  // W11t: the uncoded message of the last transaction formed on this connection (sent or
  // dropped): the next patch's coding prefix.
  std::shared_ptr<const std::vector<std::uint8_t>> last_tx;
  // W13b: a /13 connection's predictor, H1 and H2 the
  // prediction states after the last two transactions formed on it (sent or dropped), in job
  // order, as the receiver accepts them. A full transaction resets it (rs13::Predictor::encode),
  // so a resync needs nothing more. Unused below /13.
  rs13::Predictor predictor;
  // W13f: the /13 message before last_tx and the last typed meta this connection built: the next
  // /13 coding writes into the one and predict_meta() into the other (their capacity kept: no
  // allocation, no zero fill) once nothing else holds them (the memo and W11t's coded memo let go
  // when their callback ends).
  std::shared_ptr<const std::vector<std::uint8_t>> spare_out;
  std::shared_ptr<const rs13::PredictMeta> spare_meta;
  // what this connection's receiver holds of its grant's
  // table: the rows stamped up to `meta_stamp` and the first `meta_strings` strings, and whether
  // a full record went out (sabotage skip-full skips every later one).
  std::uint64_t meta_stamp = 0;
  std::uint64_t meta_strings = 0;
  std::uint64_t meta_fulls = 0;
};

// HC5: what a job adds to its connection's summary (`s`) and end stats (`stats`): the fields a
// synchronous send_transaction() used to update while it formed and delivered.
struct Hub::Counters {
  std::uint64_t bytes_sent = 0;
  std::uint64_t max_message_sent = 0;
  std::uint64_t coded_messages = 0;
  std::uint64_t coded_prefixed = 0;
  std::uint64_t coded_shared = 0;
  std::uint64_t coded_input_bytes = 0;
  std::uint64_t coded_wire_bytes = 0;
  std::uint64_t coding_ns = 0;
  std::uint64_t shared_sends = 0;
  std::uint64_t preview_records = 0, preview_bytes = 0;
  std::uint64_t resource_records = 0;
  std::uint64_t resource_bytes = 0;
  std::uint64_t record_bytes_total = 0;  // the records' message bytes (EndStats::bytes_total)
  std::uint64_t max_record_bytes = 0;
  std::uint64_t wrong_prefix_seq = 0;
  std::uint64_t predict_formed = 0;  // W13b
  std::uint64_t predict_shared = 0;
  std::uint64_t predict_plain_bytes = 0;
  std::uint64_t predict_bytes = 0;
  std::uint64_t predict_ns = 0;
  std::uint64_t predict_stale_seq = 0;
  std::uint64_t predict_states_reused = 0;  // W13f
  std::uint64_t predict_states_made = 0;
  std::uint64_t item_meta_full = 0;  // TAG1
  std::uint64_t item_meta_delta = 0;
  std::uint64_t item_meta_bytes = 0;
  std::uint64_t item_meta_rows = 0;
  std::uint64_t item_meta_shared = 0;
#if SCENEWIRE_DEV_PATHS
  std::vector<std::uint64_t> enqueue_us;  // Q3d enqueue_us samples, in send order
#endif
};

// HC5: one connection's formation for one frame callback. The main thread fills the inputs and
// the frame line's fields, the job runner fills `out`, the main thread completes it (complete()).
struct Hub::Job {
  Conn *conn = nullptr;       // read by complete() only (main thread)
  FormState *form = nullptr;  // the runner's per-connection state
  bool batch_end = false;     // the callback's last job: releases the memo, flushes the taps
  std::uint64_t frame = 0;
  std::uint64_t now_ns = 0;
  std::uint64_t max_message_bytes = 0;
  // A connection's first job: the magic + session message (encoded and size-checked already).
  std::shared_ptr<const std::vector<std::uint8_t>> session;
  // The transaction (every job but a batch end has one).
  bool has_tx = false;
  std::shared_ptr<const rs::Captured> target;
  // Plan inline records from the last sent snapshot, except under keep-carried.
  bool plan_inline = false;
  std::shared_ptr<const rs::Captured> record_base;
  std::vector<std::string> given;
  TxMeta meta;
  rs::tweens::Record tweens;
  std::vector<rs::flipbooks::Event> flipbooks;
  // render-stream.md "Input echo": this viewer's record, first in the associated sequence.
  std::optional<InputEchoRecord> echo;
  bool full = false;
  std::shared_ptr<const rs::Captured> tx_base;  // null for a full transaction
  // TAG1: the connection's grant (null: no records), and the identities the main thread resolved
  // since the last submitted job (the callback's first job carries them).
  std::shared_ptr<const rs::item_meta::Request> meta_grant;
  std::vector<std::shared_ptr<const rs::item_meta::Batch>> meta_batches;
  // Unhints of hints the transaction's state contradicts: ahead of its whole record sequence.
  std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> withdrawals;
  // hint and unhint records, sent after the transaction (or alone).
  std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> hints;
  std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> previews;
  // render-stream.md "Input echo": the run's ready record, sent first, outside the transaction's
  // associated record sequence (null: none this callback).
  std::shared_ptr<const std::vector<std::uint8_t>> echo_ready;
  bool send = true;      // false: drop-message (formed, tapped, never sent)
  bool reorder = false;  // HC5 sabotage: the transaction goes out before its records
  // The frame line (log_frame), written when the job completes.
  bool frame_line = false;
#if SCENEWIRE_DEV_PATHS
  bool credit_before = false;
#endif
  bool drop = false;
  bool had_credit = false;
  std::uint64_t stale_from = 0;
  std::uint64_t snapshot_ns = 0;
  // Out (the runner).
  Counters out;
#if SCENEWIRE_DEV_PATHS
  std::vector<std::string> lines;  // live-log event lines, in the order formed
#endif
  bool planned = false;
  std::uint64_t inline_count = 0;
  bool error = false;  // message-too-large: the error text went out, nothing after it
  std::string error_detail;
  // The error's reason: message-too-large, or (W13b) `protocol` for a /13 coding that failed,
  // which encode_transaction's own output never does.
  std::string error_reason = "message-too-large";
  bool tx_formed = false;
  bool enqueue_failed = false;
  std::uint64_t tx_bytes = 0;
  std::uint64_t diff_ns = 0;
  std::uint64_t encode_ns = 0;
  std::unique_ptr<Memo> retired;  // batch end: the callback's memo, released on the main thread
#if SCENEWIRE_DEV_PATHS
  std::vector<std::FILE *> flush;  // batch end: the taps to flush
#endif
};

// W11t: a transaction coded in this frame callback. Its coded bytes are a function of the uncoded
// base and target messages (seq and base_seq included, which the envelope repeats), so another
// connection with byte-equal ones reuses them: lockstep viewers share the compressed bytes.
struct Hub::CodedTx {
  std::shared_ptr<const std::vector<std::uint8_t>> base;  // null: no prefix
  std::shared_ptr<const std::vector<std::uint8_t>> target;
  std::uint64_t seq = 0;
  std::uint64_t base_seq = 0;
  std::shared_ptr<const std::vector<std::uint8_t>> coded;
};

// W13b: a /13 transaction coded in this frame callback.
// Its predicted blocks are a function of the /12 transaction (SharedTx's key: base, target,
// version, frame, the perturb flags) and the predictor's history before it (H1, H2: the memo key
// gains T-2), and its meta's leading fields are re-stamped like SharedTx's. Another connection
// with the same transaction and an equal history (rs13::same_history: the same states, or equal
// ones) takes these bytes and `after` as its own predictor: lockstep viewers share the coding,
// and a viewer whose history differs (a resync, a fold, a late join) codes its own until its
// history is equal again.
struct Hub::PredictedTx {
  std::shared_ptr<const rs::Captured> base;  // null: a full transaction
  std::shared_ptr<const rs::Captured> target;
  TxMeta meta;  // the fields the coding was stamped with
  bool full = false;
  rs13::Predictor before;  // the history it was coded against (unused for a full)
  rs13::Predictor after;   // the history after it
  std::shared_ptr<const std::vector<std::uint8_t>> bytes;
};

// HC5: one frame callback's formation memo (P3-SP, W11b, W11t), the job runner's. It holds
// snapshots, so a batch end hands it back to the main thread to release.
struct Hub::Memo {
  std::vector<std::unique_ptr<SharedTx>> txs;
  // W11b: the record list of each (base, target) pair and each /11 record's encode by hash.
  std::vector<std::unique_ptr<InlineRecords>> inline_plans;
  std::map<std::string, std::shared_ptr<const std::vector<std::uint8_t>>> records;
  // W11t: the callback's coded transactions, and each /11 record's plain-coded bytes by hash.
  std::vector<std::unique_ptr<CodedTx>> coded;
  std::map<std::string, std::shared_ptr<const std::vector<std::uint8_t>>> records_coded;
  // W13b: the callback's /13 codings.
  std::vector<std::unique_ptr<PredictedTx>> predicted;
  // the callback's item_meta
  // records, keyed by (grant, form, what the receiver holds, target): lockstep viewers of one
  // grant share the raw and coded bytes.
  struct MetaRecord {
    const rs::item_meta::GrantTable *table = nullptr;
    bool full = false;
    std::uint64_t from = 0;
    std::uint64_t strings_have = 0;
    std::shared_ptr<const rs::Captured> target;
    rs::item_meta::Formed formed;
    std::shared_ptr<const std::vector<std::uint8_t>> coded;
  };
  std::vector<MetaRecord> item_meta;
};

// HC5: the encode thread. Jobs run strictly in submission order; take() waits until every job
// submitted so far has run and returns them in that order, for the main thread to complete.
class Hub::Former {
 public:
  explicit Former(Hub *hub) : hub_(hub) {
    thread_ = std::thread([this] {
      rs::set_current_thread_name("grc-former");
      run();
    });
  }
  ~Former() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
    }
    work_.notify_all();
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  Former(const Former &) = delete;
  Former &operator=(const Former &) = delete;

  void submit(std::vector<std::unique_ptr<Job>> jobs) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto &job : jobs) {
        queue_.push_back(std::move(job));
      }
    }
    work_.notify_one();
  }
  bool idle() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.empty() && running_ == 0 && done_.empty();
  }
  std::vector<std::unique_ptr<Job>> take() {
    std::unique_lock<std::mutex> lock(mutex_);
    idle_.wait(lock, [&] { return queue_.empty() && running_ == 0; });
    std::vector<std::unique_ptr<Job>> out;
    std::swap(out, done_);
    return out;
  }

 private:
  void run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      rs::wait_for_work(work_, lock, [&] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        return;  // stopping, and everything queued has run
      }
      std::unique_ptr<Job> job = std::move(queue_.front());
      queue_.pop_front();
      ++running_;
      lock.unlock();
      hub_->run_job(*job);
      lock.lock();
      --running_;
      done_.push_back(std::move(job));
      if (queue_.empty() && running_ == 0) {
        idle_.notify_all();
      }
    }
  }

  Hub *hub_;
  mutable std::mutex mutex_;
  std::condition_variable work_;
  std::condition_variable idle_;
  std::deque<std::unique_ptr<Job>> queue_;
  std::vector<std::unique_ptr<Job>> done_;
  unsigned running_ = 0;
  bool stopping_ = false;
  std::thread thread_;
};

inline bool Hub::tick_due(const Conn &c, std::uint64_t now_ns) const {
  if (config_.publish_period_ns == 0 || !c.schedule_started) {
    return true;
  }
  return now_ns + config_.publish_period_ns / 4 >= c.next_due_ns;
}

inline std::uint64_t Hub::sample_queued_bytes(Conn &c) {
  const std::uint64_t queued = transport_->queued_bytes(c.id);
  c.s.max_queued_bytes =
      std::max({c.s.max_queued_bytes, queued, transport_->max_queued_bytes(c.id)});
  return queued;
}

#if SCENEWIRE_DEV_PATHS
inline void Hub::log_line(Conn &c, const std::string &line) {
  if (c.log == nullptr) {
    return;
  }
  std::fwrite(line.data(), 1, line.size(), c.log);
  std::fputc('\n', c.log);
  // P3-SP: flushed once per frame callback (flush_taps), not per line.
}
#endif

}  // namespace rs2
}  // namespace grc

#pragma GCC visibility pop
