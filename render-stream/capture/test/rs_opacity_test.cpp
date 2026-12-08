#include "rs_opacity.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_texture_cache.h"
#include "rs_texture_delivery.h"
#include "rs_gate8_policy.h"
#include "rs_sha256.h"
#include "rs_hints.h"
#include "rs_texture_worker.h"
#include "rs_payload_rest.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#ifdef GRC_ENGINE_DECODERS
#define BCDEC_IMPLEMENTATION
#include "thirdparty/misc/bcdec.h"
#include "DecodeRGB.hpp"
#endif

using namespace grc::rs;
using namespace grc::rs2;
void check(bool ok, const char *why) {
  if (!ok) { std::cerr << "FAIL: " << why << '\n'; std::exit(1); }
}
std::vector<std::uint8_t> image(unsigned w, unsigned h) {
  std::vector<std::uint8_t> rgba(w * h * 4, 255);
  std::uint32_t seed = 0x12345678;
  for (std::size_t i = 3; i < rgba.size(); i += 4) {
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
    rgba[i] = seed % 97 == 0 ? 254 : 255;
  }
  return rgba;
}

void test_uastc_hint_version(const std::string &hash, std::size_t map_size) {
  TextureVariant variant;
  variant.encoding = VariantEncoding::Uastc;
  variant.hash = std::string(64, 'b');
  variant.payload_bytes = 128;
  variant.has_params = true;
  variant.params = "basisu-1.60/uastc-l1/zstd6/linear";
  variant.opacity_hash = hash;
  variant.opacity_payload_bytes = map_size;

  hints::Table table;
  hints::Source source;
  source.hint.hash = std::string(64, 'c');
  source.hint.payload_bytes = 19000;
  source.hint.variants = {variant};
  check(table.add(std::move(source)), "UASTC hint table add");
  table.walk();
  const auto record_for = [&](ProtocolVersion version) {
    hints::Sent sent;
    hints::Diff d;
    hints::diff(table, &sent, 1, hints::Sabotage::None, 8, &d, version);
    check(d.records.size() == 1, "UASTC hint table emits one record");
    return *d.records.front();
  };
  const auto hint20 = record_for(ProtocolVersion::V20);
  const std::string ref = ",\"opacity\":{\"hash\":\"" + hash + "\",\"payload_bytes\":" +
                          std::to_string(map_size) + "}";
  const auto has_reference = [&](const std::vector<std::uint8_t> &record) {
    return std::search(record.begin(), record.end(), ref.begin(), ref.end()) != record.end();
  };
  const std::string opacity_key = "\"opacity\":";
  check(std::search(hint20.begin(), hint20.end(), opacity_key.begin(), opacity_key.end()) == hint20.end() &&
            record_for(ProtocolVersion::V22) == hint20,
        "/20 and /22 hints are byte-identical and omit UASTC opacity");

  TextureEntry texture;
  texture.id = 1;
  texture.variants = {variant};
  Transaction tx;
  tx.version = ProtocolVersion::V23;
  tx.textures = {texture};
  check(has_reference(encode_transaction(tx)), "/23 transaction carries UASTC opacity");
  check(has_reference(record_for(ProtocolVersion::V23)),
        "/23 hint carries the transaction's UASTC opacity reference");
}

