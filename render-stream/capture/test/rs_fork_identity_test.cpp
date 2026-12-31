// Which engines the capture admits, and that everything else is refused before any
// RenderingServer slot is called, on the offline-record and the live-table path. The forked
// build is chosen by version string and build ID. A fake server built from an ABI table
// records every slot call.
#include <sys/mman.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "abi.h"
#include "calib.h"
#include "calib_live.h"
#include "engine_profile.h"
#include "iface.h"
#include "rs_platform.h"

namespace {
int failures = 0;
void check(bool ok, const std::string &what) {
  if (!ok) {
    ++failures;
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
  }
}

constexpr const char *kForkVersion = "Godot Engine v4.7.2.stable.custom_build";
constexpr const char *kForkBuild = "e8990dcbf06af83ac5afcfef1d5a0bc494eed6c1";
constexpr const char *kOfficialVersion = "Godot Engine v4.7.2.stable.official";

// --- the fake server ----------------------------------------------------------------------

int slot_calls = 0;
void *object = nullptr;
void engine_code() {}
void any_slot() { ++slot_calls; }
grc::Color clear_color(void *) {
  ++slot_calls;
  return {0.25f, 0.5f, 0.75f, 1.0f};
}
GDExtensionObjectPtr singleton(GDExtensionConstStringNamePtr) { return object; }
GDExtensionMethodBindPtr color_bind(GDExtensionConstStringNamePtr, GDExtensionConstStringNamePtr,
                                    GDExtensionInt) {
  return reinterpret_cast<GDExtensionMethodBindPtr>(1);
}
void color_ptrcall(GDExtensionMethodBindPtr, GDExtensionObjectPtr, const GDExtensionConstTypePtr *,
                   GDExtensionTypePtr out) {
  const grc::Color color{0.25f, 0.5f, 0.75f, 1.0f};
  std::memcpy(out, &color, sizeof(color));
}

std::uint64_t address_of(void (*function)()) { return reinterpret_cast<std::uint64_t>(function); }

// The RTTI and both vtables a table describes, in one read-only mapping that stands for the
// engine's image. A code placeholder can coexist with null Object destructor entries.
struct Server {
  std::size_t object_prefix;
  std::uint64_t *page = nullptr;
  std::size_t bytes = 0;
  void *vptr = nullptr;
  grc::ProcessFingerprint fp;

