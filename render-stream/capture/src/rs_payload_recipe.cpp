#include "rs_payload_recipe.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "rs_payload_rest.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_texture_payload.h"

namespace grc::rs {

class PayloadRecipe {
 public:
  enum class State : std::uint8_t { Idle, Pending, Running, Made };

  PayloadRecipe(std::string h, PayloadPtr b, std::string bh) : hash(std::move(h)), block_hash(std::move(bh)), block(std::move(b)) {}
  PayloadRecipe(const PayloadRecipe &) = delete;
  PayloadRecipe &operator=(const PayloadRecipe &) = delete;

  const std::string hash;
  const std::string block_hash;
  DecodedDemand::Image image;
  std::shared_ptr<const DecodedFrom> from;

  // State, result and end of the job change together under `mutex`.
  std::mutex mutex;
  std::condition_variable ended;
  State state = State::Idle;
  PayloadPtr block;  // null once Made
  PayloadPtr made;
  std::shared_ptr<BodyStream> job;  // Pending and Running
  bool asked = false;  // the job runs for a request, whoever is connected when its turn comes
  std::vector<std::shared_ptr<HeldBytes>> holders;
};

namespace {

std::atomic<bool> g_allowed{false};
std::atomic<std::uint64_t> g_inline_max{0};
std::atomic<int> g_whole_body_viewers{0};
std::mutex g_demand_mutex;
DecodedDemand g_demand;

std::mutex g_submit_mutex;
RecipeSubmit g_submit;

// Decoded hash -> its one live body.
std::mutex g_live_mutex;
std::unordered_map<std::string, std::weak_ptr<const PayloadBytes>> g_live;
std::size_t g_live_sweep = 256;

std::weak_ptr<const PayloadBytes> &live_slot_locked(const std::string &hash) {
  if (g_live.size() >= g_live_sweep) {
    std::erase_if(g_live, [](const auto &entry) { return entry.second.expired(); });
    g_live_sweep = std::max<std::size_t>(256, 2 * g_live.size());
  }
  return g_live[hash];
}

struct {
  std::atomic<std::uint64_t> held{0}, identity_bytes{0}, made{0}, failed{0}, dropped{0}, ns{0};
} g_stats;

DecodedDemand::Image image_of(const PayloadCopy &copy) {
  const std::string &format = copy.block_format;
  const auto is = [&format](const char *prefix) { return format.rfind(prefix, 0) == 0; };
  const char *family = is("DXT") ? "s3tc" : is("RGTC") ? "rgtc" : is("BPTC") ? "bptc"
                       : is("ETC") ? "etc2" : is("ASTC") ? "astc" : "";
  return DecodedDemand::describe(family, copy.width, copy.height);
}

bool astc_format(const std::string &format) { return format.rfind("ASTC", 0) == 0; }

// The payload by its recipe, as the texture copy makes it: null unless it has the recipe's hash.
PayloadPtr make_payload(const PayloadRecipe &recipe, const PayloadPtr &source, std::uint64_t identity_bytes) try {
  const DecodedShape &shape = recipe.from->shape;
  auto payload = std::make_shared<PayloadBytes>();
  {
    const auto block = identity_of(source, InflateSite::Get);
    if (block == nullptr) return nullptr;
    const DecodedPixels pixels = decode_block_payload(*block, shape);
    if (pixels.data == nullptr) return nullptr;
    payload_header(payload_meta(image_format_name(shape.format), shape.width, shape.height, shape.mipmaps,
                                static_cast<std::int64_t>(pixels.size)), pixels.size, payload.get());
    payload->insert(payload->end(), pixels.data, pixels.data + pixels.size);
  }
  if (payload->size() != identity_bytes || sha256_hex(payload->data(), payload->size()) != recipe.hash) {
    return nullptr;
  }
  payload->decoded_from = recipe.from;
  PayloadPtr out = std::move(payload);
  code_at_rest(&out);
  return out;
} catch (const std::bad_alloc &) {
  return nullptr;
}

void add_bytes(HeldBytes *holder, std::uint64_t bytes) {
  const std::uint64_t now = holder->total.fetch_add(bytes) + bytes;
  std::uint64_t max = holder->max.load();
  while (max < now && !holder->max.compare_exchange_weak(max, now)) {}
}

// Installs `made`, or leaves the recipe idle again when it is null, and tells everyone waiting. Nothing
// happens to a recipe that has its bytes, nor, given a `queued` job, unless that one still waits to run.
bool end_job(PayloadRecipe *recipe, PayloadPtr made, const std::shared_ptr<BodyStream> &queued = nullptr) {
  const bool ok = made != nullptr;
  std::shared_ptr<BodyStream> job;
  PayloadPtr block;  // freed outside the lock
  {
    std::lock_guard<std::mutex> lock(recipe->mutex);
    if (recipe->state == PayloadRecipe::State::Made) return false;
    if (queued != nullptr && (recipe->state != PayloadRecipe::State::Pending || recipe->job != queued)) return false;
    recipe->state = ok ? PayloadRecipe::State::Made : PayloadRecipe::State::Idle;
    if (ok) {
      recipe->made = std::move(made);
      block = std::move(recipe->block);
      for (const auto &holder : recipe->holders) {
        holder->made.fetch_add(recipe->made->held_bytes());
        add_bytes(holder.get(), recipe->made->held_bytes());
      }
    }
    job = std::move(recipe->job);
    recipe->asked = false;
  }
  if (ok) note_held_change();  // the body holds bytes beside itself now
  recipe->ended.notify_all();
  if (job != nullptr) job->finish(ok);
  return true;
}

// Makes the payload from `block` and ends the job, which the caller has set Running.
void run_claimed(const PayloadPtr &body, const PayloadPtr &block) {
  PayloadRecipe *recipe = body->recipe.get();
  const auto t0 = std::chrono::steady_clock::now();
  PayloadPtr made = make_payload(*recipe, block, body->identity_bytes);
  g_stats.ns.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
  (made != nullptr ? g_stats.made : g_stats.failed).fetch_add(1, std::memory_order_relaxed);
  end_job(recipe, std::move(made));
}

// Runs a queued job unless another thread has it, or drops it when nobody needs the body now.
void run_queued(const PayloadPtr &body) {
  PayloadRecipe *recipe = body->recipe.get();
  PayloadPtr block;
  std::shared_ptr<BodyStream> dropped;
  {
    std::lock_guard<std::mutex> lock(recipe->mutex);
    if (recipe->state != PayloadRecipe::State::Pending) return;
    // A viewer states its need before it looks for the job, so under this lock one of the two sees it.
    if (!recipe->asked && !recipe_needed(body)) {
      // Ended here, so whoever asks from now on starts a job of their own.
      recipe->state = PayloadRecipe::State::Idle;
      dropped = std::move(recipe->job);
    } else {
      recipe->state = PayloadRecipe::State::Running;
      block = recipe->block;
    }
  }
  if (dropped != nullptr) {
    g_stats.dropped.fetch_add(1, std::memory_order_relaxed);
    recipe->ended.notify_all();
    dropped->finish(false);
    return;
  }
  run_claimed(body, block);
}

RecipeSubmit submitter() {
  std::lock_guard<std::mutex> lock(g_submit_mutex);
  return g_submit;
}

// A queued job. Destroyed without having run, it leaves the recipe as it was before the request.
struct Task {
  Task(PayloadPtr b, std::shared_ptr<BodyStream> j) : body(std::move(b)), job(std::move(j)) {}
  Task(const Task &) = delete;
  Task &operator=(const Task &) = delete;
  ~Task() {
    if (body != nullptr && end_job(body->recipe.get(), nullptr, job)) {
      g_stats.dropped.fetch_add(1, std::memory_order_relaxed);
    }
  }
  void run() {
    if (!submitter()) return;
    run_queued(body);
    body.reset();
  }
  PayloadPtr body;
  std::shared_ptr<BodyStream> job;
};

}  // namespace

void set_recipe_policy(bool allowed, std::uint64_t inline_max_bytes) {
  g_inline_max.store(inline_max_bytes, std::memory_order_relaxed);
  set_decoded_demand({});
  g_allowed.store(allowed, std::memory_order_release);
}

void set_recipe_submit(RecipeSubmit submit) {
  std::lock_guard<std::mutex> lock(g_submit_mutex);
  g_submit = std::move(submit);
}

void set_decoded_demand(const DecodedDemand &demand) {
  std::lock_guard<std::mutex> lock(g_demand_mutex);
  g_demand = demand;
}

DecodedDemand decoded_demand() {
  std::lock_guard<std::mutex> lock(g_demand_mutex);
  return g_demand;
}

void count_whole_body_viewer(int change) {
  g_whole_body_viewers.fetch_add(change, std::memory_order_acq_rel);
}

bool recipe_wanted(const PayloadCopy &copy) {
  if (!g_allowed.load(std::memory_order_acquire) || copy.status != "ok" || copy.source_format < 0 ||
      copy.decoder_unproven || copy.block_bytes == nullptr || copy.block_hash.empty() || astc_format(copy.block_format) ||
      g_whole_body_viewers.load(std::memory_order_acquire) > 0 ||
      static_cast<std::uint64_t>(copy.payload_bytes) <= g_inline_max.load(std::memory_order_relaxed)) {
    return false;
  }
  const RestConfig rest = rest_config();
  const DecodedDemand demand = decoded_demand();
  return rest.coding != RestCoding::Identity && !rest.keep_identity && demand.viewers &&
         !demand.needs(image_of(copy));
}

PayloadPtr make_recipe(PayloadCopy *copy, std::shared_ptr<const PagePreviews> previews) {
  if (copy->decoder_unproven || copy->block_bytes == nullptr || copy->hash.empty() || astc_format(copy->block_format) || !has_block_decoder()) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_live_mutex);
  auto &slot = live_slot_locked(copy->hash);
  if (PayloadPtr held = slot.lock()) {
    if (held->recipe != nullptr && held->recipe->block_hash == copy->block_hash) {
      if (PayloadPtr block = held->decoded_from->block.lock()) copy->block_bytes = std::move(block);
    } else if (unmade(held)) {
      return nullptr;
    }
    return held;
  }
  auto recipe = std::make_shared<PayloadRecipe>(copy->hash, copy->block_bytes, copy->block_hash);
  recipe->image = image_of(*copy);
  auto from = std::make_shared<DecodedFrom>();
  from->shape = {copy->source_format, copy->format, static_cast<std::uint32_t>(copy->width),
                 static_cast<std::uint32_t>(copy->height), copy->mipmaps};
  from->block = copy->block_bytes;
  from->previews = std::move(previews);
  recipe->from = from;
  auto body = std::make_shared<PayloadBytes>();
  body->identity_bytes = static_cast<std::uint64_t>(copy->payload_bytes);
  body->decoded_from = std::move(from);
  body->recipe = std::move(recipe);
  slot = body;
  g_stats.held.fetch_add(1, std::memory_order_relaxed);
  g_stats.identity_bytes.fetch_add(body->identity_bytes, std::memory_order_relaxed);
  return body;
}