int main(int argc, char **argv) {
  if (argc == 3 && std::string(argv[1]) == "--write") {
    auto rgba = image(67, 71);
    auto map = encode_opacity(67, 71, rgba.data(), rgba.size(), 4, 3);
    std::ofstream out(argv[2], std::ios::binary);
    out.write(reinterpret_cast<const char *>(map.data()), map.size());
    return out.good() ? 0 : 1;
  }
  if (argc == 2 && std::string(argv[1]) == "--bench") {
    auto rgba = image(2048, 2048);
    std::size_t total = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 30; ++i) total += encode_opacity(2048, 2048, rgba.data(), rgba.size(), 4, 3).size();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::cout << ms / (30 * 2048.0 * 2048.0 / 1e6) << " ms/megatexel; " << total / 30 << " bytes/map\n";
    return 0;
  }
  bool on = true; std::string error;
  check(parse_opacity_maps(nullptr, &on, &error) && !on, "maps default off");
  check(parse_opacity_maps("off", &on, &error) && !on, "explicit off");
  check(parse_opacity_maps("on", &on, &error) && on, "explicit on");
  check(!parse_opacity_maps("true", &on, &error), "invalid switch refused");
  Gate8Policy policy;
  check(parse_gate8_policy("20", nullptr, nullptr, nullptr, &policy, &error), "/20 parses");
  check(gate8_live_subprotocols(policy).front() == std::string("render-stream.20"), "/20 offered first");
  auto rgba = image(67, 71);
  auto map = encode_opacity(67, 71, rgba.data(), rgba.size(), 4, 3);
  check(map.size() > 18 && map[16] == 2 && map[17] == 0, "mixed map");
  std::vector<std::uint8_t> opaque(4 * 7 * 9, 255);
  check(encode_opacity(7, 9, opaque.data(), opaque.size(), 4, 3)[17] == 1, "opaque flag");
  std::fill(opaque.begin(), opaque.end(), 0);
  check(encode_opacity(7, 9, opaque.data(), opaque.size(), 4, 3)[17] == 2, "zero flag");
  std::fill(opaque.begin(), opaque.end(), 255); opaque[3] = 254;
  auto fail = encode_opacity(7, 9, opaque.data(), opaque.size(), 4, 3);
  check((fail[19] & 1) == 0, "alpha 254 clears entire cell");
  check(encode_opacity(0, 1, opaque.data(), opaque.size(), 4, 3).empty(), "invalid dimensions fail closed");
  const auto dir = std::filesystem::temp_directory_path() / ("gom1-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  TextureCache cache; CacheConfig config; config.dir = dir.string();
  check(cache.open(config, &error), "cache open");
  const CacheKey key{std::string(64, 'a'), "opacity", "gom1/cell2"};
  const auto hash = grc::sha256_hex(map.data(), map.size());
  check(cache.put(key, hash, map.data(), map.size(), "gom1"), "persistent opacity put");
  cache.close(); check(cache.open(config, &error), "cache reopen");
  std::vector<std::uint8_t> loaded; std::string loaded_hash;
  check(cache.get(key, &loaded, &loaded_hash) == CacheResult::Hit && loaded == map && loaded_hash == hash, "persistent opacity hit");
  cache.close(); std::filesystem::remove_all(dir);
  auto large_rgba = image(1024, 1024);
  auto large_map = encode_opacity(1024, 1024, large_rgba.data(), large_rgba.size(), 4, 3);
  PayloadPtr coded = std::make_shared<PayloadBytes>(large_map.begin(), large_map.end());
  RestConfig rest; rest.coding = RestCoding::Zstd; set_rest_config(rest);
  code_at_rest(&coded);
  check(coded->coded(), "GOM1 coded at rest");
  const auto identity = identity_of(coded, InflateSite::Get);
  check(identity && std::equal(identity->begin(), identity->end(), large_map.begin(), large_map.end()),
      "resource coding preserves GOM1 exactly");
  set_rest_config(RestConfig());
  TextureVariant v; v.hash = std::string(64, 'b'); v.payload_bytes = 100;
  v.has_format = true; v.format = "BPTC_RGBA";
  TextureEntry t; t.id = 1; t.has_hash = true; t.hash = std::string(64, 'c'); t.has_format = true; t.format = "RGBA8";
  t.width = 67; t.height = 71; t.payload_bytes = 19000; t.variants.push_back(v);
  Transaction tx; tx.version = ProtocolVersion::V20; tx.textures.push_back(t);
  const auto off = encode_transaction(tx);
  tx.textures[0].variants[0].opacity_hash = hash;
  tx.textures[0].variants[0].opacity_payload_bytes = map.size();
  const auto with = encode_transaction(tx);
  check(with != off, "/20 emits map");
  ResourceHint hint; hint.variants = tx.textures[0].variants;
  const auto hint19 = encode_resource_hint(hint);
  hint.wire_version = ProtocolVersion::V20;
  check(encode_resource_hint(hint) != hint19, "hint map version gating");
  hints::Table table; hints::Source src; src.hint.variants = hint.variants;
  src.hint.hash = t.hash; src.hint.payload_bytes = 1;
  check(table.add(std::move(src)), "hint table add"); table.walk();
  hints::Sent sent19, sent20, sent23; hints::Diff d19, d20, d23;
  hints::diff(table, &sent19, 1, hints::Sabotage::None, 8, &d19, ProtocolVersion::V19);
  hints::diff(table, &sent20, 1, hints::Sabotage::None, 8, &d20, ProtocolVersion::V20);
  check(d19.records.size() == 1 && d20.records.size() == 1 && *d19.records[0] != *d20.records[0],
      "hint table chooses connection version");
  hints::diff(table, &sent23, 1, hints::Sabotage::None, 8, &d23, ProtocolVersion::V23);
  check(d23.records.size() == 1 && *d23.records[0] == *d20.records[0],
        "/23 preserves /20 block-only hints byte for byte");
  test_uastc_hint_version(hash, map.size());
  Snapshot snapshot; snapshot.textures.push_back(tx.textures[0]);
  const auto names = payload_names(snapshot);
  check(names.size() == 3 && names[2].hash == hash, "map follows variant in names");
  InlinePolicy inline_policy; inline_policy.inline_max_bytes = 100000;
  check(inline_names(snapshot, inline_policy).size() == 1, "maps not inlined by default");
  inline_policy.inline_variants = true;
  check(inline_names(snapshot, inline_policy).size() == 3, "inline alternative includes map");
  PayloadCopy actual; actual.status = "ok"; actual.hash = t.hash; actual.format = 5; actual.width = 67; actual.height = 71;
  actual.block_hash = v.hash; actual.block_format = v.format; actual.block_payload_bytes = 100;
  actual.block_bytes = std::make_shared<PayloadBytes>(map.begin(), map.end());
  actual.opacity_hash = hash; actual.opacity_payload_bytes = map.size();
  actual.opacity_bytes = actual.block_bytes;
  auto job = std::make_shared<TextureJob>(actual);
  job->finish(actual, actual.block_bytes);
  PayloadCopy filled; job->fill(&filled);
  check(filled.opacity_bytes == actual.opacity_bytes && filled.opacity_hash == hash, "worker fill retains map");
  Captured captured; captured.state.textures.push_back(t); captured.pending.push_back({0, job});
  check(resolve_captured(&captured, false, &error), "worker resolves");
  check(captured.state.textures[0].variants[0].opacity_hash == hash && captured.payloads.count(hash),
      "worker resolution publishes map and body");
  tx.version = ProtocolVersion::V19;
  const auto old = encode_transaction(tx);
  tx.textures[0].variants[0].opacity_hash.clear();
  check(encode_transaction(tx) == old, "/19 suppresses map byte identically");
  tx.version = ProtocolVersion::V20;
  check(encode_transaction(tx) == off, "map omission restores identical /20 bytes");
#ifdef GRC_ENGINE_DECODERS
  // These are the exact CPU decoders used by Godot's Image.decompress.
  // BC7 mode 6: endpoints RGBA=127, p-bits=1 => alpha 255 for every index.
  alignas(8) std::uint8_t bc7[16] = {};
  auto put = [&](unsigned bit, unsigned n, unsigned value) {
    for (unsigned i = 0; i < n; ++i) if (value & (1u << i)) bc7[(bit+i)/8] |= 1u << ((bit+i)%8);
  };
  put(6, 1, 1); put(49, 7, 127); put(56, 7, 127); put(63, 2, 3);
  std::uint8_t decoded[64] = {};
  bcdec_bc7(bc7, decoded, 16);
  for (unsigned i = 3; i < 64; i += 4) check(decoded[i] == 255, "engine BC7 alpha exactly 255");
  check(encode_opacity(4, 4, decoded, 64, 4, 3)[17] == 1, "BC7 map opaque");
  alignas(8) std::uint8_t etc2[16] = {255, 0}; // EAC alpha base 255, multiplier 0.
  DecodeRGBABlock(etc2, decoded, 4);
  for (unsigned i = 3; i < 64; i += 4) check(decoded[i] == 255, "engine ETC2 alpha exactly 255");
  check(encode_opacity(4, 4, decoded, 64, 4, 3)[17] == 1, "ETC2 map opaque");
#endif
  std::cout << "opacity: passed\n";
}
