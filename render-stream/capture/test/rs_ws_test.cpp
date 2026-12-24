// Unit test for rs_ws (src/rs_ws.h), the dependency-free RFC 6455 server
// and its HTTP GET resource serving
//
// Covers:
//   - SHA-1 vectors (FIPS 180, "" and "abc").
//   - The RFC 6455 ssec 1.3 handshake vector, through a real handshake.
//   - Frame header encoding at the length-class boundaries (0, 125, 126,
//     65535, 65536, 2^24), plus one 4 MiB binary.
//   - Masking (an in-process raw-socket client sends masked text; an
//     unmasked frame is rejected).
//   - ping/pong, close, fragmentation (1002), binary inbound (1003), an
//     over-long text message (1009), the queued-bytes safety net (1008).
//   - Handshake errors: wrong path (404), missing subprotocol (400), a
//     malformed request (400), a client beyond max_clients (503).
//   - Non-loopback refusal.
//   - stop() flushing and closing.
//   - HTTP GET: 200 bodies byte-exact at several sizes, 304 via
//     If-None-Match, 400 on a malformed hash, 404 on an unknown hash, 405 on
//     a non-GET method with Allow: GET, 503 beyond max_http_clients,
//     keep-alive across two requests, Connection: close honoured, a
//     WebSocket session alongside HTTP fetches on the same port, and that
//     the built test binary imports neither mmap nor mprotect.
//   - Bearer-token authorization: constant_time_equals's own
//     correctness (equal, unequal, differing lengths, empty), a missing or wrong token on the WS
//     upgrade and on a resource GET both -> 401 (an AuthRejected event for the former, an
//     HttpGet 401 event for the latter), a correct token succeeds on both, and no auth_token
//     configured leaves every request unauthenticated-but-accepted as before G2e.
//   - The subprotocol choice (render-stream.24 preferred), the
//     /7 upgrade without a bearer header while /6 keeps it, the Origin allowlist (403 and one
//     OriginRejected event on the upgrade, GET and OPTIONS; exact matching), CORS headers on an
//     allowed GET (200, 404, 401), the exact 204 preflight for any hash, the accept-any-origin and
//     no-cors switches, and parse_allowed_origins.
//   - Track subprotocols: with no track_subprotocols a track upgrade is answered
//     byte for byte as an unknown subprotocol; with them, a track upgrade is 101 without the
//     bearer check, has its own max_tracks pool (503 past it while a view upgrade still succeeds),
//     and a client offering both a view and a track subprotocol gets the view one.
//   - Dual coding: GRC_HTTP_ENCODING's list parse (default, `off`, either order, spaces, bad
//     entries); a real ServedResources under codings {zstd, gzip}: a pin queues one gzip encode per
//     coded body (none for an identity-at-rest body, none on a re-pin, none with one coding), zstd
//     to a `zstd` request, the identity at once to a `gzip, deflate` request before the gzip body
//     exists (a counted miss, no wait), gzip after (per-coding ETag and 304), carriers get either
//     coded body without an inflate, and a dropped encode leaves the identity for good.
//   - CAR2 (Security): allow_non_loopback binds 0.0.0.0, "::" and a host
//     address and serves through a non-loopback address; a hostname still refuses; the Origin
//     allow-list holds there; and a malformed-input set (headers over 8 KiB, bad lengths,
//     reserved bits, unmasked and non-UTF-8 frames) is answered with the right status or close
//     code and leaves the server serving.
//
// The raw-socket client below is a second, independent implementation of
// the wire format (client side): it is deliberately not shared code with
// src/rs_ws.cpp, so a bug that is symmetric between encode and decode would
// not cancel out.

#include "rs_page_allocator.h"
#include "rs_platform.h"

// Native client-only facilities; the listener itself uses rs_platform on every OS.
#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <array>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>
#include <zlib.h>
#include <zstd.h>

#include "rs_http_coding.h"
#include "rs_net_module.h"
#include "rs_payload_rest.h"
#include "rs_resource_store.h"
#include "rs_sha256.h"
#include "rs_sha1.h"
#include "rs_ws.h"

#ifdef GRC_TEST_OPENSSL
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#endif

namespace {

using grc::rs::SocketHandle;
using grc::rs::kInvalidSocket;

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string &what) {
  ++g_checks;
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", what.c_str());
    ++g_failures;
  }
}

std::string hex(const std::uint8_t *data, std::size_t len) {
  static const char *digits = "0123456789abcdef";
  std::string out(len * 2, '0');
  for (std::size_t i = 0; i < len; ++i) {
    out[2 * i] = digits[(data[i] >> 4) & 0xF];
    out[2 * i + 1] = digits[data[i] & 0xF];
  }
  return out;
}

// --- A minimal, independent raw-socket WebSocket client for the test. ---

void client_timeouts(SocketHandle fd, bool send_timeout) {
#ifdef _WIN32
  const DWORD timeout = 5000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof(timeout));
  if (send_timeout)
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&timeout), sizeof(timeout));
#else
  timeval timeout{};
  timeout.tv_sec = 5;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  if (send_timeout) ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif
}

// Winsock has no per-send MSG_DONTWAIT: only the flood client becomes nonblocking.
void client_prepare_flood(SocketHandle fd) {
#ifdef _WIN32
  grc::rs::set_nonblocking(fd);
#else
  (void)fd;
#endif
}

int configure_flood_buffer(SocketHandle fd, int option) {
  // Give the saturating writers room to queue several reads' worth of data.
  // Kernels can clamp or round the request, so report the effective size.
  constexpr int requested = 1024 * 1024;
  if (::setsockopt(fd, SOL_SOCKET, option, reinterpret_cast<const char *>(&requested), sizeof(requested)) != 0) {
    return 0;
  }
  int effective = 0;
#ifdef _WIN32
  int size = sizeof(effective);
#else
  socklen_t size = sizeof(effective);
#endif
  if (::getsockopt(fd, SOL_SOCKET, option, reinterpret_cast<char *>(&effective), &size) != 0) return 0;
  return effective;
}

std::ptrdiff_t client_flood_send(SocketHandle fd, const void *data, std::size_t size) {
#ifdef _WIN32
  return grc::rs::socket_send(fd, data, size);
#else
  return ::send(fd, data, size, MSG_NOSIGNAL | MSG_DONTWAIT);
#endif
}

bool client_connection_closed(int code) {
#ifdef _WIN32
  return code == WSAECONNRESET || code == WSAECONNABORTED || code == WSAESHUTDOWN || code == WSAENOTCONN;
#else
  return code == EPIPE || code == ECONNRESET;
#endif
}

bool client_socket_error(SocketHandle fd, int *code) {
#ifdef _WIN32
  int size = sizeof(*code);
  return ::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(code), &size) == 0;
#else
  socklen_t size = sizeof(*code);
  return ::getsockopt(fd, SOL_SOCKET, SO_ERROR, code, &size) == 0;
#endif
}

SocketHandle connect_loopback(std::uint16_t port) {
  const auto fd = grc::rs::tcp_connect(grc::rs::loopback_address(grc::rs::AddrFamily::IPv4), port, nullptr);
  if (fd != kInvalidSocket) client_timeouts(fd, true);
  return fd;
}

bool recv_exact(SocketHandle fd, std::uint8_t *buf, std::size_t len) {
  std::size_t have = 0;
  while (have < len) {
    const std::ptrdiff_t n = grc::rs::socket_recv(fd, buf + have, len - have);
    if (n <= 0) return false;
    have += static_cast<std::size_t>(n);
  }
  return true;
}

// Reads whatever is available right now (one recv call, with the socket's
// receive timeout), for reading an HTTP response or a short error frame.
std::vector<std::uint8_t> recv_some(SocketHandle fd) {
  std::uint8_t buf[8192];
  const std::ptrdiff_t n = grc::rs::socket_recv(fd, buf, sizeof(buf));
  if (n <= 0) return {};
  return std::vector<std::uint8_t>(buf, buf + n);
}

std::string http_request(const std::string &key, const std::string &path, const std::string &subprotocol_header,
                          const std::vector<std::pair<std::string, std::string>> &extra_headers = {}) {
  std::string req = "GET " + path + " HTTP/1.1\r\n";
  req += "Host: 127.0.0.1\r\n";
  req += "Upgrade: websocket\r\n";
  req += "Connection: Upgrade\r\n";
  req += "Sec-WebSocket-Key: " + key + "\r\n";
  req += "Sec-WebSocket-Version: 13\r\n";
  if (!subprotocol_header.empty()) req += "Sec-WebSocket-Protocol: " + subprotocol_header + "\r\n";
  for (const auto &h : extra_headers) req += h.first + ": " + h.second + "\r\n";
  req += "\r\n";
  return req;
}

// Client -> server frames must be masked.
std::vector<std::uint8_t> client_frame(std::uint8_t opcode, const std::vector<std::uint8_t> &payload, bool fin = true,
                                        bool masked = true, std::uint32_t mask_key = 0x01020304) {
  std::vector<std::uint8_t> out;
  out.push_back(static_cast<std::uint8_t>((fin ? 0x80 : 0x00) | (opcode & 0x0F)));
  const std::size_t len = payload.size();
  const std::uint8_t mask_bit = masked ? 0x80 : 0x00;
  if (len < 126) {
    out.push_back(static_cast<std::uint8_t>(mask_bit | len));
  } else if (len <= 0xFFFF) {
    out.push_back(static_cast<std::uint8_t>(mask_bit | 126));
    out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>(len & 0xFF));
  } else {
    out.push_back(static_cast<std::uint8_t>(mask_bit | 127));
    for (int i = 7; i >= 0; --i) out.push_back(static_cast<std::uint8_t>((static_cast<std::uint64_t>(len) >> (8 * i)) & 0xFF));
  }
  std::uint8_t mask[4] = {
      static_cast<std::uint8_t>((mask_key >> 24) & 0xFF),
      static_cast<std::uint8_t>((mask_key >> 16) & 0xFF),
      static_cast<std::uint8_t>((mask_key >> 8) & 0xFF),
      static_cast<std::uint8_t>(mask_key & 0xFF),
  };
  if (masked) out.insert(out.end(), mask, mask + 4);
  for (std::size_t i = 0; i < len; ++i) {
    out.push_back(masked ? static_cast<std::uint8_t>(payload[i] ^ mask[i % 4]) : payload[i]);
  }
  return out;
}

std::vector<std::uint8_t> client_text(const std::string &text, bool fin = true, bool masked = true) {
  return client_frame(0x1, std::vector<std::uint8_t>(text.begin(), text.end()), fin, masked);
}

struct ServerFrame {
  bool ok = false;
  bool fin = false;
  std::uint8_t opcode = 0;
  std::vector<std::uint8_t> payload;
  std::size_t header_len = 0;  // for the length-class assertions.
};

// Reads exactly one outbound (unmasked) server frame.
ServerFrame read_server_frame(SocketHandle fd) {
  ServerFrame out;
  std::uint8_t head[2];
  if (!recv_exact(fd, head, 2)) return out;
  out.fin = (head[0] & 0x80) != 0;
  out.opcode = head[0] & 0x0F;
  const bool masked = (head[1] & 0x80) != 0;
  if (masked) return out;  // the server must never mask outbound frames.
  const std::uint8_t len7 = head[1] & 0x7F;
  std::uint64_t len = len7;
  std::size_t header_len = 2;
  if (len7 == 126) {
    std::uint8_t ext[2];
    if (!recv_exact(fd, ext, 2)) return out;
    len = (static_cast<std::uint64_t>(ext[0]) << 8) | ext[1];
    header_len += 2;
  } else if (len7 == 127) {
    std::uint8_t ext[8];
    if (!recv_exact(fd, ext, 8)) return out;
    len = 0;
    for (int i = 0; i < 8; ++i) len = (len << 8) | ext[i];
    header_len += 8;
  }
  out.payload.resize(static_cast<std::size_t>(len));
  if (len > 0 && !recv_exact(fd, out.payload.data(), out.payload.size())) return out;
  out.header_len = header_len;
  out.ok = true;
  return out;
}

struct Handshake {
  bool ok = false;
  int status = 0;
  std::string raw;
};

grc::live::ServerConfig test_server_config() {
  grc::live::ServerConfig config;
  return config;
}

Handshake do_handshake(SocketHandle fd, const std::string &key, const std::string &path = "/render-stream",
                        const std::string &subprotocol_header = "render-stream.24",
                        const std::vector<std::pair<std::string, std::string>> &extra_headers = {}) {
  const std::string req = http_request(key, path, subprotocol_header, extra_headers);
  grc::rs::socket_send(fd, req.data(), req.size());
  Handshake out;
  const auto bytes = recv_some(fd);
  out.raw.assign(bytes.begin(), bytes.end());
  if (out.raw.rfind("HTTP/1.1 ", 0) == 0 && out.raw.size() >= 12) {
    out.status = std::atoi(out.raw.substr(9, 3).c_str());
    out.ok = true;
  }
  return out;
}

grc::live::Server::ConnStats wait_stats_until(grc::live::Server &server, std::uint32_t conn,
                                               bool (*pred)(const grc::live::Server::ConnStats &), int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  grc::live::Server::ConnStats stats{};
  while (std::chrono::steady_clock::now() < deadline) {
    stats = server.stats(conn);
    if (pred(stats)) return stats;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return stats;
}

std::vector<grc::live::Event> wait_events(grc::live::Server &server, std::size_t min_count, int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  std::vector<grc::live::Event> out;
  while (std::chrono::steady_clock::now() < deadline) {
    for (auto &e : server.take_events()) out.push_back(std::move(e));
    if (out.size() >= min_count) return out;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return out;
}

std::uint32_t expect_opened(grc::live::Server &server) {
  const auto events = wait_events(server, 1, 2000);
  if (events.empty() || events[0].kind != grc::live::Event::Opened) return 0;
  return events[0].conn;
}

// --- A fixed-table ResourceSource and a minimal raw-socket HTTP/1.1 client for the test. ---

// Exactly 64 of `fill` (a lowercase hex digit), so every string this returns is a well-formed
// resource hash shape regardless of whether FakeResourceSource actually holds it.
std::string make_hash(char fill) { return std::string(64, fill); }

// Deterministic, independent of rs_ws_echo.cpp's own pattern (different call sites, same idea):
// byte[i] = (seed + i * 31) % 256.
std::vector<std::uint8_t> pattern_bytes(std::size_t len, std::uint8_t seed) {
  std::vector<std::uint8_t> out(len);
  for (std::size_t i = 0; i < len; ++i) {
    out[i] = static_cast<std::uint8_t>((seed + i * 31) % 256);
  }
  return out;
}

class FakeResourceSource : public grc::live::ResourceSource {
 public:
  void set(const std::string &hash, std::vector<std::uint8_t> body) {
    bodies_[hash] = std::make_shared<const ::grc::rs::PageBytes>(std::move(body));
  }
  std::shared_ptr<const ::grc::rs::PageBytes> lookup(std::string_view hash) override {
    const auto it = bodies_.find(std::string(hash));
    return it == bodies_.end() ? nullptr : it->second;
  }

 private:
  std::map<std::string, std::shared_ptr<const ::grc::rs::PageBytes>> bodies_;
};

// G8kz: a source that also codes (what ServedResources does), counting its compressions.
class CodedResourceSource : public FakeResourceSource {
 public:
  std::shared_ptr<const ::grc::rs::PageBytes> lookup_coded(std::string_view hash,
                                                                grc::live::Coding coding) override {
    const auto identity = lookup(hash);
    if (identity == nullptr) return nullptr;
    std::vector<std::uint8_t> out;
    const bool ok = coding == grc::live::Coding::Zstd
                        ? grc::rs::http_coding::zstd_compress(identity->data(), identity->size(), &out)
                        : grc::rs::http_coding::gzip_compress(identity->data(), identity->size(), &out);
    ++compressions;
    if (!ok || out.size() >= identity->size()) return nullptr;
    return std::make_shared<const ::grc::rs::PageBytes>(std::move(out));
  }
  int compressions = 0;
};

std::string plain_http_request(const std::string &method, const std::string &path,
                                const std::vector<std::pair<std::string, std::string>> &headers = {}) {
  std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
  for (const auto &h : headers) req += h.first + ": " + h.second + "\r\n";
  req += "\r\n";
  return req;
}

struct HttpResponse {
  bool ok = false;  // the full response (headers + declared body) was read before EOF/timeout.
  int status = 0;
  std::map<std::string, std::string> headers;  // lowercase keys, first occurrence kept.
  std::vector<std::uint8_t> body;
  bool chunked = false;        // Transfer-Encoding: chunked (body is the decoded payload)
  std::size_t chunks = 0;      // data chunks read (chunked only)
};

// Reads exactly one HTTP/1.1 response from `fd`: the status line and headers up to "\r\n\r\n",
// then exactly Content-Length body bytes (0 if the header is absent, which is every status this
// server sends without a body). Blocks, subject to the socket's receive timeout, until the
// response is complete, the peer closes, or the timeout fires.
HttpResponse read_http_response(SocketHandle fd) {
  HttpResponse out;
  std::vector<std::uint8_t> buf;
  std::uint8_t chunk[65536];
  std::size_t header_end = std::string::npos;
  for (;;) {
    for (std::size_t i = 0; i + 4 <= buf.size(); ++i) {
      if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
        header_end = i;
        break;
      }
    }
    if (header_end != std::string::npos) break;
    const std::ptrdiff_t n = grc::rs::socket_recv(fd, chunk, sizeof(chunk));
    if (n <= 0) return out;  // closed or timed out before the headers completed.
    buf.insert(buf.end(), chunk, chunk + n);
  }
  const std::string head(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(header_end));
  std::vector<std::uint8_t> body_so_far(buf.begin() + static_cast<std::ptrdiff_t>(header_end + 4), buf.end());

  std::size_t line_start = 0;
  bool first = true;
  while (line_start <= head.size()) {
    const std::size_t line_end = head.find("\r\n", line_start);
    const std::string line =
        head.substr(line_start, line_end == std::string::npos ? std::string::npos : line_end - line_start);
    if (first) {
      first = false;
      const std::size_t sp1 = line.find(' ');
      const std::size_t sp2 = sp1 == std::string::npos ? std::string::npos : line.find(' ', sp1 + 1);
      if (sp1 != std::string::npos) {
        out.status = std::atoi(line.substr(sp1 + 1, sp2 == std::string::npos ? std::string::npos : sp2 - sp1 - 1)
                                    .c_str());
      }
    } else if (!line.empty()) {
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string k = line.substr(0, colon);
        for (char &ch : k) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        std::size_t vstart = colon + 1;
        while (vstart < line.size() && line[vstart] == ' ') ++vstart;
        out.headers.emplace(k, line.substr(vstart));
      }
    }
    if (line_end == std::string::npos) break;
    line_start = line_end + 2;
  }

  const auto te = out.headers.find("transfer-encoding");
  if (te != out.headers.end() && te->second == "chunked") {
    // RFC 9112 7.1: hex size line, data, CRLF; a zero-size chunk and a CRLF end the body.
    out.chunked = true;
    std::vector<std::uint8_t> raw = std::move(body_so_far);
    std::size_t at = 0;
    const auto need = [&](std::size_t n) {
      while (raw.size() < at + n) {
        const std::ptrdiff_t got = grc::rs::socket_recv(fd, chunk, sizeof(chunk));
        if (got <= 0) return false;
        raw.insert(raw.end(), chunk, chunk + got);
      }
      return true;
    };
    for (;;) {
      std::size_t eol = std::string::npos;
      for (;;) {
        for (std::size_t i = at; i + 1 < raw.size(); ++i) {
          if (raw[i] == '\r' && raw[i + 1] == '\n') {
            eol = i;
            break;
          }
        }
        if (eol != std::string::npos) break;
        if (!need(raw.size() - at + 1)) return out;
      }
      const std::string line(raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(eol));
      char *end = nullptr;
      const std::size_t size = std::strtoul(line.c_str(), &end, 16);
      if (line.empty() || end != line.c_str() + line.size()) return out;  // malformed size line
      at = eol + 2;
      if (!need(size + 2)) return out;
      if (raw[at + size] != '\r' || raw[at + size + 1] != '\n') return out;
      if (size == 0) break;
      out.body.insert(out.body.end(), raw.begin() + static_cast<std::ptrdiff_t>(at),
                      raw.begin() + static_cast<std::ptrdiff_t>(at + size));
      ++out.chunks;
      at += size + 2;
    }
    out.ok = true;
    return out;
  }

  std::size_t content_length = 0;
  const auto it = out.headers.find("content-length");
  if (it != out.headers.end()) content_length = std::strtoul(it->second.c_str(), nullptr, 10);

  out.body = std::move(body_so_far);
  while (out.body.size() < content_length) {
    const std::ptrdiff_t n = grc::rs::socket_recv(fd, chunk, sizeof(chunk));
    if (n <= 0) return out;  // incomplete: ok stays false.
    out.body.insert(out.body.end(), chunk, chunk + n);
  }
  out.ok = true;
  return out;
}

// ---------------------------------------------------------------------------

void test_sha1_vectors() {
  const auto empty = grc::sha1(std::string(""));
  check(hex(empty.data(), empty.size()) == "da39a3ee5e6b4b0d3255bfef95601890afd80709", "sha1('')");
  const auto abc = grc::sha1(std::string("abc"));
  check(hex(abc.data(), abc.size()) == "a9993e364706816aba3e25717850c26c9cd0d89d", "sha1('abc')");
}

void test_handshake_accept_key_rfc_vector() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);

  const SocketHandle fd = connect_loopback(server.port());
  check(fd != kInvalidSocket, "connect for RFC vector");
  const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  check(hs.status == 101, "RFC vector handshake status 101");
  check(hs.raw.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos,
        "RFC 6455 ssec 1.3 accept key: got " + hs.raw);
  check(hs.raw.find("Sec-WebSocket-Protocol: render-stream.24") != std::string::npos, "subprotocol echoed");
  check(expect_opened(server) != 0, "Opened event after a good handshake");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_masked_text_roundtrip() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "opened for text roundtrip");

  const auto frame = client_text("hello render-stream");
  grc::rs::socket_send(fd, frame.data(), frame.size());
  const auto events = wait_events(server, 1, 2000);
  check(!events.empty() && events[0].kind == grc::live::Event::Text && events[0].text == "hello render-stream",
        "masked text arrives as a Text event");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_frame_header_length_classes() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "opened for length classes");

  const std::size_t lengths[] = {0, 125, 126, 65535, 65536, 1u << 24};
  const std::size_t expected_header_len[] = {2, 2, 4, 4, 10, 10};
  for (std::size_t i = 0; i < 6; ++i) {
    std::vector<std::uint8_t> payload(lengths[i]);
    for (std::size_t j = 0; j < payload.size(); ++j) payload[j] = static_cast<std::uint8_t>(j % 256);
    check(server.send_binary(conn, payload), "send_binary at length " + std::to_string(lengths[i]));
    const ServerFrame frame = read_server_frame(fd);
    check(frame.ok, "frame decodes at length " + std::to_string(lengths[i]));
    check(frame.fin && frame.opcode == 0x2, "fin+binary opcode at length " + std::to_string(lengths[i]));
    check(frame.header_len == expected_header_len[i],
          "header length at payload " + std::to_string(lengths[i]) + ": got " + std::to_string(frame.header_len));
    check(frame.payload == payload, "payload byte-exact at length " + std::to_string(lengths[i]));
  }
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_ping_pong() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  check(expect_opened(server) != 0, "opened for ping/pong");

  const std::vector<std::uint8_t> ping_payload = {'p', 'i', 'n', 'g', '!'};
  const auto frame = client_frame(0x9, ping_payload);
  grc::rs::socket_send(fd, frame.data(), frame.size());
  const ServerFrame pong = read_server_frame(fd);
  check(pong.ok && pong.opcode == 0xA && pong.payload == ping_payload, "pong echoes the ping payload");
  check(wait_events(server, 1, 300).empty(), "ping/pong produces no Event");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_close_handshake() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "opened for close");

  std::vector<std::uint8_t> close_payload = {0x03, 0xE8};  // 1000, big-endian, no reason.
  const auto frame = client_frame(0x8, close_payload);
  grc::rs::socket_send(fd, frame.data(), frame.size());
  const ServerFrame echoed = read_server_frame(fd);
  check(echoed.ok && echoed.opcode == 0x8, "server echoes a close frame");
  check(echoed.payload.size() >= 2 && echoed.payload[0] == 0x03 && echoed.payload[1] == 0xE8,
        "echoed close code is 1000");

  const auto events = wait_events(server, 1, 2000);
  check(!events.empty() && events.back().kind == grc::live::Event::Closed && events.back().code == 1000,
        "Closed event with code 1000 after a peer-initiated close");

  std::uint8_t probe;
  const std::ptrdiff_t n = grc::rs::socket_recv(fd, &probe, 1);
  check(n == 0, "TCP connection actually closes after the close handshake");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

// Reads through the final FIN as well as the frame/response: a reset can arrive after all
// application bytes, so successfully decoding them alone does not prove a graceful close.
void expect_clean_eof(SocketHandle fd, const std::string &label) {
  std::uint8_t probe;
  const std::ptrdiff_t n = grc::rs::socket_recv(fd, &probe, 1);
  const int recv_error = n < 0 ? grc::rs::last_socket_error().code : 0;
  int socket_error = 0;
  const bool queried = client_socket_error(fd, &socket_error);
  check(n == 0 && queried && socket_error == 0,
        label + ": EOF, recv=" + std::to_string(n) + " error=" + std::to_string(recv_error) +
            " (" + grc::rs::socket_error_text(recv_error) + "), socket error=" + std::to_string(socket_error) +
            " (" + grc::rs::socket_error_text(socket_error) + ")");
}

int closed_count(const std::vector<grc::live::Event> &events, std::uint32_t conn) {
  int count = 0;
  for (const auto &e : events) {
    if (e.conn == conn && e.kind == grc::live::Event::Closed) ++count;
  }
  return count;
}

// Short relative sleeps can round up to a full timer tick.
void pause_one_millisecond() {
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
  while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
}

// Pace trailing frames from the loop start so late wakeups don't accumulate
// and the writes can finish well before the server's linger deadline.
constexpr auto kTrailingFrameInterval = std::chrono::milliseconds(1);

void test_close_while_client_sends() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "linger WS server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  check(do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==").status == 101, "linger WS upgrade");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "linger WS opened");
  std::atomic<bool> started{false};
  std::atomic<bool> closing{false};
  double trailing_ms = 0;
  int sent_after_close = 0;
  int first_send_error = 0;
  std::thread writer([&] {
    const auto frame = client_text(std::string(1024, 'x'));
    do {
      grc::rs::socket_send(fd, frame.data(), frame.size());
      started.store(true);
      pause_one_millisecond();
    } while (!closing.load());
    const auto trailing_start = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
      if (grc::rs::socket_send(fd, frame.data(), frame.size()) == static_cast<std::ptrdiff_t>(frame.size())) {
        ++sent_after_close;
      } else if (first_send_error == 0) {
        first_send_error = grc::rs::last_socket_error().code;
      }
      std::this_thread::sleep_until(trailing_start + (i + 1) * kTrailingFrameInterval);
    }
    trailing_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - trailing_start).count();
  });
  while (!started.load()) std::this_thread::yield();
  check(server.send_text(conn, "final text"), "linger WS queues final text");
  server.close(conn, 1008, "track-rate");
  closing.store(true);
  writer.join();
  std::printf("linger WS 100 trailing frames: %.3f ms (bound < 500 ms)\n", trailing_ms);
  check(trailing_ms < 500, "linger WS trailing loop finishes within half the 1000 ms linger deadline, ms=" +
                               std::to_string(trailing_ms));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const ServerFrame text = read_server_frame(fd);
  check(text.ok && text.opcode == 1 && std::string(text.payload.begin(), text.payload.end()) == "final text",
        "linger WS receives complete final text");
  const ServerFrame close = read_server_frame(fd);
  const std::vector<std::uint8_t> expected = {0x03, 0xf0, 't', 'r', 'a', 'c', 'k', '-', 'r', 'a', 't', 'e'};
  check(close.ok && close.opcode == 8 && close.payload == expected,
        "linger WS receives complete close 1008 track-rate");
  expect_clean_eof(fd, "linger WS");
  check(sent_after_close == 100, "linger WS accepts 100 trailing client frames, first errno=" +
                                    std::to_string(first_send_error) + " (" + grc::rs::socket_error_text(first_send_error) + ")");
  auto events = server.take_events();
  check(closed_count(events, conn) == 1, "linger WS exactly one Closed at flush");
  bool after_closed = false;
  for (const auto &e : events) {
    if (e.conn != conn) continue;
    if (e.kind == grc::live::Event::Closed) {
      after_closed = true;
      check(e.code == 1008 && e.reason == "track-rate", "linger WS Closed retains code and reason");
    } else {
      check(!after_closed, "linger WS no events after Closed");
    }
  }
  grc::rs::socket_close(fd);
  const auto start = std::chrono::steady_clock::now();
  server.stop(1500);
  const double wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  std::printf("linger WS stop(1500): %.3f ms\n", wall_ms);
  check(wall_ms < 2000, "linger WS stop bounded");
  check(closed_count(server.take_events(), conn) == 0, "linger WS no duplicate Closed at peer FIN/stop");
}