  explicit Server(const grc::AbiTable &table, const char *version = kForkVersion,
                  const char *build = kForkBuild, std::size_t prefix = 22,
                  grc::Calibration *record = nullptr)
      : object_prefix(prefix) {
    const std::size_t slots = prefix + table.new_virtuals.size();
    const std::size_t abstract = 64, concrete = abstract + slots + 8;
    bytes = ((concrete + slots + 8) * 8 + 0xffff) & ~std::size_t{0xffff};
    page = static_cast<std::uint64_t *>(
        ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (page == MAP_FAILED) {
      std::perror("mmap");
      std::exit(1);
    }
    std::memcpy(page + 8, "15RenderingServer", 18);
    std::memcpy(page + 16, "22RenderingServerDefault", 25);
    page[32] = page[40] = address_of(&engine_code);
    page[33] = address(8);
    page[41] = address(16);
    page[42] = address(32);
    page[abstract + 1] = address(32);
    page[concrete + 1] = address(40);
    const bool code = record && record->placeholder_kind == "code";
    for (std::size_t i = 0; i < slots; ++i) {
      const bool pure = i >= prefix && table.new_virtuals[i - prefix].pure;
      page[abstract + 2 + i] = pure ? (code ? address_of(&engine_code) : 0) : address_of(&any_slot);
      if (code && (i == prefix - 2 || i == prefix - 1)) page[abstract + 2 + i] = 0;
      page[concrete + 2 + i] = address_of(&any_slot);
    }
    for (const auto &[key, index] : table.wanted_slots) {
      if (key == "get_default_clear_color") {
        page[concrete + 2 + prefix + static_cast<std::size_t>(index)] =
            reinterpret_cast<std::uint64_t>(&clear_color);
      }
    }
    page[abstract + 2 + slots] = page[concrete + 2 + slots] = 1;  // ends both tables
    check(::mprotect(page, bytes, PROT_READ) == 0, "protect the fake image");
    vptr = page + concrete + 2;

    fp.exe_sha256 = std::string(64, 'a');
    fp.version_string = version;
    fp.build_id = build;
    fp.exe_path = "/fixture/engine";
    fp.load_bias = address(0) - 0x1000;
    if (record) {
      record->abstract_vtable_vaddr = address(abstract) - fp.load_bias;
      record->concrete_vtable_vaddr = address(concrete) - fp.load_bias;
      if (code) record->pure_placeholder = address_of(&engine_code) - fp.load_bias;
    }
    fp.pie = true;
    for (const std::uint64_t code : {address_of(&engine_code), address_of(&any_slot),
                                     reinterpret_cast<std::uint64_t>(&clear_color)}) {
      fp.exec_ranges.push_back({code, code + 1});
    }
    char map[160];
    std::snprintf(map, sizeof(map), "%llx-%llx r--p 00000000 00:00 0 /fixture/engine",
                  static_cast<unsigned long long>(address(0)),
                  static_cast<unsigned long long>(address(0) + bytes));
    fp.exe_maps = {map};
  }
  ~Server() { ::munmap(page, bytes); }
  Server(const Server &) = delete;
  Server &operator=(const Server &) = delete;

  std::uint64_t address(std::size_t word) const {
    return reinterpret_cast<std::uint64_t>(page + word);
  }

  // The calibration the live-table path derives, reading only.
  grc::Calibration derive(const grc::AbiTable &table) {
    object = &vptr;
    grc::Calibration calib;
    std::vector<grc::CheckResult> checks;
    std::string error;
    check(grc::derive_live_calibration(table, fp, &calib, &checks, &error), "derive: " + error);
    return calib;
  }
};

// The same calibration as an offline record gives it.
grc::Calibration recorded(const grc::Calibration &derived, const grc::AbiTable &table) {
  const std::string path = "rs-fork-identity-" + std::to_string(grc::rs::process_id()) + ".json";
  std::ofstream(path) << grc::serialize_derived_calibration(derived, table);
  grc::Calibration record;
  std::string error;
  check(grc::load_calibration(path, &record, &error), "parse the record: " + error);
  std::remove(path.c_str());
  return record;
}

// check_live_engine against the server, as the arm path calls it for either source.
struct Outcome {
  std::string refusal, detail;
  int calls;
};
Outcome live(const grc::Calibration &calib, Server &server, const grc::ProcessFingerprint &fp) {
  object = &server.vptr;
  slot_calls = 0;
  grc::LiveVtableFacts facts;
  std::vector<grc::CheckResult> checks;
  const char *refusal = grc::check_live_engine(calib, fp, &facts, &checks);
  Outcome out{refusal == nullptr ? "" : refusal, "", slot_calls};
  for (const auto &result : checks) {
    if (!result.ok) out.detail += result.name + ": " + result.detail + "; ";
  }
  return out;
}

void refused(const Outcome &out, const std::string &reason, const std::string &detail,
             const std::string &what) {
  check(out.refusal == reason, what + ": refusal '" + out.refusal + "' " + out.detail);
  check(out.detail.find(detail) != std::string::npos, what + ": detail " + out.detail);
  check(out.calls == 0, what + ": " + std::to_string(out.calls) + " slot call(s)");
}

grc::AbiTable load(const std::string &name) {
  grc::AbiTable table;
  std::string error;
  check(grc::load_abi_table(std::string(GRC_CALIBRATION_DIR) + "/abi/" + name, &table, &error), error);
  return table;
}

// Every slot one later, with as many virtuals: a new first one, the last one gone.
grc::AbiTable shifted(grc::AbiTable table) {
  table.new_virtuals.insert(table.new_virtuals.begin(), {"shifted_by_one", false});
  table.new_virtuals.pop_back();
  for (auto &[key, index] : table.wanted_slots) ++index;
  return table;
}

void passes(const Outcome &out, const std::string &what) {
  check(out.refusal.empty() && out.calls == 1,
        what + " passes: '" + out.refusal + "' " + out.detail + std::to_string(out.calls));
}

std::int64_t &slot_of(grc::Calibration &calib, const std::string &name) {
  for (auto &entry : calib.slots) {
    if (entry.first == name) return entry.second;
  }
  check(false, "the record names " + name);
  static std::int64_t none = -1;
  return none;
}

void official_411() {
  using namespace grc;
  const char *version = "Godot Engine v4.1.1.stable.official";
  const auto *profile = engine_profile_for_identity(version, "", "linux-x86_64");
  check(profile && profile->id == "4.1.1", "official 4.1.1 on Linux");
  check(!engine_profile_for_identity(version, "", "windows-x86_64") &&
            !engine_profile_for_version("Godot Engine v4.1.1.stable.mono.official") &&
            !engine_profile_for_version("Godot Engine v4.1.1.stable.custom_build"),
        "only official Linux 4.1.1");
  const auto table = load("godot-4.1.1-rendering-server.json");
  Calibration record;
  std::string error;
  if (!load_calibration(std::string(GRC_CALIBRATION_DIR) + "/godot-4.1.1-stable-linux-release.json",
                        &record, &error)) {
    check(false, error);
    return;
  }
  check(record.placeholder_kind == "code" && record.pure_placeholder == 0x385bc50,
        "4.1.1 has a code placeholder");
  check(table.wanted_slots.size() == 162 && profile && profile->slot_total == 162,
        "4.1.1 table and profile have 162 slots");
  for (const auto &[key, index] : table.wanted_slots) {
    check(record.slot(key) == index + 21, "4.1.1 record matches table for " + key);
  }
  Server server(table, version, "", 21, &record);
  passes(live(record, server, server.fp), "4.1.1 committed slots match the profile");
  auto moved = record;
  ++slot_of(moved, "canvas_item_add_rect");
  refused(live(moved, server, server.fp), "slot-mask-mismatch", "canvas_item_add_rect is at",
          "4.1.1 moved slot");
  auto extra = record;
  extra.slots.emplace_back("shader_create_from_code", 42);
  refused(live(extra, server, server.fp), "slot-mask-mismatch", "shader_create_from_code is absent in 4.1.1",
          "4.1.1 absent call");
  const auto omit_skeleton = [](Calibration &calib) {
    std::erase_if(calib.slots, [](const auto &entry) { return entry.first == "skeleton_create"; });
  };
  omit_skeleton(record);
  refused(live(record, server, server.fp), "slot-mask-mismatch", "161 slots, not 162",
          "4.1.1 missing skeleton_create");

  const auto old_table = load("godot-4.5.1-rendering-server.json");
  Server old(old_table, "Godot Engine v4.5.1.stable.official", "", 23);
  auto older = recorded(old.derive(old_table), old_table);
  omit_skeleton(older);
  passes(live(older, old, old.fp), "4.5.1 without skeleton_create");
}

// Official 4.7.2 is held to the slots of its committed table, whichever path calibrates it.
void official_472() {
  const auto table = load("godot-4.7.2-rendering-server.json");
  const auto prefix = grc::kGodot472.object_prefix;
  check(static_cast<std::size_t>(grc::kGodot472.slot_count - prefix) == table.new_virtuals.size(),
        "the profile's table size is the committed table's");
  check(grc::kGodot472.slot_total == table.wanted_slots.size(), "as many slots as the committed table");
  for (std::size_t i = 0; i < grc::kGodot472.slot_total; ++i) {
    const grc::EngineSlot &slot = grc::kGodot472.slots[i];
    const std::string name(slot.name);
    int matched = 0;
    for (const auto &[key, index] : table.wanted_slots) {
      matched += key == name && prefix + index == slot.slot ? 1 : 0;
    }
    check(matched == 1, "the committed table has " + name + " at " + std::to_string(slot.slot));
  }

  Server server(table, kOfficialVersion, "");
  const auto calib = server.derive(table);
  passes(live(calib, server, server.fp), "official 4.7.2's live table");
  const auto record = recorded(calib, table);
  passes(live(record, server, server.fp), "official 4.7.2's record");

  const std::string first = "particles_request_process_time", second = "viewport_set_size";
  auto swapped = record;
  std::swap(slot_of(swapped, first), slot_of(swapped, second));
  refused(live(swapped, server, server.fp), "slot-mask-mismatch", "engine_profile_slots",
          "an official record with two slots swapped");
  auto swapped_table = table;
  std::int64_t *a = nullptr, *b = nullptr;
  for (auto &[key, index] : swapped_table.wanted_slots) {
    if (key == first) a = &index;
    if (key == second) b = &index;
  }
  check(a != nullptr && b != nullptr && *a != *b, "the table has both calls");
  std::swap(*a, *b);
  refused(live(server.derive(swapped_table), server, server.fp), "slot-mask-mismatch",
          "engine_profile_slots", "an official live table with two slots swapped");

  // An optional hook may be absent from a calibration; a call the profile does not list may not.
  auto omitted = record;
  std::erase_if(omitted.slots, [&](const auto &entry) { return entry.first == first; });
  check(omitted.slots.size() + 1 == record.slots.size(), "one slot left out");
  passes(live(omitted, server, server.fp), "an official record without one optional slot");
  auto unknown = record;
  unknown.slots.emplace_back("canvas_item_add_nothing", slot_of(unknown, first));
  refused(live(unknown, server, server.fp), "slot-mask-mismatch", "engine_profile_slots",
          "an official record with an unknown call");
}

// 4.5.1 is its exact official version strings and MegaDot. Any other build of it is refused
// on both paths.
void builds_of_451() {
  const auto table = load("godot-4.5.1-rendering-server.json");
  Server server(table, "Godot Engine v4.5.1.stable.official", "",
                static_cast<std::size_t>(grc::kGodot451.object_prefix));
  const auto calib = server.derive(table);
  const auto record = recorded(calib, table);
  auto fp = server.fp;
  for (const char *version :
       {"Godot Engine v4.5.1.stable.official", "Godot Engine v4.5.1.stable.mono.official",
        "MegaDot v4.5.1.m.12.mono.custom_build", "MegaDot v4.5.1.m.14.mono.custom_build"}) {
    fp.version_string = version;
    passes(live(calib, server, fp), std::string(version) + ", live table,");
    passes(live(record, server, fp), std::string(version) + ", record,");
  }
  for (const char *version :
       {"Godot Engine v4.5.1.stable.custom_build", "Godot Engine v4.5.1.rc1.official"}) {
    fp.version_string = version;
    refused(live(calib, server, fp), "fingerprint-mismatch", "no engine profile",
            std::string(version) + ", live table");
    refused(live(record, server, fp), "fingerprint-mismatch", "no engine profile",
            std::string(version) + ", record");
  }
}

// Both 4.7.2 profiles were examined on Linux alone, so another platform is refused on both
// paths. 4.5.1 is still admitted on each platform the capture runs on.
void platforms() {
  struct Engine {
    const char *table, *version, *build;
    const grc::EngineProfile &profile;
  };
  for (const Engine &engine :
       {Engine{"godot-4.7.2-rendering-server.json", kOfficialVersion, "", grc::kGodot472},
        Engine{"godot-4.7.2-custom_build-e8990dcbf06a-rendering-server.json", kForkVersion,
               kForkBuild, grc::kGodot472Fork}}) {
    const auto table = load(engine.table);
    Server server(table, engine.version, engine.build,
                  static_cast<std::size_t>(engine.profile.object_prefix));
    const auto calib = server.derive(table);
    const auto record = recorded(calib, table);
    passes(live(calib, server, server.fp), std::string(engine.version) + " on Linux");
    for (const char *platform : {"windows-x86_64", "macos-arm64", "macos-x86_64", ""}) {
      auto fp = server.fp;
      fp.platform = platform;
      const std::string what = std::string(engine.version) + " on '" + platform + "'";
      refused(live(calib, server, fp), "fingerprint-mismatch", "no engine profile",
              what + ", live table");
      refused(live(record, server, fp), "fingerprint-mismatch", "no engine profile",
              what + ", record");
      check(grc::engine_profile_for_identity(engine.version, engine.build, platform) == nullptr,
            what + " has no profile");
    }
  }
  for (const char *platform : {"linux-x86_64", "windows-x86_64", "macos-arm64", "macos-x86_64"}) {
    check(grc::engine_profile_for_identity("Godot Engine v4.5.1.stable.official", "", platform) ==
              &grc::kGodot451,
          std::string("4.5.1 on ") + platform);
  }
}

void identities() {
  using namespace grc;
  const char *const platform = "linux-x86_64";
  check(engine_profile_for_identity(kForkVersion, kForkBuild, platform) == &kGodot472Fork, "the fork");
  const std::string other = std::string(39, '0') + "1";
  for (const std::string &build : {std::string(), other}) {
    check(engine_profile_for_identity(kForkVersion, build, platform) == nullptr,
          "the fork's version with build ID '" + build + "'");
  }
  for (const char *version :
       {kOfficialVersion, "Godot Engine v4.5.1.stable.official", "MegaDot v4.5.1.m.14.mono.custom_build",
        "Godot Engine v4.7.2.stable.custom_build.x", ""}) {
    check(engine_profile_for_identity(version, kForkBuild, platform) == nullptr,
          std::string("the fork's build ID under '") + version + "'");
  }
  check(engine_profile_for_version(kForkVersion) == nullptr, "the version alone is not the fork");
  // Official engines are chosen as before, whatever their build ID.
  for (const std::string &build : {std::string(), other}) {
    check(engine_profile_for_identity(kOfficialVersion, build, platform) == &kGodot472, "official 4.7.2");
    check(engine_profile_for_identity("Godot Engine v4.5.1.stable.official", build, platform) == &kGodot451,
          "official 4.5.1");
  }
  // Shared with 4.7.2, not copied; only the listed facts differ.
  check(kGodot472Fork.canvas_texture == kGodot472.canvas_texture &&
            kGodot472Fork.image_formats == kGodot472.image_formats &&
            kGodot472Fork.compressed_formats == kGodot472.compressed_formats &&
            kGodot472Fork.cowdata.data == kGodot472.cowdata.data &&
            kGodot472Fork.viewport_size_has_view_count &&
            kGodot472Fork.particle_process_time_has_residual,
        "4.7.2's layouts, signatures and formats");
  check(kGodot472Fork.object_prefix == 22 && kGodot472Fork.slot_count == 607, "607 slots");
  check(!kGodot472Fork.audio_hooks && !kGodot472Fork.canvas_storage_refusal.empty(), "refusals");
  check(kGodot472Fork.every_slot_required && !kGodot472.every_slot_required &&
            kGodot451.slots == nullptr,
        "the fork needs every slot, and 4.5.1 names none");
  check(kGodot472.canvas_storage_refusal.empty() && kGodot451.canvas_storage_refusal.empty(),
        "official profiles refuse no lookup");
}
}  // namespace

int main() {
  grc::g_iface.global_get_singleton = singleton;
  grc::g_iface.classdb_get_method_bind = color_bind;
  grc::g_iface.object_method_bind_ptrcall = color_ptrcall;
  identities();

  const auto table = load("godot-4.7.2-custom_build-e8990dcbf06a-rendering-server.json");
  Server server(table);
  const auto calib = server.derive(table);

  // The right engine passes, and the behavioural probe is its one slot call.
  const Outcome ok = live(calib, server, server.fp);
  check(ok.refusal.empty() && ok.calls == 1,
        "the fork passes: '" + ok.refusal + "' " + ok.detail + std::to_string(ok.calls));

  // Wrong identity, with the right table.
  struct Identity {
    const char *what, *version;
    std::string build;
  };
  for (const Identity &each : {Identity{"another build ID", kForkVersion, std::string(40, '0')},
                               Identity{"no build ID", kForkVersion, ""},
                               Identity{"official version, the fork's build ID", kOfficialVersion, kForkBuild}}) {
    auto fp = server.fp;
    fp.version_string = each.version;
    fp.build_id = each.build;
    refused(live(calib, server, fp), "fingerprint-mismatch", "no engine profile", each.what);
  }

  // The live-table path with a table one slot off: the server it derives from agrees with it,
  // so only the profile's slots can tell.
  const auto late = shifted(table);
  Server late_server(late);
  refused(live(late_server.derive(late), late_server, late_server.fp), "slot-mask-mismatch",
          "engine_profile_slots", "a live table shifted by one");

  // The offline-record path: the right identity and table shape, official 4.7.2's slots.
  const auto record = recorded(calib, table);
  grc::Calibration official;
  std::string error;
  check(grc::load_calibration(std::string(GRC_CALIBRATION_DIR) + "/godot-4.7.2-stable-linux-release.json",
                              &official, &error),
        "parse the official record: " + error);
  check(live(record, server, server.fp).refusal.empty(), "the fork's own record passes");
  auto wrong = record;
  wrong.slots = official.slots;
  refused(live(wrong, server, server.fp), "slot-mask-mismatch", "engine_profile_slots",
          "a record with official 4.7.2 slots");
  wrong = record;
  wrong.slot_count = official.slot_count;
  refused(live(wrong, server, server.fp), "slot-mask-mismatch", "engine_profile_slots",
          "a record with official 4.7.2's table size");
  // canvas2d added the four global calls. A table or record made before them loads as it did:
  // only the grant needs them. One that names them names the fork's slots, and every non-skeleton slot
  // is still required.
  const auto is_global = [](const std::string &name) {
    return name.rfind("global_shader_parameter_", 0) == 0;
  };
  for (const grc::Calibration *source : {&calib, &record}) {
    const auto is_light = [](const auto &slot) {
      return (slot.first.rfind("canvas_light_", 0) == 0 && slot.first != "canvas_light_attach_to_canvas") ||
             slot.first == "canvas_item_set_light_mask";
    };
    auto version_two = *source;
    check(std::erase_if(version_two.slots, is_light) == 16, "sixteen light slots");
    passes(live(version_two, server, server.fp), "a calibration made before canvas2d version 3");
    auto version_one = version_two;
    const auto is_skeleton = [](const auto &slot) { return slot.first.rfind("skeleton_", 0) == 0; };
    check(std::erase_if(version_one.slots, is_skeleton) == 5, "five fork skeleton slots");
    passes(live(version_one, server, server.fp), "a calibration made before canvas2d version 2");
    auto older = *source;
    std::vector<std::string> globals, others;
    older.slots.clear();
    for (const auto &slot : source->slots) {
      if (is_global(slot.first)) {
        globals.push_back(slot.first);
      } else {
        older.slots.push_back(slot);
        if (!is_skeleton(slot) && !is_light(slot)) others.push_back(slot.first);
      }
    }
    check(globals.size() == 4, "the fork names four global calls");
    const Outcome before = live(older, server, server.fp);
    check(before.refusal.empty(), "a calibration without the global calls passes: " + before.detail);
    for (const std::string &name : globals) {
      wrong = *source;
      for (auto &slot : wrong.slots) {
        if (slot.first == name) ++slot.second;
      }
      refused(live(wrong, server, server.fp), "slot-mask-mismatch", "engine_profile_slots",
              "a global call at another slot: " + name);
    }
    for (const std::string &name : others) {
      wrong = older;
      wrong.slots.erase(std::remove_if(wrong.slots.begin(), wrong.slots.end(),
                                       [&](const auto &slot) { return slot.first == name; }),
                        wrong.slots.end());
      refused(live(wrong, server, server.fp), "slot-mask-mismatch", "engine_profile_slots",
              "a calibration without " + name);
    }
  }

  official_411();
  official_472();
  builds_of_451();
  platforms();

  std::printf("%s\n", failures == 0 ? "rs_fork_identity: ok" : "rs_fork_identity: failed");
  return failures == 0 ? 0 : 1;
}
