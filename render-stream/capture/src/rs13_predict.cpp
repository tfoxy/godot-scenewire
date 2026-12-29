// Predicted block encoding and decoding (rs13_predict.h).
#include "rs13_predict.h"

#include <limits>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>

#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "common/xxhash.h"
#include "rs2_codec.h"

#if defined(__APPLE__)
#include "rs_parse_double.h"
#endif
#line 24
namespace grc {
namespace rs13 {

namespace {

// --------------------------------------------------------------------------- a small JSON reader
//
// Python's json.loads() semantics for what the predictor reads: the whole meta must be valid JSON
// (else meta-json); only the keys below become values, every other value is validated and
// skipped without allocating.

struct JValue {
  enum class Kind : std::uint8_t { Null, Bool, Num, Str, Arr, Obj };
  Kind kind = Kind::Null;
  bool b = false;
  bool is_int = false;  // a JSON integer literal that fits int64
  std::int64_t i = 0;
  double d = 0.0;
  std::string s;
  std::vector<JValue> a;
  std::vector<std::pair<std::string, JValue>> o;

  // dict.get(): the last value of `key` (json.loads keeps the last duplicate), or null.
  const JValue *get(std::string_view key) const {
    if (kind != Kind::Obj) {
      return nullptr;
    }
    for (auto it = o.rbegin(); it != o.rend(); ++it) {
      if (it->first == key) {
        return &it->second;
      }
    }
    return nullptr;
  }
  bool is_null() const { return kind == Kind::Null; }
  // An integer as Python sees one (bool is an int there).
  bool as_int(std::int64_t *out) const {
    if (kind == Kind::Num && is_int) {
      *out = i;
      return true;
    }
    if (kind == Kind::Bool) {
      *out = b ? 1 : 0;
      return true;
    }
    return false;
  }
  // `value == n` for an int n, as Python compares (1.0 == 1).
  bool equals_int(std::int64_t n) const {
    std::int64_t v = 0;
    if (as_int(&v)) {
      return v == n;
    }
    return kind == Kind::Num && d == static_cast<double>(n);
  }
  bool truthy() const {
    switch (kind) {
    case Kind::Null: return false;
    case Kind::Bool: return b;
    case Kind::Num: return is_int ? i != 0 : d != 0.0;
    case Kind::Str: return !s.empty();
    case Kind::Arr: return !a.empty();
    case Kind::Obj: return !o.empty();
    }
    return false;
  }
};

const JValue kNull;
// `e.get(key)` where a missing key and a null value are the same (Python's `is None`).
const JValue &at(const JValue &obj, std::string_view key) {
  const JValue *v = obj.get(key);
  return v != nullptr ? *v : kNull;
}

class JsonReader {
 public:
  JsonReader(const char *p, std::size_t n) : p_(p), end_(p + n) {}

  bool ws() {
    while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) {
      ++p_;
    }
    return true;
  }
  bool at_end() {
    ws();
    return p_ == end_;
  }
  bool peek(char c) {
    ws();
    return p_ < end_ && *p_ == c;
  }
  bool eat(char c) {
    if (peek(c)) {
      ++p_;
      return true;
    }
    return false;
  }

  bool string(std::string *out) {
    if (!eat('"')) {
      return false;
    }
    while (p_ < end_) {
      const unsigned char c = static_cast<unsigned char>(*p_++);
      if (c == '"') {
        return true;
      }
      if (c < 0x20) {
        return false;
      }
      if (c != '\\') {
        if (out != nullptr) {
          out->push_back(static_cast<char>(c));
        }
        continue;
      }
      if (p_ >= end_) {
        return false;
      }
      const char e = *p_++;
      char lit = 0;
      switch (e) {
      case '"': lit = '"'; break;
      case '\\': lit = '\\'; break;
      case '/': lit = '/'; break;
      case 'b': lit = '\b'; break;
      case 'f': lit = '\f'; break;
      case 'n': lit = '\n'; break;
      case 'r': lit = '\r'; break;
      case 't': lit = '\t'; break;
      case 'u': {
        if (end_ - p_ < 4) {
          return false;
        }
        unsigned cp = 0;
        for (int k = 0; k < 4; ++k) {
          const char h = *p_++;
          cp <<= 4;
          if (h >= '0' && h <= '9') {
            cp |= static_cast<unsigned>(h - '0');
          } else if (h >= 'a' && h <= 'f') {
            cp |= static_cast<unsigned>(h - 'a' + 10);
          } else if (h >= 'A' && h <= 'F') {
            cp |= static_cast<unsigned>(h - 'A' + 10);
          } else {
            return false;
          }
        }
        if (out != nullptr) {  // UTF-8 (surrogates kept as their own code units: keys are ASCII)
          if (cp < 0x80) {
            out->push_back(static_cast<char>(cp));
          } else if (cp < 0x800) {
            out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          } else {
            out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          }
        }
        continue;
      }
      default: return false;
      }
      if (out != nullptr) {
        out->push_back(lit);
      }
    }
    return false;
  }

  bool number(JValue *out) {
    ws();
    const char *start = p_;
    if (p_ < end_ && *p_ == '-') {
      ++p_;
    }
    if (p_ >= end_ || *p_ < '0' || *p_ > '9') {
      return false;
    }
    if (*p_ == '0') {
      ++p_;
    } else {
      while (p_ < end_ && *p_ >= '0' && *p_ <= '9') {
        ++p_;
      }
    }
    bool integer = true;
    if (p_ < end_ && *p_ == '.') {
      integer = false;
      ++p_;
      if (p_ >= end_ || *p_ < '0' || *p_ > '9') {
        return false;
      }
      while (p_ < end_ && *p_ >= '0' && *p_ <= '9') {
        ++p_;
      }
    }
    if (p_ < end_ && (*p_ == 'e' || *p_ == 'E')) {
      integer = false;
      ++p_;
      if (p_ < end_ && (*p_ == '+' || *p_ == '-')) {
        ++p_;
      }
      if (p_ >= end_ || *p_ < '0' || *p_ > '9') {
        return false;
      }
      while (p_ < end_ && *p_ >= '0' && *p_ <= '9') {
        ++p_;
      }
    }
    if (out != nullptr) {
      // W13b: from_chars (no allocation, no locale); the same values as strtod/strtoll.
      out->kind = JValue::Kind::Num;
      out->is_int = false;
      if (integer && p_ - start <= 18) {  // fits int64 without overflow checks
        out->is_int = true;
        std::from_chars(start, p_, out->i);
        out->d = out->i == 0 && *start == '-' ? -0.0 : static_cast<double>(out->i);
      } else {
#if defined(__APPLE__)
        grc::parse_json_double(start, p_, out->d);
#else
#line 247
        std::from_chars(start, p_, out->d);
#endif
#line 248
      }
    }
    return true;
  }

  bool literal(const char *word) {
    const std::size_t n = std::strlen(word);
    if (static_cast<std::size_t>(end_ - p_) < n || std::memcmp(p_, word, n) != 0) {
      return false;
    }
    p_ += n;
    return true;
  }

  // W13b: skips one value without validating it -- for the writer, whose input is the meta
  // encode_transaction just wrote (canonical JSON). Strings by memchr; containers by depth.
  bool skip_trusted() {
    ws();
    if (p_ >= end_) {
      return false;
    }
    const char c = *p_;
    if (c == '"') {
      return skip_string_trusted();
    }
    if (c == '{' || c == '[') {
      int depth = 0;
      while (p_ < end_) {
        const char ch = *p_;
        if (ch == '"') {
          if (!skip_string_trusted()) {
            return false;
          }
          continue;
        }
        if (ch == '{' || ch == '[') {
          ++depth;
        } else if ((ch == '}' || ch == ']') && --depth == 0) {
          ++p_;
          return true;
        }
        ++p_;
      }
      return false;
    }
    while (p_ < end_ && *p_ != ',' && *p_ != '}' && *p_ != ']' && *p_ != ' ' && *p_ != '\n' &&
           *p_ != '\t' && *p_ != '\r') {
      ++p_;
    }
    return true;
  }

  // One value into `out` (nullptr: validate and skip).
  bool value(JValue *out, int depth = 0) {
    if (depth > 512) {
      return false;
    }
    ws();
    if (p_ >= end_) {
      return false;
    }
    const char c = *p_;
    if (c == '{') {
      ++p_;
      if (out != nullptr) {
        out->kind = JValue::Kind::Obj;
      }
      if (eat('}')) {
        return true;
      }
      for (;;) {
        std::string key;
        if (!string(out != nullptr ? &key : nullptr) || !eat(':')) {
          return false;
        }
        if (out != nullptr) {
          out->o.emplace_back(std::move(key), JValue());
          if (!value(&out->o.back().second, depth + 1)) {
            return false;
          }
        } else if (!value(nullptr, depth + 1)) {
          return false;
        }
        if (eat(',')) {
          continue;
        }
        return eat('}');
      }
    }
    if (c == '[') {
      ++p_;
      if (out != nullptr) {
        out->kind = JValue::Kind::Arr;
      }
      if (eat(']')) {
        return true;
      }
      for (;;) {
        if (out != nullptr) {
          out->a.emplace_back();
          if (!value(&out->a.back(), depth + 1)) {
            return false;
          }
        } else if (!value(nullptr, depth + 1)) {
          return false;
        }
        if (eat(',')) {
          continue;
        }
        return eat(']');
      }
    }
    if (c == '"') {
      if (out != nullptr) {
        out->kind = JValue::Kind::Str;
        return string(&out->s);
      }
      return string(nullptr);
    }
    if (c == 't' || c == 'f') {
      const bool v = c == 't';
      if (!literal(v ? "true" : "false")) {
        return false;
      }
      if (out != nullptr) {
        out->kind = JValue::Kind::Bool;
        out->b = v;
      }
      return true;
    }
    if (c == 'n') {
      if (!literal("null")) {
        return false;
      }
      if (out != nullptr) {
        out->kind = JValue::Kind::Null;
      }
      return true;
    }
    return number(out);
  }

 private:
  bool skip_string_trusted() {
    const char *const start = ++p_;  // past the opening quote
    for (;;) {
      const void *q = std::memchr(p_, '"', static_cast<std::size_t>(end_ - p_));
      if (q == nullptr) {
        return false;
      }
      const char *quote = static_cast<const char *>(q);
      std::size_t backslashes = 0;
      for (const char *b = quote; b > start && b[-1] == '\\'; --b) {
        ++backslashes;
      }
      p_ = quote + 1;
      if (backslashes % 2 == 0) {
        return true;
      }
    }
  }