void test_http_close_with_trailing_bytes(bool reject) {
  FakeResourceSource source;
  const std::string hash = make_hash('a');
  const auto body = pattern_bytes(16384, 7);
  source.set(hash, body);
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  const std::string label = reject ? "linger HTTP reject 404" : "linger HTTP 200";
  check(server.start(config, &source, &error), label + " server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  // More than handle_readable's buffer: there must be unread kernel input when the
  // response flushes, even if the whole first recv contains the request and some junk.
  const std::string request = plain_http_request("GET", reject ? "/unknown" : config.resource_prefix + hash,
                                                 {{"Connection", "close"}}) + std::string(256 * 1024, 'x');
  grc::rs::socket_send(fd, request.data(), request.size());
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const HttpResponse response = read_http_response(fd);
  check(response.ok && response.status == (reject ? 404 : 200) &&
            response.body == (reject ? std::vector<std::uint8_t>{} : body), label + " complete response");
  expect_clean_eof(fd, label);
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_linger_releases_slots_and_stop() {
  // Keep the old peer open after receiving our FIN: the replacement must be admitted
  // before the linger expires, and the old connection must already be absent from the API.
  for (bool track : {false, true}) {
    grc::live::Server server;
    auto config = test_server_config();
    config.max_clients = 1;
    config.max_tracks = 1;
    config.track_subprotocols = {"render-stream-track.1"};
    const std::string protocol = track ? "render-stream-track.1" : "render-stream.24";
    std::string error;
    check(server.start(config, nullptr, &error), "linger slot server starts: " + error);
    const SocketHandle fd = connect_loopback(server.port());
    check(do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", config.path, protocol).status == 101,
          "linger slot first upgrade");
    const std::uint32_t conn = expect_opened(server);
    server.close(conn, 1008, "track-rate");
    check(read_server_frame(fd).opcode == 8, "linger slot close frame");
    expect_clean_eof(fd, "linger slot");
    check(closed_count(wait_events(server, 1, 2000), conn) == 1, "linger slot Closed at flush");
    check(!server.send_text(conn, "no") && !server.send_binary(conn, {1}), "linger absent from send API");
    server.close(conn, 1000, "ignored");
    const auto stats = server.stats(conn);
    check(stats.queued_bytes == 0 && stats.max_queued_bytes == 0 && stats.sent_bytes == 0 &&
              stats.sent_messages == 0 && stats.received_text == 0, "linger stats are zero");
    const SocketHandle replacement = connect_loopback(server.port());
    check(do_handshake(replacement, "dGhlIHNhbXBsZSBub25jZQ==", config.path, protocol).status == 101,
          track ? "linger frees max_tracks slot" : "linger frees max_clients slot");
    const auto opened = expect_opened(server);
    check(opened != 0, "linger replacement opened");
    const auto start = std::chrono::steady_clock::now();
    server.stop(0);
    const double wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("linger %s stop(0), peer never FIN: %.3f ms\n", track ? "track" : "view", wall_ms);
    check(wall_ms < 500, "linger stop(0) returns promptly");
    const auto events = server.take_events();
    check(closed_count(events, conn) == 0 && closed_count(events, opened) == 1,
          "linger stop timeout pushes no duplicate Closed");
    grc::rs::socket_close(fd);
    grc::rs::socket_close(replacement);
  }
  FakeResourceSource source;
  const std::string hash = make_hash('b');
  source.set(hash, {1, 2, 3});
  grc::live::Server server;
  auto config = test_server_config();
  config.max_http_clients = 1;
  std::string error;
  check(server.start(config, &source, &error), "linger HTTP slot server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const std::string request = plain_http_request("GET", config.resource_prefix + hash, {{"Connection", "close"}});
  grc::rs::socket_send(fd, request.data(), request.size());
  check(read_http_response(fd).status == 200, "linger HTTP slot first GET");
  expect_clean_eof(fd, "linger HTTP slot");
  const SocketHandle replacement = connect_loopback(server.port());
  const std::string next = plain_http_request("GET", config.resource_prefix + hash);
  grc::rs::socket_send(replacement, next.data(), next.size());
  check(read_http_response(replacement).status == 200, "linger frees max_http_clients slot");
  server.stop(0);
  grc::rs::socket_close(fd);
  grc::rs::socket_close(replacement);
}

void test_linger_deadline_and_admission() {
  class CountingAdmission : public grc::live::Admission {
   public:
    std::atomic<int> held{0};
    std::atomic<int> releases{0};
    bool admit(grc::live::AdmissionPool) override { return held.exchange(1) == 0; }
    void release(grc::live::AdmissionPool) override { held.store(0); ++releases; }
  } admission;
  for (int timeout : {2000, 120}) {
    grc::live::Server server;
    auto config = test_server_config();
    config.admission = &admission;
    std::string error;
    check(server.start(config, nullptr, &error), "linger deadline server starts: " + error);
    const SocketHandle fd = connect_loopback(server.port());
    check(do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==").status == 101, "linger deadline upgrade");
    const std::uint32_t conn = expect_opened(server);
    server.close(conn, 1008, "track-rate");
    check(read_server_frame(fd).opcode == 8, "linger deadline close frame");
    expect_clean_eof(fd, "linger deadline");
    check(closed_count(wait_events(server, 1, 2000), conn) == 1, "linger deadline Closed at flush");
    check(admission.held.load() == 0, "linger admission released at flush");
    const int releases = admission.releases.load();
    const auto start = std::chrono::steady_clock::now();
    server.stop(timeout);  // The client never sends FIN; the idle poll sweep must run.
    const double wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("linger stop(%d), peer never FIN: %.3f ms\n", timeout, wall_ms);
    check(wall_ms < (timeout == 2000 ? 1800 : 600), "linger stop bounded by linger/flush deadline");
    check(admission.releases.load() == releases && closed_count(server.take_events(), conn) == 0,
          "linger deadline/stop sweep releases and reports exactly once");
    grc::rs::socket_close(fd);
  }
}

enum class LingerFlood { Saturating, Paced, Stop };

void test_linger_flood(LingerFlood mode) {
  using Clock = std::chrono::steady_clock;
  const bool stop_now = mode == LingerFlood::Stop;
  const bool paced = mode == LingerFlood::Paced;
  const std::string label = stop_now ? "linger flood stop(0)" :
      paced ? "linger flood deadline paced" : "linger flood deadline saturating";
  class CountingAdmission : public grc::live::Admission {
   public:
    std::atomic<int> held{0};
    std::atomic<int> releases{0};
    bool admit(grc::live::AdmissionPool) override { return held.exchange(1) == 0; }
    void release(grc::live::AdmissionPool) override { held.store(0); ++releases; }
  } admission;
  struct LingerTiming {
    Clock::time_point started;
    Clock::time_point last_budget;
    Clock::time_point closed;
  };
  class LingerProbe : public grc::live::Server::LingerObserverForTest {
   public:
    std::atomic<int> receive_buffer{0};

    void on_accept(SocketHandle fd) override {
      receive_buffer.store(configure_flood_buffer(fd, SO_RCVBUF));
    }

    std::size_t linger_read_limit() const override {
      // Leave queued bytes for successive reads in the same poll pass.
      return 512;
    }

    void on_linger(grc::live::Server::LingerEventForTest event) override {
      using Event = grc::live::Server::LingerEventForTest;
      const auto now = Clock::now();
      std::lock_guard<std::mutex> lock(mu_);
      switch (event) {
        case Event::Started:
          timing_.started = now;
          break;
        case Event::BudgetUsed:
          timing_.last_budget = now;
          break;
        case Event::SocketClosed:
          timing_.closed = now;
          closed_.notify_one();
          break;
      }
    }

    LingerTiming wait_until(Clock::time_point deadline) {
      std::unique_lock<std::mutex> lock(mu_);
      closed_.wait_until(lock, deadline, [&] { return timing_.closed != Clock::time_point{}; });
      return timing_;
    }

   private:
    std::mutex mu_;
    std::condition_variable closed_;
    LingerTiming timing_{};
  } probe;
  grc::live::Server server(mode == LingerFlood::Saturating ? &probe : nullptr);
  auto config = test_server_config();
  config.admission = &admission;
  std::string error;
  check(server.start(config, nullptr, &error), label + " server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  check(do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==").status == 101, label + " upgrade");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0 && admission.held.load() == 1, label + " admitted once");
  if (mode == LingerFlood::Saturating) {
    const int send_buffer = configure_flood_buffer(fd, SO_SNDBUF);
    const int receive_buffer = probe.receive_buffer.load();
    std::printf("%s TCP buffers: SO_SNDBUF=%d bytes, SO_RCVBUF=%d bytes\n", label.c_str(), send_buffer, receive_buffer);
    check(send_buffer > 0 && receive_buffer > 0, label + " TCP buffers configured");
  }
  server.close(conn, 1008, "track-rate");
  const ServerFrame close = read_server_frame(fd);
  const std::vector<std::uint8_t> expected = {0x03, 0xf0, 't', 'r', 'a', 'c', 'k', '-', 'r', 'a', 't', 'e'};
  check(close.ok && close.opcode == 8 && close.payload == expected, label + " close frame");
  check(closed_count(wait_events(server, 1, 2000), conn) == 1, label + " exactly one Closed at flush");
  check(admission.held.load() == 0 && admission.releases.load() == 1, label + " admission released at flush");

  constexpr int kWriters = 4;
  constexpr auto kWriteInterval = std::chrono::milliseconds(10);
  constexpr auto kRecentWrite = std::chrono::milliseconds(100);
  // Never send FIN. The bursts fill the receive queue to exercise the drain
  // budget. Four paced 512-byte writes leave room in the TCP window so the
  // peer can observe teardown promptly. Send those even with an ACK pending.
  const std::size_t write_size = paced ? 512 : 65536;
  if (paced) grc::rs::set_tcp_nodelay(fd);
  const auto start = Clock::now();
  const auto observation_deadline = start + std::chrono::milliseconds(1600);
  // The safety deadline also bounds a regressed stop() call.
  std::atomic<bool> sending{true};
  std::atomic<int> active{0};
  std::atomic<int> send_error{0};
  std::array<std::vector<Clock::time_point>, kWriters> writes;
  Clock::time_point peer_error_at{};
  client_prepare_flood(fd);
  std::vector<std::thread> writers;
  for (int i = 0; i < kWriters; ++i) {
    writers.emplace_back([&, i] {
      const std::vector<std::uint8_t> tail(write_size, 'x');
      bool wrote = false;
      while (sending.load() && send_error.load() == 0 && Clock::now() - start < std::chrono::seconds(3)) {
        // Prime each writer with one byte before flooding, so a single writer
        // cannot monopolize the socket's send buffer before the others start.
        const std::ptrdiff_t n = client_flood_send(fd, tail.data(), wrote ? tail.size() : 1);
        const auto error = n < 0 ? grc::rs::last_socket_error() : grc::rs::SocketError{grc::rs::SockErr::None, 0};
        if (n > 0) {
          if (paced) writes[i].push_back(Clock::now());
          if (!wrote) {
            wrote = true;
            ++active;
            while (active.load() < kWriters && sending.load() && Clock::now() - start < std::chrono::seconds(3)) {
              std::this_thread::yield();
            }
          }
        } else if (n < 0 && (error.kind == grc::rs::SockErr::WouldBlock || error.kind == grc::rs::SockErr::Interrupted)) {
          if (!paced) std::this_thread::yield();
        } else {
          const auto failed_at = Clock::now();
          int unset = 0;
          if (send_error.compare_exchange_strong(unset, n < 0 ? error.code : -1)) {
            peer_error_at = failed_at;
          }
          break;
        }
        if (paced) std::this_thread::sleep_for(kWriteInterval);
      }
    });
  }
  while (active.load() < kWriters && Clock::now() - start < std::chrono::milliseconds(200)) {
    pause_one_millisecond();
  }
  check(active.load() == kWriters, label + " all four writers sent trailing bytes");
  double wall_ms = 0;
  if (stop_now) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto stop_start = Clock::now();
    server.stop(0);
    wall_ms = std::chrono::duration<double, std::milli>(Clock::now() - stop_start).count();
  } else if (paced) {
    while (send_error.load() == 0 && Clock::now() < observation_deadline) {
      pause_one_millisecond();
    }
  } else {
    // A saturated TCP window can delay a macOS sender's error by seconds.
    // Measure close on the server and check that its bounded drain stayed busy.
    const auto timing = probe.wait_until(observation_deadline);
    const bool observed_start = timing.started != Clock::time_point{};
    const bool observed_close = timing.closed != Clock::time_point{};
    const bool used_budget = timing.last_budget != Clock::time_point{};
    const auto budget_offset = timing.last_budget - timing.started;
    constexpr auto kLingerDeadline = std::chrono::milliseconds(1000);
    constexpr auto kNearDeadline = std::chrono::milliseconds(300);
    wall_ms = std::chrono::duration<double, std::milli>(
        (observed_close ? timing.closed : Clock::now()) - (observed_start ? timing.started : start)).count();
    std::printf("%s server close: %.3f ms (%s), last full drain: %.3f ms\n", label.c_str(), wall_ms,
                observed_close ? "observed" : "timeout",
                used_budget ? std::chrono::duration<double, std::milli>(budget_offset).count() : -1.0);
    check(observed_start && observed_close && wall_ms < 1500, label + " server closes within bound");
    check(observed_start && used_budget && budget_offset >= kLingerDeadline - kNearDeadline &&
              (!observed_close || timing.closed - timing.last_budget <= kNearDeadline),
          label + " precondition: server exhausts drain budget near the deadline");
  }
  sending.store(false);
  for (auto &writer : writers) writer.join();
  if (paced) {
    // Use the first terminal send error as the client-side observation of
    // teardown and exclude the last two ticks: a write just after close may
    // succeed locally before the reset comes back. On timeout use its endpoint.
    const bool observed_close = peer_error_at != Clock::time_point{};
    const auto observed_at = observed_close ? peer_error_at : observation_deadline;
    wall_ms = std::chrono::duration<double, std::milli>(observed_at - start).count();
    const auto cutoff = observed_close ? observed_at - 2 * kWriteInterval : observed_at;
    Clock::time_point latest_write{};
    for (const auto &writer_writes : writes) {
      const auto it = std::upper_bound(writer_writes.begin(), writer_writes.end(), cutoff);
      if (it != writer_writes.begin()) latest_write = std::max(latest_write, *(it - 1));
    }
    const auto write_age = observed_at - latest_write;
    std::printf("%s peer last successful send before cutoff: %.3f ms before %s\n", label.c_str(),
                latest_write == Clock::time_point{} ? -1.0 : std::chrono::duration<double, std::milli>(write_age).count(),
                observed_close ? "peer error" : "timeout");
    check(latest_write != Clock::time_point{} && write_age <= kRecentWrite,
          label + " precondition: peer sent trailing bytes within 100 ms of teardown observation");
  }
  if (stop_now || paced) {
    std::printf("%s, peer never FIN: %.3f ms, send error=%d (%s)\n", label.c_str(), wall_ms,
                send_error.load(), grc::rs::socket_error_text(send_error.load()).c_str());
    check(wall_ms < (stop_now ? 500 : 1500), label + " returns/closes within bound");
  }
  if (paced) {
    check(client_connection_closed(send_error.load()),
          label + " socket torn down while peer sends");
  }
  if (!stop_now) {
    check(closed_count(server.take_events(), conn) == 0 && admission.releases.load() == 1 &&
              admission.held.load() == 0, label + " deadline reports/releases no second time");
    server.stop(0);
  }
  check(closed_count(server.take_events(), conn) == 0 && admission.releases.load() == 1 &&
            admission.held.load() == 0, label + " stop reports/releases no second time");
  grc::rs::socket_close(fd);
}

void test_linger() {
  test_close_while_client_sends();
  test_http_close_with_trailing_bytes(false);
  test_http_close_with_trailing_bytes(true);
  test_linger_releases_slots_and_stop();
  test_linger_deadline_and_admission();
  test_linger_flood(LingerFlood::Saturating);
  test_linger_flood(LingerFlood::Paced);
  test_linger_flood(LingerFlood::Stop);
}

void test_fragmentation_rejected() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  check(expect_opened(server) != 0, "opened for fragmentation");

  const auto frame = client_text("partial", /*fin=*/false);
  grc::rs::socket_send(fd, frame.data(), frame.size());
  const ServerFrame close_frame = read_server_frame(fd);
  check(close_frame.ok && close_frame.opcode == 0x8 && close_frame.payload.size() >= 2 &&
            ((static_cast<std::uint16_t>(close_frame.payload[0]) << 8) | close_frame.payload[1]) == 1002,
        "fragmentation closes with 1002");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_binary_inbound_rejected() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  check(expect_opened(server) != 0, "opened for binary-inbound rejection");

  const auto frame = client_frame(0x2, {1, 2, 3, 4});
  grc::rs::socket_send(fd, frame.data(), frame.size());
  const ServerFrame close_frame = read_server_frame(fd);
  check(close_frame.ok && close_frame.opcode == 0x8 && close_frame.payload.size() >= 2 &&
            ((static_cast<std::uint16_t>(close_frame.payload[0]) << 8) | close_frame.payload[1]) == 1003,
        "binary inbound closes with 1003");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_unmasked_inbound_rejected() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  check(expect_opened(server) != 0, "opened for unmasked rejection");

  const auto frame = client_text("not masked", /*fin=*/true, /*masked=*/false);
  grc::rs::socket_send(fd, frame.data(), frame.size());
  const ServerFrame close_frame = read_server_frame(fd);
  check(close_frame.ok && close_frame.opcode == 0x8 && close_frame.payload.size() >= 2 &&
            ((static_cast<std::uint16_t>(close_frame.payload[0]) << 8) | close_frame.payload[1]) == 1002,
        "unmasked inbound closes with 1002");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_text_too_long() {
  grc::live::Server server;
  auto config = test_server_config();
  config.max_inbound_text = 16;
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  check(expect_opened(server) != 0, "opened for too-long text");

  const auto frame = client_text("this text is longer than sixteen bytes");
  grc::rs::socket_send(fd, frame.data(), frame.size());
  const ServerFrame close_frame = read_server_frame(fd);
  check(close_frame.ok && close_frame.opcode == 0x8 && close_frame.payload.size() >= 2 &&
            ((static_cast<std::uint16_t>(close_frame.payload[0]) << 8) | close_frame.payload[1]) == 1009,
        "over-long text closes with 1009");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_wrong_path_404() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/wrong-path");
  check(hs.status == 404, "wrong path -> 404, got " + std::to_string(hs.status));
  check(wait_events(server, 1, 300).empty(), "a rejected handshake pushes no event");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_missing_subprotocol_400() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", /*subprotocol_header=*/"");
  check(hs.status == 400, "missing subprotocol -> 400, got " + std::to_string(hs.status));
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_malformed_request_400() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const std::string garbage = "not even http\r\n\r\n";
  grc::rs::socket_send(fd, garbage.data(), garbage.size());
  const auto bytes = recv_some(fd);
  const std::string raw(bytes.begin(), bytes.end());
  check(raw.rfind("HTTP/1.1 400", 0) == 0, "malformed request -> 400, got " + raw);
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_max_clients_503() {
  grc::live::Server server;
  auto config = test_server_config();
  config.max_clients = 1;
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);

  const SocketHandle fd1 = connect_loopback(server.port());
  const Handshake hs1 = do_handshake(fd1, "dGhlIHNhbXBsZSBub25jZQ==");
  check(hs1.status == 101, "first client admitted");
  check(expect_opened(server) != 0, "first client opened");

  const SocketHandle fd2 = connect_loopback(server.port());
  const Handshake hs2 = do_handshake(fd2, "AAAAAAAAAAAAAAAAAAAAAA==");
  check(hs2.status == 503, "second client over max_clients -> 503, got " + std::to_string(hs2.status));

  grc::rs::socket_close(fd1);
  grc::rs::socket_close(fd2);
  server.stop(1000);
}

void test_non_loopback_refused() {
  grc::live::Server server;
  auto config = test_server_config();
  config.host = "0.0.0.0";
  std::string error;
  check(!server.start(config, nullptr, &error), "non-loopback host refuses to start");
  check(error == "non-loopback", "non-loopback error reason, got '" + error + "'");

  grc::live::Server server2;
  auto config2 = test_server_config();
  config2.host = "example.com";
  std::string error2;
  check(!server2.start(config2, nullptr, &error2), "a hostname refuses to start");
  check(error2 == "non-loopback", "hostname error reason, got '" + error2 + "'");
}

void test_queued_bytes_safety_net() {
  grc::live::Server server;
  auto config = test_server_config();
  config.max_queued_bytes = 1024;
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "opened for queue limit");

  const std::vector<std::uint8_t> big(4096, 0x42);
  check(!server.send_binary(conn, big), "a single send over max_queued_bytes is refused");
  const auto events = wait_events(server, 1, 2000);
  check(!events.empty() && events.back().kind == grc::live::Event::Closed && events.back().code == 1008,
        "queued-bytes overflow closes with 1008");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

// --- ws-direct: the enqueuing thread's own send (rs_ws.h, Threading). ---

struct SendProbe : grc::live::Server::SendObserverForTest {
  std::atomic<int> direct_sends{0};
  std::atomic<int> whole_sends{0};  // direct sends whose frame the socket took entirely
  std::atomic<int> wakes{0};
  std::atomic<int> closes{0};
  std::thread::id close_thread;                   // read after the Closed event
  std::function<void(SocketHandle)> before_send;  // runs under the server's lock

  void on_direct_send(SocketHandle fd) override {
    ++direct_sends;
    if (before_send) before_send(fd);
  }
  void on_direct_sent(bool whole) override { whole_sends += whole; }
  void on_wake() override { ++wakes; }
  void on_socket_close() override {
    close_thread = std::this_thread::get_id();
    ++closes;
  }
};

struct SendRig {
  SendProbe probe;  // outlives the server
  grc::live::Server server;
  SocketHandle fd = kInvalidSocket;
  std::uint32_t conn = 0;

  SendRig() {
    server.set_send_observer_for_test(&probe);
    std::string error;
    check(server.start(test_server_config(), nullptr, &error), "server starts: " + error);
    fd = connect_loopback(server.port());
    do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
    conn = expect_opened(server);
    check(conn != 0, "opened for a direct send");
  }
  ~SendRig() {
    if (fd != kInvalidSocket) grc::rs::socket_close(fd);
    server.stop(1000);
  }
};

void set_socket_buffer(SocketHandle fd, int option, int bytes) {
  check(::setsockopt(fd, SOL_SOCKET, option, reinterpret_cast<const char *>(&bytes), sizeof(bytes)) == 0,
        "socket buffer size set");
}

std::size_t frame_bytes(std::size_t payload) { return payload + (payload < 126 ? 2 : payload <= 0xFFFF ? 4 : 10); }

// The largest payload whose frame the enqueuing thread still sends itself (4-byte header).
constexpr std::size_t kDirectPayload = grc::live::kDirectSendMaxBytes - 4;

void test_direct_send_leaves_no_wake() {
  SendRig rig;
  rig.probe.before_send = [](SocketHandle fd) { set_socket_buffer(fd, SO_SNDBUF, 1 << 20); };
  std::uint64_t bytes = rig.server.stats(rig.conn).sent_bytes;
  int sends = 0;
  // A kernel may take less than 64 KiB in one call however large its buffer, so only the small
  // frames have to go whole. Any frame wakes the I/O thread exactly when bytes were left over.
  for (const std::size_t len : {std::size_t{3}, std::size_t{1000}, kDirectPayload}) {
    const auto payload = pattern_bytes(len, 3);
    check(rig.server.send_binary(rig.conn, payload), "direct send_binary");
    ++sends;
    bytes += frame_bytes(len);
    const bool whole = rig.probe.whole_sends == sends;
    check(whole || len > 1000, "a small frame goes whole, length " + std::to_string(len));
    check(rig.probe.direct_sends == sends && rig.probe.wakes == (whole ? 0 : 1),
          "a frame sent whole leaves no wake, length " + std::to_string(len));
    // Booked by the sender itself: nothing is left to wait for.
    const auto stats = rig.server.stats(rig.conn);
    check(!whole || (stats.queued_bytes == 0 && stats.sent_bytes == bytes &&
                     stats.sent_messages == std::uint64_t(sends)),
          "a frame sent whole is booked when send_binary returns, length " + std::to_string(len));
    const ServerFrame frame = read_server_frame(rig.fd);
    check(frame.ok && frame.payload == payload, "the direct frame arrives, length " + std::to_string(len));
  }
  check(rig.server.stats(rig.conn).max_queued_bytes == grc::live::kDirectSendMaxBytes,
        "max queued bytes counts a directly sent frame");

  // One byte more takes the I/O thread's path.
  const int wakes = rig.probe.wakes;
  const auto over = pattern_bytes(kDirectPayload + 1, 4);
  check(rig.server.send_binary(rig.conn, over), "send_binary above the direct size");
  check(rig.probe.direct_sends == sends && rig.probe.wakes == wakes + 1, "a frame above 64 KiB is left to the I/O thread");
  const ServerFrame frame = read_server_frame(rig.fd);
  check(frame.ok && frame.payload == over, "the large frame arrives");
}

void test_direct_send_full_buffer() {
  SendRig rig;
  rig.probe.before_send = [](SocketHandle fd) { set_socket_buffer(fd, SO_SNDBUF, 16 << 10); };
  const std::uint64_t base_bytes = rig.server.stats(rig.conn).sent_bytes;
  std::vector<std::vector<std::uint8_t>> sent;
  std::uint64_t bytes = base_bytes;
  auto send = [&](std::size_t len) {
    sent.push_back(pattern_bytes(len, static_cast<std::uint8_t>(sent.size())));
    bytes += frame_bytes(len);
    check(rig.server.send_binary(rig.conn, sent.back()), "send_binary into a filling socket");
  };
  // The client reads nothing, so one of these direct sends has to leave bytes behind.
  while (rig.probe.wakes == 0 && sent.size() < 2000) send(32000);
  check(rig.probe.wakes == 1 && rig.probe.direct_sends == static_cast<int>(sent.size()),
        "a direct send that leaves bytes wakes the I/O thread");
  const int direct = rig.probe.direct_sends;
  // More than the socket buffers hold: the queue stays non-empty for the frames behind it.
  send(4u << 20);
  for (int i = 0; i < 8; ++i) send(1000);
  check(rig.probe.direct_sends == direct, "nothing behind queued bytes is sent directly");
  check(rig.server.stats(rig.conn).queued_bytes > 0, "bytes are queued");

  for (std::size_t i = 0; i < sent.size(); ++i) {
    const ServerFrame frame = read_server_frame(rig.fd);
    check(frame.ok && frame.payload == sent[i], "frame " + std::to_string(i) + " arrives in order");
    if (!frame.ok) return;
  }
  const auto drained = wait_stats_until(
      rig.server, rig.conn, [](const grc::live::Server::ConnStats &s) { return s.queued_bytes == 0; }, 2000);
  check(drained.queued_bytes == 0 && drained.sent_bytes == bytes, "the I/O thread sends the rest, all counted");
  const int wakes = rig.probe.wakes;
  const int whole = rig.probe.whole_sends;
  send(100);
  const int left_over = rig.probe.whole_sends == whole ? 1 : 0;
  check(rig.probe.direct_sends == direct + 1 && rig.probe.wakes == wakes + left_over, "a drained queue is direct again");
  const ServerFrame frame = read_server_frame(rig.fd);
  check(frame.ok && frame.payload == sent.back(), "the frame after the backlog arrives");
}

void test_direct_send_peer_reset() {
  SendRig rig;
  bool reset_seen = false;
  rig.probe.before_send = [&](SocketHandle server_fd) {
    ::linger abort_on_close{};
    abort_on_close.l_onoff = 1;
    ::setsockopt(rig.fd, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char *>(&abort_on_close),
                 sizeof(abort_on_close));
    grc::rs::socket_close(rig.fd);
    rig.fd = kInvalidSocket;
    // The client sent nothing, so any event is the reset having arrived.
    grc::rs::PollEntry entry{server_fd, grc::rs::kPollIn, 0};
    reset_seen = grc::rs::poll_sockets(&entry, 1, 2000) > 0;
  };
  check(rig.server.send_binary(rig.conn, {1, 2, 3}), "a send whose socket fails is still accepted");
  check(reset_seen, "the peer reset had arrived before the send call");
  check(rig.probe.direct_sends == 1 && rig.probe.wakes == 1, "a failed direct send wakes the I/O thread");
  const auto events = wait_events(rig.server, 1, 2000);
  check(events.size() == 1 && events[0].kind == grc::live::Event::Closed && events[0].code == 1006,
        "the reset closes with 1006");
  check(rig.probe.closes == 1 && rig.probe.close_thread != std::this_thread::get_id(),
        "the socket is closed once, not on the sending thread");
  check(!rig.server.send_binary(rig.conn, {4}), "the closed connection refuses a send");
  rig.server.stop(1000);
  check(rig.server.take_events().empty() && rig.probe.closes == 1, "no second close");
}

void test_direct_send_two_threads() {
  SendRig rig;
  rig.probe.before_send = [](SocketHandle fd) { set_socket_buffer(fd, SO_SNDBUF, 64 << 10); };
  constexpr int kThreads = 2;
  constexpr std::uint32_t kEach = 600;
  // Sizes up to 48 KiB, with one in 32 above the direct size so the queued path runs too.
  auto message = [](int thread, std::uint32_t i) {
    const std::size_t len = i % 32 == 31 ? 100000 : 5 + (i * 977u + thread * 131u) % 48000u;
    auto out = pattern_bytes(len, static_cast<std::uint8_t>(thread * 101 + i));
    out[0] = static_cast<std::uint8_t>(thread);
    std::memcpy(out.data() + 1, &i, sizeof(i));
    return out;
  };
  std::atomic<int> refused{0};
  std::vector<std::thread> senders;
  for (int t = 0; t < kThreads; ++t) {
    senders.emplace_back([&, t] {
      for (std::uint32_t i = 0; i < kEach; ++i)
        if (!rig.server.send_binary(rig.conn, message(t, i))) ++refused;
    });
  }
  std::uint32_t next[kThreads] = {};
  bool intact = true;
  for (std::uint32_t i = 0; i < kThreads * kEach && intact; ++i) {
    const ServerFrame frame = read_server_frame(rig.fd);
    intact = frame.ok && frame.opcode == 0x2 && frame.payload.size() >= 5 && frame.payload[0] < kThreads;
    if (!intact) break;
    const int t = frame.payload[0];
    intact = frame.payload == message(t, next[t]++);
  }
  for (auto &sender : senders) sender.join();
  check(intact, "messages from two threads arrive whole and in each thread's order");
  check(refused == 0, "none refused");
  check(rig.probe.direct_sends > 0 && rig.probe.wakes > 0, "both send paths ran");
}

void test_stats_track_sent_bytes() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "opened for stats");

  check(server.send_text(conn, "abc"), "send_text for stats");
  const auto stats = wait_stats_until(
      server, conn, +[](const grc::live::Server::ConnStats &s) { return s.sent_messages >= 1; }, 2000);
  check(stats.sent_messages == 1, "sent_messages == 1");
  check(stats.sent_bytes >= 5, "sent_bytes includes the frame header");
  check(server.stats(999999).sent_messages == 0, "stats() for an unknown connection is zero");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_large_binary_4mib() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "opened for 4 MiB binary");

  const std::size_t len = 4u << 20;
  std::vector<std::uint8_t> payload(len);
  for (std::size_t i = 0; i < len; ++i) payload[i] = static_cast<std::uint8_t>((i * 31 + 7) % 256);
  check(server.send_binary(conn, payload), "send_binary 4 MiB");
  const ServerFrame frame = read_server_frame(fd);
  check(frame.ok && frame.opcode == 0x2 && frame.payload == payload, "4 MiB binary arrives byte-exact");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_stop_closes_open_connections() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");
  check(expect_opened(server) != 0, "opened before stop()");

  server.stop(2000);
  const ServerFrame close_frame = read_server_frame(fd);
  check(close_frame.ok && close_frame.opcode == 0x8 && close_frame.payload.size() >= 2 &&
            ((static_cast<std::uint16_t>(close_frame.payload[0]) << 8) | close_frame.payload[1]) == 1000,
        "stop() sends close 1000 to an open connection");
  std::uint8_t probe;
  check(grc::rs::socket_recv(fd, &probe, 1) == 0, "stop() actually closes the TCP connection");
  grc::rs::socket_close(fd);
}

