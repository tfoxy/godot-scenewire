#include "rs_publish.h"
#include "rs_dev_paths.h"

#include "rs_platform.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <unordered_map>
#include <utility>

#include "report.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_hints.h"
#include "rs_payload_rest.h"
#include "rs_records.h"

namespace grc {
namespace rs2 {

namespace {

std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) {
  const std::uint64_t sum = a + b;  // a, b are each well under 2^53; no uint64 overflow risk
  return sum > kMaxJsonInteger ? kMaxJsonInteger : sum;
}

std::uint64_t monotonic_ns() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void note_record_bytes(EndStats *stats, const std::vector<std::uint8_t> &bytes) {
  stats->bytes_total += bytes.size();
  stats->max_record_bytes =
      std::max(stats->max_record_bytes, static_cast<std::uint64_t>(bytes.size()));
}

#if SCENEWIRE_DEV_PATHS
bool is_op_name(const std::string &op) {
  return !op.empty() && std::all_of(op.begin(), op.end(), [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
  });
}
#endif

bool is_ok_image(const TextureEntry &entry) {
  return entry.kind == TextureKind::Image && entry.status == TextureStatus::Ok && entry.has_hash;
}

}  // namespace

// ----------------------------------------------------------------- FileRecordSink

FileRecordSink::~FileRecordSink() { close(); }

bool FileRecordSink::open(const std::string &path) {
  close();
  const std::string dir = rs::parent_path(path);
  if (!dir.empty() && !make_directories(dir)) {
    return false;
  }
  file_ = rs::open_file(path, "wb");
  return file_ != nullptr;
}

bool FileRecordSink::write(const std::vector<std::uint8_t> &bytes) {
  if (file_ == nullptr) {
    return false;
  }
  if (bytes.empty()) {
    return true;
  }
  if (writer_ != nullptr) {
    // P3-CAP: queued in order behind the store payloads this record names (rs_file_writer.h).
    std::FILE *file = file_;
    return writer_->submit(
        [file, bytes](std::string *error) {
          if (std::fwrite(bytes.data(), 1, bytes.size(), file) != bytes.size()) {
            *error = "transaction write failed";
            return false;
          }
          return true;
        },
        bytes.size(), nullptr);
  }
  return std::fwrite(bytes.data(), 1, bytes.size(), file_) == bytes.size();
}

bool FileRecordSink::flush() {
  if (file_ == nullptr) {
    return false;
  }
  if (writer_ != nullptr) {
    std::FILE *file = file_;
    return writer_->submit(
        [file](std::string *error) {
          if (std::fflush(file) != 0) {
            *error = "transaction write failed";
            return false;
          }
          return true;
        },
        0, nullptr);
  }
  return std::fflush(file_) == 0;
}

bool FileRecordSink::write_direct(const std::vector<std::uint8_t> &bytes) {
  if (file_ == nullptr) {
    return false;
  }
  return bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), file_) == bytes.size();
}

bool FileRecordSink::flush_direct() { return file_ != nullptr && std::fflush(file_) == 0; }