  const char *p_;
  const char *end_;
};

// The meta keys the predictor reads, each a JValue (null when absent).
struct Meta {
  bool is_object = false;
  std::string type;
  bool has_type = false;
  bool full = false;  // "encoding" == "full"
  JValue meshes, removed_meshes, multimeshes, removed_multimeshes, skeletons, removed_skeletons, lights, removed_lights, blocks;
};

enum class MetaParse { Ok, Json, NotObject };

// `trusted` (the writer): the keys the predictor does not read are skipped unvalidated.
MetaParse parse_meta(const std::uint8_t *data, std::size_t size, Meta *meta, bool trusted) {
  JsonReader r(reinterpret_cast<const char *>(data), size);
  if (!r.peek('{')) {
    // Not an object: still meta-json unless it is some other valid JSON value.
    JsonReader v(reinterpret_cast<const char *>(data), size);
    return v.value(nullptr) && v.at_end() ? MetaParse::NotObject : MetaParse::Json;
  }
  r.eat('{');
  meta->is_object = true;
  if (!r.eat('}')) {
    for (;;) {
      std::string key;
      if (!r.string(&key) || !r.eat(':')) {
        return MetaParse::Json;
      }
      JValue *target = nullptr;
      JValue scratch;
      if (key == "meshes") {
        target = &meta->meshes;
      } else if (key == "removed_meshes") {
        target = &meta->removed_meshes;
      } else if (key == "skeletons") {
        target = &meta->skeletons;
      } else if (key == "removed_skeletons") {
        target = &meta->removed_skeletons;
      } else if (key == "lights") {
        target = &meta->lights;
      } else if (key == "removed_lights") {
        target = &meta->removed_lights;
      } else if (key == "multimeshes") {
        target = &meta->multimeshes;
      } else if (key == "removed_multimeshes") {
        target = &meta->removed_multimeshes;
      } else if (key == "blocks") {
        target = &meta->blocks;
      } else if (key == "type" || key == "encoding") {
        target = &scratch;
      }
      if (target != nullptr) {
        *target = JValue();
      }
      if (target == nullptr && trusted ? !r.skip_trusted() : !r.value(target)) {
        return MetaParse::Json;
      }
      if (key == "type") {
        meta->has_type = scratch.kind == JValue::Kind::Str;
        meta->type = scratch.s;
      } else if (key == "encoding") {
        meta->full = scratch.kind == JValue::Kind::Str && scratch.s == "full";
      }
      if (r.eat(',')) {
        continue;
      }
      if (!r.eat('}')) {
        return MetaParse::Json;
      }
      break;
    }
  }
  return r.at_end() ? MetaParse::Ok : MetaParse::Json;
}

// W13p: the JSON meta as the typed PredictMeta (the reader, and encode() of a bare record).
MetaNum num_of(const JValue &v) {
  MetaNum n;
  switch (v.kind) {
  case JValue::Kind::Null: break;
  case JValue::Kind::Bool:
    n.kind = MetaNum::Kind::Int;
    n.i = v.b ? 1 : 0;
    break;
  case JValue::Kind::Num:
    if (v.is_int) {
      n.kind = MetaNum::Kind::Int;
      n.i = v.i;
    } else {
      n.kind = MetaNum::Kind::Float;
      n.d = v.d;
    }
    break;
  default: n.kind = MetaNum::Kind::Other; break;
  }
  return n;
}

MetaList list_of(const JValue &v) {
  return v.kind == JValue::Kind::Arr    ? MetaList::Array
         : v.kind == JValue::Kind::Null ? MetaList::Missing
                                        : MetaList::Other;
}

bool is_ok(const JValue &status) {
  return status.kind == JValue::Kind::Str && status.s == "ok";
}

void to_typed(const Meta &meta, PredictMeta *out) {
  out->clear();
  out->transaction = meta.has_type && meta.type == "transaction";
  out->full = meta.full;
  out->meshes_list = list_of(meta.meshes);
  for (const JValue &e : meta.meshes.a) {
    MetaMesh m;
    m.object = e.kind == JValue::Kind::Obj;
    if (m.object) {
      m.id = num_of(at(e, "id"));
      m.status_ok = is_ok(at(e, "status"));
      m.f = num_of(at(e, "f"));
      m.u8 = num_of(at(e, "u8"));
      const JValue &surfaces = at(e, "surfaces");
      m.surfaces_array = surfaces.kind == JValue::Kind::Arr;
      m.first_surface = out->surfaces.size();
      for (const JValue &s : surfaces.a) {
        MetaSurface ms;
        ms.object = s.kind == JValue::Kind::Obj;
        ms.hash_null = at(s, "hash").is_null();
        if (ms.object) {
          const JValue &prim = at(s, "primitive");
          ms.primitive_string = prim.kind == JValue::Kind::Str;
          ms.primitive = ms.primitive_string ? prim.s : std::string();
          ms.payload_bytes = num_of(at(s, "payload_bytes"));
          ms.format = num_of(at(s, "format"));
          ms.vertex_count = num_of(at(s, "vertex_count"));
          ms.index_count = num_of(at(s, "index_count"));
        } else {
          ms.primitive_string = false;
        }
        out->surfaces.push_back(std::move(ms));
      }
      m.surface_count = out->surfaces.size() - m.first_surface;
    } else {
      m.surfaces_array = false;
      m.first_surface = out->surfaces.size();
    }
    out->meshes.push_back(m);
  }
  if (meta.removed_meshes.kind == JValue::Kind::Arr) {
    for (const JValue &v : meta.removed_meshes.a) {
      out->removed_meshes.push_back(num_of(v));
    }
  }
  for (const auto &e : meta.skeletons.a) {
    out->skeletons.push_back({num_of(at(e, "id")), num_of(at(e, "bones")), num_of(at(e, "f"))});
  }
  for (const auto &v : meta.removed_skeletons.a) out->removed_skeletons.push_back(num_of(v));
  for (const auto &e : meta.lights.a)
    out->lights.push_back({num_of(at(e, "id")), num_of(at(e, "f"))});
  for (const auto &v : meta.removed_lights.a) out->removed_lights.push_back(num_of(v));
  out->multimeshes_list = list_of(meta.multimeshes);
  for (const JValue &e : meta.multimeshes.a) {
    MetaMultimesh m;
    m.object = e.kind == JValue::Kind::Obj;
    if (m.object) {
      m.id = num_of(at(e, "id"));
      m.status_ok = is_ok(at(e, "status"));
      m.colors = at(e, "colors").truthy();
      m.custom = at(e, "custom").truthy();
      m.aabb_f = num_of(at(e, "aabb_f"));
      m.buffer_f = num_of(at(e, "buffer_f"));
      m.instances = num_of(at(e, "instances"));
    }
    out->multimeshes.push_back(m);
  }
  if (meta.removed_multimeshes.kind == JValue::Kind::Arr) {
    for (const JValue &v : meta.removed_multimeshes.a) {
      out->removed_multimeshes.push_back(num_of(v));
    }
  }
  if (meta.blocks.kind == JValue::Kind::Arr) {
    for (const JValue &b : meta.blocks.a) {
      const JValue &name = at(b, "name");
      BlockName n = BlockName::Other;
      if (name.kind == JValue::Kind::Str) {
        n = name.s == "mesh_u8"    ? BlockName::MeshU8
            : name.s == "mesh_f32" ? BlockName::MeshF32
            : name.s == "mm_f32"   ? BlockName::MmF32
            : name.s == "skeleton_f32" ? BlockName::SkeletonF32
            : name.s == "light_f32" ? BlockName::LightF32
                                   : BlockName::Other;
      }
      out->blocks.push_back(n);
      // W13r: the plain length, make_golden.py _plain_len().
      const JValue &type = at(b, "type");
      const MetaNum count = num_of(at(b, "count"));
      std::int64_t width = 0;
      if (type.kind == JValue::Kind::Str) {
        width = type.s == "u8" ? 1 : type.s == "f64" ? 8 : type.s == "f32" || type.s == "i32" ? 4 : 0;
      }
      std::int64_t c = -1;
      bool huge = false;  // an overflowing plain length: past the zr_decode cap, not a schema error
      if (count.as_int(&c) && c > (std::int64_t{1} << 40)) {
        huge = true;
      } else if (!count.as_int(&c) && count.kind == MetaNum::Kind::Float && count.d >= 0 &&
          count.d <= 1e12 && count.d == std::floor(count.d)) {
        c = static_cast<std::int64_t>(count.d);
      }
      out->block_bytes.push_back(width != 0 && huge ? std::numeric_limits<std::int64_t>::max()
                                 : width != 0 && c >= 0 ? c * width
                                                        : -1);
    }
  }
}

// --------------------------------------------------------------------------- record framing

struct Span {
  const std::uint8_t *p = nullptr;
  std::size_t n = 0;
};

std::uint32_t u32_at(const std::uint8_t *p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

void put_u32(std::vector<std::uint8_t> &out, std::uint32_t v) {
  out.push_back(static_cast<std::uint8_t>(v));
  out.push_back(static_cast<std::uint8_t>(v >> 8));
  out.push_back(static_cast<std::uint8_t>(v >> 16));
  out.push_back(static_cast<std::uint8_t>(v >> 24));
}

// make_golden.py parse_record(): (meta, blocks) of one record, length prefix included.
bool parse_record(const std::uint8_t *rec, std::size_t size, Span *meta, std::vector<Span> *blocks) {
  if (size < 12 || u32_at(rec) != size - 4) {
    return false;
  }
  const std::size_t meta_len = u32_at(rec + 4);
  if (meta_len > size - 12) {
    return false;
  }
  *meta = Span{rec + 8, meta_len};
  std::size_t p = 8 + meta_len;
  const std::uint32_t count = u32_at(rec + p);
  p += 4;
  blocks->clear();
  for (std::uint32_t k = 0; k < count; ++k) {
    if (size - p < 4) {
      return false;
    }
    const std::size_t n = u32_at(rec + p);
    p += 4;
    if (n > size - p) {
      return false;
    }
    blocks->push_back(Span{rec + p, n});
    p += n;
  }
  return p == size;
}

void make_record(const std::string &meta, const std::vector<Span> &blocks,
                 std::vector<std::uint8_t> *out) {
  std::size_t body = 4 + meta.size() + 4;
  for (const Span &b : blocks) {
    body += 4 + b.n;
  }
  out->clear();
  out->reserve(4 + body);
  put_u32(*out, static_cast<std::uint32_t>(body));
  put_u32(*out, static_cast<std::uint32_t>(meta.size()));
  out->insert(out->end(), meta.begin(), meta.end());
  put_u32(*out, static_cast<std::uint32_t>(blocks.size()));
  for (const Span &b : blocks) {
    put_u32(*out, static_cast<std::uint32_t>(b.n));
    out->insert(out->end(), b.p, b.p + b.n);
  }
}

constexpr std::string_view kBlocksMark = ",\"blocks\":[";
constexpr std::string_view kCheckKey = ",\"predict_check\":\"";

// make_golden.py without_check(): the plain meta and the check's 16 characters, or false when
// the key is not exactly where /13 puts it.
bool without_check(std::string_view meta, std::string *plain, std::string *check) {
  const std::size_t i = meta.rfind(kBlocksMark);
  if (i == std::string_view::npos || i < kCheckKey.size() + 17) {
    return false;
  }
  const std::size_t j = i - kCheckKey.size() - 17;
  if (meta.substr(j, kCheckKey.size()) != kCheckKey || meta[i - 1] != '"') {
    return false;
  }
  check->assign(meta.substr(j + kCheckKey.size(), 16));
  plain->assign(meta.substr(0, j));
  plain->append(meta.substr(i));
  return true;
}

// --------------------------------------------------------------------------- word arithmetic

std::uint32_t word_at(const std::uint8_t *p) { return u32_at(p); }
void set_word(std::uint8_t *p, std::uint32_t v) {
  p[0] = static_cast<std::uint8_t>(v);
  p[1] = static_cast<std::uint8_t>(v >> 8);
  p[2] = static_cast<std::uint8_t>(v >> 16);
  p[3] = static_cast<std::uint8_t>(v >> 24);
}

std::uint32_t ordered(std::uint32_t u) { return u < 0x80000000u ? u ^ 0x80000000u : ~u; }
std::uint32_t unordered(std::uint32_t o) { return o >= 0x80000000u ? o ^ 0x80000000u : ~o; }
std::uint32_t zz32(std::uint32_t d) {
  return (d << 1) ^ static_cast<std::uint32_t>(static_cast<std::int32_t>(d) >> 31);
}
std::uint32_t unzz32(std::uint32_t u) { return (u >> 1) ^ (0u - (u & 1u)); }

// make_golden.py's residual for one word at `off` of a unit of order Order (0 raw, 1 first, 2
// second): `base`/`prev` are H1's and H2's bytes of the same unit (unused below their order).
#if defined(__GNUC__)
#define GRC_RS13_INLINE inline __attribute__((always_inline))
#else
#define GRC_RS13_INLINE inline
#endif

template <int Order>
GRC_RS13_INLINE std::uint32_t residual(std::uint32_t v, const std::uint8_t *base, const std::uint8_t *prev,
                       std::size_t off) {
  if constexpr (Order == 0) {
    return v;
  } else {
    const std::uint32_t b = ordered(word_at(base + off));
    const std::uint32_t pred = Order == 1 ? b : 2u * b - ordered(word_at(prev + off));
    return zz32(ordered(v) - pred);
  }
}
template <int Order>
GRC_RS13_INLINE std::uint32_t unresidual(std::uint32_t r, const std::uint8_t *base, const std::uint8_t *prev,
                         std::size_t off) {
  if constexpr (Order == 0) {
    return r;
  } else {
    const std::uint32_t b = ordered(word_at(base + off));
    const std::uint32_t pred = Order == 1 ? b : 2u * b - ordered(word_at(prev + off));
    return unordered(unzz32(r) + pred);
  }
}

// make_golden.py unpredict_words(), in place over n bytes (a multiple of 4).
void unpredict_words(std::uint8_t *buf, std::size_t n, const std::uint8_t *base,
                     const std::uint8_t *prev) {
  if (base == nullptr) {
    return;
  }
  if (prev == nullptr) {
    for (std::size_t k = 0; k + 4 <= n; k += 4) {
      set_word(buf + k, unresidual<1>(word_at(buf + k), base, prev, k));
    }
  } else {
    for (std::size_t k = 0; k + 4 <= n; k += 4) {
      set_word(buf + k, unresidual<2>(word_at(buf + k), base, prev, k));
    }
  }
}

// make_golden.py predict_words() over `words` words of `in` (Order 0: the raw words), written
// byte-plane transposed to `out` (plane j at out + j * nw). W13f: 16 and then 4 words a step on
// SSE2, plain words for the rest (the same bytes); the writer's hot loop (mesh positions and UVs,
// mesh_f32, mm_f32).
#if defined(__SSE2__)
template <int Order>
GRC_RS13_INLINE __m128i residual4(const std::uint8_t *in, const std::uint8_t *base,
                                  const std::uint8_t *prev, std::size_t at) {
  const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in + at));
  if constexpr (Order == 0) {
    return v;
  } else {
    const __m128i sign = _mm_set1_epi32(static_cast<int>(0x80000000u));
    // ordered(u): u ^ 0x80000000 when the sign bit is clear, ~u when it is set.
    auto ordered4 = [&sign](__m128i u) {
      return _mm_xor_si128(u, _mm_or_si128(_mm_srai_epi32(u, 31), sign));
    };
    const __m128i b = ordered4(_mm_loadu_si128(reinterpret_cast<const __m128i *>(base + at)));
    __m128i pred = b;
    if constexpr (Order == 2) {
      pred = _mm_sub_epi32(_mm_add_epi32(b, b),
                           ordered4(_mm_loadu_si128(reinterpret_cast<const __m128i *>(prev + at))));
    }
    const __m128i d = _mm_sub_epi32(ordered4(v), pred);
    return _mm_xor_si128(_mm_slli_epi32(d, 1), _mm_srai_epi32(d, 31));  // zz32
  }
}
#endif

template <int Order>
void code_words(const std::uint8_t *in, std::size_t words, const std::uint8_t *base,
                const std::uint8_t *prev, std::uint8_t *out, std::size_t nw) {
  std::size_t k = 0;
#if defined(__SSE2__)
  for (; k + 16 <= words; k += 16) {
    const std::size_t b = 4 * k;
    const __m128i r0 = residual4<Order>(in, base, prev, b);
    const __m128i r1 = residual4<Order>(in, base, prev, b + 16);
    const __m128i r2 = residual4<Order>(in, base, prev, b + 32);
    const __m128i r3 = residual4<Order>(in, base, prev, b + 48);
    // 16 words (rows) x 4 bytes to 4 planes x 16 bytes.
    const __m128i t0 = _mm_unpacklo_epi8(r0, r1);  // words 0,4 then 1,5, byte-interleaved
    const __m128i t1 = _mm_unpackhi_epi8(r0, r1);  // 2,6 then 3,7
    const __m128i t2 = _mm_unpacklo_epi8(r2, r3);  // 8,12 then 9,13
    const __m128i t3 = _mm_unpackhi_epi8(r2, r3);  // 10,14 then 11,15
    const __m128i u0 = _mm_unpacklo_epi8(t0, t1);  // words 0,2,4,6: bytes 0..3
    const __m128i u1 = _mm_unpackhi_epi8(t0, t1);  // words 1,3,5,7
    const __m128i u2 = _mm_unpacklo_epi8(t2, t3);  // words 8,10,12,14
    const __m128i u3 = _mm_unpackhi_epi8(t2, t3);  // words 9,11,13,15
    const __m128i v0 = _mm_unpacklo_epi8(u0, u1);  // byte 0 of words 0..7, byte 1 of 0..7
    const __m128i v1 = _mm_unpackhi_epi8(u0, u1);  // bytes 2 and 3 of words 0..7
    const __m128i v2 = _mm_unpacklo_epi8(u2, u3);  // bytes 0 and 1 of words 8..15
    const __m128i v3 = _mm_unpackhi_epi8(u2, u3);  // bytes 2 and 3 of words 8..15
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + k), _mm_unpacklo_epi64(v0, v2));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + nw + k), _mm_unpackhi_epi64(v0, v2));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + 2 * nw + k), _mm_unpacklo_epi64(v1, v3));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + 3 * nw + k), _mm_unpackhi_epi64(v1, v3));
  }
  for (; k + 4 <= words; k += 4) {
    const __m128i r = residual4<Order>(in, base, prev, 4 * k);
    const __m128i t = _mm_unpacklo_epi8(r, _mm_srli_si128(r, 8));  // words 0,2 then 1,3
    const __m128i p = _mm_unpacklo_epi8(t, _mm_srli_si128(t, 8));  // plane 0, 1, 2, 3
    auto store4 = [](std::uint8_t *at, __m128i v) {
      const std::uint32_t w = static_cast<std::uint32_t>(_mm_cvtsi128_si32(v));
      std::memcpy(at, &w, 4);
    };
    store4(out + k, p);
    store4(out + nw + k, _mm_srli_si128(p, 4));
    store4(out + 2 * nw + k, _mm_srli_si128(p, 8));
    store4(out + 3 * nw + k, _mm_srli_si128(p, 12));
  }
