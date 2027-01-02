#include "rs_live.h"

#if SCENEWIRE_DEV_PATHS
#include "rs_latency_probe.h"
#endif

#include "rs_platform.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#include "report.h"
#include "rs13_predict.h"
#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_publish.h"
#include "rs_records.h"
#include "rs_ws.h"
#include "rs_payload_rest.h"
#include "rs_live_internal.h"

namespace grc {
namespace rs2 {

namespace {

// ------------------------------------------------------------------ control-message parser

struct Value {
  bool is_bool = false;
  bool is_string = false;
  // render-stream.md "Hello": `token`/`manifest_sha256` may be JSON null -- the only control
  // message fields that ever are (every other type/key stays flat strings and non-negative
  // integers, per the class comment above).
  bool is_null = false;
  std::string text;
  std::size_t utf8_bytes = 0;  // decoded size, before escapes become '?'
  std::uint64_t number = 0;
  // the one nested value of any control message, the
  // /13 hello's `item_meta`: an object whose values are arrays of strings.
  std::optional<PreviewGrant> preview_grant;
  bool is_object = false;
  std::vector<std::pair<std::string, std::vector<std::string>>> object;
};

class Parser {
 public:
  explicit Parser(const std::string &text) : s_(text) {}

  bool parse(std::vector<std::pair<std::string, Value>> *fields, std::string *error) {
    skip_ws();
    if (!expect('{')) {
      return fail(error, "not a JSON object");
    }
    skip_ws();
    if (peek() == '}') {
      ++p_;
    } else {
      for (;;) {
        skip_ws();
        std::string key;
        if (peek() != '"' || !string(&key)) {
          return fail(error, "expected a string key at byte " + std::to_string(p_));
        }
        skip_ws();
        if (!expect(':')) {
          return fail(error, "expected ':' after key \"" + key + "\"");
        }
        skip_ws();
        Value value;
        const char c = peek();
        if (c == '"') {
          value.is_string = true;
          if (!string(&value.text, &value.utf8_bytes)) {
            return fail(error, "bad string value for \"" + key + "\"");
          }
        } else if (c >= '0' && c <= '9') {
          if (!integer(&value.number)) {
            return fail(error, "\"" + key + "\" is not a non-negative integer <= 2^53-1");
          }
        } else if (c == '{' && key == "loading_previews") {
          const auto start = p_;
          std::vector<std::pair<std::string, Value>> sizes;
          // Parse the nested object with the same strict integer and duplicate-key rules.
          std::size_t end = s_.find('}', p_);
          if (end == std::string::npos || !Parser(s_.substr(p_, end-p_+1)).parse(&sizes, error) ||
              sizes.size() != 2 || sizes[0].first != "page" || sizes[1].first != "region")
            return fail(error, "loading_previews requires page, region in order");
          auto number = [](const Value &v) { return !v.is_bool && !v.is_null && !v.is_string && !v.is_object && !v.preview_grant; };
          const auto page = sizes[0].second.number, region = sizes[1].second.number;
          if (!number(sizes[0].second) || !number(sizes[1].second) ||
              (page != 16 && page != 32 && page != 64) || (region != 0 && region != 16 && region != 32))
            return fail(error, "loading_previews invalid sizes");
          // The session echoes this object verbatim and requires canonical meta.
          const auto canonical = "{\"page\":" + std::to_string(page) + ",\"region\":" + std::to_string(region) + "}";
          if (s_.substr(start, end-start+1) != canonical)
            return fail(error, "loading_previews requires canonical sizes");
          p_ = end + 1;
          value.preview_grant = PreviewGrant{static_cast<std::uint32_t>(page), static_cast<std::uint32_t>(region), s_.substr(start,p_-start)};
        } else if (c == '{' && key == "item_meta") {
          value.is_object = true;
          if (!string_lists(&value.object)) {
            return fail(error, "\"item_meta\" is not an object of arrays of strings");
          }
        } else if ((c == 't' && s_.compare(p_,4,"true") == 0) ||
                   (c == 'f' && s_.compare(p_,5,"false") == 0)) {
          value.is_bool = true;
          value.number = c == 't' ? 1 : 0;
          p_ += c == 't' ? 4 : 5;
        } else if (c == 'n') {
          // render-stream.md "Hello": `null` is legal only for `token`/`manifest_sha256`,
          // enforced below once the whole object is parsed and the field is known.
          if (s_.compare(p_, 4, "null") != 0) {
            return fail(error, "\"" + key + "\": invalid literal (flat object: strings, "
                                             "non-negative integers or null only)");
          }
          p_ += 4;
          value.is_null = true;
        } else {
          return fail(error, "\"" + key +
                                 "\": only strings, non-negative integers and null are allowed "
                                 "(flat object)");
        }
        for (const auto &field : *fields) {
          if (field.first == key) {
            return fail(error, "duplicate key \"" + key + "\"");
          }
        }
        fields->emplace_back(std::move(key), std::move(value));
        skip_ws();
        if (peek() == ',') {
          ++p_;
          continue;
        }
        if (peek() == '}') {
          ++p_;
          break;
        }
        return fail(error, "expected ',' or '}' at byte " + std::to_string(p_));
      }
    }
    skip_ws();
    if (p_ != s_.size()) {
      return fail(error, "trailing bytes after the object");
    }
    return true;
  }