// --- HTTP GET resource serving. ---

void test_http_get_sizes_byte_exact() {
  FakeResourceSource source;
  const std::size_t sizes[] = {0, 1, 65536, 4u << 20};
  std::string hashes[] = {make_hash('0'), make_hash('1'), make_hash('2'), make_hash('3')};
  for (std::size_t i = 0; i < 4; ++i) source.set(hashes[i], pattern_bytes(sizes[i], static_cast<std::uint8_t>(i)));

  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);

  for (std::size_t i = 0; i < 4; ++i) {
    const SocketHandle fd = connect_loopback(server.port());
    check(fd != kInvalidSocket, "connect for size " + std::to_string(sizes[i]));
    const std::string req = plain_http_request("GET", config.resource_prefix + hashes[i]);
    grc::rs::socket_send(fd, req.data(), req.size());
    const HttpResponse resp = read_http_response(fd);
    check(resp.ok, "response complete for size " + std::to_string(sizes[i]));
    check(resp.status == 200, "200 for size " + std::to_string(sizes[i]) + ": got " + std::to_string(resp.status));
    check(resp.headers.count("content-type") != 0 && resp.headers.at("content-type") == "application/octet-stream",
          "Content-Type for size " + std::to_string(sizes[i]));
    check(resp.headers.count("cache-control") != 0 &&
              resp.headers.at("cache-control") == "private, max-age=31536000, immutable",
          "Cache-Control immutable for size " + std::to_string(sizes[i]));
    check(resp.headers.count("etag") != 0 && resp.headers.at("etag") == "\"" + hashes[i] + "\"",
          "ETag for size " + std::to_string(sizes[i]));
    check(resp.body == pattern_bytes(sizes[i], static_cast<std::uint8_t>(i)),
          "byte-exact body for size " + std::to_string(sizes[i]));
    grc::rs::socket_close(fd);
  }
  server.stop(1000);
}

void test_http_404_unknown_hash() {
  FakeResourceSource source;
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const std::string req = plain_http_request("GET", config.resource_prefix + make_hash('e'));
  grc::rs::socket_send(fd, req.data(), req.size());
  const HttpResponse resp = read_http_response(fd);
  check(resp.ok && resp.status == 404, "unknown hash -> 404, got " + std::to_string(resp.status));
  check(resp.body.empty(), "404 body is empty");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_http_400_malformed_hash() {
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);

  const std::string bad_paths[] = {
      config.resource_prefix,                               // no hash at all
      config.resource_prefix + std::string(63, '0'),         // one short
      config.resource_prefix + std::string(65, '0'),         // one long
      config.resource_prefix + std::string(64, 'A'),         // uppercase
      config.resource_prefix + std::string(63, '0') + "g",   // non-hex
  };
  for (const std::string &path : bad_paths) {
    const SocketHandle fd = connect_loopback(server.port());
    const std::string req = plain_http_request("GET", path);
    grc::rs::socket_send(fd, req.data(), req.size());
    const HttpResponse resp = read_http_response(fd);
    check(resp.ok && resp.status == 400, "malformed hash '" + path + "' -> 400, got " + std::to_string(resp.status));
    grc::rs::socket_close(fd);
  }
  const auto events = wait_events(server, (sizeof(bad_paths) / sizeof(bad_paths[0])), 2000);
  check(events.size() == (sizeof(bad_paths) / sizeof(bad_paths[0])) && events.back().kind == grc::live::Event::HttpGet &&
            events.back().http_status == 400,
        "each malformed hash is also reported as an HttpGet 400 event");
  server.stop(1000);
}

void test_http_405_wrong_method() {
  FakeResourceSource source;
  const std::string hash = make_hash('4');
  source.set(hash, pattern_bytes(16, 7));
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const std::string req = plain_http_request("POST", config.resource_prefix + hash);
  grc::rs::socket_send(fd, req.data(), req.size());
  const HttpResponse resp = read_http_response(fd);
  check(resp.ok && resp.status == 405, "POST -> 405, got " + std::to_string(resp.status));
  check(resp.headers.count("allow") != 0 && resp.headers.at("allow") == "GET", "405 carries Allow: GET");
  const auto events = wait_events(server, 1, 2000);
  check(!events.empty() && events[0].kind == grc::live::Event::HttpGet && events[0].hash == hash &&
            events[0].http_status == 405,
        "405 is also reported as an HttpGet event naming the attempted hash");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

// --- HTTP content coding. ---

void test_negotiate_coding() {
  using grc::live::Coding;
  using grc::live::negotiate_coding;
  const std::vector<Coding> both = {Coding::Zstd, Coding::Gzip};
  check(negotiate_coding("", both) == Coding::Identity, "no header: identity");
  check(negotiate_coding("zstd", {}) == Coding::Identity, "nothing offered: identity");
  check(negotiate_coding("zstd", both) == Coding::Zstd, "zstd");
  check(negotiate_coding("gzip, deflate, br, zstd", both) == Coding::Zstd, "a browser header: the host's order wins");
  check(negotiate_coding("gzip, deflate", both) == Coding::Gzip, "gzip only");
  check(negotiate_coding("br", both) == Coding::Identity, "an unknown coding only");
  check(negotiate_coding("zstd;q=0, gzip", both) == Coding::Gzip, "q=0 refuses zstd");
  check(negotiate_coding("zstd;q=0.5, gzip;q=0.9", {Coding::Zstd}) == Coding::Zstd, "a positive q is acceptable");
  check(negotiate_coding("*", both) == Coding::Zstd, "* accepts the first offered");
  check(negotiate_coding("*;q=0", both) == Coding::Identity, "*;q=0 refuses all");
  check(negotiate_coding("gzip;q=0, *", both) == Coding::Zstd, "* covers the unnamed zstd");
  check(negotiate_coding("ZSTD , GZIP", {Coding::Gzip}) == Coding::Gzip, "case and spaces");
  check(negotiate_coding("identity", both) == Coding::Identity, "identity only");
}

std::vector<std::uint8_t> compressible_bytes(std::size_t len) {
  std::vector<std::uint8_t> out(len);
  for (std::size_t i = 0; i < len; ++i) out[i] = static_cast<std::uint8_t>((i / 64) % 7);
  return out;
}

void test_http_content_coding() {
  CodedResourceSource source;
  const std::string hash = make_hash('a');
  const std::vector<std::uint8_t> identity = compressible_bytes(100000);
  source.set(hash, identity);
  const std::string tiny = make_hash('b');
  source.set(tiny, pattern_bytes(40, 3));  // random-ish: never smaller coded

  grc::live::Server server;
  auto config = test_server_config();
  config.codings = {grc::live::Coding::Zstd};
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);
  const std::string path = config.resource_prefix + hash;

  const SocketHandle fd = connect_loopback(server.port());
  // 1. zstd negotiated.
  std::string req = plain_http_request("GET", path, {{"Accept-Encoding", "gzip, zstd"}});
  grc::rs::socket_send(fd, req.data(), req.size());
  HttpResponse resp = read_http_response(fd);
  check(resp.ok && resp.status == 200, "coded GET is 200");
  check(resp.headers.at("content-encoding") == "zstd", "Content-Encoding zstd");
  check(resp.headers.at("vary") == "Accept-Encoding", "Vary: Accept-Encoding");
  check(resp.headers.at("etag") == "\"" + hash + "-zstd\"", "per-coding ETag, got " + resp.headers.at("etag"));
  check(resp.headers.at("content-length") == std::to_string(resp.body.size()), "Content-Length is the coded length");
  check(resp.body.size() < identity.size() / 10, "the body is coded (smaller)");
  std::vector<std::uint8_t> decoded;
  check(grc::rs::http_coding::zstd_decompress(resp.body.data(), resp.body.size(), &decoded) && decoded == identity,
        "the coded body decodes to the identity bytes");
  const std::size_t coded_size = resp.body.size();
  // 2. No Accept-Encoding: identity, still Vary.
  req = plain_http_request("GET", path);
  grc::rs::socket_send(fd, req.data(), req.size());
  resp = read_http_response(fd);
  check(resp.ok && resp.status == 200 && resp.body == identity, "no Accept-Encoding: identity bytes");
  check(resp.headers.count("content-encoding") == 0, "no Content-Encoding on identity");
  check(resp.headers.at("etag") == "\"" + hash + "\"" && resp.headers.at("vary") == "Accept-Encoding",
        "identity ETag and Vary");
  // 3. gzip is not offered by this host.
  req = plain_http_request("GET", path, {{"Accept-Encoding", "gzip"}});
  grc::rs::socket_send(fd, req.data(), req.size());
  resp = read_http_response(fd);
  check(resp.ok && resp.body == identity && resp.headers.count("content-encoding") == 0,
        "a coding the host does not offer is identity");
  // 4. If-None-Match: identity and either coding's validator match; 304 carries the matched one.
  // TDR: a 304 is decided before any body is fetched (no compression, no inflate).
  const int before_304 = source.compressions;
  for (const std::string &tag : {"\"" + hash + "\"", "\"" + hash + "-zstd\"", "\"" + hash + "-gzip\""}) {
    req = plain_http_request("GET", path, {{"Accept-Encoding", "zstd"}, {"If-None-Match", "\"x\", " + tag}});
    grc::rs::socket_send(fd, req.data(), req.size());
    resp = read_http_response(fd);
    check(resp.ok && resp.status == 304 && resp.body.empty() && resp.headers.at("etag") == tag &&
              resp.headers.at("vary") == "Accept-Encoding",
          "304 for " + tag);
  }
  check(source.compressions == before_304, "a 304 touches no body");
  // 5. A body that is not smaller is served as identity.
  req = plain_http_request("GET", config.resource_prefix + tiny, {{"Accept-Encoding", "zstd"}});
  grc::rs::socket_send(fd, req.data(), req.size());
  resp = read_http_response(fd);
  check(resp.ok && resp.status == 200 && resp.headers.count("content-encoding") == 0 &&
            resp.headers.at("etag") == "\"" + tiny + "\"",
        "an incompressible body falls back to identity");
  grc::rs::socket_close(fd);
  // 6. Events: coding and coded bytes.
  const auto events = wait_events(server, 8, 2000);
  int coded_events = 0;
  for (const auto &e : events) {
    if (e.kind == grc::live::Event::HttpGet && e.http_status == 200 && e.coding == "zstd") {
      ++coded_events;
      check(e.bytes == identity.size() && e.coded_bytes == coded_size, "event: identity and coded bytes");
    }
  }
  check(coded_events == 1, "exactly one zstd 200 event");
  server.stop(1000);
}

// A GRT1-shaped body of `len` compressible data bytes (what code_at_rest() codes).
grc::rs::PayloadPtr grt1_body(std::size_t len, bool compressible) {
  std::vector<std::uint8_t> b = {'G', 'R', 'T', '1', '\r', '\n', 0x1a, '\n', 2, 0, 0, 0, '{', '}'};
  for (int shift = 0; shift < 32; shift += 8) b.push_back(static_cast<std::uint8_t>((len >> shift) & 0xff));
  std::vector<std::uint8_t> data = compressible_bytes(len);
  if (!compressible) {
    std::uint32_t x = 0x9e3779b9u;  // xorshift32: incompressible
    for (std::uint8_t &v : data) {
      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      v = static_cast<std::uint8_t>(x);
    }
  }
  b.insert(b.end(), data.begin(), data.end());
  return std::make_shared<grc::rs::PayloadBytes>(std::move(b));
}

void test_texture_at_rest_zstd() {
  using namespace grc::rs;
  const RestConfig previous = rest_config();
  RestConfig rest;
  rest.coding = RestCoding::Zstd;
  set_rest_config(rest);

  const PayloadPtr identity = grt1_body(150000, true);
  const auto encode = [&](int level) {
    PageBytes out(ZSTD_compressBound(identity->size()));
    const std::size_t size = ZSTD_compress(out.data(), out.size(), identity->data(), identity->size(), level);
    check(!ZSTD_isError(size), "reference Zstd encoding succeeds");
    out.resize(size);
    return out;
  };
  const auto level2 = encode(2);
  const auto level3 = encode(3);
  check(level2 != level3, "GRT1 fixture distinguishes Zstd levels 2 and 3");

  PayloadPtr stored = identity;
  code_at_rest(&stored);
  check(stored->rest == RestCoding::Zstd && stored->size() < identity->size(), "GRT1 stored as smaller Zstd");
  check(*stored == level2, "GRT1 uses Zstd level 2 at rest");
  const auto decoded = identity_of(stored, InflateSite::Get);
  check(decoded && *decoded == *identity, "GRT1 round-trips through at-rest Zstd");

  PageBytes default_zstd;
  check(http_coding::zstd_compress(identity->data(), identity->size(), &default_zstd) && default_zstd == level3,
        "default Zstd coding uses level 3");

  const PayloadPtr noise = grt1_body(4000, false);
  stored = noise;
  code_at_rest(&stored);
  check(stored == noise && stored->rest_tried, "incompressible GRT1 stays identity after the coding attempt");
  set_rest_config(previous);
}

// The test's own sibling pool: queued work runs only when the test says so.
struct ManualPool {
  std::mutex m;
  std::vector<std::function<void()>> queue;
  bool refuse = false;  // set while nothing submits
  grc::rs::SiblingSubmit submit() {
    return [this](std::function<void()> work) {
      std::lock_guard<std::mutex> lock(m);
      if (refuse) return false;
      queue.push_back(std::move(work));
      return true;
    };
  }
  std::size_t size() {
    std::lock_guard<std::mutex> lock(m);
    return queue.size();
  }
  void run_all() {
    std::vector<std::function<void()>> work;
    {
      std::lock_guard<std::mutex> lock(m);
      work.swap(queue);
    }
    for (auto &w : work) w();
  }
  void run_one() {
    std::function<void()> work;
    {
      std::lock_guard<std::mutex> lock(m);
      if (queue.empty()) return;
      work = std::move(queue.front());
      queue.erase(queue.begin());
    }
    work();
  }
  void drop_all() {  // what a stopping pool does: the work is destroyed without running
    std::vector<std::function<void()>> work;
    {
      std::lock_guard<std::mutex> lock(m);
      work.swap(queue);
    }
  }
};

void test_parse_http_codings() {
  using grc::live::Coding;
  using grc::live::parse_http_codings;
  std::vector<Coding> out;
  std::string error;
  const std::vector<Coding> zg = {Coding::Zstd, Coding::Gzip};
  check(parse_http_codings(nullptr, &out, &error) && out == zg, "codings: unset is zstd,gzip");
  check(parse_http_codings("", &out, &error) && out == zg, "codings: empty is zstd,gzip");
  check(parse_http_codings("off", &out, &error) && out.empty(), "codings: off is none");
  check(parse_http_codings("zstd", &out, &error) && out == std::vector<Coding>{Coding::Zstd}, "codings: zstd");
  check(parse_http_codings("gzip", &out, &error) && out == std::vector<Coding>{Coding::Gzip}, "codings: gzip");
  check(parse_http_codings("gzip,zstd", &out, &error) && out == std::vector<Coding>{Coding::Gzip, Coding::Zstd},
        "codings: gzip,zstd keeps its order");
  check(parse_http_codings(" zstd , gzip ", &out, &error) && out == zg, "codings: spaces around entries");
  for (const char *bad : {"br", "zstd,br", "zstd,zstd", "zstd,", ",gzip", "off,zstd", "ZSTD", "identity"}) {
    out = zg;
    error.clear();
    check(!parse_http_codings(bad, &out, &error) && out.empty() &&
              error.find("invalid GRC_HTTP_ENCODING=") == 0,
          std::string("codings: refuses '") + bad + "'");
  }
  // The default list against real browser headers.
  check(grc::live::negotiate_coding("gzip, deflate", zg) == Coding::Gzip, "default: plain-http LAN Chromium gets gzip");
  check(grc::live::negotiate_coding("gzip, deflate, br, zstd", zg) == Coding::Zstd, "default: https Chromium gets zstd");
  check(grc::live::negotiate_coding("gzip;q=1, zstd;q=0.1", zg) == Coding::Zstd, "default: any positive q, host order wins");
  check(grc::live::negotiate_coding("deflate", zg) == Coding::Identity, "default: neither is identity");
}

// Waits (bounded) until `n` GETs in all have followed a sibling encode: the request reached the
// server and is attached, so the test can move the encode on without racing the request.
bool wait_streamed(std::uint64_t n) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (grc::rs::rest_stats().sibling.streamed < n) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

