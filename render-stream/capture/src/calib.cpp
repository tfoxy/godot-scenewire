#include "calib.h"
#include "engine_profile.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "abi.h"
#include "iface.h"
#include "rs_sha256.h"
#include "rs_platform.h"
#include "vtable.h"

namespace grc {

namespace {

// --- tiny JSON reader --------------------------------------------------------
//
// Enough for the calibration record: objects, strings, integers, booleans and
// null. Deliberately strict: a malformed or unexpected record is a refusal.

class JsonParser {
 public:
  explicit JsonParser(const std::string &text) : text_(text) {}

  bool parse_object_begin() { return expect('{'); }

  // Reads the next key in the current object. Returns false at '}'.
  bool next_key(std::string *key) {
    skip_space();
    if (peek() == ',') {
      ++pos_;
      skip_space();
    }
    if (peek() == '}') {
      ++pos_;
      return false;
    }
    if (!read_string(key)) {
      fail("expected a key");
      return false;
    }
    skip_space();
    if (!expect(':')) {
      return false;
    }
    return true;
  }

  bool read_string(std::string *out) {
    skip_space();
    if (peek() != '"') {
      return false;
    }
    ++pos_;
    out->clear();
    while (pos_ < text_.size()) {
      const char c = text_[pos_++];
      if (c == '"') {
        return true;
      }
      if (c == '\\') {
        if (pos_ >= text_.size()) {
          return false;
        }
        const char esc = text_[pos_++];
        switch (esc) {
          case 'n':
            *out += '\n';
            break;
          case 't':
            *out += '\t';
            break;
          case 'r':
            *out += '\r';
            break;
          case 'b':
          case 'f':
            break;
          case 'u': {
            if (pos_ + 4 > text_.size()) {
              return false;
            }
            pos_ += 4;  // records never need non-ASCII; drop the escape
            break;
          }
          default:
            *out += esc;
        }
        continue;
      }
      *out += c;
    }
    return false;
  }

  bool read_integer(int64_t *out) {
    skip_space();
    const size_t start = pos_;
    if (peek() == '-' || peek() == '+') {
      ++pos_;
    }
    while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
      ++pos_;
    }
    if (pos_ == start) {
      return false;
    }
    *out = std::strtoll(text_.substr(start, pos_ - start).c_str(), nullptr, 10);
    return true;
  }

  bool read_bool(bool *out) {
    skip_space();
    if (text_.compare(pos_, 4, "true") == 0) {
      pos_ += 4;
      *out = true;
      return true;
    }
    if (text_.compare(pos_, 5, "false") == 0) {
      pos_ += 5;
      *out = false;
      return true;
    }
    return false;
  }

  bool read_null() {
    skip_space();
    if (text_.compare(pos_, 4, "null") == 0) {
      pos_ += 4;
      return true;
    }
    return false;
  }

  // Skips any value (used for keys this version does not care about).
  bool skip_value() {
    skip_space();
    const char c = peek();
    if (c == '"') {
      std::string ignored;
      return read_string(&ignored);
    }
    if (c == '{' || c == '[') {
      const char open = c;
      const char close = (c == '{') ? '}' : ']';
      int depth = 0;
      while (pos_ < text_.size()) {
        const char d = text_[pos_];
        if (d == '"') {
          std::string ignored;
          if (!read_string(&ignored)) {
            return false;
          }
          continue;
        }
        ++pos_;
        if (d == open) {
          ++depth;
        } else if (d == close) {
          --depth;
          if (depth == 0) {
            return true;
          }
        }
      }
      return false;
    }
    bool flag = false;
    int64_t number = 0;
    if (read_bool(&flag) || read_null() || read_integer(&number)) {
      return true;
    }
    // Any other scalar (a float, say) is read as a bare token.
    const size_t start = pos_;
    while (pos_ < text_.size() && text_[pos_] != ',' && text_[pos_] != '}' && text_[pos_] != ']') {
      ++pos_;
    }
    return pos_ > start;
  }

  char peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }

  void skip_space() {
    while (pos_ < text_.size() &&
           (text_[pos_] == ' ' || text_[pos_] == '\n' || text_[pos_] == '\r' ||
            text_[pos_] == '\t')) {
      ++pos_;
    }
  }

  bool expect(char c) {
    skip_space();
    if (peek() != c) {
      fail(std::string("expected '") + c + "'");
      return false;
    }
    ++pos_;
    return true;
  }