 private:
  // TAG1: {"key": ["s", ...], ...} (duplicate keys refused; the caller checks the names).
  bool string_lists(std::vector<std::pair<std::string, std::vector<std::string>>> *out) {
    if (!expect('{')) {
      return false;
    }
    skip_ws();
    if (peek() == '}') {
      ++p_;
      return true;
    }
    for (;;) {
      skip_ws();
      std::string key;
      if (peek() != '"' || !string(&key)) {
        return false;
      }
      for (const auto &have : *out) {
        if (have.first == key) {
          return false;
        }
      }
      skip_ws();
      if (!expect(':')) {
        return false;
      }
      skip_ws();
      if (!expect('[')) {
        return false;
      }
      std::vector<std::string> list;
      skip_ws();
      if (peek() == ']') {
        ++p_;
      } else {
        for (;;) {
          skip_ws();
          std::string item;
          if (peek() != '"' || !string(&item)) {
            return false;
          }
          list.push_back(std::move(item));
          skip_ws();
          if (peek() == ',') {
            ++p_;
            continue;
          }
          if (!expect(']')) {
            return false;
          }
          break;
        }
      }
      out->emplace_back(std::move(key), std::move(list));
      skip_ws();
      if (peek() == ',') {
        ++p_;
        continue;
      }
      return expect('}');
    }
  }
  char peek() const { return p_ < s_.size() ? s_[p_] : '\0'; }
  bool expect(char c) {
    if (peek() != c) {
      return false;
    }
    ++p_;
    return true;
  }
  void skip_ws() {
    while (p_ < s_.size() &&
           (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\n' || s_[p_] == '\r')) {
      ++p_;
    }
  }
  static bool fail(std::string *error, const std::string &text) {
    if (error != nullptr) {
      *error = text;
    }
    return false;
  }
  // `utf8_bytes` receives the decoded UTF-8 size, which `out` loses for non-ASCII escapes.
  bool string(std::string *out, std::size_t *utf8_bytes = nullptr) {
    if (!expect('"')) {
      return false;
    }
    std::size_t replaced = 0;    // decoded bytes beyond the one '?' kept per escape
    std::size_t after_high = 0;  // position after an unpaired high surrogate escape
    while (p_ < s_.size()) {
      const unsigned char c = static_cast<unsigned char>(s_[p_++]);
      if (c == '"') {
        if (utf8_bytes != nullptr) *utf8_bytes = out->size() + replaced;
        return true;
      }
      if (c < 0x20) {
        return false;
      }
      if (c != '\\') {
        out->push_back(static_cast<char>(c));
        continue;
      }
      if (p_ >= s_.size()) {
        return false;
      }
      const char e = s_[p_++];
      switch (e) {
        case '"':
        case '\\':
        case '/':
          out->push_back(e);
          break;
        case 'b':
          out->push_back('\b');
          break;
        case 'f':
          out->push_back('\f');
          break;
        case 'n':
          out->push_back('\n');
          break;
        case 'r':
          out->push_back('\r');
          break;
        case 't':
          out->push_back('\t');
          break;
        case 'u': {
          const std::size_t start = p_ - 2;
          if (p_ + 4 > s_.size()) {
            return false;
          }
          unsigned code = 0;
          for (int i = 0; i < 4; ++i) {
            const char h = s_[p_++];
            code <<= 4;
            if (h >= '0' && h <= '9') {
              code |= static_cast<unsigned>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
              code |= static_cast<unsigned>(h - 'a' + 10);
            } else if (h >= 'A' && h <= 'F') {
              code |= static_cast<unsigned>(h - 'A' + 10);
            } else {
              return false;
            }
          }
          // A surrogate pair is one four-byte character: three bytes, then one.
          if (code >= 0xdc00 && code < 0xe000 && after_high == start) {
            after_high = 0;
          } else {
            replaced += code < 0x80 ? 0 : code < 0x800 ? 1 : 2;
            after_high = code >= 0xd800 && code < 0xdc00 ? p_ : 0;
          }
          // Control messages are ASCII; anything else is kept as '?'.
          out->push_back(code < 0x80 ? static_cast<char>(code) : '?');
          break;
        }
        default:
          return false;
      }
    }
    return false;
  }
  bool integer(std::uint64_t *out) {
    const std::size_t start = p_;
    while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9') {
      ++p_;
    }
    const std::size_t digits = p_ - start;
    if (digits == 0 || digits > 16 || (digits > 1 && s_[start] == '0')) {
      return false;
    }
    // A fraction or exponent makes it a float, which control messages never carry.
    if (peek() == '.' || peek() == 'e' || peek() == 'E') {
      return false;
    }
    std::uint64_t value = 0;
    for (std::size_t i = start; i < p_; ++i) {
      value = value * 10 + static_cast<std::uint64_t>(s_[i] - '0');
    }
    if (value > kMaxInteger) {
      return false;
    }
    *out = value;
    return true;
  }

