#include "rs_dev_paths.h"
#include "rs_opacity.h"
#include "rs_hook_admission.h"
#include "rs_platform.h"
#include "hooks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>

#include "abi.h"
#include "iface.h"
#include "report.h"
#include "rs_canvas_texture_shim.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_standby.h"
#include "rs_particles_shim.h"
#include "rs_registry.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_shader_clock.h"
#include "rs_shader_payload.h"
#include "rs_texture_decode.h"
#include "rs_texture_memo.h"
#include "rs_texture_cache.h"
#include "rs_texture_delivery.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"
#include "rs_evict.h"
#include "rs_payload_rest.h"
#include "rs_texture_worker.h"
#include "rs_variant.h"

#include "hooks_internal.h"

namespace grc {

namespace {
//   136: virtual RID texture_2d_create(const Ref<Image> &) = 0;
using FnTexture2dCreate = RID (*)(void *, const Ref *);
//   144: virtual void texture_2d_update(RID, const Ref<Image> &, int) = 0;
using FnTexture2dUpdate = void (*)(void *, RID, const Ref *, int);
//   161: virtual void texture_set_path(RID p_texture, const String &p_path) = 0;
//   (G8kc, calibrator 10: the engine calls it after texture_2d_create with the res:// path,
//   compressed_texture.cpp:91-96, :158-161; installed only under GRC_TEXTURE_CACHE_DIR)
using FnTextureSetPath = void (*)(void *, RID, const void *);

constexpr size_t kMaxTextures = 32;
}  // namespace

namespace hooks_impl {

ImageFacts read_image(const Ref *image) {
  ImageFacts facts;
  if (image == nullptr || image->object == nullptr || !g_image_binds.available) {
    return facts;
  }
  int64_t value = 0;
  bool ok = true;
  ok = ok && call_int_getter(g_image_binds.get_width, image->object, &value);
  facts.width = ok ? value : -1;
  ok = ok && call_int_getter(g_image_binds.get_height, image->object, &value);
  facts.height = ok ? value : -1;
  ok = ok && call_int_getter(g_image_binds.get_format, image->object, &value);
  facts.format = ok ? value : -1;
  if (!g_iface.image_get_data)
    ok = ok && call_int_getter(g_image_binds.get_data_size, image->object, &value);
  facts.data_size = ok ? value : -1;
  facts.ok = ok;
  if (ok && g_image_binds.has_mipmaps != nullptr) {
    // A bool return: ptrcall writes one byte into the zeroed slot.
    value = 0;
    if (call_int_getter(g_image_binds.has_mipmaps, image->object, &value)) {
      facts.mipmaps_known = true;
      facts.mipmaps = (value & 0xff) != 0;
    }
  }
  if (g_iface.image_get_data) {
    facts.data_size = facts.mipmaps_known
        ? image_shape_bytes(facts.format, facts.width, facts.height, facts.mipmaps) : -1;
    facts.ok = facts.data_size > 0;
  }
  return facts;
}
}  // namespace hooks_impl

namespace {

rs::RegistryTextureFacts to_registry_facts(const ImageFacts &facts) {
  rs::RegistryTextureFacts out;
  if (facts.ok && facts.mipmaps_known && facts.width >= 1 && facts.width <= 65535 &&
      facts.height >= 1 && facts.height <= 65535 && facts.format >= 0 &&
      facts.format < rs::image_format_count()) {
    out.width = static_cast<int32_t>(facts.width);
    out.height = static_cast<int32_t>(facts.height);
    out.format = static_cast<int32_t>(facts.format);
    out.mipmaps = facts.mipmaps;
    out.known = true;
  }
  return out;
}

ImageCapture describe_image(const ImageFacts &facts, uint64_t rid, int64_t layer) {
  return {rid,         current_frame(), layer,        facts.ok,
          facts.width, facts.height,    facts.format, facts.data_size};
}

// The dummy server retains no current image after an update or replace. Keep only an engine
// reference here; all reference operations and image getters run outside the registry lock.
struct HeldImage {
  void *slot = nullptr;
  ~HeldImage() { if (slot) g_iface.ref_set_object(&slot, nullptr); }
};

rs::RegistryValue held_image_ref(void *object) {
  auto h = std::make_shared<HeldImage>();
  g_iface.ref_set_object(&h->slot, object);
  return rs::RegistryValue(h, g_iface.ref_get_object(&h->slot));
}

rs::RegistryValue held_image_get(void *server, uint64_t rid) {
  if (g_image_binds.texture_2d_get == nullptr) return nullptr;
  auto h = std::make_shared<HeldImage>();
  const GDExtensionConstTypePtr args[] = {&rid};
  g_iface.object_method_bind_ptrcall(g_image_binds.texture_2d_get, server, args, &h->slot);
  return rs::RegistryValue(h, g_iface.ref_get_object(&h->slot));
}

void hold_image_facts(rs::RegistryHoldInput *in, const ImageFacts &f) {
  in->width = f.width;
  in->height = f.height;
  in->format = f.format;
  in->mipmaps = f.mipmaps;
  in->bytes = f.data_size;
}

void hold_note_update(uint64_t rid, const Ref *image, int layer) {
  rs::RegistryHoldInput in;
  in.source = rs::HoldSource::Update;
  in.frame = current_frame();
  if (layer != 0) {
    in.pre = rs::HoldSkip::NotTexture2d;
  } else {
    const ImageFacts f = read_image(image);
    hold_image_facts(&in, f);
    in.pre = rs::hold_image_decision(image && image->object, f.ok && f.mipmaps_known,
                                     f.format, f.data_size);
    if (in.pre == rs::HoldSkip::None) {
      in.image = held_image_ref(image->object);
      if (!in.image) in.pre = rs::HoldSkip::NoImage;
    }
  }
  rs::registry_note_texture_update(rid, &in);
}

void hold_note_replace(void *self, uint64_t a, uint64_t b) {
  rs::RegistryHoldInput in;
  in.source = rs::HoldSource::Replace;
  in.frame = current_frame();
  const bool off_main = std::this_thread::get_id() != g_main_thread;
  in.thread = off_main ? 1 : 0;
  // Off-main getters wait on the main thread's queue; only a pending create can supply content.
  if (off_main) {
    in.pre = rs::HoldSkip::OffmainReplace;
  } else {
    in.image = held_image_get(self, b);
    const Ref image{const_cast<void *>(in.image.get())};
    const ImageFacts f = read_image(&image);
    hold_image_facts(&in, f);
    in.pre = rs::hold_image_decision(image.object != nullptr, f.ok && f.mipmaps_known,
                                     f.format, f.data_size);
    if (in.pre != rs::HoldSkip::None) in.image.reset();
  }
  rs::registry_note_replace(a, b, &in);
}

[[gnu::noinline]] void hold_note_offmain_create(uint64_t rid, const Ref *image,
                                              const ImageFacts &facts) {
  if (std::this_thread::get_id() == g_main_thread) return;
  if (!rs::hold_active()) return;
  rs::RegistryHoldInput in;
  in.frame = current_frame();
  hold_image_facts(&in, facts);
  in.pre = rs::hold_image_decision(image && image->object, facts.ok && facts.mipmaps_known,
                                   facts.format, facts.data_size);
  if (in.pre == rs::HoldSkip::None) {
    in.image = held_image_ref(image->object);
    if (!in.image) in.pre = rs::HoldSkip::NoImage;
  }
  rs::registry_note_pending(rid, &in);
}

// Q3 "Copy", steps 2-3: the GRT1 payload of `size` data bytes and its SHA-256, timed separately.
void build_payload(const std::string &meta, const uint8_t *data, int64_t size,
                   rs::PayloadCopy *copy, rs::PayloadPtr *bytes) {
  const uint64_t t0 = now_ns();
  auto payload = std::make_shared<rs::PayloadBytes>();
  rs::payload_header(meta, static_cast<uint64_t>(size), payload.get());
  payload->insert(payload->end(), data, data + size);
  const uint64_t t1 = now_ns();
  copy->hash = sha256_hex(payload->data(), payload->size());
  const uint64_t t2 = now_ns();
  copy->status = "ok";
  copy->payload_bytes = static_cast<int64_t>(payload->size());
  copy->copy_ns = static_cast<int64_t>(t1 - t0);
  copy->hash_ns = static_cast<int64_t>(t2 - t1);
  *bytes = std::move(payload);
}

// the payload of a host-decoded image. `copy` holds the source's
// facts; on success it becomes the decoded payload's (format, size), with `source_format` the
// format the host decoded from and `decode_ns` the seam's duplicate + decompress time. A decoded
// payload the policy still refuses (its format outside GRC_RESOURCE_FORMATS, or over
// GRC_RESOURCE_MAX_PAYLOAD_BYTES) keeps the source's facts, as the refusal it would otherwise be.
rs::PayloadCopy copy_decoded(rs::PayloadCopy copy, const rs::DecodeResult &decoded,
                             rs::PayloadPtr *bytes) {
  copy.decode_ns = decoded.decode_ns;
  if (decoded.format < 0 || decoded.format >= rs::image_format_count() ||
      !g_resource_policy.formats.permitted[decoded.format]) {
    copy.reason = "unsupported-format";
    return copy;
  }
  const int64_t expected = rs::expected_data_bytes(decoded.format, decoded.width, decoded.height,
                                                   decoded.mipmaps);
  if (expected < 0 || expected != decoded.data_size || decoded.data == nullptr) {
    copy.reason = "payload-unavailable";
    return copy;
  }
  const std::string meta =
      rs::payload_meta(rs::image_format_name(decoded.format), decoded.width, decoded.height,
                       decoded.mipmaps, decoded.data_size);
  if (rs::payload_size(meta, static_cast<uint64_t>(decoded.data_size)) >
      g_resource_policy.max_payload_bytes) {
    copy.reason = "payload-too-large";
    return copy;
  }
  build_payload(meta, decoded.data, decoded.data_size, &copy, bytes);
  copy.source_format = copy.format;
  copy.format = decoded.format;
  copy.width = decoded.width;
  copy.height = decoded.height;
  copy.mipmaps = decoded.mipmaps;
  copy.data_bytes = decoded.data_size;
  return copy;
}

// the hooked image as a GRT1 payload in its own format. Its
// hash is the cache's source key, and for a block source it is also the `block` variant.
struct SourcePayload {
  bool built = false;
  bool recalled = false;  // the session memo gave the whole derivation, its bodies at rest
  rs::PayloadCopy copy;  // hash, payload_bytes
  rs::PayloadPtr bytes;
  std::string format_name;
};

SourcePayload build_source_payload(int64_t source_format, int64_t width, int64_t height,
                                   bool mipmaps, int64_t source_bytes, const uint8_t *data) {
  SourcePayload out;
  const char *name = rs::image_format_name(source_format);
  if (name == nullptr || data == nullptr || source_bytes < 0) {
    return out;
  }
  out.format_name = name;
  const std::string meta = rs::payload_meta(name, width, height, mipmaps, source_bytes);
  build_payload(meta, data, source_bytes, &out.copy, &out.bytes);
  out.built = true;
  return out;
}

// Passthrough delivery (rs_texture_delivery.h): beside an ok host
// decode, the hooked block bytes as a GRT1 payload in their own block format, hashed here (the
// calling thread, or the worker that made the decode). `data` is the source image's own buffer,
// read only. Nothing happens unless a /9 stream runs a mode offering `block`, so every other
// stream's bytes are unchanged; a source whose size is not Godot's for its shape gets no variant
// (counted, never a wrong payload). G8kc: `prebuilt` is the same payload when the cache already
// built it for the source key.
void attach_block_variant(rs::PayloadCopy *copy, int64_t source_format, int64_t width,
                          int64_t height, bool mipmaps, int64_t source_bytes,
                          const uint8_t *data, const SourcePayload *prebuilt = nullptr) {
  if (!rs::texture_delivery_block_enabled() || copy->status != "ok" || copy->source_format < 0) {
    return;
  }
  const char *name = rs::image_format_name(source_format);
  const int64_t expected =
      name != nullptr ? rs::block_data_bytes(name, width, height, mipmaps) : -1;
  if (expected < 0 || expected != source_bytes || data == nullptr) {
    rs::texture_delivery_note_block(false, 0);
    return;
  }
  rs::PayloadCopy block;
  rs::PayloadPtr bytes;
  if (prebuilt != nullptr && prebuilt->built) {
    block = prebuilt->copy;
    bytes = prebuilt->bytes;
  } else {
    const std::string meta = rs::payload_meta(name, width, height, mipmaps, source_bytes);
    build_payload(meta, data, source_bytes, &block, &bytes);
  }
  copy->block_hash = block.hash;
  copy->block_format = name;
  copy->block_payload_bytes = block.payload_bytes;
  copy->block_bytes = std::move(bytes);
  rs::texture_delivery_note_block(true, static_cast<uint64_t>(block.payload_bytes));
}

// Derive beside the retained block variant, before coding the decoded base at rest.
void attach_opacity(rs::PayloadCopy *copy, const rs::PayloadPtr &base) {
  if (!rs::texture_opacity_enabled() || copy->block_hash.empty() || base == nullptr) return;
  const int stride = rs::payload_pixel_size(copy->format);
  // Only the engine's unorm8 decodes can prove exact alpha.
  if (copy->format != 5 && copy->format != 2 && copy->format != 3 && copy->format != 4) return;
  rs::TextureCache &cache = rs::texture_cache();
  const rs::CacheKey key{copy->block_hash, "opacity", "gom1/cell2"};
  rs::PageBytes map;
  std::string hash;
  if (cache.get(key, &map, &hash) != rs::CacheResult::Hit) {
    if (base->size() < 16) return;
    const auto *p = base->data();
    const std::size_t meta_len = std::uint32_t(p[8]) | (std::uint32_t(p[9]) << 8) |
        (std::uint32_t(p[10]) << 16) | (std::uint32_t(p[11]) << 24);
    const std::size_t offset = 16 + meta_len;
    if (offset > base->size()) return;
    const auto body = rs::encode_opacity(copy->width, copy->height, p + offset,
        base->size() - offset, stride, copy->format == 5 ? 3 : -1);
    if (body.empty()) return;
    map.assign(body.begin(), body.end());
    hash = sha256_hex(map.data(), map.size());
    cache.put(key, hash, map.data(), map.size(), "gom1");
  }
  copy->opacity_hash = hash;
  copy->opacity_payload_bytes = map.size();
  rs::PayloadPtr body = std::make_shared<rs::PayloadBytes>(std::move(map));
  rs::code_at_rest(&body);
  copy->opacity_bytes = std::move(body);
}

// the host decode through the persisted cache. The
// source key is the hash of the hooked image's own GRT1 payload; a verified file for (key,
// decoded, params) stands in for the engine's decompress, and a derived payload is stored. The
// cache is bypassed (outcome "uncached") while the perturb-decode sabotage is configured, so a
// warm cache can never hide it. With the cache off this is exactly texture_decode + copy_decoded.

rs::PayloadCopy derive_decoded(const rs::PayloadCopy &copy, rs::DecodeRequest request,
                               const uint8_t *src_data, rs::PayloadPtr *bytes, bool *handled,
                               SourcePayload *source, bool use_memo = false) {
  *handled = false;
  rs::TextureCache &cache = rs::texture_cache();
  const bool cached = cache.enabled();
  std::string outcome = cached ? "uncached" : "";
  rs::CacheKey key;
  bool keyed = false;
  // The memo's key is the block payload, which attach_block_variant() then reuses.
  const char *name = rs::image_format_name(copy.format);
  const bool memo = use_memo && name != nullptr && rs::texture_delivery_block_enabled() &&
                    rs::block_data_bytes(name, copy.width, copy.height, copy.mipmaps) == copy.data_bytes &&
                    !rs::texture_decode_perturb_active() && rs::texture_memo().active();
  if (cached || memo) {
    *source = build_source_payload(copy.format, copy.width, copy.height, copy.mipmaps,
                                   copy.data_bytes, src_data);
    if (memo && source->built) {
      rs::PayloadCopy out;
      if (rs::texture_memo().recall(source->copy.hash, source->bytes, &out, bytes)) {
        if (cached) out.cache_outcome = "hit";  // what the first derivation stored
        rs::texture_delivery_note_block(true, static_cast<uint64_t>(out.block_payload_bytes));
        source->recalled = true;
        *handled = true;
        return out;
      }
    }
    if (cached && source->built) {
      key.source = source->copy.hash;
      key.encoding = "decoded";
      key.params = engine_profile().decode_params_id;
      keyed = !rs::texture_decode_perturb_active();
    }
  }
  if (keyed) {
    rs::PageBytes data;
    std::string hash;
    const rs::CacheResult result = cache.get(key, &data, &hash);
    outcome = result == rs::CacheResult::Hit ? "hit"
              : result == rs::CacheResult::Corrupt ? "corrupt" : "miss";
    if (result == rs::CacheResult::Hit) {
      // The same facts copy_decoded derives from a decode: the D8 table's format, the source's shape.
      const int64_t target = rs::decode_target_format(copy.format);
      const int64_t expected =
          target >= 0 ? rs::expected_data_bytes(target, copy.width, copy.height, copy.mipmaps) : -1;
      const std::string meta =
          expected >= 0 ? rs::payload_meta(rs::image_format_name(target), copy.width, copy.height,
                                           copy.mipmaps, expected)
                        : std::string();
      if (expected >= 0 && target < rs::image_format_count() &&
          g_resource_policy.formats.permitted[target] &&
          rs::payload_size(meta, static_cast<uint64_t>(expected)) == data.size()) {
        if (g_resource_policy.limit_cached_decodes &&
            data.size() > g_resource_policy.max_payload_bytes) {
          outcome = "miss";  // as with no file: the decode below refuses it as payload-too-large
        } else {
          rs::PayloadCopy out = copy;
          out.status = "ok";
          out.decode_ns = 0;
          out.copy_ns = 0;
          out.hash_ns = 0;
          out.hash = hash;
          out.payload_bytes = static_cast<int64_t>(data.size());
          out.source_format = copy.format;
          out.format = target;
          out.data_bytes = expected;
          out.source_key = key.source;
          out.cache_outcome = "hit";
          out.decoder_unproven = !rs::texture_format_decoded(copy.format);
          *bytes = std::make_shared<rs::PayloadBytes>(std::move(data));
          *handled = true;
          return out;
        }
      } else {
        outcome = "corrupt";  // a file that verifies but is not this decode's payload: derive again
      }
    }
  }
  const rs::DecodeResult decoded = rs::texture_decode(request);
  if (!decoded.handled) {
    rs::PayloadCopy out = copy;
    out.decode_ns = decoded.decode_ns;
    return out;
  }
  *handled = true;
  rs::PayloadCopy out = copy_decoded(copy, decoded, bytes);
  out.source_key = cached && source->built ? source->copy.hash : std::string();
  out.cache_outcome = outcome;
  if (keyed && out.status == "ok" && *bytes != nullptr && !decoded.perturbed) {
    cache.put(key, out.hash, (*bytes)->data(), (*bytes)->size(), "grt");
  }
  return out;
}

// G8kc: an ok payload that needs no derivation is its own source: its hash is the D7 key.
void note_source_payload(rs::PayloadCopy *copy) {
  if (copy->status == "ok" && rs::texture_cache().enabled()) {
    copy->source_key = copy->hash;
    copy->cache_outcome = "source";
  }
}

// --- The texture worker path (rs_texture_worker.h) -------
//
// The hook keeps every fact-based decision of copy_payload (status, reason, shape, payload size)
// and hands only the content -- copy, decode, hash -- to a worker, on a copy-on-write duplicate of
// the Image (Image::_duplicate shares the engine's bytes; the engine copies on its next write).

// The duplicate's Ref slot; dropping it releases the duplicate on whichever thread does so.
struct ImageDuplicate {
  void *slot = nullptr;
  void *object = nullptr;
  ~ImageDuplicate() {
    if (slot != nullptr && g_iface.ref_set_object != nullptr) {
      g_iface.ref_set_object(&slot, nullptr);
    }
  }
};

std::shared_ptr<ImageDuplicate> duplicate_image(void *image) {
  if (image == nullptr || g_image_binds.duplicate == nullptr ||
      g_iface.object_method_bind_ptrcall == nullptr || g_iface.ref_get_object == nullptr ||
      g_iface.ref_set_object == nullptr) {
    return nullptr;
  }
  auto dup = std::make_shared<ImageDuplicate>();
  const uint8_t deep = 0;  // GDExtensionBool: duplicate(false)
  const void *args[] = {&deep};
  g_iface.object_method_bind_ptrcall(g_image_binds.duplicate, image, args, &dup->slot);
  dup->object = g_iface.ref_get_object(&dup->slot);
  return dup->object != nullptr ? dup : nullptr;
}

// Whether this copy goes to a worker: N workers, a running pool, a payload of at least min_bytes.
bool worker_copy(int64_t data_bytes) {
  return g_texture_workers.load(std::memory_order_acquire) > 0 && data_bytes >= 0 &&
         static_cast<uint64_t>(data_bytes) >=
             g_texture_worker_min_bytes.load(std::memory_order_acquire) &&
         rs::texture_worker_pool().running();
}

}  // namespace

rs::DecodedPixels hooks_decode_block(const rs::DecodedShape &shape, const uint8_t *data, std::size_t size) {
  rs::DecodedImage image =
      rs::texture_decode_bytes(shape.block_format, static_cast<int32_t>(shape.width),
                               static_cast<int32_t>(shape.height), shape.mipmaps, data, size);
  if (image.data == nullptr || image.format != shape.format) return {};
  return {std::move(image.hold), image.data, static_cast<std::size_t>(image.data_size)};
}

namespace {
// The worker side: exactly copy_payload's copy (or copy_decoded's decode) on the duplicate.
void run_texture_job(const rs::TextureJobPtr &job, std::shared_ptr<ImageDuplicate> dup,
                     rs::PayloadCopy base, bool decode, rs::DecodeRequest request,
                     const std::string &meta) {
  rs::PayloadPtr bytes;
  rs::PayloadCopy actual = base;
  bool recalled = false;
  auto pixels = image_bytes(dup->object, base.data_bytes);
  if (!pixels.data && g_iface.image_get_data) {
    actual.reason = "payload-unavailable";
  } else if (decode) {
    request.image = dup->object;
    bool handled = false;
    SourcePayload source;
    const uint8_t *src_data = pixels.data;
    actual = derive_decoded(base, request, src_data, &bytes, &handled, &source, true);
    recalled = source.recalled;
    if (recalled) {
      // Nothing left to derive.
    } else if (handled) {
      attach_block_variant(&actual, base.format, base.width, base.height, base.mipmaps,
                           base.data_bytes, src_data, &source);
      attach_opacity(&actual, bytes);
    } else {
      actual.reason = "unsupported-format";
    }
  } else {
    const uint8_t *data = pixels.data;
    if (data == nullptr) {
      actual.reason = "payload-unavailable";
    } else {
      build_payload(meta, data, base.data_bytes, &actual, &bytes);
      note_source_payload(&actual);
    }
  }
  dup.reset();  // the duplicate dies here, before the job is visible as done
  // TDR: the body's coding at rest is the job's last step, on this worker (rs_payload_rest.h).
  if (!recalled) {
    rs::rest_payloads(&actual, &bytes, true);
    // A copy that is not what was predicted fails the stream; the next one like it must not.
    if (decode && rs::TextureJob::same_facts(job->predicted(), actual)) rs::texture_memo().remember(actual, bytes);
  }
  job->finish(actual, std::move(bytes));
}

struct WarmTask : rs::WarmTaskBase {
  rs::TextureJobPtr job;
  std::shared_ptr<ImageDuplicate> dup;
  rs::PayloadCopy base;
  bool decode = false;
  rs::DecodeRequest request;
  std::string meta;