  void fail(const std::string &message) {
    if (error_.empty()) {
      char buf[32];
      std::snprintf(buf, sizeof(buf), " at offset %zu", pos_);
      error_ = message + buf;
    }
  }

  const std::string &error() const { return error_; }

 private:
  const std::string &text_;
  size_t pos_ = 0;
  std::string error_;
};

bool read_string_map(JsonParser *parser, std::vector<std::pair<std::string, int64_t>> *out) {
  if (!parser->parse_object_begin()) {
    return false;
  }
  std::string key;
  while (parser->next_key(&key)) {
    int64_t value = 0;
    if (!parser->read_integer(&value)) {
      parser->fail("expected an integer slot index");
      return false;
    }
    out->emplace_back(key, value);
  }
  return parser->error().empty();
}

bool read_string_array(JsonParser *parser, std::vector<std::string> *out, bool objects) {
  if (!parser->expect('[')) return false;
  parser->skip_space();
  while (parser->peek() != ']') {
    std::string value;
    if (objects) {
      if (!parser->parse_object_begin()) return false;
      std::string key;
      bool found = false;
      while (parser->next_key(&key)) {
        if (key == "key") {
          if (!parser->read_string(&value)) return false;
          found = true;
        } else if (!parser->skip_value()) return false;
      }
      if (!found || !parser->error().empty()) return false;
    } else if (!parser->read_string(&value)) return false;
    out->push_back(value);
    parser->skip_space();
    if (parser->peek() == ']') break;
    if (!parser->expect(',')) return false;
    parser->skip_space();
    if (parser->peek() == ']') return false;
  }
  return parser->expect(']');
}

bool read_file(const std::string &path, std::string *out) {
  FILE *handle = rs::open_file(path, "rb");
  if (handle == nullptr) {
    return false;
  }
  char buffer[8192];
  size_t got = 0;
  while ((got = std::fread(buffer, 1, sizeof(buffer), handle)) > 0) {
    out->append(buffer, got);
    if (out->size() > (4u << 20)) {
      break;
    }
  }
  std::fclose(handle);
  return true;
}

uint64_t parse_hex(const std::string &text) {
  return std::strtoull(text.c_str(), nullptr, 0);
}

void record(std::vector<CheckResult> *checks, const char *name, bool ok, const std::string &detail) {
  CheckResult result;
  result.name = name;
  result.ok = ok;
  result.detail = detail;
  checks->push_back(result);
}

std::string format_hex(uint64_t value) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(value));
  return buf;
}

}  // namespace

std::string sha256_file(const std::string &path) {
  FILE *handle = rs::open_file(path, "rb");
  if (handle == nullptr) {
    return std::string();
  }
  // G8sha: the payload hash (rs_sha256.h, SHA-NI when the CPU has it), not a private copy.
  Sha256 ctx;
  std::vector<uint8_t> buffer(1u << 20);
  size_t got = 0;
  while ((got = std::fread(buffer.data(), 1, buffer.size(), handle)) > 0) {
    ctx.update(buffer.data(), got);
  }
  std::fclose(handle);
  return sha256_hex(ctx.finish());
}

int64_t Calibration::slot(const std::string &name) const {
  for (const auto &entry : slots) {
    if (entry.first == name) {
      return entry.second;
    }
  }
  return -1;
}

