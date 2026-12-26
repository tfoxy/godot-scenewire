/* grc_carrier.h -- grc_carrier_v1, the public C ABI of a render-stream live carrier.
 *
 * A carrier moves the live hub's messages to and
 * from its peers over some transport: the built-in "ws" (WebSocket over TCP, rs_ws), the built-in
 * "wt" (WebTransport, the net module) or a consumer's own. A carrier knows nothing about
 * render-stream records: it carries opaque binary messages out, small text messages in, and
 * answers resource fetches by content hash. The bytes it carries are the wire's
 * (render-stream/13 and earlier), byte for byte; a carrier is not a protocol version (D2).
 *
 * This header is C only (C99), self-contained, and stable: a v1 carrier built against it keeps
 * working against every later capture that speaks v1.
 *
 * Versioning. Every struct starts with `abi_version` and `size`. A reader accepts a struct when
 * `abi_version == GRC_CARRIER_ABI_VERSION` and size covers the mandatory v1 prefix. Optional
 * members may grow at the end without a new version; a writer sets `size = sizeof(struct)`.
 * A reader never reads past the `size` it was given.
 *
 * Strings are UTF-8 `(pointer, length)` pairs, never NUL-terminated unless the field says so. A
 * pointer handed to a callback is valid only for the duration of that call; copy what you keep.
 *
 * Connection ids (D5). A carrier names its connections with `local` ids of its own choosing, in
 * 1..GRC_CARRIER_LOCAL_MAX, unique among its connections that are admitted and not yet closed.
 * The capture namespaces them as `index << 24 | local` (index: 0 "ws", 1 "wt", 2..255 registered
 * carriers). A local id of 0 or above GRC_CARRIER_LOCAL_MAX is a carrier fault
 * (`conn-id-overflow`): the capture refuses its admission, or closes it with 1011.
 *
 * Threading and ownership.
 *  - Hot calls (`send_binary`, `send_text`, `close`, `queued_bytes`, `max_queued_bytes`) come from
 *    the capture's main thread, inside its frame callback. They must return without blocking: no
 *    I/O, and no lock held across I/O.
 *  - `send_*` takes ownership of its grc_buf whether it succeeds or not, and calls the host's
 *    `release(host, owner)` exactly once, from any thread, when the bytes are written or dropped.
 *    The capture passes its own buffer without a copy; a carrier that wants a copy makes it. A
 *    send on a closed or unknown `local` returns 0 (and still releases). A send that would push
 *    the connection's queued bytes past its limit returns 0 and closes the connection 1008.
 *  - `queued_bytes` counts bytes the carrier accepted and has not yet handed to the OS (or its
 *    QUIC stack); `max_queued_bytes` is that count's high-water mark for the connection. Both are
 *    0 for an unknown `local`.
 *  - Lifecycle calls (`start`, `stop`, `destroy`) run on the main thread, at live start and finish.
 *    `stop` may block, bounded (about 2 s), while it closes connections and joins its threads.
 *    After `stop` returns the carrier makes no host callback and holds no host grc_buf; the
 *    capture ignores any callback that still arrives and records a fault.
 *  - Host callbacks are thread-safe, never block, and may be called from any thread, including
 *    from inside a vtable call. Per connection, events are ordered as the callbacks are made.
 *
 * Event rules (per `local`):
 *  - `admit` before `opened`: an upgrade or session is accepted only once `admit` returned 1
 *    (D6: GRC_LIVE_MAX_CONNECTIONS is a total across every carrier). A refused one is answered
 *    as the carrier's transport answers "too many" (WebSocket: 503) and reported with
 *    `rejected(GRC_REJECT_CAPACITY)` or not at all.
 *  - A granted slot returns at `closed`, or at `rejected` when the connection never opened.
 *  - `closed` comes exactly once per `opened`; `text` only between them.
 *  - `rejected` is never followed by `opened` or `closed` for that `local`.
 *  - Resource fetches are not connections: `resource_served` needs no `admit` and any `local`
 *    (it is reported to the hub without its id).
 *
 * Version and subprotocol are the hub's business: the carrier passes the negotiated subprotocol
 * string (`render-stream.13`, ...) through `opened`, and the hub checks the hello's token itself
 * for render-stream/7 and later. A carrier that serves resource fetches checks their bearer token
 * with `token_ok` and their Origin with `origin_ok`.
 */
