# render-stream native receiver

A Godot 4.5.1 project whose only input is a render-stream byte stream: a recording file (file
mode) or one live connection to a capture host (live mode), plus the texture, mesh and shader
payloads the stream names (inline resource records, a content-addressed cache directory, the
capture's store directory, or HTTP GETs on the host). It replays the stream onto its own
`RenderingServer` and writes `applied.json`. It has no autoload and no file from `fixtures/`. The
bytes are the specs under [`../protocol/`](../protocol/); the receiver speaks `render-stream/6`
through `/19` (live: the subprotocol it offers; file mode: whatever magic the recording carries).

Decoding, validation, resolution and the apply itself run in the shared Rust core (`../rs-core`,
through `../rs-core-capi`), loaded as a GDExtension adapter from `ext/`. The GDScript in this
project does configuration, I/O, the live client, evidence and shots.

The same project exports to the web (preset `Web (rust core)`); see "Web export" below.

## Files

| File                                      | Role                                                                                                                                                                                                                                             |
| ----------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `project.godot`                           | 640×360, stretch disabled, `gl_compatibility`, typed-GDScript warnings as errors. `default_clear_color` is magenta on purpose: the session's clear colour must replace it.                                                                       |
| `main.tscn`, `receiver.gd`                | Orchestration: environment, framing, session and viewport checks, one record per frame, state dumps, shots, `applied.json`, exit code; in live mode the connection, acks and shot windows. `receiver.gd`'s header lists every variable it reads. |
| `rs_config.gd`                            | Every `RS_RECEIVER_*` read: the environment first, then `--rs-env=NAME=VALUE` arguments after `--` (the web export's only source).                                                                                                               |
| `rs_live_client.gd`                       | The WebSocket client: the hello, ack and resync encoders, the host error parser, the bearer header.                                                                                                                                              |
| `rs_wire.gd`                              | Record framing (`split_records`) and small shared helpers.                                                                                                                                                                                       |
| `rs_resource_cache.gd`                    | Verified payloads in memory, the content-addressed cache directory and the store as file-mode origin, with optional byte budgets.                                                                                                                |
| `rs_resource_fetcher.gd`                  | Live payload GETs on the host's HTTP port (one keep-alive client, per-GET timeout); on the web, the browser's `fetch()`.                                                                                                                         |
| `rs_rust_applier.gd`                      | Marshals records into the core and its stats out; the core applies resolved state as `RenderingServer` calls.                                                                                                                                    |
| `rs_shader_payload.gd`                    | GRP1 decode for the operator-local shader library.                                                                                                                                                                                               |
| `rs_io.gd`, `rs_perf.gd`, `rs_row_log.gd` | Web-export source staging and evidence upload; perf instrumentation; row logs.                                                                                                                                                                   |
| `ext/`                                    | The adapter: `rs_core_ext.cpp` (C++ over the raw `gdextension_interface.h`, no godot-cpp), `rs_core_capi.h`, `rs_core.gdextension`, and a `.gdignore` so the editor never registers it. Built into the ignored `ext/build/`.                     |
| `export_presets.cfg`, `web/shell.html`    | The web export's preset and HTML shell.                                                                                                                                                                                                          |
| `tests/`                                  | `receiver_selftest.gd` (every script compiles; golden recordings frame as listed; framing errors fail with their code), `ws_selftest.gd` and `http_selftest.gd` (interop with the capture's `rs_ws` echo server).                                |

## Build

```bash
# One editor import (writes the ignored .godot/ cache the release template needs):
mise exec -- godot --headless --path render-stream/receiver --import
# The core adapter, once per checkout and after core changes:
render-stream/scripts/build-rs-core-ext.sh
# Self-test (prints "[receiver-selftest] ok (<n> checks)", exits 0):
mise exec -- godot --headless --path render-stream/receiver --script res://tests/receiver_selftest.gd
# HTTP response framing, with a local relay-shaped stub (no capture host):
mise exec -- godot --headless --path render-stream/receiver --script res://tests/fetcher_close_selftest.gd
```

Every native launch loads `ext/rs_core.gdextension`. Without the adapter build every run fails with
"`RS_RECEIVER_CORE=rust, but the adapter is unavailable`". `RS_SELFTEST_GOLDEN_DIR` overrides the
self-test's golden directory (default `../protocol/golden-2`; the later golden directories are its
siblings).

## Run: file mode

```bash
RS_RECEIVER_RECORDING=/abs/recording.rs2 RS_RECEIVER_OUT=/abs/leg/applied.json \
RS_RECEIVER_CACHE_DIR=/abs/leg/cache RS_RECEIVER_STORE_DIR=/abs/capture/store \
RS_RECEIVER_SHOT_SEQS=1,2 RS_RECEIVER_STATE_SEQS=1,2 \
  <godot 4.5.1 binary or release template> --path render-stream/receiver
```

Rendered runs belong in a private `gamescope --backend headless` (`../scripts/lib/gamescope.sh`),
not a desktop display. Under `--headless` a requested shot is replay-failure `shot-unavailable`;
state dumps work headless. For a half presentation, run with `--resolution 960x540` in a 960x540
gamescope.

| Variable                 | Meaning                                                                                                             |
| ------------------------ | ------------------------------------------------------------------------------------------------------------------- |
| `RS_RECEIVER_MODE`       | `file` (default) or `live`; anything else is a usage error.                                                         |
| `RS_RECEIVER_RECORDING`  | Absolute recording path. Unreadable: replay-failure `recording-unreadable`.                                         |
| `RS_RECEIVER_OUT`        | Absolute `applied.json` path. Shots go to `<dir>/shots/seq-<seq>.png`, state dumps to `<dir>/state/seq-<seq>.json`. |
| `RS_RECEIVER_SHOT_SEQS`  | Optional CSV of transaction seqs to shoot after `frame_post_draw`.                                                  |
| `RS_RECEIVER_STATE_SEQS` | Optional CSV of seqs whose resolved state is dumped after apply, in the spec's resolved `state` form.               |

## Resources (both modes)

| Variable                                                            | Meaning                                                                                                                                                                                  |
| ------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `RS_RECEIVER_CACHE_DIR`                                             | Absolute content-addressed cache (`sha256/<hash>.grt` textures, `.grm` mesh surfaces, `.grp` shader code). Required unless delivery is inline.                                           |
| `RS_RECEIVER_CACHE_MODE`                                            | `fresh` (default: the directory must be absent or empty, else `cache-not-fresh`) or `warm` (it must exist).                                                                              |
| `RS_RECEIVER_STORE_DIR`                                             | File mode: the capture's store, the origin for `fetch: "directory"`.                                                                                                                     |
| `RS_RECEIVER_SHADER_LIBRARY`                                        | Operator-local library (`sha256/<hash>.grp`) for shaders the host withholds. Without it a withheld shader is skipped and reported `shader-withheld`. Never fetched, never cached.        |
| `RS_RECEIVER_MEMORY_BUDGET_BYTES`, `RS_RECEIVER_CACHE_BUDGET_BYTES` | LRU byte budgets for in-memory payloads and the cache directory (default unlimited). A payload the current state still needs is never evicted.                                           |
| `RS_RECEIVER_FETCH_TIMEOUT_MS`                                      | A GET not complete after this long is `resource-unavailable` (default 10000).                                                                                                            |
| `RS_RECEIVER_FETCH_DELAY_MS`                                        | Injected delay before each fetch (default 0).                                                                                                                                            |
| `RS_RECEIVER_ACCEPT_ENCODING`                                       | `Accept-Encoding` on native payload GETs: `auto` (default, `zstd, gzip`), `zstd`, `gzip`, `off`. Bodies are verified after decoding.                                                     |
| `RS_RECEIVER_TEXTURE_ENCODINGS`                                     | `/9` delivery preference (default `block,uastc,decoded`): each texture takes the first listed encoding the entry offers; `block` only for a GPU-supported family, `decoded` always last. |
| `RS_RECEIVER_GPU_FORMAT_MASK`                                       | Comma-separated families (`s3tc`, `bptc`, `rgtc`, `etc2`, `astc`) to leave out of the advertised GPU formats.                                                                            |
| `RS_RECEIVER_VARIANT_POLICY`                                        | `keep` (default) or `upgrade`: whether a better variant that appears later is refetched.                                                                                                 |
| `RS_RECEIVER_CORE`, `RS_RECEIVER_CORE_EXT`                          | `rust` (the only core) and the adapter's `.gdextension` (default `res://ext/rs_core.gdextension`).                                                                                       |

`RsResourceCache.entries()` and `bytes()` return maintained payload-file totals in constant time,
with no filesystem I/O. A warm open scans once (one size read per payload); writes, replacements
and evictions update the totals. The receiver owns its cache directory while it is open.

## Run: live mode

```bash
RS_RECEIVER_MODE=live RS_RECEIVER_URL=ws://127.0.0.1:<port>/render-stream \
RS_RECEIVER_OUT=/abs/leg/applied.json RS_RECEIVER_SHOT_WINDOWS=0:307-359,1:367-419 \
  <template> --max-fps 60 --path render-stream/receiver
```

| Variable                                                     | Meaning                                                                                                                                                                                |
| ------------------------------------------------------------ | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `RS_RECEIVER_URL`                                            | Required. Loopback only (`ws://127.0.0.1:<port>/…`, `ws://[::1]:<port>/…`); `RS_RECEIVER_ALLOW_LAN=1` also allows an IPv4 LAN address. The port is in the host's `evidence/live.json`. |
| `RS_RECEIVER_PROTOCOL`                                       | The version offered: `6` (native default) … `13`, or `15` (native only); `7` is the web default.                                                                                       |
| `RS_RECEIVER_CREDIT_WINDOW`                                  | `2` (default) or `1`, from `/7` on; the host grants at most its own maximum.                                                                                                           |
| `RS_RECEIVER_LIVE_CODING`                                    | `/11`–`/13`: unset offers `zstd-base,zstd`; `zstd` or `off`.                                                                                                                           |
| `RS_RECEIVER_TOKEN_FILE`                                     | File holding the bearer token, sent on the upgrade and every GET (`RS_RECEIVER_TOKEN` on the web).                                                                                     |
| `RS_RECEIVER_MANIFEST_SHA256`                                | 64 hex: the hello's feature-manifest digest (from `/7`).                                                                                                                               |
| `RS_RECEIVER_SHOT_WINDOWS`                                   | CSV of `<step>:<from>-<to>` host-frame windows; the first applied transaction inside each is shot and dumped.                                                                          |
| `RS_RECEIVER_SHOT_FINAL`                                     | `1`: after the end record, draw and shoot the last state once more (`shots/final.png`).                                                                                                |
| `RS_RECEIVER_RECEIVED_OUT`, `RS_RECEIVER_RECEIVED_MAX_BYTES` | Where the received bytes are mirrored (default `<dir>/received.rs2`) and an optional cap.                                                                                              |
| `RS_RECEIVER_INBOUND_BYTES`                                  | `WebSocketPeer.inbound_buffer_size`, announced in the hello (default 16777216).                                                                                                        |
| `RS_RECEIVER_CREDIT_STAGE`                                   | `submitted` (default) or `applied`; forced to `applied` headless.                                                                                                                      |
| `RS_RECEIVER_CONNECT_TIMEOUT`                                | Milliseconds to reach the open state (default 10000; `live-connect-failed`).                                                                                                           |
| `RS_RECEIVER_LATE_POLL`                                      | `1`: read, fetch and apply in `frame_pre_draw` instead of `_process` (rendered only).                                                                                                  |
| `RS_RECEIVER_STALL`                                          | `<step>:<ms>`: block the main loop after that step's shot, before its `submitted` ack.                                                                                                 |
| `RS_RECEIVER_RECONNECT`                                      | `<step>`: after that step's shot and ack, close, dispose and connect again as a fresh session.                                                                                         |
| `RS_RECEIVER_RECONNECT_MEMORY`                               | `drop` (default) or `keep`: whether verified in-memory payloads survive a reconnect.                                                                                                   |
| `RS_RECEIVER_RECONNECT_ON_LOSS`                              | `1`: a connection lost without an end record reconnects (at most 3 times) instead of failing `live-disconnected`.                                                                      |
| `RS_RECEIVER_RESYNC`                                         | `<step>`: refuse the first transaction in that window, send `resync`, ignore patches until a full transaction.                                                                         |

The file-mode variables are usage errors in live mode, and so is a stall, reconnect or resync step
without a shot window. On open the receiver sends `hello`. Each binary message is appended to the
received file, framed (the first carries the magic and session, every later one exactly one record,
else `live-framing`), decoded, accepted and acked `received`. The newest accepted transaction is
applied, at most one per frame, and acked `applied`; at the next `frame_post_draw` a due shot is
taken and `submitted` is sent. After the end record the receiver closes with 1000 itself (Godot's
`WebSocketPeer` drops a message that arrives with the peer's close frame, so the host waits for the
receiver's close), writes `applied.json` and exits 0. A close without an end record is
`live-disconnected`; a host close with 1002, 1008 or 1009 is `host-error` with the host's reason. A
reconnect writes `received-2.rs2`, a second `streams[]` entry and `shots/stream-2-seq-<n>.png`.

## Diagnostics and evidence

| Variable                                           | Meaning                                                                                                                                                                                                                                                                         |
| -------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `RS_RECEIVER_LOG`                                  | `full` (default) or `summary` (drops the per-transaction arrays from `applied.json`).                                                                                                                                                                                           |
| `RS_RECEIVER_DIGEST`                               | `inline` or `none`. Defaults to `none` only for native `summary` runs with no state seqs or shot windows; otherwise `inline` (deferred in web file replay). `none` empties `record_sha256` and skips per-transaction w11/dynamic evidence.                                      |
| `RS_RECEIVER_PERF_OUT`, `RS_RECEIVER_PERF_SAMPLES` | An absolute `perf.json` path (off when unset); `1` adds per-transaction timings (file mode). Exit writes have `final: true`; live snapshots have `final: false`.                                                                                                                |
| `RS_RECEIVER_PERF_FLUSH_MS`                        | Live perf snapshot interval in integer milliseconds (default 10000 with `RS_RECEIVER_PERF_OUT`, otherwise 0). 0 disables periodic snapshots. Pause and close notifications still flush.                                                                                         |
| `RS_RECEIVER_QUIT_AFTER_S`                         | Live session duration in integer seconds after the first successfully applied transaction, excluding join and initial fetch time. Unset or 0 never ends the session automatically. Reconnects do not restart it. Normal exit writes `applied.json` and perf with `final: true`. |
| `RS_RECEIVER_RSS_EVERY`                            | File mode: one memory line every N applied transactions.                                                                                                                                                                                                                        |
| `RS_RECEIVER_FETCH_TRACE`                          | `1`: opt-in native HTTP response framing diagnostics (code, length, transfer/content encoding, bytes, status, poll error, elapsed milliseconds); request headers and credentials are omitted.                                                                                   |
| `RS_RECEIVER_TRANSCODE_LOG`                        | `1`: hash each KTX2 transcode's uploaded blocks into the report.                                                                                                                                                                                                                |
| `RS_RECEIVER_BUILD_SHA256`                         | Recorded in `applied.json`'s `receiver` block.                                                                                                                                                                                                                                  |
| `RS_RECEIVER_SABOTAGE`                             | Test-only faults (`reupload`, `ignore-cache`, `ignore-clip`, `ignore-material`, `stale-texture`, `ignore-presentation`, …; the full list is in `receiver.gd`). Each exists only to make a named check fail.                                                                     |

**Exit codes.** `0` ok; `3` replay-failure (`applied.json` written); `2` usage error (a missing or
relative `RS_RECEIVER_OUT`, a malformed seq list, an unknown mode, a malformed live variable), with
nothing written. Every output line starts with `[receiver]`.

Perf writes use `<RS_RECEIVER_PERF_OUT>.tmp` followed by a same-directory rename over the previous
file, so readers see complete JSON. A killed process leaves the latest completed snapshot; its
`final: false` means the session may have continued after that snapshot. Notification flushes are
best effort; a force-stop need not deliver a notification.

Instrumentation selftests (headless, no capture host required):

```bash
mise exec -- godot --headless --path render-stream/receiver --script res://tests/cache_counters_selftest.gd
mise exec -- godot --headless --path render-stream/receiver --script res://tests/perf_flush_selftest.gd
mise exec -- godot --headless --path render-stream/receiver --script res://tests/live_quit_selftest.gd
```

Set `RS_RECEIVER_RID_LEDGER=1` before creating a receiver to track executor CanvasTexture RIDs.
After dispose frees its RIDs, `ct-ledger` reports creation/free counts, live RIDs (up to 32, with
handle and apply count), texture slot overwrites, and replace calls targeting a CanvasTexture.
The setting is read once per instance; disabled instances keep no ledger and print no line.
Run `bash render-stream/receiver/tests/run-ct-ledger-test.sh` for the Godot-free
missing-free/overwrite/replace diagnostic test. To check actual teardown with the ledger enabled:

```bash
RS_RECEIVER_RID_LEDGER=1 bash render-stream/receiver/tests/run-teardown-selftest.sh "$PWD/.local/teardown-ct"
```

## `applied.json`

Schema `render-stream-receiver-applied/<n>`. Top level: `status`, `mode`, `recording`, `streams[]`
(per connection: `stream_id`, `connection`, `closed_by`, `close_code`), `viewport` (size, presentation
size, window size, oversampling and their checks), `receiver` (`kind`, `core`, `protocol`,
`credit_window`, `build_sha256`, `manifest_sha256`), `transactions[]` (per applied transaction: seq,
stream, encoding, `received_us`/`applied_us`/`submitted_us`, `skipped`, and a `resources` block of
fetch, cache, upload, mesh, shader, material and canvas counters), `shots[]`, `shots_missed`,
`fetches[]`, `uploads[]`, `mesh_uploads[]`, `resources_summary`, `cache`, `unsupported` (entries
the stream or the receiver typed, reported once where they first appear) and `live` (URL, credit
stage, buffer size, acks, and the stall, reconnect and resync records). State dumps are the core's
resolved state in `scripts/lib/render-stream-2.ts`'s form, so they compare with the capture's.

## Apply rules

- **Order.** The whole file is framed first; a framing error fails with `seq: null` before any
  `RenderingServer` call. The session is decoded and validated, the viewport checked, the session
  applied in `_ready` (clear colour, canvas 1 to the root viewport's canvas, its transform), then one
  record per frame. Within a transaction: textures, meshes, shaders, materials, canvases, items,
  canvas 1.
- **Presentation.** A session with a stretch makes the root window adopt it before any item exists.
  A rendered receiver then requires the window size to equal `presentation_size`
  (`presentation-mismatch`), the root oversampling to equal `font_oversampling`
  (`oversampling-mismatch`) and the visible rect to equal `logical_size` (`viewport-mismatch`).
  Headless, the root is 64×64 (`SceneTree`'s minimum size) and these checks are skipped.
- **Canvases.** Each non-root canvas gets its own `canvas_create`, attached, stacked, transformed and
  modulated only on change; canvas 1 is the viewport's own canvas.
- **Textures and meshes.** Before a transaction applies, every payload its resolved state names that
  is not resident with that hash is taken from memory, the cache, or a fetch, verified and decoded.
  A resident texture is updated in place (`texture_2d_update`, or `texture_replace`), so its RID
  never changes. A mesh payload change with the same layout is a per-buffer region update; a layout
  change rebuilds the mesh. Freed or unsupported resources draw as the engine's invalid texture or
  are skipped, and are recorded.
- **Shaders and materials.** A shader's code goes to `shader_set_code` exactly as its verified GRP1
  payload carries it (never through a `Shader` resource, which would preprocess it again). A
  material is `material_create`, `material_set_shader` and one `material_set_param` per changed
  parameter, rebuilt as the exact Variant type. Residency is lazy: only what items name. A shader
  compile error is the engine's own `SHADER ERROR` print.
- **Items.** Free vanished, create new, parent pass, order pass, setters only for new items or
  changed values (floats compared as float32), content rebuild only on a `content_version` change.
  A full and a patch encoding of the same frames cost the same calls; an unchanged transaction
  costs none.
- **Missing seqs.** A requested shot or dump whose seq never appears is `shot-unavailable` /
  `state-unavailable` at the end record.
- **Teardown.** `dispose()` frees every RID the core created (`[receiver] disposed: N RIDs freed`).

## Web export

Export only through `../scripts/build-web-receiver.sh --core rust` (after
`../scripts/build-rs-core-web.sh`), which pins the editor and the web template by sha256 and stages
`ext/` with the side module. In the browser, configuration comes from the page (`?env=` on the
shell URL becomes `--rs-env` arguments; the token comes from the URL fragment). Sources
(`RS_RECEIVER_RECORDING`, `RS_RECEIVER_STORE_DIR`, `RS_RECEIVER_SHADER_LIBRARY`) are same-origin URL
paths on the serving harness (`RS_RECEIVER_PAGE_ORIGIN`); in file mode the store is fetched per
transaction as needed (`RS_RECEIVER_WEB_STORE=lazy`, the default) or staged up front (`staged`). Every file written under
`RS_RECEIVER_OUT`'s directory is PUT to `RS_RECEIVER_EVIDENCE_URL` before the page exits.
`RS_RECEIVER_CACHE_DIR` is refused on the web (the browser's HTTP cache is the cache).
`RS_RECEIVER_WEB_FETCH` is `fetch` (default) or `httpclient` (Godot's web `HTTPClient`).

## Descriptor-driven native view

A client pack can use the same receiver scene with a descriptor instead of `RS_RECEIVER_URL`.
Keep the existing evidence and cache configuration (`RS_RECEIVER_OUT` and, for HTTP resources,
`RS_RECEIVER_CACHE_DIR`). Configure the client before adding the receiver to the scene tree:

```gdscript
var view: Node = preload("res://main.tscn").instantiate()
var client: RsLiveClient = view.call("live_client")
client.origin = "https://example.test/"
client.tapped.connect(_on_tapped)
var error: Error = client.connect_descriptor(descriptor)
if error == OK:
    add_child(view)
else:
    view.free()
```

`connect_descriptor(d: Dictionary) -> Error` takes `{url, resourceBase, token, protocol,
presentation: [width, height]}`. Set `origin` first to resolve host-relative URLs. `token` is
`null` or 64 lowercase hex digits; `protocol` is 16 through 19. `presentation` is optional and
defaults to 640×360. The shared Rust helpers validate and resolve the descriptor, construct the
hello and encode acknowledgements. The view supplies its actual credit stage and buffer size
before the first poll, uses the existing window of 2, and never requests `client_tweens`.
Descriptor URLs use a strict subset: an HTTP(S) `origin` with an ASCII hostname, IPv4 or
bracketed IPv6; an absolute WS(S) socket URL or a host-relative `/path`; and an absolute HTTP(S),
host-relative or empty `resourceBase`. Queries, fragments, dot segments, percent escapes,
userinfo, non-ASCII hosts, other schemes and protocol-relative `//host` addresses are refused
with distinct error codes. Page-relative paths and origins with a non-root path are also refused.

`RS_RECEIVER_CREDIT_WINDOW` accepts 1 through 8 on /18 and /19, and 1 or 2 below /18.

The socket offers exactly the descriptor's version. Native Godot sends no Origin header. The
token goes in the hello and in `Authorization: Bearer` on resource GETs; it is never logged.
Resources use `resourceBase + session.resources.http_path + sha256`, with the resource origin
independent of the socket origin. Native resource bases are HTTP(S) origins or path prefixes
without query strings or fragments. HTTPS uses Godot's normal certificate validation. Textures
are requested as `decoded`, GPU formats as `none`. Viewport/proxy texture samples are currently
counted as unsupported and skipped by the native planner; announced tweens are validated and
accepted without evaluation.

The view forwards touch releases and real left mouse releases (ignoring mouse events emulated from touches) to
`tapped(screen_pos: Vector2, item: int, game_pos: Vector2)` on its live client. Positions are
host presentation pixels (the view maps localized input through the session's host final transform,
independent of the receiver window's size),
and `game_pos` comes from `RsCore.to_game`. Taps are suppressed before the first frame is applied
on each session and while an apply is waiting for HTTP resources: the picker reads the latest
accepted state, which may not yet be on screen. An empty mapping emits **nothing**; a valid mapping
with no picked item emits `item = -1`. `RsCore.hit_test(x, y)` returns the GUI tree pick with
mouse filters, and `RsCore.to_game(x, y)` returns a `PackedFloat64Array` containing
`[item_or_minus_one, game_x, game_y]`, or an empty array when the mapping is unavailable.

### Fit directly in an owned window

For a receiver that owns the presentation of its containing `Window`, set
`view.fit_presentation = true` before adding it to the tree (or set `fit_presentation = true`
on the receiver scene node). Add that receiver directly under the shell; no `SubViewport`,
`ViewportTexture` or `TextureRect` is needed. Use only one such receiver per window, because
this mode configures that window's content scale and global canvas transform.

The receiver computes the host content rect in presentation pixels by transforming the session's
visible rect (block 2) through its host final transform (block 3). It uniformly fits **that content
rect**, with the host's margins removed, into the window using fractional canvas-items scaling
and centered black letterbox bars. This also applies when the window and host presentation have
different aspects: the content rect determines the fit, rather than the full presentation with
its existing bars. For example, a 640×360 logical canvas in a 960×600 host presentation has a
960×540 content rect at (0,30). It fills a 960×540 receiver window, or has black 30 px bars in a
960×600 receiver window.

Godot crops every canvas layer and the session clear at the content target boundary, so geometry
outside the host's visible rect cannot fill the bars. It draws directly at the fitted physical
resolution; there is no intermediate receiver render target. Window resize updates the fit
automatically. Input is localized through the drawing transform and reported as **full host
presentation pixels**, including the original host margin. Releases outside the host content
rect, including host bars and receiver bars, emit nothing. The descriptor's presentation size
continues to select the host presentation and hello; it is independent of the actual window size.

The default is `false`, preserving the standalone gate receiver's stretch and diagnostics.
A receiver hosted in a `SubViewport` for a `canvas_items` session sets that viewport's size to
the host content rect's size, clears its 2D size override, and applies the host transform with
the content rect's origin removed. The resulting texture contains only the host content, without
host bars; the presenter must uniformly fit this texture over a black background. Do not put this
viewport under a `SubViewportContainer` with `stretch` enabled, which prevents manual sizing.
Input forwarded to this viewport is localized by its margin-free transform and still emits full
host presentation coordinates. It never changes an ancestor window's stretch.
A pack that previously fitted a `SubViewport`
should remove that viewport and its texture presenter, mount the receiver directly in the
window, and enable `fit_presentation`. Keep any pack UI in the same content coordinate
system, or put it in a separate window. The existing presentation-size and oversampling
mismatch diagnostics still compare the physical window with the host and may be reported
when fitting to a different size; they do not prevent drawing. Stream stretch mode `viewport`
remains unsupported as before.

## Windows script-pack shell

Cross-build the x86_64 shell and native receiver DLL on Linux:

```bash
render-stream/scripts/build-windows-shell.sh
```

This uses the existing, verified llvm-mingw toolchain and installed Rust
`x86_64-pc-windows-gnullvm` target, with offline Cargo dependencies. The template fetcher
reuses the digest-pinned official non-mono Godot 4.5.1 Windows release template, downloading
only that official archive if needed. `GRC_WINDOWS_TEMPLATE` overrides its cached path.
The adapter statically links libc++ and libunwind; no compiler runtime DLLs are required.
The build checks its sole `rs_core_ext_init` export and Windows system imports.
Rebuild after receiver or core changes to refresh the copied scripts and DLL.

Copy `android-shell/build/windows/shell.exe`, `shell.pck` and `rs_core_ext.dll` together
to Windows. `build.json` records the template, shell, PCK and adapter SHA-256 digests,
Godot version, renderer, driver and D3D12 variant status. Staged projects, logs and the
native-code-free demo pack stay under the ignored Windows build directory, separate
from Android outputs. Serve its demo pack from Linux with:

```bash
python3 render-stream/scripts/serve-android-pack.py \
  --directory render-stream/android-shell/build/windows --host 0.0.0.0 --port 8765
```

On Windows, use a reachable pack server address (for example its Tailscale IP) after `--`:

```powershell
.\shell.exe -- --pack-base=http://100.64.0.1:8765
```

The shell's existing `--pack-base` argument controls the manifest and pack URLs on every
platform; it defaults to loopback for Android's port reverse. A downloaded client pack
owns its host connection arguments. Receiver-based client packs can accept ordinary environment
variables or `--rs-env=NAME=VALUE` after `--`, including `RS_RECEIVER_MODE=live`,
`RS_RECEIVER_URL=ws://<host>:<port>/<route>` and `RS_RECEIVER_ALLOW_LAN=1` for a non-loopback
host. The bundled demo remains a recording replay. Packs do not replace the shell's engine settings.

Windows overrides select Forward+ with Vulkan and borderless fullscreen at the current
monitor's native desktop size, including a 1920×1080 panel at 125% scaling. Godot's
`--windowed` engine argument can override fullscreen for diagnostics. Android keeps its
Mobile renderer and frame pacing settings.

For the unscored D3D12 variant, pass Godot's engine argument before `--`:

```powershell
.\shell.exe --rendering-driver d3d12 -- --pack-base=http://100.64.0.1:8765
```

The official template includes D3D12 code, but its archive supplies no Agility SDK DLLs.
This build bundles none and downloads no SDK. Godot first tries the Agility SDK in
`x86_64/` under the working directory (then the working directory itself), and can fall back
to the system D3D12 loader. Driver/device support must be checked on Windows; D3D12
availability and performance have not been validated by the Linux cross-build.

## Android script-pack shell spike

This shell is a spike, kept so packs can be tried on a phone. It will move to its own app
repository and be removed from here; the receiver and the arm64 adapter build stay in GSW.

`../android-shell/` is a small non-mono Godot 4.5.1 shell (`dev.gsw.shellspike`, arm64-v8a,
Mobile Vulkan, with Android frame pacing disabled for comparable A/B runs). The APK carries
the native adapter; a downloaded pack carries only
GDScript, a scene and an inline-resource golden recording. The shell never calls `RsCore`.
The exporter stages an Android-only `ext/` descriptor inside the shell without `.gdignore`,
so the APK registers the library before the downloaded pack instantiates the receiver core.
For desktop play, the build restores the receiver's full descriptor and removes the editor's
extension autoload list; the pack loads the adapter through `RsRustApplier.load_core`.
Preloading this adapter inside the desktop editor crashes on editor shutdown. The Android-only
staging descriptor avoids that preload; import/export logs consequently report no matching
Linux library. The Android preset is non-runnable to keep editor device polling disabled.

From the repository root:

```bash
render-stream/scripts/build-rs-core-ext.sh
render-stream/scripts/build-rs-core-ext-android.sh
render-stream/scripts/build-android-shell.sh
render-stream/android-shell/check-desktop.sh
```

The Android build uses the installed NDK (`ANDROID_NDK_HOME` can override its path), Rust's
`aarch64-linux-android` target and static libc++. The template fetcher verifies the official
non-mono archive and its Android files by sha256. The shell build uses the non-mono editor
from `mise where godot@4.5.1-stable` and no Gradle build. It exports the official release
template by default; `build-android-shell.sh --debug` selects the debuggable debug template.
Both modes default to the editor's debug keystore. To use another debug key, set
`GODOT_ANDROID_KEYSTORE_DEBUG_PATH`,
`GODOT_ANDROID_KEYSTORE_DEBUG_USER` and `GODOT_ANDROID_KEYSTORE_DEBUG_PASSWORD`. To sign a
release with your own key, set all three `GODOT_ANDROID_KEYSTORE_RELEASE_PATH`,
`GODOT_ANDROID_KEYSTORE_RELEASE_USER` and `GODOT_ANDROID_KEYSTORE_RELEASE_PASSWORD` instead.
Keep keystores outside the source tree; credentials are passed in the environment, never stored
in the tracked preset. The fallback debug credentials are copied only into the ignored staging
preset. `build/build.json` records the mode, template path and sha256, APK sha256
and engine sha256; the build checks that the packaged engine bytes match the selected template.
It writes `../android-shell/build/shell.apk`, `client-pack/manifest.json`, a sha256-named PCK,
staged projects and import/export logs. All are ignored. The build checks the APK's actual
`lib/arm64-v8a/librs_core_ext.so` bytes and checks the PCK contains no native library.

To serve a build, run `render-stream/scripts/serve-android-pack.py` from the repo
root. The default base is `http://127.0.0.1:8765`; `--pack-base=<base>` after Godot's `--`
overrides it. The shell fetches `/client-pack/manifest.json` (`packVersion`, `sha256`, `entry`),
then `/client-pack/<sha256>.pck`, verifies with `HashingContext`, and caches the verified bytes
at `user://packs/<sha256>/pack.pck`. Cached bytes are hashed again before loading. A mismatch
from the server logs `[shell] refused: sha256 mismatch; pack not loaded` and exits with code 1.
The server's `--bad-sha` option exercises that refusal with a real PCK body under a false hash.

The demo's receiver scripts are copied unchanged from this directory on every build. It replays
`protocol/golden-8/inline.rs8` (17 records, 6 transactions, resources included), and prints
`[pack-demo] digest=<hex> records=17`. The digest is sha256 of the receiver's final `state_json`
UTF-8 bytes, with no trailing newline. The demo supplies defaults through the copied `RsConfig`
argument map; ordinary environment or `--rs-env=NAME=VALUE` settings take precedence. Its
`_quit` override keeps the final frame visible; `--pack-quit` exits after replay, and
`--pack-shot=<absolute-path>` saves the rendered viewport before exiting when combined with it
(window letterbox bars are outside that texture).
The demo's receiver node enables `fit_presentation` and draws its 640×360 recording directly
in the shell window with uniform scaling and centered letterbox bars. Its input and replay
viewport use host presentation coordinates, without a SubViewport pass.

The desktop runner compares the digest and engine error lines against the standalone GL receiver
under the same rendered gamescope setup. Shell rendering explicitly uses Vulkan Mobile and
checks the engine banner, overriding the shared launcher's OpenGL default. It proves bad-hash
refusal and cache behavior, and saves a private-gamescope replay to
`artifacts/p0a/desktop-replay.png`, with logs and `desktop-summary.json` alongside it. A second
render at 960×600 checks the 640×360 replay viewport. It uses `gamescopectl screenshot` on the
private runner's socket to save the full window, including bars, as `desktop-letterbox.png`,
and keeps the viewport readback as `desktop-letterbox-viewport.png`. This
establishes parity with the receiver, including any engine errors from the chosen recording;
it does not assert that every recorded mesh is valid.

For an attached, leased device, set `ANDROID_SERIAL` and run:

```bash
render-stream/android-shell/check-device.sh
```

The device checker starts the pack server on port 8765 and uses only `scripts/phone-leg.sh`.
It installs the APK, clears app data for the first replay, and sets up the port reverse. It
checks the device digest against `desktop-summary.json`, refuses a bad-hash manifest, then
reuses the verified cache without downloading the pack again. Logs show the download, hash
verification, pack mount and `RsCore` creation by the pack. The replay screenshot is
`artifacts/p0a/device/device-replay.png`; the two other legs have their own log directories,
and `device-summary.json` reports all three checks. The wrapper force-stops the app and removes
the reverse after every leg; the checker stops its server on exit. Device evidence is ignored.