void test_http_dual_coding_sibling() {
  using grc::live::Coding;
  grc::rs::RestConfig rest;
  rest.coding = grc::rs::RestCoding::Zstd;
  rest.sibling = grc::rs::RestCoding::Gzip;
  grc::rs::set_rest_config(rest);
  grc::rs::reset_rest_stats();
  const auto get_inflates = [] {
    return grc::rs::rest_stats().inflate[static_cast<std::size_t>(grc::rs::InflateSite::Get)].count;
  };

  const grc::rs::PayloadPtr identity_a = grt1_body(200000, true);
  grc::rs::PayloadPtr a = identity_a;
  grc::rs::code_at_rest(&a);
  grc::rs::PayloadPtr b = grt1_body(100000, true);
  const std::vector<std::uint8_t> identity_b(b->begin(), b->end());
  grc::rs::code_at_rest(&b);
  grc::rs::PayloadPtr noise = grt1_body(4000, false);  // zstd cannot shrink noise: identity at rest
  grc::rs::code_at_rest(&noise);
  check(a->coded() && b->coded() && !noise->coded(), "dual: bodies coded at rest as zstd (noise stays identity)");
  const std::string ha = make_hash('d'), hb = make_hash('e'), hn = make_hash('f');

  grc::rs::ServedResources served;
  ManualPool pool;
  served.set_sibling_submit(pool.submit());
  grc::rs::PayloadMap map = {{ha, a}, {hn, noise}};
  std::vector<grc::rs::ServeEvent> events;
  served.pin({&map}, 1, &events);
  check(pool.size() == 0, "dual: a pin queues no encode, got " + std::to_string(pool.size()));

  grc::live::Server server;
  auto config = test_server_config();
  config.codings = {Coding::Zstd, Coding::Gzip};
  std::string error;
  check(server.start(config, &served, &error), "dual server starts: " + error);
  const std::string lan = "gzip, deflate";  // Chromium to a plain-http LAN host

  // 1. zstd to a zstd client: the stored body.
  const SocketHandle z = connect_loopback(server.port());
  std::string req = plain_http_request("GET", config.resource_prefix + ha, {{"Accept-Encoding", "gzip, deflate, br, zstd"}});
  grc::rs::socket_send(z, req.data(), req.size());
  HttpResponse resp = read_http_response(z);
  check(resp.ok && resp.status == 200 && resp.headers["content-encoding"] == "zstd" &&
            resp.headers["etag"] == "\"" + ha + "-zstd\"" && resp.headers["vary"] == "Accept-Encoding" &&
            resp.body.size() == a->size() && std::equal(resp.body.begin(), resp.body.end(), a->begin()),
        "dual: a zstd client gets the stored zstd body");
  check(pool.size() == 0, "dual: a zstd GET starts no gzip encode");

  // 2. A LAN GET before the encode even ran: answered at once with a chunked gzip response that
  // follows the one encode, and decodes to the identity. A carrier (whole bodies only) gets none.
  check(served.lookup_coded(ha, Coding::Gzip) == nullptr && grc::rs::rest_stats().sibling.misses == 1,
        "dual: a carrier asking before it is made gets none (a miss)");
  check(pool.size() == 1, "dual: the carrier's miss starts the encode for a later request");
  grc::rs::set_sibling_tuning(1, 16384, 2);  // 13 blocks for a 200 kB identity
  server.take_events();  // step 1's
  const SocketHandle g = connect_loopback(server.port());
  req = plain_http_request("GET", config.resource_prefix + ha, {{"Accept-Encoding", lan}});
  grc::rs::socket_send(g, req.data(), req.size());
  HttpResponse followed;
  std::thread reader([&] { followed = read_http_response(g); });
  check(wait_streamed(1), "dual: the gzip GET follows the queued encode");
  const std::vector<grc::live::Event> head_events = wait_events(server, 1, 100);
  check(head_events.empty() && pool.size() == 1,
        "dual: the follower waits on the encode, not on the server (no event until it ends)");
  pool.run_all();
  reader.join();
  std::vector<std::uint8_t> decoded;
  check(followed.ok && followed.status == 200 && followed.chunked && followed.chunks == 13 &&
            followed.headers["content-encoding"] == "gzip" && followed.headers.count("content-length") == 0 &&
            followed.headers["etag"] == "\"" + ha + "-gzip\"" && followed.headers["vary"] == "Accept-Encoding" &&
            grc::rs::http_coding::gzip_decompress(followed.body.data(), followed.body.size(), &decoded) &&
            decoded.size() == identity_a->size() && std::equal(decoded.begin(), decoded.end(), identity_a->begin()),
        "dual: a gzip GET during the encode follows it: chunked gzip, one chunk per block, the identity");
  const std::vector<grc::live::Event> follow_events = wait_events(server, 1, 2000);
  check(follow_events.size() == 1 && follow_events[0].kind == grc::live::Event::HttpGet &&
            follow_events[0].http_status == 200 && follow_events[0].coding == "gzip" &&
            follow_events[0].bytes == identity_a->size() && follow_events[0].coded_bytes == followed.body.size(),
        "dual: the followed GET is one HttpGet event at its end, with the gzip bytes sent");
  check(grc::rs::rest_stats().sibling.streamed == 1 && grc::rs::rest_stats().sibling.misses == 1 &&
            get_inflates() == 0,
        "dual: counted as streamed, no miss, no identity inflate");
  grc::rs::set_sibling_tuning(0, 0, 0);

  // 3. Once made: the kept body with Content-Length (the same bytes the follower got); 304 per coding.
  req = plain_http_request("GET", config.resource_prefix + ha, {{"Accept-Encoding", lan}});
  grc::rs::socket_send(g, req.data(), req.size());
  resp = read_http_response(g);
  check(resp.body == followed.body, "dual: the kept gzip body is the followed stream, byte for byte");
  decoded.clear();
  check(resp.ok && resp.status == 200 && !resp.chunked && resp.headers["content-encoding"] == "gzip" &&
            resp.headers["etag"] == "\"" + ha + "-gzip\"" && resp.headers["vary"] == "Accept-Encoding" &&
            resp.headers["content-length"] == std::to_string(resp.body.size()) &&
            resp.body.size() < identity_a->size() &&
            grc::rs::http_coding::gzip_decompress(resp.body.data(), resp.body.size(), &decoded) &&
            decoded.size() == identity_a->size() && std::equal(decoded.begin(), decoded.end(), identity_a->begin()),
        "dual: a gzip GET after the encode gets the gzip body, decoding to the identity");
  req = plain_http_request("GET", config.resource_prefix + ha,
                           {{"Accept-Encoding", lan}, {"If-None-Match", "\"" + ha + "-gzip\""}});
  grc::rs::socket_send(g, req.data(), req.size());
  resp = read_http_response(g);
  check(resp.ok && resp.status == 304 && resp.body.empty() && resp.headers["etag"] == "\"" + ha + "-gzip\"" &&
            resp.headers["vary"] == "Accept-Encoding",
        "dual: 304 for the gzip validator");
  req = plain_http_request("GET", config.resource_prefix + ha,
                           {{"Accept-Encoding", "zstd"}, {"If-None-Match", "\"" + ha + "-zstd\""}});
  grc::rs::socket_send(z, req.data(), req.size());
  resp = read_http_response(z);
  check(resp.ok && resp.status == 304 && resp.headers["etag"] == "\"" + ha + "-zstd\"", "dual: 304 for the zstd validator");
  grc::rs::RestStats st = grc::rs::rest_stats();
  check(st.sibling.made == 1 && st.sibling.misses == 1 && get_inflates() == 0 &&
            st.inflate[static_cast<std::size_t>(grc::rs::InflateSite::Sibling)].count == 1 &&
            st.sibling.in_bytes == identity_a->size() && st.sibling.out_bytes > 0,
        "dual: one gzip body made from one inflate; no further GET inflated");

  // 4. Carriers: either coded body, and lookup_coded_body (the WT path) never inflates.
  check(served.lookup_coded(ha, Coding::Gzip) != nullptr && served.lookup_coded(ha, Coding::Zstd) == a,
        "dual: a carrier gets either coded body");
  grc::live::ResourceBody body;
  check(served.lookup_coded_body(ha, Coding::Gzip, &body) && body.coding == Coding::Gzip && body.bytes != nullptr &&
            body.identity_bytes == identity_a->size() && get_inflates() == 0,
        "dual: lookup_coded_body answers the gzip body and the identity size without inflating");
  grc::rs::RestCensus census;
  std::unordered_set<const void *> seen;
  served.census(&census, &seen);
  check(census.siblings == 1 && census.sibling_bytes == st.sibling.out_bytes && census.identity_bytes_held == 0,
        "dual: the census counts the gzip body, no identity held");

  // 4b. A `block` variant (GRT1 with a block format's meta, BC data) takes the same streamed path:
  // a gzip GET during its encode follows it, and the body gunzips to bytes hashing to its name.
  {
    std::vector<std::uint8_t> bc(256 * 1024);
    std::uint32_t x = 88172645u;
    for (std::size_t i = 0; i < bc.size(); i += 16) {
      // DXT5-like 16-byte blocks: a few distinct endpoint pairs, noisy index bits.
      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      for (std::size_t k = 0; k < 8; ++k) bc[i + k] = static_cast<std::uint8_t>((x % 7) * 37 + k);
      for (std::size_t k = 8; k < 16; ++k) bc[i + k] = static_cast<std::uint8_t>((x >> (k * 2)) & 0x55);
    }
    const std::string meta = "{\"type\":\"texture-2d\",\"format\":\"DXT5\",\"width\":512,\"height\":512,"
                             "\"mipmaps\":false,\"data_bytes\":" + std::to_string(bc.size()) + "}";
    std::vector<std::uint8_t> k = {'G', 'R', 'T', '1', '\r', '\n', 0x1a, '\n'};
    for (int shift = 0; shift < 32; shift += 8) k.push_back(static_cast<std::uint8_t>((meta.size() >> shift) & 0xff));
    k.insert(k.end(), meta.begin(), meta.end());
    for (int shift = 0; shift < 32; shift += 8) k.push_back(static_cast<std::uint8_t>((bc.size() >> shift) & 0xff));
    k.insert(k.end(), bc.begin(), bc.end());
    grc::Sha256 sha;
    sha.update(k.data(), k.size());
    const std::string hk = grc::sha256_hex(sha.finish());
    grc::rs::PayloadPtr block = std::make_shared<grc::rs::PayloadBytes>(k.begin(), k.end());
    grc::rs::code_at_rest(&block);
    check(block->coded() && block->identity_size() == k.size(), "block: the BC body is zstd at rest");
    grc::rs::PayloadMap map_k = {{ha, a}, {hk, block}};
    served.pin({&map_k}, 3, &events);
    check(pool.size() == 0, "block: its pin queues no encode");
    grc::rs::set_sibling_tuning(3, 65536, 3);
    server.take_events();
    const SocketHandle kf = connect_loopback(server.port());
    req = plain_http_request("GET", config.resource_prefix + hk, {{"Accept-Encoding", lan}});
    grc::rs::socket_send(kf, req.data(), req.size());
    HttpResponse kr;
    std::thread kreader([&] { kr = read_http_response(kf); });
    check(wait_streamed(2), "block: the gzip GET follows the BC body's queued encode");
    pool.run_all();
    kreader.join();
    std::vector<std::uint8_t> kd;
    grc::Sha256 ksha;
    const bool gunzipped = grc::rs::http_coding::gzip_decompress(kr.body.data(), kr.body.size(), &kd);
    if (gunzipped) ksha.update(kd.data(), kd.size());
    check(kr.ok && kr.chunked && kr.chunks == (k.size() + 65535) / 65536 && kr.headers["content-encoding"] == "gzip" &&
              kr.headers["etag"] == "\"" + hk + "-gzip\"" && gunzipped && grc::sha256_hex(ksha.finish()) == hk &&
              kr.body.size() < block->size() * 2,
          "block: a gzip GET during the BC body's encode follows it and gunzips to bytes hashing to its name (" +
              std::to_string(k.size()) + " identity, " + std::to_string(block->size()) + " zstd, " +
              std::to_string(kr.body.size()) + " gzip)");
    grc::rs::socket_close(kf);
    grc::rs::set_sibling_tuning(0, 0, 0);
  }

  // 5. A dropped encode (the pool stopped first) while a GET follows it: that response is cut
  // short (the connection closes, no hang), and the identity is served from then on.
  grc::rs::PayloadMap map_b = {{ha, a}, {hb, b}, {hn, noise}};
  served.pin({&map_b}, 3, &events);
  check(pool.size() == 0, "dual: a newly pinned body queues no encode");
  const SocketHandle cut = connect_loopback(server.port());
  req = plain_http_request("GET", config.resource_prefix + hb, {{"Accept-Encoding", lan}});
  grc::rs::socket_send(cut, req.data(), req.size());
  HttpResponse cut_resp;
  std::thread cut_reader([&] { cut_resp = read_http_response(cut); });
  check(wait_streamed(3), "dual: the gzip GET follows the encode about to be dropped");
  const auto t_drop = std::chrono::steady_clock::now();
  pool.drop_all();
  cut_reader.join();
  const auto cut_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_drop).count();
  check(!cut_resp.ok && cut_resp.status == 200 && cut_resp.chunked && cut_ms < 2000,
        "dual: a follower of a dropped encode is ended by a close, not left hanging (" + std::to_string(cut_ms) +
            " ms, status " + std::to_string(cut_resp.status) + (cut_resp.ok ? " ok" : " cut") +
            (cut_resp.chunked ? " chunked" : " length") + " " + cut_resp.headers["content-encoding"] + ")");
  grc::rs::socket_close(cut);
  check(grc::rs::rest_stats().sibling.dropped == 1, "dual: the dropped encode is counted");
  req = plain_http_request("GET", config.resource_prefix + hb, {{"Accept-Encoding", lan}});
  grc::rs::socket_send(g, req.data(), req.size());
  resp = read_http_response(g);
  check(resp.ok && resp.status == 200 && resp.headers.count("content-encoding") == 0 &&
            resp.headers["etag"] == "\"" + hb + "\"" && resp.body == identity_b && pool.size() == 0,
        "dual: after a dropped encode a gzip GET gets the identity and starts nothing");

  // 6. A body held as identity is served as identity, without encoding.
  req = plain_http_request("GET", config.resource_prefix + hn, {{"Accept-Encoding", lan}});
  grc::rs::socket_send(g, req.data(), req.size());
  resp = read_http_response(g);
  check(resp.ok && resp.headers.count("content-encoding") == 0 && pool.size() == 0,
        "dual: an identity-at-rest body is served identity");
  for (SocketHandle fd : {z, g}) grc::rs::socket_close(fd);
  server.stop(1000);

  // 7. One coding only (GRC_HTTP_ENCODING=zstd): a pin queues nothing, a gzip GET is the identity.
  rest.sibling = grc::rs::RestCoding::Identity;
  grc::rs::set_rest_config(rest);
  grc::rs::PayloadPtr c = grt1_body(50000, true);
  grc::rs::code_at_rest(&c);
  grc::rs::ServedResources single;
  single.set_sibling_submit(pool.submit());
  grc::rs::PayloadMap map_c = {{ha, c}};
  single.pin({&map_c}, 1, &events);
  check(pool.size() == 0, "single coding: a pin queues no encode");
  grc::live::Server server1;
  config.codings = {Coding::Zstd};
  check(server1.start(config, &single, &error), "single-coding server starts: " + error);
  const SocketHandle s1 = connect_loopback(server1.port());
  req = plain_http_request("GET", config.resource_prefix + ha, {{"Accept-Encoding", lan}});
  grc::rs::socket_send(s1, req.data(), req.size());
  resp = read_http_response(s1);
  check(resp.ok && resp.status == 200 && resp.headers.count("content-encoding") == 0 &&
            resp.body.size() == c->identity_size(),
        "single coding: a gzip GET gets the identity");
  grc::rs::socket_close(s1);
  server1.stop(1000);
  grc::rs::set_rest_config(grc::rs::RestConfig());
}

// A distinct coded GRT1 body per size, with its identity bytes.
struct CodedBody {
  explicit CodedBody(std::size_t size, char name) : hash(make_hash(name)), body(grt1_body(size, true)) {
    identity.assign(body->begin(), body->end());
    grc::rs::code_at_rest(&body);
    check(body->coded(), "on demand: the body is coded at rest");
  }
  bool made() const { return grc::rs::sibling_held_bytes(body) != 0; }
  std::string hash;
  grc::rs::PayloadPtr body;
  std::vector<std::uint8_t> identity;
};

void test_http_sibling_on_demand() {
  using grc::live::Coding;
  grc::rs::RestConfig rest;
  rest.coding = grc::rs::RestCoding::Zstd;
  rest.sibling = grc::rs::RestCoding::Gzip;
  grc::rs::set_rest_config(rest);
  grc::rs::reset_rest_stats();
  const auto stats = [] { return grc::rs::rest_stats().sibling; };
  std::vector<grc::rs::ServeEvent> events;
  std::string error;
  const CodedBody a(150000, 'a'), b(90000, 'b'), c(80000, 'c'), d(70000, 'd'), h(60000, 'e');

  // Over HTTP: nothing until a GET needs gzip, then one encode however many GETs follow it.
  {
    grc::rs::ServedResources served;
    ManualPool pool;
    served.set_sibling_submit(pool.submit());
    grc::rs::PayloadMap map = {{a.hash, a.body}, {b.hash, b.body}};
    served.pin({&map}, 1, &events);
    served.retire(map, {}, 1, &events);
    served.set_hinted({{h.hash, h.body}});
    check(pool.size() == 0, "on demand: published and hinted bodies queue no encode");
    grc::live::Server server;
    auto config = test_server_config();
    config.codings = {Coding::Zstd, Coding::Gzip};
    check(server.start(config, &served, &error), "on demand: server starts: " + error);
    const auto get = [&](const std::string &hash, const std::string &accept) {
      const SocketHandle s = connect_loopback(server.port());
      const std::string req = plain_http_request("GET", config.resource_prefix + hash, {{"Accept-Encoding", accept}});
      grc::rs::socket_send(s, req.data(), req.size());
      HttpResponse out = read_http_response(s);
      grc::rs::socket_close(s);
      return out;
    };
    check(get(a.hash, "zstd, gzip").headers["content-encoding"] == "zstd" && pool.size() == 0,
          "on demand: a GET that takes the stored coding starts no encode");
    HttpResponse first, second;
    std::thread t1([&] { first = get(a.hash, "gzip, deflate"); });
    std::thread t2([&] { second = get(a.hash, "gzip, deflate"); });
    check(wait_streamed(2) && pool.size() == 1, "on demand: two concurrent GETs follow one queued encode");
    pool.run_all();
    t1.join();
    t2.join();
    for (const HttpResponse *r : {&first, &second}) {
      std::vector<std::uint8_t> decoded;
      check(r->ok && r->status == 200 && r->chunked &&
                grc::rs::http_coding::gzip_decompress(r->body.data(), r->body.size(), &decoded) &&
                decoded == a.identity,
            "on demand: a GET that waited for no encode gets a whole gzip member of the identity");
    }
    check(stats().made == 1 && stats().misses == 0, "on demand: one encode, no miss");
    pool.refuse = true;
    const HttpResponse refused = get(b.hash, "gzip, deflate");
    check(refused.ok && refused.status == 200 && refused.headers.count("content-encoding") == 0 &&
              refused.body == b.identity && stats().misses == 1 && stats().dropped == 1,
          "on demand: a refused encode is answered identity and counted a miss");
    server.stop(1000);
  }

  // A whole-body viewer: held bodies are queued when the first opens, new ones as they are served.
  {
    const CodedBody e(50000, 'f'), f(45000, '1'), g(40000, '2'), hinted(35000, '3'), late(30000, '4');
    grc::rs::ServedResources served;
    ManualPool pool;
    served.set_sibling_submit(pool.submit());
    grc::rs::PayloadMap map = {{e.hash, e.body}};
    served.pin({&map}, 1, &events);
    served.set_hinted({{hinted.hash, hinted.body}});
    served.whole_body_viewer(true);
    check(pool.size() == 2, "whole-body viewer: the first queues the current and the hinted body");
    served.whole_body_viewer(true);
    check(pool.size() == 2, "whole-body viewer: a second queues nothing again");
    served.whole_body_viewer(false);
    grc::rs::PayloadMap map2 = {{e.hash, e.body}, {f.hash, f.body}};
    served.pin({&map2}, 2, &events);
    check(pool.size() == 3, "whole-body viewer: still eager while one of two remains");
    served.set_hinted({{hinted.hash, hinted.body}, {late.hash, late.body}});
    check(pool.size() == 4 && served.hinted_siblings_queued() == 2, "whole-body viewer: a new hint is queued");
    const CodedBody again(30000, '4');  // the same content in another allocation
    check(again.hash == late.hash && again.body != late.body, "whole-body viewer: one hash, two bodies");
    served.set_hinted({{hinted.hash, hinted.body}, {late.hash, again.body}});
    check(pool.size() == 5, "whole-body viewer: a hinted body that replaces another is queued");
    served.whole_body_viewer(false);
    grc::rs::PayloadMap map3 = {{e.hash, e.body}, {f.hash, f.body}, {g.hash, g.body}};
    served.pin({&map3}, 3, &events);
    check(pool.size() == 5, "whole-body viewer: on demand again after the last closes");
    pool.run_one();
    pool.run_one();
    check(e.made() && f.made() && !hinted.made() && !late.made(),
          "whole-body viewer: published bodies are encoded before hinted ones");
    pool.run_all();
    check(hinted.made() && late.made() && again.made() && !g.made(), "whole-body viewer: every queued body is encoded");
    grc::live::ResourceBody body;
    check(served.lookup_coded_body(f.hash, Coding::Gzip, &body) && body.bytes != nullptr,
          "whole-body viewer: a carrier request finds the body made ahead");
    grc::live::ResourceBody miss;
    check(served.lookup_coded_body(g.hash, Coding::Gzip, &miss) && miss.bytes == nullptr && pool.size() == 1,
          "whole-body viewer: a carrier request that misses starts the encode");
    pool.run_all();
    check(g.made(), "whole-body viewer: ...for the next request");
  }

  // Order: a GET's encode runs before the ones made ahead, and each body is encoded once.
  {
    grc::rs::ServedResources served;
    ManualPool pool;
    served.set_sibling_submit(pool.submit());
    served.whole_body_viewer(true);
    grc::rs::PayloadMap map = {{c.hash, c.body}, {d.hash, d.body}};
    served.pin({&map}, 1, &events);
    check(pool.size() == 2, "order: two bodies queued ahead");
    const std::uint64_t made = stats().made;
    const std::uint64_t in_bytes = stats().in_bytes;
    const grc::live::ResourceBody followed = served.lookup_body(d.hash, Coding::Gzip);
    check(followed.stream != nullptr && pool.size() == 2, "order: a GET follows the waiting encode, submitting none");
    served.set_hinted({{h.hash, h.body}});
    served.whole_body_viewer(false);
    check(served.lookup_body(h.hash, Coding::Gzip).stream != nullptr && pool.size() == 3,
          "order: a GET of a hinted body moves it too");
    pool.run_one();
    check(d.made() && !c.made() && !h.made(), "order: the requested body is encoded first");
    pool.run_one();
    check(h.made() && !c.made(), "order: then the next requested one");
    pool.run_all();
    check(c.made() && stats().made == made + 3 &&
              stats().in_bytes == in_bytes + c.identity.size() + d.identity.size() + h.identity.size(),
          "order: each body is encoded exactly once");
    // Dropped turns take every waiting encode with them.
    const CodedBody x(25000, '5'), y(20000, '6');
    served.whole_body_viewer(true);
    grc::rs::PayloadMap map2 = {{c.hash, c.body}, {d.hash, d.body}, {x.hash, x.body}, {y.hash, y.body}};
    served.pin({&map2}, 2, &events);
    const grc::live::ResourceBody cut = served.lookup_body(y.hash, Coding::Gzip);
    const std::uint64_t dropped = stats().dropped;
    pool.run_one();
    check(y.made() && cut.stream != nullptr && cut.stream->state() == grc::rs::BodyStream::State::Done,
          "drop: the promoted encode ran");
    pool.drop_all();
    check(stats().dropped == dropped + 1 && served.lookup_body(x.hash, Coding::Gzip).bytes != nullptr &&
              served.lookup_body(x.hash, Coding::Gzip).coding == Coding::Identity,
          "drop: the encode left waiting ends as failed and its body is served identity");
  }

  // A waiting turn holds neither a retired body nor its finished sibling.
  {
    grc::rs::ServedResources served;
    ManualPool pool;
    served.set_sibling_submit(pool.submit());
    served.whole_body_viewer(true);
    const CodedBody first(65000, '7');
    auto second = std::make_unique<CodedBody>(75000, '8');
    const std::string second_hash = second->hash;
    grc::rs::PayloadMap map = {{first.hash, first.body}, {second_hash, second->body}};
    served.pin({&map}, 1, &events);
    served.retire(map, {}, 1, &events);
    check(served.lookup_body(second_hash, Coding::Gzip).stream != nullptr && pool.size() == 2,
          "retired: a GET promotes the second of two waiting encodes");
    pool.run_one();
    std::weak_ptr<const grc::rs::PageBytes> gzip =
        grc::rs::sibling_bytes(second->body, grc::rs::RestCoding::Gzip);
    check(!gzip.expired() && !first.made(), "retired: the promoted encode finished first");
    map = grc::rs::PayloadMap{{first.hash, first.body}};
    served.retire(map, {}, 2, &events);
    second.reset();
    check(gzip.expired() && pool.size() == 1, "retired: its gzip bytes go before the turns behind it run");
    pool.run_all();
    check(first.made(), "retired: the other body is still encoded");
  }
  grc::rs::set_rest_config(grc::rs::RestConfig());
}

// The parallel gzip encoder: one standard member, whatever the block size, edge sizes included,
// in one chunk per block, the first carrying the header and the last the trailer.
void test_gzip_parallel_roundtrip() {
  using grc::rs::http_coding::GzipParallel;
  int cases = 0;
  for (const std::size_t block : {std::size_t{7}, std::size_t{4096}, std::size_t{65536}}) {
    for (const std::size_t size : {std::size_t{0}, std::size_t{1}, block - 1, block, block + 1, 5 * block + 7}) {
      for (const bool compressible : {true, false}) {
        std::vector<std::uint8_t> data = compressible ? compressible_bytes(size) : pattern_bytes(size, 9);
        if (!compressible) {
          std::uint32_t x = 2463534242u;  // xorshift: incompressible
          for (std::uint8_t &b : data) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            b = static_cast<std::uint8_t>(x);
          }
        }
        for (const int threads : {1, 3}) {
          for (const int level : {1, 6}) {
            GzipParallel config;
            config.block_bytes = block;
            config.threads = threads;
            config.level = level;
            std::vector<std::uint8_t> out;
            std::size_t chunks = 0;
            bool ordered = true;
            const bool ok = grc::rs::http_coding::gzip_parallel(data.data(), data.size(), config,
                                                                [&](std::vector<std::uint8_t> &&c) {
                                                                  if (chunks == 0 && (c.size() < 10 || c[0] != 0x1f))
                                                                    ordered = false;
                                                                  ++chunks;
                                                                  out.insert(out.end(), c.begin(), c.end());
                                                                });
            std::vector<std::uint8_t> back;
            const std::size_t blocks = size == 0 ? 1 : (size + block - 1) / block;
            const bool good = ok && ordered && chunks == blocks &&
                              grc::rs::http_coding::gzip_decompress(out.data(), out.size(), &back) && back == data;
            check(good, "gzip_parallel: block " + std::to_string(block) + " size " + std::to_string(size) +
                            (compressible ? " text" : " noise") + " threads " + std::to_string(threads) + " level " +
                            std::to_string(level) + " gunzips to the input in " + std::to_string(blocks) + " chunks");
            ++cases;
          }
        }
      }
    }
  }
  // A cancel seen before a block starts: false, and no whole member.
  const std::vector<std::uint8_t> data = compressible_bytes(100000);
  std::atomic<bool> cancel{true};
  GzipParallel config;
  config.block_bytes = 4096;
  std::size_t emitted = 0;
  check(!grc::rs::http_coding::gzip_parallel(data.data(), data.size(), config,
                                             [&](std::vector<std::uint8_t> &&) { ++emitted; }, &cancel) &&
            emitted == 0,
        "gzip_parallel: a cancelled encode is false and emits nothing");
  // A source that is still being inflated: the encode follows it (zstd_decompress_progressive).
  std::vector<std::uint8_t> z;
  check(grc::rs::http_coding::zstd_compress(data.data(), data.size(), &z), "zstd of the follow source");
  std::vector<std::uint8_t> target(data.size());
  std::mutex m;
  std::condition_variable cv;
  std::size_t avail = 0;
  bool ended = false;
  std::thread inflater([&] {
    grc::rs::http_coding::zstd_decompress_progressive(z.data(), z.size(), target.data(), target.size(),
                                                      [&](std::size_t w) {
                                                        {
                                                          std::lock_guard<std::mutex> lock(m);
                                                          avail = w;
                                                        }
                                                        cv.notify_all();
                                                        return true;
                                                      });
    std::lock_guard<std::mutex> lock(m);
    ended = true;
    cv.notify_all();
  });
  config.ready = [&](std::size_t end) {
    std::unique_lock<std::mutex> lock(m);
    cv.wait(lock, [&] { return avail >= end || ended; });
    return avail >= end;
  };
  config.threads = 3;
  std::vector<std::uint8_t> out, back;
  const bool ok = grc::rs::http_coding::gzip_parallel(target.data(), target.size(), config,
                                                      [&](std::vector<std::uint8_t> &&c) {
                                                        out.insert(out.end(), c.begin(), c.end());
                                                      });
  inflater.join();
  check(ok && grc::rs::http_coding::gzip_decompress(out.data(), out.size(), &back) && back == data,
        "gzip_parallel: an encode that follows a progressive inflate gunzips to the identity");
  check(cases == 3 * 6 * 2 * 2 * 2, "gzip_parallel: every case ran");
}

// zlib, the independent decoder of zlib-ng's bodies: one gzip member of exactly `expected`, with all
// of the input consumed and nothing after it.
bool zlib_reads_one_member(const std::vector<std::uint8_t> &body, const std::vector<std::uint8_t> &expected) {
  z_stream z = {};
  if (inflateInit2(&z, 15 + 16) != Z_OK) return false;
  std::vector<std::uint8_t> back(expected.size() + 1);  // room to notice a longer result
  z.next_in = const_cast<Bytef *>(body.data());
  z.avail_in = static_cast<uInt>(body.size());
  z.next_out = back.data();
  z.avail_out = static_cast<uInt>(back.size());
  const int rc = inflate(&z, Z_FINISH);
  const bool whole = rc == Z_STREAM_END && z.avail_in == 0 && z.total_out == expected.size();
  inflateEnd(&z);
  return whole && std::equal(expected.begin(), expected.end(), back.begin());
}

// The parallel encoder as the host runs it (kSiblingGzipLevel, kSiblingBlockBytes): edge sizes and
// data kinds, the same bytes whatever the thread count, each read back whole by zlib.
void test_gzip_parallel_production() {
  using grc::rs::http_coding::GzipParallel;
  const std::size_t block = grc::rs::kSiblingBlockBytes;
  int cases = 0;
  for (const std::size_t size : {std::size_t{0}, block, 2 * block, 3 * block + 12345}) {
    for (const char *kind : {"text", "noise", "constant"}) {
      std::vector<std::uint8_t> data = compressible_bytes(size);
      if (std::string(kind) == "constant") data.assign(size, 0x5a);
      if (std::string(kind) == "noise") {
        std::uint32_t x = 2463534242u;  // xorshift: incompressible
        for (std::uint8_t &b : data) {
          x ^= x << 13;
          x ^= x >> 17;
          x ^= x << 5;
          b = static_cast<std::uint8_t>(x);
        }
      }
      const std::string what = "gzip production: " + std::string(kind) + " " + std::to_string(size) + " bytes";
      std::vector<std::uint8_t> one;
      for (const int threads : {1, 4}) {
        GzipParallel config;
        config.level = grc::rs::kSiblingGzipLevel;
        config.block_bytes = block;
        config.threads = threads;
        std::vector<std::uint8_t> out;
        const bool ok = grc::rs::http_coding::gzip_parallel(
            data.data(), data.size(), config,
            [&](std::vector<std::uint8_t> &&c) { out.insert(out.end(), c.begin(), c.end()); });
        check(ok && zlib_reads_one_member(out, data),
              what + " is one gzip member on " + std::to_string(threads) + " threads");
        if (threads == 1)
          one = std::move(out);
        else
          check(out == one, what + " is the same on 1 and 4 threads");
        ++cases;
      }
    }
  }
  check(cases == 4 * 3 * 2, "gzip production: every case ran");
}

// A source whose gzip body is a BodyStream the test drives by hand (what ServedResources hands
// out while a sibling encode runs).
class StreamSource : public FakeResourceSource {
 public:
  std::mutex m;
  std::shared_ptr<grc::rs::BodyStream> stream;
  std::shared_ptr<const ::grc::rs::PageBytes> whole;  // set once "made"
  grc::live::ResourceBody lookup_body(std::string_view hash, grc::live::Coding accepted) override {
    grc::live::ResourceBody out;
    const std::shared_ptr<const ::grc::rs::PageBytes> identity = lookup(hash);
    if (identity == nullptr) return out;
    out.identity_bytes = identity->size();
    std::lock_guard<std::mutex> lock(m);
    if (accepted == grc::live::Coding::Gzip && (whole != nullptr || stream != nullptr)) {
      out.coding = grc::live::Coding::Gzip;
      out.bytes = whole;
      if (whole == nullptr) out.stream = stream;
      return out;
    }
    out.bytes = identity;
    return out;
  }
};

// Reads from `fd` until the peer closes or the receive timeout fires.
std::vector<std::uint8_t> read_until_close(SocketHandle fd) {
  std::vector<std::uint8_t> all;
  std::uint8_t buf[65536];
  for (;;) {
    const std::ptrdiff_t n = grc::rs::socket_recv(fd, buf, sizeof(buf));
    if (n <= 0) return all;
    all.insert(all.end(), buf, buf + n);
  }
}