  void run() override {
    if (!claim_and_delay(rs::texture_worker_pool().delay_ms())) return;
    const uint64_t t0 = rs::warm_now_ns();
    run_texture_job(job, std::move(dup), base, decode, request, meta);
    const uint64_t t1 = rs::warm_now_ns();
    rs::warm_counters().note_done(t1, t1 - t0, job->mispredict());
  }
  void drop_source() override { dup.reset(); }
};

// Hands `predicted`'s content to a worker. False (nothing submitted) when the duplicate or the
// pool is unavailable: the caller then copies synchronously.
bool submit_texture_job(rs::PayloadCopy *predicted, const rs::PayloadCopy &base, const Ref *image,
                        bool decode, const rs::DecodeRequest &request, const std::string &meta,
                        rs::TextureJobPtr *job_out,
                        std::shared_ptr<rs::WarmTaskBase> *warm = nullptr) {
  const uint64_t t0 = now_ns();
  std::shared_ptr<ImageDuplicate> dup = duplicate_image(image->object);
  const uint64_t t1 = now_ns();
  if (dup == nullptr) {
    return false;
  }
  auto job = std::make_shared<rs::TextureJob>(*predicted);
  if (warm != nullptr) {
    auto task = std::make_shared<WarmTask>();
    task->job = job;
    task->dup = std::move(dup);
    task->base = base;
    task->decode = decode;
    task->request = request;
    task->meta = meta;
    if (!rs::texture_worker_pool().submit([task] { task->run(); }, false)) {
      return false;
    }
    *warm = std::move(task);
  } else if (!rs::texture_worker_pool().submit([job, dup, base, decode, request, meta]() mutable {
               run_texture_job(job, std::move(dup), base, decode, request, meta);
             })) {
    return false;
  }
  predicted->worker = true;
  predicted->dup_ns = static_cast<int64_t>(t1 - t0);
  *job_out = std::move(job);
  return true;
}
}  // namespace

namespace hooks_impl {

// Q3 "Copy", steps 1-3. Nothing is copied for an unreadable Image, a format
// outside GRC_RESOURCE_FORMATS or a payload over GRC_RESOURCE_MAX_PAYLOAD_BYTES.
// The GRT1 bytes go to `bytes` (G2b2: the texture mirror keeps them); null
// unless the copy is "ok". G8kw: under GRC_TEXTURE_WORKERS=<N> an "ok" copy may instead be a
// prediction whose content `*job` delivers (`bytes` then stays null).
rs::PayloadCopy copy_payload_identity(const ImageFacts &facts, const Ref *image,
                                      rs::PayloadPtr *bytes, rs::TextureJobPtr *job,
                                      std::shared_ptr<rs::WarmTaskBase> *warm = nullptr) {
  bytes->reset();
  job->reset();
  rs::PayloadCopy copy;
  copy.format = facts.format;
  copy.width = facts.width;
  copy.height = facts.height;
  copy.mipmaps_known = facts.mipmaps_known;
  copy.mipmaps = facts.mipmaps;
  copy.data_bytes = facts.data_size;
  if (!facts.ok || !facts.mipmaps_known || !g_image_binds.payload_available) {
    copy.reason = "payload-unavailable";
    return copy;
  }
  if (!rs::format_permitted(g_resource_policy.formats, facts.format, facts.height)) {
    if (rs::texture_decode_enabled() && facts.format >= 0 && facts.format < rs::image_format_count()) {
      // under GRC_TEXTURE_DECODE=engine the host-decode seam
      // (rs_texture_decode.cpp) turns a block-compressed image into an RGBA8/R8/RG8 payload with
      // the engine's own Image::decompress, on a duplicate; it declines everything else.
      const int64_t target = rs::decode_target_format(facts.format);
      if (target >= 0 && (target >= rs::image_format_count() ||
                          !g_resource_policy.formats.permitted[target])) {
        // G8f: a decode whose payload the policy would refuse is not run. BC6H and ASTC HDR
        // decode to half floats (RGBH, RGBAH), which only a GRC_RESOURCE_FORMATS naming them
        // admits; without that the texture keeps G8t's typed refusal and costs nothing.
        copy.reason = "unsupported-format";
        return copy;
      }
      rs::DecodeRequest request;
      request.format = facts.format;
      request.width = static_cast<int32_t>(facts.width);
      request.height = static_cast<int32_t>(facts.height);
      request.mipmaps = facts.mipmaps;
      request.image = image->object;
      request.frame = current_frame();
      if (target >= 0 && g_texture_workers.load(std::memory_order_acquire) > 0) {
        // The decode's outcome predicted from the decode table, its content left to a worker. A
        // decoded payload the policy would refuse stays synchronous (the refusal keeps the
        // source's facts and a measured decode_ns, as before).
        const int64_t expected =
            rs::expected_data_bytes(target, facts.width, facts.height, facts.mipmaps);
        const std::string meta =
            expected >= 0 ? rs::payload_meta(rs::image_format_name(target), facts.width,
                                             facts.height, facts.mipmaps, expected)
                          : std::string();
        if (expected >= 0 && target < rs::image_format_count() &&
            g_resource_policy.formats.permitted[target] &&
            rs::payload_size(meta, static_cast<uint64_t>(expected)) <=
                g_resource_policy.max_payload_bytes &&
            worker_copy(expected)) {
          rs::PayloadCopy predicted = copy;
          predicted.source_format = copy.format;
          predicted.format = target;
          predicted.data_bytes = expected;
          predicted.status = "ok";
          predicted.payload_bytes =
              static_cast<int64_t>(rs::payload_size(meta, static_cast<uint64_t>(expected)));
          if (submit_texture_job(&predicted, copy, image, true, request, meta, job, warm)) {
            return predicted;
          }
        }
      }
      bool handled = false;
      SourcePayload source;
      auto pixels = image_bytes(image->object, facts.data_size);
      if (!pixels.data && g_iface.image_get_data) {
        copy.reason = "payload-unavailable";
        return copy;
      }
      const uint8_t *src_data = pixels.data;
      rs::PayloadCopy out = derive_decoded(copy, request, src_data, bytes, &handled, &source);
      if (handled) {
        attach_block_variant(&out, facts.format, facts.width, facts.height, facts.mipmaps,
                             facts.data_size, src_data, &source);
        attach_opacity(&out, *bytes);
        return out;
      }
      copy.decode_ns = out.decode_ns;  // the cost of a decode that was tried and refused
    }
    copy.reason = "unsupported-format";
    return copy;
  }
  const int64_t expected =
      rs::expected_data_bytes(facts.format, facts.width, facts.height, facts.mipmaps);
  if (expected < 0 || expected != facts.data_size) {
    // The Image does not hold the bytes its shape implies: nothing safe to copy.
    copy.reason = "payload-unavailable";
    return copy;
  }
  const std::string meta = rs::payload_meta(rs::image_format_name(facts.format), facts.width,
                                            facts.height, facts.mipmaps, facts.data_size);
  if (rs::payload_size(meta, static_cast<uint64_t>(facts.data_size)) >
      g_resource_policy.max_payload_bytes) {
    copy.reason = "payload-too-large";
    return copy;
  }
  if (worker_copy(facts.data_size)) {
    // G8kw: the shape and size are final here; only the bytes and their hash are the worker's.
    rs::PayloadCopy predicted = copy;
    predicted.status = "ok";
    predicted.payload_bytes =
        static_cast<int64_t>(rs::payload_size(meta, static_cast<uint64_t>(facts.data_size)));
    if (submit_texture_job(&predicted, copy, image, false, rs::DecodeRequest(), meta, job, warm)) {
      return predicted;
    }
  }
  auto pixels = image_bytes(image->object, facts.data_size);
  const uint8_t *data = pixels.data;
  if (data == nullptr) {
    copy.reason = "payload-unavailable";
    return copy;
  }
  build_payload(meta, data, facts.data_size, &copy, bytes);
  note_source_payload(&copy);
  return copy;
}

// Whether the omit-op sabotage drops this texture call. The hook then leaves it
// out of the mirror and of the hook log's registry alike (the log still writes
// the line, marked omitted), so the two stay in agreement and the sabotage
// shows as pixels, not as texture-log-divergence.
bool omitted(const char *op) { return streaming() && mirror().omits(op, current_frame()); }

#if SCENEWIRE_DEV_PATHS
void test_reader_evidence() {  // g_test_reader_mutex held
  JsonWriter json;
  json.object_begin();
  uint64_t total = 0;
  for (const auto &entry : g_test_readers_after_release) total += entry.second;
  json.field("reader_after_release", static_cast<int64_t>(total));
  json.key("arms").array_begin();
  for (const auto &entry : g_test_readers_after_release) {
    json.object_begin();
    json.field("arm_index", static_cast<int64_t>(entry.first));
    json.field("reader_after_release", static_cast<int64_t>(entry.second));
    json.object_end();
  }
  json.array_end();
  json.object_end();
  const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
  if (dir != nullptr) write_file(path_join(dir, "reader-after-release.json"), json.take());
}
#endif

bool test_reader_delay(uint32_t ms, std::unique_lock<std::mutex> *guard) {
  if (ms == 0) return true;
  *guard = std::unique_lock<std::mutex>(g_test_reader_mutex);
  const uint64_t admitted_generation = g_test_released_generation;
#if SCENEWIRE_DEV_PATHS
  const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
  if (dir != nullptr) write_file(path_join(dir, "reader-delay-arm-" +
      std::to_string(admitted_generation + 1) + ".json"), "{\"pending\":true}");
#endif
  guard->unlock();
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  guard->lock();
  if (admitted_generation == g_test_released_generation) return true;
#if SCENEWIRE_DEV_PATHS
  ++g_test_readers_after_release[admitted_generation + 1];
  test_reader_evidence();
#endif
  return false;
}
}  // namespace hooks_impl

namespace {

bool reload_work() {
  return g_internal_any.load(std::memory_order_relaxed) != 0 && t_reload_scope;
}

// Call only after checking t_reload_scope: the temporary set belongs to the main thread.
bool reload_temp(uint64_t rid) {
  for (std::size_t i = 0; i < g_reload_temp_count; ++i) {
    if (g_reload_temps[i] == rid) return true;
  }
  return false;
}

// --- texture_set_path ----------------------------------
//
// The engine calls texture_set_path(rid, "res://...") right after texture_2d_create on the loading
// thread (compressed_texture.cpp:91-96, :158-161), so the path of a texture is known to the hook.
// The registry holds the engine String without decoding it on the loading thread. Under
// GRC_TEXTURE_CACHE_DIR the arm also records decoded calls for texture-cache.json and
// counters.json `captured.texture_set_path`.

// Keeps only the small facts the evidence needs: the payload bytes (the block variant's, the
// worker job's) must not stay alive for the session through this registry.
void slim_note(CacheNote *note) {
  note->copy.block_bytes.reset();
  note->copy.opacity_bytes.reset();
}

// Resolves a finished job into its note (source key, outcome, status, hash) and drops the job, and
// with it the payload bytes the job holds. Under g_cache_mutex.
void resolve_note(CacheNote *note) {
  if (note->job != nullptr && note->job->done()) {
    note->job->fill(&note->copy);
    note->copy.status = note->job->actual().status;
    note->job.reset();
    slim_note(note);
  }
}

void note_cache_texture(uint64_t id, const rs::PayloadCopy &copy, const rs::TextureJobPtr &job) {
  if (!rs::texture_cache().enabled()) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_cache_mutex);
  // Sweep the jobs that finished since the last texture, so a long session holds none of them.
  std::vector<uint64_t> still;
  for (uint64_t pending : g_cache_pending) {
    auto it = g_cache_notes.find(pending);
    if (it == g_cache_notes.end()) continue;
    resolve_note(&it->second);
    if (it->second.job != nullptr) still.push_back(pending);
  }
  g_cache_pending.swap(still);
  if (g_cache_notes.size() < kMaxTextures) {
    CacheNote note{copy, job};
    slim_note(&note);
    resolve_note(&note);
    if (note.job != nullptr) g_cache_pending.push_back(id);
    g_cache_notes[id] = std::move(note);
  }
}

void hook_texture_set_path(void *self, RID texture, const void *path) {
  OffmainGuard inflight;

  if (reload_work() && reload_temp(texture.id)) {
    original<FnTextureSetPath>(kTextureSetPath)(self, texture, path);
    return;
  }
  bump(kTextureSetPath);
  if (rs::registry_on()) {
    rs::registry_note_texture_path(texture.id, registry_held_string(path));
  }
  // The always mode queues fresh .ctex RIDs for release at the frame boundary.
  // Other modes pay only one relaxed load; the cache shares the decoded path when needed.
  const bool evict = (rs::texture_release_flags() & rs::kReleaseEvict) != 0;
  std::string text;
  if (evict || g_path_hook_records) text = rs::decode_string(path);
  if (evict && rs::evict_path_is_ctex(text)) rs::evict_queue().note(texture.id, current_frame());
  if (g_path_hook_records) {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    if (!inflight.standby() && g_set_path_calls.size() < kMaxTextures) {
      g_set_path_calls.emplace_back(texture.id, text);
    }
  }
  original<FnTextureSetPath>(kTextureSetPath)(self, texture, path);
}

RID hook_texture_2d_create(void *self, const Ref *image) {
  OffmainGuard inflight(true, "texture-create");

  if (reload_work()) {
    const RID result = original<FnTexture2dCreate>(kTexture2dCreate)(self, image);
    if (g_reload_temp_count < 4) {
      g_reload_temps[g_reload_temp_count++] = result.id;
    } else {
      ++g_reload_extra;
    }
    ++g_reload_creates;
    return result;
  }
  bump(kTexture2dCreate);
  const uint64_t t_hook = now_ns();
  // D3: the bytes are copied and hashed here, on the calling thread, before the
  // engine sees the call (a worker-thread create is initialized later, from
  // whatever the Image then holds). G8kw: or, under GRC_TEXTURE_WORKERS=<N>, a copy-on-write
  // duplicate taken here is copied and hashed by a worker.
  // LS0: `logging` and `htr` are each read once, ahead of the image facts. The five engine getters
  // behind the facts run only for a consumer: validation, resource logging, HTR or the registry.
  const bool logging = log_active();
  const uint32_t release_flags = rs::texture_release_flags();
  const bool standby = t_offmain_standby;  // one initial-exec TLS read for both hot-line inputs
  const uint32_t htr = rs::texture_release_admitted_bits(release_flags, standby);
  const ImageFacts facts =
      (g_validation_logs || logging || htr != 0 || rs::registry_on()) ? read_image(image) : ImageFacts();
  ImageCapture capture = describe_image(facts, 0, -1);
  rs::PayloadPtr bytes;
  rs::TextureJobPtr job;
  rs::PayloadCopy copy =
      logging ? copy_payload_identity(facts, image, &bytes, &job) : rs::PayloadCopy();
  // HTR (rs_texture_release.h): one load; zero unless GRC_HEADLESS_TEXTURE_RELEASE is set. The
  // copy (or the worker's duplicate) above was taken from the game's image; only then may the
  // engine get the placeholder instead, so the dummy rasterizer never holds the full copy.
  const Ref *forwarded = image;
  Ref placeholder{nullptr};
  rs::ReleaseSkip release_skip = rs::ReleaseSkip::Inactive;
  int64_t release_ns = -1;
  uint64_t t_release = 0;
  const bool admission_probe = g_test_admission_probe;
  if ((htr & rs::kReleaseActive) != 0) t_release = now_ns();
  const uint32_t raw_mirror_bits = ((htr & rs::kReleaseActive) != 0 || admission_probe)
      ? rs::texture_release_mirror_bits() : 0;
  const uint32_t mirror_bits = rs::texture_release_admitted_bits(
      raw_mirror_bits, standby && !g_test_hot_view_off);
  if (admission_probe && std::this_thread::get_id() != g_main_thread) {
    const bool armed = (mirror_bits & rs::kMirrorStreaming) != 0;
    if (standby && armed) g_test_uncounted_accesses.fetch_add(1, std::memory_order_relaxed);
#if SCENEWIRE_DEV_PATHS
    const char *dir = grc::rs::env("GRC_EVIDENCE_DIR");
    if (dir != nullptr) write_file(path_join(dir, "admission-texture-hot.json"),
        std::string("{\"raw_streaming\":") +
        ((raw_mirror_bits & rs::kMirrorStreaming) != 0 ? "true" : "false") +
        ",\"streaming\":" + (armed ? "true" : "false") + "}");
#endif
  }
  if ((htr & rs::kReleaseActive) != 0) {
    rs::ReleaseInputs in;
    in.logging = logging;
    // The stream and omit-op state from the hot line (rs_texture_release.h kMirrorStreaming,
    // kMirrorOmitArmed), read above, inside the timed predicate. Only an armed omit-op sabotage
    // reaches the mirror, which decides.
    in.streaming = (mirror_bits & rs::kMirrorStreaming) != 0;
    in.omitted = in.streaming && (mirror_bits & rs::kMirrorOmitArmed) != 0 &&
                 omitted("texture_2d_create");
    in.format = facts.format;  // the source's (a host decode's payload format is copy.format)
    in.copy_ok = copy.status == "ok";
    in.has_content = bytes != nullptr || job != nullptr;
    release_skip = rs::release_decision(in, (htr & rs::kReleaseFaultIgnorePredicate) != 0
                                                ? rs::TextureReleaseFault::IgnorePredicate
                                                : rs::TextureReleaseFault::None);
    if (release_skip == rs::ReleaseSkip::None) {
      placeholder.object = rs::texture_release_placeholder();
      if (placeholder.object != nullptr) {
        forwarded = &placeholder;
      } else {
        release_skip = rs::ReleaseSkip::Refused;  // no placeholder: nothing to forward instead
      }
    }
  }
  const uint64_t t_forward = now_ns();
  if ((htr & rs::kReleaseActive) != 0) {
    release_ns = static_cast<int64_t>(t_forward - t_release);  // the forward's clock read ends it
    if (forwarded != image) {
      copy.released = true;
      copy.release_ns = release_ns;
    }
  }
  const RID result = original<FnTexture2dCreate>(kTexture2dCreate)(self, forwarded);
  const uint64_t forward_ns = now_ns() - t_forward;
  // TDR: a synchronous body is coded at rest once the engine has its call (copy_payload's tail,
  // moved after the forward: the engine is not kept waiting on the coding).
  rs::rest_payloads(&copy, &bytes, false);
  bool unheld = forwarded != image;  // until the mirror takes it
  if (rs::registry_on()) {
    rs::registry_note_texture_create(result.id, to_registry_facts(facts), forwarded != image);
  }
  // An off-main create keeps the image that a following replace needs before queued initialize.
  if (standby || inflight.counted()) hold_note_offmain_create(result.id, image, facts);
  capture.rid = result.id;
  if (g_validation_logs) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_creates.size() < kMaxTextures) {
      g_creates.push_back(capture);
    }
  }
  if (logging) {
    std::unique_lock<std::mutex> test_reader;
    if (const uint32_t ms = g_test_inflight_delay_ms.load(std::memory_order_relaxed);
        ms != 0 && std::this_thread::get_id() != g_main_thread && streaming()) {
      if (!test_reader_delay(ms, &test_reader)) return result;
    }
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("texture_2d_create");
    if (streaming() && !omit) {
      mirror().texture_2d_create(result.id, copy, std::move(bytes), current_frame(), job);
      unheld = false;
    }
    if (job != nullptr) {
      copy.hook_ns = static_cast<int64_t>(now_ns() - t_hook - forward_ns);
    }
    resources().texture_2d_create(tap_context(), result.id, copy, omit, job);
    note_cache_texture(result.id, copy, job);
  }
  if (htr != 0) {
    if ((htr & rs::kReleaseActive) != 0) {
      rs::note_release_decision(release_skip, facts.data_size, release_ns,
                                forwarded != image && unheld);
    }
    if ((htr & rs::kReleaseTimed) != 0) {
      rs::note_release_timing(static_cast<int64_t>(now_ns() - t_hook - forward_ns),
                              static_cast<int64_t>(forward_ns));
    }
  }
  return result;
}