#endif
  for (; k < words; ++k) {
    const std::uint32_t r = residual<Order>(word_at(in + 4 * k), base, prev, 4 * k);
    out[k] = static_cast<std::uint8_t>(r);
    out[nw + k] = static_cast<std::uint8_t>(r >> 8);
    out[2 * nw + k] = static_cast<std::uint8_t>(r >> 16);
    out[3 * nw + k] = static_cast<std::uint8_t>(r >> 24);
  }
}

void code_words_any(int order, const std::uint8_t *in, std::size_t words, const std::uint8_t *base,
                    const std::uint8_t *prev, std::uint8_t *out, std::size_t nw) {
  switch (order) {
  case 0: code_words<0>(in, words, base, prev, out, nw); break;
  case 1: code_words<1>(in, words, base, prev, out, nw); break;
  default: code_words<2>(in, words, base, prev, out, nw); break;
  }
}

// Byte-plane untranspose of n words: byte j of word k comes from j * n + k.
void untranspose4(const std::uint8_t *in, std::size_t size, std::uint8_t *out) {
  const std::size_t n = size / 4;
  const std::uint8_t *i0 = in, *i1 = in + n, *i2 = in + 2 * n, *i3 = in + 3 * n;
  for (std::size_t k = 0; k < n; ++k) {
    out[4 * k] = i0[k];
    out[4 * k + 1] = i1[k];
    out[4 * k + 2] = i2[k];
    out[4 * k + 3] = i3[k];
  }
}

// --------------------------------------------------------------------------- body partition

// make_golden.py body_parts(): byte sizes of [geometry, positions, colours, UVs, skin, indices],
// plus the vertex count and per-vertex colour / UV sizes for the de-interleave.
struct BodyParts {
  std::int64_t n = 0, col = 0, uv = 0;
  std::array<std::size_t, 6> size{};
  std::size_t total = 0;
};

bool body_parts(const MetaSurface &s, SurfaceShape *shape, BodyParts *out) {
  std::int64_t n = 0, fmt = 0, ic = 0;
  if (!s.object || !s.vertex_count.as_int(&n) || !s.format.as_int(&fmt) ||
      !s.index_count.as_int(&ic) || n < 0 || ic < 0 || n > (1 << 28) || ic > (1 << 28)) {
    return false;
  }
  if (!s.primitive_string) {
    return false;
  }
  shape->primitive = s.primitive;
  shape->format = fmt;
  shape->vertex_count = n;
  shape->index_count = ic;
  out->n = n;
  out->col = (fmt & (1 << 3)) != 0 ? 4 : 0;
  out->uv = (fmt & (1 << 4)) != 0 ? 8 : 0;
  std::int64_t skin = 0;
  if ((fmt & (1 << 10)) != 0 && (fmt & (1 << 11)) != 0) {
    skin = n * ((fmt & (static_cast<std::int64_t>(1) << 27)) != 0 ? 32 : 16);
  }
  const std::int64_t idx = ic == 0 ? 0 : ic * (n <= 65536 ? 2 : 4);
  out->size = {40, static_cast<std::size_t>(8 * n), static_cast<std::size_t>(n * out->col),
               static_cast<std::size_t>(n * out->uv), static_cast<std::size_t>(skin),
               static_cast<std::size_t>(idx)};
  out->total = 0;
  for (std::size_t v : out->size) {
    out->total += v;
  }
  return true;
}

// Visits one surface body in stream order (make_golden.py split_body()): `word(i, off)` for each
// word of the word streams (0 geometry, 1 positions, 3 UVs, de-interleaved from the attribute
// section) and `run(i, off, len)` for each byte run of the byte streams (2 colours, 4 skin, 5
// indices), `off` the byte offset in the body.
template <class Word, class Run>
void for_each_part(const BodyParts &bp, Word &&word, Run &&run) {
  for (std::size_t k = 0; k < 10; ++k) {
    word(std::size_t{0}, 4 * k);
  }
  const std::size_t n = static_cast<std::size_t>(bp.n);
  for (std::size_t k = 0; k < 2 * n; ++k) {
    word(std::size_t{1}, 40 + 4 * k);
  }
  const std::size_t col = static_cast<std::size_t>(bp.col);
  const std::size_t uv = static_cast<std::size_t>(bp.uv);
  const std::size_t stride = col + uv;
  const std::size_t attr = 40 + 8 * n;
  if (col != 0) {
    for (std::size_t v = 0; v < n; ++v) {
      run(std::size_t{2}, attr + v * stride, col);
    }
  }
  if (uv != 0) {
    for (std::size_t v = 0; v < n; ++v) {
      word(std::size_t{3}, attr + v * stride + col);
      word(std::size_t{3}, attr + v * stride + col + 4);
    }
  }
  const std::size_t tail = attr + n * stride;
  if (bp.size[4] != 0) {
    run(std::size_t{4}, tail, bp.size[4]);
  }
  if (bp.size[5] != 0) {
    run(std::size_t{5}, tail + bp.size[4], bp.size[5]);
  }
}

constexpr bool is_word_stream(std::size_t i) { return i == 0 || i == 1 || i == 3; }

// --------------------------------------------------------------------------- layouts

struct SurfaceLayout {
  BodyParts parts;
  SurfaceShape shape;
  std::size_t offset = 0;
};
struct EntryLayout {
  std::int64_t id = 0;
  std::size_t first = 0;  // into the surface layouts
  std::size_t count = 0;
};
struct U8Layout {
  std::vector<EntryLayout> entries;
  std::vector<SurfaceLayout> surfaces;
  std::size_t used = 0;  // surface layouts in use (the vector keeps its strings' storage)
  std::array<std::size_t, 6> totals{};
};

// make_golden.py u8_layout(): the carried bodies, or false when mesh_u8's offset rule fails.
bool u8_layout(const PredictMeta &meta, std::size_t u8_len, U8Layout *out) {
  out->entries.clear();
  out->used = 0;
  out->totals = {};
  if (meta.meshes_list == MetaList::Other) {
    return false;
  }
  std::int64_t run = 0;
  for (const MetaMesh &e : meta.meshes) {
    if (!e.object) {
      return false;
    }
    if (e.u8.is_null()) {
      continue;
    }
    if (!e.u8.equals_int(run)) {
      return false;
    }
    EntryLayout entry;
    if (!e.id.as_int(&entry.id) || !e.surfaces_array) {
      return false;
    }
    entry.first = out->used;
    for (std::size_t k = 0; k < e.surface_count; ++k) {
      const MetaSurface &s = meta.surfaces[e.first_surface + k];
      if (out->used == out->surfaces.size()) {
        out->surfaces.emplace_back();
      }
      SurfaceLayout &sl = out->surfaces[out->used];
      if (!body_parts(s, &sl.shape, &sl.parts) ||
          !s.payload_bytes.equals_int(static_cast<std::int64_t>(sl.parts.total))) {
        return false;
      }
      ++out->used;
      sl.offset = static_cast<std::size_t>(run);
      run += static_cast<std::int64_t>(sl.parts.total);
      for (std::size_t i = 0; i < 6; ++i) {
        out->totals[i] += sl.parts.size[i];
      }
    }
    entry.count = out->used - entry.first;
    out->entries.push_back(entry);
  }
  return run == static_cast<std::int64_t>(u8_len);
}

// make_golden.py f32_layout(): (mesh id, float offset) of the AABB units.
bool f32_layout(const PredictMeta &meta, std::size_t n_floats,
                std::vector<std::pair<std::int64_t, std::size_t>> *out) {
  out->clear();
  if (meta.meshes_list == MetaList::Other) {
    return false;
  }
  std::int64_t run = 0;
  for (const MetaMesh &e : meta.meshes) {
    if (!e.object) {
      return false;
    }
    if (e.f.is_null()) {
      continue;
    }
    std::int64_t id = 0;
    if (!e.f.equals_int(run) || !e.id.as_int(&id)) {
      return false;
    }
    out->emplace_back(id, static_cast<std::size_t>(run));
    run += 6;
  }
  return run == static_cast<std::int64_t>(n_floats);
}

// One prediction unit includes the base. Equal byte lengths imply equal bone counts.
struct PoseLayout {
  std::int64_t id;
  std::size_t offset, words;
};

bool pose_layout(const PredictMeta &meta, std::size_t words, std::vector<PoseLayout> *out) {
  out->clear();
  std::size_t run = 0;
  for (const auto &s : meta.skeletons) {
    std::int64_t id, bones;
    if (!s.id.as_int(&id) || !s.bones.as_int(&bones) || !s.offset.equals_int(run) ||
        bones < 0 || static_cast<std::uint64_t>(bones) >= (words - run) / 6)
      return false;
    const auto n = 6 * (1 + static_cast<std::size_t>(bones));
    out->push_back({id, run, n});
    run += n;
  }
  return run == words;
}

const std::uint8_t *pose_ref(const PredictState &state, const PoseLayout &unit) {
  auto it = state.skeletons.find(unit.id);
  if (it == state.skeletons.end() || it->second->size() != unit.words * 4) return nullptr;
  return it->second->data();
}

bool light_layout(const PredictMeta &meta, std::size_t words, std::vector<PoseLayout> *out) {
  out->clear();
  std::size_t run = 0;
  for (const auto &light : meta.lights) {
    std::int64_t id;
    if (!light.id.as_int(&id) || !light.offset.equals_int(run) || words - run < 15)
      return false;
    out->push_back({id, run, 15});
    run += 15;
  }
  return run == words;
}

const std::uint8_t *light_ref(const PredictState &state, const PoseLayout &unit) {
  auto it = state.lights.find(unit.id);
  if (it == state.lights.end() || it->second->size() != unit.words * 4) return nullptr;
  return it->second->data();
}

struct MmLayout {
  std::int64_t id = 0, instances = 0, stride = 0;
  std::size_t offset = 0;
};

std::int64_t mm_stride(const MetaMultimesh &e) {
  return 8 + 4 * (e.colors ? 1 : 0) + 4 * (e.custom ? 1 : 0);
}