// Followers of a stream: answered at once, several joining at different points, each getting the
// whole chunked body; a live WebSocket keeps flowing meanwhile; a pipelined request waits its
// turn; once the body is whole, a GET gets it with Content-Length; a failed stream ends its
// followers with a close.
void test_http_follow_stream() {
  using grc::live::Coding;
  const std::string hash = make_hash('c');
  const std::vector<std::uint8_t> identity = compressible_bytes(300000);
  std::vector<std::vector<std::uint8_t>> parts;
  grc::rs::http_coding::GzipParallel gz;
  gz.block_bytes = 50000;
  check(grc::rs::http_coding::gzip_parallel(identity.data(), identity.size(), gz,
                                            [&](std::vector<std::uint8_t> &&c) { parts.push_back(std::move(c)); }) &&
            parts.size() == 6,
        "follow: six gzip chunks to stream");
  std::vector<std::uint8_t> joined;
  for (const auto &p : parts) joined.insert(joined.end(), p.begin(), p.end());

  StreamSource source;
  source.set(hash, identity);
  source.stream = std::make_shared<grc::rs::BodyStream>();
  grc::live::Server server;
  auto config = test_server_config();
  config.codings = {Coding::Zstd, Coding::Gzip};
  std::string error;
  check(server.start(config, &source, &error), "follow server starts: " + error);
  const SocketHandle ws_fd = connect_loopback(server.port());
  do_handshake(ws_fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t ws_conn = expect_opened(server);
  check(ws_conn != 0, "follow: a WebSocket session is open beside the followers");
  const std::string lan_get =
      plain_http_request("GET", config.resource_prefix + hash, {{"Accept-Encoding", "gzip, deflate"}});
  const auto append = [&](std::size_t i) {
    source.stream->append(std::make_shared<const ::grc::rs::PageBytes>(parts[i]));
  };

  // A: before any chunk exists. Its head arrives at once.
  const SocketHandle a = connect_loopback(server.port());
  grc::rs::socket_send(a, lan_get.data(), lan_get.size());
  std::vector<std::uint8_t> a_head = recv_some(a);
  const std::string a_text(a_head.begin(), a_head.end());
  check(a_text.rfind("HTTP/1.1 200 OK\r\n", 0) == 0 && a_text.find("Transfer-Encoding: chunked\r\n") != std::string::npos &&
            a_text.find("Content-Encoding: gzip\r\n") != std::string::npos &&
            a_text.find("Content-Length") == std::string::npos,
        "follow: a GET with no chunk made yet is answered at once (chunked gzip head): " + a_text.substr(0, 200));
  append(0);
  append(1);
  // A's first bytes arrive before the encode ends.
  const std::vector<std::uint8_t> a_more = recv_some(a);
  check(!a_more.empty() || a_head.size() > a_text.find("\r\n\r\n") + 4,
        "follow: the first chunk reaches a follower while the encode runs");

  // B after two chunks; the WebSocket carries a frame while both follow.
  const SocketHandle b = connect_loopback(server.port());
  grc::rs::socket_send(b, lan_get.data(), lan_get.size());
  HttpResponse rb;
  std::thread tb([&] { rb = read_http_response(b); });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  check(server.send_text(ws_conn, "while-streaming"), "follow: the frame thread's send is taken");
  const ServerFrame frame = read_server_frame(ws_fd);
  check(frame.ok && frame.opcode == 0x1 && std::string(frame.payload.begin(), frame.payload.end()) == "while-streaming",
        "follow: a WebSocket frame flows while two GETs follow an unfinished stream");
  append(2);
  append(3);
  append(4);
  // C after five chunks, pipelining a second (identity) request behind it on the same connection.
  const SocketHandle c = connect_loopback(server.port());
  const std::string pipelined =
      lan_get + plain_http_request("GET", config.resource_prefix + hash, {{"Connection", "close"}});
  grc::rs::socket_send(c, pipelined.data(), pipelined.size());
  std::vector<std::uint8_t> c_all;
  std::thread tc([&] { c_all = read_until_close(c); });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  append(5);
  source.stream->finish(true);
  tb.join();
  tc.join();
  // A: the rest of its response (head and early bytes already read above).
  std::vector<std::uint8_t> a_all = a_head;
  a_all.insert(a_all.end(), a_more.begin(), a_more.end());
  for (;;) {
    const std::string t(a_all.begin(), a_all.end());
    if (t.size() >= 5 && t.compare(t.size() - 5, 5, "0\r\n\r\n") == 0) break;
    const std::vector<std::uint8_t> more = recv_some(a);
    if (more.empty()) break;
    a_all.insert(a_all.end(), more.begin(), more.end());
  }
  const auto dechunk = [](const std::vector<std::uint8_t> &raw, std::size_t *end) {
    std::vector<std::uint8_t> body;
    const std::string t(raw.begin(), raw.end());
    std::size_t at = t.find("\r\n\r\n");
    if (at == std::string::npos) return body;
    at += 4;
    for (;;) {
      const std::size_t eol = t.find("\r\n", at);
      if (eol == std::string::npos) return std::vector<std::uint8_t>();
      const std::size_t n = std::strtoul(t.substr(at, eol - at).c_str(), nullptr, 16);
      at = eol + 2;
      if (n == 0) {
        *end = at + 2;
        return body;
      }
      body.insert(body.end(), raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(at + n));
      at += n + 2;
    }
  };
  std::size_t a_end = 0, c_end = 0;
  check(dechunk(a_all, &a_end) == joined, "follow: A (joined before any chunk) gets the whole member");
  check(rb.ok && rb.chunked && rb.body == joined, "follow: B (joined after two chunks) gets the whole member");
  const std::vector<std::uint8_t> c_body = dechunk(c_all, &c_end);
  const std::string c_rest = c_end > 0 ? std::string(c_all.begin() + static_cast<std::ptrdiff_t>(c_end), c_all.end()) : "";
  check(c_body == joined, "follow: C (joined after five chunks) gets the whole member");
  check(c_rest.rfind("HTTP/1.1 200 OK\r\n", 0) == 0 && c_rest.find("Content-Length: " + std::to_string(identity.size())) != std::string::npos &&
            c_rest.size() == c_rest.find("\r\n\r\n") + 4 + identity.size(),
        "follow: a request pipelined behind a followed one is answered after it, in order");
  std::vector<std::uint8_t> decoded;
  check(grc::rs::http_coding::gzip_decompress(joined.data(), joined.size(), &decoded) && decoded == identity,
        "follow: the member gunzips to the identity");
  std::vector<grc::live::Event> events = wait_events(server, 4, 2000);
  int followed_events = 0;
  for (const auto &e : events) {
    if (e.kind == grc::live::Event::HttpGet && e.coding == "gzip" && e.coded_bytes == joined.size()) ++followed_events;
  }
  check(followed_events == 3, "follow: each follower is one HttpGet with the gzip bytes, got " + std::to_string(followed_events));

  // Once whole: Content-Length, the same bytes.
  {
    std::lock_guard<std::mutex> lock(source.m);
    source.whole = std::make_shared<const ::grc::rs::PageBytes>(joined);
  }
  grc::rs::socket_send(b, lan_get.data(), lan_get.size());
  HttpResponse rd = read_http_response(b);
  check(rd.ok && !rd.chunked && rd.headers["content-length"] == std::to_string(joined.size()) && rd.body == joined,
        "follow: a GET after the encode gets the whole body with Content-Length");

  // A failed stream: its follower's connection closes, no hang.
  {
    std::lock_guard<std::mutex> lock(source.m);
    source.whole = nullptr;
    source.stream = std::make_shared<grc::rs::BodyStream>();
  }
  const SocketHandle f = connect_loopback(server.port());
  grc::rs::socket_send(f, lan_get.data(), lan_get.size());
  HttpResponse rf;
  std::thread tf([&] { rf = read_http_response(f); });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  source.stream->append(std::make_shared<const ::grc::rs::PageBytes>(parts[0]));
  const auto t0 = std::chrono::steady_clock::now();
  source.stream->finish(false);
  tf.join();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  check(!rf.ok && rf.status == 200 && rf.chunked && ms < 2000,
        "follow: a failed stream ends its follower with a close (" + std::to_string(ms) + " ms)");
  // A follower whose server stops: the server's stop does not wait on the stream.
  {
    std::lock_guard<std::mutex> lock(source.m);
    source.stream = std::make_shared<grc::rs::BodyStream>();
  }
  const SocketHandle g = connect_loopback(server.port());
  grc::rs::socket_send(g, lan_get.data(), lan_get.size());
  recv_some(g);
  const auto t_stop = std::chrono::steady_clock::now();
  server.stop(200);
  const auto stop_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_stop).count();
  source.stream->append(std::make_shared<const ::grc::rs::PageBytes>(parts[0]));  // after stop: no reader
  source.stream->finish(true);
  check(stop_ms < 2000, "follow: stop() with a follower attached returns (" + std::to_string(stop_ms) + " ms)");
  for (SocketHandle fd : {ws_fd, a, b, c, f, g}) grc::rs::socket_close(fd);
}

void test_http_gzip_and_off_and_sabotage() {
  CodedResourceSource source;
  const std::string hash = make_hash('c');
  const std::vector<std::uint8_t> identity = compressible_bytes(50000);
  source.set(hash, identity);
  {
    grc::live::Server server;
    auto config = test_server_config();
    config.codings = {grc::live::Coding::Gzip};
    std::string error;
    check(server.start(config, &source, &error), "gzip server starts: " + error);
    const SocketHandle fd = connect_loopback(server.port());
    const std::string req = plain_http_request("GET", config.resource_prefix + hash,
                                               {{"Accept-Encoding", "gzip, deflate, br, zstd"}});
    grc::rs::socket_send(fd, req.data(), req.size());
    const HttpResponse resp = read_http_response(fd);
    check(resp.ok && resp.headers.at("content-encoding") == "gzip" &&
              resp.headers.at("etag") == "\"" + hash + "-gzip\"",
          "gzip negotiated");
    std::vector<std::uint8_t> decoded;
    check(grc::rs::http_coding::gzip_decompress(resp.body.data(), resp.body.size(), &decoded) && decoded == identity,
          "gzip body decodes to identity");
    check(resp.body.size() >= 2 && resp.body[0] == 0x1f && resp.body[1] == 0x8b, "a real gzip header");
    grc::rs::socket_close(fd);
    server.stop(1000);
  }
  {
    grc::live::Server server;  // codings empty: today's bytes exactly, even for a client that asks
    auto config = test_server_config();
    std::string error;
    check(server.start(config, &source, &error), "off server starts: " + error);
    const SocketHandle fd = connect_loopback(server.port());
    const std::string req = plain_http_request("GET", config.resource_prefix + hash, {{"Accept-Encoding", "zstd"}});
    grc::rs::socket_send(fd, req.data(), req.size());
    const HttpResponse resp = read_http_response(fd);
    check(resp.ok && resp.body == identity && resp.headers.count("content-encoding") == 0 &&
              resp.headers.count("vary") == 0 && resp.headers.at("etag") == "\"" + hash + "\"",
          "off: identity, no Vary, plain ETag");
    grc::rs::socket_close(fd);
    server.stop(1000);
  }
  {
    grc::live::Server server;
    auto config = test_server_config();
    config.codings = {grc::live::Coding::Zstd};
    config.corrupt_coded_body = true;
    std::string error;
    check(server.start(config, &source, &error), "sabotage server starts: " + error);
    const SocketHandle fd = connect_loopback(server.port());
    const std::string req = plain_http_request("GET", config.resource_prefix + hash, {{"Accept-Encoding", "zstd"}});
    grc::rs::socket_send(fd, req.data(), req.size());
    const HttpResponse resp = read_http_response(fd);
    std::vector<std::uint8_t> decoded;
    const bool ok = grc::rs::http_coding::zstd_decompress(resp.body.data(), resp.body.size(), &decoded);
    check(resp.ok && resp.headers.at("content-encoding") == "zstd" && (!ok || decoded != identity),
          "corrupt-coded-body: the coded body no longer decodes to the identity bytes");
    grc::rs::socket_close(fd);
    server.stop(1000);
  }
}

void test_http_if_none_match_304() {
  FakeResourceSource source;
  const std::string hash = make_hash('5');
  source.set(hash, pattern_bytes(256, 9));
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);

  const SocketHandle fd = connect_loopback(server.port());
  const std::string req1 = plain_http_request("GET", config.resource_prefix + hash);
  grc::rs::socket_send(fd, req1.data(), req1.size());
  const HttpResponse resp1 = read_http_response(fd);
  check(resp1.ok && resp1.status == 200, "first GET is 200");

  const std::string req2 = plain_http_request("GET", config.resource_prefix + hash, {{"If-None-Match", "\"" + hash + "\""}});
  grc::rs::socket_send(fd, req2.data(), req2.size());
  const HttpResponse resp2 = read_http_response(fd);
  check(resp2.ok && resp2.status == 304, "If-None-Match -> 304, got " + std::to_string(resp2.status));
  check(resp2.body.empty(), "304 body is empty");
  check(resp2.headers.count("etag") != 0 && resp2.headers.at("etag") == "\"" + hash + "\"", "304 carries ETag");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_http_keep_alive_two_requests_one_connection() {
  FakeResourceSource source;
  const std::string hash_a = make_hash('6');
  const std::string hash_b = make_hash('7');
  source.set(hash_a, pattern_bytes(32, 1));
  source.set(hash_b, pattern_bytes(48, 2));
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);

  const SocketHandle fd = connect_loopback(server.port());
  const std::string req1 = plain_http_request("GET", config.resource_prefix + hash_a);
  grc::rs::socket_send(fd, req1.data(), req1.size());
  const HttpResponse resp1 = read_http_response(fd);
  check(resp1.ok && resp1.status == 200 && resp1.body == pattern_bytes(32, 1), "first request on the connection");

  const std::string req2 = plain_http_request("GET", config.resource_prefix + hash_b);
  const std::ptrdiff_t sent = grc::rs::socket_send(fd, req2.data(), req2.size());
  check(sent == static_cast<std::ptrdiff_t>(req2.size()), "second request sent on the same (still-open) connection");
  const HttpResponse resp2 = read_http_response(fd);
  check(resp2.ok && resp2.status == 200 && resp2.body == pattern_bytes(48, 2),
        "second request on the same connection, keep-alive");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_http_connection_close_honoured() {
  FakeResourceSource source;
  const std::string hash = make_hash('8');
  source.set(hash, pattern_bytes(16, 3));
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);

  const SocketHandle fd = connect_loopback(server.port());
  const std::string req = plain_http_request("GET", config.resource_prefix + hash, {{"Connection", "close"}});
  grc::rs::socket_send(fd, req.data(), req.size());
  const HttpResponse resp = read_http_response(fd);
  check(resp.ok && resp.status == 200, "200 despite Connection: close");
  check(resp.headers.count("connection") != 0 && resp.headers.at("connection") == "close",
        "response echoes Connection: close");
  std::uint8_t probe;
  check(grc::rs::socket_recv(fd, &probe, 1) == 0, "Connection: close actually closes the TCP connection");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_http_coexists_with_websocket() {
  FakeResourceSource source;
  const std::string hash = make_hash('a');
  source.set(hash, pattern_bytes(128, 5));
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);

  const SocketHandle ws_fd = connect_loopback(server.port());
  do_handshake(ws_fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "WebSocket session opened before any HTTP traffic");

  const SocketHandle http_fd = connect_loopback(server.port());
  const std::string req = plain_http_request("GET", config.resource_prefix + hash);
  grc::rs::socket_send(http_fd, req.data(), req.size());
  const HttpResponse resp = read_http_response(http_fd);
  check(resp.ok && resp.status == 200 && resp.body == pattern_bytes(128, 5),
        "HTTP GET succeeds alongside an open WebSocket session");
  grc::rs::socket_close(http_fd);

  // The successful GET above already pushed its own HttpGet event; drain and check it before
  // sending on the WebSocket, so the Text event below isn't waiting behind it in the queue.
  const auto http_events = wait_events(server, 1, 2000);
  check(!http_events.empty() && http_events[0].kind == grc::live::Event::HttpGet &&
            http_events[0].hash == hash && http_events[0].http_status == 200 && http_events[0].bytes == 128,
        "the HTTP GET is also reported as an HttpGet event");

  const auto frame = client_text("still alive");
  grc::rs::socket_send(ws_fd, frame.data(), frame.size());
  const auto events = wait_events(server, 1, 2000);
  check(!events.empty() && events[0].kind == grc::live::Event::Text && events[0].text == "still alive",
        "the WebSocket session still carries data after a concurrent HTTP fetch");
  grc::rs::socket_close(ws_fd);
  server.stop(1000);
}

using BigGetClock = std::chrono::steady_clock;
using FrameTimes = std::map<std::uint32_t, BigGetClock::time_point>;
constexpr auto kBigGetFrameWaitLimit = std::chrono::milliseconds(50);

BigGetClock::duration max_frame_wait_during_get(const FrameTimes &enqueues, const FrameTimes &arrivals,
                                               BigGetClock::time_point t0, BigGetClock::time_point t1) {
  // Intervals that do not overlap the GET contribute zero.
  auto max_wait = BigGetClock::duration::zero();
  for (const auto &[sequence, enqueued] : enqueues) {
    const auto arrival = arrivals.find(sequence);
    const auto end = arrival == arrivals.end() ? t1 : std::min(arrival->second, t1);
    max_wait = std::max(max_wait, end - std::max(enqueued, t0));
  }
  return max_wait;
}

void test_big_get_frame_wait() {
  using namespace std::chrono_literals;
  const BigGetClock::time_point t0{};
  const auto t1 = t0 + 100ms;
  const auto max_wait = [&](const FrameTimes &enqueues, const FrameTimes &arrivals) {
    return max_frame_wait_during_get(enqueues, arrivals, t0, t1);
  };
  check(max_wait({{0, t0}, {1, t0 + 1ms}}, {{0, t0 + 45ms}, {1, t0 + 80ms}}) == 79ms,
        "a different frame's arrival does not shorten a frame's wait");
  check(max_wait({{0, t0}}, {{0, t0 + 50ms}}) >= kBigGetFrameWaitLimit, "a frame waiting exactly 50 ms fails");
  check(max_wait({{0, t0}}, {{0, t0 + 49900us}}) < kBigGetFrameWaitLimit, "a frame waiting 49.9 ms passes");
  check(max_wait({{0, t1 - 60ms}}, {}) == 60ms, "an undelivered frame counts through the end of the GET");
  check(max_wait({{0, t0 - 80ms}, {1, t1 - 25ms}}, {{0, t0 + 20ms}, {1, t1 + 60ms}}) == 25ms,
        "frame waits are clipped at both ends of the GET");
}