#ifndef GRC_CARRIER_H
#define GRC_CARRIER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GRC_CARRIER_ABI_VERSION 1u

/* The largest local connection id (2^24 - 1); see "Connection ids" above. */
#define GRC_CARRIER_LOCAL_MAX 0xFFFFFFu

/* An owned message. Whoever receives one calls the host's release(host, owner) exactly once,
 * from any thread, when done with `data`. `owner` is opaque (CAR6: the capture's ledger id, never
 * NULL, not a pointer); a second release, or one of a value never handed out, frees nothing and
 * is counted as the carrier fault `release-unknown`. */
typedef struct grc_buf {
  const uint8_t *data;
  size_t len;
  void *owner;
} grc_buf;

/* HTTP-style content codings of a resource body. */
typedef enum grc_coding {
  GRC_CODING_IDENTITY = 0,
  GRC_CODING_GZIP = 1,
  GRC_CODING_ZSTD = 2
} grc_coding;

/* Why a connection was refused before it opened. */
typedef enum grc_reject {
  GRC_REJECT_AUTH = 1,     /* a missing or wrong bearer token (the hub logs a 401) */
  GRC_REJECT_ORIGIN = 2,   /* an Origin not allowed (403); `detail` is the refused Origin */
  GRC_REJECT_CAPACITY = 3  /* admission refused (503); counted, not forwarded to the hub */
} grc_reject;

/* Log levels for grc_carrier_host_v1.log. */
#define GRC_LOG_ERROR 0
#define GRC_LOG_WARN 1
#define GRC_LOG_INFO 2

/* The capture's side, handed to start(). Valid, with every function pointer non-NULL, until
 * stop() returns. */