void hook_texture_2d_update(void *self, RID texture, const Ref *image, int layer) {
  OffmainGuard inflight;

  bump(kTexture2dUpdate);
  const uint64_t t_hook = now_ns();
  const bool logging = log_active();  // LS0: read once, ahead of the image facts
  const ImageFacts facts = (g_validation_logs || logging) ? read_image(image) : ImageFacts();
  if (g_validation_logs) {
    ImageCapture capture = describe_image(facts, texture.id, layer);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_updates.size() < kMaxTextures) {
      g_updates.push_back(capture);
    }
  }
  if (rs::registry_on()) {
    // The dummy keeps no update content, so keep a reference to the caller's image.
    if (rs::hold_active()) hold_note_update(texture.id, image, layer);
    else rs::registry_note_texture_update(texture.id);  // LAR6: its getter is no longer the content
  }
  rs::PayloadPtr bytes;
  rs::TextureJobPtr job;
  rs::PayloadCopy copy =
      logging ? copy_payload_identity(facts, image, &bytes, &job) : rs::PayloadCopy();
  const uint64_t t_forward = now_ns();
  original<FnTexture2dUpdate>(kTexture2dUpdate)(self, texture, image, layer);
  const uint64_t forward_ns = now_ns() - t_forward;
  rs::rest_payloads(&copy, &bytes, false);  // TDR: as texture_2d_create, after the engine's call
  if (logging) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("texture_2d_update");
    // the first reference to a pre-arm texture is this whole-image
    // update (an atlas page growing, an ImageTexture.update): adopt it with the update's own
    // image as its content, `current`; the update below then applies as for any known texture.
    if (rs::adopt_resources_active() && streaming() && !omit && layer == 0 &&
        !mirror().knows_texture(texture.id) && rs::adopt_from_update_begin()) {
      if (job != nullptr) {
        copy.hook_ns = static_cast<int64_t>(now_ns() - t_hook - forward_ns);
      }
      const rs::RecoverInfo recovered = mirror().texture_adopt(
          texture.id, copy, bytes, rs2::AdoptedContent::Current, current_frame(), job);
      adopt_size_override(texture.id);
      resources().texture_adopt(tap_context(), texture.id, copy, "current", "update", job);
      rs::adopt_texture_recovered(texture.id, rs::RecoverPath::Update, current_frame(), recovered);
    }
    if (streaming() && !omit) {
      mirror().texture_2d_update(texture.id, copy, std::move(bytes), layer, current_frame(), job);
    }
    if (job != nullptr) {
      copy.hook_ns = static_cast<int64_t>(now_ns() - t_hook - forward_ns);
    }
    resources().texture_2d_update(tap_context(), texture.id, copy, layer, omit, job);
  }
}