// make_golden.py mm_layout(): the buffer units.
bool mm_layout(const PredictMeta &meta, std::size_t n_floats, std::vector<MmLayout> *out) {
  out->clear();
  if (meta.multimeshes_list == MetaList::Other) {
    return false;
  }
  std::int64_t run = 0;
  for (const MetaMultimesh &e : meta.multimeshes) {
    if (!e.object) {
      return false;
    }
    if (!e.aabb_f.is_null()) {
      if (!e.aabb_f.equals_int(run)) {
        return false;
      }
      run += 6;
    }
    if (!e.buffer_f.is_null()) {
      MmLayout l;
      if (!e.buffer_f.equals_int(run) || !e.id.as_int(&l.id) ||
          !e.instances.as_int(&l.instances) || l.instances < 0 || l.instances > (1 << 26)) {
        return false;
      }
      l.stride = mm_stride(e);
      l.offset = static_cast<std::size_t>(run);
      out->push_back(l);
      run += l.instances * l.stride;
    }
  }
  return run == static_cast<std::int64_t>(n_floats);
}

bool is_dynamic(const PredictMeta &meta, const MetaMesh &e) {
  if (!e.status_ok || !e.surfaces_array || e.surface_count == 0) {
    return false;
  }
  for (std::size_t k = 0; k < e.surface_count; ++k) {
    if (!meta.surfaces[e.first_surface + k].hash_null) {
      return false;
    }
  }
  return true;
}

// --------------------------------------------------------------------------- history

struct Named {
  // Index (in the record's block list) of mesh_u8, mesh_f32 and mm_f32, -1 when absent.
  int u8 = -1, f32 = -1, mm = -1, pose = -1, light = -1;
};

Named named_blocks(const PredictMeta &meta, std::size_t block_count) {
  Named out;
  for (std::size_t k = 0; k < meta.blocks.size() && k < block_count; ++k) {
    const int idx = static_cast<int>(k);
    switch (meta.blocks[k]) {
    case BlockName::MeshU8: out.u8 = idx; break;
    case BlockName::MeshF32: out.f32 = idx; break;
    case BlockName::MmF32: out.mm = idx; break;
    case BlockName::SkeletonF32: out.pose = idx; break;
    case BlockName::LightF32: out.light = idx; break;
    case BlockName::Other: break;
    }
  }
  return out;
}

BlockName name_at(const PredictMeta &meta, std::size_t k) {
  return k < meta.blocks.size() ? meta.blocks[k] : BlockName::Other;
}

Span block_or_empty(const std::vector<Span> &blocks, int idx) {
  return idx < 0 ? Span{} : blocks[static_cast<std::size_t>(idx)];
}

bool same_shape(const MeshBodies &b, const U8Layout &l, const EntryLayout &e) {
  if (b.shape.size() != e.count) {
    return false;
  }
  for (std::size_t k = 0; k < e.count; ++k) {
    if (b.shape[k] != l.surfaces[e.first + k].shape) {
      return false;
    }
  }
  return true;
}

// W13f: map lookups for a run of ids that mostly ascend (a transaction lists its units in id
// order, and a history holds nearly the same units): a cursor walks forward a few nodes before
// falling back to the map's own find, so a lookup touches one or two nodes instead of a root-to-
// leaf path. Returns exactly map.find(id).
template <class Map>
struct Finder {
  const Map *m;
  typename Map::const_iterator it;
  explicit Finder(const Map &map) : m(&map), it(map.begin()) {}
  typename Map::const_iterator find(std::int64_t id) {
    for (int k = 0; k < 4 && it != m->end() && it->first < id; ++k) {
      ++it;
    }
    if (it != m->end() && it->first == id) {
      return it++;
    }
    const auto r = m->find(id);
    if (r != m->end()) {
      it = std::next(r);
    }
    return r;
  }
};
struct Finders {
  Finder<std::map<std::int64_t, MeshBodies>> body1, body2;
  Finder<std::map<std::int64_t, std::array<std::uint8_t, 24>>> aabb1, aabb2;
  Finder<std::map<std::int64_t, MultimeshBuffer>> mm1, mm2;
  Finders(const PredictState &h1, const PredictState &h2)
      : body1(h1.body), body2(h2.body), aabb1(h1.aabb), aabb2(h2.aabb), mm1(h1.mm), mm2(h2.mm) {}
};

// make_golden.py _body_refs() / _aabb_refs() / _mm_refs(): (base, prev) or nullptr.
std::pair<const MeshBodies *, const MeshBodies *> body_refs(Finders &f, const U8Layout &l,
                                                            const EntryLayout &e) {
  const auto b = f.body1.find(e.id);
  if (b == f.body1.m->end() || !same_shape(b->second, l, e)) {
    return {nullptr, nullptr};
  }
  const auto p = f.body2.find(e.id);
  if (p == f.body2.m->end() || !same_shape(p->second, l, e)) {
    return {&b->second, nullptr};
  }
  return {&b->second, &p->second};
}

std::pair<const std::uint8_t *, const std::uint8_t *> aabb_refs(Finders &f, std::int64_t mid) {
  const auto b = f.aabb1.find(mid);
  if (b == f.aabb1.m->end()) {
    return {nullptr, nullptr};
  }
  const auto p = f.aabb2.find(mid);
  return {b->second.data(), p == f.aabb2.m->end() ? nullptr : p->second.data()};
}

std::pair<const std::uint8_t *, const std::uint8_t *> mm_refs(Finders &f, const MmLayout &l) {
  const auto b = f.mm1.find(l.id);
  if (b == f.mm1.m->end() || b->second.instances != l.instances || b->second.stride != l.stride) {
    return {nullptr, nullptr};
  }
  const auto p = f.mm2.find(l.id);
  if (p == f.mm2.m->end() || p->second.instances != l.instances || p->second.stride != l.stride) {
    return {b->second.bytes->data(), nullptr};
  }
  return {b->second.bytes->data(), p->second.bytes->data()};
}

int order_of(const void *base, const void *prev) {
  return base == nullptr ? 0 : prev == nullptr ? 1 : 2;
}

// One surface of mesh_u8, either way, straight between the body (`body`: read when predicting,
// written when un-predicting) and the six streams (`streams`, the coded block: stream i starts at
// base[i]; a word stream of nw[i] words is byte-plane transposed). `cur` is each stream's running
// position (words for a word stream, bytes for a byte stream).
template <int Order, bool Inverse>
void code_surface(const BodyParts &bp, const std::uint8_t *in_body, std::uint8_t *out_body,
                  const std::uint8_t *in_streams, std::uint8_t *out_streams,
                  const std::uint8_t *base, const std::uint8_t *prev,
                  const std::array<std::size_t, 6> &start, const std::array<std::size_t, 6> &nw,
                  std::array<std::size_t, 6> &cur) {
  for_each_part(
      bp,
      [&](std::size_t i, std::size_t off) {
        const std::size_t w = cur[i]++;
        const std::size_t n = nw[i];
        if constexpr (Inverse) {
          const std::uint8_t *q = in_streams + start[i] + w;
          const std::uint32_t r = static_cast<std::uint32_t>(q[0]) |
                                  (static_cast<std::uint32_t>(q[n]) << 8) |
                                  (static_cast<std::uint32_t>(q[2 * n]) << 16) |
                                  (static_cast<std::uint32_t>(q[3 * n]) << 24);
          set_word(out_body + off, unresidual<Order>(r, base, prev, off));
        } else {
          const std::uint32_t r = residual<Order>(word_at(in_body + off), base, prev, off);
          std::uint8_t *q = out_streams + start[i] + w;
          q[0] = static_cast<std::uint8_t>(r);
          q[n] = static_cast<std::uint8_t>(r >> 8);
          q[2 * n] = static_cast<std::uint8_t>(r >> 16);
          q[3 * n] = static_cast<std::uint8_t>(r >> 24);
        }
      },
      [&](std::size_t i, std::size_t off, std::size_t len) {
        const std::size_t at_ = start[i] + cur[i];
        cur[i] += len;
        const std::uint8_t *src = Inverse ? in_streams + at_ : in_body + off;
        std::uint8_t *dst = Inverse ? out_body + off : out_streams + at_;
        if constexpr (Order == 0) {
          std::memcpy(dst, src, len);
        } else {
          const std::uint8_t *b = base + off;
          for (std::size_t t = 0; t < len; ++t) {
            dst[t] = static_cast<std::uint8_t>(src[t] ^ b[t]);
          }
        }
      });
}

// dst = a ^ b over n bytes (a byte stream's residual against H1), 16 bytes a step on SSE2.
void xor_bytes(const std::uint8_t *a, const std::uint8_t *b, std::uint8_t *dst, std::size_t n) {
  std::size_t t = 0;
#if defined(__SSE2__)
  for (; t + 16 <= n; t += 16) {
    const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a + t));
    const __m128i y = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + t));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + t), _mm_xor_si128(x, y));
  }
#endif
  for (; t < n; ++t) {
    dst[t] = static_cast<std::uint8_t>(a[t] ^ b[t]);
  }
}

// W13f: the writer's surface coding, stream by stream (each stream's cursor advances in the
// order for_each_part visits it, so the bytes are code_surface<Order, false>'s): the geometry and
// position words, the UV words (contiguous when there are no colours), and the byte runs.
template <int Order>
void code_surface_fwd(const BodyParts &bp, const std::uint8_t *in_body, std::uint8_t *out_streams,
                      const std::uint8_t *base, const std::uint8_t *prev,
                      const std::array<std::size_t, 6> &start,
                      const std::array<std::size_t, 6> &nw, std::array<std::size_t, 6> &cur) {
  const std::size_t n = static_cast<std::size_t>(bp.n);
  auto words = [&](std::size_t i, std::size_t off, std::size_t count) {
    code_words<Order>(in_body + off, count, Order >= 1 ? base + off : nullptr,
                      Order == 2 ? prev + off : nullptr, out_streams + start[i] + cur[i], nw[i]);
    cur[i] += count;
  };
  auto run = [&](std::size_t i, std::size_t off, std::size_t len) {
    std::uint8_t *dst = out_streams + start[i] + cur[i];
    cur[i] += len;
    const std::uint8_t *src = in_body + off;
    if constexpr (Order == 0) {
      std::memcpy(dst, src, len);
    } else {
      xor_bytes(src, base + off, dst, len);
    }
  };
  words(0, 0, 10);
  words(1, 40, 2 * n);
  const std::size_t col = static_cast<std::size_t>(bp.col);
  const std::size_t uv = static_cast<std::size_t>(bp.uv);
  const std::size_t stride = col + uv;
  const std::size_t attr = 40 + 8 * n;
  if (col != 0) {
    if (uv == 0) {
      run(2, attr, n * col);
    } else {
      for (std::size_t v = 0; v < n; ++v) {
        run(2, attr + v * stride, col);
      }
    }
  }
  if (uv != 0) {
    if (col == 0) {
      words(3, attr, 2 * n);
    } else {
      for (std::size_t v = 0; v < n; ++v) {
        words(3, attr + v * stride + col, 2);
      }
    }
  }
  const std::size_t tail = attr + n * stride;
  if (bp.size[4] != 0) {
    run(4, tail, bp.size[4]);
  }
  if (bp.size[5] != 0) {
    run(5, tail + bp.size[4], bp.size[5]);
  }
}

template <bool Inverse>
void code_surface_any(int order, const BodyParts &bp, const std::uint8_t *in_body,
                      std::uint8_t *out_body, const std::uint8_t *in_streams,
                      std::uint8_t *out_streams, const std::uint8_t *base,
                      const std::uint8_t *prev, const std::array<std::size_t, 6> &start,
                      const std::array<std::size_t, 6> &nw, std::array<std::size_t, 6> &cur) {
  switch (order) {
  case 0:
    code_surface<0, Inverse>(bp, in_body, out_body, in_streams, out_streams, base, prev, start,
                             nw, cur);
    break;
  case 1:
    code_surface<1, Inverse>(bp, in_body, out_body, in_streams, out_streams, base, prev, start,
                             nw, cur);
    break;
  default:
    code_surface<2, Inverse>(bp, in_body, out_body, in_streams, out_streams, base, prev, start,
                             nw, cur);
    break;
  }
}

// make_golden.py code_blocks() for mesh_u8: `in` (u8_len bytes) to `out` (the same length), the
// /12 bodies to the coded streams or back.
template <bool Inverse>
void code_u8(const U8Layout &layout, const std::uint8_t *in, std::uint8_t *out, Finders &finders,
             std::vector<Unit> *trace) {
  std::array<std::size_t, 6> start{}, nw{}, cur{};
  std::size_t acc = 0;
  for (std::size_t i = 0; i < 6; ++i) {
    start[i] = acc;
    nw[i] = layout.totals[i] / 4;
    acc += layout.totals[i];
  }
  for (const EntryLayout &e : layout.entries) {
    const auto refs = body_refs(finders, layout, e);
    const int order = order_of(refs.first, refs.second);
    for (std::size_t k = 0; k < e.count; ++k) {
      const SurfaceLayout &s = layout.surfaces[e.first + k];
      const std::uint8_t *base = refs.first != nullptr ? refs.first->surfaces[k]->data() : nullptr;
      const std::uint8_t *prev =
          refs.second != nullptr ? refs.second->surfaces[k]->data() : nullptr;
      if constexpr (Inverse) {
        code_surface_any<true>(order, s.parts, nullptr, out + s.offset, in, nullptr, base, prev,
                               start, nw, cur);
      } else if (order == 0) {
        code_surface_fwd<0>(s.parts, in + s.offset, out, base, prev, start, nw, cur);
      } else if (order == 1) {
        code_surface_fwd<1>(s.parts, in + s.offset, out, base, prev, start, nw, cur);
      } else {
        code_surface_fwd<2>(s.parts, in + s.offset, out, base, prev, start, nw, cur);
      }
    }
    if (trace != nullptr && e.count != 0) {
      trace->push_back(Unit{UnitBlock::MeshU8, e.id, order});
    }
  }
}