typedef struct grc_carrier_host_v1 {
  uint32_t abi_version; /* GRC_CARRIER_ABI_VERSION */
  uint32_t size;        /* sizeof(grc_carrier_host_v1) as the capture built it */
  void *host;           /* opaque; the first argument of every callback below */

  /* Resolved configuration, NUL-terminated, or NULL when unset. Keys: "listen", "expose",
   * "path", "subprotocols" and "hello_token_subprotocols" (comma lists, most preferred first),
   * "max_inbound_text", "max_queued_bytes" (decimal), "tls_cert", "tls_key", "wt_listen",
   * "wt_cert", "wt_congestion" (GRC_LIVE_WT_CONGESTION: cubic | bbr, unset is cubic),
   * "evidence_dir"; TRK1: "track_subprotocols" (a comma list, render-stream-track.1,
   * NULL unless GRC_LIVE_TRACKS grants a kind; never listed in "subprotocols"); "tls_cert_pem",
   * "tls_key_pem" (the consumer's pair as PEM text, only with "wt_cert" tls): start-only, read
   * them inside start(); once every carrier has started they read as "". The pointer stays
   * valid until stop() returns. */
  const char *(*config)(void *host, const char *key);

  /* Admission (D6): 1 = a slot is granted to `local`, 0 = refused (capacity, or a bad `local`).
   * Call it once per connection, before opened(). The slot returns at closed(), or at
   * rejected() for a connection that never opened. */
  int (*admit)(void *host, uint32_t local);

  /* Events. */
  void (*opened)(void *host, uint32_t local, const char *subprotocol, size_t subprotocol_len,
                 const char *origin, size_t origin_len); /* origin_len 0: no Origin */
  void (*text)(void *host, uint32_t local, const char *data, size_t len);
  void (*closed)(void *host, uint32_t local, uint16_t code, const char *reason, size_t len);
  void (*rejected)(void *host, uint32_t local, grc_reject why, const char *detail, size_t len);
  /* One resource fetch answered: `hash` is the 64 lowercase hex characters as requested (not
   * NUL-terminated); `status` an HTTP status (200, 304, 400, 401, 404, ...); `identity_bytes`
   * the identity body size and `wire_bytes` what was sent (both 0 unless 200). */
  void (*resource_served)(void *host, uint32_t local, const char hash[64], uint16_t status,
                          grc_coding coding, uint64_t identity_bytes, uint64_t wire_bytes);

  /* Services: thread-safe, memory-speed (they never wait on anything slower than memory). */
  /* 1 when `token` is the session's bearer token (constant time), or when auth is off. */
  int (*token_ok)(void *host, const char *token, size_t len);
  /* 1 when `origin` is empty or allowed. */
  int (*origin_ok)(void *host, const char *origin, size_t len);
  /* The body of `hash` (64 lowercase hex, not NUL-terminated) in `coding`. 1 = found and *out
   * set (release it with release(host, out->owner)); 0 = not servable in that coding (for a
   * non-identity coding: serve identity instead). The first coded lookup of a hash may compress
   * on the calling thread, and an identity lookup of a body the capture holds coded inflates it
   * there: a carrier calls lookup(IDENTITY) off any thread that serves other peers. A carrier that
   * may serve a coded body asks lookup_coded() first (below). */
  int (*lookup)(void *host, const char hash[64], grc_coding coding, grc_buf *out);
  /* Releases any grc_buf the host handed out: lookup()'s, and every send_*()'s message. */
  void (*release)(void *host, void *owner);
  /* One log line (no trailing newline needed); `level` is a GRC_LOG_* value. */
  void (*log)(void *host, int level, const char *msg, size_t len);

  /* Admission by subprotocol. 1 = a slot from the pool that
     `subprotocol` belongs to (a view subprotocol: the view pool, exactly admit(); one of
     config("track_subprotocols"): the track pool); 0 = that pool is full or the subprotocol is
     unknown. The slot returns at closed(), or at rejected() for a connection that never opened.
     Read it only when `size >= offsetof(grc_carrier_host_v1, admit_subprotocol) +
     sizeof(void *)`. opened() with a subprotocol of the other pool than the one that admitted
     `local` is closed 1011 (fault `admit-pool-mismatch`). */
  int (*admit_subprotocol)(void *host, uint32_t local, const char *subprotocol, size_t sp_len);

  /* `hash`'s body as the capture holds it in `coding`, and its identity size, without building
     the identity body (memory-speed, like lookup()'s coded form). 1 = held in `coding`: *out set
     (release it as lookup()'s) and *identity_bytes set; 2 = servable, but not in `coding`:
     *identity_bytes set, *out untouched, and the body is lookup(IDENTITY)'s; 0 = not servable
     (404). GRC_CODING_IDENTITY asks for the size alone (2 or 0). Read it only when
     `size >= offsetof(grc_carrier_host_v1, lookup_coded) + sizeof(void *)`; an older host
     answers a coded fetch with lookup() alone. */
  int (*lookup_coded)(void *host, const char hash[64], grc_coding coding, grc_buf *out,
                      uint64_t *identity_bytes);
  /* Optional capture steady-clock time in microseconds, in send_media deadline_us's epoch.
     Read only when size covers this field. Without it a carrier must not expire lane streams. */
  uint64_t (*now_us)(void *host);
} grc_carrier_host_v1;

