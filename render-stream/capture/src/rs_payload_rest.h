// payload bodies compressed at rest.
//
// A GRT1 texture body (the decoded variant, and a `block` variant) is coded once, where it is
// built: on the texture worker under GRC_TEXTURE_WORKERS=<N> (every copy, small ones included),
// on the hook's own thread under `sync` (the worker's job run inline). The coding is the host's
// first HTTP coding, GRC_HTTP_ENCODING's first entry (zstd under the default `zstd,gzip`; `off`
// codes nothing), and a body is kept coded only when that makes it smaller. From then on the
// mirror, every snapshot's payload map and the served set share that one coded body (rs_captured.h
// PayloadBytes); no identity copy is held beside it. The content hash and every `payload_bytes`
// stay the identity payload's.
//
// A GET whose Accept-Encoding takes the stored coding is answered with the stored bytes. One that
// takes only the host's second coding (a plain-http LAN page's Chromium sends `gzip, deflate`) is
// answered with the sibling body, made for it when needed ("Sibling coding" below). Every other reader of the identity
// content -- a GET or carrier request that takes neither, the store directory's file, an inline
// record, the lazy Basis encode, a sabotage's corruption -- inflates it on its own thread through
// identity_of(): a zstd (or gzip) decompress of bytes already in memory, never a texture decode,
// never kept (no TTL, no identity copy). Each is counted per site.
//
// Sibling coding. GRC_HTTP_ENCODING may name a second coding (the default `zstd,gzip` does): the
// sibling. It is made on demand: publishing or hinting a coded body costs no encode, because most
// receivers fetch only one form of a texture, often in the stored coding. The first GET that takes
// only the second coding starts the body's one encode on the host's sibling pool, and its result is
// kept on the body beside the at-rest form (two small coded bodies, never an identity copy). The
// encode runs off the hooks, the frame callback and the I/O thread, once per body.
//
// The encode is streamed, so that first GET does not wait for it. For the default pair (zstd at
// rest, gzip sibling) one thread inflates the zstd body while a parallel deflate
// (http_coding::gzip_parallel: blocks of kSiblingBlockBytes on default_sibling_threads() threads,
// level kSiblingGzipLevel) follows it, and each finished block is appended in order to the encode's
// BodyStream (rs_body_stream.h). The GET that started the encode, and any other that arrives before
// it ends, follow that stream (counted: `streamed`): each is answered at once with chunks of the one
// shared encode, never a second encode, never a wait. Once the encode ends, the chunks are spliced
// once into the kept body and later requests get it whole. A GET whose encode was refused, or that
// comes after the encode failed or was dropped at stream end, gets the identity at once (counted:
// `misses`). An encode whose result is not smaller keeps nothing, but readers already following it
// get the whole (larger) member.
//
// A carrier fetches whole bodies and cannot follow a stream, so its requests need the sibling made
// beforehand. While at least one view connection is on such a carrier
// (ResourceSource::whole_body_viewer), every coded body is queued as it becomes servable, and the
// first such connection queues the bodies already held. A carrier request that still finds none is
// answered identity (a miss) and starts the encode for the next one.
//
// Waiting encodes run in SiblingPriority order, first come first served within one priority, and a
// request with a higher priority moves an encode that has not started. A host with no live listener,
// or with one coding, never makes one.
//
// Mesh and shader payloads, KTX2 bodies and anything neither GRT1 nor GOM1 are never coded. Nothing here runs
// while no stream is armed: the hooks build no body then.
//
// Engine-free and thread-safe (atomics; the config is set at arm, before any hook builds a body).
#ifndef GRC_RS_PAYLOAD_REST_H
#define GRC_RS_PAYLOAD_REST_H

#include "rs_page_allocator.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "rs_body_stream.h"
#include "rs_captured.h"