void hook_free(void *self, RID rid) {
  OffmainGuard inflight(true, "free");
  if (g_test_admission_delay_ms.load(std::memory_order_relaxed) != 0 && inflight.counted())
    g_test_held_free.store(rid.id, std::memory_order_relaxed);

  if (g_internal_any.load(std::memory_order_relaxed) != 0) {
    if (t_internal) {  // the capture's temporary Shader
      original<FnFree>(kFree)(self, rid);
      return;
    }
    if (t_reload_scope && reload_temp(rid.id)) {
      ++g_reload_frees;
      original<FnFree>(kFree)(self, rid);
      return;
    }
  }
  rs::adopt_materials_forget(rid.id);
  bump(kFree);
  log_entry(&g_frees, rids(rid.id));
  // A private CanvasTexture RID of the headless shim is recorded, then forwarded like any other:
  // every owner of the dummy server rejects its index silently (rs_canvas_texture_shim.h).
  rs::canvas_texture_shim().on_free(rid.id, current_frame());
  rs::particles_shim().on_free(rid.id);  // PM5: likewise a private emitter RID
  rs::adopt_resource_freed(rid.id);      // late-arm adoption's per-stream refusals
  if (rs::registry_on()) {
    rs::registry_note_free(rid.id);  // LAR0 (design R5): erased before the call is forwarded
  }
  if (g_canvas2d) {
    rs::drop_global_texture_proof(rid.id);
    if (!streaming()) mirror().forget_freed_rid(rid.id);  // free_rid() below does it while streaming
  }
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    scenario_note(rid.id, 0);  // VS2: a freed instance leaves its scenario
  }
  // Arm publishes mirror-enabled and resource-log active with release semantics. Reading both
  // false orders this no-op free before those stores, just as the old locked check could do.
  // Arm resets/enables the mirror and starts the resource log without g_texture_order; no arm
  // step relies on that lock excluding an idle free. Registry erase and every counter above
  // still run. Once either flag is true, retain the original lock and checks unchanged.
  if (streaming() || log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("free");
    if (streaming()) {
      // Before forwarding, so the mapping is gone before the engine can hand the
      // value out again. (The mirror applies omit-op `free` itself.)
      if (mirror().free_rid_unless(rid.id, current_frame(), g_multimesh_hooked,
                                   g_particles_hooked)) {
        // Freed: an item, a texture, a mesh and every other kind without a verdict of its own.
      } else if (g_multimesh_hooked && mirror().knows_multimesh(rid.id)) {
        // PM1 rule 2: a multimesh's free moves its version (rule 12's free line).
        [[maybe_unused]] const rs::Mirror::MultimeshCall r = mirror().multimesh_free(rid.id, current_frame());
#if SCENEWIRE_DEV_PATHS
        g_mm_seen[kFree].fetch_add(1, std::memory_order_relaxed);
        if (r.accepted && !r.omitted) {
          g_mm_accepted[kFree].fetch_add(1, std::memory_order_relaxed);
        }
        if (r.changed) {
          g_mm_changed[kFree].fetch_add(1, std::memory_order_relaxed);
        }
        resources().multimesh_call(tap_context(), "free", rid.id, r.id, r.accepted, r.version,
                                   rs::MultimeshArgs(), r.omitted);
#endif
      } else {
        // PM5: an emitter's free moves its version (the `free` line).
        [[maybe_unused]] const rs::Mirror::ParticlesCall r = mirror().particles_free(rid.id, current_frame());
#if SCENEWIRE_DEV_PATHS
        g_pt_seen[kFree].fetch_add(1, std::memory_order_relaxed);
        if (r.accepted && !r.omitted) {
          g_pt_accepted[kFree].fetch_add(1, std::memory_order_relaxed);
        }
        if (r.changed) {
          g_pt_changed[kFree].fetch_add(1, std::memory_order_relaxed);
        }
        resources().particles_call(tap_context(), "free", rid.id, r.id, r.accepted, r.version,
                                   rs::MultimeshArgs(), r.omitted);
#endif
      }
    }
    // Likewise for the texture and mesh hook logs, which log only RIDs they know.
    resources().free_rid(tap_context(), rid.id, omit);
    if (log_active()) {
      // G5a: the hook's own retained mesh-buffer cache leaves with the mesh, omit-op included --
      // a stale free is the same contradiction a stale texture update is, left to show as pixels.
      std::lock_guard<std::mutex> lock(g_mutex);
      if (!omit) {
        g_mesh_buffers.erase(rid.id);
      }
    }
  }
  original<FnFree>(kFree)(self, rid);
}
}  // namespace