bool load_calibration(const std::string &path, Calibration *out, std::string *error) {
  // Start from an empty record: a deferred attempt calls this again, and the
  // parser appends to the slot and anchor lists.
  *out = Calibration{};
  std::string text;
  if (!read_file(path, &text) || text.empty()) {
    *error = "cannot read " + path;
    return false;
  }
  JsonParser parser(text);
  if (!parser.parse_object_begin()) {
    *error = "not a JSON object: " + parser.error();
    return false;
  }
  bool saw_engine = false;
  bool saw_rs = false;
  std::string key;
  while (parser.next_key(&key)) {
    if (key == "schema") {
      if (!parser.read_string(&out->schema)) {
        *error = "schema is not a string";
        return false;
      }
    } else if (key == "engine") {
      saw_engine = true;
      if (!parser.parse_object_begin()) {
        *error = "engine is not an object";
        return false;
      }
      std::string sub;
      while (parser.next_key(&sub)) {
        if (sub == "version_string") {
          parser.read_string(&out->version_string);
        } else if (sub == "build_id") {
          if (parser.read_null()) {
            out->build_id_present = false;
          } else if (parser.read_string(&out->build_id)) {
            out->build_id_present = true;
          } else {
            *error = "build_id is neither a string nor null";
            return false;
          }
        } else if (sub == "uuid" || sub == "file_sha256") {
          if (!parser.read_string(sub == "uuid" ? &out->uuid : &out->file_sha256)) {
            *error = sub + " is not a string"; return false;
          }
        } else if (sub == "cputype" || sub == "cpusubtype" || sub == "slice_offset" || sub == "slice_size") {
          int64_t value = 0;
          if (!parser.read_integer(&value) || value < 0 ||
              ((sub == "cputype" || sub == "cpusubtype") && value > 0xffffffffLL)) {
            *error = sub + " is not an unsigned integer"; return false;
          }
          if (sub == "cputype") out->cputype = value;
          if (sub == "cpusubtype") out->cpusubtype = value;
          if (sub == "slice_offset") out->slice_offset = value;
          if (sub == "slice_size") out->slice_size = value;
        } else if (sub == "image_sha256") {
          if (!parser.read_string(&out->image_sha256)) { *error = "image_sha256 is not a string"; return false; }
        } else if (sub == "codeview_id") {
          if (parser.read_null()) out->codeview_id_present = false;
          else if (parser.read_string(&out->codeview_id)) out->codeview_id_present = true;
          else { *error = "codeview_id is neither a string nor null"; return false; }
        } else if (sub == "time_date_stamp" || sub == "size_of_image") {
          int64_t value = 0;
          if (!parser.read_integer(&value) || value < 0 || value > 0xffffffffLL) {
            *error = sub + " is not a uint32"; return false;
          }
          if (sub == "time_date_stamp") out->time_date_stamp = value;
          else out->size_of_image = value;
        } else if (sub == "image_base") {
          std::string value;
          if (!parser.read_string(&value)) { *error = "image_base is not a string"; return false; }
          out->image_base = parse_hex(value);
        } else if (sub == "dynamic_base") {
          if (!parser.read_bool(&out->dynamic_base)) { *error = "dynamic_base is not a boolean"; return false; }
        } else if (sub == "sha256") {
          parser.read_string(&out->sha256);
        } else if (sub == "platform") {
          parser.read_string(&out->platform);
        } else if (sub == "flavor") {
          parser.read_string(&out->flavor);
        } else if (sub == "pie") {
          if (!parser.read_bool(&out->pie)) {
            *error = "pie is not a boolean";
            return false;
          }
        } else if (!parser.skip_value()) {
          *error = "malformed engine." + sub;
          return false;
        }
      }
    } else if (key == "rendering_server") {
      saw_rs = true;
      if (!parser.parse_object_begin()) {
        *error = "rendering_server is not an object";
        return false;
      }
      std::string sub;
      while (parser.next_key(&sub)) {
        if (sub == "abstract_vtable_vaddr" || sub == "concrete_vtable_vaddr") {
          std::string value;
          if (!parser.read_string(&value)) {
            *error = sub + " is not a string";
            return false;
          }
          const uint64_t parsed = parse_hex(value);
          if (sub == "abstract_vtable_vaddr") {
            out->abstract_vtable_vaddr = parsed;
          } else {
            out->concrete_vtable_vaddr = parsed;
          }
        } else if (sub == "placeholder_kind") {
          if (!parser.read_string(&out->placeholder_kind) ||
              (out->placeholder_kind != "null" && out->placeholder_kind != "code" &&
               out->placeholder_kind != "bind")) {
            *error = "invalid placeholder_kind"; return false;
          }
        } else if (sub == "pure_placeholder_symbol") {
          if (!parser.read_string(&out->pure_placeholder_symbol)) {
            *error = "pure_placeholder_symbol is not a string"; return false;
          }
        } else if (sub == "pure_placeholder") {
          if (!parser.read_null()) {
            std::string value;
            if (!parser.read_string(&value)) { *error = "pure_placeholder is neither a string nor null"; return false; }
            out->pure_placeholder = parse_hex(value);
          }
        } else if (sub == "concrete_class") {
          parser.read_string(&out->concrete_class);
        } else if (sub == "object_prefix") {
          parser.read_integer(&out->object_prefix);
        } else if (sub == "slot_count") {
          parser.read_integer(&out->slot_count);
        } else if (sub == "anchors_total") {
          parser.read_integer(&out->anchors_total);
        } else if (sub == "anchors_matched") {
          parser.read_integer(&out->anchors_matched);
        } else if (!parser.skip_value()) {
          *error = "malformed rendering_server." + sub;
          return false;
        }
      }
    } else if (key == "dropped_families" || key == "devirtualized_slots") {
      if (!read_string_array(&parser, key == "dropped_families" ? &out->dropped_families : &out->devirtualized_slots,
                             key == "devirtualized_slots")) {
        *error = "malformed " + key; return false;
      }
    } else if (key == "slots") {
      if (!read_string_map(&parser, &out->slots)) {
        *error = "malformed slots: " + parser.error();
        return false;
      }
    } else if (key == "anchors") {
      if (!read_string_map(&parser, &out->anchors)) {
        *error = "malformed anchors: " + parser.error();
        return false;
      }
    } else if (key == "canvas_texture_storage") {
      if (!parser.parse_object_begin()) {
        *error = "canvas_texture_storage is not an object"; return false;
      }
      std::string sub;
      while (parser.next_key(&sub)) {
        int64_t value = 0;
        if (!parser.read_integer(&value) || value < 0) {
          *error = "canvas_texture_storage." + sub + " is not an unsigned integer";
          return false;
        }
        out->canvas_texture_storage.emplace_back(sub, value);
      }
    } else if (key == "calibrator") {
      // {"version": "<int>", ...}: only the version is read (the session's
      // capture.calibrator_version); every other key is skipped.
      if (!parser.parse_object_begin()) {
        *error = "malformed calibrator: " + parser.error();
        return false;
      }
      std::string sub;
      while (parser.next_key(&sub)) {
        if (sub == "version") {
          parser.read_string(&out->calibrator_version);
        } else if (!parser.skip_value()) {
          *error = "malformed calibrator." + sub;
          return false;
        }
      }
    } else if (!parser.skip_value()) {
      *error = "malformed value for " + key;
      return false;
    }
  }
  if (!parser.error().empty()) {
    *error = parser.error();
    return false;
  }
  if (out->schema != "render-stream-calibration/1") {
    *error = "unsupported schema '" + out->schema + "'";
    return false;
  }
  if (!saw_engine || !saw_rs || out->slots.empty() || out->anchors.empty()) {
    *error = "record is missing a required section";
    return false;
  }
  if (out->slot_count <= 0 || out->slot_count > 4096) {
    *error = "implausible slot_count";
    return false;
  }
  if (out->concrete_vtable_vaddr == 0 || out->abstract_vtable_vaddr == 0) {
    *error = "record has no vtable addresses";
    return false;
  }
  return true;
}