// A texture-sized body (the size of a real 40.7 MB RGBA8 GET) while the frame thread keeps
// sending WebSocket frames: the body arrives byte-exact, the live socket keeps receiving during
// the whole download, and send_binary() (the frame thread's enqueue) never waits long on the
// I/O thread. Prints the loopback GET time. The bounds are loose for a loaded runner; a send path
// that copies the body under the I/O lock, or shifts its backlog per pass, holds the frame
// thread's sends (and so the live socket) for about 100 ms here.
void test_http_big_body_keeps_websocket_live() {
  using Clock = BigGetClock;
  constexpr std::size_t kBody = 40685559;
  constexpr std::size_t kFrameBytes = 512;
  FakeResourceSource source;
  const std::string hash = make_hash('b');
  source.set(hash, pattern_bytes(kBody, 9));
  const auto expected = source.lookup(hash);
  grc::live::Server server;
  auto config = test_server_config();
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);

  const SocketHandle ws_fd = connect_loopback(server.port());
  do_handshake(ws_fd, "dGhlIHNhbXBsZSBub25jZQ==");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "WebSocket session opened before the big GET");

  std::atomic<bool> stop_sending{false};
  double max_send_ms = 0;
  FrameTimes enqueues;
  std::thread sender([&] {
    std::vector<std::uint8_t> frame(kFrameBytes, 0x11);
    std::uint32_t sequence = 0;
    while (!stop_sending.load()) {
      std::memcpy(frame.data(), &sequence, sizeof(sequence));
      const auto a = Clock::now();
      const bool queued = server.send_binary(conn, frame);
      const auto enqueued = Clock::now();
      if (queued) enqueues.emplace(sequence, enqueued);
      ++sequence;
      max_send_ms = std::max(max_send_ms, std::chrono::duration<double, std::milli>(enqueued - a).count());
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server.send_binary(conn, std::vector<std::uint8_t>(1, 0xEE));  // the reader's end marker
  });
  FrameTimes arrivals;
  bool reader_ok = true;
  std::thread reader([&] {
    for (;;) {
      const ServerFrame f = read_server_frame(ws_fd);
      const auto arrived = Clock::now();
      if (!f.ok) {
        reader_ok = false;
        return;
      }
      if (f.payload.size() == 1 && f.payload[0] == 0xEE) return;
      if (f.payload.size() != kFrameBytes) {
        reader_ok = false;
        return;
      }
      std::uint32_t sequence;
      std::memcpy(&sequence, f.payload.data(), sizeof(sequence));
      if (!arrivals.emplace(sequence, arrived).second) {
        reader_ok = false;
        return;
      }
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  const SocketHandle http_fd = connect_loopback(server.port());
  const std::string req = plain_http_request("GET", config.resource_prefix + hash);
  const auto t0 = Clock::now();
  grc::rs::socket_send(http_fd, req.data(), req.size());
  const HttpResponse resp = read_http_response(http_fd);
  const auto t1 = Clock::now();
  grc::rs::socket_close(http_fd);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  stop_sending = true;
  sender.join();
  reader.join();

  check(resp.ok && resp.status == 200, "the big GET completes with 200");
  check(resp.body == *expected, "the big body arrives byte-exact");
  check(reader_ok, "the WebSocket reader saw every frame up to the end marker");
  int during = 0;
  double max_gap_ms = 0;
  Clock::time_point prev = t0;
  for (const auto &[sequence, t] : arrivals) {
    if (t < t0) continue;
    if (t > t1) break;
    ++during;
    max_gap_ms = std::max(max_gap_ms, std::chrono::duration<double, std::milli>(t - prev).count());
    prev = t;
  }
  max_gap_ms = std::max(max_gap_ms, std::chrono::duration<double, std::milli>(t1 - prev).count());
  const double get_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  const auto max_wait = max_frame_wait_during_get(enqueues, arrivals, t0, t1);
  const double max_wait_ms = std::chrono::duration<double, std::milli>(max_wait).count();
  std::printf("big-body: GET %zu B in %.1f ms (%.0f MB/s); %d WebSocket frames during it, max gap %.1f ms; "
              "max frame wait %.3f ms; max send_binary %.3f ms\n",
              kBody, get_ms, static_cast<double>(kBody) / 1e6 / (get_ms / 1e3), during, max_gap_ms, max_wait_ms,
              max_send_ms);
  check(during >= 1, "WebSocket frames arrive while the big body downloads");
  check(max_wait < kBigGetFrameWaitLimit, "no enqueued WebSocket frame waits 50 ms or more during the big GET");
  check(max_send_ms < 50.0, "send_binary never waits 50 ms or more on the I/O thread");
  grc::rs::socket_close(ws_fd);
  server.stop(1000);
}

// --- Bearer-token authorization. ---

void test_constant_time_equals() {
  using grc::live::constant_time_equals;
  check(constant_time_equals("", ""), "constant_time_equals: empty vs empty");
  check(constant_time_equals("abc", "abc"), "constant_time_equals: equal strings");
  check(!constant_time_equals("abc", "abd"), "constant_time_equals: differ in the last byte");
  check(!constant_time_equals("abc", "ab"), "constant_time_equals: a longer than b");
  check(!constant_time_equals("ab", "abc"), "constant_time_equals: a shorter than b");
  check(!constant_time_equals("", "a"), "constant_time_equals: empty vs non-empty");
  check(!constant_time_equals("secret-token", "wrong-token"), "constant_time_equals: unrelated strings");
}

void test_ws_auth_missing_token_401() {
  grc::live::Server server;
  auto config = test_server_config();
  config.auth_token = "s3cr3t-token";
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");  // no Authorization header
  check(hs.status == 401, "missing bearer token -> 401, got " + std::to_string(hs.status));
  const auto events = wait_events(server, 1, 2000);
  check(events.size() == 1 && events[0].kind == grc::live::Event::AuthRejected,
        "a rejected upgrade pushes exactly one AuthRejected event");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_ws_auth_wrong_token_401() {
  grc::live::Server server;
  auto config = test_server_config();
  config.auth_token = "s3cr3t-token";
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                     {{"Authorization", "Bearer wrong-token"}});
  check(hs.status == 401, "wrong bearer token -> 401, got " + std::to_string(hs.status));
  check(wait_events(server, 1, 2000).size() == 1, "wrong token also pushes exactly one event");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_ws_auth_correct_token_101() {
  grc::live::Server server;
  auto config = test_server_config();
  config.auth_token = "s3cr3t-token";
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                     {{"Authorization", "Bearer s3cr3t-token"}});
  check(hs.status == 101, "correct bearer token -> 101, got " + std::to_string(hs.status));
  check(expect_opened(server) != 0, "Opened event after a correctly authorized handshake");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_ws_auth_disabled_by_default() {
  // ServerConfig::auth_token defaults to empty: every handshake above this test already proves
  // this, but a dedicated check makes the default explicit for G2e.
  grc::live::Server server;
  auto config = test_server_config();
  check(config.auth_token.empty(), "ServerConfig::auth_token defaults to empty");
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==");  // no Authorization header at all
  check(hs.status == 101, "no auth_token configured -> unauthenticated upgrade still succeeds");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_http_get_auth_missing_token_401() {
  FakeResourceSource source;
  const std::string hash = make_hash('b');
  source.set(hash, pattern_bytes(16, 11));
  grc::live::Server server;
  auto config = test_server_config();
  config.auth_token = "s3cr3t-token";
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const std::string req = plain_http_request("GET", config.resource_prefix + hash);
  grc::rs::socket_send(fd, req.data(), req.size());
  const HttpResponse resp = read_http_response(fd);
  check(resp.ok && resp.status == 401, "missing bearer token on GET -> 401, got " + std::to_string(resp.status));
  check(resp.body.empty(), "401 body is empty");
  const auto events = wait_events(server, 1, 2000);
  check(!events.empty() && events[0].kind == grc::live::Event::HttpGet && events[0].hash == hash &&
            events[0].http_status == 401,
        "the 401 is also reported as an HttpGet event naming the attempted hash");
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_http_get_auth_wrong_token_401() {
  FakeResourceSource source;
  const std::string hash = make_hash('c');
  source.set(hash, pattern_bytes(16, 12));
  grc::live::Server server;
  auto config = test_server_config();
  config.auth_token = "s3cr3t-token";
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const std::string req =
      plain_http_request("GET", config.resource_prefix + hash, {{"Authorization", "Bearer wrong-token"}});
  grc::rs::socket_send(fd, req.data(), req.size());
  const HttpResponse resp = read_http_response(fd);
  check(resp.ok && resp.status == 401, "wrong bearer token on GET -> 401, got " + std::to_string(resp.status));
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_http_get_auth_correct_token_200() {
  FakeResourceSource source;
  const std::string hash = make_hash('d');
  source.set(hash, pattern_bytes(16, 13));
  grc::live::Server server;
  auto config = test_server_config();
  config.auth_token = "s3cr3t-token";
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);
  const SocketHandle fd = connect_loopback(server.port());
  const std::string req =
      plain_http_request("GET", config.resource_prefix + hash, {{"Authorization", "Bearer s3cr3t-token"}});
  grc::rs::socket_send(fd, req.data(), req.size());
  const HttpResponse resp = read_http_response(fd);
  check(resp.ok && resp.status == 200 && resp.body == pattern_bytes(16, 13),
        "correct bearer token on GET -> 200 byte-exact, got status " + std::to_string(resp.status));
  grc::rs::socket_close(fd);
  server.stop(1000);
}

void test_no_mprotect_imports() {
#ifdef _WIN32
  std::puts("skip no-mprotect-imports: ELF nm inspection; PE imports are checked by w-imports");
#else
#ifdef __APPLE__
  // Mach-O: Apple nm lists undefined symbols with -u (both slices of a universal binary).
  const std::string exe_path = grc::rs::executable_path();
  check(!exe_path.empty(), "executable path");
  if (exe_path.empty()) return;
  const std::string cmd = std::string("nm -u '") + exe_path + "' 2>/dev/null";
#else
  char exe_path[4096];
  const std::ptrdiff_t n = ::readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
  check(n > 0, "readlink /proc/self/exe");
  if (n <= 0) return;
  exe_path[n] = '\0';

  const std::string cmd = std::string("nm -D --undefined-only '") + exe_path + "' 2>/dev/null";
#endif
  FILE *pipe = ::popen(cmd.c_str(), "r");
  check(pipe != nullptr, "popen(nm) for the import check");
  if (pipe == nullptr) return;
  bool found_mprotect = false;
  char line[512];
  while (std::fgets(line, sizeof(line), pipe) != nullptr) {
    const std::string l(line);
    if (l.find("mprotect") != std::string::npos) found_mprotect = true;
  }
  ::pclose(pipe);
  // Owned payloads may use anonymous page mappings; executable mappings remain forbidden.
  check(!found_mprotect, "the test binary imports no mprotect symbol");
#endif
}

// ---------------------------------------------------------------------------
// two subprotocols, the protocol 24 upgrade without a bearer
// header, the Origin allowlist (403 on every route), CORS on GET, the preflight, and the
// no-cors / accept-any-origin sabotage switches.

const char *const kOrigin = "http://127.0.0.1:5173";
const char *const kForeign = "http://evil.example:80";

grc::live::ServerConfig g7n_config() {
  auto config = test_server_config();
  config.subprotocols = {"render-stream.24", "test-bearer"};
  config.hello_token_subprotocols = {"render-stream.24"};
  config.allowed_origins = {kOrigin};
  config.max_clients = 4;
  return config;
}

// Sends one request on a fresh connection and reads one response.
HttpResponse one_request(std::uint16_t port, const std::string &method, const std::string &path,
                         const std::vector<std::pair<std::string, std::string>> &headers) {
  const SocketHandle fd = connect_loopback(port);
  const std::string req = plain_http_request(method, path, headers);
  grc::rs::socket_send(fd, req.data(), req.size());
  HttpResponse resp = read_http_response(fd);
  grc::rs::socket_close(fd);
  return resp;
}

std::string header_or(const HttpResponse &r, const std::string &name) {
  const auto it = r.headers.find(name);
  return it == r.headers.end() ? std::string("<absent>") : it->second;
}

struct PlainHttpClient {
  explicit PlainHttpClient(std::uint16_t port) : fd(connect_loopback(port)) {}
  ~PlainHttpClient() { grc::rs::socket_close(fd); }
  SocketHandle fd;
  bool send(const std::string &s) {
    return grc::rs::socket_send(fd, s.data(), s.size()) == static_cast<std::ptrdiff_t>(s.size());
  }
  HttpResponse response() { return read_http_response(fd); }
  bool send_idle_input() { return send("\r\n"); }
  void expect_eof() { expect_clean_eof(fd, "evicted keep-alive"); }
};

// A was accepted first but has no slot. When A and B are both readable,
// admitting A must leave B's unread GET alone and retire idle C instead.
template <class Connect>
void test_http_pending_input(grc::live::TlsContext *tls, Connect connect_client) {
  struct PauseOnAccept : grc::live::Server::LingerObserverForTest {
    int accepted = 0;
    std::promise<void> paused, resume;
    void on_accept(SocketHandle) override {
      if (++accepted != 4) return;
      paused.set_value();
      resume.get_future().wait_for(std::chrono::seconds(5));
    }
    std::size_t linger_read_limit() const override { return 65536; }
    void on_linger(grc::live::Server::LingerEventForTest) override {}
  } probe;
  FakeResourceSource source;
  const auto hash = make_hash('b');
  source.set(hash, pattern_bytes(8, 4));
  grc::live::Server server(&probe);
  auto config = g7n_config();
  config.tls = tls;
  config.max_http_clients = 2;
  std::string error;
  check(server.start(config, &source, &error), "pending GET server starts: " + error);
  const auto get = plain_http_request("GET", config.resource_prefix + hash);
  const auto port = server.port();
  auto a = connect_client(port);
  auto b = connect_client(port);
  auto c = connect_client(port);
  check(b->send(get) && b->response().status == 200, "B holds oldest slot");
  check(c->send(get) && c->response().status == 200, "C holds second slot");

  // Pause the I/O thread on a fourth accept until both requests are queued.
  const auto trigger = connect_loopback(port);
  check(probe.paused.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready,
        "paused before polling A and B");
  check(a->send(get) && b->send(get), "send simultaneous GETs");
  probe.resume.set_value();
  grc::rs::socket_close(trigger);
  check(a->response().status == 200, "A gets a slot");
  const auto response = b->response();
  check(response.status == 200, "B's unread GET survives admission");
  if (response.status == 200) c->expect_eof();
  server.stop(0);
}

// A GET that waits for its body keeps its slot, also once an earlier response has left the socket.
template <class Connect>
void test_http_waiting_keeps_slot(grc::live::TlsContext *tls, Connect connect_client) {
  struct Source : FakeResourceSource {
    std::shared_ptr<grc::rs::BodyStream> job = std::make_shared<grc::rs::BodyStream>();
    std::string slow = make_hash('c');
    grc::live::ResourceBody lookup_body(std::string_view hash, grc::live::Coding accepted) override {
      grc::live::ResourceBody out = FakeResourceSource::lookup_body(hash, accepted);
      if (hash != slow || job->state() != grc::rs::BodyStream::State::Open) return out;
      out.resume = [body = out] { return body; };
      out.bytes = nullptr;
      out.pending = job;
      return out;
    }
  } source;
  const auto quick = make_hash('d');
  source.set(quick, pattern_bytes(8, 4));
  source.set(source.slow, pattern_bytes(64, 5));
  grc::live::Server server;
  auto config = g7n_config();
  config.tls = tls;
  config.max_http_clients = 1;
  std::string error;
  check(server.start(config, &source, &error), "waiting GET server starts: " + error);
  const auto get_quick = plain_http_request("GET", config.resource_prefix + quick);
  const auto get_slow = plain_http_request("GET", config.resource_prefix + source.slow);
  auto waiter = connect_client(server.port());
  check(waiter->send(get_quick + get_slow), "send a GET and one that waits");
  check(waiter->response().status == 200, "the first is answered");
  auto other = connect_client(server.port());
  check(other->send(get_quick) && other->response().status == 503, "a waiting GET holds its slot");
  source.job->finish(true);
  const auto body = waiter->response();
  check(body.ok && body.status == 200 && body.body == *source.lookup(source.slow), "the waiting GET is answered");
  server.stop(0);
}

// Run the same admission and slow-reader cases through both transports.
template <class Connect>
void test_http_slots(grc::live::TlsContext *tls, Connect connect_client) {
  test_http_pending_input(tls, connect_client);
  test_http_waiting_keeps_slot(tls, connect_client);
  FakeResourceSource source;
  const auto small = make_hash('9');
  const auto large = make_hash('a');
  source.set(small, pattern_bytes(8, 4));
  source.set(large, pattern_bytes(16u << 20, 5));
  grc::live::Server server;
  auto config = g7n_config();
  config.tls = tls;
  config.max_http_clients = 2;
  std::string error;
  check(server.start(config, &source, &error), "HTTP slot server starts: " + error);
  const auto get = plain_http_request("GET", config.resource_prefix + small, {{"Origin", kOrigin}});
  auto request = [&](auto &peer, const std::string &request_bytes) {
    check(peer->send(request_bytes), "send HTTP request");
    return peer->response();
  };
  auto first = connect_client(server.port());
  auto second = connect_client(server.port());
  check(request(first, get).status == 200, "first slot");
  check(request(second, get).status == 200, "second slot");
  check(request(first, get).status == 200, "refresh first slot");
  auto late = connect_client(server.port());
  const auto admitted = request(late, get);
  check(admitted.status == 200, "late GET replaces longest idle");
  if (admitted.status != 200) {
    server.stop(0);
    return;
  }
  second->expect_eof();
  check(request(first, get).status == 200, "more recently used slot survives");

  // Leave a partial request buffered and a response larger than the socket buffers unread.
  check(request(first, get + "GE").status == 200, "next request started");
  wait_events(server, 6, 2000);
  check(late->send(plain_http_request("GET", config.resource_prefix + large)), "start slow reader");
  const auto started = wait_events(server, 1, 2000);
  check(started.size() == 1 && started.front().hash == large, "large body queued");
  auto excess = connect_client(server.port());
  const auto busy = request(excess, get);
  check(busy.ok && busy.status == 503 && header_or(busy, "retry-after") == "1" &&
            header_or(busy, "access-control-allow-origin") == kOrigin && header_or(busy, "vary") == "Origin",
        "all busy returns 503 with Retry-After and CORS");
  const auto events = wait_events(server, 1, 2000);
  check(events.size() == 1 && events.front().kind == grc::live::Event::HttpGet &&
            events.front().hash == small && events.front().http_status == 503, "busy GET event");
  check(request(first, get.substr(2)).status == 200, "partial request survives");
  // Neither a stray blank line nor a TLS control record starts another request.
  check(first->send_idle_input(), "send input without starting a request");
  auto replacement = connect_client(server.port());
  const auto after_idle_input = request(replacement, get);
  check(after_idle_input.status == 200, "idle slot yields beside slow reader after non-request input");
  if (after_idle_input.status == 200) first->expect_eof();
  const auto body = late->response();
  check(body.ok && body.status == 200 && body.body == *source.lookup(large), "slow reader gets every byte");
  check(request(late, get).status == 200, "slow reader stays connected");
  server.stop(0);
}

void test_g7n_subprotocol_choice() {
  grc::live::Server server;
  grc::live::ServerConfig config = g7n_config();
  config.auth_token = "s3cr3t-token";
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  struct Case {
    const char *offered;
    int status;
    const char *chosen;
  };
  const Case cases[] = {
      {"test-bearer, render-stream.24", 101, "render-stream.24"},
      {"render-stream.24", 101, "render-stream.24"},
      {"test-bearer", 401, ""},  // The fixture protocol uses upgrade authentication.
      {"unrecognized-protocol", 400, ""},
  };
  for (const Case &k : cases) {
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", k.offered);
    check(hs.status == k.status, std::string("offered '") + k.offered + "' -> " + std::to_string(k.status) +
                                     ", got " + std::to_string(hs.status));
    // The previous case's connection closing pushes a Closed event: drop those.
    std::vector<grc::live::Event> events;
    if (k.status != 400) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
      while (events.empty() && std::chrono::steady_clock::now() < deadline) {
        for (auto &e : server.take_events()) {
          if (e.kind != grc::live::Event::Closed) events.push_back(std::move(e));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    }
    if (k.status == 101) {
      check(hs.raw.find(std::string("Sec-WebSocket-Protocol: ") + k.chosen + "\r\n") != std::string::npos,
            std::string("offered '") + k.offered + "' echoes " + k.chosen);
      check(events.size() == 1 && events[0].kind == grc::live::Event::Opened &&
                events[0].subprotocol == k.chosen && events[0].origin.empty(),
            std::string("Opened reports subprotocol ") + k.chosen + " and no origin");
    } else if (k.status == 401) {
      check(events.size() == 1 && events[0].kind == grc::live::Event::AuthRejected,
            "the upgrade-auth 401 is an AuthRejected event");
    }
    grc::rs::socket_close(fd);
  }
  {
    // The alternate protocol upgrades when the bearer header is present.
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "test-bearer",
                                       {{"Authorization", "Bearer s3cr3t-token"}});
    check(hs.status == 101, "upgrade with the right bearer header -> 101");
    bool reported = false;
    for (const auto &e : wait_events(server, 1, 2000)) {
      reported = reported || (e.kind == grc::live::Event::Opened && e.subprotocol == "test-bearer");
    }
    check(reported, "reported as test-bearer");
    grc::rs::socket_close(fd);
  }
  server.stop(1000);
}

void test_g7n_origin_on_upgrade() {
  grc::live::Server server;
  std::string error;
  check(server.start(g7n_config(), nullptr, &error), "server starts: " + error);
  {
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                       {{"Origin", kForeign}});
    check(hs.status == 403, "a foreign Origin's upgrade -> 403, got " + std::to_string(hs.status));
    const auto events = wait_events(server, 1, 2000);
    check(events.size() == 1 && events[0].kind == grc::live::Event::OriginRejected &&
              events[0].origin == kForeign && events[0].route == "upgrade" && events[0].method == "GET" &&
              events[0].http_status == 403,
          "one OriginRejected event (route upgrade), no Opened");
    grc::rs::socket_close(fd);
  }
  {
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                       {{"Origin", kOrigin}});
    check(hs.status == 101, "an allowed Origin's upgrade -> 101");
    check(hs.raw.find("Access-Control") == std::string::npos, "the 101 is unchanged (no CORS header)");
    const auto events = wait_events(server, 1, 2000);
    check(events.size() == 1 && events[0].kind == grc::live::Event::Opened && events[0].origin == kOrigin,
          "Opened carries the allowed origin");
    grc::rs::socket_close(fd);
  }
  {
    // Origin is compared exactly: a trailing slash or another port is foreign.
    for (const char *near_origin : {"http://127.0.0.1:5173/", "http://127.0.0.1:5174", "HTTP://127.0.0.1:5173", "null"}) {
      const SocketHandle fd = connect_loopback(server.port());
      const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                         {{"Origin", near_origin}});
      check(hs.status == 403, std::string("near-miss origin '") + near_origin + "' -> 403");
      wait_events(server, 1, 1000);
      grc::rs::socket_close(fd);
    }
  }
  server.stop(1000);
}

void test_g7n_origin_and_cors_on_resources() {
  FakeResourceSource source;
  const std::string hash = make_hash('7');
  source.set(hash, pattern_bytes(32, 9));
  grc::live::Server server;
  grc::live::ServerConfig config = g7n_config();
  config.auth_token = "s3cr3t-token";
  std::string error;
  check(server.start(config, &source, &error), "server starts: " + error);
  const std::string path = config.resource_prefix + hash;
  const std::pair<std::string, std::string> bearer{"Authorization", "Bearer s3cr3t-token"};

  // No Origin: exactly /6 -- no CORS header, OPTIONS is 405.
  {
    const HttpResponse r = one_request(server.port(), "GET", path, {bearer});
    check(r.ok && r.status == 200 && r.headers.count("access-control-allow-origin") == 0 &&
              r.headers.count("vary") == 0,
          "GET without Origin: 200 and no CORS header");
    const HttpResponse o = one_request(server.port(), "OPTIONS", path, {});
    check(o.ok && o.status == 405, "OPTIONS without Origin: 405 as before");
    wait_events(server, 2, 2000);
  }
  // A foreign Origin: 403 on GET and OPTIONS, an OriginRejected event each, never HttpGet.
  for (const char *method : {"GET", "OPTIONS"}) {
    const HttpResponse r = one_request(server.port(), method, path, {bearer, {"Origin", kForeign}});
    check(r.ok && r.status == 403 && r.headers.count("access-control-allow-origin") == 0,
          std::string(method) + " from a foreign Origin -> 403 without CORS");
    const auto events = wait_events(server, 1, 2000);
    check(events.size() == 1 && events[0].kind == grc::live::Event::OriginRejected &&
              events[0].route == "resource" && events[0].method == method && events[0].hash == hash,
          std::string(method) + " 403 is one OriginRejected event (route resource)");
  }
  // An allowed Origin: GET 200 / 404 / 401 add ACAO + Vary.
  {
    const HttpResponse r = one_request(server.port(), "GET", path, {bearer, {"Origin", kOrigin}});
    check(r.ok && r.status == 200 && header_or(r, "access-control-allow-origin") == kOrigin &&
              header_or(r, "vary") == "Origin" && r.body == pattern_bytes(32, 9),
          "allowed GET: 200, ACAO <origin>, Vary: Origin, body intact");
    const HttpResponse missing =
        one_request(server.port(), "GET", config.resource_prefix + make_hash('8'), {bearer, {"Origin", kOrigin}});
    check(missing.ok && missing.status == 404 && header_or(missing, "access-control-allow-origin") == kOrigin,
          "allowed GET of an unknown hash: 404 a page can read (ACAO present)");
    const HttpResponse unauth = one_request(server.port(), "GET", path, {{"Origin", kOrigin}});
    check(unauth.ok && unauth.status == 401 && header_or(unauth, "access-control-allow-origin") == kOrigin,
          "allowed GET without the bearer header: 401 with ACAO");
    const auto events = wait_events(server, 3, 2000);
    check(events.size() == 3 && events[0].kind == grc::live::Event::HttpGet && events[0].method == "GET" &&
              events[0].origin == kOrigin && events[0].http_status == 200,
          "allowed GETs are HttpGet events with method GET and the origin");
  }
  // An allowed Origin's preflight: 204 with exactly the preflight headers, for any hash, with no
  // bearer header, and no Content-Length (RFC 9110 8.6).
  for (const std::string &target : {path, config.resource_prefix + make_hash('8'), config.resource_prefix + "nothex"}) {
    const HttpResponse r = one_request(server.port(), "OPTIONS", target,
                                       {{"Origin", kOrigin},
                                        {"Access-Control-Request-Method", "GET"},
                                        {"Access-Control-Request-Headers", "authorization"}});
    std::map<std::string, std::string> expected = {
        {"access-control-allow-origin", kOrigin}, {"access-control-allow-methods", "GET"},
        {"access-control-allow-headers", "authorization"}, {"access-control-max-age", "7200"},
        {"vary", "Origin"}, {"connection", "keep-alive"}};
    check(r.ok && r.status == 204 && r.headers == expected,
          "preflight of " + target.substr(target.size() - 6) + ": 204 with exactly the preflight headers");
    const auto events = wait_events(server, 1, 2000);
    check(events.size() == 1 && events[0].kind == grc::live::Event::HttpGet && events[0].method == "OPTIONS" &&
              events[0].http_status == 204,
          "a preflight is an HttpGet event with method OPTIONS, status 204");
  }
  server.stop(1000);
}

void test_g7n_sabotage_switches() {
  FakeResourceSource source;
  const std::string hash = make_hash('9');
  source.set(hash, pattern_bytes(8, 1));
  {
    // accept-any-origin: the allowlist is ignored; a foreign origin is answered as allowed.
    grc::live::Server server;
    grc::live::ServerConfig config = g7n_config();
    config.enforce_origins = false;
    std::string error;
    check(server.start(config, &source, &error), "server starts: " + error);
    const HttpResponse r = one_request(server.port(), "GET", config.resource_prefix + hash, {{"Origin", kForeign}});
    check(r.ok && r.status == 200 && header_or(r, "access-control-allow-origin") == kForeign,
          "accept-any-origin: a foreign GET is 200 with ACAO <foreign>");
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                       {{"Origin", kForeign}});
    check(hs.status == 101, "accept-any-origin: a foreign upgrade is 101");
    grc::rs::socket_close(fd);
    server.stop(1000);
  }
  {
    // no-cors: the allowlist still holds, but no Access-Control-* header is ever sent.
    grc::live::Server server;
    grc::live::ServerConfig config = g7n_config();
    config.cors_headers = false;
    std::string error;
    check(server.start(config, &source, &error), "server starts: " + error);
    const HttpResponse r = one_request(server.port(), "GET", config.resource_prefix + hash, {{"Origin", kOrigin}});
    check(r.ok && r.status == 200 && r.headers.count("access-control-allow-origin") == 0 &&
              header_or(r, "vary") == "Origin",
          "no-cors: an allowed GET is 200 without ACAO");
    const HttpResponse o = one_request(server.port(), "OPTIONS", config.resource_prefix + hash, {{"Origin", kOrigin}});
    bool any_acao = false;
    for (const auto &h : o.headers) any_acao = any_acao || h.first.rfind("access-control-", 0) == 0;
    check(o.ok && o.status == 204 && !any_acao, "no-cors: the preflight is 204 with no Access-Control-* header");
    const HttpResponse f = one_request(server.port(), "GET", config.resource_prefix + hash, {{"Origin", kForeign}});
    check(f.ok && f.status == 403, "no-cors: a foreign origin is still 403");
    server.stop(1000);
  }
}

void test_g7n_parse_allowed_origins() {
  std::vector<std::string> out;
  std::string error;
  check(grc::live::parse_allowed_origins("", &out, &error) && out.empty(), "empty -> empty list");
  check(grc::live::parse_allowed_origins("http://127.0.0.1:5173", &out, &error) && out.size() == 1 &&
            out[0] == "http://127.0.0.1:5173",
        "one origin");
  check(grc::live::parse_allowed_origins(" http://127.0.0.1:5173 , https://localhost:8443,http://[::1]:80", &out,
                                         &error) &&
            out.size() == 3 && out[1] == "https://localhost:8443" && out[2] == "http://[::1]:80",
        "a comma list, spaces trimmed, an IPv6 literal");
  // CAR8: portless origins, as a browser serializes a default-port Origin.
  check(grc::live::parse_allowed_origins("https://example.com, http://[::1],http://127.0.0.1", &out, &error) &&
            out.size() == 3 && out[0] == "https://example.com" && out[1] == "http://[::1]" &&
            out[2] == "http://127.0.0.1",
        "portless origins accepted");
  for (const char *bad : {"https://example.com/", "https://example.com/x", "HTTPS://example.com",
                          "https://Example.com", "https://example.com:0", "http://", "http://:", "http://host:",
                          "http://[::1]x", "http://[::1]/", "http://a@b", "https://example.com?q", "https://exa mple.com",
                          "http://127.0.0.1:5173/", "http://127.0.0.1:5173/x",
                          "127.0.0.1:5173", "http://:5173", "HTTP://127.0.0.1:5173", "http://Host:1",
                          "http://127.0.0.1:0", "http://127.0.0.1:65536", "http://127.0.0.1:05173",
                          "http://a@b:1", "http://127.0.0.1:5173,", "http://[::1:80", "*", "null",
                          "http://127.0.0.1:5173?q"}) {
    out = {"stale"};
    error.clear();
    check(!grc::live::parse_allowed_origins(bad, &out, &error) && out.empty() && !error.empty(),
          std::string("refused: '") + bad + "'");
  }
}

}  // namespace

// The first non-loopback IPv4 address of this machine, or "" (the LAN legs then skip).
std::string first_lan_ipv4() {
#ifdef _WIN32
  std::puts("skip LAN address discovery: getifaddrs is unavailable in the Windows test client");
  return "";
#else
  ifaddrs *list = nullptr;
  if (::getifaddrs(&list) != 0) return "";
  std::string found;
  for (ifaddrs *a = list; a != nullptr && found.empty(); a = a->ifa_next) {
    if (a->ifa_addr == nullptr || a->ifa_addr->sa_family != AF_INET || (a->ifa_flags & IFF_UP) == 0) continue;
    const auto *sin = reinterpret_cast<const sockaddr_in *>(a->ifa_addr);
    if ((ntohl(sin->sin_addr.s_addr) >> 24) == 127) continue;
    char buf[INET_ADDRSTRLEN];
    if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) != nullptr) found = buf;
  }
  ::freeifaddrs(list);
  return found;
#endif
}

SocketHandle connect_ipv4(const std::string &host, std::uint16_t port) {
  grc::rs::IpAddress addr;
  if (!grc::rs::parse_ip_literal(host, grc::rs::AddrFamily::IPv4, &addr)) return kInvalidSocket;
  const auto fd = grc::rs::tcp_connect(addr, port, nullptr);
  if (fd != kInvalidSocket) client_timeouts(fd, false);
  return fd;
}

// CAR2 (D10): ServerConfig::allow_non_loopback is the one switch; without it nothing changes.
// ---- track subprotocols ----

const char *const kTrackSp = "render-stream-track.1";

// Waits for one event of `kind` (others are dropped); false on timeout.
bool wait_kind(grc::live::Server &server, grc::live::Event::Kind kind, grc::live::Event *out = nullptr) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (std::chrono::steady_clock::now() < deadline) {
    for (auto &e : server.take_events()) {
      if (e.kind == kind) {
        if (out != nullptr) *out = e;
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return false;
}

void test_trk1_track_upgrade_off() {
  grc::live::Server server;
  auto config = test_server_config();  // default: no track_subprotocols
  check(config.track_subprotocols.empty() && config.max_tracks == 0, "trk1 off: defaults");
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);
  const SocketHandle fd1 = connect_loopback(server.port());
  const Handshake track = do_handshake(fd1, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", kTrackSp);
  const SocketHandle fd2 = connect_loopback(server.port());
  const Handshake unknown = do_handshake(fd2, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "nope.1");
  check(track.ok && track.status == 400, "trk1 off: a track upgrade -> 400, got " + std::to_string(track.status));
  check(!track.raw.empty() && track.raw == unknown.raw,
        "trk1 off: the track upgrade's response is byte-identical to an unknown subprotocol's:\n" + track.raw +
            "\n---\n" + unknown.raw);
  check(wait_events(server, 1, 300).empty(), "trk1 off: no event for either");
  grc::rs::socket_close(fd1);
  grc::rs::socket_close(fd2);
  server.stop(1000);
}

void test_trk1_track_upgrade_on() {
  grc::live::Server server;
  auto config = test_server_config();
  config.track_subprotocols = {kTrackSp};
  config.max_tracks = 1;
  config.max_clients = 1;
  config.auth_token = "s3cr3t-token";
  const std::pair<std::string, std::string> bearer = {"Authorization", "Bearer s3cr3t-token"};
  std::string error;
  check(server.start(config, nullptr, &error), "server starts: " + error);

  // A track upgrade without the bearer header: 101 with the track subprotocol.
  const SocketHandle t1 = connect_loopback(server.port());
  const Handshake hs1 = do_handshake(t1, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", kTrackSp);
  check(hs1.status == 101, "trk1 on: track upgrade without a token -> 101, got " + std::to_string(hs1.status));
  check(hs1.raw.find(std::string("Sec-WebSocket-Protocol: ") + kTrackSp + "\r\n") != std::string::npos,
        "trk1 on: echoes the track subprotocol");
  grc::live::Event opened;
  check(wait_kind(server, grc::live::Event::Opened, &opened) && opened.subprotocol == kTrackSp,
        "trk1 on: Opened reports the track subprotocol");

  // A view upgrade still needs the token.
  {
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "AAAAAAAAAAAAAAAAAAAAAA==");
    check(hs.status == 401, "trk1 on: view upgrade without the token -> 401, got " + std::to_string(hs.status));
    check(wait_kind(server, grc::live::Event::AuthRejected), "trk1 on: ...an AuthRejected event");
    grc::rs::socket_close(fd);
  }
  // A second track upgrade is over max_tracks.
  const SocketHandle t2 = connect_loopback(server.port());
  const Handshake hs2 = do_handshake(t2, "BBBBBBBBBBBBBBBBBBBBBA==", "/render-stream", kTrackSp);
  check(hs2.status == 503, "trk1 on: second track upgrade -> 503, got " + std::to_string(hs2.status));
  grc::rs::socket_close(t2);
  // ...while a view upgrade (with the token) still succeeds: the pools are independent.
  const SocketHandle v1 = connect_loopback(server.port());
  const Handshake hv = do_handshake(v1, "CCCCCCCCCCCCCCCCCCCCCA==", "/render-stream", "render-stream.24", {bearer});
  check(hv.status == 101, "trk1 on: view upgrade beside a track -> 101, got " + std::to_string(hv.status));
  check(wait_kind(server, grc::live::Event::Opened, &opened) && opened.subprotocol == "render-stream.24",
        "trk1 on: the view Opened");
  // And with the view pool full, a view upgrade is 503 while the track stays.
  {
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "DDDDDDDDDDDDDDDDDDDDDA==", "/render-stream", "render-stream.24", {bearer});
    check(hs.status == 503, "trk1 on: second view upgrade -> 503, got " + std::to_string(hs.status));
    grc::rs::socket_close(fd);
  }
  grc::rs::socket_close(v1);
  check(wait_kind(server, grc::live::Event::Closed), "trk1 on: view Closed");

  // A client offering both gets the view subprotocol, in either offer order (and is bearer-checked).
  for (const char *offer : {"render-stream.24, render-stream-track.1", "render-stream-track.1, render-stream.24"}) {
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "EEEEEEEEEEEEEEEEEEEEEA==", "/render-stream", offer, {bearer});
    check(hs.status == 101 && hs.raw.find("Sec-WebSocket-Protocol: render-stream.24\r\n") != std::string::npos,
          std::string("trk1 on: offering '") + offer + "' gets the view subprotocol, got " + hs.raw);
    check(wait_kind(server, grc::live::Event::Opened, &opened) && opened.subprotocol == "render-stream.24",
          std::string("trk1 on: '") + offer + "' Opened as view");
    grc::rs::socket_close(fd);
    check(wait_kind(server, grc::live::Event::Closed), "trk1 on: closed between offers");
  }
  {
    // Offering both without a token: it is a view upgrade, so 401.
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "FFFFFFFFFFFFFFFFFFFFFA==", "/render-stream", "render-stream.24, render-stream-track.1");
    check(hs.status == 401, "trk1 on: both offered without the token -> 401, got " + std::to_string(hs.status));
    grc::rs::socket_close(fd);
  }
  // The track slot returns at its Closed.
  grc::rs::socket_close(t1);
  check(wait_kind(server, grc::live::Event::Closed), "trk1 on: track Closed");
  const SocketHandle t3 = connect_loopback(server.port());
  const Handshake hs3 = do_handshake(t3, "GGGGGGGGGGGGGGGGGGGGGA==", "/render-stream", kTrackSp);
  check(hs3.status == 101, "trk1 on: a track upgrade after the first closed -> 101, got " + std::to_string(hs3.status));
  grc::rs::socket_close(t3);
  server.stop(1000);
}