namespace hooks_impl {

// --- P3-CK: RenderingServer::draw, the shader clock's source (render-stream.md "Transaction record")
//
// Conditional like CG1's setters (/10 only). GLES3's TIME adds exactly this call's frame_step
// (rendering_server_default.cpp:68-69 -> rasterizer_gles3.cpp:97-107), whoever calls it: the main
// loop's unclamped scaled step (main.cpp:4825-4829) or a script's RenderingServer.force_draw. The
// engine refuses a call off the main thread before drawing (rendering_server_default.cpp:420), so
// only a main-thread call reaches the clock.

// --- Texture size override (render-stream.md "Textures and variants") --------------------------
//
// CompressedTexture2D::load calls texture_set_size_override after every create or replace with the
// size it imported (compressed_texture.cpp load), usually the stored size; a block-compressed image
// padded to a multiple of 4 is drawn at the smaller one. The registry keeps it for a texture that a
// late arm adopts, and the mirror carries the override alongside the stored size.

// An adopted texture's logical size from before the arm (or before its adoption), as the
// registry kept it. Under g_texture_order, right after the mirror adopted `rid`.
void adopt_size_override(uint64_t rid) {
  if (!g_size_override_hooked || !rs::registry_on()) return;
  rs::RegistryTextureRecord record;
  std::uint32_t width = 0, height = 0;
  if (rs::registry_texture(rid, &record) && record.override_w != 0) {
    width = record.override_w;
    height = record.override_h;
  } else if (!rs::registry_texture_size_override(rid, &width, &height)) return;
  mirror().texture_set_size_override(rid, width, height, current_frame(), false);
}
}  // namespace hooks_impl