PayloadPtr share_body(const std::string &hash, PayloadPtr made) {
  if (!g_allowed.load(std::memory_order_acquire) || made == nullptr || hash.empty()) return made;
  PayloadPtr held;
  {
    std::lock_guard<std::mutex> lock(g_live_mutex);
    auto &slot = live_slot_locked(hash);
    held = slot.lock();
    if (held == nullptr) {
      slot = made;
      return made;
    }
  }
  if (held->recipe != nullptr) end_job(held->recipe.get(), std::move(made));
  return held;
}

PayloadPtr settled(const PayloadPtr &body) {
  if (body == nullptr || body->recipe == nullptr) return body;
  std::lock_guard<std::mutex> lock(body->recipe->mutex);
  return body->recipe->made != nullptr ? body->recipe->made : body;
}

bool unmade(const PayloadPtr &body) {
  return body != nullptr && body->recipe != nullptr && settled(body) == body;
}

std::shared_ptr<BodyStream> materialize(const PayloadPtr &body, bool asked) {
  if (body == nullptr || body->recipe == nullptr) return nullptr;
  std::shared_ptr<BodyStream> job;
  {
    std::lock_guard<std::mutex> lock(body->recipe->mutex);
    if (body->recipe->state != PayloadRecipe::State::Made) body->recipe->asked |= asked;
    if (body->recipe->state != PayloadRecipe::State::Idle) return body->recipe->job;
    body->recipe->state = PayloadRecipe::State::Pending;
    job = body->recipe->job = std::make_shared<BodyStream>();
  }
  const RecipeSubmit submit = submitter();
  auto task = std::make_shared<Task>(body, job);
  if (submit && submit([task] { task->run(); })) return job;
  task.reset();  // refused: the recipe is idle again and whoever shares the job is told
  return nullptr;
}