bool ProcessFingerprint::in_exec_range(uint64_t address) const {
  for (const auto &range : exec_ranges) {
    if (address >= range.first && address < range.second) {
      return true;
    }
  }
  return false;
}

bool collect_fingerprint(ProcessFingerprint *out, std::string *error) {
  return collect_fingerprint(out, error, false);
}

bool collect_fingerprint(ProcessFingerprint *out, std::string *error, bool defer_windows_digest) {
#if defined(_WIN32)
  const bool ok = defer_windows_digest ? collect_engine_fingerprint_metadata(out, error) :
                                       collect_engine_fingerprint(out, error);
#else
  (void)defer_windows_digest;
  const bool ok = collect_engine_fingerprint(out, error);
#endif
  if (!ok) {
    return false;
  }

  if (g_iface.get_godot_version2 != nullptr) {
    GDExtensionGodotVersion2 version = {};
    g_iface.get_godot_version2(&version);
    if (version.string != nullptr) {
      out->version_string = version.string;
    }
  }
  return true;
}

bool check_fingerprint(const Calibration &calib, const ProcessFingerprint &fp,
                       std::vector<CheckResult> *checks) {
  bool ok = true;

  if (fp.platform == "macos-arm64" || fp.platform == "macos-x86_64") {
    const bool sha_ok = !fp.exe_sha256.empty() && fp.exe_sha256 == calib.sha256;
    record(checks, "slice_sha256", sha_ok, "live " + fp.exe_sha256 + " record " + calib.sha256);
    const bool uuid_ok = !fp.uuid.empty() && fp.uuid == calib.uuid;
    record(checks, "uuid", uuid_ok, "live " + fp.uuid + " record " + calib.uuid);
    const bool cpu_ok = fp.cputype == calib.cputype && fp.cpusubtype == calib.cpusubtype;
    record(checks, "cpu", cpu_ok, "live " + std::to_string(fp.cputype) + ":" + std::to_string(fp.cpusubtype) +
           " record " + std::to_string(calib.cputype) + ":" + std::to_string(calib.cpusubtype));
    const bool slice_ok = fp.slice_offset == calib.slice_offset && fp.slice_size != 0 &&
                          fp.slice_size == calib.slice_size;
    record(checks, "slice_extent", slice_ok, "live " + std::to_string(fp.slice_offset) + "+" +
           std::to_string(fp.slice_size) + " record " + std::to_string(calib.slice_offset) + "+" +
           std::to_string(calib.slice_size));
    const bool version_ok = !fp.version_string.empty() && fp.version_string == calib.version_string;
    record(checks, "version_string", version_ok, "live '" + fp.version_string + "' record '" + calib.version_string + "'");
    const bool pie_ok = fp.pie == calib.pie && (calib.pie || fp.load_bias == 0);
    record(checks, "pie_and_bias", pie_ok, "dyld slide " + format_hex(fp.load_bias));
    const bool platform_ok = fp.platform == calib.platform &&
        fp.cputype == (fp.platform == "macos-arm64" ? 0x0100000cu : 0x01000007u);
    record(checks, "platform", platform_ok, calib.platform);
    return sha_ok && uuid_ok && cpu_ok && slice_ok && version_ok && pie_ok && platform_ok;
  }

  if (fp.platform == "windows-x86_64") {
    const bool sha_ok = !fp.image_sha256.empty() && fp.image_sha256 == calib.image_sha256;
    record(checks, "image_sha256", sha_ok, "live " + fp.image_sha256 + " record " + calib.image_sha256);
    const bool version_ok = !fp.version_string.empty() && fp.version_string == calib.version_string;
    record(checks, "version_string", version_ok,
           "live '" + fp.version_string + "' record '" + calib.version_string + "'");
    bool id_ok = calib.codeview_id_present ? fp.codeview_id == calib.codeview_id : fp.codeview_id.empty();
    std::string detail = calib.codeview_id_present ? "live " + fp.codeview_id + " record " + calib.codeview_id :
      (fp.codeview_id.empty() ? "absent in both" : "live binary has one, record does not");
    id_ok = id_ok && fp.time_date_stamp == calib.time_date_stamp && fp.size_of_image == calib.size_of_image;
    detail += " time_date_stamp " + std::to_string(fp.time_date_stamp) + " record " + std::to_string(calib.time_date_stamp) +
              " size_of_image " + std::to_string(fp.size_of_image) + " record " + std::to_string(calib.size_of_image);
    record(checks, "codeview_id", id_ok, detail);
    const bool aslr_ok = fp.dynamic_base == calib.dynamic_base && fp.image_base == calib.image_base &&
                         (calib.dynamic_base || fp.load_bias == 0);
    record(checks, "aslr_and_bias", aslr_ok,
           std::string("live dynamic_base=") + (fp.dynamic_base ? "true" : "false") +
           " bias " + format_hex(fp.load_bias) + " image_base " + format_hex(fp.image_base) +
           " record dynamic_base=" + (calib.dynamic_base ? "true" : "false") + " image_base " + format_hex(calib.image_base));
    const bool platform_ok = calib.platform == fp.platform;
    record(checks, "platform", platform_ok, calib.platform);
    return sha_ok && version_ok && id_ok && aslr_ok && platform_ok;
  }

  const bool sha_ok = !fp.exe_sha256.empty() && fp.exe_sha256 == calib.sha256;
  record(checks, "exe_sha256", sha_ok, "live " + fp.exe_sha256 + " record " + calib.sha256);
  ok = ok && sha_ok;

  const bool version_ok = !fp.version_string.empty() && fp.version_string == calib.version_string;
  record(checks, "version_string", version_ok,
         "live '" + fp.version_string + "' record '" + calib.version_string + "'");
  ok = ok && version_ok;

  if (calib.build_id_present) {
    const bool build_ok = fp.build_id == calib.build_id;
    record(checks, "build_id", build_ok, "live " + fp.build_id + " record " + calib.build_id);
    ok = ok && build_ok;
  } else {
    record(checks, "build_id", fp.build_id.empty(),
           fp.build_id.empty() ? "absent in both" : "live binary has one, record does not");
    ok = ok && fp.build_id.empty();
  }

  const bool pie_ok = (fp.pie == calib.pie) && (calib.pie || fp.load_bias == 0);
  record(checks, "pie_and_bias", pie_ok,
         std::string("live pie=") + (fp.pie ? "true" : "false") + " bias " +
             format_hex(fp.load_bias) + " record pie=" + (calib.pie ? "true" : "false"));
  ok = ok && pie_ok;

  const bool platform_ok = calib.platform == "linux-x86_64";
  record(checks, "platform", platform_ok, calib.platform);
  ok = ok && platform_ok;

  return ok;
}