// make_golden.py check_hex() over the /12 blocks: mesh_f32 || mesh_u8 || mm_f32.
std::uint64_t check_of(XXH64_state_t *state, const Span &mf, const Span &u8, const Span &mm,
                       const Span &pose, const Span &light) {
  XXH64_reset(state, 0);
  for (const Span *s : {&mf, &u8, &mm, &pose, &light}) {
    if (s->n != 0) {
      XXH64_update(state, s->p, s->n);
    }
  }
  return static_cast<std::uint64_t>(XXH64_digest(state));
}

// W13p: byte vectors of a dropped state no one else holds, reused for the next state's units.
using BytesPool = std::vector<std::shared_ptr<std::vector<std::uint8_t>>>;
constexpr std::size_t kPoolMax = 8192;

SharedBytes take_bytes(BytesPool *pool, const std::uint8_t *p, std::size_t n) {
  if (!pool->empty()) {
    std::shared_ptr<std::vector<std::uint8_t>> v = std::move(pool->back());
    pool->pop_back();
    v->assign(p, p + n);
    return v;
  }
  return std::make_shared<const std::vector<std::uint8_t>>(p, p + n);
}

void give_bytes(BytesPool *pool, SharedBytes *bytes) {
  if (*bytes != nullptr && bytes->use_count() == 1 && pool->size() < kPoolMax) {
    std::atomic_thread_fence(std::memory_order_acquire);  // W13f: see sole_holder()
    pool->push_back(std::const_pointer_cast<std::vector<std::uint8_t>>(std::move(*bytes)));
  }
}

// make_golden.py advance(): R(T) from `r` (R(T-1), or empty for a full) and T's /12 blocks.
// `layout` is mesh_u8's (nullptr when its offset rule failed or the block is absent).
// W13f: Finder's writer: operator[] and erase for ids that mostly ascend, from a cursor.
template <class Map>
struct Cursor {
  Map *m;
  typename Map::iterator it;
  explicit Cursor(Map &map) : m(&map), it(map.begin()) {}
  typename Map::mapped_type &at(std::int64_t id) {  // (*m)[id]
    for (int k = 0; k < 4 && it != m->end() && it->first < id; ++k) {
      ++it;
    }
    if (it != m->end() && it->first == id) {
      return (it++)->second;
    }
    const auto r = m->try_emplace(id).first;
    it = std::next(r);
    return r->second;
  }
  void erase(std::int64_t id) {  // m->erase(id)
    const auto f = it != m->end() && it->first == id ? it : m->find(id);
    if (f == m->end()) {
      return;
    }
    if (f == it) {
      ++it;
    }
    m->erase(f);
  }
};

void advance(PredictState *r, const PredictMeta &meta, const U8Layout *layout, const Span &u8,
             const Span &mf, const Span &mm, const Span &pose,
             const std::vector<PoseLayout> *poses, const Span &light,
             const std::vector<PoseLayout> *lights, BytesPool *pool) {
  if (lights) {
    for (const auto &l : *lights)
      r->lights[l.id] = take_bytes(pool, light.p + 4 * l.offset, 4 * l.words);
  }
  for (const auto &v : meta.removed_lights) {
    std::int64_t id;
    if (v.as_int(&id)) r->lights.erase(id);
  }
  if (poses) {
    for (const auto &s : *poses)
      r->skeletons[s.id] = take_bytes(pool, pose.p + 4 * s.offset, 4 * s.words);
  }
  for (const auto &v : meta.removed_skeletons) {
    std::int64_t id;
    if (v.as_int(&id)) r->skeletons.erase(id);
  }
  // The layout's entries are the meshes entries with a non-null `u8`, in order; json.loads keeps
  // the last of duplicate ids (bodies[e.id] = ...), so look for a later one only when ids repeat.
  bool ascending = true;
  if (layout != nullptr) {
    for (std::size_t k = 1; k < layout->entries.size(); ++k) {
      ascending = ascending && layout->entries[k - 1].id < layout->entries[k].id;
    }
  }
  Cursor<std::map<std::int64_t, MeshBodies>> bodies(r->body);
  Cursor<std::map<std::int64_t, std::array<std::uint8_t, 24>>> aabbs(r->aabb);
  Cursor<std::map<std::int64_t, MultimeshBuffer>> mms(r->mm);
  std::size_t cursor = 0;
  for (const MetaMesh &e : meta.meshes) {
    const EntryLayout *carried = nullptr;
    if (layout != nullptr && e.object && !e.u8.is_null()) {
      carried = &layout->entries[cursor++];
      if (!ascending) {
        for (std::size_t k = layout->entries.size(); k-- > 0;) {
          if (layout->entries[k].id == carried->id) {
            carried = &layout->entries[k];
            break;
          }
        }
      }
    }
    std::int64_t mid = 0;
    if (!e.object || !e.id.as_int(&mid)) {
      continue;
    }
    if (is_dynamic(meta, e)) {
      if (!e.u8.is_null()) {
        if (carried != nullptr) {
          MeshBodies &mb = bodies.at(mid);  // reuses the node's vectors (R(T-1)'s copy)
          mb.shape.resize(carried->count);
          mb.surfaces.resize(carried->count);
          for (std::size_t k = 0; k < carried->count; ++k) {
            const SurfaceLayout &s = layout->surfaces[carried->first + k];
            mb.shape[k] = s.shape;
            mb.surfaces[k] = take_bytes(pool, u8.p + s.offset, s.parts.total);
          }
        } else {
          bodies.erase(mid);
        }
      }
    } else {
      bodies.erase(mid);
    }
    std::int64_t f = 0;
    if (e.f.as_int(&f) && f >= 0 && static_cast<std::size_t>(4 * f + 24) <= mf.n) {
      std::array<std::uint8_t, 24> a{};
      std::memcpy(a.data(), mf.p + 4 * f, 24);
      aabbs.at(mid) = a;
    } else {
      aabbs.erase(mid);
    }
  }
  for (const MetaNum &v : meta.removed_meshes) {
    std::int64_t mid = 0;
    if (v.as_int(&mid)) {
      bodies.erase(mid);
      aabbs.erase(mid);
    }
  }
  for (const MetaMultimesh &e : meta.multimeshes) {
    std::int64_t mmid = 0;
    if (!e.object || !e.id.as_int(&mmid)) {
      continue;
    }
    if (!e.status_ok) {
      mms.erase(mmid);
      continue;
    }
    if (e.buffer_f.is_null()) {
      continue;
    }
    std::int64_t o = 0, instances = 0;
    const std::int64_t stride = mm_stride(e);
    if (e.buffer_f.as_int(&o) && e.instances.as_int(&instances) && o >= 0 && instances >= 0 &&
        static_cast<std::size_t>(4 * o + 4 * instances * stride) <= mm.n) {
      MultimeshBuffer b;
      b.instances = instances;
      b.stride = stride;
      b.bytes = take_bytes(pool, mm.p + 4 * o,
                           static_cast<std::size_t>(4 * instances * stride));
      mms.at(mmid) = std::move(b);
    } else {
      mms.erase(mmid);
    }
  }
  for (const MetaNum &v : meta.removed_multimeshes) {
    std::int64_t mmid = 0;
    if (v.as_int(&mmid)) {
      mms.erase(mmid);
    }
  }
}

Span span_of(const std::vector<std::uint8_t> &v) { return Span{v.data(), v.size()}; }

bool verify_meta_flag = false;

}  // namespace

std::uint64_t xxh64(const std::uint8_t *data, std::size_t size) {
  return static_cast<std::uint64_t>(XXH64(data, size, 0));
}

std::string check_hex(std::uint64_t hash) {
  static const char kHex[] = "0123456789abcdef";
  std::string out(16, '0');
  for (int k = 15; k >= 0; --k) {
    out[static_cast<std::size_t>(k)] = kHex[hash & 0xF];
    hash >>= 4;
  }
  return out;
}

const char *to_wire(UnitBlock block) {
  switch (block) {
  case UnitBlock::MeshU8: return "mesh_u8";
  case UnitBlock::MeshF32: return "mesh_f32";
  case UnitBlock::MmF32: return "mm_f32";
  case UnitBlock::SkeletonF32: return "skeleton_f32";
  case UnitBlock::LightF32: return "light_f32";
  }
  return "mesh_u8";
}

const char *to_wire(Status status) {
  switch (status) {
  case Status::Ok: return "ok";
  case Status::NotTransaction: return "not-transaction";
  case Status::Framing: return "record-length";
  case Status::MetaJson: return "meta-json";
  case Status::MetaSchema: return "meta-schema";
  case Status::PredictCheck: return "predict-check";
  case Status::ZrLength: return "zr-length";
  case Status::ZrNoncanonical: return "zr-noncanonical";
  }
  return "ok";
}

// --------------------------------------------------------------------------- zero runs (W13r)

namespace {

std::uint8_t *put_uvarint(std::uint8_t *w, std::uint64_t v) {
  while (v >= 0x80) {
    *w++ = static_cast<std::uint8_t>(v | 0x80);
    v >>= 7;
  }
  *w++ = static_cast<std::uint8_t>(v);
  return w;
}

std::uint8_t *put_token(std::uint8_t *w, std::uint64_t zeros, const std::uint8_t *lit,
                        std::size_t n) {
  w = put_uvarint(w, zeros);
  w = put_uvarint(w, n);
  if (n != 0) {
    std::memcpy(w, lit, n);
  }
  return w + n;
}

#if defined(__SSE2__)
GRC_RS13_INLINE std::uint32_t zero_mask16(const std::uint8_t *p) {
  return static_cast<std::uint32_t>(_mm_movemask_epi8(
      _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(p)), _mm_setzero_si128())));
}
#endif

// The first maximal run of kZrMinRun or more zero bytes of c[p, n) as [*a, *b), given that p is
// 0 or c[p] is not a zero inside a run that started before p (the end of the previous run). SSE2:
// 32 bytes' zero mask a step, 29 run starts tested a step; the run's end 16 bytes a step.
bool next_run(const std::uint8_t *c, std::size_t n, std::size_t p, std::size_t *a,
              std::size_t *b) {
  std::size_t s = n;
#if defined(__SSE2__)
  while (p + 32 <= n) {
    const std::uint32_t m = zero_mask16(c + p) | (zero_mask16(c + p + 16) << 16);
    const std::uint32_t q = m & (m >> 1) & (m >> 2) & (m >> 3) & 0x1FFFFFFFu;
    if (q != 0) {
      s = p + static_cast<std::size_t>(__builtin_ctz(q));
      break;
    }
    p += 29;
  }
#endif
  if (s == n) {
    for (; p + kZrMinRun <= n; ++p) {
      if ((c[p] | c[p + 1] | c[p + 2] | c[p + 3]) == 0) {
        s = p;
        break;
      }
    }
    if (s == n) {
      return false;
    }
  }
  std::size_t e = s + kZrMinRun;
#if defined(__SSE2__)
  for (; e + 16 <= n; e += 16) {
    const std::uint32_t m = zero_mask16(c + e);
    if (m != 0xFFFFu) {
      e += static_cast<std::size_t>(__builtin_ctz(~m));
      *a = s;
      *b = e;
      return true;
    }
  }
#endif
  while (e < n && c[e] == 0) {
    ++e;
  }
  *a = s;
  *b = e;
  return true;
}

// make_golden.py zr_encode() with a sabotage, plainly (tests and the sabotage legs only).
std::size_t zr_encode_sabotaged(const std::uint8_t *c, std::size_t n, std::uint8_t *out,
                                ZrSabotage sabotage) {
  std::vector<std::pair<std::size_t, std::size_t>> runs;
  bool short_done = false;
  for (std::size_t k = 0; k < n;) {
    if (c[k] != 0) {
      ++k;
      continue;
    }
    std::size_t j = k;
    while (j < n && c[j] == 0) {
      ++j;
    }
    const bool short_run = sabotage == ZrSabotage::ShortRun && !short_done && j - k == 3;
    if (j - k >= kZrMinRun || short_run) {
      short_done = short_done || short_run;
      runs.emplace_back(k, j);
    }
    k = j;
  }
  std::uint8_t *w = out;
  std::uint64_t extra = sabotage == ZrSabotage::Overrun ? 1 : 0;
  if ((!runs.empty() && runs[0].first > 0) || (runs.empty() && n > 0)) {
    const std::size_t end = runs.empty() ? n : runs[0].first;
    w = put_token(w, 0, c, end);
  }
  for (std::size_t i = 0; i < runs.size(); ++i) {
    const std::size_t end = i + 1 < runs.size() ? runs[i + 1].first : n;
    w = put_token(w, runs[i].second - runs[i].first + extra, c + runs[i].second,
                  end - runs[i].second);
    extra = 0;
  }
  return static_cast<std::size_t>(w - out);
}