namespace {

void hook_texture_set_size_override(void *self, RID texture, int width, int height) {
  OffmainGuard inflight;

  if (reload_work() && reload_temp(texture.id)) {
    original<FnTextureSetSizeOverride>(kTextureSetSizeOverride)(self, texture, width, height);
    return;
  }
  bump(kTextureSetSizeOverride);
  if (rs::registry_on()) {
    rs::registry_note_texture_size_override(texture.id, width, height);
  }
  original<FnTextureSetSizeOverride>(kTextureSetSizeOverride)(self, texture, width, height);
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming() && !omitted("texture_set_size_override")) {
      mirror().texture_set_size_override(texture.id, width, height, current_frame());
    }
  }
}

// --- calibrator 5 hooks -----------------------------------
//
// Counted, captured into counters.json and written to the texture hook log
// (G2a); since G2b2 (render-stream/2) the texture, filter and repeat hooks are
// mirror taps too, and canvas_item_add_lcd_texture_rect_region is an
// unsupported command (/2 declares it in observed_unsupported_ops). Since G2d
// the four canvas_texture_* hooks are mirror taps too.

RID hook_texture_2d_placeholder_create(void *self) {
  OffmainGuard inflight;

  bump(kTexture2dPlaceholderCreate);
  const RID result = original<FnCreate>(kTexture2dPlaceholderCreate)(self);
  registry_create(result.id, rs::RegistryKind::TexturePlaceholder);
  log_entry(&g_placeholder_creates, rids(result.id));
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("texture_2d_placeholder_create");
  if (streaming() && !omit) {
    mirror().texture_2d_placeholder_create(result.id, current_frame());
  }
  resources().texture_2d_placeholder_create(tap_context(), result.id, omit);
  return result;
}