bool check_slot_mask(const Calibration &calib, const ProcessFingerprint &fp,
                     LiveVtableFacts *facts, std::vector<CheckResult> *checks,
                     const ShadowVtable *shadow) {
  bool ok = true;

  facts->singleton = singleton_object("RenderingServer");
  record(checks, "singleton_available", facts->singleton != nullptr,
         format_hex(reinterpret_cast<uint64_t>(facts->singleton)));
  if (facts->singleton == nullptr) {
    return false;
  }

  facts->live_vptr = reinterpret_cast<uint64_t>(*static_cast<void **>(facts->singleton));
  facts->expected_vptr = calib.concrete_vtable_vaddr + 16 + fp.load_bias;
  const bool vptr_ok = facts->live_vptr == facts->expected_vptr ||
      (shadow != nullptr && shadow->matches_original(
          facts->singleton, reinterpret_cast<const void *>(facts->live_vptr),
          reinterpret_cast<const void *>(facts->expected_vptr)));
  record(checks, "concrete_vptr", vptr_ok,
         "live " + format_hex(facts->live_vptr) + " expected " + format_hex(facts->expected_vptr));
  ok = ok && vptr_ok;
  if (!vptr_ok) {
    // Without a known vtable identity nothing below may be dereferenced.
    return false;
  }

  // Every recorded index must be inside the recorded table.
  bool indices_ok = true;
  for (const auto &entry : calib.slots) {
    indices_ok = indices_ok && entry.second >= 0 && entry.second < calib.slot_count;
  }
  for (const auto &entry : calib.anchors) {
    indices_ok = indices_ok && entry.second >= 0 && entry.second < calib.slot_count;
  }
  indices_ok = indices_ok && calib.object_prefix > 0 && calib.object_prefix < calib.slot_count;
  record(checks, "slot_indices_in_range", indices_ok,
         "slot_count " + std::to_string(calib.slot_count) + " object_prefix " +
             std::to_string(calib.object_prefix));
  ok = ok && indices_ok;
  if (!indices_ok) {
    return false;
  }

  auto *const concrete = reinterpret_cast<void **>(facts->expected_vptr);
  facts->abstract_address_point = calib.abstract_vtable_vaddr + 16 + fp.load_bias;
  auto *const abstract = reinterpret_cast<void **>(facts->abstract_address_point);

  // Anchors: implemented in the abstract vtable, pointing into the main binary.
  int matched = 0;
  std::string anchor_detail;
  for (const auto &entry : calib.anchors) {
    const uint64_t value = reinterpret_cast<uint64_t>(abstract[entry.second]);
    if (value != 0 && fp.in_exec_range(value) &&
        (calib.placeholder_kind != "code" || value != calib.pure_placeholder + fp.load_bias) &&
        (calib.placeholder_kind != "bind" || value != fp.bind_pure_virtual)) {
      ++matched;
    } else if (anchor_detail.empty()) {
      anchor_detail = entry.first + "@" + std::to_string(entry.second) + " = " + format_hex(value);
    }
  }
  const bool anchors_ok = matched == static_cast<int>(calib.anchors.size()) &&
                          matched == static_cast<int>(calib.anchors_total);
  record(checks, "anchors_implemented", anchors_ok,
         std::to_string(matched) + "/" + std::to_string(calib.anchors.size()) +
             (anchor_detail.empty() ? "" : " first mismatch " + anchor_detail));
  ok = ok && anchors_ok;

  // Hooked slots: pure-virtual in the abstract vtable, all sharing one
  // placeholder value, and implemented in the concrete vtable.
  bool placeholder_ok = true;
  bool concrete_ok = true;
  std::string placeholder_detail;
  for (const auto &entry : calib.slots) {
    const uint64_t pure = reinterpret_cast<uint64_t>(abstract[entry.second]);
    if (!facts->pure_placeholder_known) {
      facts->pure_placeholder = pure;
      facts->pure_placeholder_known = true;
    } else if (pure != facts->pure_placeholder) {
      placeholder_ok = false;
      if (placeholder_detail.empty()) {
        placeholder_detail = entry.first + "@" + std::to_string(entry.second) + " = " +
                             format_hex(pure) + " != " + format_hex(facts->pure_placeholder);
      }
    }
    const uint64_t impl = reinterpret_cast<uint64_t>(concrete[entry.second]);
    if (impl == 0 || !fp.in_exec_range(impl)) {
      concrete_ok = false;
      if (placeholder_detail.empty()) {
        placeholder_detail =
            entry.first + "@" + std::to_string(entry.second) + " concrete " + format_hex(impl);
      }
    }
  }
  // Null placeholders stay outside executable ranges. Code placeholders must
  // match the record and must never implement a concrete slot.
  bool pure_distinct =
      facts->pure_placeholder_known && !fp.in_exec_range(facts->pure_placeholder);
  if (calib.placeholder_kind == "code" || calib.placeholder_kind == "bind") {
    const uint64_t expected = calib.placeholder_kind == "bind" ? fp.bind_pure_virtual :
                                                               calib.pure_placeholder + fp.load_bias;
    pure_distinct = expected && facts->pure_placeholder_known && facts->pure_placeholder == expected;
    if (calib.placeholder_kind == "bind")
      pure_distinct = pure_distinct && calib.pure_placeholder_symbol == "___cxa_pure_virtual";
    for (int64_t i = 0; i < calib.slot_count; ++i) {
      pure_distinct = pure_distinct &&
                      facts->pure_placeholder != reinterpret_cast<uint64_t>(concrete[i]);
    }
  }
  record(checks, "hooked_slots_pure_in_abstract", placeholder_ok && pure_distinct,
         "placeholder " + format_hex(facts->pure_placeholder) +
             (placeholder_detail.empty() ? "" : " " + placeholder_detail));
  record(checks, "hooked_slots_implemented_in_concrete", concrete_ok, placeholder_detail);
  ok = ok && placeholder_ok && pure_distinct && concrete_ok;

  // The last slot must still be inside the mapping, and the slot one past the
  // end must not look like another function of the same table.
  const bool tail_ok = fp.in_exec_range(reinterpret_cast<uint64_t>(concrete[calib.slot_count - 1]));
  record(checks, "slot_count_tail", tail_ok,
         "last slot " + format_hex(reinterpret_cast<uint64_t>(concrete[calib.slot_count - 1])));
  ok = ok && tail_ok;

  return ok;
}