// A uvarint at in[*p, size): false when it runs past `size` or has more than 10 bytes (zr-length).
// `minimal`: one byte, or a last byte that is not 0. A value past 2^64 saturates (it passes any
// plain length, as make_golden.py's unbounded integer does).
bool read_uvarint(const std::uint8_t *in, std::size_t size, std::size_t *p, std::uint64_t *v,
                  bool *minimal) {
  std::uint64_t value = 0;
  bool over = false;
  const std::size_t start = *p;
  for (unsigned shift = 0;; shift += 7) {
    if (*p >= size || *p - start >= 10) {
      return false;
    }
    const std::uint8_t b = in[(*p)++];
    const std::uint64_t bits = b & 0x7Fu;
    if (shift < 64) {
      if (shift > 0 && (bits >> (64 - shift)) != 0) {
        over = true;
      }
      value |= bits << shift;
    } else if (bits != 0) {
      over = true;
    }
    if ((b & 0x80u) == 0) {
      *v = over ? ~std::uint64_t{0} : value;
      *minimal = *p - start == 1 || b != 0;
      return true;
    }
  }
}

}  // namespace

std::size_t zr_bound(std::size_t n) { return n + 32 + (n >> 19); }

std::size_t zr_encode(const std::uint8_t *in, std::size_t n, std::uint8_t *out,
                      ZrSabotage sabotage) {
  if (sabotage != ZrSabotage::None) {
    return zr_encode_sabotaged(in, n, out, sabotage);
  }
  std::uint8_t *w = out;
  std::size_t lit = 0, zeros = 0, a = 0, b = 0;
  while (next_run(in, n, lit, &a, &b)) {
    if (a > lit || zeros != 0) {
      w = put_token(w, zeros, in + lit, a - lit);
    }
    zeros = b - a;
    lit = b;
  }
  if (n > lit || zeros != 0) {
    w = put_token(w, zeros, in + lit, n - lit);
  }
  return static_cast<std::size_t>(w - out);
}

Status zr_decode(const std::uint8_t *in, std::size_t size, std::uint8_t *out,
                 std::uint64_t length_u64) {
  if (length_u64 > kZrMaxPlain) {
    return Status::ZrLength;
  }
  const std::size_t length = static_cast<std::size_t>(length_u64);  // <= 2^28
  std::size_t p = 0, at = 0;
  bool bad = false;
  for (std::size_t i = 0; at < length; ++i) {
    std::uint64_t z = 0, n = 0;
    bool min_z = true, min_n = true;
    if (!read_uvarint(in, size, &p, &z, &min_z) || z > length - at ||
        !read_uvarint(in, size, &p, &n, &min_n) || n > length - at - z || n > size - p) {
      return Status::ZrLength;
    }
    const std::uint8_t *lit = in + p;
    p += n;
    const bool last = at + z + n == length;
    if (!bad) {
      bool four = false;
      for (std::size_t k = 0, run = 0; k < n && !four; ++k) {
        run = lit[k] == 0 ? run + 1 : 0;
        four = run >= kZrMinRun;
      }
      bad = !min_z || !min_n || (z > 0 && z < kZrMinRun) || (z == 0 && i > 0) ||
            (n == 0 && (z == 0 || !last)) || four || (z > 0 && n > 0 && lit[0] == 0) ||
            (!last && n > 0 && lit[n - 1] == 0);
    }
    std::memset(out + at, 0, z);
    at += z;
    if (n != 0) {
      std::memcpy(out + at, lit, n);
    }
    at += n;
  }
  if (p != size) {
    return Status::ZrLength;
  }
  return bad ? Status::ZrNoncanonical : Status::Ok;
}



// --------------------------------------------------------------------------- PredictMeta

void PredictMeta::clear() {
  transaction = false;
  full = false;
  meshes_list = MetaList::Missing;
  multimeshes_list = MetaList::Missing;
  meshes.clear();
  surfaces.clear();
  removed_meshes.clear();
  multimeshes.clear();
  removed_multimeshes.clear();
  skeletons.clear();
  removed_skeletons.clear();
  lights.clear();
  removed_lights.clear();
  blocks.clear();
  block_bytes.clear();
}

bool PredictMeta::operator==(const PredictMeta &o) const {
  return transaction == o.transaction && full == o.full && meshes_list == o.meshes_list &&
         multimeshes_list == o.multimeshes_list && meshes == o.meshes && surfaces == o.surfaces &&
         removed_meshes == o.removed_meshes && multimeshes == o.multimeshes &&
         removed_multimeshes == o.removed_multimeshes && skeletons == o.skeletons &&
         removed_skeletons == o.removed_skeletons && lights == o.lights &&
         removed_lights == o.removed_lights && blocks == o.blocks;
}

void predict_meta(const rs2::Transaction &t, PredictMeta *out) {
  out->clear();
  out->transaction = true;
  out->full = t.encoding == rs2::Encoding::Full;
  // encode_transaction() at /11 and later: `meshes` and `removed_meshes` always; mesh_f32 and
  // mesh_u8 running offsets over the entries (append_mesh_entry()).
  out->meshes_list = MetaList::Array;
  std::int64_t f_run = 0;
  std::int64_t u8_run = 0;
  for (const rs2::MeshEntry &mesh : t.meshes) {
    MetaMesh m;
    m.status_ok = mesh.status == rs2::MeshStatus::Ok;
    m.id = MetaNum::of(static_cast<std::int64_t>(mesh.id));
    const bool dynamic = mesh.dynamic && m.status_ok;
    const bool held =
        std::binary_search(t.mesh_bodies_held.begin(), t.mesh_bodies_held.end(), mesh.id);
    if (mesh.has_aabb) {
      m.f = MetaNum::of(f_run);
      f_run += static_cast<std::int64_t>(mesh.custom_aabb.size());
    }
    if (dynamic && !held) {
      m.u8 = MetaNum::of(u8_run);
      for (const rs2::MeshSurface &s : mesh.surfaces) {
        if (s.body != nullptr) {
          u8_run += static_cast<std::int64_t>(s.body->size());
        }
      }
    }
    m.first_surface = out->surfaces.size();
    m.surface_count = mesh.surfaces.size();
    for (const rs2::MeshSurface &s : mesh.surfaces) {
      MetaSurface ms;
      ms.hash_null = dynamic;
      ms.primitive = rs2::to_wire(s.primitive);
      ms.payload_bytes = MetaNum::of(static_cast<std::int64_t>(
          dynamic && s.body != nullptr ? s.body->size() : s.payload_bytes));
      ms.format = MetaNum::of(s.format);
      ms.vertex_count = MetaNum::of(s.vertex_count);
      ms.index_count = MetaNum::of(s.index_count);
      out->surfaces.push_back(std::move(ms));
    }
    out->meshes.push_back(m);
  }
  for (std::uint32_t id : t.removed_meshes) {
    out->removed_meshes.push_back(MetaNum::of(id));
  }
  // `multimeshes` and `removed_multimeshes` only when non-empty; mm_f32 runs over the entries:
  // the custom AABB unless freed, then the buffer when it travels.
  if (!t.multimeshes.empty()) {
    out->multimeshes_list = MetaList::Array;
    std::int64_t run = 0;
    for (const rs2::MultimeshEntry &mm : t.multimeshes) {
      MetaMultimesh m;
      m.status_ok = mm.status == rs2::MultimeshStatus::Ok;
      m.id = MetaNum::of(static_cast<std::int64_t>(mm.id));
      m.colors = mm.colors;
      m.custom = mm.custom;
      m.instances = MetaNum::of(static_cast<std::int64_t>(mm.instances));
      if (mm.status != rs2::MultimeshStatus::Freed) {
        m.aabb_f = MetaNum::of(run);
        run += static_cast<std::int64_t>(mm.custom_aabb.size());
      }
      const bool held = m.status_ok && std::binary_search(t.multimesh_buffers_held.begin(),
                                                          t.multimesh_buffers_held.end(), mm.id);
      if (m.status_ok && !held) {
        m.buffer_f = MetaNum::of(run);
        if (mm.buffer != nullptr) {
          run += static_cast<std::int64_t>(mm.buffer->size());
        }
      }
      out->multimeshes.push_back(m);
    }
  }
  for (std::uint32_t id : t.removed_multimeshes) {
    out->removed_multimeshes.push_back(MetaNum::of(id));
  }
  // The /11 and /12 descriptors: item_f32, canvas_f32, cmd_f32, cmd_i32, mesh_f32, param_f64,
  // backbuffer_f32, mesh_u8, mm_f32 (then pt_f32 when present, a name the predictor ignores).
  out->blocks.assign(9, BlockName::Other);
  out->blocks[4] = BlockName::MeshF32;
  out->blocks[7] = BlockName::MeshU8;
  out->blocks[8] = BlockName::MmF32;
  if (!t.skeletons.empty()) {
    std::int64_t offset = 0;
    for (const auto &s : t.skeletons) {
      const auto n = static_cast<std::int64_t>(s.floats.size());
      out->skeletons.push_back({MetaNum::of(s.id), MetaNum::of(n / 6 - 1), MetaNum::of(offset)});
      offset += n;
    }
  }
  if (!t.skeletons.empty() || !t.lights.empty()) {
    if (!t.particle_emits.empty() ||
        std::any_of(t.particles.begin(), t.particles.end(), [](const auto &p) {
          return p.status != rs2::ParticlesStatus::Freed && p.floats && !p.floats->empty();
        }))
      out->blocks.push_back(BlockName::Other);
    if (!t.viewports.empty()) out->blocks.push_back(BlockName::Other);
    if (!t.skeletons.empty()) out->blocks.push_back(BlockName::SkeletonF32);
    if (!t.lights.empty()) out->blocks.push_back(BlockName::LightF32);
  }
  for (auto id : t.removed_skeletons) out->removed_skeletons.push_back(MetaNum::of(id));
  std::int64_t light_offset = 0;
  for (const auto &light : t.lights) {
    out->lights.push_back({MetaNum::of(light.id), MetaNum::of(light_offset)});
    light_offset += 15;
  }
  for (auto id : t.removed_lights) out->removed_lights.push_back(MetaNum::of(id));
}

void set_verify_meta(bool on) { verify_meta_flag = on; }

// --------------------------------------------------------------------------- the predictor

struct Predictor::Scratch {
  Scratch() : xxh(XXH64_createState()) {}
  ~Scratch() { XXH64_freeState(xxh); }
  Scratch(const Scratch &) = delete;
  Scratch &operator=(const Scratch &) = delete;

  XXH64_state_t *xxh;
  std::vector<Span> blocks;
  PredictMeta meta;    // the reader's (and a bare record's) typed meta
  PredictMeta verify;  // set_verify_meta(): the JSON's
  U8Layout u8;
  bool u8_ok = false;
  std::vector<std::pair<std::int64_t, std::size_t>> f32;
  std::vector<MmLayout> mm;
  std::vector<PoseLayout> poses, lights;
  std::vector<std::uint8_t> dec_pose, dec_light;
  std::vector<std::uint8_t> dec_u8, dec_f32, dec_mm;  // the reader's reconstructed blocks
  // W13r, grown only (no zero fill per transaction): the writer's W13a coded blocks and their
  // tokens, the reader's expanded blocks; each indexed mesh_u8, mesh_f32, mm_f32.
  std::array<std::vector<std::uint8_t>, 5> coded, tokens, expanded;
  std::array<std::size_t, 5> token_len{};
  std::vector<std::uint8_t> sabotaged;
  std::vector<Span> rebuilt;
  BytesPool pool;
  // W13f: the state that last left this predictor's history while someone else still held it
  // (a live hub's memo, a lockstep connection), kept to be refilled once it is this predictor's
  // alone. Not copied with the predictor.
  std::shared_ptr<const PredictState> spare;
  ReuseStats stats;
};

namespace {
thread_local std::uint64_t released_here = 0;
}  // namespace

PredictState::~PredictState() { ++released_here; }

std::uint64_t states_released_here() { return released_here; }

ReuseStats Predictor::reuse_stats() const {
  return scratch_ != nullptr ? scratch_->stats : ReuseStats{};
}

std::shared_ptr<const PredictState> Predictor::empty_state() {
  static const std::shared_ptr<const PredictState> kEmpty = std::make_shared<PredictState>();
  return kEmpty;
}

Predictor::Predictor() = default;
Predictor::~Predictor() = default;
Predictor::Predictor(const Predictor &other)
    : predict_stale(other.predict_stale), no_reset(other.no_reset), h1_(other.h1_),
      h2_(other.h2_) {}
Predictor &Predictor::operator=(const Predictor &other) {
  predict_stale = other.predict_stale;
  no_reset = other.no_reset;
  h1_ = other.h1_;
  h2_ = other.h2_;
  return *this;
}
Predictor::Predictor(Predictor &&other) noexcept = default;
Predictor &Predictor::operator=(Predictor &&other) noexcept = default;

Predictor::Scratch &Predictor::scratch() {
  if (scratch_ == nullptr) {
    scratch_ = std::make_unique<Scratch>();
  }
  return *scratch_;
}

void Predictor::reset() {
  h1_ = empty_state();
  h2_ = empty_state();
}