void hook_texture_replace(void *self, RID texture, RID by_texture) {
  OffmainGuard inflight;

  bump(kTextureReplace);
  // G8r: either side may be a pre-arm texture; adopt it before the dummy frees the by-texture.
  rs::materialize(texture.id, rs::RefKind::Texture);
  rs::materialize_texture_replace_source(by_texture.id);
  log_entry(&g_texture_replaces, rids(texture.id, by_texture.id));
  if (rs::registry_on()) {
    // LAR0 (design R5): the engine frees by_texture inside the call, with no free of its own.
    // Before the forward, the source image is the content the target takes.
    if (rs::hold_active()) hold_note_replace(self, texture.id, by_texture.id);
    else rs::registry_note_replace(texture.id, by_texture.id);
  }
  original<FnSetMaterial>(kTextureReplace)(self, texture, by_texture);
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("texture_replace");
  bool registered = false;
  if (g_canvas2d && texture.id != by_texture.id) {
    rs::drop_global_texture_proof(by_texture.id);
    // texture_replace() below does the mirror's part while streaming.
    if (!streaming()) mirror().forget_freed_rid(by_texture.id);
  }
  if (streaming() && !omit) {
    // A target the mirror does not know takes the replacement content and publishes what named it:
    // a refused one, or, under adoption, one still queued or never seen.
    rs::RecoverInfo recovered;
    const bool refused = rs::adopt_texture_refused(texture.id);
    if (refused || rs::adopt_texture_replace_registers(texture.id)) {
      registered = mirror().texture_replace_recover(texture.id, by_texture.id, current_frame(),
                                                    &recovered, !refused);
    }
    if (!registered) {
      mirror().texture_replace(texture.id, by_texture.id, current_frame());
    } else if (refused) {
      rs::adopt_texture_recovered(texture.id, rs::RecoverPath::Replace, current_frame(), recovered);
    } else {
      rs::adopt_texture_replaced(texture.id, recovered);
    }
  }
  resources().texture_replace(tap_context(), texture.id, by_texture.id, omit, registered);
}

