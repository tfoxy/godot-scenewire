// Decoded texture payloads that are made only when someone needs them.
//
// A receiver that uploads a texture's `block` variant never fetches the decoded payload, yet every
// block texture has one: the wire names it by its hash. While every connected receiver takes the
// block variant of a texture, its decoded payload is hashed and then held as a recipe: a body with
// no bytes that knows its size and hash and keeps the block body it came from alive. Anything a
// hello does not settle counts as needing the decoded payload, and then the body is made at once.
//
// Making it later ("materializing") is the same work done later: the block body is inflated, decoded
// by the engine, checked against the hash and coded at rest at the same level. There is one job per
// body, on the texture workers. Requests that arrive meanwhile share it, and once it ends they are
// served from the finished body like any other. The finished body stays with the recipe, which then
// lets go of the block body.
//
// A recipe exists only for a payload that this process already made once, so a job that fails met
// something temporary (memory, a pool that stops). The recipe is then as it was, and the next request
// tries again.
//
// Only a worker makes a payload. Everything else asks materialize() for the job and looks again when
// it has ended: identity_of() of a recipe gives nothing until then.
//
// While recipes are allowed there is one live body per decoded hash, a recipe or the payload itself.
// Whoever brings the same payload again gets that body, and a recipe takes the bytes brought. So a
// payload map that holds a recipe without its bytes also holds its block body, which weighs itself.
// rs_hints.cpp weighs the block body for a hint that does not list it.
//
// Engine-free and thread-safe.
#ifndef GRC_RS_PAYLOAD_RECIPE_H
#define GRC_RS_PAYLOAD_RECIPE_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "rs_basis_demand.h"
#include "rs_body_stream.h"
#include "rs_captured.h"
#include "rs_texture_source.h"

namespace grc::rs {

struct PayloadCopy;

// What only this module and its accessors read of a recipe.
class PayloadRecipe;

// A stream's policy, at its start and end. `allowed`: live receivers with their own HTTP requests are
// all that reads bodies, and a pool runs materializations. A payload of at most `inline_max_bytes`
// is always made, because transactions carry it. Resets the demand.
void set_recipe_policy(bool allowed, std::uint64_t inline_max_bytes = 0);
// Queues a materialization; false when it cannot run. With none set no job starts, and a queued one ends
// without running.
using RecipeSubmit = std::function<bool(std::function<void()>)>;
void set_recipe_submit(RecipeSubmit submit);
// The union of what the connected receivers need decoded, and whether there is any receiver.
void set_decoded_demand(const DecodedDemand &demand);
DecodedDemand decoded_demand();
// A viewer whose carrier fetches whole bodies came (+1) or went (-1). There is none while recipes
// are made: such a carrier cannot wait for a body.
void count_whole_body_viewer(int change);

// Whether `copy`'s decoded payload may be held as a recipe now.
bool recipe_wanted(const PayloadCopy &copy);
// The recipe for `copy`'s decoded payload, with `copy->block_bytes` coded at rest already, or the live
// body of that payload, and the copy then shares its block body. Null when the payload must be made:
// ASTC, no decoder, a decoder this process has not used (PayloadCopy::decoder_unproven), or a live recipe without its bytes over another block payload.
PayloadPtr make_recipe(PayloadCopy *copy, std::shared_ptr<const PagePreviews> previews);
// The one live body of the payload `hash`: `made`, which has its bytes, unless there is one already.
PayloadPtr share_body(const std::string &hash, PayloadPtr made);

// `body`, or the finished body of a recipe that has been materialized.
PayloadPtr settled(const PayloadPtr &body);
// A recipe without its bytes.
bool unmade(const PayloadPtr &body);
// Starts the body's one job, or finds it running. The stream carries no bytes and ends with the job:
// look at settled() again then. Null when there is nothing to wait for (not a recipe, finished, or no
// pool takes the job). A job that is not `asked` for by a request is dropped when its turn comes and
// recipe_needed() is no longer true: the viewer it was for has gone.
std::shared_ptr<BodyStream> materialize(const PayloadPtr &body, bool asked = true);
// settled(), waiting for the job when needed; runs it here when no worker has started it. Null when
// the job failed. Only for worker threads.
PayloadPtr materialized(const PayloadPtr &body);
// Whether a receiver needs this body's bytes now, so it is made as it becomes servable.
bool recipe_needed(const PayloadPtr &body);
// The decoded hash of a recipe; empty for any other body.
const std::string &recipe_hash(const PayloadPtr &body);

// The bytes one holder's bodies have, the finished bodies of its recipes included, and their maximum.
// The job that finishes a body adds it as it installs it, so both are exact and reading walks nothing.
struct HeldBytes {
  std::atomic<std::uint64_t> total{0}, max{0};
  std::atomic<std::uint64_t> made{0};  // the part of `total` in finished bodies of recipes
};
// The holder has, or no longer has, this body. Once each per body.
void hold_bytes(const PayloadPtr &body, const std::shared_ptr<HeldBytes> &holder);
void release_bytes(const PayloadPtr &body, const std::shared_ptr<HeldBytes> &holder);
// The block body a recipe without its bytes keeps alive; null for any other body.
PayloadPtr recipe_block(const PayloadPtr &body);

struct RecipeStats {
  std::uint64_t held = 0;           // payloads held as a recipe instead of made
  std::uint64_t identity_bytes = 0; // their sizes
  std::uint64_t made = 0;           // materialized
  std::uint64_t failed = 0;         // jobs that did not give the payload
  std::uint64_t dropped = 0;        // queued and never run (the stream ended first)
  std::uint64_t ns = 0;             // time spent materializing
};
RecipeStats recipe_stats();
void reset_recipe_stats();

}  // namespace grc::rs

#endif  // GRC_RS_PAYLOAD_RECIPE_H
