// Replay the draw golden or a synthetic scene through the encoder thread's formation
// phases. Each replay starts with fresh history, then reuses scratch/output buffers
// as on a single live connection. Synthetic measurements exclude the initial full.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <vector>

#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs2_golden_states.h"
#include "rs_live_coding.h"

namespace {
using namespace grc;
using namespace grc::rs2;
using Bytes = std::vector<std::uint8_t>;
// The encoder is single-threaded. CPU time keeps scheduler wait out of this benchmark.
using Tick = std::clock_t;

std::uint32_t u32(const std::uint8_t *p) {
  return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
         (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}

std::vector<Bytes> golden_transactions(const std::filesystem::path &path,
                                        std::string *framing_status = nullptr) {
  std::ifstream file(path, std::ios::binary);
  Bytes recording(std::istreambuf_iterator<char>(file), {});
  const Bytes header = magic(ProtocolVersion::V24);
  auto refuse = [&](const char *status) -> std::vector<Bytes> {
    if (framing_status == nullptr) std::abort();
    *framing_status = status;
    return {};
  };
  if (!file.is_open()) return refuse("unreadable");
  if (recording.size() < header.size() ||
      !std::equal(header.begin(), header.end(), recording.begin())) {
    return refuse("bad-magic");
  }
  std::vector<Bytes> txs;
  for (std::size_t at = header.size(); at < recording.size();) {
    if (recording.size() - at < 8) return refuse("truncated-frame-header");
    const std::size_t size = std::size_t{4} + u32(recording.data() + at);
    const std::size_t meta_size = u32(recording.data() + at + 4);
    if (size < 8 || size > recording.size() - at || meta_size > size - 8) {
      return refuse("invalid-frame-length");
    }
    const std::string_view meta(reinterpret_cast<const char *>(recording.data() + at + 8), meta_size);
    if (meta.starts_with("{\"type\":\"transaction\"")) {
      txs.emplace_back(recording.begin() + at, recording.begin() + at + size);
    }
    at += size;
  }
  if (framing_status != nullptr) *framing_status = "ok";
  return txs;
}

// Mesh bodies use two-dimensional positions and UV pairs, with predictable but
// non-uniform motion. State construction is outside the measured encoder phases.
std::shared_ptr<const Bytes> mesh_body(int mesh, int vertices, int frame) {
  auto body = std::make_shared<Bytes>();
  body->reserve(40 + 16 * vertices);
  auto append = [&](float value) {
    const auto word = std::bit_cast<std::uint32_t>(value);
    for (int byte = 0; byte < 4; ++byte) {
      body->push_back(static_cast<std::uint8_t>(word >> (8 * byte)));
    }
  };
  for (int i = 0; i < 10; ++i) append(0.0f);
  for (int v = 0; v < vertices; ++v) {
    const float angle = float(v) * 0.019f + float(mesh) * 0.3f;
    append(0.25f * v + 10.0f * std::sin(angle + 0.05f * frame));
    append(0.125f * v + 7.0f * std::cos(angle + 0.08f * frame));
  }
  for (int v = 0; v < vertices; ++v) {
    append(float(v % 64) / 64.0f);
    append(float(v / 64) / 64.0f);
  }
  return body;
}

std::vector<Snapshot> synthetic_states() {
  constexpr int kItems = 1700, kTextures = 80, kMeshes = 60, kDynamic = 20;
  Snapshot first;
  first.seq = first.frame = 1;
  std::vector<std::uint32_t> ids;
  for (int i = 1; i <= kItems; ++i) {
    ItemState item;
    item.id = i;
    item.parent = {ParentKind::Canvas, 1};
    item.draw_index = i;
    item.content_version = 1;
    item.xform = kIdentityXform;
    item.xform[4] = float(i % 80) * 8.0f;
    item.xform[5] = float(i / 80) * 8.0f;
    item.commands = {golden::add_texture_rect(true, (i - 1) % kTextures + 1,
                                                false, false, {0, 0, 24, 24})};
    if (i <= kMeshes) item.commands = {golden::add_mesh(i, kIdentityXform)};
    first.items.push_back(std::move(item));
    ids.push_back(i);
  }
  first.canvases = {golden::root_canvas(std::move(ids))};
  for (int i = 1; i <= kTextures; ++i) {
    TextureEntry texture;
    texture.id = i;
    texture.has_hash = texture.has_format = true;
    texture.hash = golden::kHashA1;
    texture.format = "RGBA8";
    texture.width = texture.height = 16;
    texture.payload_bytes = 1135;
    first.textures.push_back(std::move(texture));
  }
  const auto format = golden::kArrayFormatTexUv | golden::kArrayFlagUse2dVertices;
  for (int i = 1; i <= kMeshes; ++i) {
    const auto vertices = 200 + (i - 1) % kDynamic * 1300 / (kDynamic - 1);
    auto surface = golden::mesh_surface(golden::kHashMesh1B, 297, Primitive::Triangles,
                                        golden::kMesh1SurfaceBFormat, 4, 6);
    if (i <= kDynamic) {
      surface = golden::mesh_surface("", 0, Primitive::TriangleStrip, format, vertices, 0);
      surface.body = mesh_body(i, vertices, 1);
      surface.payload_bytes = surface.body->size();
    }
    auto mesh = golden::mesh_entry(MeshStatus::Ok, 1, {std::move(surface)});
    mesh.id = i;
    mesh.dynamic = i <= kDynamic;
    mesh.content_serial = 1;
    first.meshes.push_back(std::move(mesh));
  }
  std::vector<Snapshot> states;
  states.push_back(std::move(first));
  for (int frame = 2; frame <= 19; ++frame) {
    Snapshot next = states.back();
    next.seq = next.frame = frame;
    for (int i = 0; i < kDynamic; ++i) {
      auto &mesh = next.meshes.mut(i);
      ++mesh.content_serial;
      ++mesh.version;
      auto &surface = mesh.surfaces.front();
      surface.body = mesh_body(i + 1, surface.vertex_count, frame);
    }
    for (int i = 0; i < 60; ++i) {
      auto &item = next.items.mut((frame * 60 + i) % kItems);
      if (i < 30) {
        item.xform[4] += 0.25f;
      } else {
        ++item.content_version;
        item.commands = {golden::add_texture_rect(true, (item.id + frame) % kTextures + 1,
                                                   false, false, {0, 0, 24, 24})};
      }
    }
    states.push_back(std::move(next));
  }
  return states;
}

void write_bytes(std::ofstream &file, const Bytes &bytes) {
  file.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

// Compare the decoded canonical and re-predicted records across every fixture,
// including framed decoder refusals and explicit framing failures.
int golden_dump(const char *path) {
  std::vector<std::filesystem::path> files;
  for (const auto &file : std::filesystem::recursive_directory_iterator(GRC_GOLDEN24_DIR)) {
    if (file.path().extension() == ".rs24") files.push_back(file.path());
  }
  std::sort(files.begin(), files.end());
  std::ofstream out(path, std::ios::binary);
  std::size_t transactions = 0, decoded = 0, malformed = 0;
  for (const auto &file : files) {
    rs13::Predictor reader, writer;
    std::string framing;
    const auto frames = golden_transactions(file, &framing);
    out << std::filesystem::relative(file, GRC_GOLDEN24_DIR).generic_string()
        << " framing=" << framing << '\n';
    if (framing != "ok") {
      ++malformed;
      continue;
    }
    std::size_t seq = 0;
    for (const auto &wire : frames) {
      ++transactions;
      Bytes raw, predicted;
      const auto status = reader.decode(wire, &raw);
      out << "transaction " << ++seq << " decode=" << rs13::to_wire(status) << '\n';
      if (status == rs13::Status::Ok) {
        ++decoded;
        write_bytes(out, raw);
        const auto result = writer.encode(raw, &predicted);
        out << "encode=" << rs13::to_wire(result) << '\n';
        if (result == rs13::Status::Ok) write_bytes(out, predicted);
      }
    }
  }
  std::printf("%zu recordings, %zu malformed framing, %zu transactions, %zu decoded\n",
              files.size(), malformed, transactions, decoded);
  return !out || files.empty() || transactions == 0;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc == 3 && std::string_view(argv[1]) == "goldens") return golden_dump(argv[2]);
  const int repeats = argc > 1 ? std::atoi(argv[1]) : 200;
  if (repeats <= 0) return 2;
  const bool synthetic = argc > 2 && std::string_view(argv[2]) == "synthetic";
  std::vector<Snapshot> states;
  std::vector<Bytes> expected;
  if (synthetic) {
    states = synthetic_states();
  } else {
    for (int n = 1; n <= 19; ++n) states.push_back(golden::draw_state(n));
    expected = golden_transactions(std::filesystem::path(GRC_GOLDEN24_DIR) / "draw-patch.rs24");
    if (expected.size() != states.size()) return 2;
  }
  std::ofstream raw_dump, predicted_dump, coded_dump;
  if (argc > 3) {
    const std::string prefix(argv[3]);
    raw_dump.open(prefix + ".raw", std::ios::binary);
    predicted_dump.open(prefix + ".predicted", std::ios::binary);
    coded_dump.open(prefix + ".coded", std::ios::binary);
    if (!raw_dump || !predicted_dump || !coded_dump) return 2;
  }
  std::array<Tick, 5> total{};
  std::uint64_t coded_bytes = 0, raw_bytes = 0, predicted_bytes = 0, updates = 0;
  std::size_t min_raw = std::numeric_limits<std::size_t>::max(), max_raw = 0;
  for (int r = 0; r < repeats + 1; ++r) {
    rs13::Predictor predictor, reader;
    rs13::PredictMeta meta;
    Bytes previous, predicted;
    for (std::size_t i = 0; i < states.size(); ++i) {
      const bool full = i == 0 || (!synthetic && states[i].seq == 6);
      const auto t0 = std::clock();
      TxMeta stamp;
      stamp.version = states[i].version;
      stamp.seq = states[i].seq;
      stamp.frame = states[i].frame;
      if (!full) stamp.base_seq = states[i - 1].seq;
      Bytes raw;
      std::clock_t t1, t2;
      {  // The live path releases the transaction before it predicts: its cleanup belongs to the metadata phase.
        TransactionForEncoding formed = full
            ? TransactionForEncoding{make_full(states[i], stamp), {}}
            : make_patch_for_encoding(states[i - 1], states[i], stamp);
        Transaction &tx = formed.transaction;
        // The golden draw recording writes the unsupported list on every patch.
        if (!synthetic && !full) {
          tx.unsupported_as_base = false;
          tx.unsupported = states[i].unsupported;
        }
        t1 = std::clock();
        raw = encode_transaction(formed);
        t2 = std::clock();
        rs13::predict_meta(tx, &meta);
      }
      const auto t3 = std::clock();
      const rs13::Predictor before = predictor;
      if (predictor.encode(meta, raw.data(), raw.size(), &predicted) != rs13::Status::Ok) {
        return 1;
      }
      const auto t4 = std::clock();
      Bytes coded;
      if (!rs::live_coding::encode_transaction(
              predicted.data(), predicted.size(), stamp.seq, full ? nullptr : previous.data(),
              full ? 0 : previous.size(), full ? 0 : stamp.base_seq, &coded)) {
        return 1;
      }
      const auto t5 = std::clock();
      if (r == 0) {
        if (!synthetic && predicted != expected[i]) {
          std::fprintf(stderr, "golden mismatch at transaction %zu\n", i + 1);
          return 1;
        }
        Bytes decoded, decoded_raw;
        std::uint64_t seq = 0, base_seq = 0;
        std::string error;
        if (!rs::live_coding::decode(coded.data(), coded.size(), full ? nullptr : &previous,
                                     &decoded, &seq, &base_seq, &error) || decoded != predicted ||
            reader.decode(decoded, &decoded_raw) != rs13::Status::Ok || decoded_raw != raw) {
          std::fprintf(stderr, "round-trip mismatch at transaction %zu: %s\n", i + 1, error.c_str());
          return 1;
        }
        if (raw_dump.is_open()) {
          write_bytes(raw_dump, raw);
          write_bytes(predicted_dump, predicted);
          write_bytes(coded_dump, coded);
          if (!raw_dump || !predicted_dump || !coded_dump) return 1;
        }
      } else if (!synthetic || !full) {
        ++updates;
        const std::array times{t1 - t0, t2 - t1, t3 - t2, t4 - t3, t5 - t4};
        for (std::size_t k = 0; k < total.size(); ++k) total[k] += times[k];
        coded_bytes += coded.size();
        raw_bytes += raw.size();
        predicted_bytes += predicted.size();
        min_raw = std::min(min_raw, raw.size());
        max_raw = std::max(max_raw, raw.size());
      }
      previous.swap(predicted);
    }
    const auto reuse = predictor.reuse_stats();
    if (synthetic && (reuse.made != 3 || reuse.reused != states.size() - 3)) {
      std::fprintf(stderr, "synthetic history expected 3 states made, %zu reused; got %llu, %llu\n",
                   states.size() - 3, static_cast<unsigned long long>(reuse.made),
                   static_cast<unsigned long long>(reuse.reused));
      return 1;
    }
  }
  const double ns_per_tick = 1e9 / CLOCKS_PER_SEC;
  const double diff = total[0] * ns_per_tick / updates;
  const double encode = total[1] * ns_per_tick / updates;
  const double typed = total[2] * ns_per_tick / updates;
  const double predict = total[3] * ns_per_tick / updates;
  const double coding = total[4] * ns_per_tick / updates;
  if (synthetic && (min_raw < 100000 || max_raw > 400000)) return 1;
  std::printf("updates=%llu diff_ns=%.1f encode_ns=%.1f typed_ns=%.1f predict_ns=%.1f coding_ns=%.1f "
              "total_ns=%.1f raw_bytes=%.1f predicted_bytes=%.1f coded_bytes=%.1f min_raw=%zu max_raw=%zu\n",
              static_cast<unsigned long long>(updates), diff, encode, typed, predict, coding,
              diff + encode + typed + predict + coding, double(raw_bytes) / updates,
              double(predicted_bytes) / updates, double(coded_bytes) / updates, min_raw, max_raw);
}