namespace grc {
namespace rs {

struct RestConfig {
  RestCoding coding = RestCoding::Identity;  // what entry.cpp sets from GRC_HTTP_ENCODING
  // GRC_AT_REST_FAULT=keep-identity (a sabotage, never on the wire): the coded body is made, and
  // the identity body is kept beside it, so served-at-rest must fail.
  bool keep_identity = false;
  // GRC_HTTP_ENCODING's second entry: the coding a served body's sibling is made in (Identity:
  // none, e.g. a single coding or `off`).
  RestCoding sibling = RestCoding::Identity;
};

void set_rest_config(const RestConfig &config);
RestConfig rest_config();
const char *rest_coding_token(RestCoding coding);  // "identity", "zstd" or "gzip"

// GRC_AT_REST_FAULT: unset/empty, or `keep-identity`. False with `error` set otherwise.
bool parse_rest_fault(const char *value, bool *keep_identity, std::string *error);

// Whether `bytes` (a whole payload) is a GRT1 or GOM1 payload long enough to code (render-stream.md "Out-of-band resources": a mesh or shader payload, and any short body, stays as it is).
bool rest_codable(const std::uint8_t *data, std::size_t size);

// Codes `*bytes` (an identity body, just built and hashed, not yet shared with another thread) at
// rest under the configured coding. Replaces it with the coded body when that is smaller; marks it
// tried either way. A null, already coded or non-GRT1/GOM1 body is left as it is (other bodies: tried).
void code_at_rest(PayloadPtr *bytes);

// Who inflated a coded body (the counters' index).
enum class InflateSite : std::uint8_t {
  Get,       // an HTTP GET or carrier request that does not take the stored coding
  Store,     // the store directory's file (the file writer thread)
  Inline,    // an inline resource record (file recording, live transaction)
  Basis,     // the lazy Basis encode's source (the encode pool)
  Sabotage,  // a sabotage's corrupted copy
  Restore,   // a released path-less texture restored to the dummy at disarm
  Sibling,   // the source of a sibling coding's encode (the sibling pool)
  Preview,   // the post-publication loading-preview worker (a block body's front, or the body itself)
  kCount,
};
const char *inflate_site_name(InflateSite site);

// The identity payload of `body`: `body` itself when it is not coded, otherwise a fresh inflated
// copy (counted under `site`; the keep-identity sabotage's kept body instead, uncounted). Null for
// a null body, or when the inflate fails (counted as `inflate_failed`), and for a recipe whose
// payload is not made: a reader on a worker calls materialized() first (rs_payload_recipe.h).
std::shared_ptr<const PageBytes> identity_of(const PayloadPtr &body,
                                                             InflateSite site);

// The front of a body's identity payload: `size` is the whole payload's, `ready` how many leading
// bytes of `data` are valid (the rest must not be read).
struct IdentityFront {
  std::shared_ptr<const void> hold;  // owns `data`; null when there is no payload
  const std::uint8_t *data = nullptr;
  std::size_t size = 0;
  std::size_t ready = 0;
};
// identity_of() for a reader that wants leading bytes only. `needed(data, ready)` is asked, as the
// payload appears, how many leading bytes are wanted; it may first want the header and then more.
// The inflate stops once they are there. Null for a null body or a failed inflate, a cut-off body
// included wherever it is cut; damage inside the coded blocks is noticed only in the part that was
// inflated. A body not held in zstd is given whole. Counted under `site` with the bytes inflated.
IdentityFront identity_front(
    const PayloadPtr &body, InflateSite site,
    const std::function<std::size_t(const std::uint8_t *data, std::size_t ready)> &needed);

struct RestStats {
  std::uint64_t coded = 0;        // bodies kept coded
  std::uint64_t not_smaller = 0;  // GRT1 bodies tried whose coding did not shrink them
  std::uint64_t in_bytes = 0;     // the identity bytes of the coded bodies
  std::uint64_t out_bytes = 0;    // their coded bytes
  std::uint64_t code_ns = 0;      // time spent coding (tried bodies)
  std::uint64_t code_main_thread = 0;  // of the tried bodies, those coded on the main thread
  struct Inflate {
    std::uint64_t count = 0;
    std::uint64_t coded_bytes = 0;
    std::uint64_t identity_bytes = 0;
    std::uint64_t ns = 0;
  };
  Inflate inflate[static_cast<std::size_t>(InflateSite::kCount)];
  std::uint64_t inflate_failed = 0;
  struct Sibling {
    std::uint64_t made = 0;         // sibling bodies kept
    std::uint64_t not_smaller = 0;  // encodes whose result did not shrink the identity (failed)
    std::uint64_t failed = 0;       // encodes that failed outright (inflate or coder)
    std::uint64_t dropped = 0;      // encodes queued but never run (the pool stopped first)
    std::uint64_t in_bytes = 0;     // identity bytes of the bodies kept
    std::uint64_t out_bytes = 0;    // their sibling bytes
    std::uint64_t ns = 0;           // time spent coding (inflate excluded: inflate.sibling)
    std::uint64_t misses = 0;       // requests for the second coding served identity (none to give)
    std::uint64_t streamed = 0;     // GETs that followed an encode in progress
  } sibling;
};
RestStats rest_stats();
void reset_rest_stats();
// Marks the calling thread as the engine's main thread for code_main_thread (entry.cpp, at arm).
void set_rest_main_thread();

// The sibling coding's body (rs_captured.h PayloadBytes::sibling). Guarded by the module's mutex.
struct RestSibling {
  enum class State : std::uint8_t { Pending, Ready, Failed } state = State::Pending;
  RestCoding coding = RestCoding::Identity;
  std::shared_ptr<const PageBytes> bytes;  // Ready: the coded body
  std::shared_ptr<BodyStream> stream;                      // Pending: the encode as it is made
};

// The streamed gzip sibling's deflate. Level 3 by measurement on a 40.7 MB RGBA atlas: a few
// times faster than level 6 per block for 1.3x the size, so four threads finish it about as fast
// as a LAN link carries it.
constexpr int kSiblingGzipLevel = 3;
constexpr std::size_t kSiblingBlockBytes = std::size_t{1} << 20;
// min(4, hardware threads - 1), at least 1: a short burst once per new large body.
int default_sibling_threads();
// Tests and benches: the deflate's level, block size and threads (0 or less: the defaults).
void set_sibling_tuning(int level, std::size_t block_bytes, int threads);
// The stream's end: encodes in flight stop at their next block (failed, counted as dropped) and
// readers following them are ended. Cleared when the next stream opens its sibling pool.
void set_sibling_cancel(bool cancel);

// Queues `work` on the host's sibling pool; false when it cannot (the work is then dropped, never
// run on the caller's thread).
using SiblingSubmit = std::function<bool(std::function<void()>)>;

// Which waiting encode runs next, best first: one a GET is following, one of a published body, one
// of a body that is only hinted.
enum class SiblingPriority : std::uint8_t { Demand, Published, Hinted };
constexpr std::size_t kSiblingPriorities = 3;

// The encodes waiting for a sibling pool. Each is submitted once, as a turn: a turn runs the best
// encode waiting when its time comes, so moving one never submits it again. A turn the pool drops
// or refuses ends an encode as failed.
class SiblingQueue;
std::shared_ptr<SiblingQueue> make_sibling_queue(SiblingSubmit submit);

// Queues `body`'s one sibling encode when the host has a second coding and `body` is coded at rest
// in another one, or moves it forward when it already waits in `queue` behind `priority`. Cheap: no
// coding on the caller's thread. False when nothing was queued (no queue, not applicable, already
// started for this body, or refused: a refused encode counts as dropped and the body is served
// identity to second-coding readers). The submit runs with no lock of this module held; it may take
// the pool's locks and wake readers, so a caller holds none of its own that those could want.
bool start_sibling(const PayloadPtr &body, const std::shared_ptr<SiblingQueue> &queue,
                   SiblingPriority priority);

// The bytes `body` holds beside its own: its form in the host's second coding, 0 when none is made,
// and for a recipe the finished body with its second form. A size probe for memory
// accounting: it is not a request, so it counts nothing and starts nothing.
std::uint64_t sibling_held_bytes(const PayloadPtr &body);
// Told of each sibling body as it is made, on the thread that made it and with no lock of this module
// held. Removing an observer waits for a call that is running.
class SiblingObserver {
 public:
  virtual void sibling_made(const PayloadPtr &body) = 0;

