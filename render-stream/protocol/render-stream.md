# render-stream/24

Render-stream carries a captured Godot 2D canvas as a sequence of transactions and
content-addressed resources. Recordings use the suffix `.rs24`. The hello and session protocol
is `render-stream/24`, and the transport subprotocol is `render-stream.24`. For host setup see
[Streaming host](streaming-host.md). Input and audio have their own contracts in
[Input](../../docs/input.md) and [Audio](render-stream-audio-1.md).

## Transport

### WebSocket

Open `/render-stream` with the subprotocol `render-stream.24`. The upgrade response must select
that subprotocol. Authentication for the stream is in the hello. The host sends the magic and
session together as its first binary message, then one complete record per binary message,
including each record's length prefix. With live coding, each message is wrapped as described
[below](#live-coding). A recording or live tap contains the unwrapped bytes.

The receiver sends each control message in one masked, unfragmented text frame of at most
4096 payload bytes. The host negotiates no extensions, so all RSV bits must be zero. An unmasked
frame, a frame with any RSV bit set or a fragmented text message closes the connection with 1002.
The host refuses binary uplink with 1003 and oversized text with 1009. Send one hello first.
The host waits for an accepted hello before sending any binary data. It may send a
single text error before closing. On an ordinary stream end the host sends the end record and
the receiver closes with code 1000. A stopping host waits up to 1.5 seconds for the receiver's
close.

### WebTransport

Open an HTTP/3 extended CONNECT to `/render-stream?protocol=render-stream.24`. If the
client offers `WT-Available-Protocols`, it must include `"render-stream.24"` and the
host selects it with `WT-Protocol: "render-stream.24"`. The host checks origin, path,
subprotocol and admission in that order. A disallowed origin returns 403, a wrong path
404, a missing or unacceptable subprotocol 400 and a host unable to admit the
session 503.

The client opens a bidirectional stream with a leading type byte `0x00`.
Both directions then frame
each message as `u8 kind, u32le length, bytes[length]`, with kind 0 for binary and 1 for UTF-8
text. The receiver sends its hello here. A second live stream closes the session with 1008.
Binary uplink messages are refused with 1003, unknown message kinds with 1002, invalid UTF-8
with 1007 and oversized text with 1009. Each uplink text message has a 4096-byte payload limit
on the live stream and inside batches, separate from the 64 KiB batch limit.

After hello, the client may send ordered batches of control messages on unidirectional streams.
A batch is `0x10, u32le batch, framed text messages, FIN`. Batch numbers start at 0. The host
delivers whole batches in increasing order, ignores duplicates and waits for the hello before
delivering any batch. A stream reset or a read timeout discards the partial batch. The
receiver can retry either interruption with the original batch number while the session
remains open. The carrier allows 64 concurrent client unidirectional streams and has a
30-second batch read timeout. An empty stream or an unknown stream type is refused with
application error 1. A stream with just the five-byte batch header is a batch with zero
messages. FIN inside a nonempty header or a framed message closes the session with 1002.
Exceeding 64 KiB of framed messages per batch closes it with 1009. Exceeding the 256
pending batches closes it with 1008 (`uplink-reorder-overflow`). A resource request uses its
own bidirectional stream.
On host close, the carrier finishes the live stream and waits up to one second for its data
to be acknowledged before closing the session.

### Hello

All the following keys are required. Except for the positions specified below, top-level
control keys may appear in any order. Duplicate, missing and unknown keys are errors.
Control integers are nonnegative decimal JSON integers in 0–2⁵³ − 1.
Write them without leading zeros, fractions or exponents. The hello accepts space, tab,
line feed and carriage return before and after the object and between JSON tokens, except
inside the canonical `loading_previews` object.

| Key | Value |
| --- | --- |
| `type` | `"hello"` |
| `protocol` | `"render-stream/24"` |
| `receiver` | Receiver name string, up to 64 bytes |
| `receiver_kind` | `"native"`, `"web-export"` or `"gsw-canvas"` |
| `credit_stage` | `"applied"` or `"submitted"` |
| `credit_window` | Requested transaction slots, 1 through 8 |
| `inbound_buffer_bytes` | Receiver limit on the uncompressed message size |
| `token` | 64 lowercase hex characters or `null` |
| `manifest_sha256` | 64 lowercase hex characters or `null` |
| `presentation_backing_w`, `presentation_backing_h` | Presentation width and height in backing pixels |
| `presentation_css_w`, `presentation_css_h` | Presentation width and height in CSS pixels |
| `dpr_milli` | Device pixel ratio multiplied by 1000 |
| `texture_encodings` | Receiver's preferred encodings in order, using `block`, `uastc`, `etc1s`, `astc` and `decoded`. `astcmax<N>` follows `astc` and states a size limit |
| `gpu_formats` | GPU upload features such as `s3tc`, `bptc`, `rgtc`, `etc2` and `astc`. Send `none` if none apply. |

Both capability lists are nonempty, comma-separated lowercase alphanumeric
tokens, with at most 96 characters per list. They describe receiver capabilities.
The host declares the available variants in the stream and the receiver chooses
which representation to use. Offer `astc` only if `gpu_formats` includes
`astc` after any capability masks. The host grants this feature only when
both lists include `astc`. The grant is session texture delivery mode `astc`.
An ASTC host uses mode `passthrough` for other live connections and omits
all generated ASTC variants, their opacity references and pending keys.

A receiver that offers `astc` adds the token `astcmax<N>` right after it,
such as `block,astc,astcmax4096,decoded`. `N` is the largest texture side
the receiver can upload, in 1 to 9 decimal digits without a leading zero.
The token is a limit and has no place in the preference order. Without it
the receiver states no limit. List it at most once. A receiver refuses its
own malformed or misplaced token before sending the hello. A host ignores
malformed tokens and uses the first well-formed one.

A headless receiver reports its logical size and a `dpr_milli` of 1000. A host requiring a
token compares it with its configured token and rejects a missing or incorrect value with
`unauthorized` and close code 1008. The host grants the minimum of the requested window
and its configured maximum, and declares the grant in `publication.credit_window`.
The uncompressed message cap is the minimum of `inbound_buffer_bytes` and the
host's `GRC_LIVE_MAX_MESSAGE_BYTES` setting, which defaults to 16 MiB.

| Optional key | Request and host grant |
| --- | --- |
| `live_coding` | A nonempty comma-separated offer whose tokens use `[a-z0-9-]`, at most 96 characters total. The first binary message distinguishes identity from zstd. The transaction envelope's `base_seq` signals prefix use. |
| `item_meta` | An object with exactly `fields`, `groups` and `meta_keys`, each an array of strings. Host policy `GRC_ITEM_META` grants individual field names and the whole requested `groups` or `meta_keys` list when its `groups` or `meta` permission is enabled. An empty grant suppresses metadata records. |
| `client_tweens` | `true`. The host grants it by echoing `true` in the session. |
| `input_echo` | `true`. The host grants it by echoing `true` in the session. Place it before any preview or flip-book request. |
| `canvas2d` | The integer `1`, `2` or `3`. It goes where `input_echo` may go, before a `rigid3d`, preview or flip-book request. The host grants it by the session key `canvas2d`. |
| `rigid3d` | Experimental offer. The value is the integer `1`, `3` or `4`, a [Rigid3D world](#rigid3d-world) version. Version 1 is native-only. Place it immediately before the preview and flip-book suffix, or last when that suffix is absent. The host echoes the same value in the session. |
| `loading_previews` | Use the exact spelling `{"page":<n>,"region":<n>}` with no whitespace or leading zeros. Page is 16, 32 or 64. Region is 0, 16 or 32, with 0 disabling region previews. The host echoes the object bytes verbatim as the session grant. Place this last, or immediately before `client_flipbooks`. |
| `client_flipbooks` | `true`. The host grants it by echoing `true` in the session. This key must be last. |

Omit an optional key to leave its feature unrequested. A receiver requesting previews or
flip-books requires its grant to match the request before accepting transactions. In
`item_meta.fields`, list any subset of `class`, `script`, `scene`, `path`, `instance_id`,
`mouse_filter` in that order without duplicates. `groups` allows up to 31 distinct names
and `meta_keys` up to eight. Each name is 1–64 printable ASCII bytes. The request's
object keys may appear in any order. At least one list must be nonempty. The
grant preserves the order of the permitted entries in each request list.

A host whose capture has `canvas2d` switched on refuses a viewer that does not
offer the exact version in its descriptor. The session grants that same
version. On a missing or different offer the host sends the error reason `canvas2d-required` and closes with code
1008, before any session or resource. An offer without a grant is not an error,
and a host with the feature off accepts any offer and grants none. An offer of both `canvas2d` and
`rigid3d` is an incompatible offer.

All rigid3d versions require `credit_stage:"submitted"`, `credit_window:1`,
`texture_encodings:"decoded"` and `gpu_formats:"none"`. `receiver_kind` is `"native"`,
or with versions 3 and 4 `"gsw-canvas"` or `"native"`. Versions 1 and 3 also require
backing and CSS sizes of 640 × 360 and `dpr_milli:1000`. Version 4 takes the sizes and
pixel ratio that an ordinary hello may have. Version 4 may be offered with `live_coding`,
in its ordinary place. Omit every other optional offer, including `item_meta`, and with
versions 1 and 3 also `live_coding`. Use the normal connection credentials. Each endpoint must
explicitly enable rigid3d with one version and accepts only that value, with no
downgrade to another. A duplicate field, wrong type or version, incompatible
offer, missing echo, echo of another version or unsolicited grant is a
terminal negotiation error. The host capture runs versions 1, 3 and 4 on Godot 4.5.1
and on the supported official 4.1.1 build. With another version or
engine it refuses to arm, because rigid3d was not tested there. Mono and custom builds of 4.5.1 count as 4.5.1 and were not tested with rigid3d.
Receivers run it on the built-in WebSocket carrier alone, and refuse a
WebTransport setting with it.

### Control and credit

```text
{"type":"ack","stream_id":<32 lowercase hex>,"seq":<int>,"stage":"received"|"applied"|"submitted","t_us":<int>}
{"type":"resync","stream_id":<32 lowercase hex>,"seq":<int>,"reason":<string>}
{"type":"error","reason":<string>,"detail":<string>}
```

An acknowledgement identifies one transaction, with `seq` at least 1. `received` means
the message arrived, `applied` means its state and required verified resources are ready,
and `submitted` means its drawing work was submitted. `t_us` is in receiver monotonic
microseconds. A transaction consumes one slot until it is acknowledged at the granted
credit stage. The hello supplies initial credit. A resync returns the slot for its sequence
and any later outstanding slots, and forces a full transaction. After a transport skip,
the next decoded transaction must be full and may have any sequence higher than the
last accepted one. For each skipped transaction, discard pending item metadata, tween
and flip-book state. While recovering, allow resource hashes already in the carried
set and suspend the `resource-unnamed` check. After accepting the full transaction, prune
the carried resource set to the hashes named by its complete resolved state. The
receiver's locally folded sequences still get their own acknowledgements in order.
The host pins resources for every in-flight transaction.

The host's effective window adapts between its floor and the grant based on patch round trips
above the lowest measured one. Publication pacing limits sends without catch-up bursts.
Oversized messages cause `message-too-large` and close 1009. Protocol errors and hello
timeouts use `protocol` or `hello-timeout` and close 1002. The host's hello
timeout defaults to 5000 ms. Queue safety limits use 1008.
A refused HTTP handshake returns an HTTP status. A carrier close can carry the error
reason even if the text error was lost.

### Live coding

With `GRC_LIVE_CODING=zstd-base` (the default), the host prefers an offered
`zstd-base` over an offered `zstd`, regardless of offer order. With the
`zstd` setting it selects `zstd` only if offered. The `off` setting, an
omitted offer and an offer with no usable token all select identity.
The first binary message distinguishes coded from
uncoded data by the zstd magic `28 B5 2F FD` or the stream magic below. The first
zstd frame has no prefix, and the first transaction with a nonzero envelope base
reveals use of a prefix. Every binary message on a coded connection is coded.

A coded message contains one zstd frame with a declared uncompressed size and the
standard 4-byte zstd content checksum. It is the low 32 bits of XXH64 with seed 0,
stored little-endian. Each transaction frame is preceded by a zstd skippable frame with
magic `0x184D2A5B`, a `u32le` size of 16, then `u64le seq` and `u64le base_seq`,
with zero denoting no prefix. With `zstd-base`, a patch uses the entire uncoded
transaction message of its base as a raw prefix. A full transaction and every
transaction under `zstd` use no prefix. The envelope lets the receiver select the
prefix before decoding. A decoder must check the declared size against its inbound
cap before allocating.

On a missing base, invalid frame or checksum failure for a transaction, send
`resync` for the envelope's sequence with reason `coding` and skip based
transactions until a full one. Apply the transport skip rules in
[Control and credit](#control-and-credit). A coding error on another record ends the stream.
The receiver can drop prefixes older than the base used for its last decoded patch.

### Out-of-band resources

Resource addresses are the lowercase SHA-256 of the complete identity payload. Verify
the identity length and hash after undoing any HTTP or carrier content coding.

The native receiver runs up to four resource GETs concurrently, each on its own HTTP
connection or WebTransport resource stream. A retryable 429 or 503 response backs off
the whole fetch queue and reduces it to one concurrent request until the next queue
starts. The receiver uses a single slot when fetch delays are injected.
Under rigid3d versions 3 and 4 a 429 or 503 only holds new requests for 250 ms.

- File stores are supplied separately. Paths are `sha256/<hash>` plus the suffix
  `.grt` for decoded and block textures, `.grm` for mesh surfaces, `.grp` for shader
  code, `.ktx2` for Basis variants and `.gom1` for opacity maps.
- HTTP clients send `GET <http_path><hash>` and include `Authorization: Bearer <token>`
  if `resources.auth` is `"bearer"`. A 200 returns `application/octet-stream`
  (`image/ktx2` for Basis variants) and `Cache-Control: private, max-age=31536000, immutable`. Strong ETags are
  `"<hash>"`, `"<hash>-zstd"` or `"<hash>-gzip"` according to coding.
  `If-None-Match` can match any of these for the hash, yielding 304.
  Errors have empty bodies. Malformed requests use 400, wrong credentials 401,
  unavailable hashes 404, other methods 405, and listener saturation 503.
  HTTP/1.1 permits keep-alive and honors `Connection: close`. Send the next request
  on that connection after reading the preceding response.
- An `Origin` outside the configured allowlist gets 403 on upgrade, GET and
  OPTIONS. An allowed origin receives `Access-Control-Allow-Origin` and
  `Vary: Origin`. An allowed resource preflight returns 204 with methods `GET`,
  headers `authorization` and max age 7200, regardless of hash availability.
- HTTP content coding uses the host's preference among `zstd` and `gzip` and the
  receiver's `Accept-Encoding` with nonzero quality. It applies to sufficiently
  large texture payloads when their coded form is smaller. The host may use
  chunked transfer for gzip while encoding. Otherwise `Content-Length` counts
  the transmitted bytes. A host offering coding includes `Vary: Accept-Encoding`
  on 200 and 304. The resource address remains the identity hash.
- A WebTransport resource stream starts with `0x01`, then `u8 accept,
  u16le path_len, path[path_len], u8 token_len, token[token_len]` followed by FIN.
  Set bit 0 of `accept` for gzip and bit 1 for zstd. Zero requests identity.
  The host prefers an available zstd body, then gzip, among accepted codings
  and otherwise returns identity. The path is `/resources/sha256/<hash>`.
  The token length is 0 or 64, with a token encoded as lowercase hex.
  The reply is `u16le status, u8 coding, u32le length, body[length]` and FIN.
  Coding is 0 for identity, 1 for gzip and 2 for zstd. Statuses 200, 400, 401,
  404 and 503 have the corresponding HTTP meanings. Errors use coding 0 and
  length 0. The carrier allows 16 concurrent resource streams alongside the
  CONNECT and live streams.

## Magic and framing

A recording or decoded live stream starts with the eight bytes
`47 52 53 4F 0D 0A 1A 0A` (`GRSO\r\n\x1a\n`). Any other magic, including
earlier recordings, is rejected as `bad-magic`. Exactly one session follows
the magic. Then come transactions and their auxiliary records. A completed
recording ends with one end record. No records may follow it.

```text
u32le  record_len      bytes following this field in the record
u32le  meta_len
bytes  meta[meta_len]  canonical JSON
u32le  block_count     equals the number of descriptors in meta.blocks
repeat block_count times:
  u32le  block_len
  bytes  block[block_len]
```

`record_len = 8 + meta_len + Σ(4 + block_len)`. A record occupies
`4 + record_len` bytes without padding. Its record hash is SHA-256 over
those bytes beginning with `record_len`. Use unaligned little-endian reads.
An inconsistent record length is `record-length`. An incomplete record is
`truncated`.

Every metadata object has its keys in the order specified for its schema.
All keys are required unless marked optional. Metadata uses printable ASCII
and no whitespace outside strings. String values escape only quotation
marks and backslashes. The producer substitutes `?` for each byte outside
printable ASCII. Integer fields use decimal JSON integers with absolute value
at most 2⁵³ − 1 and no leading zeros, fraction or exponent. Counter totals
saturate at that bound. JSON float fields use the ECMAScript number spelling
of their value (`Number.prototype.toString`), including exponent notation
where JavaScript uses it. The JSON float fields are `font_oversampling`,
`mipmap_bias`, flip-book `fps` and the flip-book rectangle components.
Booleans use JSON literals. Nullability and omissions are defined per schema.
Numeric stream object IDs are local to their tables. An engine instance ID,
when expressly carried, is a decimal string.

The final key of every record is `blocks`. It lists ordered descriptors
`{"name":<string>,"type":<string>,"count":<integer>}`. An empty array declares
zero blocks. An `f32` block carries `4 * count` bytes of little-endian
IEEE-754 binary32 values. An `i32` block carries `4 * count` bytes of little-endian
two’s-complement integers. An `f64` block carries `8 * count` bytes of little-endian
IEEE-754 binary64 values. A `u8` block carries `count` raw bytes.
The record schemas below determine which blocks are legal.

## Session record

The ordered keys are:

```text
type, protocol, session_id, stream, engine, capture, viewport, resources,
materials, features, publication, sabotage, [unknown_item_policy], adoption,
viewports, [client_tweens], [input_echo], [canvas2d], [rigid3d], [missing_resources],
[loading_previews], [client_flipbooks], blocks
```

Square brackets around a key denote an omission permitted by its rule. `type` is
`"session"`. `protocol` is `"render-stream/24"`. Both `session_id` and
`stream.stream_id` are 32 lowercase hex characters. A session identifies one arm of
capture and establishes the object ID namespace. A stream gets a new ID for each sink
or live connection.

| Key | Ordered object or value |
| --- | --- |
| `stream` | `stream_id, connection, transport, encoding`. Connection is a positive integer for live and null for a file. Transport is `file` or `websocket`, with the latter used for the live record stream across carriers. Encoding is `full` or `patch`. |
| `engine` | `version_string, sha256, display_server, rendering_driver, rendering_method`. Strings identify the engine build and its rendering setup. |
| `capture` | `calibrator_version, hooks_planned, hooks_omitted`. An integer followed by sorted arrays of method names. |
| `materials` | `{"shader_policy":"source"|"params"|"exclude"}`. Source sends shader code, params withholds it, and exclude marks shaders unsupported. |
| `features` | `ops, item_state, canvas_state, resources, unsupported_resources, observed_unsupported_ops, unobserved, publication`. Capability lists are sorted strings except `unsupported_resources`, a list of `{resource, reason}` sorted by resource. Publication is `"snapshot-or-patch"`. |
| `publication` | `mode, target_fps, credit_window`. Mode `every-frame` requires null FPS. Mode `rate` requires integer FPS in 1–240. Files use `every-frame` and a window of 1. |
| `sabotage` | Null in normal streams, or `{kind, frame, op}` identifying an injected diagnostic fault. Frame is positive and op is a method name for `omit-op`, otherwise null. See diagnostic kinds below. |
| `unknown_item_policy` | When present, `"skip"`, with the transaction counters described below. |
| `adoption` | Null or `{"mode":"arm","frame":<positive integer>}`. An adopted object was already present when capture attached. |
| `viewports` | `"on"`, `"off"` or `"unavailable"`. Only `on` permits non-root viewport state and its texture kinds. |
| `client_tweens`, `input_echo`, `loading_previews`, `client_flipbooks` | Optional live grants as defined in [Hello](#hello). An ordinary file sink omits them. A live tap preserves them. |
| `canvas2d` | The grant of [Canvas 2D](#canvas-2d), with the ordered keys `version, mipmap_blend, anisotropy, mipmap_bias`. It is legal on a live connection and in an ordinary file sink: a recording has no hello, so its session record states what the stream holds. With `rigid3d` it is refused as `rigid3d-grant`. |
| `rigid3d` | Exact integer echo of the offer. Requires a live session with `publication.credit_window:1`. Versions 1 and 3 also require a plain 640 × 360 window: `viewport.logical_size`, `viewport.presentation_size` and `viewport.host_window_size` are `[640,360]`, `viewport.stretch.mode` is `"disabled"` (any aspect and scale mode), `content_scale_factor` is 1, `host_visible_rect` is `[0,0,640,360]`, and `root_canvas_xform` and `host_final_xform` are identity. With these versions the host does not grant any other window, and a receiver refuses it with `rigid3d-grant`. Version 4 takes any window, stretch and canvas transform that an ordinary session may have. Omit the other optional grants. Versions `3` and `4` also require HTTP resources with `inline_max_bytes` 0, bearer `auth` and their own [`resources.payloads`](#session-record) list. |
| `missing_resources` | `"omit"` or `"solid"`, the host's choice of what a receiver shows while a resource is missing. See [Named resources](#named-resources). Required with `rigid3d` 3 and 4, directly after it, and refused otherwise. |

Diagnostic kinds are `freeze-frame`, `omit-update`, `perturb-transform`,
`omit-op`, `patch-drop-item`, `drop-message`, `ignore-credit`, `stale-coalesce`,
`stale-texture`, `wrong-hash`, `spurious-texture-update`, `drop-resource`,
`unpin`, `perturb-glyph`, `perturb-vertex`, `perturb-shader`, `retain-superseded`,
`adopt-skip-state`, `adopt-no-redraw`, `adopt-skip-layers`, `perturb-decode`,
`size-before-adopt`, `adopt-raw-shader-code`, `adopt-skip-params`, `cv-churn`,
`stale-dynamic`, `keep-carried`, `perturb-instance`, `stale-buffer`, `perturb-seed`,
`drop-restart`, `freeze-drop-events` and `freeze-send-positions`.

The ordered `viewport` keys are:

```text
canvas_cull_mask, root_canvas, logical_size, stretch, stretch_applied_by,
root_size_policy, presentation_size, host_size_status, host_window_size,
font_oversampling, snap_2d
```

The mask is a u32 and the root canvas is 1. Sizes are integer width-height pairs.
The ordered `stretch` keys are `mode` (`disabled`, `canvas_items`, `viewport`),
`aspect` (`ignore`, `keep`, `keep_width`, `keep_height`, `expand`) and
`scale_mode` (`fractional`, `integer`). `stretch_applied_by` is `"receiver"`.
`root_size_policy` is `observe`, `enforce-min-size` or `presentation`.
Presentation size equals logical size unless the policy is `presentation` and
stretch is enabled. `host_size_status` is `degenerate-visible` when the measured
visible size differs from the expected stretched visible size, `degenerate-window`
when only the window size differs from the presentation size, and `match`
otherwise. `font_oversampling` is a positive binary32 value widened to binary64
and written using the ECMAScript number spelling defined in the metadata rules.
`snap_2d` has boolean keys `transforms`, `vertices` in that order.

`resources` has these ordered keys:

```text
hash, payloads, delivery, inline_max_bytes, max_payload_bytes, permitted_formats,
fetch, http_path, auth, decode, texture_delivery, mesh_dynamic
```

- `hash` is `"sha256"`. `payloads` is
  `["render-stream-mesh/1","render-stream-shader/1","render-stream-texture/1"]`.
  A session that grants rigid3d version 3 lists exactly
  `["render-stream-mesh/1","render-stream-mesh3d/1","render-stream-shader/1","render-stream-texture/1"]`,
  and one that grants version 4 has `render-stream-mesh3d/2` in the same place.
  A decoder refuses these grants with any other list.
- `delivery` is `out-of-band` when `inline_max_bytes` is zero, `inline`
  when it reaches `max_payload_bytes`, otherwise `mixed`. The inline
  threshold is inclusive. `max_payload_bytes` is positive.
- `permitted_formats` is a sorted list of allowed texture formats. `fetch`
  is `directory` for a file store, `http` for live out-of-band fetches,
  or `none` for inline delivery. `http_path` is `"/resources/sha256/"`
  for `http`, null otherwise. `auth` is `none` or `bearer`.
- `decode` is `off` or `engine`. Engine decoding can produce a decoded
  texture whose `source_format` names its original compressed format.
- `texture_delivery` has `mode, encoder`. Mode `rgba` offers only the
  decoded body, `passthrough` also offers `block`, `basis-uastc` also offers
  `block` and `uastc`, and `basis-etc1s` also offers `etc1s`.
  Mode `astc` offers `block`, `astc` and `astc4096`, with encoder `astcenc-5.3.0`.
  The encoder is a lowercase identifier prefix, or null. An ASTC file
  sink declares mode `astc`. Readers that do not recognize the mode
  reject the session.
- `mesh_dynamic` has `mode, frames, max_bytes`. Mode is `auto`, `off`
  or `all`. `frames` is an integer in 1–60. `max_bytes` is a nonnegative
  integer. At zero, no mesh qualifies for dynamic delivery.

The session has five `f32` blocks in order:

| Block | Count | Contents |
| --- | --- | --- |
| `clear_color` | 4 | RGBA |
| `root_canvas_xform` | 6 | Root canvas transform |
| `host_visible_rect` | 4 | Root visible rectangle after the sizing policy |
| `host_final_xform` | 6 | Host final transform, including stretch and global canvas transform |
| `content_scale_factor` | 1 | Root window content scale factor |

The `canvas2d` object states how the host's renderer samples canvas textures
whose filter uses mipmaps. `version` is 1, 2 or 3. `mipmap_blend` is `nearest` or
`linear`, the blend between levels. `anisotropy` is 1, 2, 4, 8 or 16, the limit
used by the `_anisotropic` filters. `mipmap_bias` is the level bias, a finite
binary32 value in the ECMAScript number spelling. The session's `viewport`
values and `clear_color` are the values at the start of the stream.

With a grant of rigid3d version 1 or 3, `clear_color` must be opaque black with RGBA values
`[0, 0, 0, 1]`.

2D transforms use six floats in order `x.x, x.y, y.x, y.y,
origin.x, origin.y`. Rectangles are `x, y, width, height`, and colors are RGBA.

## Transaction record

The ordered keys are:

```text
type, seq, frame, [t_us], encoding, base_seq, status, failures, unsupported,
[unknown_items], default_texture_filter, default_texture_repeat,
removed_canvases, removed_items, removed_textures, removed_meshes,
removed_shaders, removed_materials, canvases, items, textures, meshes,
shaders, materials, [multimeshes], [removed_multimeshes], [particles],
[removed_particles], [particle_emits], [globals], [removed_globals],
[root_view], [skeletons], [removed_skeletons], [lights], [removed_lights], [shader_time], [removed_viewports], [viewports], predict_check,
blocks
```

- `type` is `"transaction"`. `seq` starts at 1 and increases by one, except during
  transport recovery. Once the receiver skips a transaction after a resync, the
  next decoded transaction must be full and may have any sequence higher than
  the last accepted one. Discard pending item metadata, tween and flip-book
  state for each skip. While recovering, allow resource hashes already in the
  carried set and suspend the `resource-unnamed` check. On acceptance of the full
  transaction, prune that set to the hashes named by its complete resolved state.
  `frame` is the host frame callback number and strictly increases, with gaps allowed.
  `t_us` is present exactly when tweens or flip-books are granted. It is the
  nondecreasing monotonic capture timestamp of the snapshot in microseconds.
- `status` is `capture-failure` exactly when `failures` is nonempty, otherwise
  `ok`. A failure has `reason, detail`. Reasons are `root-query-failed`,
  `pre-existing-object`, `mirror-capacity`, `root-size-enforce-failed`.
- `unsupported` is an ordered list of `{op,item,reason}` entries, or null
  on a patch when identical to its base. Session-level entries (`item:null`)
  appear in first observation order, before entries sorted by item ID then
  operation. Report `draw-index-tie` on the lowest drawing ID among tied
  siblings and `canvas-stacking-tie` when two attached canvases share their
  layer and sublayer.
- `unknown_items` is present in a skip session. Its ordered non-negative counters
  are `unknown_rids, withheld_items, withheld_commands, unknown_calls`.
- Filter values are `default`, `nearest`, `linear`, `nearest_mipmaps`,
  `linear_mipmaps`, `nearest_mipmaps_anisotropic`, `linear_mipmaps_anisotropic`.
  Repeat values are `default`, `disabled`, `enabled`, `mirror`. The
  transaction defaults are concrete filter and repeat values.
- Optional tables and removal lists appear only when nonempty. Particle
  keys and their block require the session's `add_particles` capability.
  Viewport keys and their block require `viewports:"on"`.
- `globals`, `removed_globals` and `root_view` appear only under the
  `canvas2d` grant, which requires `root_view` in every transaction. See
  [Canvas 2D](#canvas-2d).
- `shader_time` is present exactly when the resolved state holds an `ok`
  shader whose `uses` contains `time`, including shaders inherited from the
  base. Any mismatch is a `shader-time` error. When present, the field is
  `{"f":<offset>}` and the host's time is the last float in `param_f64`.

A full transaction has `encoding:"full"`, `base_seq:null`, empty removal
lists and the entire carried state. The first transaction is full. A patch
uses `encoding:"patch"` and the previous transaction's `seq` as its base.
It lists removed IDs and entries that are new or changed. Apply deletions
then replace or insert entries by ID. Tables are strictly ascending by ID.
An ID is positive, local to its table and session, and never reused
for another object. A [skeleton](#skeletons) or [light](#point-lights) may reappear under its old ID.
Removal
lists are strictly ascending, disjoint from replacement IDs and refer to
the base. Compare carried numeric data bitwise, ignoring changes in offsets.
The resulting state must have valid references, with no cycles in the item
parent tree and consistent child lists. A full stream uses only full records.

### Unsupported operations

Session-level reasons include `non-root-viewport`, `degenerate-host-size`,
`canvas-light`, `canvas-stacking-tie`, `canvas-repeat`,
`canvas-follow-viewport`, `global-canvas-transform` and `snap-2d`.
With viewport surfaces on, they also include `viewport-3d`,
`viewport-hdr-2d` and `viewport-msaa-2d`.
The legacy diagnostic spelling `extra-canvas` is invalid in resolved state.
`canvas-repeat` has op `canvas_set_item_repeat` or `canvas_set_item_mirroring`,
after the call that set the repeat. It holds for the present state: the entry is
there only while a published item is refused its [copies](#repeated-layers).
Under the `canvas2d` grant there is one more session-level entry, with op
`canvas_texture_set_channel` and reason `canvas-texture-channel`. See
[Canvas 2D](#canvas-2d).

The `snap-2d` entry is required exactly when a snap flag is true, and is
refused otherwise. Without the `canvas2d` grant the flags are the session's
`viewport.snap_2d`. Under it they are the transaction's `root_view.snap_2d`,
and the rule applies to the resolved list, so a patch that changes the flags
cannot keep a list that no longer fits.

Item-level reasons are `unsupported-op`, `unsupported-state`,
`draw-index-tie`, `unknown-texture`, `unsupported-texture`,
`canvas-texture-headless`, `unknown-mesh`, `skinned-geometry`,
`unsupported-mesh`, `unsupported-material`, `unknown-material`,
`param-type`, `unknown-multimesh`, `unsupported-multimesh`,
`unknown-particles` and `unsupported-particles`. The `op` names the
RenderingServer method applicable to the condition. A decoder checks that
derived entries agree with the resolved state.

Session-level entries come first. Item-level entries are strictly ascending
by item ID, then `op`, then `reason`. An operation that fails for several
reasons has one entry for each, such as an `add_mesh` whose mesh and texture
are both unsupported.

### Transaction blocks

| Block, in order | Type | Contents |
| --- | --- | --- |
| `item_f32` | `f32` | 18 floats per listed item, transform, modulate, self-modulate, custom rectangle |
| `canvas_f32` | `f32` | 10 floats per listed canvas, transform and modulate |
| `cmd_f32` | `f32` | Command floats in item and command order |
| `cmd_i32` | `i32` | Triangle-array indices in the same traversal |
| `mesh_f32` | `f32` | Mesh bounds, packed with prediction |
| `param_f64` | `f64` | Material parameters, item instance parameters, then shader time. Under `canvas2d`, globals, map shading and the root clear colour come before the shader time |
| `backbuffer_f32` | `f32` | Canvas group margins and backbuffer rectangles |
| `mesh_u8` | `u8` | Dynamic mesh bodies, packed with prediction |
| `mm_f32` | `f32` | Multimesh bounds and instance buffers, packed with prediction |
| `pt_f32` | `f32` | Particle state and emission data, when nonempty |
| `viewport_f32` | `f32` | Viewport transforms, exactly when the transaction lists viewports |
| `skeleton_f32` | `f32` | Predicted transforms, exactly when the transaction lists skeletons |
| `light_f32` | `f32` | Predicted point-light values, exactly when the transaction lists lights |
| `rigid3d` | `u8` | Complete world in the granted version's layout, present exactly when the session grants rigid3d |

The first nine descriptors always appear, including when empty. Offsets
into a block count elements of its type from zero. Offsets enumerate
the running position in table order, without gaps or unused tails.

### Canvas 2D

All versions of the `canvas2d` grant add the root view, global shader parameters
and the maps of canvas textures. Without the grant none of the three
transaction keys may appear and canvas textures have their short `canvas`
object. A key or a `canvas` object that does not match the session's grant is a
`canvas2d-grant` error. A consumer that does not take the grant refuses the
session with the same code. Version 2 adds [skeletons](#skeletons) to version 1.
Version 3 adds [point lights](#point-lights) and item light masks to version 2.
The native receiver offers only version 1 and refuses versions 2 and 3 with
`canvas2d-grant` both live and in a recording. The browser client refuses a
version 3 descriptor and refuses to replay a recording granting version 3.

`root_view` is in every transaction, full or patch, and is complete:

```text
root_view: canvas_cull_mask, snap_2d, f
```

The mask is a u32. `snap_2d` is an array of two booleans, transforms then
vertices. At `f`, `param_f64` holds the clear colour as four numbers, RGBA.
Each is finite and exactly a binary32 value.

`globals` holds the global shader parameters whose value the host knows. Each
entry has the shape of a `param`, `name, type, n, tex, f`, and the value is the
one shaders see: the override when one is set, otherwise the value itself. It
is a state table keyed by name. Entries are strictly ascending by the name
order of parameters. A full transaction lists all of them and a patch lists new
and changed ones. The key is absent when there is nothing to list.
`removed_globals` is a list of names, strictly ascending in the same order. It
is absent when empty, always absent in a full transaction, disjoint from
`globals`, and each name exists in the base.

The type follows from the type the global was declared with, whatever value was
last written.

| Declared | Type |
| --- | --- |
| `bool` | `bool` |
| `bvec2`, `bvec3`, `bvec4` | `int`, one bit per component as Godot stores it |
| `int`, `uint` | `int` |
| `ivec2`, `uvec2` | `vector2i` |
| `ivec3`, `uvec3` | `vector3i` |
| `ivec4`, `uvec4` | `vector4i` |
| `rect2i`, `rect2` | `rect2i`, `rect2` |
| `float`, `vec2`, `vec3`, `vec4`, `color` | `float`, `vector2`, `vector3`, `vector4`, `color` |
| `mat2` | `packed_float32_array` with `n` 4 |
| `mat3`, `mat4` | `basis`, `projection` |
| `transform_2d`, `transform` | `transform2d`, `transform3d` |
| `sampler2D` | `rid`, or `nil` when it has no texture |

A global of any other declared type, or whose value the host does not know, is
left out. A decoder refuses a type outside this table, a packed array whose `n`
is not 4 and any other entry whose `n` is not 1. The `tex` of a `rid` global
names a texture of the resolved state. A receiver that finds a global missing
which a shader reads treats the material as unsupported and does not guess a
value.

`param_f64` holds, in this order: material parameters, item instance
parameters, the listed globals in table order, the map shading of the listed
canvas textures in texture table order, the root clear colour and the shader
time. Offsets run without gaps.

#### Canvas texture maps

Under the grant the `canvas` object of a canvas texture is:

```text
canvas: diffuse, filter, repeat, normal, specular, f
```

`normal` and `specular` are null or the ID of a resolved texture with status
`ok` whose kind is `image`, `placeholder` or `viewport`, or of an `ok` proxy
whose target is such a texture. Null means that the engine's default applies.
The rule holds for every resolved state: a patch that frees or changes a
texture or a proxy while a map still reaches it is checked too. A violation is
a `texture-ref` error. The rule for `diffuse` is unchanged.

At `f`, `param_f64` holds four numbers: specular red, green, blue and
shininess. Each is finite and exactly a binary32 value. The alpha of the
specular colour is not carried, because Godot replaces it with the shininess.

The entry's status follows the diffuse alone, and the texture reason
`canvas-texture-channel` is not used. A map that the host cannot deliver is
null. While a live canvas texture has such a map, the transaction lists the
session-level unsupported entry with op `canvas_texture_set_channel`, a null
item and reason `canvas-texture-channel`, once. A decoder accepts that entry
only under the grant, only with that op and at most once. It cannot check that
the entry is needed.

A change of any field of `canvas`, the shading numbers included, is a change of
the texture entry, so its version increases.

#### Skeletons

Only a `canvas2d` version 2 or 3 grant permits `skeletons`, `removed_skeletons`, the
item key `skeleton` or the block `skeleton_f32` (otherwise `canvas2d-grant`).
The optional table and removal list follow the full and patch rules for ID
tables. Omit each when empty. Each entry has exactly these keys in order.

```text
skeleton: id, bones, f
```

`id` is positive. `bones` is a nonnegative integer. `f` is the zero-based
float offset in `skeleton_f32`. Pack one complete base transform followed by
one transform per bone in bone order, in table order without gaps. Compute
`6 + 6 * bones` and the running count without overflow. A wrong `f` is
`skeleton-offset`. The block follows `viewport_f32` when present, or the preceding block
when absent. Its presence must match the table and its count must match
the total (`viewport-offset` for either error). Each skeleton float must
be finite (`meta-schema`). This finite check does not apply to `viewport_f32`.

The optional item key is a positive ID. Omit it for no skeleton. Null is
invalid. In every resolved state, including after removals, each such ID
must refer to a skeleton (`skeleton-ref`). The host carries a skeleton only
while at least one item names it. Decoders need not check this converse.
The host can therefore remove a skeleton and later list that same object
again under its original ID. A patch lists a complete skeleton only on
addition, a bone count change or a bit change in its floats. Mesh bone
numbers at or above the bone count are legal.

In resolved companions, keep the item key in place and the nonempty table
after `root_view`, replacing each `f` with `floats`, its array of transforms
as consecutive numbers.

#### Point lights

Only a `canvas2d` version 3 grant permits `lights`, `removed_lights`, the item
key `light_mask` or the block `light_f32` (otherwise `canvas2d-grant`). The
optional table and removal list follow the full and patch rules for ID tables.
Omit each when empty. Each entry has exactly these keys in order.

```text
light: id, canvas, order, blend, item_mask, z, layers, texture, f
```

`canvas` names a canvas of the resolved state (`light-ref` otherwise).
`order` is a nonnegative integer. A negative or non-integer `order` is
`meta-schema`. A repeated `order` in the resolved table is `light-order`.
Point lights illuminate every canvas within the
light's layer limits and act on an item in ascending `order`. The host walks
the root viewport's canvases in attachment order, then canvases held only by
other viewports in first attachment order, and each canvas's light set in
engine iteration order (removing a light replaces it with the last light).
If any viewport's own order differs from the table's order restricted to
that viewport's canvases, the host reports the session-level entry with op
`viewport_attach_canvas` and reason `canvas-light-order`, once. This can occur
when the root holds canvas A and a second viewport holds B then A.

`blend` is `add`, `sub` or `mix`. `item_mask` is a u32. `z` and `layers` each
hold two i32 values, the minimum and maximum inclusive. A minimum above the
maximum is legal and lights nothing. `texture` is a non-null texture ID
following the rule for canvas texture maps (`texture-ref` otherwise). Both
references must hold in every resolved state, including after removals or
changes. The host lists only enabled point lights attached to a carried
canvas and having a deliverable texture. The decoder cannot check this
converse. A light may leave the table and later reappear under its ID.

`f` is the zero-based float offset in `light_f32` (`light-offset` for a wrong
offset). Pack 15 finite floats per listed light in table order, without gaps:
transform (six), colour RGBA, energy, height, texture scale and texture offset
XY. The block follows `skeleton_f32`, or the preceding block when absent.
Presence and count errors are `viewport-offset`, nonfinite floats are
`meta-schema`. A patch lists the complete light only on addition or when a
field other than `f` or a bit of its floats changes.

The optional item's `light_mask` is a u32, absent for the engine default of 1.
An explicit 1 is `meta-schema`. The mask participates in item state equality.

The following session-level entries (`item:null`) are legal only under
version 3, each at most once and with the specified op. The host reports them
when it cannot deliver that feature. An incorrect or repeated op is
`unsupported-mismatch`.

| Op | Reason |
| --- | --- |
| `canvas_light_set_mode` | `canvas-light-directional` |
| `canvas_light_set_shadow_enabled` | `canvas-light-shadow` |
| `canvas_light_set_texture` | `canvas-light-texture` |
| `viewport_attach_canvas` | `canvas-light-order` |

The existing entry `canvas_light_attach_to_canvas`, reason `canvas-light`,
remains legal. Under version 3 it indicates lights or light masks set before
capture started that are missing from the picture.

In resolved companions, keep the item key in place and the nonempty `lights`
table after the skeleton table (after `root_view` when there are no skeletons),
replacing each `f` with `floats`, the array of 15 consecutive numbers.

### Rigid3D world

Under the rigid3d grant every full and patch transaction carries exactly one
`rigid3d` descriptor and its raw block, both last. The block uses the existing
framing. The existing prediction blocks and `predict_check` are unchanged.
The world is complete each time, including when only the camera changes. The
ordinary 2D tables carry the matching canvas picture. The block has no version
field: the session's grant selects its layout.

#### Version 1

The block has no resource references or cross-frame mesh identity.

The decoded world budget is 4096 bytes. Version 1 uses exactly `61 + 103N`
bytes for `N` meshes, so the descriptor count must be 61, 164 or 267.
Check the descriptor before allocating from it. All floats are finite
little-endian IEEE 754 binary32, without padding. Read fields in this order.

| Part | Layout |
| --- | --- |
| Camera | Global pose, followed by vertical FOV in degrees, near, far, then a single `u8` mesh count `N` in 0–2 |
| Each mesh, in registration order | Global pose, four local XYZ vertices, six `u8` triangle indices, then one `u8` color (1 red, 2 blue) |

A pose is nine basis entries in row-major order, then XYZ origin. The camera
looks down its local −Z axis with +Y up. Each origin component is in
[−32, 32]. Each pair of basis rows has dot product within 0.0001 of the
corresponding entry of the identity matrix. The determinant is within
0.0001 of +1. The perspective camera is centered and uses KEEP_HEIGHT,
with FOV 90, near binary32 0.1 and far 20. The backing size is 640 × 360
with a black world clear.

The four vertices in order are (−a,+b,0), (+a,+b,0), (+a,−b,0),
(−a,−b,0), where a and b are each in [0.125, 4]. The indices are exactly
`0,1,2,0,2,3`, clockwise as seen from +Z. The color is flat and opaque.
No trailing bytes are allowed.

#### Version 3

A browser may receive version 3: `receiver_kind` is `"gsw-canvas"` or `"native"`.

The block names meshes and textures and does not contain them. A name is the
SHA-256 of the whole payload, the same address as in
[Out-of-band resources](#out-of-band-resources). Values are little-endian
without padding, in this order. The camera and each pose use the rules of
version 1, including the fixed projection.

| Part | Bytes | Content |
| --- | --- | --- |
| Camera | 60 | Global pose, vertical FOV in degrees, near, far |
| Meshes | 1 + 36 each | `u8` count 0–2. Each: 32-byte SHA-256, `u32` payload length |
| Textures | 1 + 40 each | `u8` count 0–2. Each: 32-byte SHA-256, `u32` payload length, `u16` width, `u16` height |
| Objects | 1 + 63 each | `u8` count 0–4. Each: global pose, `u8` mesh index, `u8` material kind, three `f32` color components, `u8` texture index |

Each table is in order of first use by the objects, has no two entries with one
hash and no unused entry, so the block names exactly what the picture needs. A
mesh index is below the mesh count. A width or height is 1–256. A payload length
is at most the session's `resources.max_payload_bytes`. Material kind 1 is flat
and takes texture index 255. Kind 2 is cutout and takes an index below the
texture count. Color components are finite, in [0, 1], and are the encoded sRGB
values that Godot shows. The descriptor count must equal the length that some
legal set of counts gives, so it is at most 467, and the three counts must
account for exactly that length.

Both materials are unlit and opaque in depth, with back faces culled. Flat shows
its color. Cutout shows the texture color times its color and drops a texel whose
alpha is below 0.5, with nearest sampling, clamped, U to the right and V down
from the top left. The result of multiplying two values other than 0 and 1
depends on the color space and is not specified.

#### Version 4

Experimental, and off unless both endpoints enable it. Version 4 carries a scene
of many objects with their own materials, seen by a moving camera. Values are
little-endian without padding, and every `f32` is finite. The block is, in this
order:

| Part | Bytes | Content |
| --- | --- | --- |
| Camera | 60 | Global pose, vertical FOV in degrees, near, far |
| Counts | 8 | Four `u16`: meshes, textures, materials, objects |
| Meshes | 37 each | 32-byte SHA-256, `u32` payload length, `u8` surface count |
| Textures | 40 each | 32-byte SHA-256, `u32` payload length, `u16` width, `u16` height |
| Materials | 42 each | See below |
| Objects | 54 + 2`S` each | `u32` object number, global pose, `u16` mesh index, then one `u16` material index for each of the mesh's `S` surfaces, in surface order |

| Limit | Value | Reason |
| --- | --- | --- |
| Meshes, materials, objects | 1024 each | About four times the largest scene this was designed for. It bounds the work that one picture can ask of a receiver |
| Textures | 512 | As above. Textures take the most memory |
| Surfaces of a mesh | 1–16 | Each surface is one draw, so a picture has at most 16384 |
| Width, height | 1–4096 | The texture size that WebGL 2 devices commonly support |
| Payload length | `resources.max_payload_bytes` | The session's own limit. It also bounds a mesh's vertices and indices, which have no limit of their own, and a texture's texels: a 2048 × 2048 body is just above 16 MiB |

The descriptor count is therefore 68 to 189508. Check it before allocating.
The counts and the surface counts must account for exactly that length.

**Tables.** An index is below its table's count. Every mesh, texture and
material is used by at least one object or material of the block, so the block
names exactly what the picture needs and a receiver can release the rest. No two
meshes have one hash, nor two textures. Two equal materials are allowed. The
order of the three tables has no meaning. A host should keep it steady from
picture to picture, because a changed order changes many indices and codes badly.

**Objects.** Objects are in strictly ascending order of their numbers. A number
is not 0. It stands for one object of the host for the whole session, and a host
does not give it to another object later. A receiver can therefore keep what it
built for a number and change only what differs. The block alone decides what is
drawn: an object that it does not list is gone, and a number that returns is
drawn as the block then says, whatever it was before.

**Poses.** A pose is nine basis entries in row-major order, then the XYZ origin:
a point `p` of the mesh is at `basis * p + origin`. An object's basis can hold any
rotation, scale, mirroring or shear, and it may be singular, as for an object
scaled to zero. The camera's basis is a rotation: each pair of rows has a dot
product within 0.0001 of the identity matrix's entry, and the determinant is
within 0.0001 of +1. The camera looks down its local −Z axis with +Y up.

**Projection.** The camera is a centered perspective camera. The FOV is the full
vertical angle, above 0 and below 180. Near is above 0 and far is above near.
Nothing nearer than near or farther than far is drawn. The picture is the root
viewport's visible rectangle, `host_visible_rect`, and the horizontal angle
follows from its width and height. A receiver places that rectangle on its
surface exactly as it places the 2D root viewport under the session's `stretch`,
and may draw it at any resolution. Both the rectangle and `clear_color` hold for the
whole session, as in an ordinary stream: a host that changes its window geometry starts a new session,
and a clear color changed in between is not sent. `root_canvas_xform` and a global canvas
transform move the 2D canvas and not the 3D picture. The 3D picture starts as the
session's `clear_color`, taken as opaque, and the 2D canvas is drawn over it.

**Materials.** A material is 42 bytes:

| Bytes | Content |
| --- | --- |
| 16 | Four `f32`: color red, green, blue and opacity, each in [0, 1]. Red, green and blue are encoded sRGB values |
| 16 | Four `f32`: texture offset U and V, then texture scale U and V |
| 4 | `f32` cutout limit in [0, 1] |
| 2 | `u16` texture index, or 65535 for none |
| 1 | Sides: 0 draws front faces only, 1 draws both |
| 1 | Repeat: 0 clamps the texture at its edges, 1 repeats it |
| 1 | Sampling: 0 nearest, 1 linear, 2 nearest with mipmaps, 3 linear with mipmaps |
| 1 | Transparency: 0 none, 1 cutout, 2 smooth |

Any other value of the last four bytes is refused. Without a texture, the
texture offset, scale, repeat and sampling have no effect, and the texture counts
as opaque white. The cutout limit has an effect with cutout only.

- **Front faces** are clockwise as seen from the front, as in Godot. An object
  whose basis has a negative determinant is mirrored, and its front faces stay
  the same triangles: a receiver reverses its winding test for that object.
- **Texture position.** The mesh's UV times the scale, plus the offset. U goes to
  the right and V down from the top left.
- **Sampling.** Only level zero is sent. For sampling 2 and 3 a receiver builds
  the smaller levels itself. Level `n` is `max(1, size >> n)` on each side, down
  to 1 × 1. With both, the two nearest levels are blended. Anisotropic filtering is
  not part of this version.
- **Color.** Materials are unlit. The texture's red, green and blue are encoded
  sRGB values. Decode them and the material's color to linear light, multiply
  there, encode the product as sRGB and show it, with no tone mapping. Multiplying
  the encoded values gives another color and is wrong: encoded 0.5 times encoded
  0.5 is shown as 0.237 and not as 0.25. Whether texels are blended
  by the sampler before or after decoding is not specified.
- **Opacity** is the texture's alpha times the color's. It is never converted.
  With transparency 0 it is ignored. With 1 a fragment whose opacity is below the
  cutout limit is dropped, and every other one is opaque. Both write and test depth.
- **Smooth transparency** (2) has its place in the layout and is not drawn yet.
  A host does not send it and a decoder refuses it, until this section defines how it is drawn.

Surfaces that lie in one plane and overlap have no defined order.

A block that breaks a rule is refused with `rigid3d-world`, or with
`rigid3d-count` when already the descriptor count is outside its range.

Payloads are [named resources](#named-resources). A mesh body is a
[3D mesh payload, version 2](#3d-mesh-payload-version-2), with exactly as many
surfaces as its entry says.

Under a `zstd-base` [live coding](#live-coding) the previous picture is the
base of a patch, so what repeats in the world costs almost nothing. The block
itself is always complete.

#### Named resources

This applies to versions 3 and 4.

The session takes no [resource record](#resource-record): a decoder
refuses every one (`rigid3d-resource`), whatever its payload, hash or size.
A receiver fetches each name by its hash.

The world's hashes join the picture's named set, beside the hashes the tables
name. They are out of band, so a receiver may fetch them. A receiver holds a
payload while the newest accepted picture or the drawn picture names it, through
the tables or the world, and may drop it only when neither does. A refused
picture leaves the named set unchanged.

Before it uses a fetched body, a receiver checks it against its world entry, in
this order. The body has the entry's length (`payload-length`) and SHA-256
(`resource-hash`). A mesh body is the version's 3D mesh payload, and with version 4
it has the entry's surface count (`payload-shape`). A
texture body is a [texture payload](#texture-payload) with format `RGBA8`,
`mipmaps` false and the entry's width and height (`payload-shape`). The world
names no variants. A world that names a texture needs `RGBA8` in the session's
`resources.permitted_formats`: a decoder refuses it otherwise
(`rigid3d-world`). A world without textures passes, and the 2D tables are not
judged by this rule. A fetched body must also hash to the name it was asked for,
as any resource must. A receiver may check that first, and then it reports a
body of the wrong length as a hash mismatch (`resource-hash-mismatch` on the
native receiver).

`resources.max_payload_bytes` limits every payload of a
picture, those of the 2D tables too. The limit is inclusive. A decoder refuses a
transaction whose tables declare a larger `payload_bytes` for a texture, a
texture variant, an opacity map, a mesh surface or a shader (`rigid3d-world`),
before it accepts anything of it, also for a patch it holds back for a resync. A
receiver refuses a larger identity body, whether it comes from the network or
from what it already holds (`resource-invalid` on the native receiver). It may
stop reading a response at the limit, taken from `Content-Length`, from the bytes
received, coded or not, or from the decoded size, and reports that as the same
refusal.

A picture is drawn at once, also while resources are missing, and `submitted`
follows it. The session's `missing_resources` says what the receiver shows for an
object when it does not have a texture that the object uses:

| Mode | The object |
| --- | --- |
| `omit` | is left out, with all its surfaces |
| `solid` | is drawn, each surface whose texture is missing in its material's color, opaque and without holes |

An object whose mesh is missing is left out in both modes. A 2D image that changes in
place, with the same ID, size and format, is drawn with its old content until the
new content is there. Only a resource may be
missing. World and canvas always belong to one picture.

A resource that cannot be fetched, for a time or for good, is missing and not an
error. A receiver may ask for it again. When a missing resource arrives, the
receiver draws the same picture again with it, without a new transaction and
without a second acknowledgement. A receiver of version 4 may also treat a body that it has no
memory for as missing. A body that fails a check of this section is an
error and is never drawn.

After an error or a lost connection the last picture stays on screen, canvas and
world, until the first full picture of a new connection is drawn. Input is not
stopped, neither then nor while a resource is missing. The host picks in its own
scene, so a click can hit an object that the receiver does not show yet.

A receiver refuses a transaction that arrives before it has sent `submitted` for
the one before it (`rigid3d-credit-overrun`), and then nothing of the drawn picture
changes.

#### All versions

Apply the usual sequence, full/patch and resync rules. A capture failure,
missing, repeated, malformed, stale or ungranted world fails before accepting
the picture. Present the world and canvas together. On such an error, close
the experiment connection. A receiver of version 1 also clears its state and
stops sending input. A reconnection requires a fresh grant and initial full picture.

Once the host starts closing a rigid3d connection, for any reason, it must
ignore every acknowledgement it handles afterwards on that connection, including
any already received and queued. Such an acknowledgement returns no credit and
completes no picture, and with version 1 it permits no input. The receiver may finish an
acknowledgement it had started writing before it observes the CLOSE, so its
arrival does not show that the picture is still valid. A receiver that leaves
the open state with a `submitted` acknowledgement pending treats that send as
unresolved. A receiver of version 1 also revokes the picture and never
reports it ready.

### Canvases and items

```text
canvas: id, origin, role, attached, layer, sublayer, items
item:   id, origin, parent, children, visible, draw_index, z_index,
        z_relative, behind, clip, custom_rect, visibility_layer,
        texture_filter, texture_repeat, material, use_parent_material,
        instance_params, canvas_group, copy_to_backbuffer,
        [use_identity_transform], [skeleton], [light_mask], content_version, commands
```

Canvas 1 is the sole `role:"root"` canvas and can have origin `root-query`.
Other canvas roles are null. Other origins are `created` and `adopted`.
`attached` says whether the canvas is attached to the root viewport.
`layer` and `sublayer` are signed integer stacking values. An unattached
canvas's root transform is identity.

An item parent is null or `{kind,id}`, with kind `canvas` or `item`.
For each viewport, draw attached canvases in ascending order of layer, then
sublayer, then canvas ID. Child ID lists are in engine append order. At
each parent, stably sort siblings by ascending `draw_index`, preserving
list order on ties. An item's effective Z is `z_index` when
`z_relative` is false. Otherwise add `z_index` to its parent's effective
Z and clamp the sum to the range from −4096 to 4096. Start each canvas at Z 0.

Visit `behind:true` children before attaching their parent for drawing.
Visit the other children after attaching the parent. A canvas group owner
with commands or `fit_empty:true` visits every child before attaching
itself. Its group range includes the attachments produced during that visit
with the same effective Z and raise band as the owner. Within a canvas,
draw the unraised band before any locally raised items and their descendants.
Stably sort attachments in each band by ascending effective Z, preserving
attachment order on ties.

`visibility_layer` is a u32 mask. `visible`, `z_relative`, `behind`, `clip`, `custom_rect` and
`use_parent_material` are booleans. The custom rectangle's floats are
always present and take effect only with `custom_rect:true`.
`material` is null or a material ID. `instance_params` uses the material
parameter schema below. `use_identity_transform` is either omitted or true.
When true, the item's own draw, clip and cull use its canvas transform
(viewport global canvas transform times canvas transform). Descendants and
the synthesized bounds of a group owner still use the normally composed
item transform.

`canvas_group` is null or `{mode,fit_empty,blur_mipmaps,f}`. Mode is
`clip_only`, `clip_and_draw` or `transparent`. Two booleans precede the
offset to `clear_margin, fit_margin` in `backbuffer_f32`.
`copy_to_backbuffer` is null or `{f}`, naming a rectangle in the same
block. A zero rectangle copies the whole target. For each item append
the group margins before the copy rectangle. Both settings survive an
item content clear.

`content_version` increases on changes to recorded commands. A full record,
a new item or a patch with a changed content version carries a full command
array. A patch entry with unchanged content version has `commands:null`
and preserves the base commands.

### Draw commands

Each row gives ordered metadata keys after `op` and the float payload.
`f` is the running `cmd_f32` offset, and `i` is the running `cmd_i32`
offset. `tex` is a resolved texture ID or null. `aa`, `tile`,
`transpose`, `clip_uv`, `draw_center` and `ignore` are booleans.
Raw signed dimensions preserve flips.

| `op` | Keys after `op` | `cmd_f32` values |
| --- | --- | --- |
| `add_rect` | `aa, f` | Rect, color |
| `add_texture_rect` | `tex, tile, transpose, f` | Rect, modulate |
| `add_texture_rect_region` | `tex, transpose, clip_uv, f` | Rect, source rect, modulate |
| `add_msdf_texture_rect_region` | `tex, outline, f` | Rect, source rect, modulate, pixel range, scale |
| `add_line` | `aa, f` | From xy, to xy, color, width |
| `add_polyline`, `add_multiline` | `aa, n, colors, f` | Width, n xy points, colors RGBA |
| `add_circle` | `aa, f` | Center xy, radius, color |
| `add_primitive`, `add_polygon` | `tex, n, colors, uvs, f` | n xy points, colors RGBA, uvs xy |
| `add_triangle_array` | `tex, n, colors, uvs, indices, count, i, f` | n xy points, colors RGBA, uvs xy |
| `add_nine_patch` | `tex, x_axis, y_axis, draw_center, f` | Rect, source rect, top-left xy margin, bottom-right xy margin, modulate |
| `add_mesh` | `mesh, tex, f` | Transform, modulate |
| `add_set_transform` | `f` | Transform |
| `add_clip_ignore` | `ignore` | None |
| `add_multimesh` | `multimesh, tex` | None |
| `add_particles` | `particles, tex` | None |
| `unsupported` | `name, reason` | None |

`outline` is a nonnegative integer. Geometry array counts are nonnegative;
triangle arrays append `indices` signed integers to `cmd_i32` and carry the
engine draw `count` verbatim, including −1 for all. Nine-patch axes are
`stretch`, `tile` or `tile_fit`. Named resources must resolve in their
tables. An unsupported command preserves its place, names the RenderingServer
method and explains the refusal. Examples include `unsupported-op`,
`unknown-texture`, `canvas-texture-headless`, `skinned-geometry`,
`unknown-mesh`, `unknown-multimesh` and `unknown-particles`.

#### Repeated layers

The engine draws an item that repeats (`canvas_set_item_repeat`,
`canvas_set_item_mirroring`), and every item below it, once per copy. The stream
has no repeat of its own: the host publishes the copies in the item's command
list, so a receiver draws them as any other commands.

- For each copy, in the engine's order (rows of y, in each x), the list holds an
  `add_set_transform` with the copy's move, then the item's commands. The item's
  own `add_set_transform` commands carry the move too.
- The engine keeps `add_clip_ignore` in effect from one copy to the next when a
  list leaves it on. Later copies then omit their `add_clip_ignore` commands.
- A custom rectangle covers all copies.
- The move is in the item's space. It depends on the rotation, scale and skew of
  the items below the one that repeats, through the item itself. Moving or
  scrolling the layer does not change the list. If that basis has no inverse,
  only the copy that does not move is published.

The item is published once, with `canvas-repeat`, if the widened list would pass
the host's limit of commands per item, or would hold more than 1 MiB of points,
colors, UVs and indices, or if the item has or is inside a canvas group or copies
the back buffer. The same holds if the item, or the one that repeats, uses the
identity transform (a particle emitter in world coordinates does). Such an item
between the two is published once, and the items below it still get their copies.

On Godot 4.1.1 no copies are published. That engine mirrors by drawing the whole
subtree again, moved in canvas space, which lists per item cannot say: each item
there is published once, with `canvas-repeat` and op
`canvas_set_item_mirroring`. The mirroring ends when its item changes parent, as
in the engine.

Two cases are not exact. A turn or scale tween announced before its item came
below a repeating layer is not cancelled, although later ones are not announced.
A `ParallaxLayer` that the capture adopted has an exact copy size only at a
scroll scale of 1, until its next scroll or camera move.

### Textures and variants

```text
id, origin, adopted_content, kind, status, reason, version, hash, format,
source_format, width, height, mipmaps, payload_bytes, variants,
[pending], [size_override | viewport | target], canvas
```

`origin` is `created` or `adopted`. `adopted_content` is null for created
entries and `current` or `creation` for adopted textures and meshes.
`current` indicates verified current content. `creation` indicates a
creation-time copy. Adopted viewport and proxy textures use `current`.

| Kind | Field and status rules |
| --- | --- |
| `image` | An `ok` image has a lowercase SHA-256 `hash`, supported `format`, positive physical dimensions, a boolean `mipmaps` and positive `payload_bytes`. An unsupported image has no hash and zero payload bytes, but can retain its format, dimensions and mipmap flag. |
| `placeholder` | An `ok` placeholder uses the engine's placeholder texture. All byte fields are empty. |
| `canvas` | A live canvas texture carries `canvas:{diffuse,filter,repeat}`. Diffuse is null or a texture ID of kind image, placeholder, viewport or proxy. Under `canvas2d` the object also carries [maps and shading](#canvas-texture-maps). |
| `viewport` | Carries `viewport` immediately after `variants`, a positive viewport ID. Each resolved viewport has exactly one `ok` texture naming it. |
| `proxy` | Carries `target` immediately after `variants`. An `ok` proxy names one resolved non-proxy entry and takes its logical size and pixels. An unsupported proxy has `target:null` and reason `proxy-unresolved`. |

For non-image kinds and freed entries, `hash`, `format` and `source_format` are
null, dimensions and payload bytes are zero, mipmaps are false and variants
are empty. `canvas` is null except on a live canvas texture. A freed viewport
or proxy texture keeps its kind key. Treat a freed entry as a tombstone while
it is referenced. An unsupported entry has a reason, otherwise reason is
null. Texture reasons are `unsupported-format`, `payload-too-large`,
`payload-unavailable`, `update-shape-mismatch`, `layered-update`,
`unknown-texture`, `canvas-texture-channel`, `delivery-pending` and
`proxy-unresolved`.

An `ok` image may carry `size_override:[width,height]`, with each side
in 1–16384. It is present only if logical and physical size differ.
Normalize source rectangles, margins and shader texture pixel size using
the logical size. `source_format` is present as a non-null value only for
an engine-decoded `ok` image and differs from its delivered `format`.

A variant has ordered keys `encoding, hash, payload_bytes, format, params,
[opacity]`. An `ok` image may have at most one per advertised encoding,
in order `block`, `uastc`, `etc1s`, `astc`, `astc4096`. Hashes are distinct from one another
and from the decoded hash. Lengths are positive. A block variant has a
block `format` and null `params`. Basis encodings have null format
and a parameter string beginning with the session's encoder and `/`.
An `astc` variant has format `ASTC_4x4` and a parameter string beginning
with the encoder and `/`, such as `astcenc-5.3.0/4x4/ldr-linear/fastest`.
An `astc4096` variant has the same format, and its parameter string also
ends with `/max4096`, which no `astc` variant's does. It is legal only in
mode `astc` and on an entry with a side over 4096. It holds the image
reduced to fit 4096 for receivers that cannot upload the full size. The
entry's width and height still describe the full image.
Only block, UASTC or ASTC variants may append `opacity:{hash,payload_bytes}`.
The byte count is positive, and the hash names the complete GOM1 body.
Variant and opacity references follow the same content-address rules as the
decoded body. Neither is required inline by the protocol. The capture
host leaves variant bodies out of band and carries each named opacity
map as a resource record when its `payload_bytes` is at or below
`inline_max_bytes`. This includes a map first named when a pending
variant settles at the same texture version.

Texture versions start at 1 and increase when state or content changes.
At equal version, variants may be added while earlier variants remain
identical, including their opacity references.

A live session of mode `astc` may include the optional key `pending` right
after variants, on an ok image. Its value is `astc`, `astc4096` or
`astc,astc4096`. Each name is a variant that is legal on the entry, is not
listed, and that the host has queued or started preparing. The decoded hash
and length remain valid. Later transactions settle each name separately, by
adding the variant or dropping the name at the same version. The key goes
with its last name. Names may appear or disappear at equal version. The key
is forbidden on file sinks and hints.

Choose the first usable encoding in the receiver's preference order. A
texture is oversized if a side exceeds the receiver's maximum texture side.
For an oversized texture skip block and Basis variants, and at the ASTC
preference use `astc4096` in place of `astc`, provided the maximum is at
least 4096. For any other texture ignore `astc4096`. `decoded` is last. A block needs its corresponding GPU family. An ASTC variant needs
ASTC support and a hash that the receiver has not refused, with partial edge
blocks allowed. At the ASTC preference, if the variant this receiver would use is
pending and ASTC is supported, select no payload, retain a same-version resident, and draw
as for an in-flight payload otherwise. Pending textures do not delay the
`applied` acknowledgement. A failed ASTC upload refuses the hash and selection
continues to the next usable encoding.

### Meshes

```text
mesh:    id, origin, adopted_content, status, reason, version, f, u8, surfaces
surface: hash, payload_bytes, primitive, format, vertex_count, index_count
```

A mesh has status `ok`, `unsupported` or `freed`. Unsupported reasons are
`mesh-format`, `mesh-blend-shapes` and `payload-too-large`. Unsupported
and freed meshes have an empty surface list. A live mesh contributes
six custom bounds floats at `f` in `mesh_f32`, position xyz then size xyz.
All zero means no custom bounds. A freed mesh has null `f` and `u8`.
Primitives are `points`, `lines`, `line_strip`, `triangles`,
`triangle_strip`, and `format` is the engine's array-format bit mask.

An `ok` mesh's surfaces are either all static or all dynamic. Static
surfaces have payload hashes and full payload lengths, and the mesh's
`u8` is null. Dynamic surfaces have null hashes and lengths of the
surface bodies without the GRM1 header or metadata. A carried dynamic
mesh's `u8` is a byte offset in the reconstructed `mesh_u8`, with all
surface bodies concatenated in surface order. A dynamic entry can reuse
the base bodies by sending null `u8` only on a patch with a dynamic
base entry and identical surface shapes. A full, a new entry or a change
in shape needs all bodies.

### Shaders and materials

```text
shader:   id, origin, status, reason, version, mode, source, hash,
          payload_bytes, builtin, uses, default_textures
default:  name, index, tex
material: id, origin, status, reason, version, shader, params
param:    name, type, n, tex, f
```

Shader and material status is `ok` or `unsupported`. A reason is
nonnull exactly for unsupported entries. Freeing removes the entry
from its table. The version starts at 1, never decreases, and equal
versions carry identical state. A material's shader is null or a
resolved shader ID. Default texture entries are in name and index
order and name resolved texture IDs. Material and instance parameter
lists are sorted by name.

Shader mode is null, `canvas_item`, `spatial`, `particles`, `sky` or
`fog`. Source is null for no code, `payload` for served code, or
`withheld` for the params policy. The latter still declares the hash
and length of the body that would have been served. With no code, mode,
source and hash are null and length is zero. `uses` is sorted
and can name `global_uniform`, `instance_uniform`, `light`,
`screen_texture`, `sdf` and `time`. Shader reasons are
`shader-mode`, `shader-screen-texture`, `shader-sdf`, `shader-time`,
`shader-global-uniform`, `shader-excluded`, `payload-too-large`,
`payload-unavailable` and `shader-adopt-include`. Material reasons
are `unknown-shader`, `unknown-texture`, `param-type`, and `param-range`.

Under `canvas2d`, a host may mark a shader that uses `global_uniform` `ok` only
when every global the shader reads is in the `globals` table with a value.
Otherwise the shader stays `unsupported` with `shader-global-uniform`. A decoder
cannot check this, because the names are in the shader body.

In a session with `add_particles`, a `particles` shader from a
`ShaderMaterial` can be `ok` with `builtin` null. The host identifies the
program by the emitter's process material class, including when the program
was converted from a `ParticleProcessMaterial`. It follows the same source
policy as a canvas program. A global uniform remains unsupported, and
`TIME` requires the session to carry shader time. Generated process shaders
and synthetic placeholders stay `unsupported` with `shader-mode` until the
host resolves their `particle_process_material` key.

`builtin` is null or one of these ordered objects:

- `kind:"canvas_item_material", blend_mode, light_mode, particles_animation`.
  Blend is `mix`, `add`, `sub`, `mul`, `premul_alpha` or
  `disabled`. Light is `normal`, `unshaded` or `light_only`.
  Particles animation is a boolean.
- `kind:"particle_process_material", emission_shape, particle_flags,
  textures, color_ramp, color_initial_ramp, alpha_curve, emission_curve,
  velocity_limit_curve, orbit_velocity_curve_xyz, emission_color_texture,
  sub_emitter, attractor, collision, collision_scale, turbulence`.
  Emission shape is `point`, `sphere`, `sphere_surface`, `box`,
  `points`, `directed_points` or `ring`. Flags list
  `align_y_to_velocity`, `rotate_y`, `disable_z`, `damping_as_friction`
  in enum order. Textures list parameter names in enum order:
  `initial_linear_velocity`, `angular_velocity`, `orbit_velocity`,
  `linear_accel`, `radial_accel`, `tangential_accel`, `damping`,
  `angle`, `scale`, `hue_variation`, `anim_speed`, `anim_offset`,
  `turb_influence_over_life`, `turb_vel_influence`,
  `turb_init_displacement`, `radial_velocity`, `directional_velocity`,
  `scale_over_velocity`. Sub-emitter is `disabled`, `constant`,
  `at_end`, `at_collision` or `at_start`. Collision is `disabled`,
  `rigid` or `hide_on_contact`. The remaining values are boolean.

Parameter `n` is 1 except for packed arrays, where it counts elements and must be at least 1.
`tex` is a resolved texture ID only for `rid`; otherwise it is null.
`f` indexes `param_f64`. Append material params first, then instance
params in item order. Each consumes `n` times the following component
count. Vector and matrix components retain Godot's component order.

| Type | Components |
| --- | --- |
| `nil`, `rid` | 0 |
| `bool`, `int`, `float` | 1 |
| `vector2`, `vector2i` | 2 |
| `vector3`, `vector3i` | 3 |
| `rect2`, `rect2i`, `vector4`, `vector4i`, `plane`, `quaternion`, `color` | 4 |
| `transform2d`, `aabb` | 6 |
| `basis` | 9 |
| `transform3d` | 12 |
| `projection` | 16 |
| `packed_int32_array`, `packed_int64_array`, `packed_float32_array`, `packed_float64_array` | 1 |
| `packed_vector2_array`, `packed_vector3_array`, `packed_color_array`, `packed_vector4_array` | 2, 3, 4, 4 respectively |

### Multimeshes

```text
id, origin, status, reason, version, mesh, format, colors, custom,
instances, visible, aabb_f, buffer_f
```

The mesh is a resolved ID or null. Format is `2d` or `3d`. Colors and
custom are booleans. `instances` is nonnegative and `visible` is −1 for
all or up to the instance count. An `ok` entry is 2D and has null reason.
An unsupported entry has reason `multimesh-3d`, `multimesh-indirect`,
`multimesh-interpolated`, `unknown-mesh` or `payload-too-large`, and
null buffer offset. A freed entry has null mesh, reason and offsets,
format `2d`, false flags, zero instances and visible −1.

At `aabb_f`, append six custom bounds floats for every live entry, then
append the buffer if `buffer_f` is non-null. Each instance is
`[xx,yx,0,ox,xy,yy,0,oy]` followed by RGBA color and then RGBA custom
components when enabled. A full, a new or newly `ok` entry, or a
changed buffer shape needs a buffer on an `ok` entry. On other patches
null `buffer_f` preserves the old one.

### Particles

```text
id, origin, status, reason, version, mode, emitting, amount, one_shot,
fixed_fps, interpolate, fractional_delta, local, draw_order,
transform_align, trails, trail_poses, seed, restarts, emits,
process_requests, process_material, draw_passes, subemitter, f
```

Mode is `2d` or `3d`. Draw order is `index`, `lifetime`,
`reverse_lifetime` or `view_depth`. Alignment is `disabled`,
`z_billboard`, `y_to_velocity` or `z_billboard_y_to_velocity`.
`emitting`, `one_shot`, `interpolate`, `fractional_delta`, `local`
and `trails` are boolean. Amount, fixed FPS, trail-poses count and
event counters are nonnegative integers. The seed is a u32.
The material, mesh draw-pass slots and subemitter reference resolved
entries or null. An `ok` entry is 2D with null reason.
An unsupported entry carries the applicable reason in priority order
`particles-3d`, `unknown-material`, `unknown-mesh`, `unknown-particles`.
A freed entry has null reason, material, subemitter and offset, with an
empty draw-pass list.

At `f`, every non-freed entry contributes to `pt_f32`: amount ratio,
lifetime, pre-process time, explosiveness ratio, randomness ratio,
speed scale, collision base size, trail length, interpolation to end,
last requested process time, custom AABB (six floats), emission
transform (12 floats), emitter velocity (three floats), then 12 floats
per trail bind pose. Each Transform3D is the nine basis values in row
order, then origin xyz. Nonzero trail pose count requires trails.

After the entries, each `particle_emits` element `{particles,restarts,flags,f}`
contributes a transform (12), velocity (3), color (4), custom data (4).
Flags are 0–31. Entries preserve call order and the emitter's restart
count at the call. An emit names a resolved live emitter. Full
transactions carry only the current frame's emits. A patch carries
emits since its base, limited by the host's 4096-event retained tail.
Apply emitter state, then any restart, then its queued emissions.

### Non-root viewports

```text
id, origin, parent, active, active_seq, size, transparent, update, once_seq,
clear, clear_seq, disable_2d, renders_3d, hdr_2d, msaa_2d, canvas_cull_mask,
default_texture_filter, default_texture_repeat, snap_2d, canvases, f
```

A parent is null, root ID 0, or another viewport ID. Following parent links
from any viewport must reach null or root 0 without revisiting a viewport.
Any cycle, including self-parenting, is a `viewport-parent-cycle` error.
Render children before parents, siblings in ascending activation counter, root last.
Size is a nonnegative width-height pair. Queue viewports sampled by the final
draws of the root, then by each queued static pass in draw order. Sampling
includes shader samplers.
When a viewport is due, append the viewports its final draws sample. Add each
pass's sampled IDs in ascending order. Skip candidates already evaluated,
inactive or with either side at most 1 pixel. For the remaining candidates,
`update` determines whether the viewport is due to render.

- `always` and `when_visible` are due.
- `once` and `disabled` are due when `once_seq` exceeds the last honored value,
  initially 0.
- `when_parent_visible` is due when its parent is root 0 or has already been
  found due. If its non-root parent is still in the queue awaiting evaluation,
  requeue the child once so the parent can be evaluated first. A null parent
  leaves the child ineligible.

A transparent viewport clears to transparent black. Otherwise use the session
clear color. Clear is `always`, `never` or `next_frame`. Execute a one-shot
clear once per new `clear_seq`. MSAA uses integers
0–3 for disabled, 2×, 4× and 8×. The cull mask is a u32. Defaults are
concrete texture filter and repeat values. `snap_2d` is an array of two
booleans, transforms then vertices. The other state flags are booleans.

Viewport canvas rows are `[canvas_id,layer,sublayer]` ordered by
canvas ID. A canvas can attach to multiple viewports. At `f` in
`viewport_f32`, carry the viewport's global canvas transform followed
by one transform per canvas row.

The host retains the drawing inputs of an active `once` or `disabled`
viewport with a new `once_seq` and `clear: always`. When the inputs diverge,
it publishes the drawing's canvases and their reachable drawing resources
under stable IDs, preserving the viewport's identity and sequence. A new
drawing, a target reallocation, a change out of this update or clear mode,
or freeing the viewport releases its retained inputs. A host may discard
all retained inputs to stay within its resource budget.

A drawing made before capture was armed cannot be recovered. If its drawing
inputs are incomplete in the drawing callback (for example, while a reached
resource awaits staged adoption), the host honours the sequence without
retaining a drawing. An entry in `failures` does not stop retention. Clear modes
`never` and `next_frame` do not retain drawings. Particles, shader time and
shader globals continue to use live state.
With `GRC_TEXTURE_PENDING=publish`, a viewer receiving a one-shot drawing
while a reached image is still `delivery-pending` draws without that image
and does not redraw when the image becomes `ok` unless the viewport draws again.

The state does not record whether an inner viewport had already drawn when
the holder drew. If the holder comes before the inner viewport in drawing
order, a late viewer samples an empty inner viewport. A copy also draws a
`disabled` inner viewport that has never drawn.

### Lossless transaction prediction

Prediction always applies to `mesh_f32`, `mesh_u8` and `mm_f32`, including
on full transactions. It also applies to `skeleton_f32` and `light_f32` whenever present.
Each descriptor's `count` is the reconstructed
element count. Its binary `block_len` is the encoded byte count.
After reconstruction, `predict_check` is the 16-character lowercase
hexadecimal XXH64 with seed zero of the concatenated plain blocks
`mesh_f32 || mesh_u8 || mm_f32 || skeleton_f32 || light_f32`, omitting
absent optional blocks.

Keep the two previous reconstructed transaction states, H1 (most recent)
and H2, separately for each viewer. A full clears both before decoding. Unchanged units carry through
patches. Removed meshes, multimeshes, skeletons and lights drop their units. An emitted mesh
body or AABB replaces the old unit. Leaving the dynamic mesh shape drops
the body, and an absent AABB drops that unit. An `ok` multimesh with a null
buffer offset preserves its buffer, and leaving `ok` drops it.

A mesh body predicts from H1 when its surface shapes match (same number
of surfaces and the same primitive, format, vertex and index counts).
A mesh AABB predicts from H1 when that ID has an AABB. A multimesh buffer
predicts from H1 when instance count and stride match. A skeleton predicts as
one unit including its base, matching by ID and bone count. A light predicts
as one unit of 15 floats, matching by ID. For matching
units, use second order if the corresponding H2 unit also matches,
otherwise first order. For a 32-bit float word `v`, order its unsigned
bits with `ord(v) = v ^ 0x80000000` if the sign bit is clear, or `~v`
if it is set. Subtract the predicted ordered word, modulo 2³², and
ZigZag the signed result using `(d << 1) ^ (d >> 31)`. The predicted
word is `ord(H1)` for first order and `2*ord(H1) - ord(H2)` for second
order. Without a match the word is raw. XOR matching color, skin and
index bytes with H1's corresponding bytes. Multimesh custom AABB words
are raw.

For `mesh_u8`, split carried bodies in mesh and surface order into six
streams: geometry (40 bytes per surface), positions, colors, UVs,
skin and indices. Separate colors from the interleaved UV attributes.
Byte-plane transpose the geometry, positions and UV word streams.
For a stream of `n` words, byte `j` of word `k` goes at `j*n+k`.
Concatenate the six streams in that order. For `mesh_f32`,
`mm_f32`, `skeleton_f32` and `light_f32`, transpose each entire block in the same way after prediction.
A block whose offsets do not partition its plain layout is passed
through before zero-run coding, so the offset error can be diagnosed
after decoding.

Each of the resulting byte streams is encoded as consecutive
`uvarint zeros, uvarint length, bytes[length]` tokens. Unsigned integers
use minimal unsigned LEB128. Each maximal run of at least four zero
bytes is represented by `zeros` and all other bytes go in literals.
The first token may have zero leading zeros. Every later token has a run.
A zero-length literal occurs only after the terminal run. An empty
block has no tokens. Expanded length must be exactly the descriptor
count times its type width and at most 268435456 bytes per predicted
block. Process blocks in descriptor order. Report malformed length or
overflow as `zr-length`, noncanonical tokens as `zr-noncanonical`
and a reconstructed checksum mismatch as `predict-check`.
Do not advance transaction state on error. Live receivers resync with reason
`coding` and follow the transport skip rules above.

## Resource record

```text
{"type":"resource","hash":<64 lowercase hex>,"bytes":<positive integer>,
 "blocks":[{"name":"payload","type":"u8","count":<bytes>}]}
```

The block is the complete identity body. A [rigid3d version 3 or 4](#named-resources)
session takes no resource record. Otherwise send needed records before the
associated transaction. A receiver maintains a carried set of inline
hashes. A duplicate still in the set is an error. For each transaction,
every newly carried hash must be named by its resolved state, and every
required inline hash must already be carried. Required inline hashes
are the decoded images, static mesh surfaces and served shaders at or
below the session threshold. A named set also includes texture variants
and their opacity references. After resolving, retain only named hashes.
A hash that leaves can be carried again when a later transaction names
it. A resource after the final transaction is an error. The
[transport recovery rules](#control-and-credit) apply when transactions were skipped.

Resource records follow table order at the first occurrence of each
hash: textures by ID (decoded then variants, each immediately followed
by its opacity hash if present), static mesh surfaces in mesh and
surface order, then shaders by ID. A receiver verifies the length, digest
and body shape against the referring entry. Inline resources never need
an origin fetch. A host also serves named out-of-band resources while
in current state or pinned by outstanding credit.

### Texture payload

`render-stream-texture/1` begins with `47 52 54 31 0D 0A 1A 0A` (`GRT1`),
then `u32le meta_len`, canonical metadata, `u32le data_len` and image bytes.
The ordered metadata is `type:"texture-2d", format, width, height, mipmaps,
data_bytes`. The two lengths must agree. Bytes are the original Godot Image
data in mip order. Mipmaps halve each dimension with a floor of one, down
to 1×1. Without mipmaps only level zero appears.

| Format | Size |
| --- | --- |
| `L8`, `LA8`, `R8`, `RG8`, `RGB8`, `RGBA8` | 1, 2, 1, 2, 3, 4 bytes per pixel respectively |
| `RF`, `RGF`, `RGBF`, `RGBAF` | 4, 8, 12, 16 bytes per pixel respectively |
| `RH`, `RGH`, `RGBH`, `RGBAH` | 2, 4, 6, 8 bytes per pixel respectively |
| `DXT1`, `RGTC_R`, `ETC`, `ETC2_R11`, `ETC2_R11S`, `ETC2_RGB8`, `ETC2_RGB8A1` | 8 bytes per 4×4 block |
| `DXT3`, `DXT5`, `RGTC_RG`, `BPTC_RGBA`, `ETC2_RG11`, `ETC2_RG11S`, `ETC2_RGBA8`, `ASTC_4x4` | 16 bytes per 4×4 block |
| `ASTC_8x8` | 16 bytes per 8×8 block |

A generated ASTC variant uses the same GRT1 body, with format `ASTC_4x4`
and its owning entry's mipmap flag. An `astc` body also has the entry's
dimensions. Both use the same HTTP content coding as a block body.

An `astc4096` body has its own dimensions. The longest side is 4096 and the
other is `max(1, floor((2 * side * 4096 + longest) / (2 * longest)))` in
integer arithmetic. A 5380×1320 entry has a 4096×1005 body. The mipmap flag
is the entry's, with the chain of the reduced size. Refuse any other size.
`golden-24/astc4096-sizes.txt` lists reference results.

Sum the bytes over levels, rounding both dimensions up to whole blocks
for block formats. The decoded image uses an uncompressed format.
Binary32 and binary16 channels are little-endian.

Basis variants carry the complete KTX2 file with identifier
`AB 4B 54 58 20 32 30 BB 0D 0A 1A 0A`. It is delivered without HTTP content coding. The file contains one
2D image, no layers, one face, positive dimensions and 1–32 levels.
`vkFormat` and `pixelDepth` are zero and `typeSize` is one.
The Khronos basic data format descriptor (DFD) uses vendor and type
zero, version 2, linear transfer and a 4×4×1 block. Its total size
equals `dfdByteLength` and its block size is `dfdByteLength - 4`.
ETC1S (model 163) uses BasisLZ (scheme 1) with global data and UASTC
(model 166) uses Zstandard (scheme 2) without global data. The level
index, nonempty levels, DFD, key/value data and any global data must
lie within the file. UASTC's decompressed level size is
`ceil(w/4)*ceil(h/4)*16`. Match the file's mode, dimensions and mip
chain to the variant and the owning entry.

### Opacity-map payload

GOM1 starts with `47 4F 4D 31 0D 0A 1A 0A`, then positive physical
width and height as `u32le`, followed by `u8 cell_log2` in 0–3 and a
flags byte. Bit 0 means every texel is opaque. Bit 1 means every texel
has alpha zero. Other bits are zero. The two flags are mutually
exclusive. Either flag ends the body at 18 bytes.

Otherwise partition level zero into 32×32-texel blocks. Write
one two-bit class per block in row-major order, low bits first,
padding the final byte with zeros. Class 0 has no proven opacity,
1 is whole opaque, 2 is whole zero and 3 has a cell mask. After the
class table, write one mask per class-3 block in the same order.
Its cells have edge length `1 << cell_log2` and give 128, 32, 8 or
2 bytes per mask for values 0, 1, 2 or 3. Bits are row-major,
least-significant first. A set bit proves alpha 255 for every
in-texture texel of that cell. A clear bit makes no claim.
Write zero bits for wholly out-of-texture cells. Partial edge cells
cover their in-texture texels. The body ends after the last mask.

Validate the identity hash, the selected variant and the physical
dimensions before using the proof. Block-variant proofs are from
the engine-decoded level zero. UASTC proofs apply only to the ASTC 4×4
transcode of the delivered UASTC data, evaluated with linear LDR decode.
ASTC proofs are derived from the delivered ASTC blocks using linear LDR
decode and apply only to that ASTC variant. A proof of an `astc4096` body
has the entry's dimensions. Each of its cells covers every reduced texel the
cell's area can sample, with one more texel on each side for filtering. A proof covers level zero and
the proven sampling footprint only.
Reject invalid magic, dimensions, cell size, flags, length and padding.

### Mesh payload

`render-stream-mesh/1` starts with `47 52 4D 31 0D 0A 1A 0A` (`GRM1`),
then `u32le meta_len` and canonical metadata:

```text
type:"mesh-surface", primitive, format, vertex_count, index_count,
vertex_bytes, attribute_bytes, skin_bytes, index_bytes
```

The body begins immediately after metadata. It has 40 geometry bytes,
six little-endian f32 bounds values then four UV scale values. Append
vertex, attribute, skin and index buffers in that order. With `n`
vertices, positions use `8*n` bytes. Attributes interleave color (4 bytes
if format bit 3) then UV (8 bytes if bit 4). Skin uses `16*n` bytes
when both bits 10 and 11 are set, or `32*n` with bit 27 also set,
otherwise zero. The index buffer uses two bytes per index for up to
65536 vertices, four above that, and is absent when the count is zero
and bit 12 is clear. Dynamic mesh bodies start at the same geometry
section and use exactly the same layout.

### 3D mesh payload

`render-stream-mesh3d/1` is the triangle list that a
[rigid3d version 3](#version-3) world names. It has no metadata. Values are
little-endian without padding, in this order:

| Part | Bytes | Content |
| --- | --- | --- |
| Magic | 8 | `47 52 47 31 0D 0A 1A 0A` (`GRG1`) |
| Vertex count `V` | 4 | `u32`, 3–1024 |
| Index count `I` | 4 | `u32`, 3–3072 and a multiple of 3 |
| Positions | 12 `V` | Three `f32` each, finite and within ±4 |
| UVs | 8 `V` | Two `f32` each, finite and in [0, 1] |
| Indices | 4 `I` | `u32` each, below `V` |

The length is exactly `16 + 20V + 4I`. The indices are a triangle list,
clockwise from the front as in Godot. Reject bad magic (`payload-magic`), a
count outside its range (`payload-size`), a wrong length (`payload-length`), a
position or UV outside its range (`payload-value`) or an index that is not
below `V` (`payload-index`). The [mesh payload](#mesh-payload) of the 2D tables
is another format with its own rules.

### 3D mesh payload, version 2

`render-stream-mesh3d/2` is the mesh that a [rigid3d version 4](#version-4)
world names: one triangle list for each surface. Values are little-endian without
padding, in this order:

| Part | Bytes | Content |
| --- | --- | --- |
| Magic | 8 | `47 52 47 32 0D 0A 1A 0A` (`GRG2`) |
| Surface count `S` | 4 | `u32`, 1–16 |
| Sizes | 8 `S` | For each surface, `u32` vertex count `V` and `u32` index count `I` |
| Surfaces | 20 `V` + 4 `I` each | For each surface: positions (three `f32` each), then UVs (two `f32` each), then `u32` indices |

`V` is at least 3. `I` is at least 3 and a multiple of 3. An index counts from the
start of its own surface and is below that surface's `V`. Positions and UVs are finite and otherwise free: UVs
outside 0 to 1 repeat or clamp as the material says. The triangles are clockwise
from the front as in Godot. The refusals are those of version 1. The sizes are
untrusted: compare their sum with the length of the body, without overflow,
before allocating.

### Shader payload

`render-stream-shader/1` starts with `47 52 50 31 0D 0A 1A 0A` (`GRP1`),
then `u32le meta_len`, canonical `{"type":"shader-code","code_bytes":<integer>}`
and exactly `code_bytes` of UTF-8 source. The hash covers the magic,
metadata length, metadata and source together.

For the framed payloads, reject bad magic (`payload-magic`), invalid
metadata (`payload-meta`), wrong body length (`payload-length`), a shape
inconsistent with the declared buffer sizes (`payload-size`) or invalid
shader UTF-8 (`payload-utf8`).

## Resource hint and unhint records

```text
{"type":"resource_hint","hash":<hash>,"kind":"texture","format":<format>,
 "source_format":null|<format>,"width":<int>,"height":<int>,"mipmaps":<bool>,
 "payload_bytes":<int>,"variants":[...],"path":null|<string>,
 "cause":"create"|"warm"|"predicted"|"integrator","priority":<int>,"blocks":[]}
{"type":"resource_unhint","hash":<hash>,"blocks":[]}
```

A hint never carries a pending key. A hint describes a ready out-of-band texture with the same field
rules as an `ok` image entry. The hash, shape and overlapping variants
must agree if the texture is later named while the hint is active.
Textures with equal payloads can differ in these fields, so the host
unhints a hash before the records of a transaction that names a texture
disagreeing with its hint.
`path` is a nonempty source path only while the texture is pristine.
The hash remains the identity. Create and warm hints come from creation
and late preparation, respectively. Integrator hints come from
configured source paths. Predicted is reserved. Prefetch clients visit
lower nonnegative priority first and break ties in record order.

A hint pins its advertised payloads until unhint or disconnect. A
receiver may ignore hints. The host can unhint when content changes,
is freed or loses its budget. Duplicate active hints and unknown
unhints are errors. A hint is invalid for an inline-sized base payload.
Hints and unhint records can appear after the session and outside an
associated record sequence. The host sends them without delaying the
transaction and can replay active hints after the first full.

## Loading preview record

```text
{"type":"loading_preview","hash":<decoded image hash>,
 "region":null|[<x>,<y>,<w>,<h>],"width":<int>,"height":<int>,
 "blocks":[{"name":"rgba8","type":"u8","count":<width*height*4>}]}
```

The block is straight RGBA8, row-major from top left in the texture's
stored color space. The dimensions are positive and the longest side
fits the corresponding grant. A null region covers the full level
zero. A region is an in-bounds logical-pixel rectangle with nonnegative
coordinates and positive sizes. Its key covers the source rectangle
of a draw by flooring its ordered minima and ceiling its maxima,
clamped to the texture. A receiver maps texture UVs to the whole
preview or maps source coordinates relative to the region key.
Use a matching region preview first, then the whole preview, then the
receiver's own fallback. A preview establishes no proof of opacity.

The host sends previews only for out-of-band textures that are
currently named or hinted and only on a granted connection. It sends
one per key while the hash remains named or hinted, with up to 256
region previews per hash per connection. A later preview for the same
key replaces the earlier one. The receiver may release previews once
the hash is neither named nor hinted. Previews are advisory and do
not hold a transaction or payload.

## Item metadata record

```text
{"type":"item_meta","form":"full"|"delta","grant":<grant>|null,
 "strings_from":<int>,"strings":[<string>,...],"items":[<row>,...],"blocks":[]}
```

The grant is `{fields,groups,meta_keys}` in this order with the bounds
defined under [Hello](#hello). A live connection requests metadata using
the `item_meta` hello key. A file sink takes its requested fields, groups
and metadata keys from the host settings `GRC_ITEM_META_FILE`,
`GRC_ITEM_META_FILE_GROUPS` and `GRC_ITEM_META_FILE_KEYS`, respectively.
In both cases the host intersects the request with its `GRC_ITEM_META` policy.
A full record carries the resulting nonempty grant, starts `strings_from`
at zero and replaces the metadata state and string table. An initial full without metadata
represents a refusal. Once granted, each full transaction has a full
metadata record. A delta precedes a patch and has null grant.
Its `strings_from` equals the size of the existing table and `strings`
appends new entries. Indexes are zero-based into the resulting table.

Rows are strictly ordered by resolved item ID. A node-less item row is
`[id]`. For other rows, after the ID, provide one column per granted
field in order, then a group mask if groups were granted, then one
column per granted metadata key in order. Class, script, scene, path
and metadata values are string indexes or null. The group mask sets
bit `i` for membership in `groups[i]`. An instance ID is a positive
Godot ObjectID encoded as a decimal string of up to 20 digits, or null.
Mouse filter is null for a non-Control, or an integer in 0–6, with
low bits for stop (0), pass (1), ignore (2), and bit value 4 for a
scripted `_has_point` implementation. A delta can restamp an existing
row and replaces it in full. Remove rows when their items leave the
resolved state. A metadata record is immediately adjacent to its
transaction, which must contain every referenced item in resolved state.

The group name [`scenewire_background_root`](streaming-host.md#marking-a-decorative-background)
marks the root of a decorative subtree that a receiver may hold still. Receivers that offer
this switch request the name in `item_meta.groups` at hello, even when starting with the
switch off. Membership uses the ordinary group mask. A missing grant or mark leaves the
background live. Switching during play is local and sends no new request.

## Tween record

```text
{"type":"tween","seq":<int>,"frame":<int>,"t_us":<int>,
 "events":[...],"poses":[{"item":<id>,"kind":"node2d"|"control","f":<offset>},...],
 "blocks":[{"name":"tween_f32","type":"f32","count":<int>}]}

{"op":"begin","tween_id":<decimal string>,"item":<id>,"order":<int>,
 "begin_us":<int>,"end_us":<int>,"steps":[<node step>,...]}
{"op":"begin","tween_id":<decimal string>,"material":<id>,"order":<int>,
 "begin_us":<int>,"end_us":<int>,"steps":[<material step>,...]}
{"op":"cancel","tween_id":<decimal string>}

node step:     property, start_us, duration_us, trans, ease, from, to
material step: param, type, component, start_us, duration_us, trans, ease, from, to
```

A tween ID is a canonical signed 64-bit decimal string. Order is a
positive host announcement ordinal. Times are nonnegative integer
microseconds in the transaction capture clock. For both begin schemas,
require `0 <= begin_us <= t_us` of the associated record. For each step,
`begin_us + start_us + duration_us` must be at most 2⁵³ − 1. A violation
of either bound is a `tween-time` error. Steps are in call order and nonempty.
End time is begin plus the maximum of step start plus
duration. A zero duration writes its target immediately at its start.
`trans` is 0–11 in order linear, sine, quint, quart, quad, expo, elastic,
cubic, circ, bounce, back and spring. `ease` is 0–3 in order in, out,
in-out and out-in. `from` is an offset or null for a sampled start.
`to` is an offset.

Node properties are `position`, `rotation` (radians), `scale`,
`skew` (radians, Node2D only), `modulate` and `self_modulate`.
Position and scale accept `:x` and `:y`, and colors accept
`:r`, `:g`, `:b`, `:a`. Whole properties use two floats for
vectors, four for colors and one for scalars. Material `param`
is a bare shader identifier. `type` is `float`, `vector2`,
`vector3`, `vector4` or `color` and must match a resolved explicit
material parameter on a supported canvas shader. `component` is null for
the whole value or the zero-based index of one component of a nonscalar type.
Each material endpoint uses one float for a component or the full arity for
a whole value. An item begin requires a pose for the target. Materials take
their baselines from the associated transaction's resolved parameter table,
including unchanged materials carried from the base.

The single lossless block contains node step endpoints first in event
and step order, then poses in ascending item ID, then material
endpoints in event and step order. Each step appends explicit `from`
before `to`. Offsets are consecutive and all floats finite.
Each pose is 16 floats at `f`: position xy, rotation, scale xy,
skew, pivot offset xy, modulate RGBA, self-modulate RGBA.
Node2D uses zero pivot and Control uses zero skew. With no floats the
block array is empty. Omit a record if both events and poses are empty.

Apply events when their associated state is drawable. Preserve the host's
event order across credit stalls and snapshot coalescing. A granted
connection participates in tweens announced after its grant. Existing
active tweens are omitted from late-join and resync full records.
Carry poses while a node tween can own components, including the
transaction that releases the final claim. Higher order takes priority
on overlapping components, then higher begin time. A live tween ID
cannot be reused until it retires. Removal of a target retires its
playback. Cancellation and resync clear applicable playback. Interpolate
in presentation state and preserve easing overshoot. A material claim
identifies the material ID, parameter name and scalar component. All items
using that material see the same override. The host cancels a material tween
if the shader changes or a claimed parameter loses its compatible baseline.
Until the cancel arrives, a receiver uses host values for unavailable or
incompatible parameters. Ordinary updates to a compatible parameter supply
the value to use when the claim ends.

Anchor the animation clock to the most recently drawn host timestamp
plus elapsed local monotonic time since that draw. Re-anchor on each
newly drawn transaction. Keep evaluated tween time monotonic per
tween and clamp elapsed time before the begin to zero. A null
`from` samples the displayed value at step start. Pause prediction
of intermediate draws while the next accepted picture waits to draw.

## Flip-book record

```text
{"type":"flipbook","seq":<int>,"frame":<int>,"t_us":<int>,
 "events":[...],"blocks":[]}
{"op":"begin","flipbook_id":<decimal string>,"item":<id>,"command":<int>,
 "begin_us":<int>,"fps":<number>,"loop":<bool>,
 "frames":[[<texture id>,<sx>,<sy>,<sw>,<sh>,<dx>,<dy>,<dw>,<dh>],...]}
{"op":"cancel","flipbook_id":<decimal string>}
```

The ID is a canonical signed 64-bit decimal string. An ID can belong
to only one item at a time. `command` is a zero-based index into the
full command list, including unsupported entries. It must select
`add_texture_rect` or `add_texture_rect_region`. Require
`0 <= begin_us <= t_us` of the associated record. A begin time after
`t_us` is a `flipbook-time` error. FPS is positive, finite
and at most 120. Omit the record when it has no events. The frames array has 1–64 rows and
names resolved textures. Rectangle components must fit finite binary32. Write `fps` and each
rectangle component using the ECMAScript number spelling defined in the metadata rules.
Width and height are positive. Source rectangles use logical
texture pixels and destination rectangles use the draw's coordinate space.

Apply the events in order with the associated picture. A begin replaces
the item's current flip-book. An unknown cancel has no effect. Removal
or a changed item command list retires the old book before the
transaction's new events bind. Full transactions on granted connections
replay live books at their original begin time. Preserve pending event
order across coalescing. Clear old playback on disconnect, disarm,
session replacement or resync.

Use the drawn host time mapping described for tweens. For N frames,
compute `n = floor(max(0, t - begin_us) * fps / 1000000)`. A loop uses
`n mod N`, and a non-looping book holds frame `min(n,N-1)`. Substitute
texture and rectangles while preserving the draw's modulate and flags,
including flips. If a selected payload is unavailable, draw the
captured command without holding the transaction for that payload. Keep frame
textures named while the book is live.
The captured command, predictor history and record hashes are
independent of playback.

### Input echo

Input echo measures the delay from a player's own tap to the picture showing its effect.
It is an optional live feature, enabled only while the player's statistics surface is visible.
It does not change the input protocol or transaction credit. The examples below have matching
vectors in [input-echo-vectors.json](input-echo-vectors.json).

**Negotiation.** The product's stream descriptor may include the boolean `inputEcho`.
Only an explicit `true` advertises host support. Omission and `false` leave the feature
unavailable, and a non-boolean value is invalid. A receiver that sees `inputEcho: true`
requests `"input_echo":true` in its hello. The host accepts the literal `true` only and
echoes it in the session grant, before any preview or flip-book grants. Without the grant,
the receiver reports Input unavailable.

**Activation.** After a granted session, send this upstream control when opening the
statistics surface:

```json
{"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":1}
```

The `stream_id` is the viewer connection's session stream ID, 32 lowercase hex characters.
The control belongs to that authorized connection. Each opening uses a fresh positive
`run` unique within that stream. Closing the surface sends:

```json
{"type":"input_echo","stream_id":"0123456789abcdef0123456789abcdef","run":0}
```

The host frees the viewer's echo state on run 0, disconnect or session replacement.
A new positive run replaces the previous run. For each activated positive run the host
sends a one-time standalone zero-block ready record on that connection:

```json
{"type":"input_echo_ready","stream_id":"0123456789abcdef0123456789abcdef","run":1,"blocks":[]}
```

Ready uses the normal live record framing and consumes no credit. It may appear between
transactions, outside the associated record sequence. A receiver may mint tags only after
the ready record for its current stream and run. It discards ready and echo state for an
inactive run. Run 0 or an absent grant means no echo state allocation and no echo bytes
added to frames.

**Tagging and delivery.** The receiver mints a tag on demand, without changing the existing
tap signal or callback arguments:

```json
{"stream_id":"0123456789abcdef0123456789abcdef","run":1,"seq":3}
```

All run and sequence numbers are JSON integers in 0–2⁵³ − 1. Tag sequences are positive,
unique and increasing within a run. Native `RsLiveClient.take_tap_echo()` uses the timestamp
of the tap the existing `tapped` signal just emitted. Browser `nextTapEcho(tapMs?, sendMs?)`
mints synchronously from its cached ready `{streamId, run}`. The caller supplies the time
of its tap and optionally the send time, in the receiver's monotonic milliseconds. Both
methods return null without a grant, a matching ready record or with run 0.

The game's own input path carries the tag. On successful game-thread delivery it calls
`RenderStreamCapture.mark_input_applied(info: Dictionary)` with the tag and a boolean
`verified`:

```json
{"stream_id":"0123456789abcdef0123456789abcdef","run":1,"seq":3,"verified":true}
```

Set `verified` to true only when the game also marked the visual state showing the tap's
effect before capture. Plain input delivery uses false. The host checks the tag against
its active viewer stream and run, ignores unknown or stale tags, and freezes the delivered
IDs with the next snapshot. A captured snapshot cannot gain IDs from later deliveries.

**Associated record.** For a viewer with an active run, emit at most one `input_echo` record
before the associated flip-book, tween, metadata and transaction records:

```json
{"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[1,3],"verified_ids":[3],"blocks":[]}
```

The keys are ordered as shown. `seq_txn` and `frame` must equal the associated transaction's
`seq` and `frame`. The positive `run` identifies the viewer's echo run. `ids` lists distinct
positive delivered tag sequences (including verified deliveries), excluding refused gaps.
`verified_ids` is a distinct subset of `ids` and may be empty. Omit the record if there are
no IDs. Both arrays have at most 64 IDs. The host repeats unacknowledged IDs on eligible
snapshots until an applied acknowledgement covers a transaction carrying those IDs, retaining
at most 64 IDs for at most 5 seconds. This per-viewer zero-block record uses normal live
framing, adds no transaction credit and preserves the shared transaction bytes sent to other
viewers.

The receiver associates the IDs with the transaction, retaining the local tap time until its
picture is presented. It measures elapsed time on its own monotonic clock and reports
`basis: "presented"` for a verified ID and `basis: "estimate"` for a delivery-only ID.
Report each matching tag once, using the first presented picture that carries its effect
(or delivery estimate). Discard unaccepted associated records on transport recovery as
with other transaction auxiliaries. A receiver retains at most a few seconds of measurements
in memory and clears them when the surface closes.

### Associated record order

After any resource records for a transaction, send at most one
`input_echo`, then at most one `flipbook`, then at most one `tween`, then at most one `item_meta`,
then the transaction. Omit optional records without applicable
data. No record may intervene within this sequence. A tween or
flip-book record requires its grant and must match the transaction's
`seq`, `frame` and `t_us`. Buffer its events with that transaction.
Auxiliary records use the same live framing as resources and consume
no transaction credit.

## End record

```text
{"type":"end","transactions":<int>,"reason":"shutdown"|"disarm",
 "stats":{"bytes_total":<int>,"encode_ns_total":<int>,"snapshot_ns_total":<int>,
          "diff_ns_total":<int>,"max_record_bytes":<int>,"full_transactions":<int>,
          "patch_transactions":<int>,"resource_records":<int>,"resource_bytes":<int>},
 "blocks":[]}
```

Counters are nonnegative. `bytes_total` covers magic and every preceding
record. `max_record_bytes` is the largest preceding record size including
its length prefix. Transaction counters count only transactions.
Resource counters count resource records and the sum of their payload
lengths, including retransmitted records. Auxiliary records contribute
to record sizes but never to those transaction or resource counts.
The receiver checks `transactions` against the number of decoded transactions
plus the sequence numbers skipped during transport recovery. After a gap, the
receiver may skip comparing the `stats` values with its observed totals and
maximum record size, including the check that full and patch counts sum to
`transactions`.

## Feature controls

| Feature | Control | Host grant or declaration |
| --- | --- | --- |
| Prediction | Always on | Every transaction carries `predict_check` and three packed blocks, plus the packed skeleton block when present. |
| Credit window | Hello key `credit_window` in 1–8 | Grant in `publication.credit_window`, capped by `GRC_LIVE_CREDIT_WINDOW_MAX` (default 8). |
| Resource hints | Host setting `GRC_RESOURCE_HINTS`, default `on` | `on` sends eligible create and warm hints. `off` suppresses hints. `integrator` uses `GRC_RESOURCE_HINT_PATHS`. |
| Viewport surfaces | Host setting `GRC_VIEWPORTS`, default `on` | Session `viewports` declares `on`, `off` or `unavailable`. With the setting on, missing viewport hooks yield `unavailable`. |
| Direct ASTC | Host setting `GRC_TEXTURE_DELIVERY=astc` and hello `texture_encodings` and `gpu_formats` both listing `astc` | Session `resources.texture_delivery` declares mode `astc` and encoder `astcenc-5.3.0`. File sinks in this mode also declare ASTC. |
| Opacity maps | Host setting `GRC_OPACITY_MAPS`, default `off` | Optional `opacity` reference on a block, UASTC, or ASTC variant, with the applicable proof scope. |
| Dynamic meshes | Host settings `GRC_MESH_DYNAMIC`, `GRC_MESH_DYNAMIC_FRAMES` and `GRC_MESH_DYNAMIC_MAX_BYTES` | Session `resources.mesh_dynamic` declares the policy. |
| Texture size overrides | Always on | The host captures the logical size override as `size_override` on an `ok` image when its logical and physical sizes differ. |
| Client and material tweens | Hello key `client_tweens` | Session echoes the grant and both begin schemas are legal. |
| Loading previews | Hello key `loading_previews` | Session echoes the granted page and region sizes. |
| Input echo | Descriptor `inputEcho: true`, hello key `input_echo` and a positive upstream run while statistics are visible. | Session echoes the grant. |
| Flip-books | Hello key `client_flipbooks` | Session echoes the grant. |
| Canvas 2D | Hello key `canvas2d` | Session `canvas2d` states the grant and the host's mipmap sampling. |
| Live coding | Hello key `live_coding` | The host grants coding under `GRC_LIVE_CODING`. The first binary message distinguishes identity from zstd. The transaction envelope's `base_seq` signals prefix use. |
| Item metadata | Hello key `item_meta` for live connections. Host settings `GRC_ITEM_META_FILE`, `GRC_ITEM_META_FILE_GROUPS` and `GRC_ITEM_META_FILE_KEYS` for file sinks. | A full `item_meta` record carries the intersection of the request and `GRC_ITEM_META` policy. All six field names are legal. |

## Limits and validation

Lengths in record framing are u32. Check length arithmetic and offsets
before reading or allocating. A decoder must validate the type, field
order and block expectations before interpreting their contents.
Stream IDs, hashes and predictor checks use lowercase hexadecimal.
Record and resource lengths, element counts and numeric offsets are
nonnegative. Stream object IDs are positive u32 values, with root viewport ID 0 reserved
for viewport parent references.

The receiver's inbound limit and the host message cap bound live
messages before any live coding. The session caps individual resource
payloads and declares the inline threshold. The expanded limit for each
predicted block is 256 MiB. The granted credit window bounds outstanding
transactions. WebTransport has independent stream and batch limits as
specified under [Transport](#webtransport). Apply the per-record
shape limits before allocating texture previews, variant bodies,
emitter arrays or animation tracks.