void test_lan_bind() {
  {
    grc::live::Server server;
    grc::live::ServerConfig config = g7n_config();
    config.host = "0.0.0.0";
    std::string error;
    check(!server.start(config, nullptr, &error) && error == "non-loopback",
          "0.0.0.0 without allow_non_loopback -> non-loopback");
  }
  for (const char *host : {"::", "::ffff:0:0", "not-an-ip", "example.com", "", "0.0.0.0:80", "[::]"}) {
    grc::live::Server server;
    grc::live::ServerConfig config = g7n_config();
    config.host = host;
    config.allow_non_loopback = true;
    std::string error;
    const bool started = server.start(config, nullptr, &error);
    const std::string h = host;
    if (h == "::" || h == "::ffff:0:0") {
      // IPv6 may be absent on a runner: a socket/bind failure is not a policy result.
      check(started || error.rfind("socket:", 0) == 0 || error.rfind("bind:", 0) == 0,
            "host '" + h + "' with allow_non_loopback binds or fails in the OS, got '" + error + "'");
    } else {
      check(!started && error == "non-loopback", "host '" + h + "' is not an IP literal -> non-loopback, got '" + error + "'");
    }
    if (started) server.stop(1000);
  }
  grc::live::Server server;
  grc::live::ServerConfig config = g7n_config();
  config.host = "0.0.0.0";
  config.allow_non_loopback = true;
  std::string error;
  check(server.start(config, nullptr, &error), "0.0.0.0 with allow_non_loopback starts: " + error);
  const std::string lan = first_lan_ipv4();
  std::vector<std::string> via = {"127.0.0.1"};
  if (!lan.empty()) via.push_back(lan);
  else std::printf("rs_ws_test: no non-loopback IPv4 address; the LAN-address connection is skipped\n");
  for (const std::string &host : via) {
    const SocketHandle fd = connect_ipv4(host, server.port());
    check(fd != kInvalidSocket, "connects to 0.0.0.0's listener through " + host);
    if (fd == kInvalidSocket) continue;
    const Handshake ok = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                       {{"Origin", kOrigin}});
    check(ok.status == 101, "an allowed Origin's upgrade through " + host + " -> 101, got " + std::to_string(ok.status));
    wait_events(server, 1, 2000);
    grc::rs::socket_close(fd);
    const SocketHandle fd2 = connect_ipv4(host, server.port());
    const Handshake bad = do_handshake(fd2, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                        {{"Origin", kForeign}});
    check(bad.status == 403, "a foreign Origin through " + host + " -> 403, got " + std::to_string(bad.status));
    wait_events(server, 1, 2000);
    grc::rs::socket_close(fd2);
    // The same listener also enforces the bearer token on resources and the upgrade rules.
    const SocketHandle fd3 = connect_ipv4(host, server.port());
    const Handshake nosub = do_handshake(fd3, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "", {{"Origin", kOrigin}});
    check(nosub.status == 400, "no subprotocol through " + host + " -> 400, got " + std::to_string(nosub.status));
    grc::rs::socket_close(fd3);
  }
  server.stop(1000);
  if (!lan.empty()) {
    // A listener bound to the host address itself.
    grc::live::Server bound;
    grc::live::ServerConfig c2 = g7n_config();
    c2.host = lan;
    c2.allow_non_loopback = true;
    check(bound.start(c2, nullptr, &error), "the host address binds with allow_non_loopback: " + error);
    const SocketHandle fd = connect_ipv4(lan, bound.port());
    check(fd != kInvalidSocket, "connects to " + lan);
    if (fd != kInvalidSocket) grc::rs::socket_close(fd);
    check(connect_loopback(bound.port()) == kInvalidSocket, "a listener bound to " + lan + " is not on 127.0.0.1");
    bound.stop(1000);
  }
}

// Reads until the peer closes or `ms` passes; the first frame, if any.
ServerFrame first_frame_or_close(SocketHandle fd) { return read_server_frame(fd); }

std::uint16_t close_code_of(const ServerFrame &f) {
  return f.ok && f.opcode == 0x8 && f.payload.size() >= 2
             ? static_cast<std::uint16_t>((static_cast<std::uint16_t>(f.payload[0]) << 8) | f.payload[1])
             : 0;
}

// Security: the parser the LAN can now reach. Each case gets its own
// connection; after all of them a fresh handshake still gets a 101.
void test_malformed_inputs_on_lan_listener() {
  grc::live::Server server;
  grc::live::ServerConfig config = g7n_config();
  config.host = "0.0.0.0";
  config.allow_non_loopback = true;
  std::string error;
  check(server.start(config, nullptr, &error), "malformed-input server starts: " + error);
  const auto upgraded = [&]() {
    const SocketHandle fd = connect_loopback(server.port());
    const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24",
                                       {{"Origin", kOrigin}});
    if (hs.status != 101) {
      grc::rs::socket_close(fd);
      return kInvalidSocket;
    }
    wait_events(server, 1, 2000);
    return fd;
  };
  // Headers over 8 KiB without a terminator, then with one.
  for (const bool terminated : {false, true}) {
    const SocketHandle fd = connect_loopback(server.port());
    std::string req = "GET /render-stream HTTP/1.1\r\nHost: x\r\nX-Pad: " + std::string(9000, 'a') + (terminated ? "\r\n\r\n" : "");
    grc::rs::socket_send(fd, req.data(), req.size());
    const auto bytes = recv_some(fd);
    const std::string raw(bytes.begin(), bytes.end());
    check(raw.rfind("HTTP/1.1 400", 0) == 0 || raw.rfind("HTTP/1.1 431", 0) == 0 || raw.empty(),
          std::string("headers over 8 KiB (") + (terminated ? "terminated" : "unterminated") + ") -> 400 or closed, got " + raw.substr(0, 40));
    grc::rs::socket_close(fd);
  }
  // A NUL in the request line, a lone LF head, an absurd method and a 70000-byte target.
  for (const std::string &req : {std::string("GET /render\0stream HTTP/1.1\r\n\r\n", 32), std::string("GET / HTTP/1.1\n\n"),
                                 std::string(300, 'M') + " / HTTP/1.1\r\n\r\n",
                                 "GET /" + std::string(70000, 'p') + " HTTP/1.1\r\n\r\n"}) {
    const SocketHandle fd = connect_loopback(server.port());
    grc::rs::socket_send(fd, req.data(), req.size());
    const auto bytes = recv_some(fd);
    const std::string raw(bytes.begin(), bytes.end());
    check(raw.empty() || raw.rfind("HTTP/1.1 4", 0) == 0, "a malformed head -> 4xx or closed, got " + raw.substr(0, 40));
    grc::rs::socket_close(fd);
  }
  // Frame headers: {description, bytes, expected close code (0: the server just closes)}.
  struct Case {
    const char *what;
    std::vector<std::uint8_t> bytes;
    std::uint16_t code;
  };
  const std::uint8_t k[4] = {1, 2, 3, 4};
  const auto with_key = [&](std::vector<std::uint8_t> v) {
    v.insert(v.end(), k, k + 4);
    return v;
  };
  const Case cases[] = {
      {"RSV1 set", with_key({0xC1, 0x80}), 1002},
      {"RSV2|RSV3 set", with_key({0xB1, 0x80}), 1002},
      {"unmasked frame", {0x81, 0x00}, 1002},
      {"64-bit length with the top bit set", with_key({0x81, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 0}), 1002},
      {"64-bit length 2^40 text", with_key({0x81, 0xFF, 0, 0, 1, 0, 0, 0, 0, 0}), 1009},
      {"16-bit length 65535 text", with_key({0x81, 0xFE, 0xFF, 0xFF}), 1009},
      {"ping with the 16-bit length form", with_key({0x89, 0xFE, 0x00, 0x7E}), 1002},
      {"close with the 64-bit length form", with_key({0x88, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0x7E}), 1002},
      {"fragmented control frame", with_key({0x09, 0x80}), 1002},
      {"reserved opcode 0x3", with_key({0x83, 0x80}), 1002},
      {"reserved opcode 0xB", with_key({0x8B, 0x80}), 1002},
      {"continuation without a start", with_key({0x80, 0x80}), 1002},
      {"binary frame", with_key({0x82, 0x80}), 1003},
  };
  for (const Case &c : cases) {
    const SocketHandle fd = upgraded();
    check(fd != kInvalidSocket, std::string("upgrade before: ") + c.what);
    if (fd == kInvalidSocket) continue;
    grc::rs::socket_send(fd, c.bytes.data(), c.bytes.size());
    const ServerFrame f = first_frame_or_close(fd);
    check(close_code_of(f) == c.code, std::string(c.what) + " closes " + std::to_string(c.code) + ", got " +
                                          std::to_string(close_code_of(f)));
    grc::rs::socket_close(fd);
  }
  {
    // A masked text frame whose payload is not UTF-8.
    const SocketHandle fd = upgraded();
    if (fd != kInvalidSocket) {
      const auto f = client_frame(0x1, {0xC3, 0x28, 0xFF});
      grc::rs::socket_send(fd, f.data(), f.size());
      const ServerFrame r = first_frame_or_close(fd);
      check(close_code_of(r) == 1007 || close_code_of(r) == 1002 || close_code_of(r) == 0,
            "non-UTF-8 text is closed or tolerated without a crash, got " + std::to_string(close_code_of(r)));
      grc::rs::socket_close(fd);
    }
  }
  {
    // A header cut off mid-way and an abrupt close; a frame header cut off and a close.
    const SocketHandle fd = connect_loopback(server.port());
    const std::string half = "GET /render-stream HTTP/1.1\r\nHost: x\r\nUpg";
    grc::rs::socket_send(fd, half.data(), half.size());
    grc::rs::socket_close(fd);
    const SocketHandle fd2 = upgraded();
    if (fd2 != kInvalidSocket) {
      const std::uint8_t part[3] = {0x81, 0xFE, 0x01};
      grc::rs::socket_send(fd2, part, sizeof(part));
      grc::rs::socket_close(fd2);
    }
    wait_events(server, 1, 500);
  }
  const SocketHandle after = upgraded();
  check(after != kInvalidSocket, "the server still upgrades after every malformed input");
  if (after != kInvalidSocket) grc::rs::socket_close(after);
  server.stop(1000);
}

// ---------------------------------------------------------------------------
// wss and https on the same port, through the real net
// module's TLS session (librender_stream_net.so beside this binary, or GRC_LIVE_NET_MODULE),
// with an OpenSSL client and a P-256 certificate generated here at test time (never committed).
// Without OpenSSL at build time or the module at run time these cases print `skip`; with
// --require-tls a skip is a failure (scripts/test/self-test-wss.ts).
// ---------------------------------------------------------------------------

bool g_require_tls = false;

void tls_skip(const std::string &why) {
  if (g_require_tls) {
    check(false, "wss cases required but skipped: " + why);
  } else {
    std::printf("rs_ws_test: skip the wss cases: %s\n", why.c_str());
  }
}

#ifdef GRC_TEST_OPENSSL

struct TestPki {
  std::string dir;
  std::string cert;       // self-signed leaf: CN and SAN localhost, SAN 127.0.0.1
  std::string key;        // its key (PKCS#8)
  std::string other_key;  // a key that is not the certificate's
  std::string empty;      // an empty file
  bool ok = false;
  ~TestPki() {
    for (const std::string &f : {cert, key, other_key, empty}) {
      if (!f.empty()) ::unlink(f.c_str());
    }
    if (!dir.empty()) ::rmdir(dir.c_str());
  }
};

bool write_pem_key(const std::string &path, EVP_PKEY *key) {
  FILE *f = std::fopen(path.c_str(), "w");
  if (f == nullptr) return false;
  const bool ok = PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr) == 1;
  std::fclose(f);
  return ok;
}

void make_pki(TestPki *p) {
  const char *tmp = std::getenv("TMPDIR");
  std::string templ = std::string(tmp != nullptr && *tmp != '\0' ? tmp : "/tmp") + "/rs-ws-test-tls-XXXXXX";
  std::vector<char> buf(templ.begin(), templ.end());
  buf.push_back('\0');
  if (::mkdtemp(buf.data()) == nullptr) return;
  p->dir = buf.data();
  p->cert = p->dir + "/cert.pem";
  p->key = p->dir + "/key.pem";
  p->other_key = p->dir + "/other-key.pem";
  p->empty = p->dir + "/empty.pem";
  EVP_PKEY *key = EVP_EC_gen("P-256");
  EVP_PKEY *other = EVP_EC_gen("P-256");
  X509 *x = X509_new();
  bool ok = key != nullptr && other != nullptr && x != nullptr;
  if (ok) {
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), static_cast<long>(::getpid()) + 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 2L * 24 * 3600);
    X509_set_pubkey(x, key);
    X509_NAME *name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1,
                               -1, 0);
    X509_set_issuer_name(x, name);
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, x, x, nullptr, nullptr, 0);
    X509_EXTENSION *san = X509V3_EXT_conf_nid(nullptr, &ctx, NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");
    ok = san != nullptr && X509_add_ext(x, san, -1) == 1;
    X509_EXTENSION_free(san);
    ok = ok && X509_sign(x, key, EVP_sha256()) > 0;
  }
  if (ok) {
    FILE *f = std::fopen(p->cert.c_str(), "w");
    ok = f != nullptr && PEM_write_X509(f, x) == 1;
    if (f != nullptr) std::fclose(f);
    ok = ok && write_pem_key(p->key, key) && write_pem_key(p->other_key, other);
    FILE *e = std::fopen(p->empty.c_str(), "w");
    ok = ok && e != nullptr;
    if (e != nullptr) std::fclose(e);
  }
  X509_free(x);
  EVP_PKEY_free(key);
  EVP_PKEY_free(other);
  p->ok = ok;
}

// A blocking OpenSSL client over an already-connected socket (the socket's 5 s timeouts apply).
struct TlsClient {
  SocketHandle fd = kInvalidSocket;
  SSL_CTX *ctx = nullptr;
  SSL *ssl = nullptr;
  bool ok = false;
  std::string alpn;
  int version = 0;
  HttpResponse response();
  bool send_idle_input() {
    return SSL_key_update(ssl, SSL_KEY_UPDATE_NOT_REQUESTED) == 1 && SSL_do_handshake(ssl) == 1;
  }
  void expect_eof() {
    std::uint8_t byte;
    check(recv(&byte, 1) == 0, "evicted TLS keep-alive gets close_notify");
  }
  TlsClient() = default;
  TlsClient(const TlsClient &) = delete;
  TlsClient &operator=(const TlsClient &) = delete;
  ~TlsClient() {
    if (ssl != nullptr) SSL_free(ssl);
    if (ctx != nullptr) SSL_CTX_free(ctx);
    if (fd != kInvalidSocket) grc::rs::socket_close(fd);
  }
  bool send(const std::string &s) { return send(reinterpret_cast<const std::uint8_t *>(s.data()), s.size()); }
  bool send(const std::uint8_t *data, std::size_t len) {
    std::size_t off = 0;
    while (off < len) {
      const int n = SSL_write(ssl, data + off, static_cast<int>(std::min<std::size_t>(len - off, 1u << 20)));
      if (n <= 0) return false;
      off += static_cast<std::size_t>(n);
    }
    return true;
  }
  // >0 bytes; 0 on close_notify; -1 on any other end (error, EOF without close_notify, timeout).
  int recv(std::uint8_t *out, std::size_t cap) {
    const int n = SSL_read(ssl, out, static_cast<int>(cap));
    if (n > 0) return n;
    return SSL_get_error(ssl, n) == SSL_ERROR_ZERO_RETURN ? 0 : -1;
  }
  bool recv_exact(std::uint8_t *out, std::size_t len) {
    std::size_t have = 0;
    while (have < len) {
      const int n = recv(out + have, len - have);
      if (n <= 0) return false;
      have += static_cast<std::size_t>(n);
    }
    return true;
  }
};

std::unique_ptr<TlsClient> tls_connect(SocketHandle fd, const TestPki &pki) {
  auto c = std::make_unique<TlsClient>();
  c->fd = fd;
  if (fd == kInvalidSocket) return c;
  c->ctx = SSL_CTX_new(TLS_client_method());
  SSL_CTX_load_verify_locations(c->ctx, pki.cert.c_str(), nullptr);
  SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, nullptr);
  static const unsigned char kAlpn[] = "\x02h2\x08http/1.1";
  SSL_CTX_set_alpn_protos(c->ctx, kAlpn, sizeof(kAlpn) - 1);
  c->ssl = SSL_new(c->ctx);
  SSL_set_fd(c->ssl, fd);
  SSL_set_tlsext_host_name(c->ssl, "localhost");
  SSL_set1_host(c->ssl, "localhost");
  c->ok = SSL_connect(c->ssl) == 1 && SSL_get_verify_result(c->ssl) == X509_V_OK;
  if (c->ok) {
    const unsigned char *proto = nullptr;
    unsigned int len = 0;
    SSL_get0_alpn_selected(c->ssl, &proto, &len);
    if (proto != nullptr) c->alpn.assign(reinterpret_cast<const char *>(proto), len);
    c->version = SSL_version(c->ssl);
  }
  return c;
}

HttpResponse tls_read_http_response(TlsClient &c) {
  HttpResponse out;
  std::vector<std::uint8_t> buf;
  std::uint8_t chunk[65536];
  std::size_t header_end = std::string::npos;
  while (header_end == std::string::npos) {
    const int n = c.recv(chunk, sizeof chunk);
    if (n <= 0) return out;
    buf.insert(buf.end(), chunk, chunk + n);
    for (std::size_t i = 0; i + 4 <= buf.size(); ++i) {
      if (std::memcmp(&buf[i], "\r\n\r\n", 4) == 0) {
        header_end = i;
        break;
      }
    }
  }
  const std::string head(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(header_end));
  out.body.assign(buf.begin() + static_cast<std::ptrdiff_t>(header_end + 4), buf.end());
  std::size_t pos = head.find("\r\n");
  if (head.rfind("HTTP/1.1 ", 0) == 0 && head.size() >= 12) out.status = std::atoi(head.substr(9, 3).c_str());
  while (pos != std::string::npos) {
    const std::size_t start = pos + 2;
    const std::size_t end = head.find("\r\n", start);
    const std::string line = head.substr(start, end == std::string::npos ? std::string::npos : end - start);
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos) {
      std::string name = line.substr(0, colon);
      for (char &ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      std::string value = line.substr(colon + 1);
      while (!value.empty() && value[0] == ' ') value.erase(0, 1);
      out.headers.emplace(name, value);
    }
    pos = end;
  }
  const auto cl = out.headers.find("content-length");
  const std::size_t want = cl == out.headers.end() ? 0 : static_cast<std::size_t>(std::strtoull(cl->second.c_str(), nullptr, 10));
  while (out.body.size() < want) {
    const int n = c.recv(chunk, sizeof chunk);
    if (n <= 0) return out;
    out.body.insert(out.body.end(), chunk, chunk + n);
  }
  out.ok = out.body.size() == want;
  return out;
}

HttpResponse TlsClient::response() { return tls_read_http_response(*this); }

ServerFrame tls_read_server_frame(TlsClient &c) {
  ServerFrame out;
  std::uint8_t head[2];
  if (!c.recv_exact(head, 2)) return out;
  out.fin = (head[0] & 0x80) != 0;
  out.opcode = head[0] & 0x0F;
  if ((head[1] & 0x80) != 0) return out;
  std::uint64_t len = head[1] & 0x7F;
  std::size_t header_len = 2;
  if (len == 126 || len == 127) {
    const std::size_t ext_len = len == 126 ? 2 : 8;
    std::uint8_t ext[8];
    if (!c.recv_exact(ext, ext_len)) return out;
    len = 0;
    for (std::size_t i = 0; i < ext_len; ++i) len = (len << 8) | ext[i];
    header_len += ext_len;
  }
  out.payload.resize(static_cast<std::size_t>(len));
  if (len > 0 && !c.recv_exact(out.payload.data(), out.payload.size())) return out;
  out.header_len = header_len;
  out.ok = true;
  return out;
}

const std::vector<std::pair<std::string, std::string>> kOriginHeader = {{"Origin", "http://127.0.0.1:5173"}};

// The module's TLS table and a context over the test pair, or null (the cases skip).
std::unique_ptr<grc::live::NetTlsContext> tls_context(const TestPki &pki) {
  std::string error;
  const grc_net_tls_table_v1 *t = grc::live::load_net_tls(std::getenv("GRC_LIVE_NET_MODULE"), &error);
  if (t == nullptr) {
    tls_skip(error);
    return nullptr;
  }
  auto ctx = grc::live::NetTlsContext::create(t, pki.cert, pki.key, &error);
  check(ctx != nullptr, "the test pair loads: " + error);
  if (ctx != nullptr) check(ctx->cert_sha256().size() == 64, "the context reports the leaf's SHA-256");
  return ctx;
}

void test_wss_bad_pair(const TestPki &pki) {
  std::string error;
  const grc_net_tls_table_v1 *t = grc::live::load_net_tls(std::getenv("GRC_LIVE_NET_MODULE"), &error);
  if (t == nullptr) return;
  const std::pair<std::string, std::string> cases[] = {
      {pki.cert, pki.other_key},           // the CAR4 sabotage row: key not matching cert
      {pki.cert, pki.dir + "/missing.pem"},
      {pki.dir + "/missing.pem", pki.key},
      {pki.empty, pki.key},
      {pki.cert, pki.empty},
      {pki.key, pki.cert},  // swapped
  };
  for (const auto &c : cases) {
    error.clear();
    auto ctx = grc::live::NetTlsContext::create(t, c.first, c.second, &error);
    check(ctx == nullptr, "a bad pair is refused: " + c.first + " / " + c.second);
    check(error.rfind("tls-config-invalid: ", 0) == 0, "a bad pair is tls-config-invalid (got " + error + ")");
  }
}

grc::live::ServerConfig wss_config(grc::live::TlsContext *ctx) {
  grc::live::ServerConfig config = g7n_config();
  config.tls = ctx;
  config.codings = {grc::live::Coding::Zstd, grc::live::Coding::Gzip};
  return config;
}

void test_wss_upgrade_frames_and_stop(const TestPki &pki, grc::live::TlsContext *ctx) {
  SendProbe probe;
  grc::live::Server server;
  server.set_send_observer_for_test(&probe);
  std::string error;
  check(server.start(wss_config(ctx), nullptr, &error), "wss server starts: " + error);
  auto c = tls_connect(connect_loopback(server.port()), pki);
  check(c->ok, "the TLS handshake completes and the leaf verifies");
  if (!c->ok) {
    server.stop(0);
    return;
  }
  check(c->alpn == "http/1.1", "ALPN picks http/1.1 (got '" + c->alpn + "')");
  check(c->version == TLS1_3_VERSION, "TLS 1.3");
  check(c->send(http_request("dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24", kOriginHeader)),
        "upgrade request over TLS");
  const HttpResponse up = tls_read_http_response(*c);
  check(up.status == 101, "the upgrade over TLS gets 101 (got " + std::to_string(up.status) + ")");
  check(header_or(up, "sec-websocket-accept") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", "the accept key over TLS");
  const auto opened = wait_events(server, 1, 2000);
  check(!opened.empty() && opened[0].kind == grc::live::Event::Opened && opened[0].subprotocol == "render-stream.24",
        "Opened, render-stream.24");
  const std::uint32_t conn = opened.empty() ? 0 : opened[0].conn;
  const auto text = client_frame(0x1, std::vector<std::uint8_t>{'h', 'i', ' ', 't', 'l', 's'});
  check(c->send(text.data(), text.size()), "a masked text frame over TLS");
  const auto got = wait_events(server, 1, 2000);
  check(got.size() == 1 && got[0].kind == grc::live::Event::Text && got[0].text == "hi tls", "Text event over TLS");
  // 8 MiB, several times kTlsChunk: the chunked encrypt-as-the-socket-drains path.
  const std::vector<std::uint8_t> big = pattern_bytes(8u << 20, 7);
  check(server.send_binary(conn, big), "8 MiB send_binary");
  check(server.send_text(conn, "after"), "a text after it");
  const ServerFrame f1 = tls_read_server_frame(*c);
  check(f1.ok && f1.opcode == 0x2 && f1.header_len == 10 && f1.payload == big, "8 MiB arrives byte-exact over TLS");
  const ServerFrame f2 = tls_read_server_frame(*c);
  check(f2.ok && f2.opcode == 0x1 && std::string(f2.payload.begin(), f2.payload.end()) == "after", "then the text");
  const auto drained = wait_stats_until(
      server, conn, [](const grc::live::Server::ConnStats &s) { return s.queued_bytes == 0; }, 2000);
  check(drained.queued_bytes == 0 && drained.sent_messages == 2, "queued_bytes returns to 0 (ciphertext included)");
  // With nothing queued, a TLS session is still the I/O thread's to write.
  check(server.send_text(conn, "idle"), "a text on the drained session");
  const ServerFrame f3 = tls_read_server_frame(*c);
  check(f3.ok && std::string(f3.payload.begin(), f3.payload.end()) == "idle", "it arrives");
  check(probe.direct_sends == 0 && probe.wakes == 3, "no TLS frame is sent by the enqueuing thread");
  const grc::live::Server::TlsStats ts = server.tls_stats();
  check(ts.tls_connections == 1 && ts.handshakes == 1 && ts.tls_failed == 0 && ts.plaintext_loopback == 0,
        "tls_stats: one TLS connection, one handshake");
  // stop(): close 1000 "shutdown", then close_notify, then the TCP close.
  std::thread stopper([&] { server.stop(2000); });
  const ServerFrame close = tls_read_server_frame(*c);
  check(close_code_of(close) == 1000, "stop() sends close 1000 over TLS");
  std::uint8_t tail[16];
  check(c->recv(tail, sizeof tail) == 0, "then close_notify (a clean TLS end, not a bare EOF)");
  stopper.join();
}

void test_wss_close_while_client_sends(const TestPki &pki, grc::live::TlsContext *ctx) {
  grc::live::Server server;
  std::string error;
  check(server.start(wss_config(ctx), nullptr, &error), "linger WSS server starts: " + error);
  auto c = tls_connect(connect_loopback(server.port()), pki);
  check(c->ok, "linger WSS TLS handshake");
  if (!c->ok) {
    server.stop(0);
    return;
  }
  check(c->send(http_request("dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24", kOriginHeader)),
        "linger WSS upgrade request");
  check(tls_read_http_response(*c).status == 101, "linger WSS upgrade");
  const std::uint32_t conn = expect_opened(server);
  check(conn != 0, "linger WSS opened");
  // OpenSSL's socket BIO uses write(), unlike the raw client's MSG_NOSIGNAL send().
  // Keep a reset observable as a failed check rather than terminating the test process.
  const auto previous_sigpipe = std::signal(SIGPIPE, SIG_IGN);
  std::atomic<bool> started{false};
  std::atomic<bool> closing{false};
  double trailing_ms = 0;
  int sent_after_close = 0;
  int first_send_error = 0;
  std::thread writer([&] {
    const auto frame = client_text(std::string(1024, 'x'));
    do {
      c->send(frame.data(), frame.size());
      started.store(true);
      pause_one_millisecond();
    } while (!closing.load());
    const auto trailing_start = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
      errno = 0;
      if (c->send(frame.data(), frame.size())) {
        ++sent_after_close;
      } else if (first_send_error == 0) {
        first_send_error = errno;
      }
      std::this_thread::sleep_until(trailing_start + (i + 1) * kTrailingFrameInterval);
    }
    trailing_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - trailing_start).count();
  });
  while (!started.load()) std::this_thread::yield();
  check(server.send_text(conn, "final text"), "linger WSS queues final text");
  server.close(conn, 1008, "track-rate");
  closing.store(true);
  writer.join();
  std::printf("linger WSS 100 trailing frames: %.3f ms (bound < 500 ms)\n", trailing_ms);
  check(trailing_ms < 500, "linger WSS trailing loop finishes within half the 1000 ms linger deadline, ms=" +
                               std::to_string(trailing_ms));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const ServerFrame text = tls_read_server_frame(*c);
  check(text.ok && text.opcode == 1 && std::string(text.payload.begin(), text.payload.end()) == "final text",
        "linger WSS receives complete final text");
  const ServerFrame close = tls_read_server_frame(*c);
  const std::vector<std::uint8_t> expected = {0x03, 0xf0, 't', 'r', 'a', 'c', 'k', '-', 'r', 'a', 't', 'e'};
  check(close.ok && close.opcode == 8 && close.payload == expected,
        "linger WSS receives complete close 1008 track-rate");
  std::uint8_t tail[16];
  errno = 0;
  const int end = c->recv(tail, sizeof tail);
  const int recv_error = errno;
  check(end == 0, "linger WSS receives close_notify, recv=" + std::to_string(end) +
                      " errno=" + std::to_string(recv_error) + " (" + std::strerror(recv_error) + ")");
  expect_clean_eof(c->fd, "linger WSS");
  check(sent_after_close == 100, "linger WSS accepts 100 trailing TLS records, sent=" +
                                    std::to_string(sent_after_close) + " first errno=" +
                                    std::to_string(first_send_error) + " (" + std::strerror(first_send_error) + ")");
  const auto events = server.take_events();
  check(closed_count(events, conn) == 1, "linger WSS exactly one Closed at flush");
  bool after_closed = false;
  for (const auto &e : events) {
    if (e.conn != conn) continue;
    if (e.kind == grc::live::Event::Closed) {
      after_closed = true;
      check(e.code == 1008 && e.reason == "track-rate", "linger WSS Closed retains code and reason");
    } else {
      check(!after_closed, "linger WSS no events after Closed");
    }
  }
  check(server.tls_stats().tls_failed == 0, "linger WSS trailing ciphertext causes no TLS failure");
  c.reset();
  std::signal(SIGPIPE, previous_sigpipe);
  const auto start = std::chrono::steady_clock::now();
  server.stop(1500);
  const double wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  std::printf("linger WSS stop(1500): %.3f ms\n", wall_ms);
  check(wall_ms < 2000, "linger WSS stop bounded");
  check(closed_count(server.take_events(), conn) == 0, "linger WSS no duplicate Closed at peer FIN/stop");
}