  const std::string &s_;
  std::size_t p_ = 0;
};

bool is_lower_hex(const std::string &text, std::size_t length) {
  return text.size() == length && std::all_of(text.begin(), text.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

// render-stream.md "Hello": ^[a-z0-9]+(,[a-z0-9]+)*$, at most 96 characters.
bool is_flat_list(const std::string &text) {
  if (text.empty() || text.size() > 96 || text.front() == ',' || text.back() == ',') {
    return false;
  }
  char prev = ',';
  for (char c : text) {
    const bool name = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z');
    if (!name && c != ',') {
      return false;
    }
    if (c == ',' && prev == ',') {
      return false;
    }
    prev = c;
  }
  return true;
}

bool stage_from(const std::string &text, AckStage *out) {
  if (text == "received") {
    *out = AckStage::Received;
  } else if (text == "applied") {
    *out = AckStage::Applied;
  } else if (text == "submitted") {
    *out = AckStage::Submitted;
  } else {
    return false;
  }
  return true;
}

}  // namespace

bool parse_control(const std::string &text, ControlMessage *out, std::string *error,
                   ProtocolVersion, bool, int rigid3d) {
  std::vector<std::pair<std::string, Value>> fields;
  Parser parser(text);
  if (!parser.parse(&fields, error)) {
    return false;
  }
  const auto fail = [error](const std::string &detail) {
    if (error != nullptr) {
      *error = detail;
    }
    return false;
  };
  const auto find = [&fields](const char *key) -> const Value * {
    for (const auto &field : fields) {
      if (field.first == key) {
        return &field.second;
      }
    }
    return nullptr;
  };
  const Value *type = find("type");
  if (type == nullptr || !type->is_string) {
    return fail("missing string \"type\"");
  }
  std::vector<std::string> keys;
  ControlMessage message;
  if (type->text == "hello") {
    message.type = ControlType::Hello;
    keys = {"type",
            "protocol",
            "receiver",
            "receiver_kind",
            "credit_stage",
            "credit_window",
            "inbound_buffer_bytes",
            "token",
            "manifest_sha256",
            "presentation_backing_w",
            "presentation_backing_h",
            "presentation_css_w",
            "presentation_css_h",
            "dpr_milli",
            "texture_encodings",
            "gpu_formats"};
  } else if (type->text == "ack") {
    message.type = ControlType::Ack;
    keys = {"type", "stream_id", "seq", "stage", "t_us"};
  } else if (type->text == "resync") {
    message.type = ControlType::Resync;
    keys = {"type", "stream_id", "seq", "reason"};
  } else if (type->text == "error") {
    message.type = ControlType::Error;
    keys = {"type", "reason", "detail"};
  } else if (type->text == "input_echo") {
    message.type = ControlType::InputEcho;
    keys = {"type", "stream_id", "run"};
  } else {
    return fail("unknown type \"" + type->text + "\"");
  }
  const bool hello = message.type == ControlType::Hello;
  for (const auto &field : fields) {
    if (hello && rigid3d && field.first == "rigid3d") {
      const Value &value = field.second;
      if (value.is_string || value.is_bool || value.is_null || value.is_object ||
          value.number != static_cast<std::uint64_t>(rigid3d) || fields.back().first != "rigid3d") {
        return fail("rigid3d must be integer " + std::to_string(rigid3d) + " and last");
      }
      message.rigid3d = rigid3d;
      continue;
    }
    if (hello && field.first == "loading_previews") {
      if (!field.second.preview_grant) return fail("loading_previews requires sizes");
      const bool before_flipbooks = fields.back().first == "client_flipbooks" &&
                                    fields[fields.size() - 2].first == "loading_previews";
      if (fields.back().first != "loading_previews" && !before_flipbooks) {
        return fail("loading_previews must be last");
      }
      message.loading_previews = field.second.preview_grant;
      continue;
    }
    if (hello && field.first == "client_flipbooks") {
      if (!field.second.is_bool || field.second.number != 1) return fail("client_flipbooks must be true");
      if (fields.back().first != "client_flipbooks") return fail("client_flipbooks must be last");
      message.client_flipbooks = true;
      continue;
    }
    if (hello && field.first == "client_tweens") {
      if (!field.second.is_bool || field.second.number != 1) return fail("client_tweens must be true");
      message.client_tweens = true;
      continue;
    }
    if (hello && field.first == "canvas2d") {
      const Value &value = field.second;
      if (value.is_string || value.is_bool || value.is_null || value.is_object ||
          (value.number != 1 && value.number != 2 && value.number != 3)) {
        return fail("canvas2d must be integer 1, 2 or 3");
      }
      message.canvas2d = static_cast<int>(value.number);
      continue;
    }
    if (hello && field.first == "input_echo") {
      if (!field.second.is_bool || field.second.number != 1) return fail("input_echo must be true");
      message.input_echo = true;
      continue;
    }
    if (field.second.is_bool) return fail("unexpected boolean");
    if (hello && field.first == "live_coding") {
      continue;
    }
    if (hello && field.first == "item_meta") {
      continue;
    }
    if (std::find(keys.begin(), keys.end(), field.first) == keys.end()) {
      return fail("unknown key \"" + field.first + "\" for type " + type->text);
    }
  }
  for (const std::string &key : keys) {
    if (find(key.c_str()) == nullptr) {
      return fail("missing key \"" + key + "\" for type " + type->text);
    }
  }
  const auto str = [&](const char *key, std::string *dst) {
    const Value *value = find(key);
    if (!value->is_string) {
      return fail(std::string("\"") + key + "\" must be a string");
    }
    *dst = value->text;
    return true;
  };
  const auto num = [&](const char *key, std::uint64_t *dst) {
    const Value *value = find(key);
    if (value->is_string || value->is_null) {
      return fail(std::string("\"") + key + "\" must be an integer");
    }
    *dst = value->number;
    return true;
  };
  switch (message.type) {
    case ControlType::Hello: {
      std::string stage;
      if (!str("protocol", &message.protocol) || !str("receiver", &message.receiver) ||
          !str("credit_stage", &stage) ||
          !num("inbound_buffer_bytes", &message.inbound_buffer_bytes)) {
        return false;
      }
      if (stage == "submitted") {
        message.credit_stage = AckStage::Submitted;
      } else if (stage == "applied") {
        message.credit_stage = AckStage::Applied;
      } else {
        return fail("credit_stage \"" + stage + "\" is not submitted or applied");
      }
      if (!str("receiver_kind", &message.receiver_kind)) {
        return false;
      }
      if (message.receiver_kind != "native" && message.receiver_kind != "web-export" &&
          message.receiver_kind != "gsw-canvas") {
        return fail("receiver_kind \"" + message.receiver_kind +
                     "\" is not native, web-export or gsw-canvas");
      }
      if (!num("credit_window", &message.credit_window)) {
        return false;
      }
      if (message.credit_window < 1 || message.credit_window > 8) {
        return fail("credit_window " + std::to_string(message.credit_window) + " is not in 1..8");
      }
      const Value *token_value = find("token");
      if (token_value->is_null) {
        message.has_token = false;
        message.token.clear();
      } else if (token_value->is_string && is_lower_hex(token_value->text, 64)) {
        message.has_token = true;
        message.token = token_value->text;
      } else {
        return fail("\"token\" must be 64 lowercase hex or null");
      }
      const Value *manifest_value = find("manifest_sha256");
      if (manifest_value->is_null) {
        message.has_manifest_sha256 = false;
        message.manifest_sha256.clear();
      } else if (manifest_value->is_string && is_lower_hex(manifest_value->text, 64)) {
        message.has_manifest_sha256 = true;
        message.manifest_sha256 = manifest_value->text;
      } else {
        return fail("\"manifest_sha256\" must be 64 lowercase hex or null");
      }
      if (!num("presentation_backing_w", &message.presentation_backing_w) ||
          !num("presentation_backing_h", &message.presentation_backing_h) ||
          !num("presentation_css_w", &message.presentation_css_w) ||
          !num("presentation_css_h", &message.presentation_css_h) ||
          !num("dpr_milli", &message.dpr_milli)) {
        return false;
      }
      if (!str("texture_encodings", &message.texture_encodings) ||
          !str("gpu_formats", &message.gpu_formats)) {
        return false;
      }
      if (!is_flat_list(message.texture_encodings)) {
        return fail("\"texture_encodings\" is not a comma list of [a-z0-9] names, <= 96 chars");
      }
      if (!is_flat_list(message.gpu_formats)) {
        return fail("\"gpu_formats\" is not a comma list of [a-z0-9] names, <= 96 chars");
      }
      if (find("live_coding") != nullptr) {
        if (!str("live_coding", &message.live_coding)) {
          return false;
        }
        if (!rs::live_coding::valid_offer(message.live_coding)) {
          return fail("\"live_coding\" is not a comma list of [a-z0-9-] names, <= 96 chars");
        }
        message.has_live_coding = true;
      }
      if (find("item_meta") != nullptr) {
        const Value *value = find("item_meta");
        if (!value->is_object) {
          return fail("\"item_meta\" must be an object (null is not \"not asked\": omit it)");
        }
        rs::item_meta::Request request;
        const char *names[3] = {"fields", "groups", "meta_keys"};
        std::vector<std::string> *lists[3] = {&request.fields, &request.groups,
                                              &request.meta_keys};
        if (value->object.size() != 3) {
          return fail("\"item_meta\" must have exactly fields, groups and meta_keys");
        }
        for (int k = 0; k < 3; ++k) {
          bool found = false;
          for (const auto &entry : value->object) {
            if (entry.first == names[k]) {
              *lists[k] = entry.second;
              found = true;
            }
          }
          if (!found) {
            return fail(std::string("\"item_meta\" has no \"") + names[k] + "\"");
          }
        }
        const std::string problem = rs::item_meta::request_problem(request, true);
        if (!problem.empty()) {
          return fail(problem);
        }
        message.has_item_meta = true;
        message.item_meta = std::move(request);
      }
      if (rigid3d && find("receiver")->utf8_bytes > 64) {
        return fail("rigid3d receiver exceeds 64 bytes");
      }
      // This profile has exactly the required keys plus the final offer, and with version 4 may
      // have live_coding. Version 4 also takes any window of an ordinary hello.
      const bool coded = rigid3d == 4 && message.has_live_coding;
      if (rigid3d && (!message.rigid3d || fields.size() != keys.size() + 1 + coded ||
                      !(message.receiver_kind == "native" ||
                        (rigid3d >= 3 && message.receiver_kind == "gsw-canvas")) ||
                      message.credit_stage != AckStage::Submitted ||
                      message.credit_window != 1 ||
                      (rigid3d != 4 &&
                       (message.presentation_backing_w != 640 ||
                        message.presentation_backing_h != 360 ||
                        message.presentation_css_w != 640 || message.presentation_css_h != 360 ||
                        message.dpr_milli != 1000)) ||
                      message.texture_encodings != "decoded" || message.gpu_formats != "none")) {
        return fail("incompatible rigid3d hello");
      }
      // a hello for another version is invalid.
      if (message.protocol != kProtocolV24) {
        return fail("hello.protocol \"" + message.protocol + "\" is not " + kProtocolV24);
      }
      break;
    }
    case ControlType::Ack: {
      std::string stage;
      if (!str("stream_id", &message.stream_id) || !num("seq", &message.seq) ||
          !str("stage", &stage) || !num("t_us", &message.t_us)) {
        return false;
      }
      if (!stage_from(stage, &message.stage)) {
        return fail("stage \"" + stage + "\" is not received, applied or submitted");
      }
      break;
    }
    case ControlType::Resync:
      if (!str("stream_id", &message.stream_id) || !num("seq", &message.seq) ||
          !str("reason", &message.reason)) {
        return false;
      }
      break;
    case ControlType::Error:
      if (!str("reason", &message.reason) || !str("detail", &message.detail)) {
        return false;
      }
      break;
    case ControlType::InputEcho:
      if (!str("stream_id", &message.stream_id) || !num("run", &message.run)) {
        return false;
      }
      if (find("run")->is_object || find("run")->preview_grant) {
        return fail("\"run\" must be an integer");
      }
      if (!is_lower_hex(message.stream_id, 32)) {
        return fail("stream_id is not 32 lowercase hex");
      }
      break;
  }
  if ((message.type == ControlType::Ack || message.type == ControlType::Resync)) {
    if (!is_lower_hex(message.stream_id, 32)) {
      return fail("stream_id is not 32 lowercase hex");
    }
    if (message.seq < 1) {
      return fail("seq must be >= 1");
    }
  }
  *out = std::move(message);
  return true;
}

std::string encode_error(const std::string &reason, const std::string &detail) {
  return Line().str("type", "error").str("reason", reason).str("detail", detail).take();
}

// ----------------------------------------------------------------- transport adapter

bool ServerTransport::send_binary(std::uint32_t conn, std::vector<std::uint8_t> message) {
  return server_->send_binary(conn, std::move(message));
}
bool ServerTransport::send_text(std::uint32_t conn, std::string message) {
  return server_->send_text(conn, std::move(message));
}
void ServerTransport::close(std::uint32_t conn, std::uint16_t code, std::string reason) {
  server_->close(conn, code, std::move(reason));
}
bool ServerTransport::host_closing(std::uint32_t conn) const {
  return server_->host_closing(conn);
}
std::uint64_t ServerTransport::queued_bytes(std::uint32_t conn) const {
  return server_->stats(conn).queued_bytes;
}
std::uint64_t ServerTransport::max_queued_bytes(std::uint32_t conn) const {
  return server_->stats(conn).max_queued_bytes;
}

LiveEvent to_live_event(const live::Event &event) {
  LiveEvent out;
  switch (event.kind) {
    case live::Event::Opened:
      out.kind = LiveEvent::Opened;
      break;
    case live::Event::Text:
      out.kind = LiveEvent::Text;
      break;
    case live::Event::Closed:
      out.kind = LiveEvent::Closed;
      break;
    case live::Event::HttpGet:
      // Resource GETs are not session events: entry.cpp's live_drain() hands them to
      // Hub::on_http_get() and never forwards one here; this case exists only so the switch
      // stays exhaustive under -Wswitch.
      break;
    case live::Event::AuthRejected:
      // G2e: a rejected WebSocket upgrade never reached a connection the hub is tracking (it
      // never got an Opened event either); entry.cpp's live_drain() logs it directly and never
      // forwards one here. This case exists only so the switch stays exhaustive under -Wswitch.
      break;
    case live::Event::OriginRejected:
      // G7n: the same as AuthRejected -- a 403 never reaches a tracked connection; live_drain()
      // logs it and never forwards one here.
      break;
  }
  out.conn = event.conn;
  out.subprotocol = event.subprotocol;
  out.origin = event.origin;
  out.carrier = event.carrier;
  out.text = event.text;
  out.code = event.code;
  out.reason = event.reason;
  out.t_ns = event.t_ns;
  return out;
}

LatencyStats latency_stats(std::vector<std::uint64_t> samples) {
  LatencyStats out;
  if (samples.empty()) {
    return out;
  }
  std::sort(samples.begin(), samples.end());
  const std::size_t n = samples.size();
  out.count = n;
  out.min = samples.front();
  out.max = samples.back();
  out.median = samples[(n - 1) / 2];
  // Nearest rank: the smallest sample with at least 95 % of the samples at or below it.
  std::size_t rank = (95 * n + 99) / 100;
  rank = std::max<std::size_t>(rank, 1);
  out.p95 = samples[rank - 1];
  return out;
}

// ----------------------------------------------------------------- hub

namespace {
Formation g_default_formation = Formation::Inline;
bool g_default_formation_wait = false;
}  // namespace

Formation default_formation() { return g_default_formation; }
bool default_formation_wait() { return g_default_formation_wait; }
void set_default_formation(Formation formation, bool wait) {
  g_default_formation = formation;
  g_default_formation_wait = wait;
}

}  // namespace rs2
}  // namespace grc