 protected:
  ~SiblingObserver() = default;
};
void add_sibling_observer(SiblingObserver *observer);
void remove_sibling_observer(SiblingObserver *observer);
// Moves after any body's sibling_held_bytes() changed. A caller that reads it before the sizes
// can keep a sum of them until it moves.
std::uint64_t sibling_generation();
// Moves it, for a body that gained other bytes beside its own (rs_payload_recipe.h).
void note_held_change();

// `body` in `coding` when that is its sibling and made. Otherwise null, and when `stream` is given
// and the encode is still running, *stream is set to it (follow it: counted as streamed). Never
// waits, never codes. A null answer with no stream for the host's second coding counts as a miss.
std::shared_ptr<const PageBytes> sibling_body(const PayloadPtr &body, RestCoding coding,
                                                              std::shared_ptr<BodyStream> *stream);
// sibling_body without a stream: a whole body or null (a carrier's lookup).
std::shared_ptr<const PageBytes> sibling_bytes(const PayloadPtr &body, RestCoding coding);

// served-at-rest's census of what a holder keeps: each distinct GRT1 body once.
struct RestCensus {
  std::uint64_t bodies = 0;
  std::uint64_t coded = 0;
  std::uint64_t not_smaller = 0;  // tried, identity (did not shrink)
  std::uint64_t untried = 0;      // identity, never tried while a coding was on (a missed path)
  // Identity bytes held for bodies that are (or should have been) coded: a coded body's kept
  // identity copy, and an untried body's own bytes. The check wants 0.
  std::uint64_t identity_bytes_held = 0;
  std::uint64_t recipes = 0;         // held as a recipe; once made, the finished body is a body too
  std::uint64_t held_bytes = 0;      // what the bodies hold in memory
  std::uint64_t identity_bytes = 0;  // what they would hold as identity
  // Allocated beyond their sizes (vector capacity): memory held that held_bytes does not show.
  std::uint64_t capacity_slack_bytes = 0;
  // Sibling bodies made, and their bytes (held beside the at-rest body, outside held_bytes).
  std::uint64_t siblings = 0;
  std::uint64_t sibling_bytes = 0;
  std::uint64_t preview_bytes = 0;  // page previews kept with decoded bodies, outside held_bytes
  // Counts `body` once per distinct pointer (`seen` is the caller's dedup set).
  void add(const PayloadPtr &body, std::unordered_set<const void *> *seen);
};

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_PAYLOAD_REST_H