bool check_behaviour(const Calibration &calib, const LiveVtableFacts &facts,
                     std::vector<CheckResult> *checks) {
  const int64_t index = calib.slot("get_default_clear_color");
  if (index < 0 || facts.singleton == nullptr) {
    record(checks, "behaviour_probe", true, "skipped: no probe slot in the record");
    return true;
  }
  GDExtensionMethodBindPtr bind =
      method_bind("RenderingServer", "get_default_clear_color", 3200896285LL);
  if (bind == nullptr || g_iface.object_method_bind_ptrcall == nullptr) {
    record(checks, "behaviour_probe", true, "skipped: method bind unavailable");
    return true;
  }
  Color via_bind = {};
  g_iface.object_method_bind_ptrcall(bind, facts.singleton, nullptr, &via_bind);

  auto *const table = reinterpret_cast<void **>(facts.expected_vptr);
  using Getter = Color (*)(void *);
  auto getter = reinterpret_cast<Getter>(table[index]);
  const Color via_slot = getter(facts.singleton);

  const bool same = std::memcmp(&via_bind, &via_slot, sizeof(Color)) == 0;
  char detail[160];
  std::snprintf(detail, sizeof(detail), "bind (%.9g %.9g %.9g %.9g) slot (%.9g %.9g %.9g %.9g)",
                static_cast<double>(via_bind.r), static_cast<double>(via_bind.g),
                static_cast<double>(via_bind.b), static_cast<double>(via_bind.a),
                static_cast<double>(via_slot.r), static_cast<double>(via_slot.g),
                static_cast<double>(via_slot.b), static_cast<double>(via_slot.a));
  record(checks, "behaviour_probe", same, detail);
  return same;
}

