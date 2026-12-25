// Calibration record loading, process fingerprinting and the live checks that
// must all pass before anything is written into the engine's memory.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "calib_fingerprint.h"

namespace grc {

class ShadowVtable;

struct Calibration {
  std::string schema;

  std::string version_string;
  std::string build_id;  // empty when the record says null
  bool build_id_present = false;
  std::string sha256;
  std::string platform;
  std::string flavor;
  bool pie = false;
  std::string image_sha256;
  std::string codeview_id;
  bool codeview_id_present = false;
  int64_t time_date_stamp = 0, size_of_image = 0;
  uint64_t image_base = 0;
  bool dynamic_base = false;
  std::string uuid, file_sha256;
  uint32_t cputype = 0, cpusubtype = 0;
  uint64_t slice_offset = 0, slice_size = 0;

  uint64_t abstract_vtable_vaddr = 0;
  uint64_t concrete_vtable_vaddr = 0;
  std::string concrete_class;
  int64_t object_prefix = 0;
  int64_t slot_count = 0;
  int64_t anchors_total = 0;
  int64_t anchors_matched = 0;
  std::string placeholder_kind = "null";
  uint64_t pure_placeholder = 0;
  std::string pure_placeholder_symbol;
  std::vector<std::string> dropped_families;
  std::vector<std::string> devirtualized_slots;

  // calibrator.version, as written (a decimal string); empty when absent.
  std::string calibrator_version;

  std::vector<std::pair<std::string, int64_t>> slots;
  std::vector<std::pair<std::string, int64_t>> anchors;
  // Optional exact-build renderer-storage layout. Never inferred from RS topology.
  std::vector<std::pair<std::string, int64_t>> canvas_texture_storage;

  // -1 when the record does not name the slot.
  int64_t slot(const std::string &name) const;
};

// Parses a calibration record. On failure `error` explains why and the record
// is left unusable.
bool load_calibration(const std::string &path, Calibration *out, std::string *error);

// Fills `out` from /proc/self and the GDExtension version call. Returns false
// only when the process cannot be identified at all.
bool collect_fingerprint(ProcessFingerprint *out, std::string *error);
bool collect_fingerprint(ProcessFingerprint *out, std::string *error, bool defer_windows_digest);

struct CheckResult {
  std::string name;
  bool ok = false;
  std::string detail;
};

struct LiveVtableFacts {
  void *singleton = nullptr;
  uint64_t live_vptr = 0;
  uint64_t expected_vptr = 0;
  uint64_t abstract_address_point = 0;
  uint64_t pure_placeholder = 0;
  std::string pure_placeholder_symbol;
  bool pure_placeholder_known = false;
};

// 1. Fingerprint: sha256 of /proc/self/exe, GNU build-id and the engine version
//    string must agree with the record.
bool check_fingerprint(const Calibration &calib, const ProcessFingerprint &fp,
                       std::vector<CheckResult> *checks);

// 3. Live layout: the singleton's vptr must be exactly the recorded concrete
//    vtable address point, or an owned shadow built from that exact table for
//    this singleton. The recorded anchors must hold code addresses inside
//    the main binary, and every slot to be hooked must still be pure-virtual in
//    the abstract vtable. Reads only; calls nothing.
bool check_slot_mask(const Calibration &calib, const ProcessFingerprint &fp,
                     LiveVtableFacts *facts, std::vector<CheckResult> *checks,
                     const ShadowVtable *shadow = nullptr);

// 4. Behavioural cross-check: a read-only virtual named by the record, called
//    both through its vtable slot and through its ClassDB method bind, must
//    return the same bytes. Skipped (reported, not failed) when the method bind
//    is unavailable.
bool check_behaviour(const Calibration &calib, const LiveVtableFacts &facts,
                     std::vector<CheckResult> *checks);

// Every check of the running server against the calibration, record or derived, in the order
// that keeps an unknown engine safe: the engine has a profile and, for a build verified call by
// call, the calibration has exactly its slots; then check_slot_mask; then check_behaviour,
// which makes the first call through a slot. Returns null, or the refusal reason of the first
// check that failed, having called nothing past it.
const char *check_live_engine(const Calibration &calib, const ProcessFingerprint &fp,
                              LiveVtableFacts *facts, std::vector<CheckResult> *checks,
                              const ShadowVtable *shadow = nullptr,
                              uint64_t *slot_mask_ns = nullptr, uint64_t *behaviour_ns = nullptr);

}  // namespace grc