/* The carrier's side. */
typedef struct grc_carrier_v1 {
  uint32_t abi_version; /* GRC_CARRIER_ABI_VERSION */
  uint32_t size;        /* sizeof(grc_carrier_v1) as the carrier built it */
  /* NUL-terminated, [a-z0-9-]{1,16}. "ws" and "wt" are reserved for the built-in carriers. */
  const char *name;
  void *self; /* opaque; the first argument of every call below */

  /* Binds and starts; returns 1, or 0 with a NUL-terminated reason in error[0..error_cap). The
   * host struct and its pointers stay valid until stop() returns. */
  int (*start)(void *self, const grc_carrier_host_v1 *host, char *error, size_t error_cap);
  /* Closes every connection, joins the carrier's threads, releases every host grc_buf. */
  void (*stop)(void *self);
  /* Hot calls; see "Threading and ownership". send_* return 1 when queued. */
  int (*send_binary)(void *self, uint32_t local, grc_buf message);
  int (*send_text)(void *self, uint32_t local, grc_buf message);
  /* Starts a graceful close; closed() follows once it completes. A no-op on an unknown local. */
  void (*close)(void *self, uint32_t local, uint16_t code, const char *reason, size_t len);
  uint64_t (*queued_bytes)(void *self, uint32_t local);
  uint64_t (*max_queued_bytes)(void *self, uint32_t local);
  /* Frees `self`; called once, after stop() (or instead of start() when live never started). */
  void (*destroy)(void *self);
  /* Optional tail: read only when size covers this member. Any thread, never blocks.
   * cls: 0 control (flags bit 0 TEXT), 2 take (group = stream), 3 lane (group = lane).
   * flags bit 1 END_GROUP; deadline_us: 0 or capture-clock lane expiry. Same ownership
   * as send_*. Offering this also makes queued_bytes thread-safe, and requires local ids
   * never to be reused within start()..stop(). Older carriers use the frame callback. */
  int (*send_media)(void *self, uint32_t local, uint8_t cls, uint32_t group, uint32_t flags,
                    uint64_t deadline_us, grc_buf message);
} grc_carrier_v1;

/* Original v1 prefix; optional tails must not raise the registration minimum. */
#define GRC_CARRIER_V1_MIN_SIZE offsetof(grc_carrier_v1, send_media)

/* The capture's exported registration entry point.
 * Registers a consumer carrier before live starts. The capture copies *carrier (its
 * v1 fields) and returns its index (2..255, in registration order), or -1 -- the carrier then
 * stays its caller's, untouched -- when the struct's abi_version is not GRC_CARRIER_ABI_VERSION
 * or its size is below GRC_CARRIER_V1_MIN_SIZE (`carrier-abi`), an entry point is NULL
 * (`carrier-abi`), the name is malformed (`carrier-name`), "ws" or "wt" (`carrier-reserved`) or
 * registered already (`carrier-taken`), every index is used (`carrier-full`), or live has
 * already started (`carrier-late`). The capture logs the reason. Any thread.
 *
 * An accepted carrier starts at live start only when GRC_LIVE_CARRIERS lists its name; the capture
 * calls destroy() exactly once, after stop(), or at live start for a carrier it does not start.
 *
 * Live starts when the capture arms: at its startup callback for a capture loaded at engine
 * startup (after every autoload's _init), inside GDExtensionManager.load_extension for one loaded
 * at run time, unless GRC_ARM_DEFER_FRAMES defers the arm to a later frame.
 *
 * Lookup: Godot opens an extension library without RTLD_GLOBAL, so dlsym(RTLD_DEFAULT, ...) does
 * not see it. Open the already loaded capture by its path with dlopen(path, RTLD_NOW | RTLD_NOLOAD)
 * (C#: NativeLibrary.Load(path) or TryLoad) and dlsym that handle; the path is the .gdextension's
 * library entry (GDScript and C#: RenderStreamCarrier.library_path()). On Windows use
 * GetModuleHandleW(L"render_stream_capture.dll") and GetProcAddress(handle, "grc_carrier_register")
 * to look up the entry point in the already loaded DLL.
 * In the editor, Godot loads a hidden ~render_stream_capture.dll copy, so that GetModuleHandleW
 * lookup finds nothing and loading the original path maps a second, unarmed copy; the template
 * and game executable make no copy. */
typedef int (*grc_carrier_register_fn)(const grc_carrier_v1 *carrier);

#if defined(_WIN32)
#if defined(GRC_CARRIER_BUILD)
#define GRC_CARRIER_API __declspec(dllexport)
#else
#define GRC_CARRIER_API __declspec(dllimport)
#endif
#else
#define GRC_CARRIER_API __attribute__((visibility("default")))
#endif
GRC_CARRIER_API int grc_carrier_register(const grc_carrier_v1 *carrier);

#ifdef __cplusplus
}
#endif

#endif /* GRC_CARRIER_H */