// W13p: R(T)'s storage, R(T-1)'s contents (nothing for a full). The state that drops out of the
// history (H2) is reused when this predictor is its only holder: its map nodes take R(T-1)'s
// copy, and its bytes no one else shares go to the pool for the units T carries. W13f: when H2 is
// still held elsewhere (a live hub's memo keys its coding on H1 and H2 until the callback ends, and
// lockstep connections share their history), the state that left the history before it (the
// spare, R(T-3)) is reused instead, which by then the memo and the other connections have let go.
namespace {
bool sole_holder(const std::shared_ptr<const PredictState> &s) {
  if (s == nullptr || s.use_count() != 1) {
    return false;
  }
  // The other holders may have dropped their references on another thread (HC5's encode thread
  // and the main thread): see their writes before reusing the state in place.
  std::atomic_thread_fence(std::memory_order_acquire);
  return true;
}
}  // namespace

std::shared_ptr<PredictState> Predictor::next_state(bool full) {
  Scratch &sc = scratch();
  const PredictState *empty = empty_state().get();
  std::shared_ptr<const PredictState> *reuse = nullptr;
  if (h2_.get() != empty && sole_holder(h2_)) {
    reuse = &h2_;
  } else if (sc.spare.get() != empty && sole_holder(sc.spare)) {
    reuse = &sc.spare;
  }
  if (reuse != nullptr) {
    std::shared_ptr<PredictState> next = std::const_pointer_cast<PredictState>(std::move(*reuse));
    *reuse = reuse == &h2_ ? empty_state() : nullptr;
    BytesPool &pool = sc.pool;
    for (auto &[id, mb] : next->body) {
      for (SharedBytes &b : mb.surfaces) {
        give_bytes(&pool, &b);
      }
    }
    for (auto &[id, buf] : next->mm) {
      give_bytes(&pool, &buf.bytes);
    }
    if (full) {
      next->body.clear();
      next->aabb.clear();
      next->mm.clear();
      next->skeletons.clear();
      next->lights.clear();
    } else {
      *next = *h1_;
    }
    ++sc.stats.reused;
    return next;
  }
  ++sc.stats.made;
  return std::make_shared<PredictState>(full ? PredictState() : *h1_);
}

// W13f: H1 and H2 after transaction T (R(T) the new H1); the H2 that leaves becomes the spare when
// next_state() could not reuse it now.
void Predictor::advance_history(std::shared_ptr<PredictState> next, bool full) {
  std::shared_ptr<const PredictState> left = std::move(h2_);
  h2_ = full ? empty_state() : h1_;
  h1_ = std::move(next);
  if (left != nullptr && left.get() != empty_state().get()) {
    scratch().spare = std::move(left);
  }
}

namespace {

// Parses a record's meta JSON into the typed meta, with the record's own status.
Status typed_meta(const Span &meta_span, bool trusted, PredictMeta *out) {
  Meta meta;
  const MetaParse parsed = parse_meta(meta_span.p, meta_span.n, &meta, trusted);
  if (parsed == MetaParse::Json) {
    return Status::MetaJson;
  }
  if (parsed == MetaParse::NotObject) {
    return Status::MetaSchema;
  }
  to_typed(meta, out);
  return out->transaction ? Status::Ok : Status::NotTransaction;
}

}  // namespace

Status record_meta(const std::uint8_t *record, std::size_t size, PredictMeta *out) {
  Span meta_span;
  std::vector<Span> blocks;
  if (!parse_record(record, size, &meta_span, &blocks)) {
    return Status::Framing;
  }
  return typed_meta(meta_span, false, out);
}

Status Predictor::encode(const std::uint8_t *record12, std::size_t size,
                         std::vector<std::uint8_t> *out, std::vector<Unit> *trace) {
  Scratch &sc = scratch();
  Span meta_span;
  if (!parse_record(record12, size, &meta_span, &sc.blocks)) {
    return Status::Framing;
  }
  const Status st = typed_meta(meta_span, true, &sc.meta);
  if (st != Status::Ok) {
    return st;
  }
  return encode_typed(sc.meta, record12, size, out, trace);
}

Status Predictor::encode(const PredictMeta &meta, const std::uint8_t *record12, std::size_t size,
                         std::vector<std::uint8_t> *out, std::vector<Unit> *trace) {
  Scratch &sc = scratch();
  Span meta_span;
  if (!parse_record(record12, size, &meta_span, &sc.blocks)) {
    return Status::Framing;
  }
  if (verify_meta_flag) {
    const Status st = typed_meta(meta_span, false, &sc.verify);
    if (st != Status::Ok || !(sc.verify == meta)) {
      std::fprintf(stderr, "rs13: predict_meta() disagrees with the record's meta JSON\n");
      std::abort();
    }
  }
  if (!meta.transaction) {
    return Status::NotTransaction;
  }
  return encode_typed(meta, record12, size, out, trace);
}

Status Predictor::encode(const rs2::Transaction &transaction,
                         const std::vector<std::uint8_t> &record12, std::vector<std::uint8_t> *out,
                         std::vector<Unit> *trace) {
  Scratch &sc = scratch();
  predict_meta(transaction, &sc.meta);
  PredictMeta meta = std::move(sc.meta);  // encode() reuses sc.meta for nothing else
  const Status st = encode(meta, record12.data(), record12.size(), out, trace);
  sc.meta = std::move(meta);
  return st;
}

// The writer: sc.blocks holds the record's blocks (parse_record()).
Status Predictor::encode_typed(const PredictMeta &meta, const std::uint8_t *record,
                               std::size_t /*size*/, std::vector<std::uint8_t> *out,
                               std::vector<Unit> *trace) {
  Scratch &sc = *scratch_;
  const std::string_view meta_text(reinterpret_cast<const char *>(record + 8), u32_at(record + 4));
  const std::size_t mark = meta_text.rfind(kBlocksMark);
  if (mark == std::string_view::npos) {
    return Status::MetaSchema;
  }
  // History::refs(): a full predicts nothing; predict-stale predicts every patch from H2, first
  // order.
  const bool full = meta.full;
  const PredictState &empty = *empty_state();
  const PredictState *h1 = h1_.get();
  const PredictState *h2 = h2_.get();
  if (full) {
    h1 = &empty;
    h2 = &empty;
  } else if (predict_stale) {
    h1 = h2_.get();
    h2 = &empty;
  }
  const std::vector<Span> &blocks = sc.blocks;
  const Named named = named_blocks(meta, blocks.size());
  const Span u8 = block_or_empty(blocks, named.u8);
  const Span mf = block_or_empty(blocks, named.f32);
  const Span mm = block_or_empty(blocks, named.mm);
  const Span pose = block_or_empty(blocks, named.pose);
  const Span light = block_or_empty(blocks, named.light);
  sc.u8_ok = named.u8 >= 0 && u8_layout(meta, u8.n, &sc.u8);
  const bool has_u8 = sc.u8_ok;
  const bool has_f32 = named.f32 >= 0 && mf.n % 4 == 0 && f32_layout(meta, mf.n / 4, &sc.f32);
  const bool has_pose = named.pose >= 0 && pose.n % 4 == 0 &&
                        pose_layout(meta, pose.n / 4, &sc.poses);
  const bool has_light = named.light >= 0 && light.n % 4 == 0 &&
                         light_layout(meta, light.n / 4, &sc.lights);
  const bool has_mm = named.mm >= 0 && mm.n % 4 == 0 && mm_layout(meta, mm.n / 4, &sc.mm);
  const std::uint64_t hash = check_of(sc.xxh, mf, u8, mm, pose, light);

  // W13a's coding of the three blocks, into scratch (W13r: the record carries their tokens).
  auto room = [](std::vector<std::uint8_t> &v, std::size_t n) {
    if (v.size() < n) {
      v.resize(n);
    }
    return v.data();
  };
  std::uint8_t *coded_u8 = has_u8 ? room(sc.coded[0], u8.n) : nullptr;
  std::uint8_t *coded_f32 = has_f32 ? room(sc.coded[1], mf.n) : nullptr;
  std::uint8_t *coded_mm = has_mm ? room(sc.coded[2], mm.n) : nullptr;
  std::vector<Unit> units;
  std::vector<Unit> *tr = trace != nullptr ? &units : nullptr;
  Finders finders(*h1, *h2);
  if (has_u8) {
    code_u8<false>(sc.u8, u8.p, coded_u8, finders, tr);
  }
  // W13f: each unit coded once (a raw one transposed), the words between units transposed (the
  // layouts' offsets ascend without overlap: f32_layout's and mm_layout's running offsets).
  if (has_f32) {
    const std::size_t nw = mf.n / 4;
    std::size_t done = 0;
    for (const auto &[mid, off] : sc.f32) {
      const auto refs = aabb_refs(finders, mid);
      code_words_any(0, mf.p + 4 * done, off - done, nullptr, nullptr, coded_f32 + done, nw);
      code_words_any(order_of(refs.first, refs.second), mf.p + 4 * off, 6, refs.first,
                     refs.second, coded_f32 + off, nw);
      done = off + 6;
      if (tr != nullptr) {
        tr->push_back(Unit{UnitBlock::MeshF32, mid, order_of(refs.first, refs.second)});
      }
    }
    code_words_any(0, mf.p + 4 * done, nw - done, nullptr, nullptr, coded_f32 + done, nw);
  }
  if (has_mm) {
    const std::size_t nw = mm.n / 4;
    std::size_t done = 0;
    for (const MmLayout &l : sc.mm) {
      const auto refs = mm_refs(finders, l);
      const std::size_t words = static_cast<std::size_t>(l.instances * l.stride);
      code_words_any(0, mm.p + 4 * done, l.offset - done, nullptr, nullptr, coded_mm + done, nw);
      code_words_any(order_of(refs.first, refs.second), mm.p + 4 * l.offset, words, refs.first,
                     refs.second, coded_mm + l.offset, nw);
      done = l.offset + words;
      if (tr != nullptr) {
        tr->push_back(Unit{UnitBlock::MmF32, l.id, order_of(refs.first, refs.second)});
      }
    }
    code_words_any(0, mm.p + 4 * done, nw - done, nullptr, nullptr, coded_mm + done, nw);
  }

  auto *coded_pose = has_pose ? room(sc.coded[3], pose.n) : nullptr;
  if (has_pose) {
    for (const auto &s : sc.poses) {
      const auto *base = pose_ref(*h1, s);
      const auto *prev = base ? pose_ref(*h2, s) : nullptr;
      code_words_any(order_of(base, prev), pose.p + 4 * s.offset, s.words, base, prev,
                     coded_pose + s.offset, pose.n / 4);
      if (tr) tr->push_back(Unit{UnitBlock::SkeletonF32, s.id, order_of(base, prev)});
    }
  }

  auto *coded_light = has_light ? room(sc.coded[4], light.n) : nullptr;
  if (has_light) {
    for (const auto &l : sc.lights) {
      const auto *base = light_ref(*h1, l);
      const auto *prev = base ? light_ref(*h2, l) : nullptr;
      code_words_any(order_of(base, prev), light.p + 4 * l.offset, l.words, base, prev,
                     coded_light + l.offset, light.n / 4);
      if (tr) tr->push_back(Unit{UnitBlock::LightF32, l.id, order_of(base, prev)});
    }
  }

  // W13r: each present block's tokens (a pass-through block's from its /12 bytes), in
  // make_golden.py zr_blocks()'s order; a sabotage takes the first block it changes.
  const ZrSabotage sabotage = zr_overrun     ? ZrSabotage::Overrun
                              : zr_short_run ? ZrSabotage::ShortRun
                                             : ZrSabotage::None;
  bool sabotage_done = sabotage == ZrSabotage::None;
  for (const int i : {1, 0, 2, 3, 4}) {
    const int idx = i == 0 ? named.u8 : i == 1 ? named.f32 : i == 2 ? named.mm : i == 3 ? named.pose : named.light;
    if (idx < 0) {
      continue;
    }
    const Span src = i == 0   ? (has_u8 ? Span{coded_u8, u8.n} : u8)
                     : i == 1 ? (has_f32 ? Span{coded_f32, mf.n} : mf)
                     : i == 2 ? (has_mm ? Span{coded_mm, mm.n} : mm)
                              : i == 3 ? (has_pose ? Span{coded_pose, pose.n} : pose)
                              : (has_light ? Span{coded_light, light.n} : light);
    std::uint8_t *dst = room(sc.tokens[static_cast<std::size_t>(i)], zr_bound(src.n));
    std::size_t len = zr_encode(src.p, src.n, dst);
    if (!sabotage_done) {
      std::uint8_t *bad = room(sc.sabotaged, zr_bound(src.n) + 16);
      const std::size_t bad_len = zr_encode(src.p, src.n, bad, sabotage);
      if (bad_len != len || std::memcmp(bad, dst, len) != 0) {
        std::memcpy(dst, bad, bad_len);
        len = bad_len;
        sabotage_done = true;
      }
    }
    sc.token_len[static_cast<std::size_t>(i)] = len;
  }

  // The /13 record: the meta with `predict_check` before `,"blocks":[`, every block in place;
  // each descriptor named like a predicted block carries that block's tokens (_rebuild_blocks()).
  auto token_index = [&](std::size_t k) -> int {
    switch (name_at(meta, k)) {
    case BlockName::MeshU8: return 0;
    case BlockName::MeshF32: return 1;
    case BlockName::MmF32: return 2;
    case BlockName::SkeletonF32: return 3;
    case BlockName::LightF32: return 4;
    case BlockName::Other: break;
    }
    return -1;
  };
  const std::size_t meta_len = meta_text.size() + kCheckKey.size() + 17;
  std::size_t body = 4 + meta_len + 4;
  for (std::size_t k = 0; k < blocks.size(); ++k) {
    const int t = token_index(k);
    body += 4 + (t >= 0 ? sc.token_len[static_cast<std::size_t>(t)] : blocks[k].n);
  }
  out->resize(4 + body);
  std::uint8_t *w = out->data();
  auto put = [&](std::uint32_t v) {
    set_word(w, v);
    w += 4;
  };
  auto put_bytes = [&](const void *p, std::size_t n) {
    if (n != 0) {
      std::memcpy(w, p, n);
      w += n;
    }
  };
  put(static_cast<std::uint32_t>(body));
  put(static_cast<std::uint32_t>(meta_len));
  put_bytes(meta_text.data(), mark);
  put_bytes(kCheckKey.data(), kCheckKey.size());
  const std::string hex = check_hex(hash);
  put_bytes(hex.data(), 16);
  *w++ = '"';
  put_bytes(meta_text.data() + mark, meta_text.size() - mark);
  put(static_cast<std::uint32_t>(blocks.size()));
  for (std::size_t k = 0; k < blocks.size(); ++k) {
    const int t = token_index(k);
    if (t >= 0) {
      const std::size_t n = sc.token_len[static_cast<std::size_t>(t)];
      put(static_cast<std::uint32_t>(n));
      put_bytes(sc.tokens[static_cast<std::size_t>(t)].data(), n);
    } else {
      put(static_cast<std::uint32_t>(blocks[k].n));
      put_bytes(blocks[k].p, blocks[k].n);
    }
  }

  // History::accept() from the /12 blocks.
  std::shared_ptr<PredictState> next = next_state(full);
  advance(next.get(), meta, sc.u8_ok ? &sc.u8 : nullptr, u8, mf, mm, pose,
          has_pose ? &sc.poses : nullptr, light,
          has_light ? &sc.lights : nullptr, &sc.pool);
  advance_history(std::move(next), full);
  if (trace != nullptr) {
    *trace = std::move(units);
  }
  return Status::Ok;
}