PayloadPtr materialized(const PayloadPtr &body) {
  if (body == nullptr || body->recipe == nullptr) return body;
  PayloadRecipe &recipe = *body->recipe;
  PayloadPtr block;
  bool claimed = false;
  {
    std::lock_guard<std::mutex> lock(recipe.mutex);
    if (recipe.state == PayloadRecipe::State::Idle) recipe.job = std::make_shared<BodyStream>();
    if (recipe.state == PayloadRecipe::State::Idle || recipe.state == PayloadRecipe::State::Pending) {
      // Claimed under this lock: a queued task dropped from here on no longer ends the job.
      recipe.state = PayloadRecipe::State::Running;
      block = recipe.block;
      claimed = true;
    }
  }
  if (claimed) run_claimed(body, block);
  std::unique_lock<std::mutex> lock(recipe.mutex);
  recipe.ended.wait(lock, [&recipe] {
    return recipe.state == PayloadRecipe::State::Idle || recipe.state == PayloadRecipe::State::Made;
  });
  return recipe.made;
}

bool recipe_needed(const PayloadPtr &body) {
  return body != nullptr && body->recipe != nullptr &&
         (g_whole_body_viewers.load(std::memory_order_acquire) > 0 ||
          decoded_demand().needs(body->recipe->image));
}