RID hook_canvas_texture_create(void *self) {
  OffmainGuard inflight;

  bump(kCanvasTextureCreate);
  RID result = original<FnCreate>(kCanvasTextureCreate)(self);
  // The opt-in headless shim (GRC_HEADLESS_CANVAS_TEXTURE=synthesize, rs_canvas_texture_shim.h):
  // the dummy storage's RID() becomes a private RID before anything -- log, mirror, engine --
  // sees it. Off, or a non-null engine result: unchanged.
  result.id = rs::canvas_texture_shim().on_create(result.id, current_frame());
  // LAR1: the registry's CanvasTexture entry (kind and a fresh, all-default payload).
  registry_create(result.id, rs::RegistryKind::CanvasTexture);
  log_entry(&g_canvas_texture_creates, rids(result.id));
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_create");
  if (streaming() && !omit) {
    mirror().canvas_texture_create(result.id, current_frame());
  }
  resources().canvas_texture_create(tap_context(), result.id, omit);
  return result;
}

void hook_canvas_texture_set_channel(void *self, RID canvas_texture, int32_t channel,
                                     RID texture) {
  OffmainGuard inflight;

  bump(kCanvasTextureSetChannel);
  rs::materialize(texture.id, rs::RefKind::Texture);
  ChannelKey key;
  zero(&key);
  key.canvas_texture = canvas_texture.id;
  key.channel = channel;
  key.texture = texture.id;
  log_entry(&g_canvas_texture_channels, pod(key));
  if (rs::registry_on()) {
    rs::registry_note_canvas_channel(canvas_texture.id, channel, texture.id);  // LAR1
  }
  original<FnCanvasTextureSetChannel>(kCanvasTextureSetChannel)(self, canvas_texture, channel,
                                                                texture);
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_set_channel");
  if (streaming() && !omit) {
    mirror().canvas_texture_set_channel(canvas_texture.id, channel, texture.id, current_frame());
  }
  resources().canvas_texture_set_channel(tap_context(), canvas_texture.id, channel, texture.id,
                                         omit);
}

void hook_canvas_texture_set_texture_filter(void *self, RID canvas_texture, int32_t filter) {
  OffmainGuard inflight;

  bump(kCanvasTextureSetTextureFilter);
  log_entry(&g_canvas_texture_filters, item_value(canvas_texture, filter));
  if (rs::registry_on()) {
    rs::registry_note_canvas_filter(canvas_texture.id, filter);  // LAR1
  }
  original<FnRidEnum>(kCanvasTextureSetTextureFilter)(self, canvas_texture, filter);
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_set_texture_filter");
  if (streaming() && !omit) {
    mirror().canvas_texture_set_filter(canvas_texture.id, filter, current_frame());
  }
  resources().canvas_texture_set_filter(tap_context(), canvas_texture.id, filter, omit);
}

void hook_canvas_texture_set_texture_repeat(void *self, RID canvas_texture, int32_t repeat) {
  OffmainGuard inflight;

  bump(kCanvasTextureSetTextureRepeat);
  log_entry(&g_canvas_texture_repeats, item_value(canvas_texture, repeat));
  if (rs::registry_on()) {
    rs::registry_note_canvas_repeat(canvas_texture.id, repeat);  // LAR1
  }
  original<FnRidEnum>(kCanvasTextureSetTextureRepeat)(self, canvas_texture, repeat);
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted("canvas_texture_set_texture_repeat");
  if (streaming() && !omit) {
    mirror().canvas_texture_set_repeat(canvas_texture.id, repeat, current_frame());
  }
  resources().canvas_texture_set_repeat(tap_context(), canvas_texture.id, repeat, omit);
}
}  // namespace


void hooks_reset_texture_cache_notes() {
  std::lock_guard<std::mutex> lock(g_cache_mutex);
  g_cache_notes.clear();
  g_set_path_calls.clear();
  g_cache_pending.clear();
}

std::string hooks_texture_cache_json() {
  JsonWriter json;
  json.object_begin();
  json.field("schema", std::string("render-stream-texture-cache/1"));
  json.field("path_hook", !g_skipped[kTextureSetPath] && !g_omitted[kTextureSetPath]);
  json.key("textures").array_begin();
  {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    for (auto &kv : g_cache_notes) {
      resolve_note(&kv.second);
      const rs::PayloadCopy &copy = kv.second.copy;
      const std::string outcome = kv.second.job != nullptr ? std::string("pending") : copy.cache_outcome;
      json.object_begin();
      json.field("id", std::to_string(kv.first));
      const auto path = std::find_if(g_set_path_calls.rbegin(), g_set_path_calls.rend(),
                                     [&](const auto &call) { return call.first == kv.first; });
      if (path != g_set_path_calls.rend()) {
        json.field("path", path->second);
      } else {
        json.field_null("path");
      }
      if (copy.source_key.empty()) {
        json.field_null("source_key");
      } else {
        json.field("source_key", copy.source_key);
      }
      json.field("outcome", outcome);
      json.field("status", copy.status);
      json.field("hash", copy.hash);
      json.object_end();
    }
  }
  json.array_end();
  json.object_end();
  return json.take();
}

namespace hooks_impl {

template <> void *thunk_ptr<kTexture2dCreate>() { return as_ptr(&AttachmentThunk<kTexture2dCreate, &hook_texture_2d_create>::call); }
template <> void *thunk_ptr<kTexture2dUpdate>() { return as_ptr(&AttachmentThunk<kTexture2dUpdate, &hook_texture_2d_update>::call); }
template <> void *thunk_ptr<kFree>() { return as_ptr(&AttachmentThunk<kFree, &hook_free>::call); }
template <> void *thunk_ptr<kTexture2dPlaceholderCreate>() { return as_ptr(&AttachmentThunk<kTexture2dPlaceholderCreate, &hook_texture_2d_placeholder_create>::call); }
template <> void *thunk_ptr<kTextureReplace>() { return as_ptr(&AttachmentThunk<kTextureReplace, &hook_texture_replace>::call); }
template <> void *thunk_ptr<kCanvasTextureCreate>() { return as_ptr(&AttachmentThunk<kCanvasTextureCreate, &hook_canvas_texture_create>::call); }
template <> void *thunk_ptr<kCanvasTextureSetChannel>() { return as_ptr(&AttachmentThunk<kCanvasTextureSetChannel, &hook_canvas_texture_set_channel>::call); }
template <> void *thunk_ptr<kCanvasTextureSetTextureFilter>() { return as_ptr(&AttachmentThunk<kCanvasTextureSetTextureFilter, &hook_canvas_texture_set_texture_filter>::call); }
template <> void *thunk_ptr<kCanvasTextureSetTextureRepeat>() { return as_ptr(&AttachmentThunk<kCanvasTextureSetTextureRepeat, &hook_canvas_texture_set_texture_repeat>::call); }
template <> void *thunk_ptr<kTextureSetPath>() { return as_ptr(&AttachmentThunk<kTextureSetPath, &hook_texture_set_path>::call); }
template <> void *thunk_ptr<kTextureSetSizeOverride>() { return as_ptr(&AttachmentThunk<kTextureSetSizeOverride, &hook_texture_set_size_override>::call); }
}  // namespace hooks_impl

}  // namespace grc