Status Predictor::decode(const std::uint8_t *record13, std::size_t size,
                         std::vector<std::uint8_t> *out, std::vector<Unit> *trace) {
  Scratch &sc = scratch();
  Span meta_span;
  if (!parse_record(record13, size, &meta_span, &sc.blocks)) {
    return Status::Framing;
  }
  const Status st = typed_meta(meta_span, false, &sc.meta);
  if (st != Status::Ok) {
    return st;
  }
  return decode_typed(sc.meta, record13, size, out, trace);
}

// The reader: sc.blocks holds the record's blocks (parse_record()).
Status Predictor::decode_typed(const PredictMeta &meta, const std::uint8_t *record,
                               std::size_t /*size*/, std::vector<std::uint8_t> *out,
                               std::vector<Unit> *trace) {
  Scratch &sc = *scratch_;
  const std::string_view meta_text(reinterpret_cast<const char *>(record + 8), u32_at(record + 4));
  std::string plain;
  std::string check;
  if (!without_check(meta_text, &plain, &check)) {
    return Status::MetaSchema;
  }
  for (char c : check) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return Status::MetaSchema;
    }
  }
  // History::refs(): a full predicts nothing (unless no-predict-reset).
  const bool full = meta.full && !no_reset;
  const PredictState &empty = *empty_state();
  const PredictState *h1 = full ? &empty : h1_.get();
  const PredictState *h2 = full ? &empty : h2_.get();
  const std::vector<Span> &blocks = sc.blocks;
  const Named named = named_blocks(meta, blocks.size());
  // W13r: expand the zero runs (make_golden.py unzr_blocks(): descriptors in order, each the
  // named block's tokens against the first descriptor of its name's plain length).
  std::array<Span, 5> expanded{};
  for (std::size_t k = 0; k < meta.blocks.size() && k < blocks.size(); ++k) {
    const BlockName name = meta.blocks[k];
    const int i = name == BlockName::MeshU8    ? 0
                  : name == BlockName::MeshF32 ? 1
                  : name == BlockName::MmF32   ? 2
                  : name == BlockName::SkeletonF32 ? 3
                  : name == BlockName::LightF32 ? 4
                                               : -1;
    if (i < 0) {
      continue;
    }
    const int idx = i == 0 ? named.u8 : i == 1 ? named.f32 : i == 2 ? named.mm : i == 3 ? named.pose : named.light;
    std::int64_t length = -1;
    for (std::size_t d = 0; d < meta.blocks.size(); ++d) {
      if (meta.blocks[d] == name) {
        length = d < meta.block_bytes.size() ? meta.block_bytes[d] : -1;
        break;
      }
    }
    if (length < 0) {
      return Status::MetaSchema;  // no plain length (/12's meta-schema rejects the descriptor)
    }
    if (static_cast<std::uint64_t>(length) > kZrMaxPlain) {
      return Status::ZrLength;  // before dst is sized: the cap is zr_decode's, checked first here
    }
    std::vector<std::uint8_t> &dst = sc.expanded[static_cast<std::size_t>(i)];
    if (dst.size() < static_cast<std::size_t>(length)) {
      dst.resize(static_cast<std::size_t>(length));
    }
    const Span &src = blocks[static_cast<std::size_t>(idx)];
    const Status zr = zr_decode(src.p, src.n, dst.data(), static_cast<std::uint64_t>(length));
    if (zr != Status::Ok) {
      return zr;
    }
    expanded[static_cast<std::size_t>(i)] = Span{dst.data(), static_cast<std::size_t>(length)};
  }
  const Span u8 = expanded[0];
  const Span mf = expanded[1];
  const Span mm = expanded[2];
  const Span pose = expanded[3];
  const Span light = expanded[4];
  sc.u8_ok = named.u8 >= 0 && u8_layout(meta, u8.n, &sc.u8);
  const bool has_u8 = sc.u8_ok;
  const bool has_f32 = named.f32 >= 0 && mf.n % 4 == 0 && f32_layout(meta, mf.n / 4, &sc.f32);
  const bool has_pose = named.pose >= 0 && pose.n % 4 == 0 &&
                        pose_layout(meta, pose.n / 4, &sc.poses);
  const bool has_light = named.light >= 0 && light.n % 4 == 0 &&
                         light_layout(meta, light.n / 4, &sc.lights);
  const bool has_mm = named.mm >= 0 && mm.n % 4 == 0 && mm_layout(meta, mm.n / 4, &sc.mm);
  std::vector<Unit> units;
  std::vector<Unit> *tr = trace != nullptr ? &units : nullptr;
  Finders finders(*h1, *h2);
  if (has_u8) {
    sc.dec_u8.resize(u8.n);
    code_u8<true>(sc.u8, u8.p, sc.dec_u8.data(), finders, tr);
  }
  if (has_f32) {
    sc.dec_f32.resize(mf.n);
    untranspose4(mf.p, mf.n, sc.dec_f32.data());
    for (const auto &[mid, off] : sc.f32) {
      const auto refs = aabb_refs(finders, mid);
      unpredict_words(sc.dec_f32.data() + 4 * off, 24, refs.first, refs.second);
      if (tr != nullptr) {
        tr->push_back(Unit{UnitBlock::MeshF32, mid, order_of(refs.first, refs.second)});
      }
    }
  }
  if (has_mm) {
    sc.dec_mm.resize(mm.n);
    untranspose4(mm.p, mm.n, sc.dec_mm.data());
    for (const MmLayout &l : sc.mm) {
      const auto refs = mm_refs(finders, l);
      unpredict_words(sc.dec_mm.data() + 4 * l.offset,
                      static_cast<std::size_t>(4 * l.instances * l.stride), refs.first,
                      refs.second);
      if (tr != nullptr) {
        tr->push_back(Unit{UnitBlock::MmF32, l.id, order_of(refs.first, refs.second)});
      }
    }
  }
  if (has_pose) {
    sc.dec_pose.resize(pose.n);
    untranspose4(pose.p, pose.n, sc.dec_pose.data());
    for (const auto &s : sc.poses) {
      const auto *base = pose_ref(*h1, s);
      const auto *prev = base ? pose_ref(*h2, s) : nullptr;
      unpredict_words(sc.dec_pose.data() + 4 * s.offset, 4 * s.words, base, prev);
      if (tr) tr->push_back(Unit{UnitBlock::SkeletonF32, s.id, order_of(base, prev)});
    }
  }
  if (has_light) {
    sc.dec_light.resize(light.n);
    untranspose4(light.p, light.n, sc.dec_light.data());
    for (const auto &l : sc.lights) {
      const auto *base = light_ref(*h1, l);
      const auto *prev = base ? light_ref(*h2, l) : nullptr;
      unpredict_words(sc.dec_light.data() + 4 * l.offset, 4 * l.words, base, prev);
      if (tr) tr->push_back(Unit{UnitBlock::LightF32, l.id, order_of(base, prev)});
    }
  }
  const Span light_12 = has_light ? span_of(sc.dec_light) : light;
  const Span pose_12 = has_pose ? span_of(sc.dec_pose) : pose;
  const Span u8_12 = has_u8 ? span_of(sc.dec_u8) : u8;
  const Span mf_12 = has_f32 ? span_of(sc.dec_f32) : mf;
  const Span mm_12 = has_mm ? span_of(sc.dec_mm) : mm;
  if (check_hex(check_of(sc.xxh, mf_12, u8_12, mm_12, pose_12, light_12)) != check) {
    return Status::PredictCheck;
  }
  // _rebuild_blocks(): every descriptor named like a predicted block carries the decoded bytes
  // (W13r: a pass-through block's too, its tokens expanded).
  sc.rebuilt = blocks;
  for (std::size_t k = 0; k < sc.rebuilt.size() && k < meta.blocks.size(); ++k) {
    const BlockName n = meta.blocks[k];
    if (n == BlockName::MeshU8) {
      sc.rebuilt[k] = u8_12;
    } else if (n == BlockName::MeshF32) {
      sc.rebuilt[k] = mf_12;
    } else if (n == BlockName::MmF32) {
      sc.rebuilt[k] = mm_12;
    } else if (n == BlockName::SkeletonF32) {
      sc.rebuilt[k] = pose_12;
    } else if (n == BlockName::LightF32) {
      sc.rebuilt[k] = light_12;
    }
  }
  std::vector<std::uint8_t> record_out;
  make_record(plain, sc.rebuilt, &record_out);

  // History::accept() from the /12 blocks.
  std::shared_ptr<PredictState> next = next_state(full);
  advance(next.get(), meta, sc.u8_ok ? &sc.u8 : nullptr, u8_12, mf_12, mm_12, pose_12,
          has_pose ? &sc.poses : nullptr, light_12,
          has_light ? &sc.lights : nullptr, &sc.pool);
  advance_history(std::move(next), full);

  *out = std::move(record_out);
  if (trace != nullptr) {
    *trace = std::move(units);
  }
  return Status::Ok;
}

namespace {

bool same_bytes(const SharedBytes &a, const SharedBytes &b) {
  return a == b || (a != nullptr && b != nullptr && *a == *b);
}

}  // namespace

bool same_state(const PredictState &a, const PredictState &b) {
  if (&a == &b) {
    return true;
  }
  if (a.body.size() != b.body.size() || a.aabb != b.aabb || a.mm.size() != b.mm.size() ||
      a.lights.size() != b.lights.size()) {
    return false;
  }
  for (auto x = a.body.begin(), y = b.body.begin(); x != a.body.end(); ++x, ++y) {
    if (x->first != y->first || x->second.shape != y->second.shape ||
        x->second.surfaces.size() != y->second.surfaces.size()) {
      return false;
    }
    for (std::size_t i = 0; i < x->second.surfaces.size(); ++i) {
      if (!same_bytes(x->second.surfaces[i], y->second.surfaces[i])) {
        return false;
      }
    }
  }
  for (auto x = a.mm.begin(), y = b.mm.begin(); x != a.mm.end(); ++x, ++y) {
    if (x->first != y->first || x->second.instances != y->second.instances ||
        x->second.stride != y->second.stride || !same_bytes(x->second.bytes, y->second.bytes)) {
      return false;
    }
  }
  for (auto x = a.lights.begin(), y = b.lights.begin(); x != a.lights.end(); ++x, ++y) {
    if (x->first != y->first || !same_bytes(x->second, y->second)) return false;
  }
  return true;
}

bool same_history(const Predictor &a, const Predictor &b) {
  return same_state(a.h1(), b.h1()) && same_state(a.h2(), b.h2());
}

std::vector<std::uint8_t> encode_transaction(const rs2::Transaction &transaction,
                                             Predictor *predictor) {
  const std::vector<std::uint8_t> plain = rs2::encode_transaction(transaction);
  std::vector<std::uint8_t> out;
  if (predictor->encode(transaction, plain, &out) != Status::Ok) {
    return plain;  // unreachable for an encoder-written transaction
  }
  return out;
}

}  // namespace rs13
}  // namespace grc