const std::string &recipe_hash(const PayloadPtr &body) {
  static const std::string *const none = new std::string();
  return body != nullptr && body->recipe != nullptr ? body->recipe->hash : *none;
}

void hold_bytes(const PayloadPtr &body, const std::shared_ptr<HeldBytes> &holder) {
  if (body == nullptr) return;
  add_bytes(holder.get(), body->held_bytes());
  if (body->recipe == nullptr) return;
  std::lock_guard<std::mutex> lock(body->recipe->mutex);
  body->recipe->holders.push_back(holder);
  if (body->recipe->made == nullptr) return;
  holder->made.fetch_add(body->recipe->made->held_bytes());
  add_bytes(holder.get(), body->recipe->made->held_bytes());
}

void release_bytes(const PayloadPtr &body, const std::shared_ptr<HeldBytes> &holder) {
  if (body == nullptr) return;
  holder->total.fetch_sub(body->held_bytes());
  if (body->recipe == nullptr) return;
  std::lock_guard<std::mutex> lock(body->recipe->mutex);
  auto &holders = body->recipe->holders;
  const auto it = std::find(holders.begin(), holders.end(), holder);
  if (it == holders.end()) return;
  holders.erase(it);
  if (body->recipe->made == nullptr) return;
  holder->made.fetch_sub(body->recipe->made->held_bytes());
  holder->total.fetch_sub(body->recipe->made->held_bytes());
}

PayloadPtr recipe_block(const PayloadPtr &body) {
  if (body == nullptr || body->recipe == nullptr) return nullptr;
  std::lock_guard<std::mutex> lock(body->recipe->mutex);
  return body->recipe->block;
}

RecipeStats recipe_stats() {
  RecipeStats out;
  out.held = g_stats.held.load(std::memory_order_relaxed);
  out.identity_bytes = g_stats.identity_bytes.load(std::memory_order_relaxed);
  out.made = g_stats.made.load(std::memory_order_relaxed);
  out.failed = g_stats.failed.load(std::memory_order_relaxed);
  out.dropped = g_stats.dropped.load(std::memory_order_relaxed);
  out.ns = g_stats.ns.load(std::memory_order_relaxed);
  return out;
}

void reset_recipe_stats() {
  for (auto *n : {&g_stats.held, &g_stats.identity_bytes, &g_stats.made, &g_stats.failed, &g_stats.dropped, &g_stats.ns}) {
    n->store(0, std::memory_order_relaxed);
  }
}

}  // namespace grc::rs