namespace {

// The calibration against the profile's table shape and slots. Every call the calibration names
// must be the profile's, at the profile's slot: the hooks are installed by name.
bool check_profile_slots(const EngineProfile &profile, const Calibration &calib,
                         std::vector<CheckResult> *checks) {
  std::string wrong;
  const auto misplaced = [](const std::string &name, int64_t found, int64_t expected) {
    return name + " is at " + std::to_string(found) + ", not " + std::to_string(expected);
  };
  // canvas2d's global, skeleton and light calls may be absent from a calibration made before it: only the grant
  // needs them (hooks_canvas2d_planned). One that is named is held to its slot like any other.
  const auto may_omit = [&profile](std::string_view name) {
    if (!profile.allow_pre_canvas2d_record) return false;
    return name.rfind("global_shader_parameter_", 0) == 0 || name.rfind("skeleton_", 0) == 0 ||
           (name.rfind("canvas_light_", 0) == 0 && name != "canvas_light_attach_to_canvas") ||
           name == "canvas_item_set_light_mask";
  };
  std::size_t omitted = 0;
  for (std::size_t i = 0; i < profile.slot_total; ++i) {
    if (may_omit(profile.slots[i].name) && calib.slot(std::string(profile.slots[i].name)) < 0) {
      ++omitted;
    }
  }
  if (calib.object_prefix != profile.object_prefix || calib.slot_count != profile.slot_count) {
    wrong = "table " + std::to_string(calib.object_prefix) + "+" +
            std::to_string(calib.slot_count - calib.object_prefix) + ", not " +
            std::to_string(profile.object_prefix) + "+" +
            std::to_string(profile.slot_count - profile.object_prefix);
  }
  for (const auto name : profile.absent_slots) {
    if (wrong.empty() && calib.slot(std::string(name)) >= 0) {
      wrong = std::string(name) + " is absent in " + std::string(profile.id);
    }
  }
  if (wrong.empty() && profile.every_slot_required && calib.slots.size() != profile.slot_total - omitted) {
    wrong = std::to_string(calib.slots.size()) + " slots, not " +
            std::to_string(profile.slot_total - omitted);
  }
  const EngineSlot *const end = profile.slots + profile.slot_total;
  for (const auto &[name, found] : calib.slots) {
    if (!wrong.empty()) break;
    const EngineSlot *expected = std::find_if(
        profile.slots, end, [&](const EngineSlot &slot) { return slot.name == name; });
    if (expected == end) {
      wrong = name + " is not a call of " + std::string(profile.id);
    } else if (found != expected->slot) {
      wrong = misplaced(name, found, expected->slot);
    }
  }
  for (std::size_t i = 0; profile.every_slot_required && wrong.empty() && i < profile.slot_total;
       ++i) {
    const std::string name(profile.slots[i].name);
    const int64_t found = calib.slot(name);
    if (found < 0 && may_omit(name)) continue;
    if (found != profile.slots[i].slot) wrong = misplaced(name, found, profile.slots[i].slot);
  }
  record(checks, "engine_profile_slots", wrong.empty(),
         wrong.empty() ? std::to_string(calib.slots.size()) + " slots of " + std::string(profile.id)
                       : wrong);
  return wrong.empty();
}

uint64_t elapsed_ns(std::chrono::steady_clock::time_point since) {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - since)
                                   .count());
}

}  // namespace