void FileRecordSink::close() {
  if (writer_ != nullptr && file_ != nullptr) {
    writer_->drain();  // P3-CAP: every queued record first
  }
  if (file_ != nullptr) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

// ----------------------------------------------------------------- MemoryRecordSink

bool MemoryRecordSink::open(const std::string &path) {
  opened_path = path;
  bytes.clear();
  writes.clear();
  flush_count = 0;
  is_open = true;
  was_closed = false;
  return true;
}

bool MemoryRecordSink::write(const std::vector<std::uint8_t> &data) {
  if (!is_open) {
    return false;
  }
  bytes.insert(bytes.end(), data.begin(), data.end());
  writes.push_back(data.size());
  return true;
}

bool MemoryRecordSink::flush() {
  if (!is_open) {
    return false;
  }
  ++flush_count;
  return true;
}

void MemoryRecordSink::close() {
  is_open = false;
  was_closed = true;
}

// ----------------------------------------------------------------- sabotage parsing

ParseResult parse_sabotage(const char *kind, const char *frame, const char *op) {
  ParseResult result;
  if (kind == nullptr) {
    result.config.kind = SabotageKind::None;
    return result;
  }
#if SCENEWIRE_DEV_PATHS
  const std::string kind_text(kind);
  static const std::pair<const char *, SabotageKind> kKinds[] = {
      {"freeze-frame", SabotageKind::FreezeFrame},
      {"omit-update", SabotageKind::OmitUpdate},
      {"perturb-transform", SabotageKind::PerturbTransform},
      {"omit-op", SabotageKind::OmitOp},
      {"patch-drop-item", SabotageKind::PatchDropItem},
      {"drop-message", SabotageKind::DropMessage},
      {"ignore-credit", SabotageKind::IgnoreCredit},
      {"stale-coalesce", SabotageKind::StaleCoalesce},
      {"stale-texture", SabotageKind::StaleTexture},
      {"wrong-hash", SabotageKind::WrongHash},
      {"spurious-texture-update", SabotageKind::SpuriousTextureUpdate},
      {"drop-resource", SabotageKind::DropResource},
      {"unpin", SabotageKind::Unpin},
      {"perturb-glyph", SabotageKind::PerturbGlyph},
      {"perturb-vertex", SabotageKind::PerturbVertex},
      {"perturb-shader", SabotageKind::PerturbShader},
      {"retain-superseded", SabotageKind::RetainSuperseded},
      {"adopt-skip-state", SabotageKind::AdoptSkipState},
      {"adopt-no-redraw", SabotageKind::AdoptNoRedraw},
      {"adopt-skip-layers", SabotageKind::AdoptSkipLayers},
      {"perturb-decode", SabotageKind::PerturbDecode},
      {"size-before-adopt", SabotageKind::SizeBeforeAdopt},
      {"adopt-raw-shader-code", SabotageKind::AdoptRawShaderCode},
      {"adopt-skip-params", SabotageKind::AdoptSkipParams},
      {"cv-churn", SabotageKind::CvChurn},
      {"stale-dynamic", SabotageKind::StaleDynamic},
      {"keep-carried", SabotageKind::KeepCarried},
      {"perturb-instance", SabotageKind::PerturbInstance},
      {"stale-buffer", SabotageKind::StaleBuffer},
      {"perturb-seed", SabotageKind::PerturbSeed},
      {"drop-restart", SabotageKind::DropRestart},
      // Both freeze sabotages require GRC_FREEZE_PARTICLES=on.
      {"freeze-drop-events", SabotageKind::FreezeDropEvents},
      {"freeze-send-positions", SabotageKind::FreezeSendPositions},
  };
  bool known = false;
  for (const auto &entry : kKinds) {
    if (kind_text == entry.first) {
      result.config.kind = entry.second;
      known = true;
      break;
    }
  }
  if (!known) {
    result.ok = false;
    result.error = "unknown GRC_SABOTAGE kind \"" + kind_text + "\"";
    return result;
  }

  const std::string op_text = op != nullptr ? std::string(op) : std::string();
  if (result.config.kind == SabotageKind::OmitOp) {
    if (!is_op_name(op_text)) {
      result.ok = false;
      result.error = op_text.empty()
                         ? std::string("omit-op needs GRC_SABOTAGE_OP (a RenderingServer method name)")
                         : "GRC_SABOTAGE_OP \"" + op_text + "\" is not a method name ([a-z0-9_]+)";
      return result;
    }
    result.config.op = op_text;
  } else if (!op_text.empty()) {
    result.ok = false;
    result.error = "GRC_SABOTAGE_OP is only valid with omit-op (got kind " + kind_text + ")";
    return result;
  }

  if (frame == nullptr) {
    result.config.frame = 21;
    return result;
  }
  const std::string frame_text(frame);
  const bool all_digits =
      !frame_text.empty() && std::all_of(frame_text.begin(), frame_text.end(),
                                         [](unsigned char c) { return std::isdigit(c) != 0; });
  if (!all_digits) {
    result.ok = false;
    result.error = "GRC_SABOTAGE_FRAME \"" + frame_text + "\" is not a decimal integer";
    return result;
  }
  errno = 0;
  char *end = nullptr;
  const unsigned long long value = std::strtoull(frame_text.c_str(), &end, 10);
  if (errno != 0 || end == nullptr || *end != '\0' || value < 1) {
    result.ok = false;
    result.error = "GRC_SABOTAGE_FRAME \"" + frame_text + "\" must be an integer >= 1";
    return result;
  }
  result.config.frame = value;
  return result;
#else
  // Release builds read no sabotage switch (GRC_TEST_SWITCH), so `kind` is always unset there.
  (void)frame;
  (void)op;
  return result;
#endif
}

std::string generate_id() {
  unsigned char buf[16] = {};
  (void)rs::fill_random(buf, sizeof(buf));  // leaves remaining bytes zero on failure
  static const char *const hex = "0123456789abcdef";
  std::string out;
  out.reserve(32);
  for (unsigned char b : buf) {
    out.push_back(hex[(b >> 4) & 0xF]);
    out.push_back(hex[b & 0xF]);
  }
  return out;
}

Features base_features(bool headless_host) {
  Features features;
  features.ops = {"add_circle", "add_clip_ignore", "add_line", "add_mesh",
                  "add_msdf_texture_rect_region", "add_multiline", "add_nine_patch",
                  "add_polygon", "add_polyline", "add_primitive", "add_rect",
                  "add_set_transform", "add_texture_rect", "add_texture_rect_region",
                  "add_triangle_array"};
  features.item_state = {"behind", "children", "clip", "custom_rect", "draw_index",
                         "instance_params", "material", "modulate", "parent", "self_modulate",
                         "texture_filter", "texture_repeat", "transform", "use_parent_material",
                         "visibility_layer", "visible", "z_index", "z_relative"};
  features.canvas_state = {"layer", "modulate", "transform"};
  features.resources = {"material", "mesh", "shader", "texture_2d", "texture_2d_placeholder"};
  if (headless_host) {
    features.unsupported_resources = {{"canvas_texture", "canvas-texture-headless"}};
  } else {
    features.resources.insert(features.resources.begin(), "canvas_texture");
  }
  features.observed_unsupported_ops = {"canvas_item_add_animation_slice",
                                       "canvas_item_add_lcd_texture_rect_region",
                                       "canvas_item_add_multimesh",
                                       "canvas_item_add_particles",
                                       "canvas_item_attach_skeleton",
                                       "canvas_light_attach_to_canvas",
                                       "canvas_set_item_mirroring",
                                       "canvas_set_item_repeat",
                                       "canvas_set_parent"};
  features.unobserved = {"canvas_item_set_canvas_group_mode",
                         "canvas_item_set_copy_to_backbuffer",
                         "canvas_item_set_light_mask",
                         "canvas_item_set_sort_children_by_y",
                         "canvas_item_set_visibility_notifier",
                         "canvas_set_disable_scale",
                         "canvas_texture_set_shading_parameters",
                         "global_shader_parameter_add",
                         "global_shader_parameter_remove",
                         "global_shader_parameter_set",
                         "global_shader_parameter_set_override",
                         "material_set_next_pass",
                         "material_set_render_priority",
                         "shader_set_path_hint",
                         "texture_set_size_override",
                         "viewport_set_canvas_cull_mask",
                         "viewport_set_snap_2d_transforms_to_pixel",
                         "viewport_set_snap_2d_vertices_to_pixel"};
  features.publication = kPublication;
  return features;
}

void observe_planned_backbuffer_setters(Features *features,
                                        const std::vector<std::string> &hooks_planned) {
  for (const char *name :
       {"canvas_item_set_canvas_group_mode", "canvas_item_set_copy_to_backbuffer"}) {
    if (std::find(hooks_planned.begin(), hooks_planned.end(), name) == hooks_planned.end()) {
      continue;
    }
    const auto it = std::find(features->unobserved.begin(), features->unobserved.end(), name);
    if (it != features->unobserved.end()) {
      features->unobserved.erase(it);
    }
  }
}

ResourcesInfo resources_info(const ResourcePolicy &policy, Fetch out_of_band_fetch) {
  ResourcesInfo info;
  info.inline_max_bytes = policy.inline_max_bytes;
  info.max_payload_bytes = policy.max_payload_bytes;
  info.permitted_formats = policy.permitted_formats;
  if (policy.inline_max_bytes == 0) {
    info.delivery = Delivery::OutOfBand;
  } else if (policy.inline_max_bytes >= policy.max_payload_bytes) {
    info.delivery = Delivery::Inline;
  } else {
    info.delivery = Delivery::Mixed;
  }
  info.fetch = info.delivery == Delivery::Inline ? Fetch::None : out_of_band_fetch;
  info.has_http_path = info.fetch == Fetch::Http;
  info.http_path = info.has_http_path ? "/resources/sha256/" : "";
  info.auth = Auth::None;
  info.decode = policy.decode;
  info.texture_delivery = policy.texture_delivery;
  return info;
}

// ----------------------------------------------------------------- Publisher

Publisher::Publisher(RecordSink *full, RecordSink *patch, SabotageConfig sabotage,
                     ResourcePolicy policy, rs::ResourceStore *store)
    : sabotage_(std::move(sabotage)), policy_(std::move(policy)), store_(store) {
  lanes_[0].sink = full;
  lanes_[0].encoding = Encoding::Full;
  lanes_[1].sink = patch;
  lanes_[1].encoding = Encoding::Patch;
  if (store_ != nullptr && sabotage_.kind == SabotageKind::WrongHash) {
    store_->set_wrong_hash_frame(sabotage_.frame);
  }
}

void Publisher::add_hint_records(
    rs::hints::Diff diff, std::uint64_t frame,
    const std::function<void(rs::ResourceStore::Put, const std::string &)> &on_put) {
  for (const rs::hints::Entry *entry : diff.hinted) {
    if (entry->body == nullptr) {
      continue;  // hint-unknown-hash has no body
    }
    TextureEntry shape;
    shape.hash = entry->hint.hash;
    shape.format = entry->hint.format;
    shape.width = entry->hint.width;
    shape.height = entry->hint.height;
    shape.mipmaps = entry->hint.mipmaps;
    std::string error;
    if (!store_->has(shape.hash)) {
      const auto put = store_->put(shape, entry->body, frame, &error);
      on_put(put, error);
    }
    for (const auto &body : entry->variant_bodies) {
      for (const TextureVariant &variant : entry->hint.variants) {
        if (variant.hash == body.first && !store_->has(variant.hash)) {
          const auto put = store_->put_variant(shape, variant, body.second, frame, &error);
          on_put(put, error);
        } else if ((variant.encoding == VariantEncoding::Uastc ||
                    rs2::is_astc(variant.encoding)) &&
                   variant.opacity_hash == body.first && !store_->has(variant.opacity_hash)) {
          const auto put = store_->put_opacity(variant.opacity_hash, body.second, frame, &error);
          on_put(put, error);
        }
      }
    }
  }
  // The diff's records are its unhints, then its hints.
  for (std::size_t i = 0; i < diff.unhinted.size(); ++i) {
    pending_hints_.push_back({std::move(diff.records[i]), std::move(diff.unhinted[i]), nullptr, frame});
  }
  for (std::size_t i = 0; i < diff.hinted.size(); ++i) {
    // A file sink's record is the entry's full one, with every variant.
    const ResourceHint &hint = diff.hinted[i]->hint;
    pending_hints_.push_back({std::move(diff.records[diff.unhinted.size() + i]), hint.hash,
                              std::make_shared<const ResourceHint>(hint), frame});
  }
}

void Publisher::plan_hints(const rs::Captured &target, std::uint64_t frame, LaneJob *job) {
  const auto event = [this](std::uint64_t at, const std::string &hash, const ResourceHint *hint) {
    if (hint_events_) {
      hint_events_(at, hash, hint);
    }
  };
  if (!written_hints_.empty()) {
    rs::hints::each_new_image(
        has_previous_ ? &previous_->state.textures : nullptr, target.state.textures,
        [&](const TextureEntry &texture) {
          const auto written = written_hints_.find(texture.hash);
          if (written == written_hints_.end() ||
              !rs::hints::contradicts(*written->second, texture)) {
            return;
          }
          job->withdrawals.push_back(std::make_shared<const std::vector<std::uint8_t>>(
              encode_resource_unhint(written->first)));
          event(frame, written->first, nullptr);
          written_hints_.erase(written);
        });
  }
  if (pending_hints_.empty()) {
    return;
  }
  // One pass over the state judges every queued hint.
  std::unordered_multimap<std::string, std::size_t> queued;
  for (std::size_t i = 0; i < pending_hints_.size(); ++i) {
    if (pending_hints_[i].hint != nullptr) {
      queued.emplace(pending_hints_[i].hash, i);
    }
  }
  std::vector<bool> disagrees(pending_hints_.size(), false);
  if (!queued.empty()) {
    rs::hints::each_new_image(nullptr, target.state.textures, [&](const TextureEntry &texture) {
      for (auto [at, end] = queued.equal_range(texture.hash); at != end; ++at) {
        if (rs::hints::contradicts(*pending_hints_[at->second].hint, texture)) {
          disagrees[at->second] = true;
        }
      }
    });
  }
  for (std::size_t i = 0; i < pending_hints_.size(); ++i) {
    const HintRecord &record = pending_hints_[i];
    if (record.hint != nullptr) {
      if (disagrees[i] || !written_hints_.emplace(record.hash, record.hint).second) {
        continue;
      }
    } else if (written_hints_.erase(record.hash) == 0) {
      continue;
    }
    job->hints.push_back(record.bytes);
    event(record.frame, record.hash, record.hint.get());
  }
  pending_hints_.clear();
}

bool Publisher::start(const Session &tmpl) {
  if (lanes_[0].sink == nullptr && lanes_[1].sink == nullptr) {
    return false;
  }
  bool ok = true;
  const std::vector<std::uint8_t> magic_bytes = magic(tmpl.version);
  for (Lane &lane : lanes_) {
    if (lane.sink == nullptr) {
      continue;
    }
    lane.session = tmpl;
    lane.session.stream.stream_id = generate_id();
    lane.session.stream.has_connection = false;
    lane.session.stream.connection = 0;
    lane.session.stream.transport = Transport::File;
    lane.session.stream.encoding = lane.encoding;
    lane.session.resources = resources_info(policy_, Fetch::Directory);
    lane.session.resources.mesh_dynamic = tmpl.resources.mesh_dynamic;  // W11b (encoded at /11)
    InlinePolicy inline_policy;
    inline_policy.inline_max_bytes = policy_.inline_max_bytes;
    lane.planner = std::make_unique<RecordPlanner>(
        tmpl.version, inline_policy, sabotage_.kind == SabotageKind::KeepCarried);
    const std::uint64_t t0 = monotonic_ns();
    const std::vector<std::uint8_t> session_bytes = encode_session(lane.session);
    const std::uint64_t t1 = monotonic_ns();
    if (!lane.sink->write(magic_bytes) || !lane.sink->write(session_bytes) ||
        !lane.sink->flush()) {
      ok = false;
      continue;
    }
    // bytes_total counts the magic too (render-stream.md "End record", unchanged at /2).
    lane.stats.bytes_total += magic_bytes.size();
    note_record_bytes(&lane.stats, session_bytes);
    lane.stats.encode_ns_total = saturating_add(lane.stats.encode_ns_total, t1 - t0);
  }
  return ok;
}

bool Publisher::write_transaction(Lane *lane, const Transaction &transaction,
                                  std::uint64_t form_ns, std::uint64_t diff_ns,
                                  std::uint64_t snapshot_ns, bool direct) {
  const std::uint64_t t0 = monotonic_ns();
  const std::vector<std::uint8_t> bytes = rs13::encode_transaction(transaction, &lane->predictor);
  const std::uint64_t t1 = monotonic_ns();
  if (direct ? !lane->sink->write_direct(bytes) || !lane->sink->flush_direct()
             : !lane->sink->write(bytes) || !lane->sink->flush()) {
    return false;
  }
  if (transaction.encoding == Encoding::Full) {
    ++lane->stats.full_transactions;
  } else {
    ++lane->stats.patch_transactions;
  }
  note_record_bytes(&lane->stats, bytes);
  lane->stats.encode_ns_total = saturating_add(lane->stats.encode_ns_total, form_ns + (t1 - t0));
  lane->stats.diff_ns_total = saturating_add(lane->stats.diff_ns_total, diff_ns);
  lane->stats.snapshot_ns_total = saturating_add(lane->stats.snapshot_ns_total, snapshot_ns);
  return true;
}

bool Publisher::plan_inline(Lane *lane, const rs::Captured &published,
                            std::vector<std::string> *records) {
  if (policy_.inline_max_bytes == 0) {
    return true;
  }
  std::vector<PayloadName> names;
  if (lane->planner->lifelong()) {
    names = lane->planner->next(has_previous_ ? &previous_->state : nullptr, published.state);
  } else {
    InlinePolicy policy;
    policy.inline_max_bytes = policy_.inline_max_bytes;
    names = rs::plan_v11_records(has_previous_ ? previous_.get() : nullptr, published, policy)
                .records;
  }
  for (const PayloadName &name : names) {
    const auto payload = published.payloads.find(name.hash);
    if (payload == published.payloads.end() || payload->second == nullptr) {
      error_ = "resource-store-failed: no payload for hash " + name.hash;
      return false;
    }
    records->push_back(name.hash);
  }
  return true;
}

bool Publisher::form_lane(const LaneJob &job, bool direct) {
  Lane *lane = job.lane;
  const rs::Captured &published = *job.target;
  for (const auto &batch : job.meta_batches) {
    meta_store_.apply(*batch);  // TAG1
  }
  const auto write_hints =
      [&](const std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> &records) {
        for (const auto &record : records) {
          const bool ok = direct
                              ? lane->sink->write_direct(*record) && lane->sink->flush_direct()
                              : lane->sink->write(*record) && lane->sink->flush();
          if (!ok) {
            return false;
          }
          note_record_bytes(&lane->stats, *record);
        }
        return true;
      };
  if (!write_hints(job.withdrawals)) {
    return false;  // ahead of every record associated with the transaction
  }
  for (const std::string &hash : job.records) {
    const auto payload = published.payloads.find(hash);  // planned: present
    ResourceRecord record;
    record.hash = hash;
    // TDR: the record carries the identity payload; a body coded at rest is inflated here.
    const auto identity =
        rs::identity_of(payload->second, rs::InflateSite::Inline);
    if (identity == nullptr) {
      return false;
    }
    record.payload.assign(identity->begin(), identity->end());
    const std::vector<std::uint8_t> bytes = encode_resource(record);
    const bool ok = direct ? lane->sink->write_direct(bytes) && lane->sink->flush_direct()
                           : lane->sink->write(bytes) && lane->sink->flush();
    if (!direct && events_) {
      events_("inline", hash, record.payload.size(), ok, job.frame);
    }
    if (!ok) {
      return false;
    }
    ++lane->stats.resource_records;
    lane->stats.resource_bytes += record.payload.size();
    note_record_bytes(&lane->stats, bytes);
  }
  if (meta_on_) {
    // TAG1: the item_meta record goes after the records, immediately before the transaction.
    const bool full = job.base == nullptr;
    if (full) {
      lane->meta_stamp = 0;
      lane->meta_strings = 0;
    }
    rs::item_meta::Formed formed;
    if (rs::item_meta::form(meta_store_, &lane->meta_table, full, lane->meta_stamp,
                            published.state.frame, lane->meta_strings, published.state, 0,
                            &formed)) {
      const std::vector<std::uint8_t> &bytes = *formed.bytes;
      const bool ok = direct ? lane->sink->write_direct(bytes) && lane->sink->flush_direct()
                             : lane->sink->write(bytes) && lane->sink->flush();
      if (!ok) {
        return false;
      }
      note_record_bytes(&lane->stats, bytes);
      lane->meta_strings = formed.strings_after;
    }
    lane->meta_stamp = std::max(lane->meta_stamp, published.state.frame);
    meta_store_.prune(published.state);
  }
  Transaction transaction;
  std::uint64_t form_ns = 0;
  std::uint64_t diff_ns = 0;
  const std::uint64_t t0 = monotonic_ns();
  if (job.base == nullptr) {
    // The full lane, and the patch lane's first (render-stream.md "Session record": encoding).
    transaction = make_full(published.state);
    form_ns = monotonic_ns() - t0;
  } else {
    // base_seq = previous seq = seq - 1: both sinks advance together.
    transaction = make_patch(job.base->state, published.state);
    diff_ns = monotonic_ns() - t0;
  }
  if (job.drop_item && !transaction.items.empty()) {
    // Entries are ascending by id, so the last one is the highest id. Only this transaction
    // loses it: the next patch is diffed against the true published snapshot, so the receiver's
    // state diverges until that item changes again.
    transaction.items.pop_back();
  }
  transaction.perturb_instance = job.perturb_instance;
  transaction.perturb_seed = job.perturb_seed;
  if (!write_transaction(lane, transaction, form_ns, diff_ns, job.snapshot_ns, direct)) {
    return false;
  }
  // render-stream.md "Resource hint and unhint records": hints follow the frame's transaction.
  return write_hints(job.hints);
}

bool Publisher::store_payloads(const rs::Captured &published, std::uint64_t frame) {
  // Dynamic surfaces travel in the transactions.
  // every payload the previous publication
  // named was stored (or, without a store, checked) when it was published, and the store only
  // grows, so only the entries this publication does not share with it can name a new payload.
  // They are visited in payload_refs()'s table order, so the store events keep their order.
  const rs::Captured *base = has_previous_ ? previous_.get() : nullptr;
  const auto store_ref = [&](const rs::PayloadRef &ref) {
    const std::string &hash = *ref.hash;
    if (store_ == nullptr) {
      if (ref.payload_bytes > policy_.inline_max_bytes) {
        error_ = "resource-store-missing: hash " + hash + " (" +
                 std::to_string(ref.payload_bytes) + " B) is above the inline threshold and " +
                 "no store directory is open";
        return false;
      }
      return true;
    }
    if (store_->has(hash)) {
      return true;
    }
    const auto payload = published.payloads.find(hash);
    if (payload == published.payloads.end() || payload->second == nullptr) {
      error_ = "resource-store-failed: no payload for hash " + hash;
      return false;
    }
    std::string why;
    const rs::ResourceStore::Put put =
        ref.texture != nullptr  ? store_->put(*ref.texture, payload->second, frame, &why)
        : ref.surface != nullptr ? store_->put_mesh(*ref.surface, payload->second, frame, &why)
                                 : store_->put_shader(*ref.shader, payload->second, frame, &why);
    if (events_ && put != rs::ResourceStore::Put::Present) {
      events_("store", hash, payload->second->identity_size(), put == rs::ResourceStore::Put::Stored,
              frame);
    }
    if (put == rs::ResourceStore::Put::Failed) {
      error_ = "resource-store-failed: " + why;
      return false;
    }
    return true;
  };
  // payload_refs()'s rule, one entry at a time.
  const auto texture_ref = [&](const TextureEntry &entry) {
    if (entry.kind != rs2::TextureKind::Image || entry.status != rs2::TextureStatus::Ok ||
        !entry.has_hash) {
      return true;
    }
    rs::PayloadRef ref;
    ref.hash = &entry.hash;
    ref.payload_bytes = entry.payload_bytes;
    ref.texture = &entry;
    return store_ref(ref);
  };
  const auto mesh_refs = [&](const MeshEntry &mesh) {
    if (mesh.status != rs2::MeshStatus::Ok || (mesh.dynamic && !mesh.surfaces.empty())) {
      return true;
    }
    for (const MeshSurface &surface : mesh.surfaces) {
      rs::PayloadRef ref;
      ref.hash = &surface.hash;
      ref.payload_bytes = surface.payload_bytes;
      ref.surface = &surface;
      if (!store_ref(ref)) {
        return false;
      }
    }
    return true;
  };
  const auto shader_ref = [&](const ShaderEntry &shader) {
    if (shader.status != rs2::ShaderStatus::Ok || !shader.has_source ||
        shader.source != rs2::ShaderSource::Payload || !shader.has_hash) {
      return true;
    }
    rs::PayloadRef ref;
    ref.hash = &shader.hash;
    ref.payload_bytes = shader.payload_bytes;
    ref.shader = &shader;
    return store_ref(ref);
  };
  std::vector<const TextureEntry *> textures;  // the textures to visit, for the variants below
  bool ok = true;
  if (base == nullptr) {
    for (const TextureEntry &entry : published.state.textures) {
      textures.push_back(&entry);
      ok = ok && texture_ref(entry);
    }
    for (const MeshEntry &mesh : published.state.meshes) {
      ok = ok && mesh_refs(mesh);
    }
    for (const ShaderEntry &shader : published.state.shaders) {
      ok = ok && shader_ref(shader);
    }
  } else {
    const auto none = [](const auto &) {};
    rs::records_detail::differing_entries(base->state.textures, published.state.textures, none,
                                          [&](const TextureEntry &entry) {
                                            textures.push_back(&entry);
                                            ok = ok && texture_ref(entry);
                                          });
    rs::records_detail::differing_entries(base->state.meshes, published.state.meshes, none,
                                          [&](const MeshEntry &mesh) { ok = ok && mesh_refs(mesh); });
    rs::records_detail::differing_entries(base->state.shaders, published.state.shaders, none,
                                          [&](const ShaderEntry &shader) {
                                            ok = ok && shader_ref(shader);
                                          });
  }
  if (!ok) {
    return false;
  }
  // the store holds every variant produced, so a
  // replaying receiver picks by D3 as a live one does. A variant is never inline (D12(c), Q5) and
  // never required: without a store it is simply not carried.
  if (store_ == nullptr) {
    return true;
  }
  for (const TextureEntry *entry_ptr : textures) {
    const TextureEntry &entry = *entry_ptr;
    if (!is_ok_image(entry)) {
      continue;
    }
    for (const rs2::TextureVariant &variant : entry.variants) {
      if ((variant.encoding == rs2::VariantEncoding::Uastc ||
           rs2::is_astc(variant.encoding)) &&
          !variant.opacity_hash.empty() && !store_->has(variant.opacity_hash)) {
        const auto map = published.payloads.find(variant.opacity_hash);
        if (map == published.payloads.end() || map->second == nullptr) {
          error_ = "resource-store-failed: no payload for opacity hash " + variant.opacity_hash;
          return false;
        }
        std::string why;
        const auto put = store_->put_opacity(variant.opacity_hash, map->second, frame, &why);
        if (events_ && put != rs::ResourceStore::Put::Present) {
          events_("store", variant.opacity_hash, map->second->identity_size(),
                  put == rs::ResourceStore::Put::Stored, frame);
        }
        if (put == rs::ResourceStore::Put::Failed) {
          error_ = "resource-store-failed: " + why;
          return false;
        }
      }
      // `block`, `astc` and `astc4096` are `<hash>.grt`, `uastc` is `<hash>.ktx2` (render-stream.md "Texture
      // payload"). No mode makes etc1s.
      if (variant.encoding == rs2::VariantEncoding::Etc1s ||
          store_->has(variant.hash)) {
        continue;
      }
      const auto payload = published.payloads.find(variant.hash);
      if (payload == published.payloads.end() || payload->second == nullptr) {
        error_ = "resource-store-failed: no payload for variant hash " + variant.hash;
        return false;
      }
      std::string why;
      const rs::ResourceStore::Put put =
          store_->put_variant(entry, variant, payload->second, frame, &why);
      if (events_ && put != rs::ResourceStore::Put::Present) {
        events_("store", variant.hash, payload->second->identity_size(),
                put == rs::ResourceStore::Put::Stored, frame);
      }
      if (put == rs::ResourceStore::Put::Failed) {
        error_ = "resource-store-failed: " + why;
        return false;
      }
    }
  }
  return true;
}

void Publisher::apply_stale_texture(rs::Captured *captured, std::uint64_t frame) {
  if (sabotage_.kind != SabotageKind::StaleTexture || frame < sabotage_.frame) {
    return;
  }
  if (stale_id_ == 0 && has_previous_) {
    // The lowest-id texture whose entry changed at or after the sabotage frame keeps the
    // version, hash and payload it had before the change.
    for (const TextureEntry &entry : captured->state.textures) {
      const auto before = std::find_if(
          previous_->state.textures.begin(), previous_->state.textures.end(),
          [&entry](const TextureEntry &e) { return e.id == entry.id; });
      if (before == previous_->state.textures.end() || before->version == entry.version) {
        continue;
      }
      stale_id_ = entry.id;
      stale_entry_ = *before;
      stale_payload_.reset();
      if (is_ok_image(*before)) {
        const auto payload = previous_->payloads.find(before->hash);
        if (payload != previous_->payloads.end()) {
          stale_payload_ = payload->second;
        }
      }
      break;
    }
  }
  if (stale_id_ == 0) {
    return;
  }
  if (captured->state.textures.find(stale_id_) != nullptr) {
    captured->state.textures.set(stale_entry_);
  }
  captured->names_valid = false;  // HC4b: the table no longer matches the mirror's name index
  // The payload map holds exactly the ok image hashes of the (sabotaged) table, and (G5e) the
  // mesh surfaces' hashes, which this sabotage never touches.
  rs::PayloadMap payloads;
  for (const TextureEntry &entry : captured->state.textures) {
    if (!is_ok_image(entry)) {
      continue;
    }
    const auto it = captured->payloads.find(entry.hash);
    if (it != captured->payloads.end()) {
      payloads.emplace(entry.hash, it->second);
    } else if (entry.id == stale_id_ && stale_payload_ != nullptr) {
      payloads.emplace(entry.hash, stale_payload_);
    }
    // G8kp: an entry's variants travel with it (the stale one's from the previous frame).
    const auto keep = [&](const std::string &hash) {
      if (hash.empty()) return;
      const auto now = captured->payloads.find(hash);
      if (now != captured->payloads.end()) {
        payloads.emplace(hash, now->second);
      } else if (entry.id == stale_id_) {
        const auto old = previous_->payloads.find(hash);
        if (old != previous_->payloads.end()) {
          payloads.emplace(hash, old->second);
        }
      }
    };
    for (const rs2::TextureVariant &variant : entry.variants) {
      keep(variant.hash);
      keep(variant.opacity_hash);
    }
  }
  for (const MeshEntry &mesh : captured->state.meshes) {
    for (const MeshSurface &surface : mesh.surfaces) {
      const auto it = captured->payloads.find(surface.hash);
      if (it != captured->payloads.end()) {
        payloads.emplace(surface.hash, it->second);
      }
    }
  }
  // G55d: shader code payloads, likewise untouched.
  for (const ShaderEntry &shader : captured->state.shaders) {
    if (!shader.has_hash) {
      continue;
    }
    const auto it = captured->payloads.find(shader.hash);
    if (it != captured->payloads.end()) {
      payloads.emplace(shader.hash, it->second);
    }
  }
  captured->payloads = std::move(payloads);
}

bool Publisher::publish(rs::Captured captured, std::uint64_t frame, std::uint64_t snapshot_ns) {
  if (finished_) {
    return false;
  }
  // The one published copy (sabotages applied).
  const bool sabotage_frame_reached = frame >= sabotage_.frame;
  rs::Captured published;
  if (sabotage_.kind == SabotageKind::FreezeFrame && sabotage_frame_reached && has_frozen_) {
    // Republish the content from the transaction before frame F, untouched.
    published = frozen_;
  } else {
    if (sabotage_.kind == SabotageKind::PerturbTransform && sabotage_frame_reached) {
      // HC4a: copies every entry (the mirror's published ones stay untouched).
      captured.state.items.mutate_each([](ItemState &item) {
        item.xform[4] += 1.0f;  // origin.x
      });
    }
    apply_stale_texture(&captured, frame);
    if (sabotage_.kind == SabotageKind::FreezeFrame) {
      // Keep the pre-sabotage copy available for when freezing starts.
      frozen_ = captured;
      has_frozen_ = true;
    }
    published = std::move(captured);
  }
  published.state.seq = next_seq_++;
  published.state.frame = frame;
  published.state.version = ProtocolVersion::V24;

  // Out of band first: every payload the transactions below name is in the store before any
  // sink can be read.
  if (!store_payloads(published, frame)) {
    return false;
  }

  // HC5: published, it is immutable and shared (the lanes' formation and the live hub hold it).
  const std::shared_ptr<const rs::Captured> target =
      std::make_shared<const rs::Captured>(std::move(published));
  bool ok = true;
  // PM1 sabotage perturb-instance: the encoder
  // adds 1.0 to the first multimesh buffer float of every /11 transaction from the frame on.
  const bool perturb_instance = sabotage_.kind == SabotageKind::PerturbInstance &&
                                sabotage_frame_reached;
  // PM5 sabotage perturb-seed: the encoder adds 1 to the seed of
  // the first particles entry of every /12 transaction from the frame on.
  const bool perturb_seed = sabotage_.kind == SabotageKind::PerturbSeed &&
                            sabotage_frame_reached;
  // Full sink: its new inline records, then make_full every frame. Patch sink: its new inline
  // records, then make_full the first time and make_patch(previous, published) after it, under
  // patch-drop-item without the highest-id item at exactly the sabotage frame.
  LaneJob hinted;  // both sinks write the same hint records
  plan_hints(*target, frame, &hinted);
  for (Lane *lane : {&lanes_[0], &lanes_[1]}) {
    if (lane->sink == nullptr) {
      continue;
    }
    LaneJob job;
    job.lane = lane;
    job.target = target;
    if (lane == &lanes_[1] && has_previous_) {
      job.base = previous_;
    }
    job.drop_item = lane == &lanes_[1] && sabotage_.kind == SabotageKind::PatchDropItem &&
                    frame == sabotage_.frame;
    job.perturb_instance = perturb_instance;
    job.perturb_seed = perturb_seed;
    job.frame = frame;
    job.snapshot_ns = snapshot_ns;
    if (!meta_batches_.empty()) {
      job.meta_batches = std::move(meta_batches_);  // TAG1: the first lane applies them
      meta_batches_.clear();
    }
    job.withdrawals = hinted.withdrawals;
    job.hints = hinted.hints;
    if (!plan_inline(lane, *target, &job.records)) {
      ok = false;
      continue;
    }
    ++lane->transactions;
    if (former_ == nullptr) {
      ok = form_lane(job, false) && ok;
      continue;
    }
    // HC5: formed on the writer, behind this publication's store writes.
    std::size_t bytes = 0;
    for (const std::string &hash : job.records) {
      bytes += target->payloads.find(hash)->second->identity_size();
    }
    const std::vector<std::string> records = job.records;
    const bool queued = former_->submit(
        [this, job](std::string *error) {
          if (!form_lane(job, true)) {
            *error = "transaction write failed";
            return false;
          }
          return true;
        },
        bytes, nullptr);
    if (events_) {
      for (const std::string &hash : records) {
        events_("inline", hash, target->payloads.find(hash)->second->identity_size(), queued,
                frame);
      }
    }
    ok = queued && ok;
  }
  // Kept with or without a patch sink: the patch sink's next base, and the copy the live
  // adapter delivers (last_published()).
  previous_ = target;
  has_previous_ = true;
  return ok;
}

bool Publisher::finish(EndReason reason) {
  if (finished_) {
    return true;
  }
  finished_ = true;
  bool ok = true;
  if (former_ != nullptr) {
    ok = former_->drain();  // HC5: the lanes' stats are the writer's until here
  }
  for (Lane &lane : lanes_) {
    if (lane.sink == nullptr) {
      continue;
    }
    End end;
    end.transactions = lane.transactions;
    end.reason = reason;
    end.stats = lane.stats;
    const std::vector<std::uint8_t> bytes = encode_end(end);
    ok = lane.sink->write(bytes) && lane.sink->flush() && ok;
    lane.sink->close();
  }
  return ok;
}

}  // namespace rs2
}  // namespace grc