void test_wss_resources(const TestPki &pki, grc::live::TlsContext *ctx) {
  CodedResourceSource source;
  const std::string a = make_hash('a');
  const std::string b = make_hash('b');
  source.set(a, compressible_bytes(300000));
  source.set(b, pattern_bytes(1u << 20, 3));
  grc::live::Server server;
  std::string error;
  check(server.start(wss_config(ctx), &source, &error), "wss resource server starts: " + error);
  auto c = tls_connect(connect_loopback(server.port()), pki);
  check(c->ok, "https handshake");
  if (!c->ok) {
    server.stop(0);
    return;
  }
  // Five requests on one keep-alive TLS connection.
  const std::string path_a = "/resources/sha256/" + a;
  const std::string path_b = "/resources/sha256/" + b;
  c->send(plain_http_request("GET", path_b));
  const HttpResponse r1 = tls_read_http_response(*c);
  check(r1.ok && r1.status == 200 && r1.body == *source.lookup(b), "https GET 200, 1 MiB byte-exact");
  check(header_or(r1, "etag") == "\"" + b + "\"", "https ETag");
  check(header_or(r1, "cache-control") == "private, max-age=31536000, immutable", "https Cache-Control");
  c->send(plain_http_request("GET", path_b, {{"If-None-Match", "\"" + b + "\""}}));
  const HttpResponse r2 = tls_read_http_response(*c);
  check(r2.ok && r2.status == 304 && r2.body.empty() && header_or(r2, "etag") == "\"" + b + "\"",
        "https If-None-Match -> 304, same ETag");
  c->send(plain_http_request("GET", path_a, {{"Accept-Encoding", "gzip, zstd"}}));
  const HttpResponse r3 = tls_read_http_response(*c);
  std::vector<std::uint8_t> plain;
  check(r3.ok && r3.status == 200 && header_or(r3, "content-encoding") == "zstd" &&
            grc::rs::http_coding::zstd_decompress(r3.body.data(), r3.body.size(), &plain) &&
            plain == *source.lookup(a),
        "https zstd body decodes to the identity bytes");
  check(header_or(r3, "etag") == "\"" + a + "-zstd\"", "https coded ETag");
  check(header_or(r3, "vary").find("Accept-Encoding") != std::string::npos, "https Vary: Accept-Encoding");
  c->send(plain_http_request("GET", path_a, {{"Accept-Encoding", "gzip"}}));
  const HttpResponse r4 = tls_read_http_response(*c);
  plain.clear();
  check(r4.ok && r4.status == 200 && header_or(r4, "content-encoding") == "gzip" &&
            grc::rs::http_coding::gzip_decompress(r4.body.data(), r4.body.size(), &plain) &&
            plain == *source.lookup(a),
        "https gzip body decodes to the identity bytes");
  c->send(plain_http_request("GET", path_a, {{"Accept-Encoding", "zstd"}, {"If-None-Match", "\"" + a + "-zstd\""}}));
  const HttpResponse r5 = tls_read_http_response(*c);
  check(r5.ok && r5.status == 304 && r5.body.empty(), "https coded If-None-Match -> 304");
  const auto events = wait_events(server, 5, 2000);
  std::string statuses;
  for (const auto &e : events) {
    if (e.kind == grc::live::Event::HttpGet) statuses += std::to_string(e.http_status) + " ";
  }
  check(statuses == "200 304 200 200 304 ", "HttpGet events over https: " + statuses);
  check(events.size() >= 3 && events[2].coding == "zstd" && events[2].coded_bytes == r3.body.size(),
        "the coded GET reports its coding and wire bytes");
  // Plaintext from loopback, same port: still served (D12).
  const HttpResponse plain_get = one_request(server.port(), "GET", path_b, {});
  check(plain_get.ok && plain_get.status == 200 && plain_get.body == *source.lookup(b),
        "plaintext GET from loopback on the TLS port: 200");
  const SocketHandle fd = connect_loopback(server.port());
  const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24", kOriginHeader);
  check(hs.status == 101, "plaintext upgrade from loopback on the TLS port: 101");
  grc::rs::socket_close(fd);
  const grc::live::Server::TlsStats ts = server.tls_stats();
  check(ts.tls_connections == 1 && ts.plaintext_loopback == 2 && ts.tls_required == 0,
        "tls_stats: 1 TLS, 2 plaintext loopback (" + std::to_string(ts.tls_connections) + ", " +
            std::to_string(ts.plaintext_loopback) + ")");
  server.stop(1000);
}

void test_wss_tls_required_off_loopback(const TestPki &pki, grc::live::TlsContext *ctx) {
  const std::string lan = first_lan_ipv4();
  if (lan.empty()) {
    std::printf("rs_ws_test: unavailable: no non-loopback IPv4 address; the tls-required case is skipped\n");
    return;
  }
  FakeResourceSource source;
  const std::string b = make_hash('b');
  source.set(b, pattern_bytes(4096, 9));
  grc::live::ServerConfig config = wss_config(ctx);
  config.host = "0.0.0.0";
  config.allow_non_loopback = true;
  grc::live::Server server;
  std::string error;
  check(server.start(config, &source, &error), "wss on 0.0.0.0 starts: " + error);
  // Plaintext GET and upgrade through the LAN address: 403 "tls-required", then the TCP close.
  for (const std::string &req :
       {plain_http_request("GET", "/resources/sha256/" + b),
        http_request("dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24", kOriginHeader)}) {
    const SocketHandle fd = connect_ipv4(lan, server.port());
    grc::rs::socket_send(fd, req.data(), req.size());
    const HttpResponse r = read_http_response(fd);
    check(r.ok && r.status == 403 && std::string(r.body.begin(), r.body.end()) == "tls-required\n",
          "plaintext from " + lan + " is 403 tls-required (got " + std::to_string(r.status) + ")");
    std::uint8_t tail[8];
    check(grc::rs::socket_recv(fd, tail, sizeof tail) == 0, "and the TCP connection closes");
    grc::rs::socket_close(fd);
  }
  check(wait_events(server, 1, 200).empty(), "a tls-required refusal raises no event");
  // TLS through the LAN address: served.
  auto c = tls_connect(connect_ipv4(lan, server.port()), pki);
  check(c->ok, "TLS through " + lan + " handshakes");
  if (c->ok) {
    c->send(plain_http_request("GET", "/resources/sha256/" + b));
    const HttpResponse r = tls_read_http_response(*c);
    check(r.ok && r.status == 200 && r.body == *source.lookup(b), "https GET through the LAN address: 200");
  }
  // Plaintext from loopback on the same 0.0.0.0 listener: still served.
  const HttpResponse lo = one_request(server.port(), "GET", "/resources/sha256/" + b, {});
  check(lo.ok && lo.status == 200, "plaintext from loopback on the 0.0.0.0 listener: 200");
  const grc::live::Server::TlsStats ts = server.tls_stats();
  check(ts.tls_required == 2 && ts.tls_connections == 1 && ts.plaintext_loopback == 1 && ts.plaintext_lan == 0,
        "tls_stats: 2 tls-required, 1 TLS, 1 plaintext loopback, 0 plaintext LAN");
  server.stop(1000);
}

// D12, GRC_LIVE_LAN_PLAINTEXT=allow: with ServerConfig::lan_plaintext the same listener serves
// plaintext through the LAN address too (a plain-http LAN page's ws and GETs), TLS unchanged.
void test_wss_lan_plaintext(const TestPki &pki, grc::live::TlsContext *ctx) {
  const std::string lan = first_lan_ipv4();
  if (lan.empty()) {
    std::printf("rs_ws_test: unavailable: no non-loopback IPv4 address; the lan-plaintext case is skipped\n");
    return;
  }
  FakeResourceSource source;
  const std::string b = make_hash('b');
  source.set(b, pattern_bytes(4096, 9));
  grc::live::ServerConfig config = wss_config(ctx);
  config.host = "0.0.0.0";
  config.allow_non_loopback = true;
  config.lan_plaintext = true;
  grc::live::Server server;
  std::string error;
  check(server.start(config, &source, &error), "wss with lan_plaintext on 0.0.0.0 starts: " + error);
  // Plaintext GET through the LAN address: 200, byte-exact.
  {
    const SocketHandle fd = connect_ipv4(lan, server.port());
    const std::string req = plain_http_request("GET", "/resources/sha256/" + b);
    grc::rs::socket_send(fd, req.data(), req.size());
    const HttpResponse r = read_http_response(fd);
    check(r.ok && r.status == 200 && r.body == *source.lookup(b),
          "lan_plaintext: plaintext GET from " + lan + " is 200 (got " + std::to_string(r.status) + ")");
    grc::rs::socket_close(fd);
  }
  // Plaintext upgrade through the LAN address: 101, an Opened event, text in.
  {
    const SocketHandle fd = connect_ipv4(lan, server.port());
    const Handshake hs = do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24", kOriginHeader);
    check(hs.status == 101, "lan_plaintext: plaintext upgrade from " + lan + " is 101 (got " +
                                std::to_string(hs.status) + ")");
    const auto frame = client_text("hello");
    grc::rs::socket_send(fd, frame.data(), frame.size());
    const auto events = wait_events(server, 3, 2000);  // the GET's HttpGet, Opened, Text
    bool opened = false;
    bool text = false;
    for (const auto &e : events) {
      opened |= e.kind == grc::live::Event::Opened;
      text |= e.kind == grc::live::Event::Text && e.text == "hello";
    }
    check(opened && text, "lan_plaintext: the plaintext LAN session opens and its text arrives");
    grc::rs::socket_close(fd);
  }
  // TLS through the LAN address: still served.
  auto c = tls_connect(connect_ipv4(lan, server.port()), pki);
  check(c->ok, "lan_plaintext: TLS through " + lan + " handshakes");
  if (c->ok) {
    c->send(plain_http_request("GET", "/resources/sha256/" + b));
    const HttpResponse r = tls_read_http_response(*c);
    check(r.ok && r.status == 200 && r.body == *source.lookup(b), "lan_plaintext: https GET through the LAN address: 200");
  }
  const HttpResponse lo = one_request(server.port(), "GET", "/resources/sha256/" + b, {});
  check(lo.ok && lo.status == 200, "lan_plaintext: plaintext from loopback: 200");
  const grc::live::Server::TlsStats ts = server.tls_stats();
  check(ts.plaintext_lan == 2 && ts.tls_required == 0 && ts.tls_connections == 1 && ts.plaintext_loopback == 1,
        "lan_plaintext tls_stats: 2 plaintext LAN, 0 tls-required, 1 TLS, 1 plaintext loopback (" +
            std::to_string(ts.plaintext_lan) + ", " + std::to_string(ts.tls_required) + ", " +
            std::to_string(ts.tls_connections) + ", " + std::to_string(ts.plaintext_loopback) + ")");
  server.stop(1000);
}

void test_wss_bad_records(const TestPki &pki, grc::live::TlsContext *ctx) {
  grc::live::Server server;
  std::string error;
  check(server.start(wss_config(ctx), nullptr, &error), "wss server starts: " + error);
  {
    // A handshake record that is not a ClientHello: an alert, then the close.
    const SocketHandle fd = connect_loopback(server.port());
    // One record holding a ClientHello whose body is one byte: a decode error, not a wait.
    const std::uint8_t junk[] = {0x16, 0x03, 0x01, 0x00, 0x05, 0x01, 0x00, 0x00, 0x01, 0xff};
    grc::rs::socket_send(fd, junk, sizeof junk);
    std::vector<std::uint8_t> got;
    std::uint8_t buf[256];
    for (;;) {
      const std::ptrdiff_t n = grc::rs::socket_recv(fd, buf, sizeof buf);
      if (n <= 0) break;
      got.insert(got.end(), buf, buf + n);
    }
    check(!got.empty() && got[0] == 0x15, "a bad ClientHello gets a TLS alert record, then the close");
    grc::rs::socket_close(fd);
  }
  {
    // A session that opened a WebSocket, then sends a forged application-data record: the
    // session fails, the hub sees Closed 1006 "tls error".
    auto c = tls_connect(connect_loopback(server.port()), pki);
    check(c->ok, "handshake");
    c->send(http_request("dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24", kOriginHeader));
    check(tls_read_http_response(*c).status == 101, "upgrade");
    const std::uint32_t conn = expect_opened(server);
    check(conn != 0, "opened");
    std::uint8_t forged[5 + 32] = {0x17, 0x03, 0x03, 0x00, 0x20};
    for (std::size_t i = 5; i < sizeof forged; ++i) forged[i] = static_cast<std::uint8_t>(i);
    grc::rs::socket_send(c->fd, forged, sizeof forged);
    const auto events = wait_events(server, 1, 2000);
    check(events.size() == 1 && events[0].kind == grc::live::Event::Closed && events[0].code == 1006 &&
              events[0].reason == "tls error",
          "a forged record closes the session: Closed 1006 tls error");
  }
  const grc::live::Server::TlsStats ts = server.tls_stats();
  check(ts.tls_connections == 2 && ts.tls_failed == 2, "tls_stats: both sessions failed");
  // The server goes on serving.
  auto c = tls_connect(connect_loopback(server.port()), pki);
  check(c->ok, "a fresh handshake after the failures");
  server.stop(1000);
}

// Not a check: handshake time and send throughput, TLS against plaintext on one server
// (--tls-bench; the numbers came from it).
void tls_bench(const TestPki &pki, grc::live::TlsContext *ctx) {
  grc::live::Server server;
  std::string error;
  if (!server.start(wss_config(ctx), nullptr, &error)) return;
  const auto now = [] { return std::chrono::steady_clock::now(); };
  const int handshakes = 200;
  auto t0 = now();
  for (int i = 0; i < handshakes; ++i) {
    auto c = tls_connect(connect_loopback(server.port()), pki);
    if (!c->ok) {
      std::printf("tls-bench: handshake %d failed\n", i);
      return;
    }
  }
  const double hs_ms = std::chrono::duration<double, std::milli>(now() - t0).count() / handshakes;
  std::printf("tls-bench: connect+handshake %.3f ms (mean of %d, client and server on one machine)\n", hs_ms,
              handshakes);
  for (const std::size_t size : {std::size_t{1024}, std::size_t{64u << 10}, std::size_t{1u << 20}}) {
    const int count = static_cast<int>(std::max<std::size_t>(64, (256u << 20) / size / 4));
    double secs[2] = {1e30, 1e30};  // the best of 5 alternating rounds each
    for (int round = 0; round < 10; ++round) {
      const int tls = round % 2;
      std::unique_ptr<TlsClient> c;
      SocketHandle fd = connect_loopback(server.port());
      if (tls == 1) {
        c = tls_connect(fd, pki);
        c->send(http_request("dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24", kOriginHeader));
        tls_read_http_response(*c);
      } else {
        do_handshake(fd, "dGhlIHNhbXBsZSBub25jZQ==", "/render-stream", "render-stream.24", kOriginHeader);
      }
      const std::uint32_t conn = expect_opened(server);
      const std::vector<std::uint8_t> msg = pattern_bytes(size, 1);
      t0 = now();
      for (int i = 0; i < count; ++i) {
        server.send_binary(conn, msg);
        const ServerFrame f = tls == 1 ? tls_read_server_frame(*c) : read_server_frame(fd);
        if (!f.ok) {
          std::printf("tls-bench: frame %d failed\n", i);
          return;
        }
      }
      secs[tls] = std::min(secs[tls], std::chrono::duration<double>(now() - t0).count());
      if (tls == 0) grc::rs::socket_close(fd);
      server.close(conn, 1000, "");
      wait_events(server, 1, 1000);
    }
    std::printf("tls-bench: %zu-byte messages x %d, send->received round: plain %.2f us, tls %.2f us (+%.2f us, "
                "x%.2f)\n",
                size, count, secs[0] / count * 1e6, secs[1] / count * 1e6, (secs[1] - secs[0]) / count * 1e6,
                secs[1] / secs[0]);
  }
  server.stop(0);
}

void test_partial_tls_get(const TestPki &pki, grc::live::TlsContext *tls) {
  FakeResourceSource source;
  const auto hash = make_hash('a');
  source.set(hash, pattern_bytes(8, 4));
  auto config = g7n_config();
  config.tls = tls;
  config.max_http_clients = 2;
  const auto get = plain_http_request("GET", config.resource_prefix + hash);
  for (bool split_header : {true, false}) {
    grc::live::Server server;
    std::string error;
    check(server.start(config, &source, &error), "partial TLS GET server starts: " + error);
    auto active = tls_connect(connect_loopback(server.port()), pki);
    check(active->send(get) && active->response().status == 200, "first HTTPS GET");

    // Capture OpenSSL's second GET so the server sees only part of its encrypted
    // record while two other clients complete their handshakes and GETs.
    BIO *out = BIO_new(BIO_s_mem());
    SSL_set0_wbio(active->ssl, out);
    check(active->send(get), "encrypt second GET");
    char *record = nullptr;
    const long size = BIO_get_mem_data(out, &record);
    check(size > 5, "encrypted GET has a record body");
    if (size <= 5) return;
    const long split = split_header ? 4 : size - 1;
    check(grc::rs::socket_send(active->fd, record, split) == split, "send partial TLS record");
    auto idle = tls_connect(connect_loopback(server.port()), pki);
    check(idle->send(get) && idle->response().status == 200, "second HTTPS slot");
    auto late = tls_connect(connect_loopback(server.port()), pki);
    check(late->send(get) && late->response().status == 200, "late HTTPS GET admitted");
    const bool complete = grc::rs::socket_send(active->fd, record + split, size - split) == size - split &&
                          active->response().status == 200;
    check(complete, split_header ? "partial TLS header protects GET" : "partial TLS body protects GET");
    if (complete) idle->expect_eof();
    server.stop(0);
  }
}

#endif  // GRC_TEST_OPENSSL

void test_wss(bool bench) {
#ifdef GRC_TEST_OPENSSL
  TestPki pki;
  make_pki(&pki);
  check(pki.ok, "the test certificate is generated");
  if (!pki.ok) return;
  std::unique_ptr<grc::live::NetTlsContext> ctx = tls_context(pki);
  if (ctx == nullptr) return;
  if (bench) {
    tls_bench(pki, ctx.get());
    return;
  }
  test_wss_bad_pair(pki);
  test_wss_upgrade_frames_and_stop(pki, ctx.get());
  test_wss_close_while_client_sends(pki, ctx.get());
  test_wss_resources(pki, ctx.get());
  test_partial_tls_get(pki, ctx.get());
  test_http_slots(ctx.get(), [&](std::uint16_t port) { return tls_connect(connect_loopback(port), pki); });
  test_wss_tls_required_off_loopback(pki, ctx.get());
  test_wss_lan_plaintext(pki, ctx.get());
  test_wss_bad_records(pki, ctx.get());
#else
  (void)bench;
  tls_skip("built without OpenSSL (the test client)");
#endif
}

// --send-contention: how long a thread waits for the server's lock while a second thread sends on
// another connection, as the duration of stats(), which takes the lock and copies five counters.
// Uses the public API and the send observer, so the same harness runs against an rs_ws.cpp with no
// direct send (which never calls the observer: 0 direct). Timing: run it alone.
void bench_send_contention() {
  using Clock = std::chrono::steady_clock;
  constexpr int kSamples = 100000;
  for (const std::size_t len : {std::size_t{4096}, kDirectPayload}) {
    SendProbe probe;  // outlives the server
    grc::live::Server server;
    server.set_send_observer_for_test(&probe);
    grc::live::ServerConfig config = test_server_config();
    config.max_clients = 2;
    std::string error;
    check(server.start(config, nullptr, &error), "server starts: " + error);
    SocketHandle fds[2];
    std::uint32_t conns[2];
    std::thread drains[2];
    for (int i = 0; i < 2; ++i) {
      fds[i] = connect_loopback(server.port());
      do_handshake(fds[i], "dGhlIHNhbXBsZSBub25jZQ==");
      conns[i] = expect_opened(server);
      check(conns[i] != 0, "opened for contention");
      drains[i] = std::thread([fd = fds[i]] {
        std::vector<std::uint8_t> buf(1u << 16);
        while (grc::rs::socket_recv(fd, buf.data(), buf.size()) > 0) {
        }
      });
    }
    std::atomic<bool> done{false};
    std::uint64_t others = 0;
    std::thread other([&] {
      const auto frame = pattern_bytes(len, 1);
      while (!done.load()) {
        if (server.send_binary(conns[1], frame)) ++others;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
    });
    const std::vector<std::uint8_t> own(512, 0x11);
    std::uint64_t own_sends = 0;
    std::vector<double> waits;
    waits.reserve(kSamples);
    auto next_frame = Clock::now();
    for (int i = 0; i < kSamples; ++i) {
      // The measuring thread's own frames, at a game's rate.
      if (Clock::now() >= next_frame) {
        if (server.send_binary(conns[0], own)) ++own_sends;
        next_frame += std::chrono::milliseconds(16);
      }
      const auto a = Clock::now();
      server.stats(conns[0]);
      const auto b = Clock::now();
      waits.push_back(std::chrono::duration<double, std::micro>(b - a).count());
      std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
    done = true;
    other.join();
    server.stop(1000);
    for (int i = 0; i < 2; ++i) {
      drains[i].join();
      grc::rs::socket_close(fds[i]);
    }
    check(others > 0, "the second thread sent, so there was contention to measure");
    std::sort(waits.begin(), waits.end());
    std::printf("send-contention: other-frame-payload %zu B, %d samples, %llu other sends, %d direct of %llu sends: "
                "mu wait p50 %.2f us, p99 %.2f us, max %.2f us\n",
                len, kSamples, static_cast<unsigned long long>(others), probe.direct_sends.load(),
                static_cast<unsigned long long>(others + own_sends), waits[kSamples / 2], waits[kSamples * 99 / 100],
                waits.back());
  }
}

int main(int argc, char **argv) {
  bool linger_only = false;
  bool contention_only = false;
  bool tls_only = false;
  bool tls_bench_only = false;
  bool big_body_only = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--linger-only") linger_only = true;
    if (arg == "--require-tls") g_require_tls = true;
    if (arg == "--tls-only") tls_only = true;
    if (arg == "--tls-bench") tls_bench_only = true;
    if (arg == "--big-body") big_body_only = true;
    if (arg == "--send-contention") contention_only = true;
  }
  if (contention_only) {
    bench_send_contention();
    return g_failures == 0 ? 0 : 1;
  }
  if (big_body_only) {
    test_big_get_frame_wait();
    test_http_big_body_keeps_websocket_live();
    std::printf("rs_ws_test big-body: %d/%d checks passed, %d failed\n", g_checks - g_failures, g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
  }
  if (linger_only) {
    test_linger();
    std::printf("rs_ws_test linger: %d/%d checks passed, %d failed\n", g_checks - g_failures, g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
  }
  if (tls_bench_only) {
    test_wss(true);
    return g_failures == 0 ? 0 : 1;
  }
  if (tls_only) {
    test_wss(false);
    if (g_failures != 0) {
      std::fprintf(stderr, "rs_ws_test: %d of %d checks failed\n", g_failures, g_checks);
      return 1;
    }
    std::printf("rs_ws_test: all %d wss checks passed\n", g_checks);
    return 0;
  }
  test_sha1_vectors();
  test_handshake_accept_key_rfc_vector();
  test_masked_text_roundtrip();
  test_frame_header_length_classes();
  test_ping_pong();
  test_close_handshake();
  test_linger();
  test_fragmentation_rejected();
  test_binary_inbound_rejected();
  test_unmasked_inbound_rejected();
  test_text_too_long();
  test_wrong_path_404();
  test_missing_subprotocol_400();
  test_malformed_request_400();
  test_max_clients_503();
  test_non_loopback_refused();
  test_queued_bytes_safety_net();
  test_direct_send_leaves_no_wake();
  test_direct_send_full_buffer();
  test_direct_send_peer_reset();
  test_direct_send_two_threads();
  test_stats_track_sent_bytes();
  test_large_binary_4mib();
  test_stop_closes_open_connections();
  test_http_get_sizes_byte_exact();
  test_http_404_unknown_hash();
  test_http_400_malformed_hash();
  test_http_405_wrong_method();
  test_http_if_none_match_304();
  test_negotiate_coding();
  test_http_content_coding();
  test_http_gzip_and_off_and_sabotage();
  test_parse_http_codings();
  test_gzip_parallel_roundtrip();
  test_gzip_parallel_production();
  test_http_follow_stream();
  test_texture_at_rest_zstd();
  test_http_dual_coding_sibling();
  test_http_sibling_on_demand();
  test_http_keep_alive_two_requests_one_connection();
  test_http_connection_close_honoured();
  check(grc::live::http_clients_for_viewers(1) == 8 && grc::live::http_clients_for_viewers(2) == 14 &&
            grc::live::http_clients_for_viewers(4) == 26, "HTTP capacity follows viewers");
  test_http_slots(nullptr, [](std::uint16_t port) { return std::make_unique<PlainHttpClient>(port); });
  test_http_coexists_with_websocket();
  test_big_get_frame_wait();
  test_http_big_body_keeps_websocket_live();
  test_constant_time_equals();
  test_ws_auth_missing_token_401();
  test_ws_auth_wrong_token_401();
  test_ws_auth_correct_token_101();
  test_ws_auth_disabled_by_default();
  test_http_get_auth_missing_token_401();
  test_http_get_auth_wrong_token_401();
  test_http_get_auth_correct_token_200();
  test_no_mprotect_imports();
  test_g7n_subprotocol_choice();
  test_g7n_origin_on_upgrade();
  test_g7n_origin_and_cors_on_resources();
  test_g7n_sabotage_switches();
  test_g7n_parse_allowed_origins();
  test_trk1_track_upgrade_off();
  test_trk1_track_upgrade_on();
  test_lan_bind();
  test_malformed_inputs_on_lan_listener();
  test_wss(false);

  if (g_failures != 0) {
    std::fprintf(stderr, "rs_ws_test: %d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("rs_ws_test: all %d checks passed\n", g_checks);
  return 0;
}