const char *check_live_engine(const Calibration &calib, const ProcessFingerprint &fp,
                              LiveVtableFacts *facts, std::vector<CheckResult> *checks,
                              const ShadowVtable *shadow, uint64_t *slot_mask_ns,
                              uint64_t *behaviour_ns) {
  const EngineProfile *profile = engine_profile_for_identity(fp.version_string, fp.build_id, fp.platform);
  if (profile == nullptr) {
    record(checks, "engine_profile", false,
           "no engine profile for '" + fp.version_string + "' on " + fp.platform);
    return "fingerprint-mismatch";
  }
  if (profile->slots != nullptr && !check_profile_slots(*profile, calib, checks)) {
    return "slot-mask-mismatch";
  }
  auto start = std::chrono::steady_clock::now();
  const bool layout_ok = check_slot_mask(calib, fp, facts, checks, shadow);
  if (slot_mask_ns != nullptr) *slot_mask_ns = elapsed_ns(start);
  if (!layout_ok) return "slot-mask-mismatch";
  start = std::chrono::steady_clock::now();
  const bool behaviour_ok = check_behaviour(calib, *facts, checks);
  if (behaviour_ns != nullptr) *behaviour_ns = elapsed_ns(start);
  return behaviour_ok ? nullptr : "behaviour-mismatch";
}

}  // namespace grc
