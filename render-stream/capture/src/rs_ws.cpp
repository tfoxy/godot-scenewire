#include "rs_dev_paths.h"
#include "rs_page_allocator.h"
#include "rs_ws.h"

#if SCENEWIRE_DEV_PATHS
#include "rs_latency_probe.h"
#endif
#include "rs_platform.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "rs_sha1.h"

namespace grc {
namespace live {

namespace {

// ---------------------------------------------------------------------------
// Small string/byte helpers (no engine, no third-party code).
// ---------------------------------------------------------------------------

std::string to_lower(std::string s) {
  for (char &ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return s;
}

std::string trim(const std::string &s) {
  const std::size_t begin = s.find_first_not_of(" \t");
  if (begin == std::string::npos) return "";
  const std::size_t end = s.find_last_not_of(" \t");
  return s.substr(begin, end - begin + 1);
}

// The trimmed non-empty elements of a comma-separated header value.
std::vector<std::string> split_commas(const std::string &value) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start <= value.size()) {
    const std::size_t comma = value.find(',', start);
    const std::string piece =
        trim(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
    if (!piece.empty()) out.push_back(piece);
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return out;
}

// True if `value` (an RFC 7230 comma-separated header value) contains
// `token_lower`, compared case-insensitively, after trimming each piece.
bool token_list_contains(const std::string &value, const std::string &token_lower) {
  std::size_t start = 0;
  while (start <= value.size()) {
    const std::size_t comma = value.find(',', start);
    const std::string piece =
        trim(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
    if (to_lower(piece) == token_lower) return true;
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return false;
}

// Lowercase hex digit, or -1.
int hex_value(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
  return -1;
}

// Exactly 64 lowercase hex characters (render-stream.md "Texture payload": a SHA-256 hex digest).
bool is_sha256_hex(const std::string &s) {
  if (s.size() != 64) return false;
  for (char ch : s) {
    if (hex_value(ch) < 0) return false;
  }
  return true;
}

// Strips one leading and one trailing '"' if both are present (ETag / If-None-Match are quoted
// per RFC 7232; a client may also send an unquoted value, which this passes through unchanged so
// it simply fails the hash comparison rather than being rejected outright).
std::string unquote(const std::string &s) {
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') return s.substr(1, s.size() - 2);
  return s;
}

// `q` of one Accept-Encoding element's parameters (the text after the first ';'), default 1000
// (thousandths). A malformed q counts as 1000, which only ever errs toward the coding the
// client named.
int parse_qvalue(std::string_view params) {
  const std::size_t at = params.find("q=");
  if (at == std::string_view::npos) return 1000;
  std::size_t i = at + 2;
  int whole = 0;
  while (i < params.size() && params[i] >= '0' && params[i] <= '9') whole = whole * 10 + (params[i++] - '0');
  int frac = 0;
  int scale = 100;
  if (i < params.size() && params[i] == '.') {
    ++i;
    while (i < params.size() && params[i] >= '0' && params[i] <= '9' && scale > 0) {
      frac += (params[i++] - '0') * scale;
      scale /= 10;
    }
  }
  return whole * 1000 + frac;
}

std::string base64_encode(const std::uint8_t *data, std::size_t len) {
  static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  std::size_t i = 0;
  for (; i + 3 <= len; i += 3) {
    const std::uint32_t n = (static_cast<std::uint32_t>(data[i]) << 16) |
                             (static_cast<std::uint32_t>(data[i + 1]) << 8) |
                             static_cast<std::uint32_t>(data[i + 2]);
    out.push_back(kTable[(n >> 18) & 0x3F]);
    out.push_back(kTable[(n >> 12) & 0x3F]);
    out.push_back(kTable[(n >> 6) & 0x3F]);
    out.push_back(kTable[n & 0x3F]);
  }
  const std::size_t rem = len - i;
  if (rem == 1) {
    const std::uint32_t n = static_cast<std::uint32_t>(data[i]) << 16;
    out.push_back(kTable[(n >> 18) & 0x3F]);
    out.push_back(kTable[(n >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const std::uint32_t n =
        (static_cast<std::uint32_t>(data[i]) << 16) | (static_cast<std::uint32_t>(data[i + 1]) << 8);
    out.push_back(kTable[(n >> 18) & 0x3F]);
    out.push_back(kTable[(n >> 12) & 0x3F]);
    out.push_back(kTable[(n >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

// RFC 6455 ssec 1.3.
std::string compute_accept_key(const std::string &client_key) {
  static const char kGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  const auto digest = grc::sha1(client_key + kGuid);
  return base64_encode(digest.data(), digest.size());
}

// ---------------------------------------------------------------------------
// Outbound framing: the server only ever sends unfragmented, unmasked frames.
// ---------------------------------------------------------------------------

std::vector<std::uint8_t> encode_frame(std::uint8_t opcode, const std::uint8_t *payload, std::size_t len) {
  std::vector<std::uint8_t> out;
  out.reserve(len + 10);
  out.push_back(static_cast<std::uint8_t>(0x80 | (opcode & 0x0F)));  // FIN=1, RSV=0.
  if (len < 126) {
    out.push_back(static_cast<std::uint8_t>(len));
  } else if (len <= 0xFFFF) {
    out.push_back(126);
    out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>(len & 0xFF));
  } else {
    out.push_back(127);
    for (int i = 7; i >= 0; --i) {
      out.push_back(static_cast<std::uint8_t>((static_cast<std::uint64_t>(len) >> (8 * i)) & 0xFF));
    }
  }
  out.insert(out.end(), payload, payload + len);
  return out;
}

std::vector<std::uint8_t> encode_frame(std::uint8_t opcode, const std::vector<std::uint8_t> &payload) {
  return encode_frame(opcode, payload.data(), payload.size());
}

// ---------------------------------------------------------------------------
// Inbound framing: the server only ever accepts masked, unfragmented frames.
// ---------------------------------------------------------------------------

enum class ParseStatus { Incomplete, Ok, ProtocolError };

struct FrameHeader {
  bool fin = false;
  std::uint8_t opcode = 0;
  std::uint64_t payload_len = 0;
  std::uint8_t mask[4] = {0, 0, 0, 0};
};

ParseStatus parse_frame_header(const std::vector<std::uint8_t> &buf, FrameHeader *out, std::size_t *consumed) {
  if (buf.size() < 2) return ParseStatus::Incomplete;
  const std::uint8_t b0 = buf[0];
  const std::uint8_t b1 = buf[1];
  const bool fin = (b0 & 0x80) != 0;
  const std::uint8_t rsv = b0 & 0x70;
  const std::uint8_t opcode = b0 & 0x0F;
  if (rsv != 0) return ParseStatus::ProtocolError;  // no extensions negotiated.
  const bool masked = (b1 & 0x80) != 0;
  if (!masked) return ParseStatus::ProtocolError;  // inbound frames must be masked.
  const std::uint8_t len7 = b1 & 0x7F;
  const bool is_control = opcode == 0x8 || opcode == 0x9 || opcode == 0xA;

  std::size_t pos = 2;
  std::uint64_t len = len7;
  if (len7 == 126) {
    if (is_control) return ParseStatus::ProtocolError;  // control frames can't use extended length.
    if (buf.size() < pos + 2) return ParseStatus::Incomplete;
    len = (static_cast<std::uint64_t>(buf[pos]) << 8) | buf[pos + 1];
    pos += 2;
  } else if (len7 == 127) {
    if (is_control) return ParseStatus::ProtocolError;
    if (buf.size() < pos + 8) return ParseStatus::Incomplete;
    len = 0;
    for (int i = 0; i < 8; ++i) len = (len << 8) | buf[pos + i];
    pos += 8;
    if (len & (static_cast<std::uint64_t>(1) << 63)) return ParseStatus::ProtocolError;  // MSB must be 0.
  }

  if (buf.size() < pos + 4) return ParseStatus::Incomplete;
  for (int i = 0; i < 4; ++i) out->mask[i] = buf[pos + i];
  pos += 4;

  out->fin = fin;
  out->opcode = opcode;
  out->payload_len = len;
  *consumed = pos;
  return ParseStatus::Ok;
}

// ---------------------------------------------------------------------------
// HTTP/1.1 upgrade request parsing.
// ---------------------------------------------------------------------------

// A generic HTTP/1.1 request head: the request line plus headers, with no opinion yet on where
// it routes. `parsed` is false only when the request line itself is unreadable (not even
// "TOKEN SP TOKEN SP TOKEN"); an unrecognized method or an unsupported version still parses, so
// the dispatcher can answer the right status (405 vs 400) instead of a blanket one.
struct ParsedRequest {
  bool parsed = false;
  std::string method;
  std::string path;
  bool version_ok = false;  // exactly "HTTP/1.1"
  std::map<std::string, std::string> headers;  // lowercased keys; repeats comma-joined, in order.
};

ParsedRequest parse_request_head(const std::string &head) {
  ParsedRequest req;
  const std::size_t line_end = head.find("\r\n");
  const std::string request_line = (line_end == std::string::npos) ? head : head.substr(0, line_end);
  const std::size_t sp1 = request_line.find(' ');
  if (sp1 == std::string::npos) return req;
  const std::size_t sp2 = request_line.find(' ', sp1 + 1);
  if (sp2 == std::string::npos) return req;
  req.parsed = true;
  req.method = request_line.substr(0, sp1);
  req.path = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
  req.version_ok = request_line.substr(sp2 + 1) == "HTTP/1.1";

  std::size_t pos = (line_end == std::string::npos) ? head.size() : line_end + 2;
  while (pos < head.size()) {
    const std::size_t next = head.find("\r\n", pos);
    const std::string line = (next == std::string::npos) ? head.substr(pos) : head.substr(pos, next - pos);
    if (!line.empty()) {
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        const std::string k = to_lower(trim(line.substr(0, colon)));
        const std::string v = trim(line.substr(colon + 1));
        auto it = req.headers.find(k);
        if (it != req.headers.end()) {
          it->second += ", " + v;
        } else {
          req.headers.emplace(k, v);
        }
      }
    }
    if (next == std::string::npos) break;
    pos = next + 2;
  }
  return req;
}

// Looks up a header by its (already lowercase) name; "" if absent.
std::string header_value(const ParsedRequest &req, const std::string &name_lower) {
  const auto it = req.headers.find(name_lower);
  return it == req.headers.end() ? std::string() : it->second;
}

bool request_wants_close(const ParsedRequest &req) {
  return token_list_contains(header_value(req, "connection"), "close");
}

}  // namespace

const char *coding_token(Coding coding) {
  switch (coding) {
    case Coding::Zstd: return "zstd";
    case Coding::Gzip: return "gzip";
    case Coding::Identity: break;
  }
  return "identity";
}

Coding negotiate_coding(std::string_view accept_encoding, const std::vector<Coding> &offered) {
  if (offered.empty() || accept_encoding.empty()) return Coding::Identity;
  int q_zstd = -1, q_gzip = -1, q_star = -1;  // -1: not named
  std::size_t start = 0;
  while (start <= accept_encoding.size()) {
    std::size_t comma = accept_encoding.find(',', start);
    if (comma == std::string_view::npos) comma = accept_encoding.size();
    const std::string element = trim(std::string(accept_encoding.substr(start, comma - start)));
    start = comma + 1;
    if (element.empty()) continue;
    const std::size_t semi = element.find(';');
    const std::string token = to_lower(trim(element.substr(0, semi)));
    const int q = semi == std::string::npos ? 1000 : parse_qvalue(element.substr(semi + 1));
    if (token == "zstd") q_zstd = q;
    else if (token == "gzip" || token == "x-gzip") q_gzip = q;
    else if (token == "*") q_star = q;
  }
  for (Coding coding : offered) {
    const int q = coding == Coding::Zstd ? (q_zstd >= 0 ? q_zstd : q_star)
                  : coding == Coding::Gzip ? (q_gzip >= 0 ? q_gzip : q_star) : -1;
    if (q > 0) return coding;
  }
  return Coding::Identity;
}

bool parse_http_codings(const char *text, std::vector<Coding> *out, std::string *error) {
  const std::string value = text != nullptr ? std::string(text) : std::string();
  out->clear();
  if (value == "off") return true;
  const std::string list = value.empty() ? std::string("zstd,gzip") : value;
  std::size_t start = 0;
  while (start <= list.size()) {
    std::size_t comma = list.find(',', start);
    if (comma == std::string::npos) comma = list.size();
    const std::string name = trim(list.substr(start, comma - start));
    start = comma + 1;
    const Coding coding = name == "zstd" ? Coding::Zstd : name == "gzip" ? Coding::Gzip : Coding::Identity;
    if (coding == Coding::Identity || std::find(out->begin(), out->end(), coding) != out->end()) {
      out->clear();
      if (error != nullptr) {
        *error = "invalid GRC_HTTP_ENCODING=" + value + " (off, or a list of distinct zstd and gzip, e.g. zstd,gzip)";
      }
      return false;
    }
    out->push_back(coding);
  }
  return true;
}

// Defined outside the anonymous namespace: declared in rs_ws.h so its own unit test (and nothing
// else) can call it directly.
bool constant_time_equals(std::string_view a, std::string_view b) {
  const std::size_t max_len = a.size() > b.size() ? a.size() : b.size();
  unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
  for (std::size_t i = 0; i < max_len; ++i) {
    const unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
    const unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
    diff = static_cast<unsigned char>(diff | (ca ^ cb));
  }
  return diff == 0;
}

namespace {

// One `scheme://host[:port]` origin, exactly as parse_allowed_origins documents (rs_ws.h).
bool valid_origin(const std::string &entry) {
  const std::size_t sep = entry.find("://");
  if (sep == std::string::npos || sep == 0) return false;
  const std::string scheme = entry.substr(0, sep);
  if (!(scheme[0] >= 'a' && scheme[0] <= 'z')) return false;
  for (char ch : scheme) {
    if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '+' || ch == '.' || ch == '-')) return false;
  }
  const std::string rest = entry.substr(sep + 3);
  std::size_t port_colon = 0;
  if (!rest.empty() && rest[0] == '[') {
    const std::size_t close = rest.find(']');
    if (close == std::string::npos || close < 2) return false;
    for (std::size_t i = 1; i < close; ++i) {
      const char ch = rest[i];
      if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || ch == ':' || ch == '.')) return false;
    }
    if (close + 1 == rest.size()) return true;  // CAR8: portless, a default-port Origin
    if (rest[close + 1] != ':') return false;
    port_colon = close + 1;
  } else {
    port_colon = rest.find(':');
    if (port_colon == 0 || rest.empty()) return false;
    const std::size_t host_end = port_colon == std::string::npos ? rest.size() : port_colon;
    for (std::size_t i = 0; i < host_end; ++i) {
      const char ch = rest[i];
      if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '-')) return false;
    }
  }
  if (port_colon == std::string::npos) return true;  // CAR8: portless, a default-port Origin
  const std::string port = rest.substr(port_colon + 1);
  if (port.empty() || port.size() > 5 || port[0] == '0') return false;
  for (char ch : port) {
    if (ch < '0' || ch > '9') return false;
  }
  const unsigned long value = std::strtoul(port.c_str(), nullptr, 10);
  return value >= 1 && value <= 65535;
}

}  // namespace

bool parse_allowed_origins(std::string_view text, std::vector<std::string> *out, std::string *error) {
  out->clear();
  const std::string all(text);
  if (trim(all).empty()) return true;
  std::vector<std::string> parsed;
  std::size_t start = 0;
  for (;;) {
    const std::size_t comma = all.find(',', start);
    const std::string entry =
        trim(all.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
    if (!valid_origin(entry)) {
      if (error != nullptr) {
        *error = "\"" + entry + "\" is not an exact scheme://host[:port] origin";
      }
      return false;
    }
    parsed.push_back(entry);
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  *out = std::move(parsed);
  return true;
}

namespace {

// True iff `req`'s Authorization header is "Bearer <expected>". Always
// true when `expected` is empty (auth disabled). The "Bearer " prefix is a public constant (RFC
// 6750), so checking it is allowed to short-circuit; only the secret itself is compared in
// constant time, over `presented` (empty when the header is absent or malformed), so a
// differently-shaped header never finishes measurably faster than a wrong token of the right
// shape.
bool bearer_ok(const ParsedRequest &req, const std::string &expected) {
  if (expected.empty()) return true;
  static const std::string kPrefix = "Bearer ";
  const std::string value = header_value(req, "authorization");
  const std::string presented = (value.size() >= kPrefix.size() && value.compare(0, kPrefix.size(), kPrefix) == 0)
                                     ? value.substr(kPrefix.size())
                                     : std::string();
  return constant_time_equals(presented, expected);
}

// WebSocket-upgrade-specific header checks, folded out of parse_request_head so a plain HTTP GET
// never pays for them.
struct UpgradeHeaders {
  bool has_upgrade_websocket = false;
  bool has_connection_upgrade = false;
  bool version13 = false;
  std::string key;
  bool protocol_ok = false;
  std::string subprotocol;  // the chosen one (the server's spelling) when protocol_ok
};

// G7n: `accepted` is the server's list, most preferred first; the first one the client offered
// wins, whatever order the client listed them in.
UpgradeHeaders check_upgrade_headers(const ParsedRequest &req, const std::vector<std::string> &accepted) {
  UpgradeHeaders out;
  out.has_upgrade_websocket = token_list_contains(header_value(req, "upgrade"), "websocket");
  out.has_connection_upgrade = token_list_contains(header_value(req, "connection"), "upgrade");
  out.version13 = trim(header_value(req, "sec-websocket-version")) == "13";
  out.key = trim(header_value(req, "sec-websocket-key"));
  const std::string offered = header_value(req, "sec-websocket-protocol");
  for (const std::string &candidate : accepted) {
    if (token_list_contains(offered, to_lower(candidate))) {
      out.protocol_ok = true;
      out.subprotocol = candidate;
      break;
    }
  }
  return out;
}

bool contains(const std::vector<std::string> &list, const std::string &value) {
  return std::find(list.begin(), list.end(), value) != list.end();
}

const char *http_status_text(int status) {
  switch (status) {
    case 204:
      return "No Content";
    case 304:
      return "Not Modified";
    case 400:
      return "Bad Request";
    case 401:
      return "Unauthorized";
    case 403:
      return "Forbidden";
    case 404:
      return "Not Found";
    case 405:
      return "Method Not Allowed";
    case 503:
      return "Service Unavailable";
    default:
      return "Error";
  }
}

std::vector<std::uint8_t> to_bytes(const std::string &s) {
  return std::vector<std::uint8_t>(s.begin(), s.end());
}

// Named Event constructors, one per Kind, each setting only the fields that Kind documents
// (rs_ws.h). Event now has more fields than any one Kind uses, so positional aggregate
// initialization at each call site would either miss some (-Wmissing-field-initializers) or
// force every call site to spell out fields it does not care about; these centralize that once.
Event make_opened_event(std::uint32_t conn, std::string subprotocol, std::string origin) {
  Event e;
  e.kind = Event::Opened;
  e.conn = conn;
  e.subprotocol = std::move(subprotocol);
  e.origin = std::move(origin);
  return e;
}

Event make_text_event(std::uint32_t conn, std::string text) {
  Event e;
  e.kind = Event::Text;
  e.conn = conn;
  e.text = std::move(text);
  return e;
}

Event make_closed_event(std::uint32_t conn, std::uint16_t code, std::string reason) {
  Event e;
  e.kind = Event::Closed;
  e.conn = conn;
  e.text = reason;  // duplicated into text for readability at call sites, as before.
  e.code = code;
  e.reason = std::move(reason);
  return e;
}

Event make_http_get_event(std::uint32_t conn, std::string hash, std::uint16_t status, std::uint64_t bytes,
                          const ParsedRequest &req) {
  Event e;
  e.kind = Event::HttpGet;
  e.conn = conn;
  e.hash = std::move(hash);
  e.http_status = status;
  e.bytes = bytes;
  e.method = req.method;
  e.origin = header_value(req, "origin");
  return e;
}

// G7n: a request refused for its Origin (403), on either route.
Event make_origin_rejected_event(std::uint32_t conn, const ParsedRequest &req, std::string route,
                                 std::string hash) {
  Event e;
  e.kind = Event::OriginRejected;
  e.conn = conn;
  e.http_status = 403;
  e.method = req.method;
  e.origin = header_value(req, "origin");
  e.route = std::move(route);
  e.hash = std::move(hash);
  return e;
}

// G2e: a WebSocket upgrade refused for a missing or wrong bearer token.
Event make_auth_rejected_event(std::uint32_t conn) {
  Event e;
  e.kind = Event::AuthRejected;
  e.conn = conn;
  e.http_status = 401;
  return e;
}

}  // namespace

// ---------------------------------------------------------------------------
// Outbound byte queue: a FIFO of segments with an offset into the front one. Sending a byte or
// queueing one costs O(1) amortized whatever the backlog, so a large body never shifts the bytes
// behind it. Small writes (frames, response heads) coalesce into an owned tail segment of at most
// kCoalesceBytes, so a busy WebSocket does not grow one segment per frame and a partly sent front
// segment never pins more than that much already-sent memory. A large write is moved in whole,
// and a shared body (a resource held by the ResourceSource) is referenced, never copied.
// ---------------------------------------------------------------------------

class SendQueue {
 public:
  static constexpr std::size_t kCoalesceBytes = 64u << 10;

  bool empty() const { return bytes_ == 0; }
  std::uint64_t size() const { return bytes_; }

  void append(const std::uint8_t *data, std::size_t len) {
    if (len == 0) return;
    if (!tail_coalesces(len)) segs_.emplace_back();
    std::vector<std::uint8_t> &own = segs_.back().own;
    own.insert(own.end(), data, data + len);
    bytes_ += len;
  }
  void append(const std::string &s) { append(reinterpret_cast<const std::uint8_t *>(s.data()), s.size()); }
  void append(std::vector<std::uint8_t> &&bytes) {
    if (bytes.empty()) return;
    if (tail_coalesces(bytes.size())) {
      append(bytes.data(), bytes.size());
      return;
    }
    segs_.emplace_back();
    segs_.back().own = std::move(bytes);
    bytes_ += segs_.back().own.size();
  }
  void append(std::shared_ptr<const rs::PageBytes> body) {
    if (body == nullptr || body->empty()) return;
    if (body->size() <= kCoalesceBytes / 4) {
      append(body->data(), body->size());  // cheaper to copy than to hold a segment
      return;
    }
    bytes_ += body->size();
    segs_.emplace_back();
    segs_.back().shared = std::move(body);
  }

  // The unsent bytes of the front segment (empty only when the queue is).
  const std::uint8_t *front_data() const { return segs_.front().data() + front_off_; }
  std::size_t front_size() const { return segs_.empty() ? 0 : segs_.front().size() - front_off_; }

  // Marks `n` bytes of the front segment (n <= front_size()) as sent.
  void consume(std::size_t n) {
    front_off_ += n;
    bytes_ -= n;
    if (front_off_ == segs_.front().size()) {
      segs_.pop_front();
      front_off_ = 0;
    }
  }

  void clear() {
    segs_.clear();
    front_off_ = 0;
    bytes_ = 0;
  }

 private:
  struct Segment {
    std::vector<std::uint8_t> own;
    std::shared_ptr<const rs::PageBytes> shared;
    const std::uint8_t *data() const { return shared ? shared->data() : own.data(); }
    std::size_t size() const { return shared ? shared->size() : own.size(); }
  };

  bool tail_coalesces(std::size_t len) const {
    return !segs_.empty() && segs_.back().shared == nullptr && segs_.back().own.size() + len <= kCoalesceBytes;
  }

  std::deque<Segment> segs_;
  std::size_t front_off_ = 0;
  std::uint64_t bytes_ = 0;
};

// ---------------------------------------------------------------------------
// Connection state, guarded by Impl::mu. Only the I/O thread erases a Conn or closes its socket;
// an enqueuing thread appends to send_q and may make the one send call of rs_ws.h's Threading.
// ---------------------------------------------------------------------------

#if SCENEWIRE_DEV_PATHS
struct TracedTransaction {
  std::uint64_t end_offset;
  latency_probe::Transaction tx;
};

#endif
struct Conn {
  rs::SocketHandle fd = rs::kInvalidSocket;
  std::uint32_t id = 0;
  // Handshaking also means "awaiting the next HTTP request line": an HTTP connection (unlike a
  // WebSocket one) never leaves this phase, since every request on it is parsed the same way.
  enum class Phase { Handshaking, Open, Lingering, Closed } phase = Phase::Handshaking;
  std::vector<std::uint8_t> recv_buf;
  SendQueue send_q;
  bool opened = false;              // an Opened event awaits its Closed event (WebSocket only).
  bool http_slot_held = false;      // this connection counts against max_http_clients.
  std::uint64_t http_idle_order = 0;  // last completed HTTP response, zero until flushed
  bool admission_held = false;      // CAR1: holds a ServerConfig::admission slot (D6).
  AdmissionPool pool = AdmissionPool::View;  // TRK1: which pool admitted it (Q3)
  bool shutdown_after_flush = false;
  std::chrono::steady_clock::time_point linger_deadline{};
  std::uint16_t pending_close_code = 1000;
  std::string pending_close_reason;
  std::uint64_t max_queued_bytes_seen = 0;
  std::uint64_t sent_bytes = 0;
  std::uint64_t sent_messages = 0;
  // Only allocated by an opted-in transaction enqueue. Offsets count WebSocket bytes.
#if SCENEWIRE_DEV_PATHS
  std::unique_ptr<std::deque<TracedTransaction>> traced_transactions;
#endif
  std::uint64_t received_text = 0;
  // CAR4 (D12). peer_loopback: the peer's address is 127/8, ::1 or ::ffff:127/104. sniffed: the
  // first byte was judged (only with ServerConfig::tls). With `tls`, send_q still holds the
  // plaintext queue and tls_out the ciphertext taken from the session but not yet sent.
  bool peer_loopback = false;
  bool sniffed = false;
  std::unique_ptr<TlsSession> tls;
  // The TLS session buffers fragments without exposing plaintext. Track just
  // the record boundary so an incomplete encrypted GET keeps its HTTP slot.
  struct InboundRecord {
    std::uint8_t header[5]{};
    std::size_t used = 0;
    std::size_t remaining = 0;

    bool partial() const { return used != 0 || remaining != 0; }

    void consume(const std::uint8_t *data, std::size_t len) {
      while (len > 0) {
        if (!remaining) {
          const auto n = std::min(len, sizeof(header) - used);
          std::memcpy(header + used, data, n);
          data += n;
          len -= n;
          used += n;
          if (used < sizeof(header)) return;
          remaining = (header[3] << 8) | header[4];
          used = 0;
        }
        const auto n = std::min(len, remaining);
        remaining -= n;
        data += n;
        len -= n;
      }
    }
  } tls_in;
  std::vector<std::uint8_t> tls_out;
  std::size_t tls_out_off = 0;
  bool tls_handshake_counted = false;
  bool tls_failed = false;
  bool tls_close_sent = false;
  // A chunked 200 following a coded body still being made (rs_body_stream.h): the stream, the
  // next chunk to queue, the body bytes queued so far, and the response's HttpGet event, pushed
  // when it ends. No further request on the connection is parsed until then (HTTP/1.1 order).
  std::shared_ptr<rs::BodyStream> follow;
  std::size_t follow_next = 0;
  std::uint64_t follow_bytes = 0;
  bool follow_keep_alive = true;
  bool follow_corrupt = false;
  Event follow_event;
  // A GET whose payload is still being made (ResourceBody::pending), answered when that ends.
  struct Waiting {
    std::shared_ptr<rs::BodyStream> pending;
    std::function<ResourceBody()> resume;  // ResourceBody::resume: holds the body asked for
    std::string hash;
    Coding coding = Coding::Identity;
    bool keep_alive = true;
    bool no_store = false;
    std::vector<std::pair<std::string, std::string>> cors;
    Event event;  // the request's own fields
  };
  std::unique_ptr<Waiting> waiting;
};

// CAR4: plaintext handed to TlsSession::write per step while the socket drains. A new chunk is
// encrypted only once tls_out is on the socket, so at most this much (plus record overhead) is
// ciphertext waiting; queued_bytes counts it too (pending_bytes).
constexpr std::size_t kTlsChunk = 64u << 10;
// Plaintext bytes one try_flush() pass hands a connection's socket (or TLS session) at most. A
// pass holds Impl::mu, which the frame thread's sends also take; the bound keeps a large body
// from holding it, or the I/O thread, for longer than one slice. The poll loop comes straight back
// (the socket is still writable), so a lone transfer loses one poll call per slice.
constexpr std::size_t kFlushSliceBytes = 256u << 10;
constexpr int kCloseLingerMs = 1000;

bool peer_is_loopback(const rs::IpAddress &addr) {
  if (addr.family == rs::AddrFamily::IPv4) return addr.bytes[0] == 127;
  const auto loopback = rs::loopback_address(rs::AddrFamily::IPv6);
  if (std::memcmp(addr.bytes, loopback.bytes, 16) == 0) return true;
  const std::uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255};
  return std::memcmp(addr.bytes, mapped, 12) == 0 && addr.bytes[12] == 127;
}

// Bytes queued for the peer and not yet on the socket: plaintext not yet encrypted plus, with
// TLS, ciphertext not yet sent. Without TLS exactly send_q's unflushed bytes, as before CAR4.
std::uint64_t pending_bytes(const Conn &c) {
  return c.send_q.size() + (c.tls_out.size() - c.tls_out_off);
}

struct Server::Impl {
  ServerConfig config;
  ResourceSource *resource_source = nullptr;  // never owned; may be null (every GET -> 404).
  rs::WinBind win_bind = rs::kListenerWinBind;
  rs::SocketHandle listen_fd = rs::kInvalidSocket;
  rs::Wake wake_pair;
  bool net_initialized = false;
  std::uint16_t bound_port = 0;
  std::thread io_thread;
  std::atomic<bool> running{false};
  std::atomic<bool> stop_requested{false};
  int flush_timeout_ms = 0;

  std::mutex mu;
  std::map<std::uint32_t, Conn> conns;
  std::uint32_t next_id = 1;
  std::uint64_t http_write_order = 0;
  std::vector<Event> events;
  std::set<std::uint32_t> host_closing;
  std::vector<std::uint32_t> drained_closes;
  Server::TlsStats tls_stats;
#ifdef RS_WS_TEST_OBSERVER
  Server::LingerObserverForTest *linger_observer = nullptr;
  Server::SendObserverForTest *send_observer = nullptr;
#endif

  // Wakes the I/O thread from a body stream's producer (an encode thread) when a chunk is
  // appended. Made per start() and detached at stop(), so a late wake never reaches a stopped
  // server; it takes only its own mutex, never `mu`.
  struct IoWaker : rs::StreamWaker {
    std::mutex m;
    Impl *impl = nullptr;
    void wake() override {
      std::lock_guard<std::mutex> lock(m);
      if (impl != nullptr) impl->wake();
    }
    void detach() {
      std::lock_guard<std::mutex> lock(m);
      impl = nullptr;
    }
  };
  std::shared_ptr<IoWaker> io_waker;

  // P3-SP: one wake byte per drain, not one per message. The I/O thread drains the pipe, then
  // clears the flag, and only then rebuilds its poll set under `mu`: a message enqueued before
  // the clear (its wake() saw the flag set and wrote nothing) is in that rebuild, and one
  // enqueued after it writes a new byte.
  std::atomic<bool> wake_pending{false};

  void wake() {
#ifdef RS_WS_TEST_OBSERVER
    if (send_observer) send_observer->on_wake();
#endif
    if (wake_pair.write_handle == rs::kInvalidSocket) return;
    if (wake_pending.exchange(true, std::memory_order_acq_rel)) return;
    // Best effort: a full wake channel is already readable.
    rs::wake_signal(wake_pair);
  }

  // --- Every method below assumes `mu` is already held by the caller. ---

  void push_event_locked(Event e) {
    e.t_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now().time_since_epoch())
                                            .count());
    events.push_back(std::move(e));
  }

  // Enqueues raw (already-framed) bytes for conn. `bypass_limit` is for
  // frames the protocol itself requires (pong, close) -- never refused by
  // the queued-bytes safety net.
  bool enqueue_raw(Conn &c, std::vector<std::uint8_t> bytes, bool bypass_limit) {
    const std::uint64_t current = pending_bytes(c);
    const std::uint64_t add = bytes.size();
    if (!bypass_limit && current + add > config.max_queued_bytes) return false;
    c.send_q.append(std::move(bytes));
    c.max_queued_bytes_seen = std::max(c.max_queued_bytes_seen, current + add);
    return true;
  }

  // Under mu, the first teardown owns the origin until the hub drains
  // Closed. In particular a failed write of a peer CLOSE reply is still
  // peer-first. Lingering sockets have already cleared opened.
  void note_host_close(const Conn &c) {
    if (c.opened && !c.shutdown_after_flush) host_closing.insert(c.id);
  }

  // Starts a graceful close: best-effort close frame, then marks the
  // connection for teardown once the frame (and anything queued ahead of it)
  // has flushed. Idempotent.
  void begin_close(Conn &c, std::uint16_t code, std::string reason, bool peer_first = false) {
    if (c.phase == Conn::Phase::Closed || c.shutdown_after_flush) return;
    if (!peer_first) note_host_close(c);
    std::vector<std::uint8_t> payload;
    payload.push_back(static_cast<std::uint8_t>((code >> 8) & 0xFF));
    payload.push_back(static_cast<std::uint8_t>(code & 0xFF));
    payload.insert(payload.end(), reason.begin(), reason.end());
    enqueue_raw(c, encode_frame(0x8, payload), /*bypass_limit=*/true);
    c.shutdown_after_flush = true;
    c.pending_close_code = code;
    c.pending_close_reason = std::move(reason);
  }

  // Release the logical connection at flush completion, even while its socket drains.
  void report_closed(Conn &c, std::uint16_t code, const std::string &reason) {
    if (c.opened) {
      push_event_locked(make_closed_event(c.id, code, reason));
      c.opened = false;
    }
    c.http_slot_held = false;
    if (c.admission_held) {
      c.admission_held = false;
      config.admission->release(c.pool);
    }
  }

  // Tears the socket down right now: no attempt to flush or send a frame.
  // Lingering sockets have already sent FIN and released their logical connection.
  // `peer_gone`: the peer or the network ended the connection, so the host did not close first.
  void finalize_now(Conn &c, std::uint16_t code, const std::string &reason, bool peer_gone = false) {
    if (c.phase == Conn::Phase::Closed) return;
    if (!peer_gone) note_host_close(c);
    if (c.phase != Conn::Phase::Lingering) rs::socket_shutdown(c.fd, rs::ShutdownHow::Both);
    rs::socket_close(c.fd);
#ifdef RS_WS_TEST_OBSERVER
    if (linger_observer && c.phase == Conn::Phase::Lingering) {
      linger_observer->on_linger(Server::LingerEventForTest::SocketClosed);
    }
    if (send_observer) send_observer->on_socket_close();
#endif
    report_closed(c, code, reason);
    c.phase = Conn::Phase::Closed;
  }

  enum class LingerDrain { Empty, BudgetUsed, Finalized };

  // No parsing or TLS feed after our FIN. Bound work under mu so a busy peer cannot
  // starve other connections, stop(), or the deadline sweep.
  LingerDrain drain_linger(Conn &c) {
    std::uint8_t buf[65536];
    constexpr int kMaxReads = 4;
    auto read_size = sizeof(buf);
#ifdef RS_WS_TEST_OBSERVER
    if (linger_observer) read_size = std::min(read_size, linger_observer->linger_read_limit());
#endif
    for (int i = 0; i < kMaxReads; ++i) {
      const std::ptrdiff_t n = rs::socket_recv(c.fd, buf, read_size);
      if (n > 0) continue;
      if (n < 0 && (rs::last_socket_error().kind == rs::SockErr::WouldBlock)) return LingerDrain::Empty;
      finalize_now(c, c.pending_close_code, c.pending_close_reason);
      return LingerDrain::Finalized;
    }
    return LingerDrain::BudgetUsed;
  }

  // If a graceful close has fully flushed, send FIN and drain the peer. Called after every
  // read/write pass for a connection.
  void maybe_finalize(Conn &c) {
    if (!c.shutdown_after_flush || c.phase == Conn::Phase::Lingering || c.phase == Conn::Phase::Closed) return;
    if (!c.send_q.empty()) return;
    if (c.tls) {
      // CAR4: everything encrypted and sent, then close_notify, sent too, before the TCP close.
      if (c.tls_out_off < c.tls_out.size()) return;
      if (!c.tls_close_sent && !c.tls_failed) {
        c.tls_close_sent = true;
        c.tls->close_notify();
        take_ciphertext(c);
        try_flush(c);
        if (c.phase == Conn::Phase::Closed || c.tls_out_off < c.tls_out.size()) return;
      }
    }
    rs::socket_shutdown(c.fd, rs::ShutdownHow::Write);
    report_closed(c, c.pending_close_code, c.pending_close_reason);
    c.phase = Conn::Phase::Lingering;
    c.linger_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kCloseLingerMs);
#ifdef RS_WS_TEST_OBSERVER
    if (linger_observer) linger_observer->on_linger(Server::LingerEventForTest::Started);
#endif
    c.recv_buf.clear();
    drain_linger(c);
  }

  // CAR4: moves every ciphertext byte the session has into tls_out.
  void take_ciphertext(Conn &c) {
    if (c.tls_out_off == c.tls_out.size()) {
      c.tls_out.clear();
      c.tls_out_off = 0;
    }
    for (;;) {
      const std::size_t at = c.tls_out.size();
      c.tls_out.resize(at + kTlsChunk + 1024);
      const std::int64_t n = c.tls->take(c.tls_out.data() + at, kTlsChunk + 1024);
      c.tls_out.resize(at + static_cast<std::size_t>(n > 0 ? n : 0));
      if (n <= 0) return;
    }
  }

  // CAR4: a session that failed (bad record, failed handshake): its alert goes out, the queued
  // plaintext never will, and the connection closes once the alert is flushed.
  void tls_fail(Conn &c) {
    if (c.tls_failed) return;
    note_host_close(c);
    c.tls_failed = true;
    tls_stats.tls_failed++;
    c.send_q.clear();
    take_ciphertext(c);
    c.shutdown_after_flush = true;
    if (c.opened) {
      c.pending_close_code = 1006;
      c.pending_close_reason = "tls error";
    }
  }

#if SCENEWIRE_DEV_PATHS
  void trace_write(Conn &c, std::FILE *file, std::size_t n) {
    bool completed = false;
    if (c.traced_transactions) {
      auto &pending = *c.traced_transactions;
      while (!pending.empty() && pending.front().end_offset <= c.sent_bytes) {
        latency_probe::trace(file, "write", c.id, pending.front().tx, c.sent_bytes, n);
        pending.pop_front();
        completed = true;
      }
    }
    if (!completed) latency_probe::trace(file, "write", c.id, {}, c.sent_bytes, n);
  }

#endif
  // CAR4: the TLS half of try_flush. Sends pending ciphertext; when it is all on the socket,
  // encrypts the next kTlsChunk of plaintext (at most up to a segment's end) and goes on, until
  // the socket would block, both queues are empty, or this pass has encrypted kFlushSliceBytes.
  // No plaintext is written while the handshake runs (the queue is empty then: nothing is parsed
  // before the handshake completes).
  void try_flush_tls(Conn &c) {
    std::size_t budget = kFlushSliceBytes;
    for (;;) {
      while (c.tls_out_off < c.tls_out.size()) {
        const std::ptrdiff_t n = rs::socket_send(c.fd, c.tls_out.data() + c.tls_out_off, c.tls_out.size() - c.tls_out_off);
        if (n > 0) {
          c.tls_out_off += static_cast<std::size_t>(n);
#if SCENEWIRE_DEV_PATHS
          // The plaintext offset is on the socket only once its ciphertext has flushed.
          if (std::FILE *file = latency_probe::trace_file(); file && c.opened &&
              c.tls_out_off == c.tls_out.size() && c.traced_transactions &&
              !c.traced_transactions->empty() &&
              c.traced_transactions->front().end_offset <= c.sent_bytes) {
            trace_write(c, file, static_cast<std::size_t>(n));
          }
#endif
          continue;
        }
        if (n < 0 && (rs::last_socket_error().kind == rs::SockErr::WouldBlock)) return;
        finalize_now(c, 1006, "send error", /*peer_gone=*/true);
        return;
      }
      c.tls_out.clear();
      c.tls_out_off = 0;
      if (c.tls_failed || c.send_q.empty() || budget == 0 || (c.tls->state() & TlsSession::Handshaking) != 0) {
        break;
      }
      const std::size_t len = std::min({kTlsChunk, c.send_q.front_size(), budget});
      if (c.tls->write(c.send_q.front_data(), len) < 0) {
        tls_fail(c);
        continue;  // send the alert
      }
      c.send_q.consume(len);
      c.sent_bytes += len;
      budget -= len;
      take_ciphertext(c);
    }
  }

  // Sends queued bytes until the socket would block, the queue is empty, or this pass has sent
  // kFlushSliceBytes (the next poll pass goes on).
  void try_flush(Conn &c) {
    if (c.tls) try_flush_tls(c);
    else try_flush_plain(c);
    // With TLS the final plaintext chunk can be consumed while ciphertext is still queued.
    if (c.http_slot_held && !c.http_idle_order && !c.follow && !c.waiting && pending_bytes(c) == 0) {
      c.http_idle_order = ++http_write_order;
    }
  }

  // Books `n` bytes a plain (no TLS) socket took from the front of send_q.
  void consume_sent(Conn &c, std::size_t n) {
    c.send_q.consume(n);
    c.sent_bytes += static_cast<std::uint64_t>(n);
#if SCENEWIRE_DEV_PATHS
    if (std::FILE *file = latency_probe::trace_file(); file && c.opened) trace_write(c, file, n);
#endif
  }

  // The enqueuing thread's send: one nonblocking call for the frame that is alone in send_q. False
  // leaves the rest of it, or a failed send, to the I/O thread, which alone may finalize or close.
  bool send_direct(Conn &c) {
#ifdef RS_WS_TEST_OBSERVER
    if (send_observer) send_observer->on_direct_send(c.fd);
#endif
    const std::ptrdiff_t n = rs::socket_send(c.fd, c.send_q.front_data(), c.send_q.front_size());
    if (n > 0) consume_sent(c, static_cast<std::size_t>(n));
#ifdef RS_WS_TEST_OBSERVER
    if (send_observer) send_observer->on_direct_sent(c.send_q.empty());
#endif
    return c.send_q.empty();
  }

  void try_flush_plain(Conn &c) {
    std::size_t budget = kFlushSliceBytes;
    while (!c.send_q.empty() && budget > 0) {
      const std::size_t len = std::min(c.send_q.front_size(), budget);
      const std::ptrdiff_t n = rs::socket_send(c.fd, c.send_q.front_data(), len);
      if (n > 0) {
        consume_sent(c, static_cast<std::size_t>(n));
        budget -= static_cast<std::size_t>(n);
        continue;
      }
      if (n < 0 && (rs::last_socket_error().kind == rs::SockErr::WouldBlock)) return;
      finalize_now(c, 1006, "send error", /*peer_gone=*/true);
      return;
    }
  }

  // Closes the TCP connection (no WS close frame: used for both a rejected WS handshake and any
  // HTTP error that this server does not keep serving) once `resp` has flushed. `opened` stays
  // false on every path that reaches this, so finalize_now() pushes no Closed event.
  void reject(Conn &c, int status, const std::string &detail) {
    (void)detail;
    std::string resp = "HTTP/1.1 " + std::to_string(status) + " " + http_status_text(status) +
                        "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
    c.send_q.append(resp);
    c.shutdown_after_flush = true;
    c.pending_close_code = 0;  // unused: opened stays false, so no Closed event is pushed.
  }

  // Counts other open WebSocket connections (against ServerConfig::max_clients).
  // TRK1: per pool, so a track never takes a viewer's place (and the reverse).
  std::size_t count_ws_open(const Conn &exclude, AdmissionPool pool) const {
    std::size_t n = 0;
    for (const auto &entry : conns) {
      if (entry.second.id != exclude.id && entry.second.phase == Conn::Phase::Open &&
          entry.second.pool == pool) {
        ++n;
      }
    }
    return n;
  }

  // Only a GET without a slot calls this, so the requester cannot be a candidate.
  // The I/O thread finishes each parse and queues its response before the next
  // admission, even when a lookup releases mu. Partial heads stay in recv_buf.
  bool make_http_room() {
    std::size_t held = 0;
    for (const auto &entry : conns) {
      if (entry.second.http_slot_held) ++held;
    }
    if (held < config.max_http_clients) return true;

    Conn *oldest = nullptr;
    for (auto &entry : conns) {
      Conn &peer = entry.second;
      if (!peer.http_slot_held) continue;
      if (peer.phase != Conn::Phase::Handshaking || peer.shutdown_after_flush ||
          !peer.http_idle_order || peer.tls_in.partial() || !peer.recv_buf.empty() ||
          peer.follow || peer.waiting || pending_bytes(peer) != 0) continue;
      // Another socket in this poll may have a GET waiting for its read turn.
      // Leave those bytes for handle_readable, including encrypted records.
      if ((!oldest || peer.http_idle_order < oldest->http_idle_order) &&
          !rs::socket_has_unread(peer.fd)) oldest = &peer;
    }
    if (!oldest) return false;
    // Transfer the slot even if close_notify has to wait for a writable socket.
    oldest->http_slot_held = false;
    oldest->shutdown_after_flush = true;
    maybe_finalize(*oldest);
    return true;
  }

  // Sends one HTTP response on `c` that is not a 101 upgrade. `body` is empty for every status
  // this server ever answers with one (200 carries a body via the overload below; every other
  // status -- 304, 400, 404, 405, 503 -- has an empty body, Content-Length: 0 included, so a
  // client that does not special-case bodyless statuses still frames the next response on a
  // kept-alive connection correctly). Closes after flushing unless `keep_alive`.
  void send_http_status(Conn &c, int status, const std::vector<std::pair<std::string, std::string>> &headers,
                         bool keep_alive) {
    std::string resp = "HTTP/1.1 " + std::to_string(status) + " " + http_status_text(status) + "\r\n";
    for (const auto &h : headers) resp += h.first + ": " + h.second + "\r\n";
    // RFC 9110 8.6: never a Content-Length on a 204 (G7n's preflight, the only 204 sent).
    if (status != 204) resp += "Content-Length: 0\r\n";
    resp += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    resp += "\r\n";
    enqueue_raw(c, to_bytes(resp), /*bypass_limit=*/true);
    if (!keep_alive) {
      c.shutdown_after_flush = true;
      c.pending_close_code = 0;  // opened stays false on the HTTP route: no Closed event.
    }
  }

  // 200 OK with a body (render-stream.md "Out-of-band resources"). `coding` (G8kz) is the content coding
  // `body` is already in: a coded body carries Content-Encoding and the per-coding ETag. The body
  // is queued by reference (send_q holds the shared buffer until it is sent), never copied.
  void send_http_ok(Conn &c, const std::string &hash, std::shared_ptr<const rs::PageBytes> body_ref,
                    bool keep_alive, const std::vector<std::pair<std::string, std::string>> &cors,
                    Coding coding = Coding::Identity, bool no_store = false) {
    const auto &body = *body_ref;
    std::string resp = "HTTP/1.1 200 OK\r\n";
    // G8ku (render-stream.md "Texture payload"): a KTX2 body is `image/ktx2` (and never coded: only
    // GRT1 bodies are, ServedResources::lookup_coded); every other payload stays octet-stream.
    static const std::uint8_t kKtx2[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32,
                                           0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
    const bool ktx2 = coding == Coding::Identity && body.size() >= sizeof(kKtx2) &&
                      std::equal(kKtx2, kKtx2 + sizeof(kKtx2), body.begin());
    resp += ktx2 ? "Content-Type: image/ktx2\r\n" : "Content-Type: application/octet-stream\r\n";
    if (coding != Coding::Identity) resp += std::string("Content-Encoding: ") + coding_token(coding) + "\r\n";
    resp += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    resp += no_store ? "Cache-Control: no-store\r\n" : "Cache-Control: private, max-age=31536000, immutable\r\n";
    resp += "ETag: " + etag_for(hash, coding) + "\r\n";
    if (!config.codings.empty()) resp += "Vary: Accept-Encoding\r\n";
    for (const auto &h : cors) resp += h.first + ": " + h.second + "\r\n";
    resp += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    resp += "\r\n";
    // As enqueue_raw(..., bypass_limit=true): never refused, counted in max_queued_bytes_seen.
    c.send_q.append(resp);
    c.send_q.append(std::move(body_ref));
    c.max_queued_bytes_seen = std::max(c.max_queued_bytes_seen, pending_bytes(c));
    if (!keep_alive) {
      c.shutdown_after_flush = true;
      c.pending_close_code = 0;
    }
  }

  // 200 OK for a coded body still being made: the same headers as send_http_ok with
  // `Transfer-Encoding: chunked` for the unknown length. The body follows as pump_follow() queues
  // the stream's chunks, each by reference (never copied, never shifted: SendQueue).
  void start_follow(Conn &c, const std::string &hash, const ResourceBody &found, bool keep_alive,
                    const std::vector<std::pair<std::string, std::string>> &cors, Event event) {
    std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n";
    resp += std::string("Content-Encoding: ") + coding_token(found.coding) + "\r\n";
    resp += "Transfer-Encoding: chunked\r\n";
    resp += "Cache-Control: private, max-age=31536000, immutable\r\n";
    resp += "ETag: " + etag_for(hash, found.coding) + "\r\n";
    if (!config.codings.empty()) resp += "Vary: Accept-Encoding\r\n";
    for (const auto &h : cors) resp += h.first + ": " + h.second + "\r\n";
    resp += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    resp += "\r\n";
    c.send_q.append(resp);
    c.follow = found.stream;
    c.follow_next = 0;
    c.follow_bytes = 0;
    c.follow_keep_alive = keep_alive;
    c.follow_corrupt = config.corrupt_coded_body;
    c.follow_event = std::move(event);
    // Subscribed before the first read: a chunk appended between the two is in the read, and one
    // appended after it wakes this thread.
    c.follow->subscribe(io_waker);
    pump_follow(c);
  }

  // Queues the chunks the followed stream has gained since the last pass, and ends the response
  // when the stream has ended: the last chunk on Done; on Failed the body is cut short and the
  // connection closes once what was queued has flushed (a client sees an incomplete body).
  void pump_follow(Conn &c) {
    if (c.follow == nullptr || c.phase == Conn::Phase::Closed) return;
    std::vector<rs::BodyStream::Chunk> fresh;
    const rs::BodyStream::State state = c.follow->read(c.follow_next, &fresh);
    for (rs::BodyStream::Chunk &chunk : fresh) {
      if (c.follow_corrupt && c.follow_next == 0 && chunk->size() > 10) {
        // corrupt-coded-body: one byte flipped inside the deflate data (past the gzip header).
        rs::PageBytes sabotaged = *chunk;
        sabotaged[10 + (sabotaged.size() - 10) / 2] ^= 0x5a;
        chunk = std::make_shared<const rs::PageBytes>(std::move(sabotaged));
      }
      char size_line[24];
      const int n = std::snprintf(size_line, sizeof size_line, "%zx\r\n", chunk->size());
      c.send_q.append(reinterpret_cast<const std::uint8_t *>(size_line), static_cast<std::size_t>(n));
      c.follow_bytes += chunk->size();
      c.send_q.append(std::move(chunk));
      c.send_q.append(reinterpret_cast<const std::uint8_t *>("\r\n"), 2);
      ++c.follow_next;
    }
    if (!fresh.empty()) c.max_queued_bytes_seen = std::max(c.max_queued_bytes_seen, pending_bytes(c));
    if (state == rs::BodyStream::State::Open) return;
    const bool ok = state == rs::BodyStream::State::Done;
    if (ok) c.send_q.append(reinterpret_cast<const std::uint8_t *>("0\r\n\r\n"), 5);
    Event event = std::move(c.follow_event);
    event.coded_bytes = c.follow_bytes;
    push_event_locked(std::move(event));
    c.follow.reset();
    if (!ok || !c.follow_keep_alive) {
      c.shutdown_after_flush = true;
      c.pending_close_code = 0;  // opened stays false on the HTTP route: no Closed event.
      return;
    }
    if (c.phase == Conn::Phase::Handshaking && !c.recv_buf.empty()) try_request(c);
  }

  // The quoted strong validator of one representation: `"<hash>"` for identity, `"<hash>-zstd"`
  // or `"<hash>-gzip"` per coding (RFC 9110 8.8.3.3: validators differ by content coding).
  static std::string etag_for(const std::string &hash, Coding coding) {
    return coding == Coding::Identity ? "\"" + hash + "\""
                                      : "\"" + hash + "-" + coding_token(coding) + "\"";
  }

  // 304 Not Modified: the same cache headers as 200, no body. `etag` is the
  // validator the client matched.
  void send_http_not_modified(Conn &c, const std::string &etag, bool keep_alive,
                              const std::vector<std::pair<std::string, std::string>> &cors) {
    std::vector<std::pair<std::string, std::string>> extra = {
        {"Cache-Control", "private, max-age=31536000, immutable"}, {"ETag", etag}};
    if (!config.codings.empty()) extra.emplace_back("Vary", "Accept-Encoding");
    send_http_status(c, 304, with(cors, std::move(extra)), keep_alive);
  }

  // `extra` followed by `cors` (G7n: the CORS headers go last on every response).
  static std::vector<std::pair<std::string, std::string>> with(
      const std::vector<std::pair<std::string, std::string>> &cors,
      std::vector<std::pair<std::string, std::string>> extra) {
    extra.insert(extra.end(), cors.begin(), cors.end());
    return extra;
  }

  // true when `origin` (non-empty) may use this listener.
  bool origin_allowed(const std::string &origin) const {
    return !config.enforce_origins || contains(config.allowed_origins, origin);
  }

  // G7n: the headers every resource-route response to an allowed `origin` adds (none without an
  // Origin; under no-cors, only Vary).
  std::vector<std::pair<std::string, std::string>> cors_headers(const std::string &origin) const {
    if (origin.empty()) return {};
    if (!config.cors_headers) return {{"Vary", "Origin"}};
    return {{"Access-Control-Allow-Origin", origin}, {"Vary", "Origin"}};
  }

  // Looks up the body of a GET and answers it, or leaves it waiting for a payload being made. `mu` is
  // released around the lookup: an identity reader's inflate must not hold the frame callback's sends.
  // Only this thread erases a Conn, so `c` stays valid; a close begun meanwhile drops the answer.
  void answer_resource(Conn &c, Conn::Waiting get) {
    mu.unlock();
    ResourceBody found = get.resume ? get.resume() : resource_source->lookup_body(get.hash, get.coding);
    mu.lock();
    if (c.phase == Conn::Phase::Closed) {
      return;
    }
    if (found.pending != nullptr) {
      get.pending = found.pending;
      get.resume = std::move(found.resume);
      c.waiting = std::make_unique<Conn::Waiting>(std::move(get));
      c.waiting->pending->subscribe(io_waker);
      // It may have ended before the subscription, and then nothing wakes this thread.
      if (c.waiting->pending->state() != rs::BodyStream::State::Open) io_waker->wake();
      return;
    }
    Event event = std::move(get.event);
    if (found.stream != nullptr) {
      // The coded body is still being made (rs_payload_rest.h "Sibling coding"): follow it.
      event.http_status = 200;
      event.bytes = found.identity_bytes;
      event.coding = coding_token(found.coding);
      start_follow(c, get.hash, found, get.keep_alive, get.cors, std::move(event));
      return;
    }
    if (found.bytes == nullptr) {
      // Retired since contains(), or a payload that could not be made, which a client may ask for again.
      event.http_status = found.unavailable ? 503 : 404;
      send_http_status(c, event.http_status, get.cors, get.keep_alive);
      push_event_locked(std::move(event));
      return;
    }
    const Coding used = found.coding;
    std::shared_ptr<const rs::PageBytes> body = found.bytes;
    if (used != Coding::Identity && config.corrupt_coded_body && !body->empty()) {
      rs::PageBytes sabotaged = *body;
      sabotaged[sabotaged.size() / 2] ^= 0x5a;
      body = std::make_shared<const rs::PageBytes>(std::move(sabotaged));
    }
    const std::uint64_t coded_bytes = body->size();
    send_http_ok(c, get.hash, std::move(body), get.keep_alive, get.cors, used, get.no_store);
    event.http_status = 200;
    event.bytes = found.identity_bytes;
    event.coding = coding_token(used);
    event.coded_bytes = coded_bytes;
    push_event_locked(std::move(event));
  }

  // Answers a waiting GET whose payload's job has ended, then the requests queued behind it.
  void pump_waiting(Conn &c) {
    if (c.waiting == nullptr || c.phase == Conn::Phase::Closed ||
        c.waiting->pending->state() == rs::BodyStream::State::Open) {
      return;
    }
    Conn::Waiting get = std::move(*c.waiting);
    c.waiting.reset();
    answer_resource(c, std::move(get));
    if (c.waiting == nullptr && c.follow == nullptr && !c.shutdown_after_flush &&
        c.phase == Conn::Phase::Handshaking && !c.recv_buf.empty()) {
      try_request(c);
    }
  }

  // Handles one resource GET (render-stream.md "Out-of-band resources"). The
  // path has already been confirmed to start with config.resource_prefix.
  void dispatch_resource_get(Conn &c, const ParsedRequest &req) {
    // A TLS control record can make the socket readable without starting a request.
    // Reset the response order only once we have an actual request to answer.
    c.http_idle_order = 0;
    const bool keep_alive = !request_wants_close(req);
    // Extracted before the method check so even a non-GET request's HttpGet event (below) names
    // the hash it attempted -- useful evidence (Q3's hook log) for a misbehaving client.
    const std::string hash = req.path.substr(config.resource_prefix.size());
    const std::string origin = header_value(req, "origin");

    // a foreign Origin is refused before anything else is looked at.
    if (!origin.empty() && !origin_allowed(origin)) {
      send_http_status(c, 403, {}, keep_alive);
      push_event_locked(make_origin_rejected_event(c.id, req, "resource", hash));
      return;
    }
    const std::vector<std::pair<std::string, std::string>> cors = cors_headers(origin);
    // G7n: a CORS preflight. Answered for any hash (servable, unknown or malformed alike) and
    // never bearer-checked: a browser sends no credentials on a preflight.
    if (req.method == "OPTIONS" && !origin.empty()) {
      std::vector<std::pair<std::string, std::string>> headers;
      if (config.cors_headers) {
        headers = {{"Access-Control-Allow-Origin", origin},
                   {"Access-Control-Allow-Methods", "GET"},
                   {"Access-Control-Allow-Headers", "authorization"},
                   {"Access-Control-Max-Age", "7200"}};
      }
      headers.emplace_back("Vary", "Origin");
      send_http_status(c, 204, headers, keep_alive);
      push_event_locked(make_http_get_event(c.id, hash, 204, 0, req));
      return;
    }

    if (req.method != "GET") {
      send_http_status(c, 405, with(cors, {{"Allow", "GET"}}), /*keep_alive=*/false);
      push_event_locked(make_http_get_event(c.id, hash, 405, 0, req));
      return;
    }
    if (!is_sha256_hex(hash)) {
      send_http_status(c, 400, cors, /*keep_alive=*/false);
      push_event_locked(make_http_get_event(c.id, hash, 400, 0, req));
      return;
    }
    if (!bearer_ok(req, config.auth_token)) {
      // G2e: a well-formed request, just not an authorized one. Honours keep_alive like the 404
      // case below (an identity failure, not a broken connection) -- never the token itself.
      send_http_status(c, 401, cors, keep_alive);
      push_event_locked(make_http_get_event(c.id, hash, 401, 0, req));
      return;
    }
    if (!c.http_slot_held) {
      if (!make_http_room()) {
        send_http_status(c, 503, with(cors, {{"Retry-After", "1"}}), /*keep_alive=*/false);
        push_event_locked(make_http_get_event(c.id, hash, 503, 0, req));
        return;
      }
      c.http_slot_held = true;
    }

    // TDR: existence and the validators first, so neither a 404 nor a 304 touches a body (an
    // identity revalidation of a body coded at rest would otherwise inflate it for nothing).
    if (resource_source == nullptr || !resource_source->contains(hash)) {
      send_http_status(c, 404, cors, keep_alive);
      push_event_locked(make_http_get_event(c.id, hash, 404, 0, req));
      return;
    }
    const Coding coding = negotiate_coding(header_value(req, "accept-encoding"), config.codings);
    // If-None-Match: any validator of this hash (identity or either coding) matches, and the 304
    // carries the one that matched.
    const bool no_store = resource_source->no_store(hash);
    for (const std::string &candidate : split_commas(no_store ? std::string() : header_value(req, "if-none-match"))) {
      const std::string tag = unquote(candidate);
      if (tag == hash || (!config.codings.empty() && (tag == hash + "-zstd" || tag == hash + "-gzip"))) {
        send_http_not_modified(c, "\"" + tag + "\"", keep_alive, cors);
        push_event_locked(make_http_get_event(c.id, hash, 304, 0, req));
        return;
      }
    }
    // TDR: the body as stored when the request takes its coding, else the identity (inflated by
    // the source when it is held coded). Never compressed here.
    Conn::Waiting get;
    get.hash = hash;
    get.coding = coding;
    get.keep_alive = keep_alive;
    get.no_store = no_store;
    get.cors = cors;
    get.event = make_http_get_event(c.id, hash, 200, 0, req);
    answer_resource(c, std::move(get));
  }

  void dispatch_ws_upgrade(Conn &c, const ParsedRequest &req) {
    const std::string origin = header_value(req, "origin");
    // a foreign Origin is refused before anything else is looked at --
    // the allowlist is the defence against any web page in the operator's browser opening this
    // socket. An allowed origin's upgrade is otherwise unchanged.
    if (!origin.empty() && !origin_allowed(origin)) {
      push_event_locked(make_origin_rejected_event(c.id, req, "upgrade", std::string()));
      reject(c, 403, "origin not allowed");
      return;
    }
    if (req.method != "GET") {
      reject(c, 400, "expected GET");
      return;
    }
    // the track subprotocols are matched after every view one, so a
    // client offering both gets the view subprotocol; with none configured the list is today's.
    const bool tracks_on = !config.track_subprotocols.empty();
    std::vector<std::string> with_tracks;
    if (tracks_on) {
      with_tracks = config.subprotocols;
      with_tracks.insert(with_tracks.end(), config.track_subprotocols.begin(),
                         config.track_subprotocols.end());
    }
    const UpgradeHeaders up = check_upgrade_headers(req, tracks_on ? with_tracks : config.subprotocols);
    const bool is_track = tracks_on && up.protocol_ok && contains(config.track_subprotocols, up.subprotocol);
    const AdmissionPool pool = is_track ? AdmissionPool::Track : AdmissionPool::View;
    if (!up.has_upgrade_websocket || !up.has_connection_upgrade || !up.version13 || up.key.empty()) {
      reject(c, 400, "malformed upgrade request");
      return;
    }
    if (!up.protocol_ok) {
      reject(c, 400, "missing subprotocol");
      return;
    }
    // G7n: a subprotocol whose token travels in its hello (render-stream/7) is not bearer-checked
    // here; the layer above checks the hello.
    // TRK1: nor is a track subprotocol (its credential travels in track-hello).
    if (!is_track && !contains(config.hello_token_subprotocols, up.subprotocol) &&
        !bearer_ok(req, config.auth_token)) {
      // G2e: 401, never a close code. reject() always
      // closes the TCP connection after flushing, which is fine here: an upgrade attempt is not a
      // request stream a client needs to keep open across a retry.
      push_event_locked(make_auth_rejected_event(c.id));
      reject(c, 401, "bad bearer token");
      return;
    }
    if (config.admission != nullptr) {
      // the slot is shared with every other carrier.
      if (!config.admission->admit(pool)) {
        reject(c, 503, "max_clients");
        return;
      }
      c.admission_held = true;
      c.pool = pool;
    } else if (count_ws_open(c, pool) >= (is_track ? config.max_tracks : config.max_clients)) {
      reject(c, 503, "max_clients");
      return;
    }

    const std::string accept_key = compute_accept_key(up.key);
    const std::string resp = "HTTP/1.1 101 Switching Protocols\r\n"
                              "Upgrade: websocket\r\n"
                              "Connection: Upgrade\r\n"
                              "Sec-WebSocket-Accept: " +
                              accept_key + "\r\n" + "Sec-WebSocket-Protocol: " + up.subprotocol + "\r\n\r\n";
    c.send_q.append(resp);
    c.http_slot_held = false;  // An upgrade can follow a resource GET on this socket.
    c.phase = Conn::Phase::Open;
    c.opened = true;
    c.pool = pool;
    push_event_locked(make_opened_event(c.id, up.subprotocol, origin));
    if (!c.recv_buf.empty()) process_frames(c);
  }

  // Parses and routes one request head. A connection stays in Phase::Handshaking across any
  // number of HTTP requests (handle_readable() calls this again for each); a WebSocket upgrade
  // leaves it via dispatch_ws_upgrade(), after which this is never called again for `c`.
  void try_request(Conn &c) {
    static const std::string kTerminator = "\r\n\r\n";
    if (c.follow != nullptr || c.waiting != nullptr) {
      // A response is still streaming or waiting: the next request waits in recv_buf (HTTP/1.1 order), up
      // to the head limit; a peer that keeps sending past that is dropped.
      if (c.recv_buf.size() > 65536) finalize_now(c, 1006, "request flood while streaming");
      return;
    }
    // Ignore complete empty lines between keep-alive requests. A lone CR or
    // any part of a request line must remain buffered and protect the slot.
    if (c.http_slot_held) {
      auto start = c.recv_buf.begin();
      while (c.recv_buf.end() - start >= 2 && start[0] == '\r' && start[1] == '\n') start += 2;
      c.recv_buf.erase(c.recv_buf.begin(), start);
    }
    const auto pos = std::search(c.recv_buf.begin(), c.recv_buf.end(), kTerminator.begin(), kTerminator.end());
    if (pos == c.recv_buf.end()) {
      if (c.recv_buf.size() > 8192) reject(c, 400, "headers too large");
      return;
    }
    const std::size_t head_len = static_cast<std::size_t>(pos - c.recv_buf.begin());
    const std::string head(c.recv_buf.begin(), c.recv_buf.begin() + static_cast<std::ptrdiff_t>(head_len));
    const std::size_t consumed = head_len + kTerminator.size();
    std::vector<std::uint8_t> leftover(c.recv_buf.begin() + static_cast<std::ptrdiff_t>(consumed), c.recv_buf.end());
    c.recv_buf = std::move(leftover);

    const ParsedRequest req = parse_request_head(head);
    if (!req.parsed || !req.version_ok) {
      reject(c, 400, "malformed request line");
      return;
    }

    if (req.path == config.path) {
      dispatch_ws_upgrade(c, req);
    } else if (req.path.rfind(config.resource_prefix, 0) == 0) {
      dispatch_resource_get(c, req);
    } else {
      reject(c, 404, "unknown path");
      return;
    }

    // Non-pipelined, but a test client (or a real one racing ahead of this server's response) may
    // still have put the next request's bytes in the same read. Keep parsing while this
    // connection stays an HTTP one (never Open: a WebSocket upgrade already returned above) and
    // isn't closing.
    if (!c.shutdown_after_flush && c.phase == Conn::Phase::Handshaking && !c.recv_buf.empty() &&
        c.follow == nullptr && c.waiting == nullptr) {
      try_request(c);
    }
  }

  void process_frames(Conn &c) {
    for (;;) {
      if (c.shutdown_after_flush) return;
      FrameHeader hdr;
      std::size_t consumed = 0;
      const ParseStatus st = parse_frame_header(c.recv_buf, &hdr, &consumed);
      if (st == ParseStatus::Incomplete) return;
      if (st == ParseStatus::ProtocolError) {
        begin_close(c, 1002, "protocol error");
        return;
      }
      if (hdr.opcode == 0x2) {  // binary inbound is not accepted (Q2 "Protocol subset").
        begin_close(c, 1003, "binary not accepted");
        return;
      }
      if (hdr.opcode == 0x1 && hdr.payload_len > config.max_inbound_text) {
        begin_close(c, 1009, "message too big");
        return;
      }
      if (!hdr.fin) {
        begin_close(c, 1002, "fragmentation not supported");
        return;
      }
      if (hdr.opcode != 0x1 && hdr.opcode != 0x8 && hdr.opcode != 0x9 && hdr.opcode != 0xA) {
        begin_close(c, 1002, "unsupported opcode");
        return;
      }
      const std::size_t total = consumed + hdr.payload_len;
      if (c.recv_buf.size() < total) return;  // wait for the rest of the payload.

      std::vector<std::uint8_t> payload(c.recv_buf.begin() + static_cast<std::ptrdiff_t>(consumed),
                                         c.recv_buf.begin() + static_cast<std::ptrdiff_t>(total));
      for (std::size_t i = 0; i < payload.size(); ++i) payload[i] ^= hdr.mask[i % 4];
      c.recv_buf.erase(c.recv_buf.begin(), c.recv_buf.begin() + static_cast<std::ptrdiff_t>(total));

      switch (hdr.opcode) {
        case 0x1: {
          c.received_text++;
          push_event_locked(make_text_event(c.id, std::string(payload.begin(), payload.end())));
          break;
        }
        case 0x9: {
          enqueue_raw(c, encode_frame(0xA, payload), /*bypass_limit=*/true);
          break;
        }
        case 0xA: {
          break;  // pong ignored.
        }
        case 0x8: {
          std::uint16_t code = 1000;
          std::string reason;
          if (payload.size() >= 2) {
            code = static_cast<std::uint16_t>((static_cast<std::uint16_t>(payload[0]) << 8) | payload[1]);
            reason.assign(payload.begin() + 2, payload.end());
          }
          begin_close(c, code, reason, /*peer_first=*/true);
          return;
        }
        default:
          break;
      }
    }
  }

  // CAR4 (D12): the first byte decides a connection when TLS is configured. False when the
  // connection was refused (tls-required) or could not get a session.
  bool sniff(Conn &c, std::uint8_t first) {
    c.sniffed = true;
    if (first == 0x16) {  // a TLS handshake record (ClientHello)
      std::string error;
      c.tls = config.tls->new_session(&error);
      if (!c.tls) {
        finalize_now(c, 1006, "tls session: " + error);
        return false;
      }
      tls_stats.tls_connections++;
      return true;
    }
    if (c.peer_loopback) {
      tls_stats.plaintext_loopback++;
      return true;
    }
    if (config.lan_plaintext) {  // GRC_LIVE_LAN_PLAINTEXT=allow: plain ws/http for LAN pages too
      tls_stats.plaintext_lan++;
      return true;
    }
    // Plaintext off loopback while a certificate is configured: refused, typed, then closed.
    tls_stats.tls_required++;
    static const std::string kRefusal =
        "HTTP/1.1 403 Forbidden\r\nConnection: close\r\nContent-Type: text/plain\r\n"
        "Content-Length: 13\r\n\r\ntls-required\n";
    c.send_q.append(kRefusal);
    c.shutdown_after_flush = true;
    c.pending_close_code = 0;  // never opened: no Closed event
    return false;
  }

  // CAR4: ciphertext in, plaintext appended to recv_buf. False when the session failed.
  bool tls_ingest(Conn &c, const std::uint8_t *data, std::size_t len) {
    if (c.phase == Conn::Phase::Handshaking) c.tls_in.consume(data, len);
    std::uint8_t plain[16384];
    std::size_t off = 0;
    for (;;) {
      bool moved = false;
      if (off < len) {
        const std::int64_t k = c.tls->feed(data + off, len - off);
        if (k < 0) {
          tls_fail(c);
          return false;
        }
        off += static_cast<std::size_t>(k);
        moved = k > 0;
      }
      for (;;) {
        const std::int64_t r = c.tls->read(plain, sizeof plain);
        if (r < 0) {
          tls_fail(c);
          return false;
        }
        if (r == 0) break;
        c.recv_buf.insert(c.recv_buf.end(), plain, plain + r);
        moved = true;
      }
      if (off >= len) break;
      if (!moved) {  // the session took nothing and gave nothing: cannot progress
        c.tls->close_notify();
        tls_fail(c);
        return false;
      }
    }
    if ((c.tls->state() & TlsSession::Failed) != 0) {
      tls_fail(c);
      return false;
    }
    if (!c.tls_handshake_counted && (c.tls->state() & TlsSession::Handshaking) == 0) {
      c.tls_handshake_counted = true;
      tls_stats.handshakes++;
    }
    return true;
  }

  void handle_readable(Conn &c) {
    if (c.shutdown_after_flush) return;
    std::uint8_t buf[65536];
    const std::ptrdiff_t n = rs::socket_recv(c.fd, buf, sizeof(buf));
    if (n == 0) {
      finalize_now(c, 1006, "peer closed", /*peer_gone=*/true);
      return;
    }
    if (n < 0) {
      if (rs::last_socket_error().kind == rs::SockErr::WouldBlock) return;
      finalize_now(c, 1006, "recv error", /*peer_gone=*/true);
      return;
    }
    if (config.tls != nullptr && !c.sniffed && !sniff(c, buf[0])) return;
    if (c.tls) {
      const bool ok = tls_ingest(c, buf, static_cast<std::size_t>(n));
      if (ok) {
        if (c.phase == Conn::Phase::Handshaking && !c.recv_buf.empty()) {
          try_request(c);
        } else if (c.phase == Conn::Phase::Open) {
          process_frames(c);
        }
        if (c.phase != Conn::Phase::Closed && !c.shutdown_after_flush &&
            (c.tls->state() & TlsSession::PeerClosed) != 0) {
          finalize_now(c, 1006, "peer closed", /*peer_gone=*/true);  // TLS close_notify
          return;
        }
      }
      // Handshake replies, responses and the alert of a failed session go out now.
      if (c.phase != Conn::Phase::Closed) take_ciphertext(c);
      if (c.phase != Conn::Phase::Closed) try_flush(c);
      return;
    }
    c.recv_buf.insert(c.recv_buf.end(), buf, buf + n);
    if (c.phase == Conn::Phase::Handshaking) {
      try_request(c);
    } else if (c.phase == Conn::Phase::Open) {
      process_frames(c);
    }
  }

  // Accepts every pending connection without classifying it: a new socket might become a
  // WebSocket upgrade or a resource GET, and max_clients / max_http_clients are independent
  // limits on those two roles (Q4 "coexisting with a live WebSocket on the same port"), so
  // neither can be enforced before the first request's path is known. try_request() enforces
  // both once it is.
  void accept_loop() {
    for (;;) {
      rs::IpAddress addr;
      const auto fd = rs::tcp_accept(listen_fd, &addr);
      if (fd == rs::kInvalidSocket) break;  // Would block or transient error: end this pass.
      // Every send runs under `mu`, so a socket that could block would hold up the caller's thread too.
      if (!rs::set_nonblocking(fd)) {
        rs::socket_close(fd);
        continue;
      }
      rs::set_tcp_nodelay(fd);

      if (next_id == 0) {  // Exhaustion is permanent; never wrap onto an earlier connection.
        rs::socket_close(fd);
        continue;
      }
      Conn c;
      c.fd = fd;
      c.id = next_id++;
      c.peer_loopback = peer_is_loopback(addr);
#ifdef RS_WS_TEST_OBSERVER
      if (linger_observer) linger_observer->on_accept(fd);
#endif
      conns.emplace(c.id, std::move(c));
    }
  }

  void io_loop() {
    bool deadline_set = false;
    std::chrono::steady_clock::time_point deadline{};
    rs::set_current_thread_name("rs-ws-io");

    for (;;) {
      const bool stopping = stop_requested.load();
      if (stopping && !deadline_set) {
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(flush_timeout_ms);
        deadline_set = true;
      }
      {
        std::lock_guard<std::mutex> lock(mu);
        if (stopping && conns.empty()) break;
      }
      if (stopping && std::chrono::steady_clock::now() >= deadline) {
        std::lock_guard<std::mutex> lock(mu);
        for (auto &entry : conns) finalize_now(entry.second, 1006, "shutdown-flush-timeout");
        conns.clear();
        break;
      }

      struct PollEntry {
        rs::SocketHandle fd;
        std::uint32_t id;
        bool is_listener;
        bool is_wake;
      };
      std::vector<rs::PollEntry> fds;
      std::vector<PollEntry> entries;
      {
        std::lock_guard<std::mutex> lock(mu);
        // Chunks appended to followed streams since the last pass (their producer woke this
        // thread): queued here, after the wake was drained and re-armed, so none is missed.
        // Only this thread inserts or erases a Conn, so the walk survives pump_follow's
        // try_request (which releases `mu` around a lookup).
        for (auto &entry : conns) {
          if (entry.second.follow == nullptr && entry.second.waiting == nullptr) continue;
          pump_follow(entry.second);
          pump_waiting(entry.second);
          // A response cut short with nothing left to send has no write pass to close it.
          maybe_finalize(entry.second);
        }
        if (!stopping) {
          fds.push_back({listen_fd, rs::kPollIn, 0});
          entries.push_back({listen_fd, 0, true, false});
        }
        fds.push_back({wake_pair.poll_handle, rs::kPollIn, 0});
        entries.push_back({wake_pair.poll_handle, 0, false, true});
        for (auto &entry : conns) {
          short want = rs::kPollIn;
          if (entry.second.phase != Conn::Phase::Lingering && pending_bytes(entry.second) > 0) want |= rs::kPollOut;
          fds.push_back({entry.second.fd, want, 0});
          entries.push_back({entry.second.fd, entry.first, false, false});
        }
      }

      const int n = rs::poll_sockets(fds.data(), fds.size(), 50);
      if (n < 0) {
        if (rs::last_socket_error().kind == rs::SockErr::Interrupted) continue;
        break;
      }

      for (std::size_t i = 0; i < fds.size(); ++i) {
        if (fds[i].revents == 0) continue;
        if (entries[i].is_wake) {
          // Drain first, then re-arm: clearing first would let this drain swallow the byte of a
          // wake() that set the flag after the clear, leaving the flag set with nothing in the
          // pipe (the next message would then wait for poll's 50 ms timeout).
          rs::wake_drain(wake_pair);
          wake_pending.store(false, std::memory_order_release);
          continue;
        }
        if (entries[i].is_listener) {
          if (fds[i].revents & rs::kPollIn) {
            std::lock_guard<std::mutex> lock(mu);
            accept_loop();
          }
          continue;
        }
        std::lock_guard<std::mutex> lock(mu);
        auto it = conns.find(entries[i].id);
        if (it == conns.end()) continue;
        Conn &c = it->second;
        if (c.phase == Conn::Phase::Lingering) {
          if (fds[i].revents & (rs::kPollErr | rs::kPollNval)) {
            finalize_now(c, 1006, "connection reset");
          } else {
            // If the budget is used up, rs::kPollHup will fire again next pass. Closing
            // before the queued tail drains would reset the peer's final response.
            const auto drained = drain_linger(c);
#ifdef RS_WS_TEST_OBSERVER
            // Observe budget exhaustion during polling, before the deadline sweep.
            if (linger_observer && drained == LingerDrain::BudgetUsed) {
              linger_observer->on_linger(Server::LingerEventForTest::BudgetUsed);
            }
#endif
            if ((fds[i].revents & rs::kPollHup) && drained == LingerDrain::Empty) {
              finalize_now(c, c.pending_close_code, c.pending_close_reason);
            }
          }
        } else if (fds[i].revents & (rs::kPollHup | rs::kPollErr | rs::kPollNval)) {
          finalize_now(c, 1006, "connection reset", /*peer_gone=*/true);
        } else {
          if (fds[i].revents & rs::kPollOut) try_flush(c);
          if (c.phase != Conn::Phase::Closed && (fds[i].revents & rs::kPollIn)) handle_readable(c);
          maybe_finalize(c);
        }
        if (c.phase == Conn::Phase::Closed) conns.erase(it);
      }
      // Poll timeouts also reach this sweep: an idle peer need not send another byte.
      std::lock_guard<std::mutex> lock(mu);
      const auto now = std::chrono::steady_clock::now();
      for (auto it = conns.begin(); it != conns.end();) {
        Conn &c = it->second;
        if (c.phase == Conn::Phase::Lingering && now >= c.linger_deadline) {
          // One final bounded drain; the deadline is a hard teardown bound even
          // when a peer continues to fill the receive queue.
          drain_linger(c);
          finalize_now(c, c.pending_close_code, c.pending_close_reason);
        }
        if (c.phase == Conn::Phase::Closed) it = conns.erase(it);
        else ++it;
      }
    }

    std::lock_guard<std::mutex> lock(mu);
    for (auto &entry : conns) finalize_now(entry.second, 1006, "server-stopped");
    conns.clear();
  }

  bool enqueue_message(std::uint32_t id, std::vector<std::uint8_t> frame) {
    bool ok;
    bool sent = false;  // the whole frame is on the socket: the I/O thread has nothing to do
    {
      std::lock_guard<std::mutex> lock(mu);
      auto it = conns.find(id);
      // Judged before the append: a frame behind anything queued is the I/O thread's.
      const bool direct = it != conns.end() && !it->second.tls && !it->second.follow && !it->second.waiting &&
                          it->second.send_q.empty() && frame.size() <= kDirectSendMaxBytes;
      if (it == conns.end() || it->second.phase != Conn::Phase::Open || it->second.shutdown_after_flush) {
        ok = false;
      } else if (enqueue_raw(it->second, std::move(frame), /*bypass_limit=*/false)) {
        Conn &c = it->second;
        ++c.sent_messages;
#if SCENEWIRE_DEV_PATHS
        if (std::FILE *file = latency_probe::trace_file()) {
          const std::uint64_t end_offset = c.sent_bytes + c.send_q.size();
          const auto tx = latency_probe::sending;
          if (tx.seq != 0) {
            if (!c.traced_transactions) {
              c.traced_transactions = std::make_unique<std::deque<TracedTransaction>>();
            }
            c.traced_transactions->push_back({end_offset, tx});
          }
          latency_probe::trace(file, "enqueue", id, tx, end_offset, c.sent_messages);
        }
#endif
        if (direct) sent = send_direct(c);
        ok = true;
      } else {
        begin_close(it->second, 1008, "queued bytes exceeded");
        ok = false;
      }
    }
    if (!sent) wake();
    return ok;
  }
};

// ---------------------------------------------------------------------------
// Public API.
// ---------------------------------------------------------------------------

Server::Server() : Server(rs::kListenerWinBind) {}

Server::Server(rs::WinBind win_bind) : impl_(std::make_unique<Impl>()) {
  impl_->win_bind = win_bind;
}

#ifdef RS_WS_TEST_OBSERVER
Server::Server(LingerObserverForTest *observer) : Server() {
  impl_->linger_observer = observer;
}

void Server::set_send_observer_for_test(SendObserverForTest *observer) {
  impl_->send_observer = observer;
}
#endif

Server::~Server() {
  if (!impl_) return;
  if (impl_->running.load()) stop(0);
  if (impl_->listen_fd != rs::kInvalidSocket) rs::socket_close(impl_->listen_fd);
  rs::wake_close(&impl_->wake_pair);
  if (impl_->net_initialized) rs::net_release();
}

bool Server::start(const ServerConfig &config, ResourceSource *source, std::string *error) {
  if (impl_->running.load()) {
    if (error) *error = "already started";
    return false;
  }

  rs::IpAddress addr;
  if (config.host == "127.0.0.1") {
    addr = rs::loopback_address(rs::AddrFamily::IPv4);
  } else if (config.host == "::1") {
    addr = rs::loopback_address(rs::AddrFamily::IPv6);
  } else if (!config.allow_non_loopback ||
             (!rs::parse_ip_literal(config.host, rs::AddrFamily::IPv4, &addr) &&
              !rs::parse_ip_literal(config.host, rs::AddrFamily::IPv6, &addr))) {
    if (error) *error = "non-loopback";
    return false;
  }
  if (!impl_->net_initialized) {
    if (!rs::net_init(error)) return false;
    impl_->net_initialized = true;
  }
  rs::SocketHandle fd = rs::kInvalidSocket;
  std::uint16_t bound_port = 0;
  if (!rs::tcp_listen(addr, config.port, 16, impl_->win_bind, &fd, &bound_port, error)) return false;
  rs::Wake wake_pair;
  if (!rs::wake_open(&wake_pair, error)) {
    rs::socket_close(fd);
    return false;
  }

  impl_->config = config;
  impl_->resource_source = source;
  impl_->io_waker = std::make_shared<Impl::IoWaker>();
  impl_->io_waker->impl = impl_.get();
  impl_->listen_fd = fd;
  impl_->wake_pair = wake_pair;
  impl_->bound_port = bound_port;
  impl_->stop_requested.store(false);
  impl_->running.store(true);
  impl_->io_thread = std::thread([this] { impl_->io_loop(); });
  return true;
}

std::uint16_t Server::port() const { return impl_->bound_port; }

std::vector<Event> Server::take_events() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  std::vector<Event> out;
  std::swap(out, impl_->events);
  // Text in this batch may predate the close. Keep the decision available
  // while the hub dispatches it, even if the socket has already gone.
  if (!impl_->host_closing.empty()) {
    for (auto id : impl_->drained_closes) impl_->host_closing.erase(id);
    impl_->drained_closes.clear();
    for (const auto &event : out) {
      if (event.kind == Event::Closed && impl_->host_closing.count(event.conn))
        impl_->drained_closes.push_back(event.conn);
    }
  }
  return out;
}

bool Server::host_closing(std::uint32_t conn) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->host_closing.count(conn) != 0;
}

bool Server::send_binary(std::uint32_t conn, std::vector<std::uint8_t> message) {
  return impl_->enqueue_message(conn, encode_frame(0x2, message));
}

bool Server::send_text(std::uint32_t conn, std::string message) {
  return impl_->enqueue_message(conn, encode_frame(0x1, to_bytes(message)));
}

void Server::close(std::uint32_t conn, std::uint16_t code, std::string reason) {
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto it = impl_->conns.find(conn);
    if (it != impl_->conns.end()) impl_->begin_close(it->second, code, std::move(reason));
  }
  impl_->wake();
}

Server::ConnStats Server::stats(std::uint32_t conn) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  ConnStats out{};
  auto it = impl_->conns.find(conn);
  if (it == impl_->conns.end() || it->second.phase == Conn::Phase::Lingering) return out;
  const Conn &c = it->second;
  out.queued_bytes = pending_bytes(c);
  out.max_queued_bytes = c.max_queued_bytes_seen;
  out.sent_bytes = c.sent_bytes;
  out.sent_messages = c.sent_messages;
  out.received_text = c.received_text;
  return out;
}

Server::TlsStats Server::tls_stats() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->tls_stats;
}

void Server::stop(int flush_timeout_ms) {
  if (!impl_->running.load()) return;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    for (auto &entry : impl_->conns) {
      if (entry.second.phase == Conn::Phase::Open && !entry.second.shutdown_after_flush) {
        impl_->begin_close(entry.second, 1000, "shutdown");
      }
    }
  }
  impl_->flush_timeout_ms = flush_timeout_ms;
  impl_->stop_requested.store(true);
  impl_->wake();
  if (impl_->io_thread.joinable()) impl_->io_thread.join();
  if (impl_->io_waker != nullptr) impl_->io_waker->detach();  // encodes may outlive this server
  impl_->io_waker.reset();
  impl_->running.store(false);
}

}  // namespace live
}  // namespace grc
