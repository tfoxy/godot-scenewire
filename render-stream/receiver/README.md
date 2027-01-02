# render-stream native receiver

A Godot 4.8 project whose only input is a render-stream byte stream: a recording file (file
mode) or one live connection to a capture host (live mode), plus the texture, mesh and shader
payloads the stream names (inline resource records, a content-addressed cache directory, the
capture's store directory, or HTTP GETs on the host). It replays the stream onto its own
`RenderingServer` and writes `applied.json`. It has no autoload and no file from `fixtures/`. The
receiver accepts GRSO recordings and offers the WebSocket subprotocol `render-stream.24`.
Both modes use [render-stream/24](../protocol/render-stream.md).

Decoding, validation, resolution and the apply itself run in the shared Rust core (`../rs-core`,
through `../rs-core-capi`), loaded as a GDExtension adapter from `ext/`. The GDScript in this
project does configuration, I/O, the live client, evidence and shots.

## Files

| File                          | Role                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| ----------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `project.godot`               | 640×360, stretch disabled, `gl_compatibility`, typed-GDScript warnings as errors. `default_clear_color` is magenta on purpose: the session's clear colour must replace it.                                                                                                                                                                                                                                                                                                                                                                                           |
| `main.tscn`, `receiver.gd`    | Orchestration: environment, framing, session and viewport checks, one record per frame, state dumps, shots, `applied.json`, exit code; in live mode the connection, acks and shot windows. `receiver.gd`'s header lists every variable it reads.                                                                                                                                                                                                                                                                                                                     |
| `rs_config.gd`                | Every `RS_RECEIVER_*` read: the environment first, then `--rs-env=NAME=VALUE` arguments after `--`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| `rs_live_client.gd`           | The live client, over WebSocket or (opt-in) WebTransport: the hello, ack and resync encoders, the host error parser, the bearer header.                                                                                                                                                                                                                                                                                                                                                                                                                              |
| `rs_wire.gd`                  | Record framing (`split_records`) and small shared helpers.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| `rs_resource_cache.gd`        | Verified payloads in memory, the content-addressed cache directory and the store as file-mode origin, with optional byte budgets.                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| `rs_disk_queue.gd`            | Cache file reads and writes on a worker thread, in order. A live 2D stream uses it, so that a new scene does not stop the picture.                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `rs_resource_fetcher.gd`      | Live payload GETs: on the host's HTTP port (one keep-alive client) or, on a WebTransport session, one stream each. Per-GET timeout.                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| `rs_rust_applier.gd`          | Marshals records into the core and its stats out; the core applies resolved state as `RenderingServer` calls.                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| `rs_shader_payload.gd`        | GRP1 decode for the operator-local shader library.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `rs_audio_track.gd`           | A seat's audio track, played: it polls the adapter's `RsAudioTrack` and owns its `AudioStreamPlayer`. See [Audio track](#audio-track).                                                                                                                                                                                                                                                                                                                                                                                                                               |
| `rs_perf.gd`, `rs_row_log.gd` | Performance instrumentation and row logs.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `ext/`                        | The adapter: `rs_core_ext.cpp` (C++ over the raw `gdextension_interface.h`, no godot-cpp), `rs_core_capi.h`, `rs_core.gdextension`, and a `.gdignore` so the editor never registers it. Built into the ignored `ext/build/`.                                                                                                                                                                                                                                                                                                                                         |
| `tests/`                      | `receiver_selftest.gd` (every script compiles; golden recordings frame as listed; framing errors fail with their code; runs `canvas2d_checks.gd`), `ws_selftest.gd` and `http_selftest.gd` (interop with the capture's `rs_ws` echo server); `wt_ext_selftest.gd` and `wt_transport_selftest.gd` (the adapter's WebTransport class and the GDScript side of it); `audio_track_selftest.gd` (the audio classes without a host), `audio_play_selftest.gd` and `audio_mix_probe.c` (a host's track played over both carriers, run by `scripts/test/receiver-audio.ts`). |

## Applied drawing bounds

After `enable_movement()`, call `movement_bounds(ids)` with up to 64 instance ID strings.
Each returned row contains `instanceId`, `root`, `itemGeneration` and `bounds` in presentation
pixels as `[x, y, width, height]`. The browser equivalent is `MovementReceiver.movementBounds(ids)`.

The receiver unions the root's own command bounds with those of its visible descendants,
even if the root is hidden. Control hitboxes, input filters, local movement and pending
transactions have no effect. The query needs no grant and issues no redraw. Missing or
empty subtrees are omitted. The receiver also omits the whole row when any included node
has unsupported commands, a mesh, multimesh, particles, an active flipbook or a viewport
or proxy texture. Check that all required rows are present before using the results.

## Static background

The background draws live by default. To hold the
[host-marked decorative background](../protocol/streaming-host.md#marking-a-decorative-background)
on this device, set `receiver.static_background = true` before connecting. Set the property
to `false` **before connecting** to start live and allow switching later.
Either assignment requests the `scenewire_background_root` group in the hello.
Leaving the property unset omits the request and disables the switch for that session.
After opting in, change the same property during play.

The receiver draws the marked subtree into one extra viewport at the picture's own size
and scale. It shows the result only after the draw finishes and keeps the previous complete
picture during a refresh. Animations, shaders and particles inside the root stand still
regardless of `static_shaders` and `static_particles`. Items outside keep their normal settings.
Changes to the subtree structure, inherited drawing state, target or resource availability
can refresh the picture. Turning the option off or losing the root restores live drawing
and releases the extra viewport. Disconnecting also releases it.

Drawing stays live if the host declines groups, the root is missing or movement overrides
the subtree. The background must draw first after the clear, with nothing interleaved.
An enclosing canvas group, a screen read that depends on pixels across that boundary,
frequent refreshes or a texture or memory limit can also force live drawing.
The receiver falls back to live drawing in headless mode, with HDR 2D or 2D multisample
anti-aliasing (MSAA), for targets smaller than two pixels on either axis, or if setup or
drawing fails. The viewport must match the picture's transform, size and clear colour.

`receiver.static_background_stats()` returns an empty dictionary without an opted-in
applier. Otherwise check `background.markedRoots` for the marked item IDs, `roots` for
each tracked root's state and fallback reason, and `background.failedDraws` for draw failures.

## Canvas 2D

A live receiver offers `canvas2d` in its hello when `RS_RECEIVER_CANVAS2D=1` or the `canvas2d`
property is set before it enters the tree. The option is off by default, and is refused together
with rigid3d. A file replay takes the grant from its session record.

With the grant the receiver draws:

- Global shader parameters as Godot globals under a private name per receiver. Global names that
  start with `gsw_g<number>_` are reserved for the receiver. It stays above the numbers that the
  project's `shader_globals/` settings use, but it cannot see a name the project adds at run time.
- The normal and specular maps and shading of canvas textures. A draw waits for its maps as it does
  for its diffuse. A map that names a viewport's picture or a proxy stays the engine's default, and
  `applied.json`'s `unsupported` lists it once as `canvas-map-default`.
- The root view: the clear colour, the canvas cull mask and the 2D snap flags, as each transaction
  changes them. Ending the session puts back the cull mask and snap flags the receiver's viewport
  had; a later session without the grant puts back the snap flags. The clear colour belongs to the
  whole process and stays. The host's `snap-2d` entry is then
  not listed in `applied.json`'s `unsupported`.

Godot reads mipmap blending, and on GL Compatibility the anisotropy, from project settings at start,
and its canvas applies no mipmap bias. When the host's differ, or its bias is not zero,
`unsupported` lists `canvas-mipmap-sampling` once and nothing is refused.

A library user of `RsRustApplier` calls `enable_canvas2d(viewport)` with the Viewport that owns the
applier's viewport RID.

`render-stream/scripts/run-native-globals.sh <recording dir>` replays a recording of the early-load
globals scene (`fixtures/canvas-inputs/early-globals`) on RD and GLES3 in a private gamescope and
checks its colours; `--sabotage` must make it fail.

## Build

Follow the [Linux prerequisites](../README.md#prerequisites) first. Run the examples in the same
Bash shell from the repository root. The helper checks the 4.8 binaries and places the release
template in the receiver project. The repo's default Godot 4.5.1 editor serves the host.

```bash
source render-stream/scripts/lib/receiver-engine.sh
receiver_prepare "$PWD/render-stream/receiver"
# Populate .godot/ on first use and whenever the editor changes.
receiver_import
# The core adapter, once per checkout and after core changes:
render-stream/scripts/build-rs-core-ext.sh
# Self-test (prints "[receiver-selftest] ok (<n> checks)", exits 0):
"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/receiver_selftest.gd
# HTTP response framing, with a local relay-shaped stub (no capture host):
"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/fetcher_close_selftest.gd
```

Use the editor for all `--script` launches. The 4.8 release template ignores `--script` and
rejects `--path`. For file and live sessions, `env -C` sets the working directory to the project
containing the template.

Every native launch loads `ext/rs_core.gdextension`. Without the adapter build every run fails with
"`RS_RECEIVER_CORE=rust, but the adapter is unavailable`". `RS_SELFTEST_GOLDEN_DIR` overrides the
self-test's golden directory (default `../protocol/golden-24`).

## Run: file mode

Replay the inline sample and write its state to a fresh output directory. For recordings that
refer to an external store, set `RS_RECEIVER_STORE_DIR` to the capture's absolute store path.

```bash
mkdir -p "$PWD/artifacts/render-stream"
out="$(mktemp -d "$PWD/artifacts/render-stream/replay.XXXXXXXX")"
RS_RECEIVER_RECORDING="$PWD/render-stream/protocol/golden-24/inline.rs24" \
RS_RECEIVER_OUT="$out/applied.json" RS_RECEIVER_CACHE_DIR="$out/cache" RS_RECEIVER_STATE_SEQS=1 \
  env -C "$RECEIVER_DIR" "$RECEIVER_BINARY" --headless
```

For screenshots, run inside a private `gamescope --backend headless` (`../scripts/lib/gamescope.sh`),
omit the receiver's `--headless` flag and set `RS_RECEIVER_SHOT_SEQS=1`. Requesting a shot under
`--headless` fails with `shot-unavailable`. State dumps work headless. For a half presentation,
run with `--resolution 960x540` in a 960x540 gamescope.

| Variable                 | Meaning                                                                                                             |
| ------------------------ | ------------------------------------------------------------------------------------------------------------------- |
| `RS_RECEIVER_MODE`       | `file` (default) or `live`; anything else is a usage error.                                                         |
| `RS_RECEIVER_RECORDING`  | Absolute recording path. Unreadable: replay-failure `recording-unreadable`.                                         |
| `RS_RECEIVER_OUT`        | Absolute `applied.json` path. Shots go to `<dir>/shots/seq-<seq>.png`, state dumps to `<dir>/state/seq-<seq>.json`. |
| `RS_RECEIVER_SHOT_SEQS`  | Optional CSV of transaction seqs to shoot after `frame_post_draw`.                                                  |
| `RS_RECEIVER_STATE_SEQS` | Optional CSV of seqs whose resolved state is dumped after apply, in the spec's resolved `state` form.               |

## Resources (both modes)

| Variable                                                            | Meaning                                                                                                                                                                                                  |
| ------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `RS_RECEIVER_CACHE_DIR`                                             | Absolute content-addressed cache (`sha256/<hash>.grt` textures, `.grm` mesh surfaces, `.grp` shader code). Required unless delivery is inline.                                                           |
| `RS_RECEIVER_CACHE_MODE`                                            | `fresh` (default: the directory must be absent or empty, else `cache-not-fresh`) or `warm` (it must exist).                                                                                              |
| `RS_RECEIVER_STORE_DIR`                                             | File mode: the capture's store, the origin for `fetch: "directory"`.                                                                                                                                     |
| `RS_RECEIVER_SHADER_LIBRARY`                                        | Operator-local library (`sha256/<hash>.grp`) for shaders the host withholds. Without it a withheld shader is skipped and reported `shader-withheld`. Never fetched, never cached.                        |
| `RS_RECEIVER_MEMORY_BUDGET_BYTES`, `RS_RECEIVER_CACHE_BUDGET_BYTES` | LRU byte budgets (default unlimited). Both protect payloads needed for the last apply and the newest incoming picture. Disk eviction runs after each write and each applied picture.                     |
| `RS_RECEIVER_FETCH_TIMEOUT_MS`                                      | A GET stalled for this many ms since issuing the request or since the last bytes is `resource-unavailable` (default 10000).                                                                              |
| `RS_RECEIVER_PREFETCH_BYTES`                                        | Idle integrator texture hint prefetch budget (decoded payload bytes per live 2D connection, default 0/off). Requires background disk cache. Prefetch uses its own GET beside up to four for the picture. |
| `RS_RECEIVER_FETCH_DELAY_MS`                                        | Injected delay before each fetch (default 0).                                                                                                                                                            |
| `RS_RECEIVER_ACCEPT_ENCODING`                                       | `Accept-Encoding` on native payload GETs: `auto` (default, `zstd, gzip`), `zstd`, `gzip`, `off`. Bodies are verified after decoding.                                                                     |
| `RS_RECEIVER_TEXTURE_ENCODINGS`                                     | `/9` delivery preference (default `block,astc,uastc,decoded`): each texture takes the first listed encoding the entry offers; `block` and `astc` only for a GPU-supported family, `decoded` always last. |
| `RS_RECEIVER_GPU_FORMAT_MASK`                                       | Comma-separated families (`s3tc`, `bptc`, `rgtc`, `etc2`, `astc`) to leave out of the advertised GPU formats.                                                                                            |
| `RS_RECEIVER_VARIANT_POLICY`                                        | `keep` (default) or `upgrade`: whether a better variant that appears later is refetched.                                                                                                                 |
| `RS_RECEIVER_CORE`, `RS_RECEIVER_CORE_EXT`                          | `rust` (the only core) and the adapter's `.gdextension` (default `res://ext/rs_core.gdextension`).                                                                                                       |

The protected payloads can exceed both budgets. While the newest picture waits for fetches,
the directory can stay over budget until that picture is applied. When payloads do not fit
together, those evicted from both caches are fetched again each time they return.

`RsResourceCache.entries()` and `bytes()` return maintained payload-file totals in constant time,
with no filesystem I/O. A warm open scans once (one size read per payload); writes, replacements
and evictions update the totals. The receiver owns its cache directory while it is open.
Never use a capture's store or the shader library as the cache directory: with a disk budget,
the receiver deletes files already there, also in a replay that writes nothing.

## Run: live mode

Run this rendered example inside the runner's private gamescope session. Set `PORT` to the
host's WebSocket port and use a fresh cache directory.

```bash
mkdir -p "$PWD/artifacts/render-stream"
out="$(mktemp -d "$PWD/artifacts/render-stream/live.XXXXXXXX")"
RS_RECEIVER_MODE=live RS_RECEIVER_URL="ws://127.0.0.1:$PORT/render-stream" \
RS_RECEIVER_CACHE_DIR="$out/cache" RS_RECEIVER_OUT="$out/applied.json" \
RS_RECEIVER_SHOT_WINDOWS=0:307-359,1:367-419 \
  env -C "$RECEIVER_DIR" "$RECEIVER_BINARY" --max-fps 60
```

| Variable                                                     | Meaning                                                                                                                                                                                                                                 |
| ------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `RS_RECEIVER_URL`                                            | Required unless [WebTransport](#webtransport) is selected. Loopback only (`ws://127.0.0.1:<port>/…`, `ws://[::1]:<port>/…`); `RS_RECEIVER_ALLOW_LAN=1` also allows an IPv4 LAN address. The port is in the host's `evidence/live.json`. |
| `RS_RECEIVER_PROTOCOL`                                       | Optional. When set, must be `24`.                                                                                                                                                                                                       |
| `RS_RECEIVER_CREDIT_WINDOW`                                  | Requested credit window from `1` to `8` (default `2`). The host can grant a smaller window.                                                                                                                                             |
| `RS_RECEIVER_LIVE_CODING`                                    | Unset offers `zstd-base,zstd`. Set `zstd` to offer per-message zstd or `off` to omit the offer.                                                                                                                                         |
| `RS_RECEIVER_TOKEN_FILE`                                     | File holding the bearer token for the hello and resource requests.                                                                                                                                                                      |
| `RS_RECEIVER_CANVAS2D`                                       | `1` offers `canvas2d` in the hello ([Canvas 2D](#canvas-2d)). Unset or `0` does not.                                                                                                                                                    |
| `RS_RECEIVER_MANIFEST_SHA256`                                | The hello's feature manifest digest as 64 lowercase hex digits.                                                                                                                                                                         |
| `RS_RECEIVER_SHOT_WINDOWS`                                   | CSV of `<step>:<from>-<to>` host-frame windows; the first applied transaction inside each is shot and dumped.                                                                                                                           |
| `RS_RECEIVER_SHOT_FINAL`                                     | `1`: after the end record, draw and shoot the last state once more (`shots/final.png`).                                                                                                                                                 |
| `RS_RECEIVER_RECEIVED_OUT`, `RS_RECEIVER_RECEIVED_MAX_BYTES` | Where the received bytes are mirrored (default `<dir>/received.rs24`) and an optional cap.                                                                                                                                              |
| `RS_RECEIVER_INBOUND_BYTES`                                  | `WebSocketPeer.inbound_buffer_size`, announced in the hello (default 16777216).                                                                                                                                                         |
| `RS_RECEIVER_CREDIT_STAGE`                                   | `submitted` (default) or `applied`; forced to `applied` headless.                                                                                                                                                                       |
| `RS_RECEIVER_CONNECT_TIMEOUT`                                | Milliseconds to reach the open state (default 10000; `live-connect-failed`).                                                                                                                                                            |
| `RS_RECEIVER_LATE_POLL`                                      | `1`: read, fetch and apply in `frame_pre_draw` instead of `_process` (rendered only).                                                                                                                                                   |
| `RS_RECEIVER_STALL`                                          | `<step>:<ms>`: block the main loop after that step's shot, before its `submitted` ack.                                                                                                                                                  |
| `RS_RECEIVER_RECONNECT`                                      | `<step>`: after that step's shot and ack, close, dispose and connect again as a fresh session.                                                                                                                                          |
| `RS_RECEIVER_RECONNECT_MEMORY`                               | `drop` (default) or `keep`: whether verified in-memory payloads survive a reconnect.                                                                                                                                                    |
| `RS_RECEIVER_RECONNECT_ON_LOSS`                              | `1`: a connection lost without an end record reconnects (at most 3 times) instead of failing `live-disconnected`. A 3D run fails so if no later settled picture replaces one lost with its connection (see `live.loss_reconnects`).     |
| `RS_RECEIVER_RESYNC`                                         | `<step>`: refuse the first transaction in that window, send `resync`, ignore patches until a full transaction.                                                                                                                          |

With `--rigid3d=3`, the receiver connects again after any loss or error, `unauthorized` included, without a
limit, and keeps the last picture meanwhile. One error ends it instead, with exit code 3: a viewport that
does not have the stream's size (`viewport-mismatch`), as no later connection would fit either. When
`RS_RECEIVER_RIGID3D_OBSERVATIONS` is set, as in a test run, it connects again only with
`RS_RECEIVER_RECONNECT_ON_LOSS=1`.

The file-mode variables are usage errors in live mode, and so is a stall, reconnect or resync step
without a shot window. On open the receiver sends `hello`. Each binary message is appended to the
received file, framed (the first carries the magic and session, every later one exactly one record,
else `live-framing`), decoded, accepted and acked `received`. The newest accepted transaction is
applied, at most one per frame, and acked `applied`; at the next `frame_post_draw` a due shot is
taken and `submitted` is sent. After the end record the receiver closes with 1000 itself (Godot's
`WebSocketPeer` drops a message that arrives with the peer's close frame, so the host waits for the
receiver's close), writes `applied.json` and exits 0. A close without an end record is
`live-disconnected`; a host close with 1002, 1008 or 1009 is `host-error` with the host's reason. A
reconnect writes `received-2.rs24`, a second `streams[]` entry and `shots/stream-2-seq-<n>.png`.

### WebTransport

The live session and its resource GETs can go over
[WebTransport](../protocol/render-stream.md#webtransport) instead of WebSocket and HTTP. It is off
by default:

- **App:** set `client.use_web_transport = true` before `connect_descriptor`. The
  descriptor must have `webTransport` with `certificateHashes`; without them the call returns an
  error and sets `last_error`.
- **Environment:** `RS_RECEIVER_WT_URL` (`https://127.0.0.1:<port>/render-stream` or
  `https://[::1]:<port>/…`; `RS_RECEIVER_ALLOW_LAN=1` also allows an IPv4 LAN address) and
  `RS_RECEIVER_WT_CERT_SHA256` (the certificate's SHA-256 as 64 hex digits; comma-separate several),
  with `RS_RECEIVER_URL` unset.

The URL's host must be an IPv4 or bracketed IPv6 address: a host name is refused, from a
descriptor too, and nothing is looked up. A certificate hash is required, the server's certificate
must match one, and the check cannot be turned off. A connection that fails is reported as closed,
with a reason; the receiver does not fall back to WebSocket.
`RS_RECEIVER_INBOUND_BYTES` limits the messages waiting to be processed; at the limit the receiver
stops reading and the host is held back, with nothing dropped.

### Connect outcome and connection ID prefix

Two members of the live client (`RsLiveClient`) are for its owner:

- `connect_outcome: String` says how the last `open()`'s connect ended, over either transport: `""`
  until known, then `"open"` (the session opened, even if it was lost before the owner looked),
  `"no_answer"` (the connect timeout passed, whether the transport's or the receiver's
  `RS_RECEIVER_CONNECT_TIMEOUT`) or `"failed"` (anything else, a refused `open()` and a close by the
  owner while connecting included). Each `open()` resets it; a later loss or `close()` does not
  change it. An owner with a connect clock of its own calls `give_up_connect()` before `close()`, so
  that running out of time reads as `"no_answer"`.
- `connection_id_prefix: String` (32 hex digits, empty by default) sets the first 16 bytes of the
  destination connection ID of a WebTransport connection's first packets, so that a host can forward
  packets by it. 4 bytes from the operating system's random source follow, fresh for every
  connection; every `open()`, reconnects included, uses the prefix. It is neither a secret nor a
  check. Any other text is refused: `open()` returns an error, sets `last_error` and starts nothing.
  WebSocket ignores it.

### Audio track

The adapter also plays a seat's `render-stream-audio/1` track, over
[WebTransport](#webtransport) or a WebSocket. Until a track is opened it starts no thread and
allocates no buffer. `rs_audio_track.gd` (`RsAudioTrackNode`) is a node that does the whole of it:

```gdscript
var audio := RsAudioTrackNode.new()
add_child(audio)
# Over WebTransport:
var refused: String = audio.open(url, certificate_sha256, 5000, "", credential, view_token)
# Or over a WebSocket:
refused = audio.open_websocket(ws_url, resource_base, 5000, authorities_pem, credential, view_token)
```

`credential` is the audio track's, and `view_token` the one its asset requests carry (`""` for
none). The third argument of both calls is the connect timeout in milliseconds (0 for the client's
default). No reason or count holds either token or the URL's path.

For `open()`, `url` is `https://<address>:<port>/render-stream?protocol=render-stream-audio.1`, under
[WebTransport](#webtransport)'s rules: an IP address and at least one certificate hash. The fourth
argument is a [connection ID prefix](#connect-outcome-and-connection-id-prefix) or `""`.

For `open_websocket()`:

- `ws_url` is `ws://` or `wss://<host>:<port>/render-stream`. The host is a name, an IPv4 address or a
  bracketed IPv6 address. Redirects are not followed.
- `resource_base` is what asset paths are appended to: `http://` for `ws` and `https://` for `wss`, on
  the same host and port, with no query.
- `authorities_pem` is the certificate authorities trusted for `wss`, as PEM text; `""` means the
  Mozilla list built into the adapter. The certificate is verified for the URL's name or address. Which
  authorities to pass is the caller's choice. Godot itself trusts the project's
  `network/tls/certificate_bundle_override`, else the system's authorities, else its built-in list.

The rest is the same for both:

- `open()` and `open_websocket()` replace the track and return why it did not start, or `""`;
  `close()` ends it. The adapter must be loaded first.
- `state()` is `CLOSED`, `CONNECTING`, `PLAYING`, `WAITING` (to reconnect) or `GIVEN_UP`, and
  `reason()` says why it ended. A lost connection is made again with the same arguments, after the
  delay the session asks for, and keeps the takes it has; a refusal that is not to be retried ends
  in `GIVEN_UP`.
- `set_volume(0..1)` is the track's own volume, kept across opens. `player` is the node's
  `AudioStreamPlayer`: its bus and volume are the app's.
- `counters()` and `lane_reports()` say what was played, late or dropped.
- The node polls every frame, also while the tree is paused, and reads the output latency from
  `AudioServer` when playback starts and every 5 s after that.

The sound is an ordinary `AudioStream` (`RsAudioTrack.stream()`, class `RsAudioStream`), with these
limits:

- A track's sound plays once at a time: a second playback is silent. A stopped playback holds the
  sound until the audio server has mixed again and freed it. So a `play()` or `seek()` on a player
  that is playing, or at once after its `stop()`, can make a silent playback. Stop it, wait some
  tens of milliseconds and play, or `open()` again.
- A playback plays the track that was open when it was made, so the player has to be restarted
  after each open. The node does this.
- The playback is always playing and returns every frame asked for, silence included, so the player
  never stops by itself. Freeing the track under it leaves it silent.
- The rate scale (`pitch_scale`) is ignored: the track is mixed at the output's rate, read at
  `open()`.

## Diagnostics and evidence

| Variable                                           | Meaning                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| -------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `RS_RECEIVER_LOG`                                  | `full` (default) or `summary` (drops the per-transaction arrays from `applied.json`).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| `RS_RECEIVER_DIGEST`                               | `inline` or `none`. Defaults to `none` for `summary` runs with no state seqs or shot windows; otherwise `inline`. `none` empties `record_sha256` and skips per-transaction w11/dynamic evidence.                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `RS_RECEIVER_PERF_OUT`, `RS_RECEIVER_PERF_SAMPLES` | An absolute `perf.json` path (off when unset); `1` adds per-transaction timings (file mode). Exit writes have `final: true`; live snapshots have `final: false`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `RS_RECEIVER_PERF_FLUSH_MS`                        | Live perf snapshot interval in integer milliseconds (default 10000 with `RS_RECEIVER_PERF_OUT`, otherwise 0). 0 disables periodic snapshots. Pause and close notifications still flush.                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `RS_RECEIVER_QUIT_AFTER_S`                         | Live session duration in integer seconds after the first successfully applied transaction, excluding join and initial fetch time. Unset or 0 never ends the session automatically. Reconnects do not restart it. Normal exit writes `applied.json` and perf with `final: true`. A 3D session then ends only once every accepted picture is drawn and its acknowledgements are sent, and fails (`resource-unavailable`, `rigid3d-draw`, `rigid3d-send`, `live-connect-failed` or `live-disconnected`) when that does not happen in time or a lost connection dropped such a picture, at the latest `RS_RECEIVER_FETCH_TIMEOUT_MS` plus 10 s after the time is over. |
| `RS_RECEIVER_RSS_EVERY`                            | File mode: one memory line every N applied transactions.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| `RS_RECEIVER_FETCH_TRACE`                          | `1`: opt-in native HTTP response framing diagnostics (code, length, transfer/content encoding, bytes, status, poll error, elapsed milliseconds); request headers and credentials are omitted.                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| `RS_RECEIVER_TRANSCODE_LOG`                        | `1`: hash each KTX2 transcode's uploaded blocks into the report.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `RS_RECEIVER_BUILD_SHA256`                         | Recorded in `applied.json`'s `receiver` block.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| `RS_RECEIVER_SABOTAGE`                             | Test-only faults (`reupload`, `ignore-cache`, `ignore-clip`, `ignore-material`, `stale-texture`, `ignore-presentation`, …; the full list is in `receiver.gd`). Each exists only to make a named check fail.                                                                                                                                                                                                                                                                                                                                                                                                                                                        |

**Exit codes.** `0` ok; `3` replay-failure (`applied.json` written); `2` usage error (a missing or
relative `RS_RECEIVER_OUT`, a malformed seq list, an unknown mode, a malformed live variable), with
nothing written. Every output line starts with `[receiver]`.

Perf writes use `<RS_RECEIVER_PERF_OUT>.tmp` followed by a same-directory rename over the previous
file, so readers see complete JSON. A killed process leaves the latest completed snapshot; its
`final: false` means the session may have continued after that snapshot. Notification flushes are
best effort; a force-stop need not deliver a notification.

Instrumentation selftests (headless, no capture host required):

```bash
"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/cache_counters_selftest.gd
"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/cache_fetch_selftest.gd
"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/perf_flush_selftest.gd
"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/live_quit_selftest.gd
```

Set `RS_RECEIVER_RID_LEDGER=1` before creating a receiver to track executor CanvasTexture RIDs.
After dispose frees its RIDs, `ct-ledger` reports creation/free counts, live RIDs (up to 32, with
handle and apply count), texture slot overwrites, and replace calls targeting a CanvasTexture.
The setting is read once per instance; disabled instances keep no ledger and print no line.
The same setting reports an engine error when a `canvas2d` global shader parameter is removed and
the code of a live shader still names it at the end of an apply, which Godot itself does not report.
Run `bash render-stream/receiver/tests/run-ct-ledger-test.sh` for the Godot-free
missing-free/overwrite/replace diagnostic test. To check actual teardown with the ledger enabled:

```bash
RS_RECEIVER_RID_LEDGER=1 bash render-stream/receiver/tests/run-teardown-selftest.sh "$PWD/.local/teardown-ct"
```

Godot 4.7 and later draw antialiased lines, rectangles and circles smaller than the host's engine
does. The executor passes sizes that undo this (`ext/host_shapes.h`). Run
`bash render-stream/receiver/tests/run-host-shapes-test.sh` for the Godot-free test of those sizes.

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

## Descriptor-driven native view

An app can use the same receiver scene with a descriptor instead of `RS_RECEIVER_URL`.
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
presentation: [width, height], inputEcho?: boolean}`. Set `origin` first to resolve host-relative URLs. `token` is
`null` or 64 lowercase hex digits; `protocol` is 16 through 19. `presentation` is optional and
defaults to 640×360. Only `inputEcho: true` advertises support for the optional
[input echo](../protocol/render-stream.md#input-echo) hello request. The shared Rust helpers validate and resolve the descriptor, construct the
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
host presentation pixels (the view maps localized input through the same canvas transform used
to draw the picture, independent of the receiver window's size),
and `game_pos` comes from `RsCore.to_game`. Taps are suppressed before the first frame is applied
on each session and while an apply is waiting for HTTP resources: the picker reads the latest
accepted state, which may not yet be on screen. An empty mapping emits **nothing**; a valid mapping
with no picked item emits `item = -1`. `RsCore.hit_test(x, y)` returns the GUI tree pick with
mouse filters, and `RsCore.to_game(x, y)` returns a `PackedFloat64Array` containing
`[item_or_minus_one, game_x, game_y]`, or an empty array when the mapping is unavailable.

**Input echo** ([contract](../protocol/render-stream.md#input-echo)) measures tap-to-screen delay
while a statistics surface is open. `view.set_input_echo(run)` takes a fresh positive run when the
surface opens and 0 when it closes. On a granted session it sends the run control (again for each
new session while the run is active). In a `tapped` handler, `client.take_tap_echo()` returns one
tag `{stream_id, run, seq}` for that tap. It returns `null` without a grant, before the host's
ready record, at run 0, or when that tap was already tagged. The game's input path carries the
tag. The view emits `input_presented(run, seq, tap_us, present_us, basis)` once per tag, at the
first `frame_post_draw` that shows its transaction, independent of the credit stage. `basis` is
`presented` for a verified delivery and `estimate` otherwise. Times are `Time.get_ticks_usec()`.
At run 0 no echo state is kept and no echo call is made. `tapped` keeps its three arguments.

### Fit directly in an owned window

For a receiver that owns the presentation of its containing `Window`, set
`view.fit_presentation = true` before adding it to the tree (or set `fit_presentation = true`
on the receiver scene node). Add that receiver directly under the shell; no `SubViewport`,
`ViewportTexture` or `TextureRect` is needed. Use only one such receiver per window, because
this mode configures that window's content scale and global canvas transform.

When the presentation and logical sizes match, the content rect is the whole picture, starting
at (0,0). The host window's stretch and margins have no effect on drawing or picking. For a
scaled presentation, the receiver transforms the session's visible rect (block 2) through its
host final transform (block 3) to get the content rect. It uniformly fits **that content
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
the host content rect's size, clears its 2D size override, and applies the presentation transform with
the content rect's origin removed. The resulting texture contains only the host content, without
host bars; the presenter must uniformly fit this texture over a black background. Do not put this
viewport under a `SubViewportContainer` with `stretch` enabled, which prevents manual sizing.
Input forwarded to this viewport is localized by its margin-free transform and still emits full
host presentation coordinates. It never changes an ancestor window's stretch.

Set the receiver's `backing_scale` to a finite number in (0, 1] before starting or during
play to reduce the SubViewport's render target resolution. Invalid assignments are ignored.
For example, 0.5 allocates half of the host content width and height, rounded down to whole
pixels (at least two per axis). The visible rect retains the unscaled content size, and canvas
coordinates and input emitted by the receiver remain in full presentation pixels. Events
forwarded with `SubViewport.push_input(event)` use scaled render target pixels. Use
`push_input(event, true)` to forward events already localized to the viewport's visible rect. This also
works with disabled host stretch; returning to the default 1.0 restores the original sizing
behavior. Static backgrounds are baked again at the new resolution. `backing_scale` has no
effect when the receiver draws directly into a window, including with `fit_presentation`.

An app that previously fitted a `SubViewport`
should remove that viewport and its texture presenter, mount the receiver directly in the
window, and enable `fit_presentation`. Keep any UI of your own in the same content coordinate
system, or put it in a separate window. The existing presentation-size and oversampling
mismatch diagnostics still compare the physical window with the host and may be reported
when fitting to a different size; they do not prevent drawing. Stream stretch mode `viewport`
remains unsupported as before.

## Native shell app

The app that joins hosts on Android, Windows and Linux lives in its own repository,
[godot-couch-client](https://github.com/tfoxy/godot-couch-client). It stages this
directory's receiver scripts and the native adapter at build time. The adapter builds stay here:

```bash
render-stream/scripts/build-rs-core-ext.sh           # Linux (desktop checks)
render-stream/scripts/build-rs-core-ext-android.sh   # arm64-v8a, installed NDK, static libc++
render-stream/scripts/build-rs-core-ext-windows.sh   # x86_64, llvm-mingw, static libc++
```

Each build checks that the library exports only `rs_core_ext_init` and links only system
libraries. The Android and Windows builds also write `THIRD_PARTY_LICENSES.txt` beside the library,
with the licence texts of the toolchain runtimes, the Rust standard library and the crates it
statically links; an app that ships the adapter ships that file with it. Rebuild them after receiver
or core changes, before building the shell.

The builds leave out debug information. To profile the Linux or Android library, build it with
`CARGO_PROFILE_RELEASE_DEBUG=line-tables-only`, which adds functions and lines. The Windows build
always strips its library.
