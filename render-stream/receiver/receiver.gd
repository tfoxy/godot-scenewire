extends Node
## Render-stream/24 receiver for GRSO recordings and render-stream.24 WebSockets.
##
## File mode (RS_RECEIVER_MODE unset or "file"):
##   RS_RECEIVER_RECORDING   absolute .rs24 path (required)
##   RS_RECEIVER_ABLATE      optional drop:<class>,plain:shader:<hash> diagnostic selector
##   RS_RECEIVER_OUT         absolute applied.json path (required); shots go to <dirname>/shots/,
##                           state dumps to <dirname>/state/
##   RS_RECEIVER_SHOT_SEQS   CSV of transaction seqs to screenshot (optional)
##   RS_RECEIVER_STATE_SEQS  CSV of transaction seqs whose resolved state is dumped (optional)
## The whole file is framed first. The session is applied in _ready, then one record per _process
## frame.
##
## Resources (G2b2; both modes unless noted):
##   RS_RECEIVER_DIGEST           inline | none; default none in native summary without state seqs
##                                or shot windows.
##   RS_RECEIVER_CACHE_DIR        absolute content-addressed cache (sha256/<hash>.grt, and
##                                <hash>.grm for mesh surfaces since G5e, <hash>.grp for shader
##                                code since G55d); required
##                                when the session's delivery is not inline
##   RS_RECEIVER_CACHE_MODE       fresh (default: the directory must be absent or empty, else
##                                replay-failure cache-not-fresh) or warm (it must exist)
##   RS_RECEIVER_STORE_DIR        file mode: the capture's store, the origin for fetch "directory"
##                                (reading from it counts as a fetch)
##   RS_RECEIVER_FETCH_TIMEOUT_MS live: a GET with no new bytes for this many ms since its request
##                                or last bytes is resource-unavailable (default 10000)
##   RS_RECEIVER_ACCEPT_ENCODING  G8kz (render-stream.md "Out-of-band resources"): the Accept-Encoding a native
##                                receiver sends on payload GETs: auto (default, "zstd, gzip"),
##                                zstd, gzip, or off (no header: identity bodies). A coded body is
##                                decoded here and verified after decoding
##   RS_RECEIVER_TEXTURE_ENCODINGS the delivery preference a
##                                /9 stream is read with (and a /9 hello states): default
##                                "block,astc,uastc,decoded" (G8ku: `uastc` through Godot's own KTX2
##                                loader, D14; `astc` only when it is in gpu_formats, stated with the
##                                renderer's texture limit); each texture's payload is the first encoding listed
##                                that the entry offers, `block` only for a block format whose
##                                family is in gpu_formats, `decoded` always last
##   RS_RECEIVER_GPU_FORMAT_MASK  G8kp: comma-separated families (s3tc, bptc, rgtc, etc2, astc)
##                                left out of gpu_formats, which is otherwise every family
##                                RenderingServer.has_os_feature reports
##   RS_RECEIVER_VARIANT_POLICY   G8ku (D6): keep (default) holds a texture's resident payload when a
##                                variant it prefers appears at an equal version; upgrade refetches
##   RS_RECEIVER_TRANSCODE_LOG    G8ku (D16): 1 hashes each KTX2 transcode's uploaded blocks into
##                                the report's transcodes[] (format, size and time are always there)
##   RS_RECEIVER_SHADER_LIBRARY   absolute operator-local GRP1
##                                library (sha256/<hash>.grp) a `withheld` shader's code comes
##                                from, verified by hash; without it (or without that hash) the
##                                shader is skipped and applied.json's `unsupported` gains
##                                {seq, item: null, name: "shader_set_code", reason:
##                                "shader-withheld", shader: <id>} once per shader and hash
##   RS_RECEIVER_FETCH_DELAY_MS   an injected delay before each fetch, default 0 (file mode: a
##                                blocked main loop; live mode: a timed wait, the loop keeps
##                                presenting)
##   RS_RECEIVER_SABOTAGE         reupload (upload every resident texture at every applied
##                                transaction), ignore-cache (fetch even on a cache hit),
##                                wrong-http-token (live only, G2e: send the correct bearer token
##                                on the WebSocket upgrade but a deliberately wrong one on every
##                                resource GET), ignore-clip (every
##                                canvas_item_set_clip call passes false) or clip-before-clear
##                                (G3b: the pre-gate-3 apply order, the clip setter before content
##                                with no shadow reset on clear) or drop-msdf (every
##                                add_msdf_texture_rect_region is skipped with no
##                                typed record, the pre-/3 picture), ignore-set-transform or
##                                ignore-clip-ignore (every
##                                add_set_transform / add_clip_ignore is skipped with no record),
##                                ignore-nine-patch-axis (G5g: every add_nine_patch is drawn
##                                stretch/stretch), drop-mesh-surface (G5e: a mesh build never adds
##                                its surface 1) or stale-mesh (G5e: in-place payload changes of a
##                                resident surface are ignored) or refuse-canvas-texture (every
##                                draw naming a canvas texture is skipped and recorded as
##                                canvas-texture-headless, the default headless capture's
##                                picture) or (G55d) ignore-material (canvas_item_set_material is
##                                never called), ignore-canvas-modulate (canvas_set_modulate is
##                                never called) or stale-param (G55e: a material's parameters are
##                                set only when it is created) or (G6a) stale-texture (a resident
##                                RGBA8 image keeps its first payload; LA8 atlas pages still
##                                update) or (G6s) no-evict (RsResourceCache's budgets are
##                                ignored) or (P3-ST) screen-copy-per-reader (a back-buffer copy
##                                before every item whose material reads the screen texture,
##                                canvas_item_set_copy_to_backbuffer, only where a /10 item sets
##                                no copy of its own) or (P3-VX) vertex-flat-varyings (every
##                                shader varying made `flat` before shader_set_code) or (CG1, /10)
##                                drop-canvas-group (canvas_item_set_canvas_group_mode is never
##                                called) or full-backbuffer-copy (every /10 copy_to_backbuffer is
##                                issued with Rect2(), the whole target).
##
## Resource budgets (both modes; rs_resource_cache.gd):
##   RS_RECEIVER_MEMORY_BUDGET_BYTES  unset: unlimited (off by default, every other gate's
##                                    receiver included); set: in-memory payloads past this many
##                                    bytes are evicted least-recently-used, never a hash the
##                                    current transaction's resolved state needs
##   RS_RECEIVER_CACHE_BUDGET_BYTES   disk; default 0 (unlimited), the same rule
## evictions_memory, evictions_disk and refetch_after_evict land in applied.json's `cache` block.
##
## Perf (G6r, both modes; rs_perf.gd):
##   RS_RECEIVER_PERF_OUT   absolute path; writes render-stream-receiver-perf/1 alongside
##                          applied.json on every exit path: histograms for decode_us (accept_
##                          record), apply_us (apply_state), fetch_us (sum of fetch durations,
##                          including overlapping requests) and frame_interval_us;
##                          cpu_render_ms/gpu_render_ms with a status (skipped-headless under
##                          --headless); received/applied/submitted counts; a one-line-per-second
##                          timeline (RSS, RenderingServer.get_rendering_info's texture/buffer/
##                          video memory, the disk cache's entries and bytes). Unset: off.
##   RS_RECEIVER_LOG        full (default) or summary: summary drops applied.json's
##                          `transactions`, `fetches`, `uploads` and `mesh_uploads` arrays (shots,
##                          failures and resources_summary's totals stay), for soak and perf legs
##                          (G6s: all four stop accumulating, not just their report field, so none
##                          grows unbounded over a long soak).
## Before a transaction is applied, every `ok` image a command of its resolved state names that is
## not resident (or resident with another hash), and (G5e) every surface payload of an `ok` mesh
## an add_mesh names that is not resident with that hash, and (G55d) the GRP1 code of every `ok`
## `payload` shader a named material names that is not on its RID (plus the textures of those
## materials' parameters and default textures), is made available: from memory (inline resource
## records and earlier fetches), from the cache (a cache hit), or fetched from the store and
## written to the cache. Each is verified against its SHA-256 name and decoded first
## (resource-hash-mismatch, resource-unavailable, resource-invalid otherwise). In live mode with
## `fetch: "http"` (G2c2) a miss is fetched with RsResourceFetcher, `GET <http_path><hash>` on the
## RS_RECEIVER_URL host and port, or on the WebTransport session. Up to four requests run
## concurrently (each on its own HTTPClient or resource stream), polled from _process:
## the transaction waits (unapplied, unacknowledged beyond `received`) until every payload it
## needs is in, and the rendered loop keeps presenting the previous state meanwhile. After a
## reconnect the payloads held in memory are dropped (RS_RECEIVER_RECONNECT_MEMORY=drop, the
## default), so connection 2 takes them from the cache, or kept (keep, G6l).
##
## Live mode (RS_RECEIVER_MODE=live, G1c2):
##   RS_RECEIVER_URL             ws://127.0.0.1:<port>/render-stream or ws://[::1]:<port>/... (required)
##   RS_RECEIVER_OUT             as in file mode
##   RS_RECEIVER_SHOT_WINDOWS    CSV of <step>:<from>-<to> host-frame windows: the first applied
##                               transaction whose frame is in a window is shot (after
##                               frame_post_draw) and its state dumped (optional)
##   RS_RECEIVER_SHOT_FINAL      1 (G6c): after the end record, shoot the last applied state once
##                               more (shots/final.png, a shot with "final": true and that
##                               transaction's seq and frame) before closing
##   RS_RECEIVER_RECEIVED_OUT    absolute path of the received bytes (default <dirname>/received.rs24)
##   RS_RECEIVER_RECEIVED_MAX_BYTES  (G7k) store at most this many received bytes in the received
##                               file (default: all); the stream report's received_truncated says so
##   RS_RECEIVER_INBOUND_BYTES   WebSocketPeer.inbound_buffer_size, set before connecting
##                               (default 16777216)
##   RS_RECEIVER_CREDIT_STAGE    submitted (default) or applied; forced to applied under --headless,
##                               where frame_post_draw never fires
##   RS_RECEIVER_CONNECT_TIMEOUT milliseconds to reach STATE_OPEN (default 10000), counted in
##                       time the receiver ran: each frame callback adds at most 1000, so a
##                       freeze does not use it up. A reconnect's retries share one total.
##   RS_RECEIVER_STALL           <step>:<ms> (G1d): after the shot for <step>, block the main loop
##                               <ms> (OS.delay_msec, an INJECTED receiver delay, not GPU work)
##                               before the `submitted` ack
##   RS_RECEIVER_RECONNECT       <step> (G1d): after the shot for <step> (and its submitted ack),
##                               close with 1000, free every RID the applier made, and connect
##                               again: a fresh session on received-2.rs24
##   RS_RECEIVER_RECONNECT_MEMORY drop (default) or keep: what
##                               the payloads held in memory do across RS_RECEIVER_RECONNECT.
##                               drop: connection 2 takes them from its inline records, the
##                               cache directory or a fetch; keep: they stay (content-addressed,
##                               already verified by hash), so only payloads in neither memory nor
##                               the cache directory are fetched. live.reconnect records the mode
##                               and the hashes in memory and in the cache at that moment
##   RS_RECEIVER_RECONNECT_ON_LOSS 1 (as amended): a connection that
##                               closes without an end record, other than a host 1002/1008/1009
##                               close, after a session (a frozen page's socket: 1006 on resume)
##                               is recovered as RS_RECEIVER_RECONNECT's part 2 (dispose, a fresh
##                               session on the next connection) instead of live-disconnected, at
##                               most LOSS_RECONNECTS_MAX times; live.loss_reconnects records each.
##                               A 3D stream that ends after losing an accepted picture, with no
##                               later picture settled, fails live-disconnected.
##                               --rigid3d=3 reconnects after any loss or error, without a limit,
##                               and does so unless RS_RECEIVER_RIGID3D_OBSERVATIONS is set
##   RS_RECEIVER_RESYNC          <step> (G1d): refuse the first transaction in that step's window
##                               unapplied, send `resync` for it, and ignore patches until a full
##                               transaction arrives
##   RS_RECEIVER_ALLOW_LAN       "1" lets RS_RECEIVER_URL be
##                               ws://<IPv4>:<port>/... (the gate 8 lan leg); default: loopback only
##   RS_RECEIVER_WT_URL          https://127.0.0.1:<port>/render-stream or https://[::1]:<port>/...:
##                               the session and its resource GETs go over WebTransport instead,
##                               and RS_RECEIVER_URL must be unset. RS_RECEIVER_ALLOW_LAN=1 also
##                               accepts https://<IPv4>:<port>/...
##   RS_RECEIVER_WT_CERT_SHA256  the accepted certificate's SHA-256, 64 hex digits (several
##                               comma-separated); required with RS_RECEIVER_WT_URL
##   RS_RECEIVER_TOKEN_FILE      absolute path to a file with the 64-digit lowercase hex bearer
##                               token, sent in the hello and on each resource GET
##   RS_RECEIVER_PROTOCOL        Must be 24 when set. The receiver offers render-stream.24
##                               and sends a render-stream/24 hello.
##   RS_RECEIVER_CREDIT_WINDOW   The credit window to request (1 to 8, default 2).
##   RS_RECEIVER_LIVE_CODING     Unset offers "zstd-base,zstd"; "zstd" offers per-message zstd
##                               and "off" omits the offer. A coding error with a seq causes a
##                               resync, and skipped patches are neither accepted nor acked.
##   RS_RECEIVER_CANVAS2D        "1" offers canvas2d in the hello (default off; not with rigid3d).
##   RS_RECEIVER_MANIFEST_SHA256 64 lowercase hex digits, sent in the hello and recorded in applied.json
##
##   RS_RECEIVER_LATE_POLL       1 moves the socket read,
##                               the fetch poll and the apply from _process to
##                               RenderingServer.frame_pre_draw (the same main-loop iteration, just
##                               before its draw); the `submitted` ack stays at that frame's
##                               frame_post_draw. Unset (default) or 0: _process, exactly as before.
##                               Rendered only: under --headless nothing draws, so it is a usage
##                               error there. applied.json `live.late_poll` is true only when set.
## (dpr_milli = round(scale * 1000)); a headless receiver sends the project's viewport size and 1000.
## The three G1d options need a shot window for their step.
## On open it sends `hello`. Each binary message is appended to the received file, framed (the
## first is the magic and the session, every later one exactly one record), decoded and accepted
## (the core resolves patches) and acked `received` (a resource record is kept, not acked). The newest accepted transaction is
## applied at most once per _process and acked `applied`; at the next frame_post_draw a due shot is
## taken and the `submitted` ack sent. `presented` is unavailable in Godot and never guessed. The
## end record finishes the run; a close without it is replay-failure live-disconnected, a host
## `error` message replay-failure host-error.
##
## Every record is decoded and validated completely, and patches resolved, by the shared Rust core
## (RsRustApplier) before it makes any RenderingServer call for it; the core then reconciles the
## RESOLVED state with its own mirror. A failure
## writes applied.json with status replay-failure and quits with 3. A clean end record writes
## status ok and quits with 0. A usage error (missing or malformed environment, or an unsupported
## mode) quits with 2 and writes nothing.
##
## applied.json is render-stream-receiver-applied/4: /3's shape,
## each transaction's `resources` gaining meshes_created, meshes_rebuilt, surface_updates,
## mesh_upload_bytes and skipped_mesh_commands (and the entry mesh_commands), a top-level
## `mesh_uploads` list ({stream, seq, id, op: create|rebuild|update|free|custom_aabb, surfaces,
## buffers, bytes}) and mesh totals in resources_summary; state dumps gain `meshes`.
## render-stream-receiver-applied/5: /4's shape, each
## transaction's `resources` gaining shaders_created, shader_code_sets, shader_payload_fetches,
## materials_created, param_sets and instance_param_sets (their totals in resources_summary too),
## fetches of GRP1 payloads with kind "shader", `unsupported` gaining the receiver's own
## shader-withheld entries; state dumps of a /5 stream gain the canvases' `modulate`, the items'
## `material`, `use_parent_material` and `instance_params`, and the `shaders` and `materials`
## tables, all in their resolved shapes and key order.
## render-stream-receiver-applied/6: /5's shape; `viewport` gains
## presentation_size, window_size, oversampling, presentation_check (ok | mismatch |
## skipped-headless) and stretch_applied; each transaction's `resources` (and resources_summary)
## gains canvases_created, canvas_attach (viewport_attach_canvas and viewport_remove_canvas calls)
## and canvas_stacking_sets; `unsupported` gains the receiver's own typed session entries
## (presentation-mismatch, oversampling-mismatch, stretch-mode: seq null, item null, name
## "viewport"); state dumps of a /6 stream carry each canvas's `layer` and `sublayer`.
## render-stream-receiver-applied/7 : /6's shape plus a top-level
## `receiver` block {kind: native, build_sha256 (RS_RECEIVER_BUILD_SHA256, else
## null), manifest_sha256 (RS_RECEIVER_MANIFEST_SHA256, else null), protocol, credit_window (1 in
## live mode, null in file mode)}.
##
## Core (both modes): RsRustApplier -- the shared Rust core,
## render-stream/rs-core, through the GDExtension adapter receiver/ext/ -- decodes,
## validates, resolves and applies in native code, apply as RenderingServer ptrcalls for what
## changed; this script keeps configuration, I/O, evidence and shots. G7gd (2026-10-21) removed
## the GDScript decoder and applier, so it is the only core; applied.json's `receiver` block still
## records it as `core` ("rust").
##   RS_RECEIVER_CORE       unset or rust; any other value is a usage error (G7gd)
##   RS_RECEIVER_HSR        off (default) | skip-covered-readers: hide proven covered screen readers.
##   RS_RECEIVER_CORE_EXT   the adapter's .gdextension (default res://ext/rs_core.gdextension,
##                          built by scripts/build-rs-core-ext.sh); a missing or unloadable
##                          adapter is a usage error
## State dumps are the core's resolved `state` in render-stream-2.ts's form (the same keys;
## numbers as JavaScript prints them), which statesEqual() compares.
##
## Configuration: RsConfig.get_env() reads the environment, then --rs-env=NAME=VALUE after --.
##
## Stretch (G6b, Q5): at the session, before any item exists, a `canvas_items` session makes the
## receiver's own window adopt the session's stretch (content_scale_mode, _aspect, _stretch,
## _size = logical_size, _factor), so the engine computes the reference's stretch transform and
## oversampling. `disabled` keeps the project's settings; `viewport` is typed `stretch-mode` and
## drawn with the receiver's own settings. Then (1) the root window size must equal
## presentation_size, else `presentation-mismatch`, and (2) the root viewport's oversampling must
## equal font_oversampling (float32), else `oversampling-mismatch`; both still draw, and a
## headless receiver skips both. (3) The visible rect must equal logical_size (viewport-mismatch,
## a replay failure, as before). RS_RECEIVER_SABOTAGE=ignore-presentation keeps stretch disabled
## whatever the session says and skips (3), so it presents the top-left of the logical frame at
## scale 1 (it exists only to fail pixel checks).

## The applied host picture, independently of local redraws or statistics.
signal movement_applied(frame: int, sequence: int)
## The current picture lost continuity. Its roots and poses are already invalid.
signal movement_invalidated

## Input echo (render-stream.md "Input echo"): once per tag minted by
## RsLiveClient.take_tap_echo(), when the first picture showing the tap's effect was drawn.
## `basis` is "presented" when the game marked the effect before capture, else "estimate" (the
## first picture drawn after the host delivered the tap). Times are Time.get_ticks_usec().
signal input_presented(run: int, seq: int, tap_us: int, present_us: int, basis: String)

## Opt in before entering the tree when this receiver owns its Window's presentation.
## Fits the host content rect with letterbox, directly in the window's render target.
@export var fit_presentation: bool = false

## Render a hosted SubViewport at a fraction of the host content resolution.
## The visible rect and emitted input remain in full presentation pixels.
## Plain SubViewport.push_input(event) takes render target pixels.
@export var backing_scale: float = 1.0:
	set(value):
		if not is_finite(value) or value <= 0.0 or value > 1.0 or value == backing_scale:
			return
		backing_scale = value
		if _presentation_done and is_inside_tree():
			_apply_subviewport_scale()

const SCHEMA: String = "render-stream-receiver-applied/7"
const EXIT_OK: int = 0
const EXIT_USAGE: int = 2
const EXIT_REPLAY_FAILURE: int = 3
# render-stream.md "Limits and validation": the /13 codes a live receiver resyncs on (reason
# `coding`): predict-check (W13d) and the zero-run codes (W13r).
const _PREDICT_ERROR_CODES: Array[String] = ["predict-check", "zr-length", "zr-noncanonical"]
## RS_RECEIVER_SABOTAGE's accepted values.
const SABOTAGES: Array[String] = ["reupload", "ignore-cache", "wrong-http-token", "ignore-clip", "clip-before-clear", "drop-msdf", "ignore-set-transform", "ignore-clip-ignore", "ignore-nine-patch-axis", "drop-mesh-surface", "stale-mesh", "refuse-canvas-texture", "ignore-material", "ignore-canvas-modulate", "stale-param", "stale-texture", "ignore-canvas-stacking", "screen-copy-per-reader", "vertex-flat-varyings", "shader-time-frozen", "skip-global-set", "drop-canvas-group", "full-backbuffer-copy", "ignore-presentation", "no-evict", "verify-in-frame", "stale-dynamic-rx", "no-prune", "evict-carried", "ignore-released", "undrawn-multimesh", "ignore-identity-transform", "undrawn-particles", "undrawn-particle-items", "ignore-particle-emits", "drop-particles-restart", "gl-particle-colors", "no-subparticle-stub", "no-process-variants", "no-predict-reset"]
## The six per-transaction `resources` counters render-stream-receiver-applied/5 adds (G55d).
const MATERIAL_COUNTERS: Array[String] = ["shaders_created", "shader_code_sets", "shader_payload_fetches", "materials_created", "param_sets", "instance_param_sets"]
## The three per-transaction `resources` counters render-stream-receiver-applied/6 adds (G6b).
const CANVAS_COUNTERS: Array[String] = ["canvases_created", "canvas_attach", "canvas_stacking_sets"]
## CG1: the core's canvas_item_set_canvas_group_mode and
## canvas_item_set_copy_to_backbuffer calls, in each transaction's `resources` and in
## resources_summary of a /10 stream only (every older report keeps its shape).
const BACKBUFFER_COUNTERS: Array[String] = ["canvas_group_sets", "backbuffer_copy_sets"]
const SKIP_READER_COUNTERS: Array[String] = ["skip_readers_considered", "skip_readers_evaluated", "skip_readers_hidden", "skip_occluder_proofs", "skip_claims_computed", "skip_dirty_seen", "skip_dirty_local_rejects"]
## File mode carries exactly one stream; transactions and shots name it as stream 1. Live mode
## numbers its connections from 1 (a second one after an RS_RECEIVER_RECONNECT).
const FILE_STREAM: int = 1
const DEFAULT_INBOUND_BYTES: int = 16777216
const DEFAULT_CONNECT_TIMEOUT_MS: int = 10000
## How long the receiver waits for the host's close after the end record before closing itself.
const CLOSE_WAIT_MS: int = 2000
## The most one frame callback adds to the connecting time.
const CONNECT_STEP_MAX_MS: int = 1000
const RIGID3D_SUBMIT_TIMEOUT_US: int = 5_000_000
## Version 3: the waits before the connections that follow a loss, the last one repeated.
const RIGID3D_RECONNECT_WAITS_MS: Array[int] = [1000, 2000, 4000, 8000, 10000]
## A connection that was open this long starts those waits again. A picture is no sign of a good one:
## an error can follow each connection's first, for example a payload that never matches its hash.
const RIGID3D_STEADY_MS: int = 10000
## A 3D session's quit timer waits no longer than the fetch timeout plus this.
const RIGID3D_QUIT_MARGIN_US: int = 10_000_000
## Opens the detail of a 3D failure after the quit timer.
const RIGID3D_QUIT_CONTEXT: String = "the quit timer had ended the session; "
const RIGID3D_REPLAY_FILLER_BYTES: int = 16_384
const RIGID3D_REPLAY_MAX_FILLER_FRAMES: int = 512
const RIGID3D_REPLAY_TIMEOUT_HIGH_WATER: int = 3 * 1024 * 1024
## RS_RECEIVER_RECONNECT_ON_LOSS: the most lost connections one run reconnects after.
const LOSS_RECONNECTS_MAX: int = 3

var _data := PackedByteArray()
var _records: Array[Dictionary] = []
var _next_record: int = 0
var _applier: RsRustApplier = null
var _recording_path: String = ""
var _out_path: String = ""
var _shot_dir: String = ""
var _state_dir: String = ""
var _shot_seqs: Array[int] = []
var _state_seqs: Array[int] = []
var _state_paths: Dictionary[String, String] = {}
var _busy: bool = false
var _finished: bool = false
var _last_applied_seq: int = 0
var _previous_unsupported: Dictionary[String, bool] = {}
var _report: Dictionary = {}
var _viewport_report: Dictionary = {}
var _stream_report: Dictionary = {}
var _streams: Array[Dictionary] = []
var _transactions: Array[Dictionary] = []
var _shots: Array[Dictionary] = []
var _unsupported: Array[Dictionary] = []
# Resources (G2b2).
var _cache := RsResourceCache.new()
var _cache_report: Variant = null
var _fetches: RsRowLog = RsRowLog.new()
var _uploads: RsRowLog = RsRowLog.new()
var _mesh_uploads: RsRowLog = RsRowLog.new()
var _fetched_hashes: Dictionary[String, bool] = {}
var _summary: Dictionary = {
	"distinct_fetched": 0, "fetched_bytes": 0, "cache_hits": 0, "uploads": 0, "upload_bytes": 0,
	"meshes_created": 0, "meshes_rebuilt": 0, "surface_updates": 0, "mesh_upload_bytes": 0,
	"shaders_created": 0, "shader_code_sets": 0, "shader_payload_fetches": 0, "materials_created": 0,
	"param_sets": 0, "instance_param_sets": 0,
	"canvases_created": 0, "canvas_attach": 0, "canvas_stacking_sets": 0,
	# unconditionally present (memory eviction needs
	# no RS_RECEIVER_CACHE_DIR), synced from _cache's own counters at _write_report().
	"evictions_memory": 0, "evictions_disk": 0, "refetch_after_evict": 0,
	"hints_received": 0, "prefetched_files": 0, "prefetched_bytes": 0,
	"prefetch_failed": 0, "prefetched_needed": 0,
}
# Per connection: hint order, selected payloads already attempted, and bytes completed or reserved.
var _prefetch_budget: int = 0
var _prefetch_spent: int = 0
var _prefetch_reserved: int = -1  # -1 means no GET; a selection can announce zero bytes.
var _prefetch_hints: Array[Dictionary] = []
var _prefetch_tried: Dictionary[String, bool] = {}
var _prefetch_stored: Dictionary[String, bool] = {}
var _prefetch_writing: bool = false
var _prefetch_first_applied: bool = false
var _prefetch_disabled: bool = false
var _prefetch_log_pending: bool = false
var _prefetch_used_logged: bool = false
## G55d: "<stream>:<shader id>:<hash>" of every shader-withheld skip already reported.
var _withheld_reported: Dictionary[String, bool] = {}
var _fetch_delay_ms: int = 0
var _fetch_timeout_ms: int = 10000
var _inline_since_applied: int = 0
# Perf instrumentation (G6r, Q5 "Perf"): RS_RECEIVER_PERF_OUT (absolute perf.json path, unset:
# off) and RS_RECEIVER_LOG (full default | summary, drops _transactions from applied.json).
var _perf: RsPerf = null
var _perf_out_path: String = ""
var _perf_flush_ms: int = 0
var _perf_flush_due_ms: int = 0
var _quit_after_s: int = 0
var _live_first_applied_us: int = -1
var _log_mode: String = "full"
var _perf_headless: bool = false
# G7o3: RS_RECEIVER_PERF_SAMPLES=1 (file mode, with RS_RECEIVER_PERF_OUT): perf.json also lists each
# transaction's timings (`samples`: seq, decode, payload verify, provide, plan, execute, stats and
# apply, in us), for a per-transaction profile. Off by default: a soak's list would grow unbounded.
var _perf_samples: bool = false
## P3-HX: RS_RECEIVER_RSS_EVERY=N (file mode, a diagnostic; 0/unset = off) logs one memory line
## every N applied transactions: process RSS, the engine's tracked static memory, the cache's
## in-memory payload bytes, the receiver's evidence rows and the resident RIDs.
var _rss_every: int = 0
var _payload_totals: Dictionary = {}
var _last_decode_us: int = 0
# G6c: RS_RECEIVER_SHOT_FINAL=1 (live): after the end record, one more shot of the last applied
# state (`final.png`) before the receiver closes.
var _shot_final: bool = false
var _final_shot_done: bool = false
var _last_applied_frame: int = -1
var _fetch_kind: String = ""
## Local /24 playback options. Set before adding the receiver to the tree.
var parameters_only: bool = false
## Holds every material shader's TIME at the first value applied while on. Unlike the options
## above it can change during play, from the next transaction. Independent of static_particles.
var static_shaders: bool = false:
	set(value):
		static_shaders = value
		if _applier != null:
			_applier.set_static_shaders(value)
## Warm GPU emitters once and hold them until a restart or configuration change.
## One-shots disappear on the first apply after their burst ends. CPU particles stay live.
## Changes take effect on the next apply. Switching off restarts live simulation.
var static_particles: bool = false:
	set(value):
		static_particles = value
		if _applier != null:
			_applier.set_static_particles(value)
## Assign before connecting, even when starting off, to request the background group.
## Leave unset to omit it. A first assignment after negotiation cannot change that session.
var _background_requested: bool = false
var static_background: bool = false:
	set(value):
		if _applier != null and not _applier.set_static_background(value, get_viewport()):
			return
		_background_requested = true
		static_background = value
		if _client != null:
			_client.request_background = true
## Offer `canvas2d` to the host (also RS_RECEIVER_CANVAS2D=1): global shader parameters, canvas
## texture maps and the root view. Set before adding the receiver to the tree. A file replay takes
## the grant from its session record whatever this says.
var canvas2d: bool = false
var _movement_active: bool = false
var reject_resource_redirects: bool = false
var _fetcher: RsResourceFetcher = null
## The transaction waiting for its fetches: {entry, meta, resources (its fetch counters so far)}.
var _pending_apply: Dictionary = {}
## How long one frame may spend checking and uploading what a state needs before it is applied.
## The frame passes this by the one payload it is at.
const LOAD_BUDGET_US: int = 33000
var _load_budget_us: int = LOAD_BUDGET_US
var _delivery: String = ""
var _sabotage: String = ""
var _hsr_enabled: bool = false
var _ablate: String = ""
var _ablation: Array = []
var _digest_none: bool = false

# Live mode.
var _live: bool = false
## G7r: RS_RECEIVER_LATE_POLL=1 (_process_live runs from frame_pre_draw instead of _process).
var _late_poll: bool = false
## G8kz: the Accept-Encoding value the native fetcher sends ("" = none).
var _accept_encoding: String = "zstd, gzip"
var _client: RsLiveClient = null
var _live_report: Dictionary = {}
var _live_phase: String = ""  # connecting | streaming | draining
var _deadline_msec: int = 0
var _url: String = ""
var _credit_stage: String = "submitted"
var _inbound_bytes: int = DEFAULT_INBOUND_BYTES
var _received_path: String = ""
var _received_file: FileAccess = null
## G7k (Q10 soak): RS_RECEIVER_RECEIVED_MAX_BYTES caps what is mirrored into `_received_path`
## (-1: no cap, the default). Once the cap is reached, later messages still count toward
## received_bytes and the stream report marks received_truncated.
var _received_cap: int = -1
var _received_stored: int = 0
## G6s (live-buffer trim): `_data` holds at most the one message currently being decoded
## (the core reads a record at an offset local to `_data`, so nothing more is needed); the
## current connection's received byte count, which used to read `_data.size()`, is tracked here
## instead. The whole-stream sha256 is read back from
## `_received_path` -- an exact mirror of `_data`'s old content, flushed every message -- once
## per connection at its end, rather than hashed incrementally on the hot per-message path (
## incremental HashingContext.update() is a measurable
## slowdown; a once-per-connection file read-back costs nothing there).
var _data_received_bytes: int = 0
var _session_seen: bool = false
var _stream_id: String = ""
## Input echo: the statistics run (0: off, no echo work at all) and the newest applied
## transaction the pending presentation hook reports through.
var _echo_run: int = 0
var _echo_through: int = 0
var _windows: Array[Dictionary] = []  # {step, from, to, shot: bool}
var _waiting: Array[Dictionary] = []  # accepted, not yet applied: {entry, meta}
var _submit_pending: bool = false
## Godot refused a variant's upload in the last apply: one more apply of the same state, with no
## transaction, uploads its fallback (a transaction applied first does it instead).
var _fallback_due: bool = false
## G7q (credit window 2): the window the session granted
## (publication.credit_window; 1 below /7). At 2 the host may have a second transaction in flight,
## so several accepted transactions can wait for one apply: the resolved state is the newest's, so
## the newest is applied and drawn and the older ones are folded into it (`_coalesced`), each acked
## `applied` with it and `submitted` at its draw (`_coalesced_drawn`), in seq order. At window 1
## nothing is ever folded: the older-waiting path stays exactly what it was.
var _granted_window: int = 1
var _coalesced: Array[Dictionary] = []
var _coalesced_drawn: Array[Dictionary] = []
var _end_seen: bool = false
var _acks_sent: Dictionary = {"received": 0, "applied": 0, "submitted": 0}
var _closing_by_receiver: bool = false
var _received_base: String = ""  # stream 1's received path; stream n inserts "-<n>"
var _connect_timeout_ms: int = DEFAULT_CONNECT_TIMEOUT_MS
## Running time spent on the current logical connect, and when it was last counted.
var _connect_ran_msec: int = 0
var _connect_counted_msec: int = 0
## G2e: the bearer token read from RS_RECEIVER_TOKEN_FILE, or "" when unset (no auth).
var _token: String = ""
## the delivery preference and the GPU families this
## receiver states (RS_RECEIVER_TEXTURE_ENCODINGS, RS_RECEIVER_GPU_FORMAT_MASK); gpu_formats is
## detected once the renderer exists (_new_applier).
const GPU_FAMILIES: Array[String] = ["s3tc", "bptc", "rgtc", "etc2", "astc"]
const TEXTURE_ENCODINGS: Array[String] = ["block", "uastc", "etc1s", "astc", "decoded"]
var _texture_encodings: String = "block,astc,uastc,decoded"
## G8ku: RS_RECEIVER_VARIANT_POLICY and RS_RECEIVER_TRANSCODE_LOG.
var _variant_upgrade: bool = false
var _transcode_log: bool = false
var _transcodes: Array[Dictionary] = []
## each uastc variant whose transcode failed and each astc variant refused, {stream, seq,
## hash, fallback}: the entry went on with D3's next preference (`decoded` at last).
var _variant_fallbacks: Array[Dictionary] = []
var _gpu_format_mask: Array[String] = []
var _gpu_formats: String = "none"
## The renderer's largest texture side, stated beside an `astc` offer; 0 when unknown.
var _max_texture_side: int = 0
var _gpu_formats_detected: String = "none"
var _credit_window: int = 1
var _manifest_sha256: String = ""
## The live connection being read: 1, then 2 after a reconnect. Transactions, shots and state
## dumps name it as their stream.
var _conn_index: int = 1
# G7k (D15 startup marks): each fires once, on connection 1 only (a reconnect's later connections
# are G7u's concern, not a startup leg's).
var _marked_first_applied: bool = false
var _marked_first_submitted: bool = false
# G1d options (-1: off).
var _stall_step: int = -1
var _stall_ms: int = 0
var _reconnect_step: int = -1
var _reconnect_due: bool = false
var _reconnecting: bool = false
## RS_RECEIVER_RECONNECT_MEMORY (G6l): "drop" (G2c2's rule) or "keep".
var _reconnect_memory: String = "drop"
## RS_RECEIVER_RECONNECT_ON_LOSS (G7u).
var _reconnect_on_loss: bool = false
var _loss_reconnects: Array = []
## The record the next connection's dispose and connect attempts fill: live.reconnect (a scheduled
## RS_RECEIVER_RECONNECT) or the newest live.loss_reconnects entry.
var _reconnect_record: Dictionary = {}
var _resync_step: int = -1
var _resync_done: bool = false
var _awaiting_full: bool = false
## W11d: the /11 hello's live_coding offer ("" sends none), whether this connection decodes, and
## the coding resyncs asked; the closed connections' coding stats.
var _live_coding: String = "zstd-base,zstd"
var _coding_on: bool = false
var _coding_resyncs: int = 0
## W13d: the `predict-check` resyncs this receiver asked (live /13; also counted in
## `_coding_resyncs`, as they are W11t's `coding` resyncs).
var _predict_resyncs: int = 0
var _coding_reports: Array[Dictionary] = []
## W11d (render-stream.md "Resource record"): the /11 store evidence, over the whole replay
## (bounded; per transaction only under a full log): the most memory entries after an apply, the
## most beyond |names(S)| + |C|, and the hashes released.
var _w11: Dictionary = {}
## W11e: the previous applied transaction's resolved `unsupported` list (_note_applied).
var _previous_unsupported_list: Array = []
## `canvas2d`: the session has the grant.
var _canvas2d_granted: bool = false


var _rigid3d: RsRigid3DView
var _rigid3d_observer: RsRigid3DObserver
var _rigid3d_picture: Dictionary = {}
var _rigid3d_post_draw: Callable
var _rigid3d_draw_suspended: bool = false
var _rigid3d_disconnect_started: bool = false
var _rigid3d_end_revoked: bool = false
## Set when a 3D connection is first seen closing after its end record, with what was then
## unfinished ("" when every accepted picture was settled).
var _rigid3d_end_close_seen: bool = false
var _rigid3d_end_unfinished: String = ""
## A 3D session's quit timer: its due time, the first apply plus RS_RECEIVER_QUIT_AFTER_S (0 while
## not due), and the end of the last completed fetch queue.
var _rigid3d_quit_us: int = 0
var _rigid3d_quit_fetch_us: int = 0
## Set at the first sight of a 3D connection's loss, once per connection.
var _rigid3d_loss_seen: bool = false
## What a lost 3D connection left unsettled, until a later picture is settled.
var _rigid3d_lost_unsettled: String = ""
var _rigid3d_replay_close_hold_us: int = 0
var _rigid3d_fault: String = ""
var _rigid3d_fault_seq: int = 0
var _rigid3d_submit_entry: Dictionary = {}
var _rigid3d_submit_png: String = ""
var _rigid3d_submit_generation: int = 0
var _rigid3d_submit_deadline_us: int = 0
var _rigid3d_submit_drained: bool = false
var _rigid3d_replay_filler_frames: int = 0
var _rigid3d_replay_filler_wire_bytes: int = 0
var _rigid3d_replay_partial_wire_bytes: int = 0
var _rigid3d_replay_deadline_held: bool = false
var _rigid3d_replay_submit_waiting: bool = false
var _rigid3d_replay_resume_path: String = ""
## 0 for an ordinary receiver, 1 for `--rigid3d`, 3 for `--rigid3d=3`.
var _rigid3d_version: int = 0
## Version 3: the world names its meshes and textures, which are fetched by hash. Pictures are drawn
## at once, without what is missing, and stay after an error or a lost connection.
var _rigid3d_shows_missing: bool:
	get:
		return _rigid3d_version == 3
## Version 3: the accepted picture on screen ({} without one on this connection), whether something
## it lacked has arrived since, and the fetch counters for the next apply.
var _rigid3d_shown: Dictionary = {}
var _rigid3d_redraw_due: bool = false
var _rigid3d_fetched: Dictionary = {}
var _rigid3d_redraws: int = 0
## Version 3: the connection's first picture is still to replace the last connection's.
var _rigid3d_session_due: bool = false
## Version 3: the connections lost in a row that were not open for RIGID3D_STEADY_MS, when the
## newest one opened (0 while none is open), and the last loss.
var _rigid3d_losses: int = 0
var _rigid3d_opened_ms: int = 0
var _rigid3d_loss: Dictionary = {}
var _rigid3d_option_error: String = ""


func _init() -> void:
	_parse_rigid3d_option()
	if _rigid3d_version != 0:
		parameters_only = true
		reject_resource_redirects = true
		_rigid3d = RsRigid3DView.new()


## `--rigid3d` is version 1, `--rigid3d=3` is version 3. _ready() refuses any other value, and both
## forms together.
func _parse_rigid3d_option() -> void:
	var offers := PackedStringArray()
	for arg: String in OS.get_cmdline_user_args():
		if (arg == "--rigid3d" or arg.begins_with("--rigid3d=")) and not offers.has(arg):
			offers.append(arg)
	if offers.is_empty():
		return
	if offers.size() == 1 and offers[0] == "--rigid3d":
		_rigid3d_version = 1
	elif offers.size() == 1 and offers[0] == "--rigid3d=3":
		_rigid3d_version = 3
	else:
		_rigid3d_option_error = "rigid3d takes --rigid3d (version 1) or --rigid3d=3, got %s" % " ".join(offers)


func _ready() -> void:
	set_process(false)
	var mode: String = RsConfig.get_env("RS_RECEIVER_MODE").strip_edges()
	if _rigid3d_option_error != "":
		_log("error: %s" % _rigid3d_option_error)
		_quit(EXIT_USAGE)
		return
	if _rigid3d != null:
		_log("rigid3d version %d" % _rigid3d_version)
	if _rigid3d != null and (mode != "live" or not parameters_only or not reject_resource_redirects):
		_log("error: rigid3d requires live mode, parameters_only and reject_resource_redirects")
		_quit(EXIT_USAGE)
		return
	if mode == "live" or (_client != null and not _client.descriptor.is_empty()):
		_ready_live()
		return
	if mode != "" and mode != "file":
		_log("error: RS_RECEIVER_MODE must be file or live (got %s)" % JSON.stringify(mode))
		_quit(EXIT_USAGE)
		return
	_recording_path = RsConfig.get_env("RS_RECEIVER_RECORDING")
	_out_path = RsConfig.get_env("RS_RECEIVER_OUT")
	if _out_path == "" or not _out_path.is_absolute_path():
		_log("error: RS_RECEIVER_OUT must be an absolute applied.json path (got %s)" % JSON.stringify(_out_path))
		_quit(EXIT_USAGE)
		return
	_shot_dir = _out_path.get_base_dir().path_join("shots")
	_state_dir = _out_path.get_base_dir().path_join("state")
	if not _parse_seqs("RS_RECEIVER_SHOT_SEQS", _shot_seqs) or not _parse_seqs("RS_RECEIVER_STATE_SEQS", _state_seqs):
		_quit(EXIT_USAGE)
		return
	if not _parse_resource_env(false):
		_quit(EXIT_USAGE)
		return
	if not _parse_perf_env() or not _parse_core_env() or not _parse_delivery_env():
		_quit(EXIT_USAGE)
		return

	var display_server: String = _init_report("file")
	if not _open_cache():
		return
	_log("mode file, recording %s, out %s, shot seqs %s, state seqs %s, display %s" % [_recording_path, _out_path, str(_shot_seqs), str(_state_seqs), display_server])

	if _recording_path == "" or not _recording_path.is_absolute_path() or not FileAccess.file_exists(_recording_path):
		_fail(null, "recording-unreadable", "RS_RECEIVER_RECORDING is not an absolute path to an existing file: %s" % JSON.stringify(_recording_path))
		return
	_data = FileAccess.get_file_as_bytes(_recording_path)
	if _data.is_empty() and FileAccess.get_open_error() != OK:
		_fail(null, "recording-unreadable", "cannot read %s: %s" % [_recording_path, error_string(FileAccess.get_open_error())])
		return
	var sha256: String = RsWire.sha256_hex(_data)
	_report["recording"] = {"path": _recording_path, "sha256": sha256, "bytes": _data.size()}
	_stream_report = {
		"stream_id": null,
		"connection": null,
		"received_path": _recording_path,
		"received_sha256": sha256,
		"received_bytes": _data.size(),
		"end_seen": false,
		"closed_by": null,
		"close_code": null,
	}
	_streams.append(_stream_report)

	# Framing first, over the whole file: a framing error stops everything before any RS call.
	var split: Dictionary = RsWire.split_records(_data)
	var split_errors: PackedStringArray = split["errors"]
	if split_errors.size() > 0:
		_fail_with_error(null, split_errors[0])
		return
	_records = split["records"]
	if _records.is_empty():
		_fail_with_error(null, RsWire.err("missing-session", "the recording has no records"))
		return

	_new_applier()
	if _perf != null:
		_perf.enable_render_time_measurement(get_viewport().get_viewport_rid())
	var raw: Dictionary = _records[_next_record]
	_next_record += 1
	if not _begin_session(_accept_session(_data, RsWire.as_int(raw["offset"]))):
		return
	set_process(true)


## Shared report skeleton. Returns the display server name.
func _init_report(mode: String) -> String:
	var display_server: String = DisplayServer.get_name()
	var visible_size: Vector2 = get_viewport().get_visible_rect().size
	_viewport_report = {
		"display_server": display_server,
		"size": [int(visible_size.x), int(visible_size.y)],
		# Decided once the session's logical_size is known; null until then.
		"size_check": "skipped-headless" if display_server == "headless" else null,
		"logical_size": null,
		"canvas_transform": [],
		# G6b (render-stream-receiver-applied/6): decided at the first session.
		"presentation_size": null,
		"window_size": null,
		"oversampling": null,
		"presentation_check": null,
		"stretch_applied": false,
	}
	_report = {
		"schema": SCHEMA,
		"receiver": {
			"kind": "native",
			"build_sha256": _env_or_null("RS_RECEIVER_BUILD_SHA256"),
			"manifest_sha256": _env_or_null("RS_RECEIVER_MANIFEST_SHA256"),
			"protocol": RsWire.PROTOCOL,
			# The live session's publication.credit_window replaces this initial value.
			"credit_window": 1 if mode == "live" else null,
			# G7xn: which core decoded and applied; the Rust core is the only one since G7gd.
			"core": "rust",
		},
		"mode": mode,
		"recording": null if mode == "live" else {"path": _recording_path, "sha256": null, "bytes": null},
		"session_id": null,
		"streams": _streams,
		"status": "replay-failure",
		"failure": null,
		"end_seen": false,
		"viewport": _viewport_report,
		# RS_RECEIVER_LOG=summary (G6r) drops this array (shots and failures stay); _transactions
		# itself is never appended to under summary mode either, so neither grows unbounded.
		"transactions": null if _log_mode == "summary" else _transactions,
		"shots": _shots,
		"shots_missed": [],
		"unsupported": _unsupported,
		"live": null,
		# G2b2 (render-stream-receiver-applied/3). G6s:
		# RS_RECEIVER_LOG=summary drops these too (resources_summary keeps the totals), the same
		# rule as "transactions" above; _fetches/_uploads/_mesh_uploads are never appended to
		# under summary mode either, so none of the three grows unbounded over a long soak.
		"cache": null,
		"fetches": null if _log_mode == "summary" else _fetches,
		"uploads": null if _log_mode == "summary" else _uploads,
		"transcodes": _transcodes,
		"variant_fallbacks": _variant_fallbacks,
		# G5e (render-stream-receiver-applied/4).
		"mesh_uploads": null if _log_mode == "summary" else _mesh_uploads,
		"resources_summary": _summary,
	}
	return display_server


## RS_RECEIVER_CACHE_DIR / _CACHE_MODE / _STORE_DIR / _FETCH_TIMEOUT_MS / _FETCH_DELAY_MS /
## _SABOTAGE. Logs and returns false when one is malformed (a usage error). The store directory
## is a file-mode variable.
func _parse_resource_env(live: bool) -> bool:
	var cache_dir: String = RsConfig.get_env("RS_RECEIVER_CACHE_DIR").strip_edges()
	if cache_dir != "" and not cache_dir.is_absolute_path():
		_log("error: RS_RECEIVER_CACHE_DIR must be absolute (got %s)" % JSON.stringify(cache_dir))
		return false
	var cache_mode: String = RsConfig.get_env("RS_RECEIVER_CACHE_MODE").strip_edges()
	if cache_mode == "":
		cache_mode = "fresh"
	if cache_mode != "fresh" and cache_mode != "warm":
		_log("error: RS_RECEIVER_CACHE_MODE must be fresh or warm (got %s)" % JSON.stringify(cache_mode))
		return false
	var store_dir: String = RsConfig.get_env("RS_RECEIVER_STORE_DIR").strip_edges()
	if store_dir != "" and (live or not store_dir.is_absolute_path()):
		_log("error: RS_RECEIVER_STORE_DIR must be an absolute directory, and is file-mode only (got %s)" % JSON.stringify(store_dir))
		return false
	_fetch_timeout_ms = _positive_env("RS_RECEIVER_FETCH_TIMEOUT_MS", 10000)
	if _fetch_timeout_ms < 0:
		return false
	var delay_text: String = RsConfig.get_env("RS_RECEIVER_FETCH_DELAY_MS").strip_edges()
	if delay_text != "":
		if not delay_text.is_valid_int() or delay_text.to_int() < 0:
			_log("error: RS_RECEIVER_FETCH_DELAY_MS must be an integer >= 0 (got %s)" % JSON.stringify(delay_text))
			return false
		_fetch_delay_ms = delay_text.to_int()
	var accept_encoding: String = RsConfig.get_env("RS_RECEIVER_ACCEPT_ENCODING").strip_edges()
	match accept_encoding:
		"", "auto":
			_accept_encoding = "zstd, gzip"
		"zstd", "gzip":
			_accept_encoding = accept_encoding
		"off":
			_accept_encoding = ""
		_:
			_log("error: RS_RECEIVER_ACCEPT_ENCODING must be auto, zstd, gzip or off (got %s)" % JSON.stringify(accept_encoding))
			return false
	var sabotage: String = RsConfig.get_env("RS_RECEIVER_SABOTAGE").strip_edges()
	if sabotage != "" and not SABOTAGES.has(sabotage):
		_log("error: RS_RECEIVER_SABOTAGE must be one of %s (got %s)" % [str(SABOTAGES), JSON.stringify(sabotage)])
		return false
	var library_dir: String = RsConfig.get_env("RS_RECEIVER_SHADER_LIBRARY").strip_edges()
	if library_dir != "" and not library_dir.is_absolute_path():
		_log("error: RS_RECEIVER_SHADER_LIBRARY must be an absolute directory (got %s)" % JSON.stringify(library_dir))
		return false
	# unset is unlimited for both (-1: RsResourceCache's
	# own "no budget" sentinel; 0 is RS_RECEIVER_CACHE_BUDGET_BYTES's literal "unlimited" instead,
	# so it goes through the shared non-negative parser), so every other gate's receiver -- none of
	# which sets either variable -- keeps budgets off and its existing behaviour unchanged.
	var memory_budget_text: String = RsConfig.get_env("RS_RECEIVER_MEMORY_BUDGET_BYTES").strip_edges()
	var memory_budget: int = -1
	if memory_budget_text != "":
		if not memory_budget_text.is_valid_int() or memory_budget_text.to_int() < 0:
			_log("error: RS_RECEIVER_MEMORY_BUDGET_BYTES must be an integer >= 0 (got %s)" % JSON.stringify(memory_budget_text))
			return false
		memory_budget = memory_budget_text.to_int()
	var cache_budget: int = _non_negative_env("RS_RECEIVER_CACHE_BUDGET_BYTES", 0)
	_prefetch_budget = _non_negative_env("RS_RECEIVER_PREFETCH_BYTES", 0) if live and _rigid3d == null else 0
	if cache_budget < 0 or _prefetch_budget < 0:
		return false
	_cache.dir = cache_dir
	_cache.mode = cache_mode
	_cache.store_dir = store_dir
	_cache.library_dir = library_dir
	_cache.ignore_cache = sabotage == "ignore-cache"
	_cache.no_evict = sabotage == "no-evict"
	_cache.memory_budget_bytes = memory_budget
	_cache.cache_budget_bytes = cache_budget
	_sabotage = sabotage
	_ablate = RsConfig.get_env("RS_RECEIVER_ABLATE").strip_edges().trim_prefix("ablate=")
	var warned: Dictionary = {}
	for action: String in _ablate.split(",", false):
		var content_class: String = action.get_slice(":", 1)
		if content_class in ["noop", "covered"] and not warned.has(content_class):
			_log("ablate class unsupported on native: %s" % content_class)
			warned[content_class] = true
	return true


## A non-negative integer environment value, or `fallback` when unset; -1 (after logging) when
## malformed. Unlike _positive_env, 0 is accepted (RS_RECEIVER_CACHE_BUDGET_BYTES's "unlimited").
func _non_negative_env(variable: String, fallback: int) -> int:
	var text: String = RsConfig.get_env(variable).strip_edges()
	if text == "":
		return fallback
	if not text.is_valid_int() or text.to_int() < 0:
		_log("error: %s must be an integer >= 0 (got %s)" % [variable, JSON.stringify(text)])
		return -1
	return text.to_int()


## RS_RECEIVER_PERF_OUT / RS_RECEIVER_LOG (G6r, Q5 "Perf"). Logs and returns false when malformed.
func _parse_perf_env() -> bool:
	_perf_out_path = RsConfig.get_env("RS_RECEIVER_PERF_OUT").strip_edges()
	if _perf_out_path != "" and not _perf_out_path.is_absolute_path():
		_log("error: RS_RECEIVER_PERF_OUT must be an absolute path (got %s)" % JSON.stringify(_perf_out_path))
		return false
	_perf_flush_ms = _non_negative_env("RS_RECEIVER_PERF_FLUSH_MS", 10000 if _perf_out_path != "" else 0)
	if _perf_flush_ms < 0:
		return false
	_quit_after_s = _non_negative_env("RS_RECEIVER_QUIT_AFTER_S", 0)
	if _quit_after_s < 0:
		return false
	_perf_flush_due_ms = Time.get_ticks_msec() + _perf_flush_ms
	_log_mode = RsConfig.get_env("RS_RECEIVER_LOG").strip_edges()
	if _log_mode == "":
		_log_mode = "full"
	if _log_mode != "full" and _log_mode != "summary":
		_log("error: RS_RECEIVER_LOG must be full or summary (got %s)" % JSON.stringify(_log_mode))
		return false
	var digest: String = RsConfig.get_env("RS_RECEIVER_DIGEST").strip_edges()
	if digest != "" and digest != "inline" and digest != "none":
		_log("error: RS_RECEIVER_DIGEST must be inline or none (got %s)" % JSON.stringify(digest))
		return false
	# Summary omits transaction/dynamic evidence. State seqs and live shot windows request
	# state dumps that read body identities, so keep SHA-256.
	_digest_none = digest == "none" or (digest == "" and _log_mode == "summary" and _state_seqs.is_empty() and _windows.is_empty())
	if _perf_out_path != "":
		DirAccess.make_dir_recursive_absolute(_perf_out_path.get_base_dir())
		_perf = RsPerf.new()
		_perf_headless = DisplayServer.get_name() == "headless"
	var samples: String = RsConfig.get_env("RS_RECEIVER_PERF_SAMPLES").strip_edges()
	if samples != "" and samples != "0" and samples != "1":
		_log("error: RS_RECEIVER_PERF_SAMPLES must be 0 or 1 (got %s)" % JSON.stringify(samples))
		return false
	_perf_samples = samples == "1" and _perf != null
	if _perf != null:
		_perf.frame_samples_enabled = _perf_samples
	_rss_every = _non_negative_env("RS_RECEIVER_RSS_EVERY", 0)
	return true


## Opens the cache (after the report exists, so a cache-not-fresh failure is reported).
func _open_cache() -> bool:
	if _cache.mode == "http-cache":
		_cache_report = {"dir": null, "mode": "http-cache", "entries_before": null, "entries_after": null, "bytes_after": null}
		_report["cache"] = _cache_report
		return true
	if _cache.dir == "":
		return true
	var error: String = _cache.open(_cache.dir, _cache.mode, _cache.store_dir)
	_cache_report = {
		"dir": _cache.dir,
		"mode": _cache.mode,
		"entries_before": _cache.entries_before if error == "" else null,
		"entries_after": null,
		"bytes_after": null,
	}
	_report["cache"] = _cache_report
	if error != "":
		_fail_with_error(null, error)
		return false
	_log("cache %s (%s): %d entries; store %s; shader library %s; sabotage %s" % [_cache.dir, _cache.mode, _cache.entries_before, _cache.store_dir if _cache.store_dir != "" else "<none>", _cache.library_dir if _cache.library_dir != "" else "<none>", _sabotage if _sabotage != "" else "<none>"])
	return true


## A resource record (render-stream.md "Resource record"), already verified by the core:
## its payload goes to memory. Returns false after failing the replay.
func _receive_resource(record: Dictionary) -> bool:
	var meta: Dictionary = record["meta"]
	var hash: String = meta["hash"]
	var payload: PackedByteArray = _applier.resource_payload()
	if _sabotage == "evict-carried":
		# W11d receiver sabotage (W11c's): a carried record is dropped on arrival, so the next
		# transaction that needs it asks the origin for an inline-sized hash: inline-fetch-zero.
		_inline_since_applied += 1
		return true
	var error: String = _cache.add_inline(hash, payload)
	if error != "":
		_fail_with_error(_last_seq_or_null(), error)
		return false
	_inline_since_applied += 1
	return true


##  step 2: every payload the resolved state needs is made available before
## any RenderingServer call for it. Fills `resources` (fetched, fetched_bytes, cache_hits,
## fetch_us, and since G55d shader_payload_fetches) and the report's fetch list. Returns "" or the
## replay-failure error.
func _obtain_needed(stream_index: int, seq: int, resources: Dictionary) -> String:
	var need: Dictionary = _applier.needed()
	var hashes: Array = need["hashes"]
	var mesh_hashes: Array = need["mesh_hashes"]
	var shader_hashes: Array = need["shader_hashes"]
	var ktx2_hashes: Array = need["ktx2_hashes"] if need.has("ktx2_hashes") else []
	# eviction must not touch any
	# of these while this loop is making them available, one call at a time, below.
	_cache.set_needed(hashes)
	_hold_rigid3d_needs(hashes)
	if _rigid3d_shows_missing:
		return ""  # apply_state() leaves out what is not in memory.
	var fetch_us: int = RsWire.as_int(resources["fetch_us"])
	for value: Variant in hashes:
		var hash: String = value
		if _cache.has_in_memory(hash):
			continue
		if not _has_cache() and _delivery != "inline":
			return RsWire.err("resource-unavailable", "payload %s is needed, and RS_RECEIVER_CACHE_DIR is unset (delivery %s)" % [hash, _delivery])
		var mesh: bool = mesh_hashes.has(hash)
		var shader: bool = shader_hashes.has(hash)
		var ktx2: bool = ktx2_hashes.has(hash)
		var will_fetch: bool = _cache.ignore_cache or not _cache.cache_has(hash, mesh, shader, ktx2)
		if will_fetch:
			# W11d: inline-fetch-zero, before a read from the origin (the store directory).
			var refused: String = _applier.check_fetch(hash)
			if refused != "":
				resources["fetch_us"] = fetch_us
				return refused
		if will_fetch and _fetch_delay_ms > 0:
			OS.delay_msec(_fetch_delay_ms)
		var got: Dictionary = _cache.obtain(hash, mesh, shader, ktx2)
		var source: String = got["source"]
		var got_bytes: int = got["bytes"]
		if source == "cache":
			resources["cache_hits"] = RsWire.as_int(resources["cache_hits"]) + 1
			_summary["cache_hits"] = RsWire.as_int(_summary["cache_hits"]) + 1
		elif source == "directory":
			fetch_us += _note_directory_fetch(stream_index, seq, hash, got, mesh, shader, resources)
		var error: String = got["error"]
		if error != "":
			resources["fetch_us"] = fetch_us
			return error
	resources["fetch_us"] = fetch_us
	return ""


## A fetch from the store directory (RsResourceCache.obtain()'s `got`, or WX's lazy-store GET in
## the same shape): its fetch row and the transaction's and summary's counters. Returns its time.
func _note_directory_fetch(stream_index: int, seq: int, hash: String, got: Dictionary, mesh: bool, shader: bool, resources: Dictionary) -> int:
	var got_bytes: int = got["bytes"]
	var start_us: int = got["start_us"]
	var end_us: int = got["end_us"]
	# G6s: dropped under RS_RECEIVER_LOG=summary, as the other per-transaction arrays are.
	if _log_mode != "summary":
		var fetch_entry: Dictionary = {
			"stream": stream_index, "seq": seq, "hash": hash, "source": "directory",
			"status": null, "bytes": got_bytes, "start_us": start_us, "end_us": end_us,
			"verified": got["verified"], "kind": "mesh" if mesh else ("shader" if shader else "texture"),
		}
		# Only delayed lazy-store GETs carry this configured delay-phase evidence.
		if got.get("delay_us", 0) > 0:
			fetch_entry["delay_us"] = got["delay_us"]
		_fetches.append(fetch_entry)
	resources["fetched"] = RsWire.as_int(resources["fetched"]) + 1
	if shader:
		resources["shader_payload_fetches"] = RsWire.as_int(resources["shader_payload_fetches"]) + 1
	resources["fetched_bytes"] = RsWire.as_int(resources["fetched_bytes"]) + got_bytes
	_summary["fetched_bytes"] = RsWire.as_int(_summary["fetched_bytes"]) + got_bytes
	_fetched_hashes[hash] = true
	_summary["distinct_fetched"] = _fetched_hashes.size()
	return end_us - start_us


## G8kf: records and logs the variants screen_variants() refused at `seq`.
func _note_variant_fallbacks(refused: Array[Dictionary], stream_index: int, seq: int) -> void:
	for row: Dictionary in refused:
		_variant_fallbacks.append({"stream": stream_index, "seq": seq, "hash": row["hash"], "fallback": "next-preference"})
		_log("seq %d: delivery-transcode-failed for variant %s; falling back to the entry's next preference" % [seq, row["hash"]])


## One transaction's `resources` counters, all zero.
static func _empty_resources() -> Dictionary:
	return {
		"fetched": 0, "fetched_bytes": 0, "cache_hits": 0, "inline_received": 0, "created": 0,
		"updated": 0, "replaced": 0, "freed": 0, "upload_bytes": 0, "fetch_us": 0,
		"skipped_commands": 0, "meshes_created": 0, "meshes_rebuilt": 0, "surface_updates": 0,
		"mesh_upload_bytes": 0, "skipped_mesh_commands": 0, "shaders_created": 0,
		"shader_code_sets": 0, "shader_payload_fetches": 0, "materials_created": 0, "param_sets": 0,
		"instance_param_sets": 0, "canvases_created": 0, "canvas_attach": 0, "canvas_stacking_sets": 0,
	}


## Fetches what the resolved state needs, then applies it. Returns {ok: bool, stats} (ok false
## after failing the replay at `seq`).
## `prepare`, when given, runs once everything is obtained and before the canvas changes; it
## returns "" or "<code>: <detail>".
func _fetch_and_apply(stream_index: int, seq: int, prefetched: Dictionary = {}, prepare: Callable = Callable()) -> Dictionary:
	var resources: Dictionary = _empty_resources()
	for key: String in ["fetched", "fetched_bytes", "fetch_us", "shader_payload_fetches", "cache_hits"]:
		if prefetched.has(key):
			resources[key] = prefetched[key]
	resources["inline_received"] = _inline_since_applied
	_inline_since_applied = 0
	_fallback_due = false
	var error: String = _obtain_needed(stream_index, seq, resources)
	if error != "":
		_fail_with_error(seq, error)
		return {"ok": false, "stats": {}}
	# G8kf: a uastc file the loader refuses falls back to the entry's next preference (Q3); what
	# that needs (`decoded`, always servable) is obtained before any RenderingServer call.
	for _round: int in range(64):
		var refused: Array[Dictionary] = _applier.screen_variants(_cache)
		if refused.is_empty():
			break
		_note_variant_fallbacks(refused, stream_index, seq)
		error = _obtain_needed(stream_index, seq, resources)
		if error != "":
			_fail_with_error(seq, error)
			return {"ok": false, "stats": {}}
	if prepare.is_valid():
		var unprepared: String = prepare.call()
		if unprepared != "":
			_fail_with_error(seq, unprepared)
			return {"ok": false, "stats": {}}
	if _perf != null:
		# Sum of fetch durations for this transaction, including overlapping live requests and
		# fetches from earlier _process calls (carried through `prefetched`).
		_perf.fetch_us.add(RsWire.as_int(resources["fetch_us"]))
	# G7o3: payload verification on arrival since the last transaction (the cache's stage, or its
	# SHA-256 check under verify-in-frame), outside decode_us and apply_us.
	var verify_us: int = _cache.take_verify_us()
	var apply_t0: int = Time.get_ticks_usec() if _perf != null else 0
	var stats: Dictionary = _applier.apply_state(_cache)
	_take_released()
	if _perf != null:
		var apply_us: int = Time.get_ticks_usec() - apply_t0
		_perf.apply_us.add(apply_us)
		if verify_us > 0:
			_perf.payload_verify_us.add(verify_us)
		_perf.provide_us.add(_applier.last_provide_us)
		_perf.plan_us.add(_applier.last_plan_us)
		_perf.execute_us.add(_applier.last_execute_us)
		_perf.stats_us.add(_applier.last_stats_us)
		if _perf_samples:
			_perf.timeline_seq = seq
			_perf.samples.append({
				"seq": seq, "decode_us": _last_decode_us, "payload_verify_us": verify_us, "apply_us": apply_us,
				"provide_us": _applier.last_provide_us,
				"plan_us": _applier.last_plan_us,
				"execute_us": _applier.last_execute_us,
				"stats_us": _applier.last_stats_us,
			})
	if stats.has("error"):
		# G7xn: a payload the core refuses.
		var apply_error: String = stats["error"]
		_fail_with_error(seq, apply_error)
		return {"ok": false, "stats": {}}
	var refused_uploads: Array[Dictionary] = stats["refused_uploads"]
	if not refused_uploads.is_empty():
		_note_variant_fallbacks(refused_uploads, stream_index, seq)
		_fallback_due = true
	else:
		# A refused upload may still need its fallback from disk. Its next apply evicts.
		_cache.evict_after_apply()
	if stats.has("ablation_json"):
		_ablation = JSON.parse_string(str(stats["ablation_json"]))
	var applied: Dictionary = stats["resources"]
	for key: String in ["created", "updated", "replaced", "freed", "upload_bytes", "skipped_commands"]:
		resources[key] = applied[key]
	var mesh_resources: Dictionary = stats["mesh_resources"]
	if mesh_resources.has("meshes_dynamic_undrawn"):
		# W11d: a named dynamic mesh whose body never arrived (0 on an honest /11 stream).
		_w11_init()
		_w11["dynamic_undrawn"] = RsWire.as_int(_w11["dynamic_undrawn"]) + RsWire.as_int(mesh_resources["meshes_dynamic_undrawn"])
	if stats.has("multimesh_resources") or stats.has("multimesh_commands_undrawn"):
		# PM2: the /11 multimesh calls this apply made, summed
		# (the stats carry the key only when one is non-zero); `undrawn` is the pre-PM2 count.
		_w11_init()
		var mm_totals: Dictionary = _w11.get("multimesh", {})
		var mm_resources: Dictionary = stats.get("multimesh_resources", {})
		for mm_key: String in mm_resources:
			mm_totals[mm_key] = RsWire.as_int(mm_totals.get(mm_key, 0)) + RsWire.as_int(mm_resources[mm_key])
		if stats.has("multimesh_commands_undrawn"):
			mm_totals["undrawn"] = RsWire.as_int(mm_totals.get("undrawn", 0)) + RsWire.as_int(stats["multimesh_commands_undrawn"])
		_w11["multimesh"] = mm_totals
	if stats.has("particles_commands_undrawn"):
		# PM5: the /12 add_particles commands this apply left
		# undrawn until PM6, summed (the stats carry the key only when non-zero, so a stream without
		# particles has no `particles_undrawn` in report.w11).
		_w11_init()
		_w11["particles_undrawn"] = RsWire.as_int(_w11.get("particles_undrawn", 0)) + RsWire.as_int(stats["particles_commands_undrawn"])
	if stats.has("particles_resources"):
		# PM6a: the /12 emitter calls this apply made,
		# summed into report.w11.particles (the stats carry the key only when one is non-zero).
		_w11_init()
		var pt_totals: Dictionary = _w11.get("particles", {})
		var pt_resources: Dictionary = stats["particles_resources"]
		for pt_key: String in pt_resources:
			pt_totals[pt_key] = RsWire.as_int(pt_totals.get(pt_key, 0)) + RsWire.as_int(pt_resources[pt_key])
		_w11["particles"] = pt_totals
	for key: String in ["meshes_created", "meshes_rebuilt", "surface_updates", "mesh_upload_bytes", "skipped_mesh_commands"]:
		resources[key] = mesh_resources[key]
		if _summary.has(key):
			_summary[key] = RsWire.as_int(_summary[key]) + RsWire.as_int(mesh_resources[key])
	if _hsr_enabled:
		for key: String in SKIP_READER_COUNTERS:
			resources[key] = stats[key]
			_summary[key] = RsWire.as_int(_summary.get(key, 0)) + RsWire.as_int(stats[key])
	var material_resources: Dictionary = stats["material_resources"]
	for key: String in MATERIAL_COUNTERS:
		if material_resources.has(key):
			resources[key] = material_resources[key]
		_summary[key] = RsWire.as_int(_summary[key]) + RsWire.as_int(resources[key])
	var canvas_resources: Dictionary = stats["canvas_resources"]
	for key: String in CANVAS_COUNTERS:
		resources[key] = canvas_resources[key]
		_summary[key] = RsWire.as_int(_summary[key]) + RsWire.as_int(resources[key])
	for key: String in BACKBUFFER_COUNTERS:
		resources[key] = canvas_resources[key]
		_summary[key] = RsWire.as_int(_summary.get(key, 0)) + RsWire.as_int(resources[key])
	var skipped_shaders: Array = stats["skipped_shaders"]
	for value: Variant in skipped_shaders:
		var skip: Dictionary = value
		var shader_id: int = RsWire.as_int(skip["id"])
		var skip_hash: String = skip["hash"]
		var reported_key: String = "%d:%d:%s" % [stream_index, shader_id, skip_hash]
		if _withheld_reported.has(reported_key):
			continue
		_withheld_reported[reported_key] = true
		_unsupported.append({"seq": seq, "item": null, "name": "shader_set_code", "reason": skip["reason"], "shader": shader_id})
		_log("seq %d: shader %d (%s) skipped: %s (%s)" % [seq, shader_id, skip_hash, skip["reason"], skip["detail"]])
	# `canvas2d`: maps bound as the engine's default, once per canvas texture and map.
	var default_maps: Array = stats.get("default_maps", [])
	for value: Variant in default_maps:
		var row: Dictionary = value
		var texture_id: int = RsWire.as_int(row["texture"])
		var map_name: String = row["map"]
		var map_key: String = "%d:map:%d:%s" % [stream_index, texture_id, map_name]
		if _withheld_reported.has(map_key):
			continue
		_withheld_reported[map_key] = true
		_unsupported.append({"seq": seq, "item": null, "name": "canvas_texture_set_channel", "reason": "canvas-map-default", "texture": texture_id, "map": map_name})
		_log("seq %d: canvas texture %d draws the default %s map" % [seq, texture_id, map_name])
	stats["resources"] = resources
	# G6s: RS_RECEIVER_LOG=summary drops these per-transaction arrays too, the same as
	# _transactions (_record_transaction), never just their report field -- a 300-s soak can
	# apply tens of thousands of transactions, and an array appended every one of them, never
	# trimmed, is exactly the unbounded RSS growth the soak measures (summary counters below are
	# O(1) running totals and stay unconditional).
	# W11e: under a summary log the rows are never kept, so they are not visited either (a /11
	# combat transaction has one `update` and one `custom_aabb` row per dynamic mesh, ~200).
	if _log_mode != "summary":
		var mesh_uploads: Array = stats["mesh_uploads"]
		for value: Variant in mesh_uploads:
			var mesh_upload: Dictionary = value
			mesh_upload["stream"] = stream_index
			mesh_upload["seq"] = seq
			_mesh_uploads.append(mesh_upload)
	# G8ku: the KTX2 transcodes (D14, D16), each with the transaction that ran it.
	var transcodes: Array = stats["transcodes"] if stats.has("transcodes") else []
	for value: Variant in transcodes:
		var transcode: Dictionary = value
		transcode["stream"] = stream_index
		transcode["seq"] = seq
		_transcodes.append(transcode)
	if _log_mode == "summary":
		_summary["uploads"] = RsWire.as_int(_summary["uploads"]) + RsWire.as_int(stats["upload_count"])
		_summary["upload_bytes"] = RsWire.as_int(_summary["upload_bytes"]) + RsWire.as_int(resources["upload_bytes"])
	else:
		var uploads: Array = stats["uploads"]
		for value: Variant in uploads:
			var upload: Dictionary = value
			upload["stream"] = stream_index
			upload["seq"] = seq
			_uploads.append(upload)
			if upload["op"] != "placeholder":
				_summary["uploads"] = RsWire.as_int(_summary["uploads"]) + 1
				_summary["upload_bytes"] = RsWire.as_int(_summary["upload_bytes"]) + RsWire.as_int(upload["data_bytes"])
	return {"ok": true, "stats": stats}




## The session record (accept_record()'s result): viewport size check, then clear colour, canvas
## 1, its transform and cull mask. Returns false (after failing the replay) on any error.
func _begin_session(accepted: Dictionary) -> bool:
	_reset_prefetch()
	_last_applied_frame = -1
	var errors: PackedStringArray = accepted["errors"]
	if errors.size() > 0:
		_fail_with_error(null, errors[0])
		return false
	var record: Dictionary = accepted["record"]
	var meta: Dictionary = record["meta"]
	if accepted["kind"] != "session":
		_fail_with_error(null, RsWire.err("missing-session", "the first record is a %s, not a session" % accepted["kind"]))
		return false
	_report["session_id"] = meta["session_id"]
	var stream_meta: Dictionary = meta["stream"]
	_stream_id = stream_meta["stream_id"]
	_stream_report["stream_id"] = stream_meta["stream_id"]
	if _echo_run > 0:
		_echo_session()
	_stream_report["connection"] = stream_meta["connection"]
	if _live:
		# G7l: the window the host granted (render-stream.md "Session record": publication.credit_window).
		var publication: Dictionary = meta["publication"]
		var receiver_block: Dictionary = _report["receiver"]
		receiver_block["credit_window"] = RsWire.as_int(publication["credit_window"])
		_granted_window = RsWire.as_int(publication["credit_window"])
	if _rigid3d != null:
		var materials: Dictionary = meta["materials"]
		if materials.get("shader_policy") != "params" or not _rigid3d_policies_active():
			_fail(null, "rigid3d-policy", "the rigid3d session requires active parameters-only and redirect refusal")
			return false
		if not _rigid3d_observer.event("session", _rigid3d_session_key()):
			_fail(null, "rigid3d-observer", "could not record session")
			return false
	var session_viewport: Dictionary = meta["viewport"]
	var logical: Array = session_viewport["logical_size"]
	var logical_size := Vector2(RsWire.as_int(logical[0]), RsWire.as_int(logical[1]))
	_viewport_report["logical_size"] = [int(logical_size.x), int(logical_size.y)]
	var blocks_for_stretch: Array = record["blocks"]
	_adopt_presentation(session_viewport, blocks_for_stretch)
	if DisplayServer.get_name() != "headless" and _sabotage != "ignore-presentation":
		var visible_size: Vector2 = get_viewport().get_visible_rect().size
		# a "match" host's visible rect is the
		# stretch's visible size for its presentation (wider than logical_size under expand,
		# keep_width or keep_height at another aspect; the core validated it), so that is what
		# this window must lay out. Any other host is held to logical_size, as before.
		var expected_size: Vector2 = _expected_visible_size(session_viewport, blocks_for_stretch)
		var expected_name: String = "logical_size"
		if _presentation_space_viewport:
			expected_name = "host content rect size"
		elif str(session_viewport.get("host_size_status", "")) == "match":
			expected_name = "host_visible_rect size"
		if visible_size != expected_size:
			_viewport_report["size_check"] = "mismatch"
			_fail(null, "viewport-mismatch", "visible rect size is %s, the session's %s is %s" % [str(visible_size), expected_name, str(expected_size)])
			return false
		_viewport_report["size_check"] = "ok"
	elif _sabotage == "ignore-presentation" and DisplayServer.get_name() != "headless":
		_viewport_report["size_check"] = "ignored"
	var resources_meta: Dictionary = meta["resources"]
	_delivery = resources_meta["delivery"]
	var fetch: String = resources_meta["fetch"]
	if _delivery != "inline" and not _has_cache():
		_fail(null, "resource-unavailable", "the session's delivery is %s (fetch %s) and RS_RECEIVER_CACHE_DIR is unset" % [_delivery, fetch])
		return false
	_fetch_kind = fetch
	if _live and fetch == "directory":
		_fail(null, "resource-unavailable", "a live session advertises fetch directory")
		return false
	if _live and fetch == "http":
		var http_path: Variant = resources_meta["http_path"]
		var origin: Dictionary = _url_origin(_url)
		var wt: RefCounted = _client.web_transport() if _client != null else null
		if http_path == null or (wt == null and origin.is_empty() and (_client == null or _client.resource_base.is_empty())):
			_fail(null, "resource-unavailable", "fetch http with http_path %s on %s" % [JSON.stringify(http_path), _url])
			return false
		if _fetcher != null:
			_fetcher.cancel()
		var origin_host: String = origin.get("host", "")
		var origin_port: int = origin.get("port", 0)
		# G2e sabotage wrong-http-token: the WebSocket upgrade above already used the correct
		# _token (RsLiveClient.open was called before this session was even received); only the
		# HTTP fetcher's copy is corrupted, so "correct on the upgrade, wrong on GET" holds.
		var fetch_token: String = _token
		if _sabotage == "wrong-http-token" and fetch_token != "":
			fetch_token += "-wrong"
		_fetcher = RsResourceFetcher.new(origin_host, origin_port, str(http_path), _fetch_timeout_ms, _fetch_delay_ms, fetch_token)
		if wt != null:
			_fetcher.use_web_transport(wt)
		elif _client != null and not _client.resource_base.is_empty():
			if _fetcher.configure_base(_client.resource_base) != OK:
				_fail(null, "resource-unavailable", "descriptor resourceBase must be an HTTP(S) origin or path prefix")
				return false
		_fetcher.reject_redirects = reject_resource_redirects
		if _rigid3d_shows_missing:
			_fetcher.max_body_bytes = RsWire.as_int(resources_meta["max_payload_bytes"])
		_fetcher.accept_encoding = _accept_encoding
	var blocks: Array = record["blocks"]
	_cache.clear_held()
	_applier.sabotage = _sabotage + (";ablate=" + _ablate if _ablate != "" else "")
	if _rigid3d_shows_missing:
		# The last connection's picture stays until this one's first is accepted.
		_cache.drop_larger(RsWire.as_int(resources_meta["max_payload_bytes"]))
		_rigid3d_session_due = true
	else:
		_applier.begin_session()
	_note_canvas2d_session(meta)
	_log("session %s stream %s (%s, %s) applied (%d RS calls)" % [meta["session_id"], stream_meta["stream_id"], stream_meta["transport"], stream_meta["encoding"], _applier.rs_calls])
	return true


## A new session: whether it has the `canvas2d` grant, which decides what the receiver reports.
func _note_canvas2d_session(session_meta: Dictionary) -> void:
	_canvas2d_granted = session_meta.has("canvas2d")
	_note_mipmap_sampling(session_meta)


## `canvas2d`: Godot reads the mipmap blending, and on GL Compatibility the anisotropy, from the
## project's settings at start, and its canvas applies no mipmap bias, so a host that samples
## otherwise is noted once rather than followed.
func _note_mipmap_sampling(session_meta: Dictionary) -> void:
	if not session_meta.has("canvas2d") or _withheld_reported.has("mipmap-sampling"):
		return
	var host: Dictionary = session_meta["canvas2d"]
	var filters := "rendering/textures/default_filters/"
	var nearest: bool = ProjectSettings.get_setting_with_override(filters + "use_nearest_mipmap_filter")
	# The RD renderers limit canvas anisotropy to 4; GL Compatibility takes the setting.
	var anisotropy: int = 4
	if RenderingServer.get_current_rendering_method() == "gl_compatibility":
		var level: int = ProjectSettings.get_setting_with_override(filters + "anisotropic_filtering_level")
		anisotropy = 1 << level
	var blend: String = "nearest" if nearest else "linear"
	var host_blend: String = host["mipmap_blend"]
	var host_anisotropy: int = RsWire.as_int(host["anisotropy"])
	var host_bias: float = host["mipmap_bias"]
	if host_blend == blend and host_anisotropy == anisotropy and host_bias == 0.0:
		return
	_withheld_reported["mipmap-sampling"] = true
	_unsupported.append({"seq": null, "item": null, "name": "project_settings", "reason": "canvas-mipmap-sampling"})
	_log("session: the host blends mipmaps %s with anisotropy %d and bias %s, this project %s with %d and no bias" % [host_blend, host_anisotropy, host_bias, blend, anisotropy])


## Use the same integer target size for fitted presentation checks, including headless tests.
func _expected_visible_size(session_viewport: Dictionary, blocks: Array) -> Vector2:
	if _presentation_space_viewport:
		return Vector2(_host_content_size)
	if str(session_viewport.get("host_size_status", "")) == "match":
		var host_visible: PackedFloat32Array = blocks[2]
		return Vector2(host_visible[2], host_visible[3])
	var logical: Array = session_viewport["logical_size"]
	return Vector2(RsWire.as_int(logical[0]), RsWire.as_int(logical[1]))


## Adopts the session stretch in the receiver's viewport, or fits host content in an
## owned window when fit_presentation is enabled, then
## checks the presentation size and the oversampling. Runs once per process (a reconnect's second
## session carries the same declaration). A /5 or older session has no presentation keys: its
## stretch is still adopted, the checks are skipped.
var _presentation_done: bool = false
## Picking consumes host presentation pixels, independent of this receiver window's size.
var _presentation_xform: Transform2D = Transform2D.IDENTITY
var _host_content_rect: Rect2 = Rect2()
var _host_content_size: Vector2i = Vector2i.ZERO
var _presentation_fitted: bool = false
var _presentation_space_viewport: bool = false
var _subviewport_mode: String = ""
var _unscaled_subviewport: Dictionary = {}


func _adopt_presentation(session_viewport: Dictionary, blocks: Array) -> void:
	var logical: Array = session_viewport["logical_size"]
	var presentation: Array = session_viewport.get("presentation_size", logical)
	var presentation_size := Vector2i(RsWire.as_int(presentation[0]), RsWire.as_int(presentation[1]))
	# Match rs-core's presentation_xform. A logical-size picture draws each
	# canvas directly, regardless of the window the host displayed it in.
	if presentation_size == Vector2i(RsWire.as_int(logical[0]), RsWire.as_int(logical[1])):
		_presentation_xform = Transform2D.IDENTITY
		_host_content_rect = Rect2(Vector2.ZERO, Vector2(presentation_size))
		_host_content_size = presentation_size
	else:
		var host_final: PackedFloat32Array = blocks[3]
		_presentation_xform = Transform2D(Vector2(host_final[0], host_final[1]), Vector2(host_final[2], host_final[3]), Vector2(host_final[4], host_final[5]))
		var host_visible: PackedFloat32Array = blocks[2]
		_host_content_rect = _presentation_xform * Rect2(host_visible[0], host_visible[1], host_visible[2], host_visible[3])
		# Recover the integer target from float32 stretch products on either side of it.
		_host_content_size = Vector2i(_host_content_rect.size.round())
	if _presentation_done:
		if _presentation_fitted:
			_fit_host_content()
		else:
			_apply_subviewport_scale()
		return
	_presentation_done = true
	var stretch: Dictionary = session_viewport["stretch"]
	var mode: String = stretch["mode"]
	# Only configure the viewport that owns this receiver. A SubViewport must not
	# change its ancestor Window, which would stretch the presentation twice.
	var window: Window = get_viewport() as Window
	var headless: bool = DisplayServer.get_name() == "headless"
	_presentation_fitted = fit_presentation and window != null and mode != "viewport" and _sabotage != "ignore-presentation"
	_presentation_space_viewport = _presentation_fitted or (window == null and mode == "canvas_items" and _sabotage != "ignore-presentation")
	if _presentation_fitted:
		window.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_KEEP
		window.content_scale_stretch = Window.CONTENT_SCALE_STRETCH_FRACTIONAL
		window.content_scale_factor = 1.0
		window.content_scale_mode = Window.CONTENT_SCALE_MODE_CANVAS_ITEMS
		_fit_host_content()
		var visible_size: Vector2 = window.get_visible_rect().size
		_viewport_report["size"] = [int(visible_size.x), int(visible_size.y)]
		_viewport_report["stretch_applied"] = true
	elif window == null and mode != "viewport" and _sabotage != "ignore-presentation":
		_subviewport_mode = mode
		_apply_subviewport_scale()
		if mode == "canvas_items":
			_viewport_report["stretch_applied"] = true
	elif window != null and mode == "canvas_items" and _sabotage != "ignore-presentation":
		var aspect_name: String = stretch["aspect"]
		var scale_mode: String = stretch["scale_mode"]
		match aspect_name:
			"ignore":
				window.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_IGNORE
			"keep_width":
				window.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_KEEP_WIDTH
			"keep_height":
				window.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_KEEP_HEIGHT
			"expand":
				window.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_EXPAND
			_:
				window.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_KEEP
		window.content_scale_stretch = Window.CONTENT_SCALE_STRETCH_INTEGER if scale_mode == "integer" else Window.CONTENT_SCALE_STRETCH_FRACTIONAL
		window.content_scale_size = Vector2i(RsWire.as_int(logical[0]), RsWire.as_int(logical[1]))
		# The last session block holds the host's content scale factor.
		var factor: PackedFloat32Array = blocks[4]
		window.content_scale_factor = factor[0]
		window.content_scale_mode = Window.CONTENT_SCALE_MODE_CANVAS_ITEMS
		_viewport_report["stretch_applied"] = true
	elif mode == "viewport":
		_unsupported.append({"seq": null, "item": null, "name": "viewport", "reason": "stretch-mode"})
		_log("session: stretch mode viewport is typed stretch-mode, drawn at the receiver's own settings")
	var window_size: Vector2i = get_window().size
	var oversampling: float = get_viewport().get_oversampling()
	_viewport_report["window_size"] = [window_size.x, window_size.y]
	_viewport_report["oversampling"] = oversampling
	if not session_viewport.has("presentation_size"):
		_viewport_report["presentation_check"] = "skipped-headless" if headless else null
		return
	_viewport_report["presentation_size"] = [presentation_size.x, presentation_size.y]
	if headless:
		_viewport_report["presentation_check"] = "skipped-headless"
		return
	var mismatch: bool = false
	if window_size != presentation_size:
		mismatch = true
		_unsupported.append({"seq": null, "item": null, "name": "viewport", "reason": "presentation-mismatch"})
		_log("session: window %s, presentation_size %s: presentation-mismatch (still drawn)" % [str(window_size), str(presentation_size)])
	# Compared as float32, the wire's own precision.
	var declared: float = session_viewport["font_oversampling"]
	# Compare the unscaled oversampling. The backing stretch deliberately changes
	# Godot's automatic font oversampling.
	var check_oversampling: float = _unscaled_subviewport.get("oversampling", oversampling)
	var pair := PackedFloat32Array([check_oversampling, declared])
	if pair[0] != pair[1]:
		mismatch = true
		_unsupported.append({"seq": null, "item": null, "name": "viewport", "reason": "oversampling-mismatch"})
		_log("session: oversampling %s, font_oversampling %s: oversampling-mismatch (still drawn)" % [str(check_oversampling), str(declared)])
	_viewport_report["presentation_check"] = "mismatch" if mismatch else "ok"


## Disabled stretch normally leaves the owner's sizing alone. Restore those settings
## when the scale returns to 1; canvas_items instead restores the fitted host content.
func _apply_subviewport_scale() -> void:
	if _subviewport_mode == "":
		return
	var subviewport: SubViewport = get_viewport() as SubViewport
	if subviewport == null:
		return
	if backing_scale < 1.0:
		if _unscaled_subviewport.is_empty():
			if _subviewport_mode == "canvas_items":
				# The full-resolution fit clears any owner's override.
				subviewport.size_2d_override = Vector2i.ZERO
			_unscaled_subviewport = {
				"size": subviewport.size,
				"override": subviewport.size_2d_override,
				"stretch": subviewport.size_2d_override_stretch,
				"transform": subviewport.global_canvas_transform,
				"oversampling": subviewport.get_oversampling(),
			}
		_presentation_space_viewport = true
		_fit_host_content(backing_scale)
	else:
		_restore_subviewport_scale(subviewport)
	_viewport_report["oversampling"] = subviewport.get_oversampling()


func _restore_subviewport_scale(subviewport: SubViewport) -> void:
	_presentation_space_viewport = _subviewport_mode == "canvas_items"
	if subviewport.has_meta(&"_scenewire_backing_scale"):
		subviewport.remove_meta(&"_scenewire_backing_scale")
	if not _unscaled_subviewport.is_empty():
		subviewport.size_2d_override_stretch = _unscaled_subviewport["stretch"]
		if not _presentation_space_viewport:
			subviewport.size_2d_override = _unscaled_subviewport["override"]
			subviewport.size = _unscaled_subviewport["size"]
			subviewport.global_canvas_transform = _unscaled_subviewport["transform"]
			var visible_size: Vector2 = subviewport.get_visible_rect().size
			_viewport_report["size"] = [int(visible_size.x), int(visible_size.y)]
		_unscaled_subviewport.clear()
	if _presentation_space_viewport:
		_fit_host_content()


## Crop at the render target, so the session clear and every canvas layer stay out of bars.
## A scaled presentation keeps its margin in _presentation_xform for picking.
func _fit_host_content(scale: float = 1.0) -> void:
	var viewport: Viewport = get_viewport()
	var window: Window = viewport as Window
	if window != null:
		window.content_scale_size = _host_content_size
	else:
		var subviewport: SubViewport = viewport as SubViewport
		# A SubViewport has no window attach rect: expose only the content-sized
		# texture. Its presenter owns the uniform fit and black background.
		if scale < 1.0:
			# The background baker receives the unscaled size and transform from the core.
			subviewport.set_meta(&"_scenewire_backing_scale", scale)
			subviewport.size_2d_override = _host_content_size
			subviewport.size_2d_override_stretch = true
			subviewport.size = Vector2i(floori(_host_content_size.x * scale), floori(_host_content_size.y * scale)).maxi(2)
		else:
			subviewport.size_2d_override = Vector2i.ZERO
			subviewport.size = _host_content_size
	var content_xform: Transform2D = _presentation_xform
	content_xform.origin -= _host_content_rect.position
	viewport.global_canvas_transform = content_xform
	var visible_size: Vector2 = viewport.get_visible_rect().size
	_viewport_report["size"] = [int(visible_size.x), int(visible_size.y)]


func _process(_delta: float) -> void:
	if _finished:
		return
	if _live and _quit_after_s > 0 and _maybe_finish_live(Time.get_ticks_usec()):
		return
	if _perf != null:
		_maybe_flush_perf(Time.get_ticks_msec())
		_perf.record_frame_interval()
		_perf.record_render_time(_perf_headless)
		# G6s: memory-cache entries/bytes and live RIDs per kind fill the fields G6r left
		# unavailable (rs_perf.gd); live_rids is null before the session creates _applier.
		var live_rids: Variant = null
		if _applier != null:
			live_rids = {
				"items": _applier.resident_items(), "textures": _applier.resident_textures(),
				"meshes": _applier.resident_meshes(), "shaders": _applier.resident_shaders(),
				"materials": _applier.resident_materials(),
			}
		_perf.sample_timeline(_cache.entries(), _cache.bytes(), _cache.memory_entries(), _cache.memory_bytes(), live_rids)
	if _live:
		if not _late_poll:
			_process_live()
		return
	if _busy or _finished:
		return
	if _next_record >= _records.size():
		_fail(null, "recording-incomplete", "the recording ends after %d records without an end record" % _records.size())
		return
	var expected_seq: int = _last_seq() + 1
	var raw: Dictionary = _records[_next_record]
	_next_record += 1
	# The only place transaction RS calls happen: _fetch_and_apply touches the RenderingServer
	# only after the record decoded, the stream accepted (and resolved) it and every payload it
	# needs is available.
	var decode_t0: int = Time.get_ticks_usec() if _perf != null else 0
	var result: Dictionary = _accept_record(_data, RsWire.as_int(raw["offset"]))
	if _perf != null:
		_last_decode_us = Time.get_ticks_usec() - decode_t0
		_perf.decode_us.add(_last_decode_us)
	var errors: PackedStringArray = result["errors"]
	var record: Dictionary = result["record"]
	var meta: Dictionary = record["meta"]
	var kind: String = result["kind"]
	if errors.size() > 0:
		var seq: Variant = null
		if kind == "transaction" or kind == "":
			seq = RsWire.as_int(meta["seq"]) if RsWire.is_int(meta.get("seq")) else expected_seq
		_fail_with_error(seq, errors[0])
		return
	match kind:
		"resource":
			_receive_resource(record)
		"transaction":
			_apply_file_transaction(meta, record, RsWire.as_int(meta["seq"]), {})
		"item_meta":
			# identities for client extensions; the core
			# holds the record for its transaction. Nothing to apply.
			pass
		"tween", "flipbook":
			pass  # Native clients never request evaluation.
		"hint":
			# Resource hints are advisory. File mode has no idle origin GETs.
			pass
		"end":
			_finish()


## Parses a CSV of seqs >= 1 from `variable` into `out`. Logs and returns false when malformed.
func _parse_seqs(variable: String, out: Array[int]) -> bool:
	var text: String = RsConfig.get_env(variable).strip_edges()
	if text == "":
		return true
	for part: String in text.split(","):
		var token: String = part.strip_edges()
		if not token.is_valid_int() or token.to_int() < 1:
			_log("error: %s must be a CSV of seqs >= 1 (got %s)" % [variable, JSON.stringify(text)])
			return false
		out.append(token.to_int())
	return true


## A transactions[] entry for a decoded record; the apply fields are filled when it is applied.
func _transaction_entry(stream: int, meta: Dictionary, record: Dictionary) -> Dictionary:
	return {
		"stream": stream,
		"seq": RsWire.as_int(meta["seq"]),
		"frame": RsWire.as_int(meta["frame"]),
		"encoding": meta["encoding"],
		"record_sha256": record["sha256"],
		"process_frame": null,
		"created": null,
		"freed": null,
		"reparented": null,
		"commands_replayed": null,
		"msdf_commands": null,
		"mesh_commands": null,
		"rs_calls": null,
		"received_us": null,
		"applied_us": null,
		"submitted_us": null,
		"skipped": null,
		"resources": null,
	}


## Fills an entry's apply fields from apply_state()'s stats, logs unsupported commands and reports
## each top-level unsupported entry that is new since the previous applied transaction.
func _note_applied(entry: Dictionary, meta: Dictionary, stats: Dictionary) -> void:
	var seq: int = entry["seq"]
	_last_applied_seq = seq
	_last_applied_frame = entry["frame"]
	if _movement_active:
		movement_applied.emit(_last_applied_frame, seq)
	entry["process_frame"] = Engine.get_process_frames()
	entry["created"] = stats["created"]
	entry["freed"] = stats["freed"]
	entry["reparented"] = stats["reparented"]
	entry["commands_replayed"] = stats["commands_replayed"]
	entry["msdf_commands"] = stats["msdf_commands"]
	entry["mesh_commands"] = stats["mesh_commands"]
	entry["rs_calls"] = stats["rs_calls"]
	entry["resources"] = stats["resources"]
	var unsupported_commands: Array[Dictionary] = stats["unsupported_commands"]
	for command: Dictionary in unsupported_commands:
		_log("seq %d item %d: unsupported command %s (%s) logged, not drawn" % [seq, command["item"], command["name"], command["reason"]])
	# W11e: the resolved list is usually the previous transaction's (STS2: ~50 entries every
	# transaction); an equal list reports nothing new, so its per-entry keys are not rebuilt.
	var unsupported_list: Array = meta["unsupported"]
	if unsupported_list != _previous_unsupported_list:
		_previous_unsupported_list = unsupported_list
		var current: Dictionary[String, bool] = {}
		for value: Variant in unsupported_list:
			var unsupported_entry: Dictionary = value
			# Under `canvas2d` the root view's snap flags are applied here, so the host's session-level
			# entry for them is not something this receiver leaves out.
			if _canvas2d_granted and unsupported_entry["item"] == null and unsupported_entry["reason"] == "snap-2d":
				continue
			var key: String = JSON.stringify([unsupported_entry["op"], unsupported_entry["item"], unsupported_entry["reason"]])
			current[key] = true
			if not _previous_unsupported.has(key):
				var item: Variant = null if unsupported_entry["item"] == null else RsWire.as_int(unsupported_entry["item"])
				_unsupported.append({"seq": seq, "item": item, "name": unsupported_entry["op"], "reason": unsupported_entry["reason"]})
				_log("seq %d: unsupported %s item %s (%s)" % [seq, unsupported_entry["op"], str(item), unsupported_entry["reason"]])
		_previous_unsupported = current
	_note_w11(entry)


func _record_transaction(meta: Dictionary, record: Dictionary, stats: Dictionary) -> void:
	var entry: Dictionary = _transaction_entry(FILE_STREAM, meta, record)
	if _log_mode != "summary":
		_transactions.append(entry)
	_note_applied(entry, meta, stats)
	var seq: int = entry["seq"]
	if _rss_every > 0 and seq % _rss_every == 0:
		_log_memory(seq)

	if _state_seqs.has(seq) and not _dump_state(seq):
		return

	if _shot_seqs.has(seq):
		if DisplayServer.get_name() == "headless":
			_fail(seq, "shot-unavailable", "a shot of seq %d was requested, but the display server is headless" % seq)
			return
		_busy = true
		RenderingServer.frame_post_draw.connect(_take_shot.bind(seq), CONNECT_ONE_SHOT)


## P3-HX: the RS_RECEIVER_RSS_EVERY line.
func _log_memory(seq: int) -> void:
	_log("mem seq=%d rss_mb=%d static_mb=%d cache_mem_mb=%d cache_mem_n=%d tx_rows=%d fetch_rows=%d upload_rows=%d mesh_upload_rows=%d items=%d textures=%d meshes=%d" % [
		seq, RsPerf.read_rss_bytes() >> 20, OS.get_static_memory_usage() >> 20,
		_cache.memory_bytes() >> 20, _cache.memory_entries(), _transactions.size(), _fetches.size(),
		_uploads.size(), _mesh_uploads.size(), _applier.resident_items(), _applier.resident_textures(),
		_applier.resident_meshes()])


## Writes state/<name>.json: the resolved state just applied, in resolved
## `state` shape and key order (the core's). Returns false (after failing the replay) when it
## cannot write.
func _dump_state(seq: int) -> bool:
	var path: String = _state_dir.path_join("%s.json" % _seq_name(seq))
	var made: Error = DirAccess.make_dir_recursive_absolute(_state_dir)
	if made != OK:
		_fail(seq, "state-failed", "cannot create %s: %s" % [_state_dir, error_string(made)])
		return false
	var file: FileAccess = FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		_fail(seq, "state-failed", "cannot write %s: %s" % [path, error_string(FileAccess.get_open_error())])
		return false
	file.store_string(_applier.state_json() + "\n")
	file.close()
	_state_paths[_seq_name(seq)] = path
	_log("state seq %d -> %s" % [seq, path])
	return true


## "seq-<n>" (stream 1). Live connections after the first get "stream-<k>-seq-<n>" (G1d).
func _seq_name(seq: int) -> String:
	if _conn_index > 1:
		return "stream-%d-seq-%d" % [_conn_index, seq]
	return "seq-%d" % seq


## Saves the viewport after frame_post_draw as shots/<name>.png. Returns the path, or "" after
## failing the replay.
func _save_shot(seq: int) -> String:
	var image: Image = get_viewport().get_texture().get_image()
	var path: String = _shot_dir.path_join("%s.png" % _seq_name(seq))
	var made: Error = DirAccess.make_dir_recursive_absolute(_shot_dir)
	if image == null or made != OK:
		_fail(seq, "shot-failed", "no image or no shot directory (%s)" % error_string(made))
		return ""
	var saved: Error = image.save_png(path)
	if saved != OK:
		_fail(seq, "shot-failed", "save_png(%s) failed: %s" % [path, error_string(saved)])
		return ""
	return path


func _take_shot(seq: int) -> void:
	if _finished:
		return
	var path: String = _save_shot(seq)
	if path == "":
		return
	_shots.append({
		"stream": FILE_STREAM,
		"seq": seq,
		"step": null,
		"path": path,
		"state_path": _state_paths.get(_seq_name(seq)),
		"process_frame": Engine.get_process_frames(),
		"applied_through": _last_applied_seq,
	})
	_log("shot seq %d -> %s (applied through %d)" % [seq, path, _last_applied_seq])
	_busy = false


func _finish() -> void:
	_stream_report["end_seen"] = true
	_report["end_seen"] = true
	for seq: int in _shot_seqs:
		var taken: bool = false
		for shot: Dictionary in _shots:
			if shot["seq"] == seq:
				taken = true
		if not taken:
			_fail(seq, "shot-unavailable", "a shot of seq %d was requested, but the recording has no such transaction" % seq)
			return
	for seq: int in _state_seqs:
		if not _state_paths.has(_seq_name(seq)):
			_fail(seq, "state-unavailable", "a state dump of seq %d was requested, but the recording has no such transaction" % seq)
			return
	for entry: Dictionary in _transactions:
		if not _digest_none and entry["record_sha256"] == "":
			_fail(entry["seq"], "record-digest-incomplete", "transaction seq %d has no record digest" % entry["seq"])
			return
	_report["status"] = "ok"
	_write_report()
	_log_hsr()
	_log("ok: %d transactions applied, %d shots, %d state dumps, %d unsupported, %d RS calls" % [_transactions.size(), _shots.size(), _state_paths.size(), _unsupported.size(), _applier.rs_calls])
	_quit(EXIT_OK)


# --------------------------------------------------------------------------- live mode (G1c2)


func _ready_live() -> void:
	var has_descriptor: bool = _client != null and not _client.descriptor.is_empty()
	_live = true
	# A 3D picture of version 1 or 2 installs its world, resources and evidence in one step.
	_cache.background = _rigid3d == null or _rigid3d_shows_missing
	_data_received_bytes = 0
	_out_path = RsConfig.get_env("RS_RECEIVER_OUT")
	if _out_path == "" or not _out_path.is_absolute_path():
		_log("error: RS_RECEIVER_OUT must be an absolute applied.json path (got %s)" % JSON.stringify(_out_path))
		_quit(EXIT_USAGE)
		return
	for variable: String in ["RS_RECEIVER_RECORDING", "RS_RECEIVER_SHOT_SEQS", "RS_RECEIVER_STATE_SEQS"]:
		if RsConfig.get_env(variable) != "":
			_log("error: %s is a file-mode variable; live mode uses RS_RECEIVER_URL and RS_RECEIVER_SHOT_WINDOWS" % variable)
			_quit(EXIT_USAGE)
			return
	_url = _client.url if has_descriptor else RsConfig.get_env("RS_RECEIVER_URL").strip_edges()
	var wt_url: String = RsConfig.get_env("RS_RECEIVER_WT_URL").strip_edges()
	var wt_hashes: String = RsConfig.get_env("RS_RECEIVER_WT_CERT_SHA256").strip_edges()
	var wt_set: bool = wt_url != "" or wt_hashes != ""
	# rigid3d runs on the built-in WebSocket carrier alone, whatever RS_RECEIVER_URL says.
	if _rigid3d != null and wt_set:
		_log("error: rigid3d requires a standalone loopback WebSocket URL; unset RS_RECEIVER_WT_URL and RS_RECEIVER_WT_CERT_SHA256")
		_quit(EXIT_USAGE)
		return
	var use_wt: bool = not has_descriptor and wt_set
	if use_wt:
		# RS_RECEIVER_ALLOW_LAN=1 accepts https://<IPv4>:<port>/..., as for ws://.
		if not _check_web_transport_env(wt_url, RsConfig.get_env("RS_RECEIVER_ALLOW_LAN").strip_edges() == "1"):
			_quit(EXIT_USAGE)
			return
		_url = wt_url
	elif not _check_live_destination(_url, has_descriptor):
		_quit(EXIT_USAGE)
		return
	_shot_dir = _out_path.get_base_dir().path_join("shots")
	_state_dir = _out_path.get_base_dir().path_join("state")
	if not _parse_windows() or not _parse_g1d_options():
		_quit(EXIT_USAGE)
		return
	var shot_final: String = RsConfig.get_env("RS_RECEIVER_SHOT_FINAL").strip_edges()
	if shot_final != "" and shot_final != "1":
		_log("error: RS_RECEIVER_SHOT_FINAL must be 1 or unset (got %s)" % JSON.stringify(shot_final))
		_quit(EXIT_USAGE)
		return
	_shot_final = shot_final == "1"
	var late_poll: String = RsConfig.get_env("RS_RECEIVER_LATE_POLL").strip_edges()
	if late_poll != "" and late_poll != "0" and late_poll != "1":
		_log("error: RS_RECEIVER_LATE_POLL must be 0, 1 or unset (got %s)" % JSON.stringify(late_poll))
		_quit(EXIT_USAGE)
		return
	_late_poll = late_poll == "1"
	if _late_poll and DisplayServer.get_name() == "headless":
		# frame_pre_draw never fires under --headless (main/main.cpp draws nothing).
		_log("error: RS_RECEIVER_LATE_POLL=1 needs a drawing main loop (frame_pre_draw never fires under --headless)")
		_quit(EXIT_USAGE)
		return
	if not _parse_wire_env():
		_quit(EXIT_USAGE)
		return
	_received_path = RsConfig.get_env("RS_RECEIVER_RECEIVED_OUT")
	if _received_path == "":
		_received_path = _out_path.get_base_dir().path_join("received.rs24")
	elif not _received_path.is_absolute_path():
		_log("error: RS_RECEIVER_RECEIVED_OUT must be absolute (got %s)" % JSON.stringify(_received_path))
		_quit(EXIT_USAGE)
		return
	_received_base = _received_path
	var received_cap_text: String = RsConfig.get_env("RS_RECEIVER_RECEIVED_MAX_BYTES").strip_edges()
	if received_cap_text != "":
		if not received_cap_text.is_valid_int() or received_cap_text.to_int() < 0:
			_log("error: RS_RECEIVER_RECEIVED_MAX_BYTES must be a non-negative integer (got %s)" % JSON.stringify(received_cap_text))
			_quit(EXIT_USAGE)
			return
		_received_cap = received_cap_text.to_int()
	var token_file: String = RsConfig.get_env("RS_RECEIVER_TOKEN_FILE").strip_edges()
	var token_text: String = RsConfig.get_env("RS_RECEIVER_TOKEN").strip_edges()
	if token_text != "":
		_log("error: a native receiver reads RS_RECEIVER_TOKEN_FILE, not RS_RECEIVER_TOKEN")
		_quit(EXIT_USAGE)
		return
	if token_file != "":
		if not token_file.is_absolute_path() or not FileAccess.file_exists(token_file):
			_log("error: RS_RECEIVER_TOKEN_FILE is not an absolute path to an existing file (got %s)" % JSON.stringify(token_file))
			_quit(EXIT_USAGE)
			return
		_token = FileAccess.get_file_as_string(token_file).strip_edges()
		if _token == "":
			_log("error: RS_RECEIVER_TOKEN_FILE %s is empty" % JSON.stringify(token_file))
			_quit(EXIT_USAGE)
			return
		if not RsLiveClient.is_hex64(_token):
			_log("error: RS_RECEIVER_TOKEN_FILE %s does not hold 64 lowercase hex" % JSON.stringify(token_file))
			_quit(EXIT_USAGE)
			return
	if has_descriptor:
		_token = str(_client.descriptor["token"]) if _client.descriptor["token"] != null else ""
	var inbound: int = _positive_env("RS_RECEIVER_INBOUND_BYTES", DEFAULT_INBOUND_BYTES)
	var timeout_ms: int = _positive_env("RS_RECEIVER_CONNECT_TIMEOUT", DEFAULT_CONNECT_TIMEOUT_MS)
	if inbound < 0 or timeout_ms < 0:
		_quit(EXIT_USAGE)
		return
	_inbound_bytes = _client.inbound_buffer_bytes if has_descriptor else inbound
	_connect_timeout_ms = timeout_ms
	var stage: String = RsConfig.get_env("RS_RECEIVER_CREDIT_STAGE").strip_edges()
	if stage == "":
		stage = "submitted"
	if not RsLiveClient.CREDIT_STAGES.has(stage):
		_log("error: RS_RECEIVER_CREDIT_STAGE must be submitted or applied (got %s)" % JSON.stringify(stage))
		_quit(EXIT_USAGE)
		return
	if not _parse_resource_env(true):
		_quit(EXIT_USAGE)
		return
	if not _parse_perf_env() or not _parse_core_env() or not _parse_delivery_env():
		_quit(EXIT_USAGE)
		return
	var display_server: String = _init_report("live")
	if _rigid3d != null and not _configure_rigid3d(stage, display_server):
		_quit(EXIT_USAGE)
		return
	if not _open_cache():
		return
	if display_server == "headless" and stage == "submitted":
		# frame_post_draw never fires under --headless (main/main.cpp:4814-4839).
		_log("credit stage forced to applied under --headless")
		stage = "applied"
	_credit_stage = stage
	_live_report = {
		"url": _url,
		"credit_stage": _credit_stage,
		"inbound_buffer_bytes": _inbound_bytes,
		"presented": "unavailable",
		"acks_sent": _acks_sent,
		"stall": null,
		"reconnect": null,
		"resync": null,
	}
	if _late_poll:
		# Only when set, so every other live leg's applied.json is byte-for-byte what it was.
		_live_report["late_poll"] = true
	if _reconnect_on_loss:
		# Only when set, likewise.
		_live_report["loss_reconnects"] = _loss_reconnects
	_report["live"] = _live_report
	_stream_report = {
		"stream_id": null,
		"connection": null,
		"received_path": _received_path,
		"received_sha256": null,
		"received_bytes": 0,
		"end_seen": false,
		"closed_by": null,
		"close_code": null,
	}
	_streams.append(_stream_report)
	_log("mode live, url %s, out %s, received %s, credit %s, inbound %d, windows %s, stall %s, reconnect %s, resync %s, display %s" % [_url, _out_path, _received_path, _credit_stage, _inbound_bytes, JSON.stringify(_windows), "%d:%d" % [_stall_step, _stall_ms] if _stall_step >= 0 else "off", str(_reconnect_step) if _reconnect_step >= 0 else "off", str(_resync_step) if _resync_step >= 0 else "off", display_server])
	# Never the token itself (token-not-logged): only whether one is held.
	_log("protocol %s, credit window %d asked, token %s, manifest %s" % [RsWire.PROTOCOL, _credit_window, "held" if _token != "" else "none", _manifest_sha256 if _manifest_sha256 != "" else "none"])
	if display_server == "headless" and (not _windows.is_empty() or _shot_final):
		_fail(null, "shot-unavailable", "shot windows were requested, but the display server is headless")
		return

	_received_stored = 0
	if _received_cap != 0:
		DirAccess.make_dir_recursive_absolute(_received_path.get_base_dir())
		_received_file = FileAccess.open(_received_path, FileAccess.WRITE)
		if _received_file == null:
			_fail(null, "received-unwritable", "cannot write %s: %s" % [_received_path, error_string(FileAccess.get_open_error())])
			return
	_new_applier()
	if _perf != null:
		_perf.enable_render_time_measurement(get_viewport().get_viewport_rid())
	var opened: Error = OK
	if has_descriptor:
		_client.queue_descriptor_hello(_native_hello_facts())
		_client.connect_timeout_ms = _connect_timeout_ms
	else:
		_client = _make_live_client()
		_client.use_web_transport = use_wt
		_client.certificate_sha256 = wt_hashes
		_client.connect_timeout_ms = _connect_timeout_ms
		opened = _client.open(_url, _inbound_bytes)
	if opened != OK:
		_fail(null, "live-connect-failed", _open_failure(opened))
		return
	_live_phase = "connecting"
	_start_connect_clock(Time.get_ticks_msec())
	if _late_poll:
		# G7r: read, fetch-poll and apply just before this iteration's draw; the submitted ack is
		# still the same frame's frame_post_draw (_finish_apply connects it).
		RenderingServer.frame_pre_draw.connect(_process_live)
		_log("late poll: socket read and apply at frame_pre_draw")
	set_process(true)


## RS_RECEIVER_WT_URL: the loopback and LAN rules of RS_RECEIVER_URL, for https. A missing
## certificate hash is refused at open.
func _check_web_transport_env(wt_url: String, allow_lan: bool) -> bool:
	if RsConfig.get_env("RS_RECEIVER_URL").strip_edges() != "":
		_log("error: RS_RECEIVER_URL and RS_RECEIVER_WT_URL/RS_RECEIVER_WT_CERT_SHA256 are two transports; set one")
		return false
	var loopback: RegEx = RegEx.create_from_string("^https://(127\\.0\\.0\\.1|\\[::1\\]):[0-9]+/")
	var lan: RegEx = RegEx.create_from_string("^https://[0-9]{1,3}(\\.[0-9]{1,3}){3}:[0-9]+/")
	if loopback.search(wt_url) == null and not (allow_lan and lan.search(wt_url) != null):
		_log("error: RS_RECEIVER_WT_URL must be https://127.0.0.1:<port>/... or https://[::1]:<port>/... (loopback only, unless RS_RECEIVER_ALLOW_LAN=1 for https://<IPv4>:<port>/; got %s)" % JSON.stringify(wt_url))
		return false
	return true


func _open_failure(opened: Error) -> String:
	if _client.web_transport() != null:
		return "WebTransport %s: %s" % [_url, _client.last_error]
	return "connect_to_url(%s): %s" % [_url, error_string(opened)]


func _no_connection(state: WebSocketPeer.State) -> String:
	var detail: String = "no open connection to %s (state %d, close code %d)" % [_url, state, _client.close_code()]
	# A WebTransport connect that failed says why.
	if _client.web_transport() != null and _client.close_reason() != "":
		detail += ": " + _client.close_reason()
	return detail


## Check the destination before startup configuration or reopening the transport.
func _check_live_destination(url: String, has_descriptor: bool) -> bool:
	var loopback: bool = not RsLiveClient.loopback_origin(url).is_empty()
	if _rigid3d != null:
		if has_descriptor or not loopback:
			_log("error: rigid3d requires a standalone loopback RS_RECEIVER_URL (got %s)" % JSON.stringify(url))
			return false
		return true
	# A WebTransport session's https URL was checked at startup (_check_web_transport_env).
	if has_descriptor or loopback or (_client != null and _client.use_web_transport):
		return true
	# RS_RECEIVER_ALLOW_LAN=1 accepts ws://<IPv4>:<port>/..., including the
	# host's LAN address. A loopback literal must pass the authority check above.
	var allow_lan: bool = RsConfig.get_env("RS_RECEIVER_ALLOW_LAN").strip_edges() == "1"
	var lan_url: RegEx = RegEx.create_from_string("^ws://[0-9]{1,3}(\\.[0-9]{1,3}){3}:[0-9]+/")
	if allow_lan and not url.begins_with("ws://127.0.0.1:") and lan_url.search(url) != null:
		return true
	_log("error: RS_RECEIVER_URL must be ws://127.0.0.1:<port>/... or ws://[::1]:<port>/... (loopback only, unless RS_RECEIVER_ALLOW_LAN=1 for ws://<IPv4>:<port>/; got %s)" % JSON.stringify(url))
	return false


## The experimental grant is available only in the standalone, rendered loopback profile.
func _configure_rigid3d(stage: String, display_server: String) -> bool:
	if display_server == "headless" or stage != "submitted" \
			or DisplayServer.window_get_size() != RsRigid3DView.SIZE or _movement_active or _echo_run > 0 \
			or not _windows.is_empty() or _shot_final or _late_poll:
		_log("error: rigid3d requires a standalone 640x360 rendered loopback with submitted credit")
		return false
	_credit_window = 1
	_live_coding = ""
	_texture_encodings = "decoded"
	_gpu_format_mask.assign(GPU_FAMILIES)
	var control: String = RsConfig.get_env("RS_RECEIVER_RIGID3D_REPLAY")
	if _rigid3d_shows_missing and control in ["reverse", "no-depth"]:
		_log("error: rigid3d replay control %s applies to version 1 only" % control)
		return false
	match control:
		"", "normal", "end-with-picture":
			pass
		"reverse":
			_rigid3d.reverse_order = true
		"no-depth":
			_rigid3d.disable_depth = true
		"apply-failure", "draw-failure", "send-failure", "observer-failure", "disconnect-before-draw", "end-before-draw", "end-peer-close", "hello-failure":
			_rigid3d_fault = control
			_rigid3d_fault_seq = 2
		"draw-resume":
			_rigid3d_fault = control
			_rigid3d_fault_seq = 2
			_rigid3d_replay_resume_path = RsConfig.get_env("RS_RECEIVER_RIGID3D_OBSERVATIONS").path_join("resume-draw")
		"received-backlog":
			_rigid3d_fault = control
			_rigid3d_fault_seq = 2
		"idle-backlog":
			_rigid3d_fault = control
			_rigid3d_fault_seq = 1
		"submit-drain", "submit-disconnect", "submit-timeout", "submit-quit", "submit-overrun", \
		"submit-partial-timeout", "submit-cross-deadline", "submit-peer-close", "submit-peer-close-policy", "submit-partial-peer-close", \
		"submit-end-same-poll", "submit-end-before-drain", "submit-end-disconnect", "submit-end-timeout", "submit-end-quit", "submit-end-peer-close":
			_rigid3d_fault = control
			_rigid3d_fault_seq = 2
			if control in ["submit-overrun", "submit-partial-timeout", "submit-cross-deadline", "submit-peer-close", "submit-peer-close-policy", "submit-partial-peer-close", "submit-end-same-poll"]:
				var directory: String = RsConfig.get_env("RS_RECEIVER_RIGID3D_OBSERVATIONS")
				_rigid3d_replay_resume_path = directory.path_join("resume-submit-poll")
			if control in ["submit-partial-timeout", "submit-partial-peer-close"]:
				var target: String = RsConfig.get_env("RS_RECEIVER_RIGID3D_FILLER_WIRE_BYTES")
				if not target.is_valid_int() or target.to_int() < 134 or target.to_int() > 8 * 1024 * 1024:
					_log("error: partial submit replay needs a bounded filler wire size")
					return false
				_rigid3d_replay_partial_wire_bytes = target.to_int()
		"ready-short-write-failure", "invalidate-short-write-failure", "png-short-write-failure":
			pass
		_:
			_log("error: unknown rigid3d replay control %s" % control)
			return false
	var observer := RsRigid3DObserver.new()
	var observations: String = RsConfig.get_env("RS_RECEIVER_RIGID3D_OBSERVATIONS")
	if _rigid3d_shows_missing:
		# What the process holds stays valid over connections, as its picture does.
		_reconnect_memory = "keep"
		# A test run ends at its first error unless it asks for the reconnects.
		_reconnect_on_loss = _reconnect_on_loss or observations == ""
	var opened: Error = OK if _rigid3d_shows_missing and observations == "" else observer.open(observations)
	if opened != OK:
		_log("error: cannot open rigid3d observation directory (%s)" % error_string(opened))
		return false
	_rigid3d_observer = observer
	if control == "ready-short-write-failure":
		observer.replay_short_write_event = "ready"
		observer.replay_short_write_seq = 2
	elif control == "invalidate-short-write-failure":
		observer.replay_short_write_event = "invalidated"
		observer.replay_short_write_seq = 1
	elif control == "png-short-write-failure":
		observer.replay_short_png_seq = 2
	return observer.event("policies", {}, {
		"parameters_only": parameters_only, "reject_resource_redirects": reject_resource_redirects,
		"replay_control": control,
	})


## Validates protocol, credit, coding and manifest configuration before opening the connection.
func _parse_wire_env() -> bool:
	if _client == null or _client.descriptor.is_empty():
		var protocol_text: String = RsConfig.get_env("RS_RECEIVER_PROTOCOL").strip_edges()
		if protocol_text != "" and protocol_text != str(RsWire.VERSION):
			_log("error: RS_RECEIVER_PROTOCOL must be 24 (got %s)" % JSON.stringify(protocol_text))
			return false
	_credit_window = 2
	var window_text: String = RsConfig.get_env("RS_RECEIVER_CREDIT_WINDOW").strip_edges()
	if window_text != "":
		if not window_text.is_valid_int() or window_text.to_int() < 1 or window_text.to_int() > 8:
			_log("error: RS_RECEIVER_CREDIT_WINDOW must be in 1..8 (got %s)" % JSON.stringify(window_text))
			return false
		_credit_window = window_text.to_int()
	var coding_text: String = RsConfig.get_env("RS_RECEIVER_LIVE_CODING").strip_edges()
	match coding_text:
		"":
			_live_coding = "zstd-base,zstd"
		"zstd":
			_live_coding = "zstd"
		"off":
			_live_coding = ""
		_:
			_log("error: RS_RECEIVER_LIVE_CODING must be zstd or off (got %s)" % JSON.stringify(coding_text))
			return false
	_manifest_sha256 = RsConfig.get_env("RS_RECEIVER_MANIFEST_SHA256").strip_edges()
	if _manifest_sha256 != "" and not RsLiveClient.is_hex64(_manifest_sha256):
		_log("error: RS_RECEIVER_MANIFEST_SHA256 must be 64 lowercase hex (got %s)" % JSON.stringify(_manifest_sha256))
		return false
	var canvas2d_text: String = RsConfig.get_env("RS_RECEIVER_CANVAS2D").strip_edges()
	if canvas2d_text != "" and canvas2d_text != "0" and canvas2d_text != "1":
		_log("error: RS_RECEIVER_CANVAS2D must be 0 or 1 (got %s)" % JSON.stringify(canvas2d_text))
		return false
	canvas2d = canvas2d or canvas2d_text == "1"
	if canvas2d and _rigid3d != null:
		_log("error: canvas2d cannot be combined with rigid3d")
		return false
	return true


## A positive integer environment value, or `fallback` when unset; -1 (after logging) when
## malformed.
func _positive_env(variable: String, fallback: int) -> int:
	var text: String = RsConfig.get_env(variable).strip_edges()
	if text == "":
		return fallback
	if not text.is_valid_int() or text.to_int() < 1:
		_log("error: %s must be an integer >= 1 (got %s)" % [variable, JSON.stringify(text)])
		return -1
	return text.to_int()


## RS_RECEIVER_SHOT_WINDOWS: CSV of <step>:<from>-<to>, from <= to, each step once.
func _parse_windows() -> bool:
	var text: String = RsConfig.get_env("RS_RECEIVER_SHOT_WINDOWS").strip_edges()
	if text == "":
		return true
	var steps: Dictionary[int, bool] = {}
	for part: String in text.split(","):
		var token: String = part.strip_edges()
		var colon: int = token.find(":")
		var dash: int = token.find("-", colon + 1)
		var ok: bool = colon > 0 and dash > colon + 1 and dash < token.length() - 1
		var step_text: String = token.substr(0, colon) if ok else ""
		var from_text: String = token.substr(colon + 1, dash - colon - 1) if ok else ""
		var to_text: String = token.substr(dash + 1) if ok else ""
		ok = ok and step_text.is_valid_int() and from_text.is_valid_int() and to_text.is_valid_int()
		if ok:
			ok = step_text.to_int() >= 0 and from_text.to_int() >= 1 and from_text.to_int() <= to_text.to_int() and not steps.has(step_text.to_int())
		if not ok:
			_log("error: RS_RECEIVER_SHOT_WINDOWS must be a CSV of <step>:<from>-<to> (got %s)" % JSON.stringify(text))
			return false
		steps[step_text.to_int()] = true
		_windows.append({"step": step_text.to_int(), "from": from_text.to_int(), "to": to_text.to_int(), "shot": false})
	return true


## RS_RECEIVER_STALL (<step>:<ms>), RS_RECEIVER_RECONNECT (<step>) and RS_RECEIVER_RESYNC
## (<step>), each optional; every step must have a shot window.
func _parse_g1d_options() -> bool:
	var stall: String = RsConfig.get_env("RS_RECEIVER_STALL").strip_edges()
	if stall != "":
		var parts: PackedStringArray = stall.split(":")
		if parts.size() != 2 or not parts[0].is_valid_int() or not parts[1].is_valid_int() or parts[0].to_int() < 0 or parts[1].to_int() < 1:
			_log("error: RS_RECEIVER_STALL must be <step>:<ms> with ms >= 1 (got %s)" % JSON.stringify(stall))
			return false
		_stall_step = parts[0].to_int()
		_stall_ms = parts[1].to_int()
	for variable: String in ["RS_RECEIVER_RECONNECT", "RS_RECEIVER_RESYNC"]:
		var text: String = RsConfig.get_env(variable).strip_edges()
		if text == "":
			continue
		if not text.is_valid_int() or text.to_int() < 0:
			_log("error: %s must be a step >= 0 (got %s)" % [variable, JSON.stringify(text)])
			return false
		if variable == "RS_RECEIVER_RECONNECT":
			_reconnect_step = text.to_int()
		else:
			_resync_step = text.to_int()
	var memory: String = RsConfig.get_env("RS_RECEIVER_RECONNECT_MEMORY").strip_edges()
	if memory != "":
		if memory != "drop" and memory != "keep":
			_log("error: RS_RECEIVER_RECONNECT_MEMORY must be drop or keep (got %s)" % JSON.stringify(memory))
			return false
		_reconnect_memory = memory
	var on_loss: String = RsConfig.get_env("RS_RECEIVER_RECONNECT_ON_LOSS").strip_edges()
	if on_loss != "" and on_loss != "1":
		_log("error: RS_RECEIVER_RECONNECT_ON_LOSS must be 1 or unset (got %s)" % JSON.stringify(on_loss))
		return false
	_reconnect_on_loss = on_loss == "1"
	for named: Array in [["RS_RECEIVER_STALL", _stall_step], ["RS_RECEIVER_RECONNECT", _reconnect_step], ["RS_RECEIVER_RESYNC", _resync_step]]:
		var step: int = named[1]
		if step >= 0 and _window_of(step).is_empty():
			_log("error: %s names step %d, which has no RS_RECEIVER_SHOT_WINDOWS window" % [named[0], step])
			return false
	return true


## The shot window of `step` ({} when there is none).
func _window_of(step: int) -> Dictionary:
	for window: Dictionary in _windows:
		if window["step"] == step:
			return window
	return {}


## A new logical connect (the first connection, or a reconnect with all its retries).
func _start_connect_clock(now_msec: int) -> void:
	_connect_ran_msec = 0
	_connect_counted_msec = now_msec


## Counts one frame callback of connecting; true once the total exceeds the connect timeout. A
## freeze runs the callback before the socket has moved, so a long gap counts as one step.
func _connect_timed_out(now_msec: int) -> bool:
	_connect_ran_msec += mini(now_msec - _connect_counted_msec, CONNECT_STEP_MAX_MS)
	_connect_counted_msec = now_msec
	return _connect_ran_msec > _connect_timeout_ms


func _process_live() -> void:
	if _finished:
		return
	if _rigid3d_fault == "draw-resume" and _rigid3d_draw_suspended and FileAccess.file_exists(_rigid3d_replay_resume_path):
		# Replay only: the peer lets the suspended draw happen.
		_rigid3d_draw_suspended = false
		RenderingServer.set_render_loop_enabled(true)
	var observe_submit_race: bool = false
	var buffered_before_poll: int = 0
	if not _rigid3d_submit_entry.is_empty() and _client.state() == WebSocketPeer.STATE_OPEN:
		if _rigid3d_replay_submit_waiting and _rigid3d_replay_resume_path != "":
			# Replay only: let the peer inspect the kernel backlog before resuming.
			if not FileAccess.file_exists(_rigid3d_replay_resume_path):
				if _rigid3d_fault == "submit-partial-timeout":
					var now_us: int = Time.get_ticks_usec()
					if now_us >= _rigid3d_submit_deadline_us and not _rigid3d_replay_deadline_held:
						_rigid3d_replay_deadline_held = true
						if not _rigid3d_observer.event("submit_deadline_held", _rigid3d_picture, {"deadline_us": _rigid3d_submit_deadline_us}):
							_fail(_last_seq_or_null(), "rigid3d-observer", "could not record held submit deadline")
							return
					if now_us < _rigid3d_submit_deadline_us + RIGID3D_SUBMIT_TIMEOUT_US:
						return
				elif Time.get_ticks_usec() < _rigid3d_submit_deadline_us:
					return
			observe_submit_race = true
			buffered_before_poll = _client.outbound_buffered_amount()
	var poll_entered_us: int = Time.get_ticks_usec() if not _rigid3d_submit_entry.is_empty() else 0
	if not _rigid3d_submit_entry.is_empty() and _client.state() == WebSocketPeer.STATE_OPEN \
			and _rigid3d_submit_expired(poll_entered_us):
		return
	if observe_submit_race and _rigid3d_fault == "submit-cross-deadline":
		_replay_poll_across_submit_deadline()
	elif _rigid3d_submit_entry.is_empty() or _client.state() == WebSocketPeer.STATE_OPEN:
		_client.poll()
	var poll_returned_us: int = Time.get_ticks_usec() if observe_submit_race else 0
	var state: WebSocketPeer.State = _client.state()
	if _live_phase == "streaming" and state != WebSocketPeer.STATE_OPEN and _rigid3d_reconnects():
		# At the first sight: a close handshake may never finish, and nothing more is read from it.
		_lose_rigid3d_connection("live-disconnected", _client.close_reason(), _client.close_code())
		return
	if _rigid3d != null and _end_seen and state != WebSocketPeer.STATE_OPEN and not _rigid3d_end_close_seen:
		# Read before the loss handling below clears it; CLOSED may come frames after CLOSING.
		_rigid3d_end_close_seen = true
		_rigid3d_end_unfinished = _rigid3d_unfinished()
	if _rigid3d != null and _live_phase == "streaming" and state != WebSocketPeer.STATE_OPEN and not _rigid3d_loss_seen:
		# Read before the loss handling below cancels and drops it.
		_rigid3d_loss_seen = true
		var lost: String = _rigid3d_unsettled()
		if lost != "":
			_rigid3d_lost_unsettled = lost
	var lost_submit: bool = not _rigid3d_submit_entry.is_empty() and state != WebSocketPeer.STATE_OPEN
	# Observe the send independently of the packets from this poll. Keep Rust
	# credit held until all of those packets have passed validation.
	if not _rigid3d_submit_entry.is_empty() and state == WebSocketPeer.STATE_OPEN \
			and _client.outbound_buffered_amount() == 0:
		if not _record_rigid3d_submit(Time.get_ticks_usec()):
			_fail(_rigid3d_submit_entry["seq"], "rigid3d-observer", "could not record the successful submitted ACK send")
			return
	if observe_submit_race:
		if not _rigid3d_observer.event("submit_race_poll", _rigid3d_picture, {
			"open": state == WebSocketPeer.STATE_OPEN, "buffered_before": buffered_before_poll,
			"buffered_after": _client.outbound_buffered_amount(),
			"packets": _client.peer.get_available_packet_count(),
			"entered_us": poll_entered_us, "returned_us": poll_returned_us,
			"deadline_us": _rigid3d_submit_deadline_us,
		}):
			_fail(_last_seq_or_null(), "rigid3d-observer", "could not record replay submit race")
			return
	if not _rigid3d_submit_entry.is_empty() and state == WebSocketPeer.STATE_OPEN \
			and not _rigid3d_submit_drained and _rigid3d_submit_expired(Time.get_ticks_usec()):
		return
	var lost_code: int = -1
	var lost_reason: String = ""
	if lost_submit:
		lost_code = _client.close_code()
		lost_reason = _client.close_reason()
		if not _cancel_rigid3d_draw():
			_fail(null, "rigid3d-observer", "could not record unresolved submitted ACK")
			return
		state = WebSocketPeer.STATE_CLOSED
	if _reconnect_due and _live_phase == "streaming" and not _submit_pending:
		_begin_reconnect()
		return
	match _live_phase:
		"connecting":
			if state == WebSocketPeer.STATE_OPEN:
				if _rigid3d != null and not _send_rigid3d_hello():
					return
				_live_phase = "streaming"
				_rigid3d_opened_ms = Time.get_ticks_msec()
				if _reconnect_record.has("opened_us") and _reconnect_record["opened_us"] == null:
					_reconnect_record["opened_us"] = Time.get_ticks_usec()
				if _rigid3d == null:
					_applier.coding_open(_live_coding, _inbound_bytes)
					_coding_on = true
				if _rigid3d == null and _client.descriptor.is_empty():
					_client.send_text(_client.protocol_call("client_hello", JSON.stringify(_native_hello_facts())))
				_log("connected to %s as connection %d (subprotocol %s); hello sent" % [_url, _conn_index, _client.selected_protocol()])
			elif _connect_timed_out(Time.get_ticks_msec()):
				_client.give_up_connect()
				_fail(null, "live-connect-failed", _after_quit_timer(_no_connection(state)))
			elif state == WebSocketPeer.STATE_CLOSED:
				if not _reconnecting or _rigid3d_shows_missing:
					_fail(null, "live-connect-failed", _no_connection(state))
					return
				# A reconnect can race the host's teardown of connection 1 (one receiver at a time: a
				# second gets 503), so it retries until the connect timeout.
				var reconnect: Dictionary = _reconnect_record
				reconnect["connect_attempts"] = RsWire.as_int(reconnect["connect_attempts"]) + 1
				var opened: Error = _reopen_live_client()
				if opened != OK:
					_fail(null, "live-connect-failed", _after_quit_timer(_open_failure(opened)))
			return
		"reconnect-waiting":
			if Time.get_ticks_msec() >= _deadline_msec:
				var lost_reason_text: String = _rigid3d_loss["reason"]
				_begin_loss_reconnect(RsWire.as_int(_rigid3d_loss["code"]), lost_reason_text)
			return
		"reconnect-closing":
			# Connection 1 closes (1000) before anything of connection 2 starts.
			if state == WebSocketPeer.STATE_CLOSED or Time.get_ticks_msec() > _deadline_msec:
				_start_next_connection()
			return
		"draining":
			# The receiver closed after the end record; wait for the close handshake.
			if state == WebSocketPeer.STATE_CLOSED or Time.get_ticks_msec() > _deadline_msec:
				_stream_report["closed_by"] = "receiver"
				_stream_report["close_code"] = 1000
				_finish_live()
			return
	if _rigid3d != null and state != WebSocketPeer.STATE_OPEN:
		if not _cancel_rigid3d_draw():
			_fail(null, "rigid3d-observer", "could not record pending submit loss")
			return
		if state == WebSocketPeer.STATE_CLOSING:
			# Invalidate on first observed loss, even while the close handshake is in flight.
			if not _rigid3d_disconnect_started:
				_rigid3d_disconnect_started = true
				if not _rigid3d_picture.is_empty() and not _revoke_rigid3d("disconnect"):
					_fail(null, "rigid3d-observer", "could not record disconnect")
					return
				if not _rigid3d_shows_missing:
					_rigid3d.clear()
					_applier.dispose()
			return
	if _rigid3d == null or state == WebSocketPeer.STATE_OPEN:
		_drain_packets()
	if _finished or _live_phase == "reconnect-waiting":
		return
	# An end record can still have a final apply in flight. Only abandon it if
	# the disconnected host would otherwise leave us retrying indefinitely.
	var retrying := not _pending_apply.is_empty() and _fetcher != null and _fetcher.retry_hash() != ""
	if state != WebSocketPeer.STATE_OPEN and (not _end_seen or retrying or _rigid3d != null):
		if state == WebSocketPeer.STATE_CLOSING:
			return  # wait for the handshake to finish; the code is final then
		if not _pending_apply.is_empty():
			if _fetcher != null:
				_fetcher.cancel()
			_pending_apply = {}
		var code: int = lost_code if lost_submit else _client.close_code()
		var reason: String = lost_reason if lost_submit else _client.close_reason()
		_stream_report["closed_by"] = "host"
		_stream_report["close_code"] = code
		# The host's error text and its close arrive together, so the close reason (which repeats
		# the error's reason) is what a Godot client can rely on.
		if _end_seen and _rigid3d == null:
			_fail(_last_seq_or_null(), "live-disconnected", "the connection closed during a resource retry after the end record")
		elif code == 1008 and reason == "unauthorized" and not _session_seen:
			# G7l: the /7 host checks the hello's token after the upgrade; its refusal before any
			# session is the /7 analogue of /6's 401 upgrade.
			_fail(null, "live-connect-failed", "unauthorized: the host closed with %d before any session" % code)
		elif code == 1002 or code == 1008 or code == 1009:
			_fail(_last_seq_or_null(), "host-error", "%s: the host closed with %d" % [reason, code])
		elif _end_seen:
			# A 3D stream only (the 2D case was taken above). Nothing reconnects past the end record.
			_end_rigid3d_stream(code, reason)
		elif _reconnect_on_loss and _session_seen and _loss_reconnects.size() < LOSS_RECONNECTS_MAX:
			# A due quit timer that a lost picture fails starts no further connection.
			if _rigid3d != null and _maybe_finish_live(Time.get_ticks_usec()):
				return
			_begin_loss_reconnect(code, reason)
		else:
			_fail(_last_seq_or_null(), "live-disconnected", "the connection closed (code %d %s) without an end record" % [code, JSON.stringify(reason)])
		return
	# Godot can receive a picture and flush the ACK in the same poll. Validate
	# everything the poll exposed while the Rust credit is still held.
	if not _rigid3d_submit_entry.is_empty() and not _advance_rigid3d_submit():
		return
	# A transaction waiting for its HTTP fetches (G2c2) is applied once they are all in.
	if not _pending_apply.is_empty() and (_rigid3d == null or state == WebSocketPeer.STATE_OPEN):
		if _cache.background:
			_poll_load()
		else:
			_poll_fetches()
		if _finished or not _pending_apply.is_empty():
			return
	elif _rigid3d_shows_missing:
		if _session_seen and state == WebSocketPeer.STATE_OPEN and not _take_missing():
			return
	elif _cache.background and not _collect_files(0):
		return
	# Apply the newest accepted transaction, at most one per _process, never while a submit is
	# pending (the host waits for it under submitted credit anyway).
	if not _waiting.is_empty() and not _submit_pending and (_rigid3d == null or state == WebSocketPeer.STATE_OPEN):
		_apply_newest()
		if _finished or not _pending_apply.is_empty():
			return
	if _rigid3d_redraw_due and not _submit_pending and not _rigid3d_shown.is_empty():
		_redraw_rigid3d()
		if _finished or _live_phase == "reconnect-waiting":
			return
	if _fallback_due and _pending_apply.is_empty() and not _submit_pending:
		_begin_apply({"seq": _last_applied_seq, "fallback": true}, {}, _empty_resources())
		if _finished or not _pending_apply.is_empty():
			return
	_prefetch_idle(state)
	if _end_seen and _waiting.is_empty() and not _submit_pending and (_rigid3d == null or state == WebSocketPeer.STATE_OPEN):
		if _shot_final and not _final_shot_done:
			# RS_RECEIVER_SHOT_FINAL: the last applied state, drawn once more, before the close.
			_final_shot_done = true
			_submit_pending = true
			RenderingServer.frame_post_draw.connect(_after_final_shot, CONNECT_ONE_SHOT)
			return
		# The receiver closes: the host lingers for this close after sending the end record, because
		# a WebSocketPeer loses any message that arrives in the same poll() as a close frame
		# (wsl_peer.cpp: no packets once the state is not OPEN; a clean close clears in_buffer).
		if _rigid3d != null:
			if _rigid3d_fault == "end-peer-close":
				# Replay only: the peer answers the drained ACK with its CLOSE, which must be seen
				# before this receiver closes. Bounded: without it the leg ends inconclusive.
				if _rigid3d_replay_close_hold_us == 0:
					_rigid3d_replay_close_hold_us = Time.get_ticks_usec() + RIGID3D_SUBMIT_TIMEOUT_US
				if Time.get_ticks_usec() < _rigid3d_replay_close_hold_us:
					return
			if not _revoke_rigid3d("end"):
				_fail(null, "rigid3d-observer", "could not record stream end")
				return
			_rigid3d.clear()
			_applier.dispose()
		if _fetcher != null and _prefetch_reserved >= 0:
			_fetcher.cancel()
			_prefetch_reserved = -1
		_live_phase = "draining"
		_closing_by_receiver = true
		_client.close(1000, "end seen")
		_deadline_msec = Time.get_ticks_msec() + CLOSE_WAIT_MS
		return


## The first thing still unsettled for an accepted picture of a 3D stream, or "".
func _rigid3d_unsettled() -> String:
	if not _pending_apply.is_empty():
		return "a picture still being fetched or retried"
	if not _rigid3d_submit_entry.is_empty():
		return "an acknowledgement not known to be sent"
	if not _waiting.is_empty() or _submit_pending or _fallback_due:
		return "a picture not drawn"
	return ""


## The same at the end record's close, where the last picture must also be invalidated as ended.
func _rigid3d_unfinished() -> String:
	var left: String = _rigid3d_unsettled()
	if left == "" and not _rigid3d_end_revoked:
		return "a picture not drawn"
	return left


## The host closed a 3D connection after its end record. The stream is finished only when every
## accepted picture was settled at the first sight of the close and the close is a clean 1000.
func _end_rigid3d_stream(code: int, reason: String) -> void:
	if _rigid3d_end_unfinished == "" and code == 1000:
		_finish_live()
		return
	var left: String = "not with a clean 1000" if _rigid3d_end_unfinished == "" else "leaving %s" % _rigid3d_end_unfinished
	_fail(_last_seq_or_null(), "live-disconnected", "the connection closed (code %d %s) after the end record, %s" % [code, JSON.stringify(reason), left])


## Replay-only wrapper: the call enters before the deadline and returns after it.
func _replay_poll_across_submit_deadline() -> void:
	_client.poll()
	var remaining_us: int = _rigid3d_submit_deadline_us - Time.get_ticks_usec()
	if remaining_us >= 0:
		OS.delay_msec(ceili(float(remaining_us) / 1000.0) + 1)


## RS_RECEIVER_RECONNECT, part 1: after the reconnect step's shot and submitted ack, close
## connection 1 with 1000. Anything the host sent after that ack is never read (a stream the
## receiver closed may stop short of the host's tap).
func _begin_reconnect() -> void:
	_reconnect_due = false
	_live_phase = "reconnect-closing"
	_closing_by_receiver = true
	if _rigid3d != null and not _rigid3d_submit_entry.is_empty():
		if not _cancel_rigid3d_draw():
			_fail(null, "rigid3d-observer", "could not record submit cancellation for reconnect")
			return
		if not _revoke_rigid3d("disconnect"):
			_fail(null, "rigid3d-observer", "could not revoke readiness for reconnect")
			return
	if _client.state() == WebSocketPeer.STATE_OPEN or _rigid3d == null:
		_stream_report["closed_by"] = "receiver"
		_stream_report["close_code"] = 1000
		_client.close(1000, "reconnect")
	_deadline_msec = Time.get_ticks_msec() + CLOSE_WAIT_MS
	_log("reconnect: closing connection %d after seq %d" % [_conn_index, _last_applied_seq])


## RS_RECEIVER_RECONNECT_ON_LOSS (as amended): the connection closed
## without an end record and not by a host error (a frozen page's socket, 1006 on resume). The
## recovery is RS_RECEIVER_RECONNECT's part 2, unscheduled: dispose, then a fresh session whose
## first transaction is the host's newest state. The host treats the lost connection as gate 1d's
## killed receiver. Ordinary streams wait for any pending frame_post_draw before reconnecting.
func _begin_loss_reconnect(code: int, reason: String) -> void:
	if _submit_pending:
		if _rigid3d == null:
			return
		if not _cancel_rigid3d_draw():
			_fail(null, "rigid3d-observer", "could not record pending submit loss")
			return
	var record: Dictionary = {
		"connection": _conn_index,
		"code": code,
		"reason": reason,
		"after_seq": _last_applied_seq,
		"after_frame": _last_applied_frame,
		"lost_us": Time.get_ticks_usec(),
		"connect_attempts": 1,
		"created_rids": null,
		"freed_by_apply": null,
		"owned_before_dispose": null,
		"freed_rids": null,
		"leftover_rids": null,
		"closed_us": null,
		"opened_us": null,
	}
	if _loss_reconnects.size() < LOSS_RECONNECTS_MAX:
		_loss_reconnects.append(record)
	_reconnect_record = record
	_log("reconnect-on-loss: connection %d lost (code %d %s) after seq %d; reconnecting" % [_conn_index, code, JSON.stringify(reason), _last_applied_seq])
	_start_next_connection()


## RS_RECEIVER_RECONNECT, part 2: finish connection 1's received file, free every RID the applier
## made (dispose), and open connection 2 with a new received file and a new decoder stream; its
## first message is a fresh session.
func _start_next_connection() -> void:
	if _rigid3d != null:
		if not _cancel_rigid3d_draw():
			_fail(null, "rigid3d-observer", "could not record submit cancellation before reconnect")
			return
		if not _rigid3d_picture.is_empty() and not _revoke_rigid3d("disconnect"):
			_fail(null, "rigid3d-observer", "could not record disconnect")
			return
		if not _rigid3d_shows_missing:
			_rigid3d.clear()
		_rigid3d_disconnect_started = false
		_rigid3d_loss_seen = false
		_rigid3d_end_revoked = false
		_rigid3d_end_close_seen = false
		_end_seen = false
	if _received_file != null:
		_received_file.flush()
		_received_file.close()
		_received_file = null
	# G6s (live-buffer trim): `_data` no longer holds the whole connection; `_received_path` is
	# its exact byte-for-byte mirror (every message was store_buffer()+flush()ed as it arrived),
	# so the final sha256 is read back from disk once here rather than carried in memory.
	_stream_report["received_sha256"] = _received_sha256()
	_stream_report["received_bytes"] = _data_received_bytes
	var owned_before: int = _applier.owned_rids()
	# Version 3 disposes when the next connection's first picture is there.
	var freed: int = 0 if _rigid3d_shows_missing else _applier.dispose()
	var leftover: int = _applier.owned_rids()
	var reconnect: Dictionary = _reconnect_record
	reconnect["created_rids"] = _applier.created_rids
	reconnect["freed_by_apply"] = _applier.freed_by_apply
	reconnect["owned_before_dispose"] = owned_before
	reconnect["freed_rids"] = freed
	reconnect["leftover_rids"] = leftover
	reconnect["closed_us"] = Time.get_ticks_usec()
	_log("reconnect: disposed %d RIDs (created %d, freed while applying %d, left %d)" % [freed, _applier.created_rids, _applier.freed_by_apply, leftover])

	if _coding_on:
		# W11d: the closed connection's coding stats; the next opens its own decoder.
		_coding_reports.append(_applier.coding_stats())
		_coding_on = false
	if _rigid3d_shows_missing and _rigid3d_opened_ms == 0:
		# The host may be away for hours: an attempt that never opened leaves no file and no row.
		_streams.pop_back()
	else:
		_conn_index += 1
	_rigid3d_opened_ms = 0
	_received_path = "%s-%d.%s" % [_received_base.get_basename(), _conn_index, _received_base.get_extension()]
	_received_stored = 0
	_data_received_bytes = 0
	# Before anything below can fail: the next attempt takes away the last row, which must be this
	# connection's and not the lost one's.
	_stream_report = {
		"stream_id": null,
		"connection": null,
		"received_path": _received_path,
		"received_sha256": null,
		"received_bytes": 0,
		"end_seen": false,
		"closed_by": null,
		"close_code": null,
	}
	_streams.append(_stream_report)
	if _received_cap != 0:
		_received_file = FileAccess.open(_received_path, FileAccess.WRITE)
		if _received_file == null:
			_fail(null, "received-unwritable", "cannot write %s: %s" % [_received_path, error_string(FileAccess.get_open_error())])
			return
	_data = PackedByteArray()
	_inline_since_applied = 0
	# G2c2: connection 2 owes nothing to connection 1: payloads come from its own inline records,
	# the cache directory or a fetch, never from this process's memory. G6l (keep): the memory
	# map survives, content-addressed and verified by hash, so nothing held is fetched again.
	reconnect["memory"] = _reconnect_memory
	reconnect["memory_hashes"] = _cache.memory_hashes()
	if _cache.background:
		_cache.drop_reads()
		var unwritten: String = _cache.flush_files()
		_take_prefetch_writes()
		if unwritten != "":
			_fail_with_error(_last_seq_or_null(), unwritten)
			return
	reconnect["cache_hashes"] = _cache.cache_hashes()
	if _reconnect_memory == "drop":
		_cache.clear_memory()
	_pending_apply = {}
	_fallback_due = false
	if _fetcher != null:
		_drop_rigid3d_bodies()
		_fetcher.cancel()
	_reset_prefetch()
	_session_seen = false
	_stream_id = ""
	_waiting.clear()
	_coalesced.clear()
	_coalesced_drawn = []
	_previous_unsupported = {}
	_previous_unsupported_list = []
	_closing_by_receiver = false
	_reconnecting = true
	var opened: Error = _reopen_live_client()
	if opened != OK:
		_fail(null, "live-connect-failed", _open_failure(opened))
		return
	_live_phase = "connecting"
	_start_connect_clock(Time.get_ticks_msec())


func _transport_skip() -> void:
	var had_picture: bool = _movement_active and not movement_picture().is_empty()
	_applier.transport_skip()
	if had_picture:
		movement_invalidated.emit()


## Receives every available packet (binary records, or the host's error text).
func _drain_packets() -> void:
	for packet: Dictionary in _client.take_packets():
		var data: PackedByteArray = packet["data"]
		if not packet["binary"]:
			_handle_host_error_text(data)
			return
		if _coding_on:
			# W11d: decoded before anything parses it.
			var code: int = _applier.coding_decode(data)
			if code == 0:
				# Plain-coded records may have arrived for this patch since the resync.
				_transport_skip()
				continue  # a based transaction the decoder skips until the resync's full: no accept, no ack
			if code < 0:
				var coding_seq: int = _applier.coding_seq()
				var coding_error: String = _applier.coding_error()
				if coding_seq == 0:
					_fail_with_error(_last_seq_or_null(), coding_error)
					return
				_coding_resyncs += 1
				_transport_skip()
				_send(RsLiveClient.resync(_stream_id, coding_seq, "coding"))
				_log("coding: seq %d did not decode (%s); resync asked" % [coding_seq, coding_error])
				continue
			if code == 1:
				data = _applier.coding_output()
		_receive_binary(data)
		if _finished or _live_phase == "reconnect-waiting":
			return


func _handle_host_error_text(data: PackedByteArray) -> void:
	var message: String = data.get_string_from_utf8()
	var parsed: Dictionary = _client.host_error(message)
	var detail: String = "%s: %s" % [parsed["reason"], parsed["detail"]] if parsed["ok"] else "unexpected text message %s" % JSON.stringify(message)
	if parsed["ok"] and parsed["reason"] == "unauthorized" and not _session_seen:
		# As for a close 1008 with reason `unauthorized` (a browser may deliver both).
		_fail(null, "live-connect-failed", detail)
		return
	_fail(_last_seq_or_null(), "host-error", detail)


## Releases cached payloads the core no longer references after accept or apply.
func _take_released() -> void:
	for value: Variant in _applier.take_released():
		var hash: String = value
		_cache.release(hash)


## W11d: the /11 store evidence after an apply: memory entries against |names(S)| + |C| (the bound
## `store-bounded` judges), the dynamic geometry held and the rule's drops; the per-transaction row
## (and, under a full log, the held bodies' SHA-256) on `entry`.
func _note_w11(entry: Dictionary) -> void:
	var w: Dictionary = _applier.w11_counters()
	var entries: int = _cache.memory_entries()
	var bound: int = RsWire.as_int(w.get("names", 0)) + RsWire.as_int(w.get("carried", 0))
	_w11_init()
	_w11["applied"] = RsWire.as_int(_w11["applied"]) + 1
	_w11["store_max_entries"] = maxi(RsWire.as_int(_w11["store_max_entries"]), entries)
	_w11["store_max_excess"] = maxi(RsWire.as_int(_w11["store_max_excess"]), entries - bound)
	_w11["names_max"] = maxi(RsWire.as_int(_w11["names_max"]), RsWire.as_int(w.get("names", 0)))
	_w11["carried_max"] = maxi(RsWire.as_int(_w11["carried_max"]), RsWire.as_int(w.get("carried", 0)))
	_w11["dynamic_meshes_max"] = maxi(RsWire.as_int(_w11["dynamic_meshes_max"]), RsWire.as_int(w.get("dynamic_meshes", 0)))
	_w11["dynamic_bytes_max"] = maxi(RsWire.as_int(_w11["dynamic_bytes_max"]), RsWire.as_int(w.get("dynamic_bytes", 0)))
	_w11["released_total"] = w.get("released_total", 0)
	_w11["dynamic_bodies_total"] = w.get("bodies_total", 0)
	_w11["dynamic_body_bytes_total"] = w.get("body_bytes_total", 0)
	_w11["cache_released"] = _cache.released
	_w11["cache_released_bytes"] = _cache.released_bytes
	if _log_mode != "summary" and not _digest_none:
		entry["w11"] = {"store_entries": entries, "names": w.get("names", 0), "carried": w.get("carried", 0), "dynamic_meshes": w.get("dynamic_meshes", 0), "dynamic_surfaces": w.get("dynamic_surfaces", 0)}
		entry["dynamic_sha256"] = _applier.dynamic_sha256()
		var after: Dictionary = _applier.w11_counters()
		_w11["dynamic_checked"] = after.get("dynamic_checked", 0)
		var mismatched: int = RsWire.as_int(after.get("dynamic_mismatched", 0))
		if mismatched > RsWire.as_int(_w11["dynamic_mismatched"]) and _w11["first_mismatch_seq"] == null:
			_w11["first_mismatch_seq"] = entry["seq"]
		_w11["dynamic_mismatched"] = mismatched


## W11d: the /11 evidence block, in GSW's `gsw.w11` key names (W11c) where they mean the same.
func _w11_init() -> void:
	if not _w11.is_empty():
		return
	_w11 = {
		"applied": 0, "store_max_entries": 0, "store_max_excess": 0, "released_total": 0,
		"dynamic_bodies_total": 0, "dynamic_body_bytes_total": 0, "dynamic_checked": 0,
		"dynamic_mismatched": 0, "first_mismatch_seq": null, "dynamic_undrawn": 0, "names_max": 0,
		"carried_max": 0, "dynamic_meshes_max": 0, "dynamic_bytes_max": 0, "cache_released": 0,
		"cache_released_bytes": 0,
	}


func _receive_binary(message: PackedByteArray) -> void:
	var now_us: int = Time.get_ticks_usec()
	var offset: int = _data.size()
	_data.append_array(message)
	if _received_file != null and (_received_cap < 0 or _received_stored + message.size() <= _received_cap):
		_received_file.store_buffer(message)
		_received_file.flush()
		_received_stored += message.size()
	elif not _stream_report.get("received_truncated", false):
		_stream_report["received_truncated"] = true
	_data_received_bytes += message.size()
	_stream_report["received_bytes"] = _data_received_bytes
	if not _session_seen:
		# The first message is the magic followed by exactly the session record.
		var split: Dictionary = RsWire.split_records(message)
		var split_errors: PackedStringArray = split["errors"]
		if split_errors.size() > 0:
			_fail_with_error(null, split_errors[0])
			return
		var records: Array[Dictionary] = split["records"]
		if records.size() != 1:
			_fail(null, "live-framing", "the first message holds %d records, expected exactly the session" % records.size())
			return
		_session_seen = true
		_begin_session(_accept_session(_data, 8))
		# G6s (live-buffer trim): the session record is the whole of this message; nothing of
		# it is needed once applied, so `_data` goes back to empty rather than growing for the
		# rest of the connection.
		_data = PackedByteArray()
		return
	var expected_seq: int = _last_seq() + 1
	var decode_t0: int = Time.get_ticks_usec() if _perf != null else 0
	var accepted: Dictionary = _accept_record(_data, offset)
	if _perf != null:
		_perf.decode_us.add(Time.get_ticks_usec() - decode_t0)
	var errors: PackedStringArray = accepted["errors"]
	var record: Dictionary = accepted["record"]
	var meta: Dictionary = record["meta"]
	var kind: String = accepted["kind"]
	if errors.size() > 0:
		var seq: Variant = null
		if kind == "transaction" or kind == "":
			seq = RsWire.as_int(meta["seq"]) if RsWire.is_int(meta.get("seq")) else expected_seq
		if RsWire.code_of(errors[0]) in _PREDICT_ERROR_CODES and seq != null:
			# W13d (render-stream.md "Limits and validation"): the reconstructed blocks
			# missed `predict_check` (W13r: or a block's zero runs failed), so the core applied
			# nothing; resync as W11t's coding does (reason `coding`), and the core holds every
			# patch until the full transaction.
			var failed_seq: int = RsWire.as_int(seq)
			if not _rigid3d_submit_entry.is_empty():
				_fail(seq, "rigid3d-credit-overrun", "prediction recovery while submitted credit is held")
				return
			if _rigid3d != null and not _revoke_rigid3d("prediction", {"failed_seq": failed_seq}):
				_fail(seq, "rigid3d-observer", "could not revoke readiness for prediction recovery")
				return
			_predict_resyncs += 1
			_coding_resyncs += 1
			_transport_skip()
			var sent: Error = _send(RsLiveClient.resync(_stream_id, failed_seq, "coding"))
			if _rigid3d != null:
				if sent != OK:
					_fail(seq, "rigid3d-send", "coding resync: %s" % error_string(sent))
					return
				if not _rigid3d_observer.event("resync_sent", _rigid3d_session_key(), {"failed_seq": failed_seq, "reason": "coding"}):
					_fail(seq, "rigid3d-observer", "could not record coding resync")
					return
			_log("predict: seq %d failed predict-check (%s); resync asked" % [failed_seq, errors[0]])
			_data = PackedByteArray()
			return
		_fail_with_error(seq, errors[0])
		return
	if kind == "held":
		# W13d: a patch predicted from the transaction that failed predict-check: no accept, no ack.
		_data = PackedByteArray()
		return
	if RsWire.as_int(record["byte_length"]) != message.size():
		_fail(null, "live-framing", "a message of %d bytes holds a %d-byte record; every message after the first is exactly one record" % [message.size(), RsWire.as_int(record["byte_length"])])
		return
	match kind:
		"resource":
			# Inline payloads: kept for the transactions that
			# follow; no ack.
			_receive_resource(record)
		"transaction":
			var entry: Dictionary = _transaction_entry(_conn_index, meta, record)
			entry["received_us"] = now_us
			# G7mm: the main-loop iteration whose poll read the transaction; motion-monotonic counts
			# a hold in frames (submitted_process_frame - received_process_frame).
			entry["received_process_frame"] = Engine.get_process_frames()
			if _log_mode != "summary":
				_transactions.append(entry)
			var received_seq: int = entry["seq"]
			if _rigid3d != null:
				if not _accept_rigid3d_picture(entry, meta):
					return
				if _rigid3d_injects("received-backlog", received_seq) and not _queue_rigid3d_replay_backlog(received_seq):
					return
				if not _send_rigid3d_ack(received_seq, "received", now_us):
					return
			else:
				_send(RsLiveClient.ack(_stream_id, received_seq, "received", now_us))
				_acks_sent["received"] = RsWire.as_int(_acks_sent["received"]) + 1
			# Only the resolved state after the newest accepted transaction can be applied; an older
			# waiting one is superseded (never happens under credit: one in flight).
			_waiting.append({"entry": entry, "meta": meta})
		"end":
			_end_seen = true
			_stream_report["end_seen"] = true
			_report["end_seen"] = true
			if _rigid3d != null:
				var picture: Dictionary = _rigid3d_picture if not _rigid3d_picture.is_empty() else _rigid3d_session_key()
				if not _rigid3d_observer.event("end_read", picture):
					_fail(_last_seq_or_null(), "rigid3d-observer", "could not record stream end read")
					return
				# A picture still being applied, drawn or sent needs its key until the
				# send outcome is known. Revoke existing readiness immediately.
				if _rigid3d_picture.is_empty() or not _rigid3d_observer.current().is_empty():
					if not _revoke_rigid3d("end"):
						_fail(_last_seq_or_null(), "rigid3d-observer", "could not record stream end")
						return
				if _rigid3d_fault in ["end-before-draw", "end-peer-close"] and _rigid3d_draw_suspended:
					_rigid3d_draw_suspended = false
					RenderingServer.set_render_loop_enabled(true)
			_log("end record after %d transactions" % _applier.transactions)
		"item_meta":
			# The core validates and holds metadata for its transaction. No separate ack.
			pass
		"input_echo":
			# Input echo: the core's matcher took the ready or echo record. Nothing to apply, no ack.
			pass
		"hint":
			# Hints are advisory and never acked. Selection waits until the idle GET.
			_receive_hint(meta)
		_:
			_fail(null, "live-framing", "unexpected %s record" % kind)
	# G6s (live-buffer trim): every message after the first is exactly one record (enforced
	# above), so `_data` holds nothing more to decode once this one is accepted; the next
	# message's `offset := _data.size()` starts back at 0. Bounds receiver RSS by the largest
	# in-flight record instead of growing with total bytes received.
	_data = PackedByteArray()


func _apply_newest() -> void:
	var newest: Dictionary = _waiting[_waiting.size() - 1]
	if _granted_window > 1:
		# G7q: every older waiting transaction is applied with the newest (the resolved state).
		for index: int in range(_waiting.size() - 1):
			_coalesced.append(_waiting[index]["entry"])
	_waiting.clear()
	var entry: Dictionary = newest["entry"]
	var meta: Dictionary = newest["meta"]
	_end_wait_on_folded_full(entry)
	_mark_coalesced(entry)
	if _refuse_for_resync(entry):
		_refuse_coalesced()
		return
	_begin_apply(entry, meta, _empty_resources())


## G7rf: a fold applied during a resync wait can hold the forced full and a later patch. The full
## ends the wait: the folded transactions before it are refused without a second resync (the host
## already has one outstanding), the full and the ones after it apply with the newest, so the
## newest is never refused. No-op unless waiting and the newest is not itself the full.
func _end_wait_on_folded_full(newest_entry: Dictionary) -> void:
	if _resync_step < 0 or not _awaiting_full or newest_entry["encoding"] == "full":
		return
	var at: int = -1
	for index: int in range(_coalesced.size()):
		if _coalesced[index]["encoding"] == "full":
			at = index
	if at < 0:
		return
	_awaiting_full = false
	_log("resync: full transaction seq %d arrived (folded with seq %d)" % [RsWire.as_int(_coalesced[at]["seq"]), RsWire.as_int(newest_entry["seq"])])
	var kept: Array[Dictionary] = []
	for index: int in range(_coalesced.size()):
		if index < at:
			_coalesced[index]["skipped"] = "resync"
			_echo_drop(RsWire.as_int(_coalesced[index]["seq"]))
		else:
			kept.append(_coalesced[index])
	_coalesced = kept


## G7q: marks every folded transaction with the seq it is applied with, as soon as it is folded
## (so a fetch made for it, or a failure while applying, is attributed to that seq).
func _mark_coalesced(newest_entry: Dictionary) -> void:
	for folded: Dictionary in _coalesced:
		folded["coalesced_into"] = newest_entry["seq"]


## G7q: the newest was refused for a resync, so the transactions folded into it are refused with
## it, each with its own resync (the host frees every later window slot on the first, and the rest
## arrive stale).
func _refuse_coalesced() -> void:
	for folded: Dictionary in _coalesced:
		folded.erase("coalesced_into")
		folded["skipped"] = "resync"
		_echo_drop(RsWire.as_int(folded["seq"]))
		_send(RsLiveClient.resync(_stream_id, RsWire.as_int(folded["seq"]), "injected"))
	_coalesced.clear()


## Applies one file-mode transaction (its payloads fetched or in memory) and records it.
func _apply_file_transaction(meta: Dictionary, record: Dictionary, seq: int, prefetched: Dictionary) -> void:
	var applied: Dictionary = _fetch_and_apply(FILE_STREAM, seq, prefetched)
	if not applied["ok"]:
		return
	var stats: Dictionary = applied["stats"]
	# Each round refuses a variant for good, so this ends.
	while _fallback_due:
		if not _fetch_and_apply(FILE_STREAM, seq)["ok"]:
			return
	_record_transaction(meta, record, stats)



## The payloads the current resolved state needs that are neither in memory nor in the cache
## directory (or every one not in memory, under ignore-cache): what live mode fetches over HTTP.
func _http_misses() -> Array[String]:
	var out: Array[String] = []
	if _fetcher == null:
		return out
	var need: Dictionary = _applier.needed()
	var mesh_hashes: Array = need["mesh_hashes"]
	var shader_hashes: Array = need["shader_hashes"]
	var ktx2_hashes: Array = need["ktx2_hashes"] if need.has("ktx2_hashes") else []
	var needed_hashes: Array = need["hashes"]
	_cache.set_incoming(needed_hashes)
	for value: Variant in needed_hashes:
		var hash: String = value
		if _cache.has_in_memory(hash):
			continue
		if not _cache.ignore_cache and _cache.cache_has(hash, mesh_hashes.has(hash), shader_hashes.has(hash),
				ktx2_hashes.has(hash)):
			continue
		out.append(hash)
	return out


## Version 3: the fetcher's completed bodies do not outlive the connection's picture.
func _drop_rigid3d_bodies() -> void:
	if _rigid3d_shows_missing and _fetcher != null:
		_fetcher.drop_bodies()


## Version 3: neither cache budget may evict what the incoming picture needs or the drawn one
## names. Every payload is needed here before its bytes are first inserted, and stays held until
## the core releases it (_take_released): the drawn picture names it until its replacement.
func _hold_rigid3d_needs(hashes: Array) -> void:
	if _rigid3d_shows_missing:
		_cache.hold(hashes)


## Applies `entry` once every payload it needs is available; until then its HTTP fetches run
## (_poll_fetches) and the previous state stays on screen. `resources` carries the fetch counters
## of the passes so far.
func _begin_apply(entry: Dictionary, meta: Dictionary, resources: Dictionary) -> void:
	# G8kf: transcode what is already here first; a refused variant makes the entry need `decoded`,
	# which the miss check below then fetches.
	if _rigid3d_shows_missing:
		_rigid3d_redraw_due = false
		_rigid3d_shown = {"entry": entry, "meta": meta}
		_finish_apply(entry, meta, _rigid3d_fetched)
		_rigid3d_fetched = {}
		_ask_missing()
		return
	if _cache.background:
		_begin_load(entry, meta, resources)
		return
	var entry_seq: int = entry["seq"]
	for _round: int in range(64):
		# A refusal can select another file from the directory on the next round.
		var incoming: Array = _applier.needed()["hashes"]
		_cache.set_incoming(incoming)
		var refused: Array[Dictionary] = _applier.screen_variants(_cache, true)
		if refused.is_empty():
			break
		_note_variant_fallbacks(refused, _conn_index, entry_seq)
	var misses: Array[String] = _http_misses()
	# W11d: inline-fetch-zero, before every GET.
	for miss: String in misses:
		var refused: String = _applier.check_fetch(miss)
		if refused != "":
			_fail_with_error(entry_seq, refused)
			return
	if not misses.is_empty():
		_pending_apply = {"entry": entry, "meta": meta, "resources": resources}
		_fetcher.start(misses)
		_poll_fetches()
		return
	_finish_apply(entry, meta, resources)


## One _process step of the pending transaction's fetches: each completed GET is verified,
## decoded and cached (RsResourceCache.add_fetched) and recorded; an error fails the replay at
## that transaction; when the queue is done the transaction is applied (after one more miss check:
## a newer state accepted meanwhile may need more).
func _poll_fetches() -> void:
	# Recheck once per newer state and blocked hash, before a due retry can run.
	if not _waiting.is_empty():
		var retry := _fetcher.retry_hash()
		if retry != "" and (_pending_apply.get("checked_hash") != retry or _pending_apply.get("checked_count") != _waiting.size()):
			_pending_apply["checked_hash"] = retry
			_pending_apply["checked_count"] = _waiting.size()
			_fetcher.retain_needed(_http_misses())
	var done: bool = _fetcher.poll()
	if not done:
		return
	# A WebTransport session that ended took its GETs with it. The close is what to report (and
	# may reconnect from): _process_live sees it closed and drops this pending apply.
	if _fetcher.session_lost() and not _end_seen:
		return
	# Newer records may already have released bodies completed by this queue.
	if not _waiting.is_empty() and not _fetcher.results.is_empty():
		_fetcher.retain_needed(_http_misses())
	var pending: Dictionary = _pending_apply
	_pending_apply = {}
	if _rigid3d_observer != null:
		_rigid3d_quit_fetch_us = Time.get_ticks_usec()
	var entry: Dictionary = pending["entry"]
	var resources: Dictionary = pending["resources"]
	var seq: int = entry["seq"]
	for result: Dictionary in _fetcher.results:
		if not _take_fetched(result, seq, resources):
			return
	var meta: Dictionary = pending["meta"]
	if (_granted_window > 1 or entry.has("fallback")) and not _waiting.is_empty():
		# G7q: newer transactions arrived while this one fetched, and the resolved state is the
		# newest's: this one folds into it (after one more miss check, as below).
		if not entry.has("fallback"):
			_coalesced.append(entry)
		var newest: Dictionary = _waiting[_waiting.size() - 1]
		for index: int in range(_waiting.size() - 1):
			_coalesced.append(_waiting[index]["entry"])
		_waiting.clear()
		var newest_entry: Dictionary = newest["entry"]
		var newest_meta: Dictionary = newest["meta"]
		_end_wait_on_folded_full(newest_entry)
		_mark_coalesced(newest_entry)
		if _refuse_for_resync(newest_entry):
			_refuse_coalesced()
			return
		_begin_apply(newest_entry, newest_meta, resources)
		return
	_begin_apply(entry, meta, resources)


## Verifies and keeps one completed GET and records it. False when it failed the replay.
func _take_fetched(result: Dictionary, seq: int, resources: Dictionary) -> bool:
	var hash: String = result["hash"]
	var start_us: int = result["start_us"]
	var end_us: int = result["end_us"]
	var got_bytes: int = result["bytes"]
	var error: String = result["error"]
	var fetch_entry: Dictionary = {
		"stream": _conn_index, "seq": seq, "hash": hash, "source": "http",
		"status": result["status"], "bytes": got_bytes, "start_us": start_us, "end_us": end_us,
		"verified": false, "delay_us": result["delay_us"], "headers": result["headers"],
		# G8kz: the bytes that crossed the wire (the coded body's length), the coding the
		# response named, and the time spent decoding it; `bytes` is the identity size.
		"wire_bytes": result["wire_bytes"], "content_encoding": result["content_encoding"],
		"decode_us": result["decode_us"],
	}
	resources["fetch_us"] = RsWire.as_int(resources["fetch_us"]) + (end_us - start_us)
	if error == "":
		# A 200 body: verified against its name first (a mismatch leaves verified false).
		var body: PackedByteArray = result["data"]
		fetch_entry["kind"] = RsResourceCache.payload_kind(body)
		if fetch_entry["kind"] == "shader":
			resources["shader_payload_fetches"] = RsWire.as_int(resources.get("shader_payload_fetches", 0)) + 1
		error = _cache.add_fetched(hash, body, "GET %s" % hash)
		fetch_entry["verified"] = not error.begins_with("resource-hash-mismatch")
		if _rigid3d_shows_missing:
			# The cache owns the payload now; a released one must not live on here.
			result["data"] = PackedByteArray()
	# G6s: dropped under RS_RECEIVER_LOG=summary (fetch_entry is still mutated above, just
	# never kept). P3-HX: the row log snapshots a row, so it is appended once it is final.
	if _log_mode != "summary":
		_fetches.append(fetch_entry)
	# Version 3: a receiver stopped from outside writes no applied.json, so the journal
	# gets the row too.
	if _rigid3d_shows_missing and _rigid3d_observer != null:
		var verified: bool = fetch_entry["verified"]
		if not _rigid3d_observer.fetched(_rigid3d_picture, hash, result["status"], verified):
			_fail(seq, "rigid3d-observer", "could not record a finished fetch")
			return false
	if result.get("outcome") in ["temporary", "missing"]:
		return true  # Version 3 draws without it.
	if error != "":
		if result.get("joined", false):
			# A speculative body failed verification. Leave the hash missing so the next
			# load round starts its fresh demand GET, whose failure is ordinary.
			_summary["prefetch_failed"] += 1
			return true
		_fail_with_error(seq, error)
		return false
	resources["fetched"] = RsWire.as_int(resources["fetched"]) + 1
	resources["fetched_bytes"] = RsWire.as_int(resources["fetched_bytes"]) + got_bytes
	_summary["fetched_bytes"] = RsWire.as_int(_summary["fetched_bytes"]) + got_bytes
	_fetched_hashes[hash] = true
	_summary["distinct_fetched"] = _fetched_hashes.size()
	return true


## A 2D live stream's _begin_apply(). What the newest state needs is read, checked and uploaded
## first, over as many frames as LOAD_BUDGET_US asks for, while the last picture stays. A state
## whose needs are in memory and fit the budget is applied in the frame it arrives in. A cached
## file takes one frame more: the worker reads it. Without a fetcher (inline delivery) there is
## nothing to wait for but files and uploads.
func _begin_load(entry: Dictionary, meta: Dictionary, resources: Dictionary) -> void:
	_pending_apply = {"entry": entry, "meta": meta, "resources": resources}
	if _start_misses(RsWire.as_int(entry["seq"])):
		_poll_load()


func _reset_prefetch() -> void:
	_prefetch_hints.clear()
	_prefetch_tried.clear()
	_prefetch_stored.clear()
	_prefetch_reserved = -1
	_prefetch_spent = 0
	_prefetch_writing = false
	_prefetch_first_applied = false
	_prefetch_disabled = false
	_prefetch_log_pending = false
	_prefetch_used_logged = false


func _prefetch_enabled() -> bool:
	return _prefetch_budget > 0 and not _prefetch_disabled and _live and _rigid3d == null and _rigid3d_version == 0 \
		and _cache.background and not _cache.ignore_cache and _cache.dir != "" and _fetcher != null \
		and _applier.supports_hint_select()


func _receive_hint(meta: Dictionary) -> void:
	var kind: String = meta["type"]
	if kind == "resource_hint":
		_summary["hints_received"] += 1
		if not _prefetch_enabled() or meta.get("cause") != "integrator":
			return
		var hint: Dictionary = {"hash": meta["hash"], "priority": meta["priority"], "checked_at": -1}
		# Insert after all equal priorities, keeping record order for ties.
		var index: int = 0
		while index < _prefetch_hints.size() and _prefetch_hints[index]["priority"] <= hint["priority"]:
			index += 1
		_prefetch_hints.insert(index, hint)
		_prefetch_log_pending = true
	elif kind == "resource_unhint":
		for hint: Dictionary in _prefetch_hints:
			if hint["hash"] == meta["hash"]:
				_prefetch_hints.erase(hint)
				break


## Poll the shared fetcher even when no picture needs it. Start at most one idle GET, using the
## latest accepted state's delivery selection and keeping the remaining budget in decoded bytes.
func _prefetch_idle(state: WebSocketPeer.State) -> void:
	if _prefetch_budget <= 0 or _fetcher == null or state != WebSocketPeer.STATE_OPEN:
		return
	if _prefetch_reserved >= 0:
		_fetcher.poll()
		_take_prefetch_transfer()
	_prefetch_maybe_log()
	if not _prefetch_enabled() or not _session_seen or not _prefetch_first_applied or _end_seen \
			or not _pending_apply.is_empty() or not _waiting.is_empty() or not _fetcher.done() \
			or _prefetch_reserved >= 0 or _prefetch_writing:
		return
	for hint: Dictionary in _prefetch_hints.duplicate():
		if hint["checked_at"] == _applier.transactions:
			continue
		var selected: Dictionary = _applier.hint_select(str(hint["hash"]))
		if selected.is_empty():
			hint["checked_at"] = _applier.transactions
			continue
		_prefetch_hints.erase(hint)
		var hash: String = selected["hash"]
		var size: int = RsWire.as_int(selected["bytes"])
		if selected["encoding"] == "uastc" or _prefetch_tried.has(hash) or size > _prefetch_budget - _prefetch_spent \
				or _cache.has_in_memory(hash) or _cache.cache_has(hash) or _cache.cache_has(hash, false, false, true) \
				or _applier.check_fetch(hash) != "":
			continue
		if _fetcher.start_background(hash, size):
			_prefetch_reserved = size
			_prefetch_spent += size
			_prefetch_tried[hash] = true
			return
	_prefetch_maybe_log()


func _take_prefetch_transfer() -> void:
	if _prefetch_reserved < 0:
		return
	var result: Dictionary = _fetcher.take_background()
	if result.is_empty():
		return
	_prefetch_spent -= _prefetch_reserved
	_prefetch_reserved = -1
	if result["error"] != "":
		_summary["prefetch_failed"] += 1
		if result.get("size_mismatch", false):
			_prefetch_disabled = true
			_prefetch_hints.clear()
		return
	_prefetch_spent += RsWire.as_int(result["bytes"])
	if not result["joined"]:
		var body: PackedByteArray = result["data"]
		_prefetch_writing = _cache.add_prefetched(str(result["hash"]), body)
		if not _prefetch_writing:
			_summary["prefetch_failed"] += 1


func _take_prefetch_writes() -> void:
	if not _prefetch_writing:
		return
	for result: Dictionary in _cache.take_prefetch_results():
		_prefetch_writing = false
		if result["error"] != "":
			_summary["prefetch_failed"] += 1
			continue
		_summary["prefetched_files"] += 1
		_summary["prefetched_bytes"] += result["payload_bytes"]
		_prefetch_stored[result["hash"]] = true


func _prefetch_maybe_log() -> void:
	if _prefetch_log_pending and _prefetch_hints.is_empty() and _prefetch_reserved < 0 and not _prefetch_writing \
			and _pending_apply.is_empty():
		_prefetch_log_pending = false
		_log_prefetch("list done")


func _note_prefetched_needed(hashes: Array) -> void:
	if _prefetch_stored.is_empty():
		return
	for hash: String in hashes:
		if _prefetch_stored.erase(hash):
			_summary["prefetched_needed"] += 1
			if not _prefetch_used_logged:
				_prefetch_used_logged = true
				_log_prefetch("first needed")


func _log_prefetch(event: String) -> void:
	_log("prefetch %s: hints=%d files=%d bytes=%d failed=%d needed=%d" % [
		event, _summary["hints_received"], _summary["prefetched_files"], _summary["prefetched_bytes"],
		_summary["prefetch_failed"], _summary["prefetched_needed"]])


## Queues the GETs for what neither memory nor the cache directory has. False when it failed.
func _start_misses(seq: int) -> bool:
	var misses: Array[String] = _http_misses()
	# W11d: inline-fetch-zero, before every GET.
	for miss: String in misses:
		var refused: String = _applier.check_fetch(miss)
		if refused != "":
			_fail_with_error(seq, refused)
			return false
	if _fetcher != null:
		_fetcher.start(misses)
	return true


## One _process step of a load; the apply runs in the step that finds nothing missing.
func _poll_load() -> void:
	var deadline_us: int = Time.get_ticks_usec() + _load_budget_us
	# Each round refuses a variant for good or folds in what arrived, so this ends.
	while _advance_load(deadline_us):
		var entry: Dictionary = _pending_apply["entry"]
		var seq: int = entry["seq"]
		var refused: Array[Dictionary] = _applier.screen_variants(_cache)
		if not refused.is_empty():
			_note_variant_fallbacks(refused, _conn_index, seq)
		elif (_granted_window > 1 or entry.has("fallback")) and not _waiting.is_empty():
			# G7q: the resolved state is the newest's: this transaction folds into it.
			if not _fold_pending():
				return
		elif _http_misses().is_empty():
			var meta: Dictionary = _pending_apply["meta"]
			var resources: Dictionary = _pending_apply["resources"]
			_pending_apply = {}
			_finish_apply(entry, meta, resources)
			return
		if not _start_misses(seq):
			return


## Moves the pending load to the newest waiting transaction. False when that one is refused.
func _fold_pending() -> bool:
	var entry: Dictionary = _pending_apply["entry"]
	if not entry.has("fallback"):
		_coalesced.append(entry)
	var newest: Dictionary = _waiting[_waiting.size() - 1]
	for index: int in range(_waiting.size() - 1):
		_coalesced.append(_waiting[index]["entry"])
	_waiting.clear()
	var newest_entry: Dictionary = newest["entry"]
	_end_wait_on_folded_full(newest_entry)
	_mark_coalesced(newest_entry)
	if _refuse_for_resync(newest_entry):
		_pending_apply = {}
		_refuse_coalesced()
		return false
	_pending_apply["entry"] = newest_entry
	_pending_apply["meta"] = newest["meta"]
	return true


## Fetches, reads, checks and uploads until `deadline_us`. True when everything that the newest
## state needs and that can be had without another GET is in memory and uploaded.
func _advance_load(deadline_us: int) -> bool:
	var retry: String = _fetcher.retry_hash() if _fetcher != null else ""
	if _fetcher != null and not _waiting.is_empty() and (_pending_apply.get("checked_count") != _waiting.size() \
			or (retry != "" and _pending_apply.get("checked_hash") != retry)):
		# Once per newer state and blocked hash, before a due retry can run.
		_pending_apply["checked_count"] = _waiting.size()
		_pending_apply["checked_hash"] = retry
		_fetcher.retain_needed(_http_misses())
	var fetched: bool = _fetcher == null or _fetcher.poll()
	_take_prefetch_transfer()
	# A WebTransport session that ended took its GETs with it. The close is what to report (and
	# may reconnect from): _process_live sees it closed and drops this load.
	if _fetcher != null and fetched and _fetcher.session_lost() and not _end_seen:
		return false
	var entry: Dictionary = _pending_apply["entry"]
	var seq: int = entry["seq"]
	var resources: Dictionary = _pending_apply["resources"]
	# Each step does at least one payload, whatever the time, so that a load ends.
	var progress: bool = false
	while _fetcher != null and not _fetcher.results.is_empty():
		var result: Dictionary = _fetcher.results.pop_front()
		# A newer state may have released it: kept now, nothing would let go of it again.
		if result["error"] == "" and not _waiting.is_empty():
			var wanted: Array = _applier.needed()["hashes"]
			if not wanted.has(result["hash"]):
				continue
		if not _take_fetched(result, seq, resources):
			return false
		progress = true
		if Time.get_ticks_usec() >= deadline_us:
			break
	if not _collect_files(deadline_us, not progress):
		return false
	progress = progress or _cache.collected
	var need: Dictionary = _applier.needed()
	var hashes: Array = need["hashes"]
	var mesh_hashes: Array = need["mesh_hashes"]
	var shader_hashes: Array = need["shader_hashes"]
	var ktx2_hashes: Array = need["ktx2_hashes"] if need.has("ktx2_hashes") else []
	var variant_hashes: Array = need["variant_hashes"] if need.has("variant_hashes") else []
	_cache.set_incoming(hashes)
	_note_prefetched_needed(hashes)
	var reading: bool = false
	for value: Variant in hashes:
		var hash: String = value
		if _cache.has_in_memory(hash):
			continue
		if _cache.reading(hash):
			reading = true
			continue
		var ktx2: bool = ktx2_hashes.has(hash)
		if _cache.ignore_cache or not _cache.cache_has(hash, mesh_hashes.has(hash), shader_hashes.has(hash), ktx2):
			continue
		reading = _cache.read_ahead(hash, mesh_hashes.has(hash), shader_hashes.has(hash), ktx2, false,
				not ktx2 and not variant_hashes.has(hash)) or reading
	if reading and not OS.has_feature("threads"):
		# Read already: there is no worker to wait for.
		if not _collect_files(deadline_us, not progress):
			return false
		progress = progress or _cache.collected
		reading = hashes.any(_cache.reading)
	var hits: int = _cache.read_hashes.size()
	resources["cache_hits"] = RsWire.as_int(resources["cache_hits"]) + hits
	_summary["cache_hits"] = RsWire.as_int(_summary["cache_hits"]) + hits
	_cache.read_hashes.clear()
	var refused: Array[Dictionary] = []
	var uploaded: bool = _applier.upload_ahead(_cache, deadline_us, not progress, refused)
	if not refused.is_empty():
		_note_variant_fallbacks(refused, _conn_index, seq)  # the next step reads or fetches the fallbacks
	return uploaded and fetched and not reading and (_fetcher == null or _fetcher.results.is_empty())


## Takes in what the cache's worker finished. False when that failed the replay.
func _collect_files(deadline_us: int, force: bool = true) -> bool:
	var error: String = _cache.collect_files(deadline_us, force)
	_take_prefetch_writes()
	_prefetch_maybe_log()
	if error == "":
		return true
	_fail_with_error(_last_seq_or_null(), error)
	return false


func _finish_apply(entry: Dictionary, meta: Dictionary, prefetched: Dictionary) -> void:
	var seq_applied: int = entry["seq"]
	var staged: Node3D
	var world: Dictionary = {}
	var prepare: Callable = Callable()
	var prepared: Array[Node3D] = []
	if _rigid3d != null:
		if not _rigid3d_policies_active():
			_fail(seq_applied, "rigid3d-policy", "receiver policies changed before apply")
			return
		world = meta.get("rigid3d", {})
		if _rigid3d_shows_missing:
			prepare = _prepare_rigid3d_materials.bind(world, prepared)
		else:
			staged = _rigid3d.stage(world)
			if staged == null:
				_fail(seq_applied, "rigid3d-apply", "failed to stage accepted world")
				return
	var applied: Dictionary = _fetch_and_apply(_conn_index, seq_applied, prefetched, prepare)
	if not prepared.is_empty():
		staged = prepared[0]
	if not applied["ok"]:
		if staged != null:
			staged.free()
		return
	if staged != null:
		# No draw can intervene between the canvas apply and installing the staged world.
		if _rigid3d_injects("apply-failure", seq_applied):
			staged.free()
			_fail(seq_applied, "rigid3d-apply", "injected failure after canvas apply")
			return
		if _rigid3d_shows_missing:
			_rigid3d.replace_materials(self, staged)
			_rigid3d.retain(world)
			if not _rigid3d_observer.event("live", _rigid3d_picture, _rigid3d.live_rows(_applier.rigid3d_drawn())):
				_fail(seq_applied, "rigid3d-observer", "could not record the live resources")
				return
		else:
			_rigid3d.replace(self, staged)
	if entry.has("fallback"):
		return  # The state its transaction already acked.
	var stats: Dictionary = applied["stats"]
	var now_us: int = Time.get_ticks_usec()
	entry["applied_us"] = now_us
	_note_live_applied(now_us)
	_note_applied(entry, meta, stats)
	var seq: int = entry["seq"]
	# G7q: the transactions folded into this apply first, in seq order.
	for folded: Dictionary in _coalesced:
		folded["process_frame"] = entry["process_frame"]
		folded["applied_us"] = now_us
		folded["coalesced_into"] = seq
		_send(RsLiveClient.ack(_stream_id, RsWire.as_int(folded["seq"]), "applied", now_us))
		_acks_sent["applied"] = RsWire.as_int(_acks_sent["applied"]) + 1
	if not _coalesced.is_empty():
		_log("seq %d applied with %s (credit window %d)" % [seq, str(_coalesced.map(func(f: Dictionary) -> int: return RsWire.as_int(f["seq"]))), _granted_window])
	var folded_now: Array[Dictionary] = _coalesced
	_coalesced = []
	if _rigid3d != null:
		if not _send_rigid3d_ack(seq, "applied", now_us):
			return
	else:
		_send(RsLiveClient.ack(_stream_id, seq, "applied", now_us))
		_acks_sent["applied"] = RsWire.as_int(_acks_sent["applied"]) + 1
	if _echo_run > 0:
		_echo_applied(seq)
	if _conn_index == 1 and not _marked_first_applied:
		_marked_first_applied = true
	var step: int = -1
	var frame: int = entry["frame"]
	for window: Dictionary in _windows:
		if not window["shot"] and frame >= RsWire.as_int(window["from"]) and frame <= RsWire.as_int(window["to"]):
			step = window["step"]
			window["shot"] = true
			break
	if step >= 0 and not _dump_state(seq):
		return
	if _rigid3d != null:
		_submit_pending = true
		_rigid3d_post_draw = _after_rigid3d_draw.bind(entry, _conn_index)
		RenderingServer.frame_post_draw.connect(_rigid3d_post_draw, CONNECT_ONE_SHOT)
		if _conn_index == 1 and (_rigid3d_injects("disconnect-before-draw", seq) or _rigid3d_injects("end-before-draw", seq) \
				or _rigid3d_injects("end-peer-close", seq) or _rigid3d_injects("draw-resume", seq)):
			RenderingServer.set_render_loop_enabled(false)
			_rigid3d_draw_suspended = true
			if not _rigid3d_observer.event("draw_paused", _rigid3d_picture):
				_fail(seq, "rigid3d-observer", "could not record suspended draw")
		return
	if _credit_stage == "submitted" or step >= 0:
		_coalesced_drawn = folded_now
		_submit_pending = true
		RenderingServer.frame_post_draw.connect(_after_post_draw.bind(entry, step), CONNECT_ONE_SHOT)


## The first frame_post_draw after an apply: a due shot, then the `submitted` ack.
func _after_post_draw(entry: Dictionary, step: int) -> void:
	if _finished:
		return
	var seq: int = entry["seq"]
	if step >= 0:
		var path: String = _save_shot(seq)
		if path == "":
			return
		_shots.append({
			"stream": _conn_index,
			"seq": seq,
			"step": step,
			"path": path,
			"state_path": _state_paths.get(_seq_name(seq)),
			"process_frame": Engine.get_process_frames(),
			"applied_through": _last_applied_seq,
			# the wire frame this shot's transaction was published at,
			# so a realtime-timeline checker can find the right shot without the per-transaction
			# array RS_RECEIVER_LOG=summary drops.
			"frame": RsWire.as_int(entry["frame"]),
		})
		_log("shot step %d seq %d frame %d -> %s" % [step, seq, RsWire.as_int(entry["frame"]), path])
	if step >= 0 and step == _stall_step and _live_report["stall"] == null:
		# RS_RECEIVER_STALL: an injected receiver delay (a blocked main loop), not GPU-limited work;
		# the host sees it only as a credit that does not come back.
		var start_us: int = Time.get_ticks_usec()
		OS.delay_msec(_stall_ms)
		var end_us: int = Time.get_ticks_usec()
		_live_report["stall"] = {
			"step": step,
			"ms": _stall_ms,
			"after_seq": seq,
			"after_frame": RsWire.as_int(entry["frame"]),
			"start_us": start_us,
			"end_us": end_us,
			"injected": true,
			"mechanism": "OS.delay_msec on the receiver main thread after frame_post_draw, before the submitted ack",
		}
		_log("stall: blocked %d us after the step %d shot (seq %d), injected" % [end_us - start_us, step, seq])
	var now_us: int = Time.get_ticks_usec()
	entry["submitted_us"] = now_us
	# the main-loop iteration of this submitted
	# ack. Equal to the entry's process_frame when the transaction was applied and drawn in one
	# iteration. Recorded next to received_process_frame for the hold-in-frames check.
	entry["submitted_process_frame"] = Engine.get_process_frames()
	# G7q: each transaction folded into this draw gets its own submitted ack first.
	for folded: Dictionary in _coalesced_drawn:
		folded["submitted_us"] = now_us
		folded["submitted_process_frame"] = Engine.get_process_frames()
		_send(RsLiveClient.ack(_stream_id, RsWire.as_int(folded["seq"]), "submitted", now_us))
		_acks_sent["submitted"] = RsWire.as_int(_acks_sent["submitted"]) + 1
	_coalesced_drawn = []
	_send(RsLiveClient.ack(_stream_id, seq, "submitted", now_us))
	_acks_sent["submitted"] = RsWire.as_int(_acks_sent["submitted"]) + 1
	if _conn_index == 1 and not _marked_first_submitted:
		_marked_first_submitted = true
	_submit_pending = false
	if step >= 0 and step == _reconnect_step and _live_report["reconnect"] == null:
		_live_report["reconnect"] = {
			"step": step,
			"after_seq": seq,
			"after_frame": RsWire.as_int(entry["frame"]),
			"connect_attempts": 1,
			"created_rids": null,
			"freed_by_apply": null,
			"owned_before_dispose": null,
			"freed_rids": null,
			"leftover_rids": null,
			"closed_us": null,
		}
		_reconnect_record = _live_report["reconnect"]
		_reconnect_due = true


func _rigid3d_policies_active() -> bool:
	return parameters_only and reject_resource_redirects and _cache.parameters_only


func _rigid3d_session_key() -> Dictionary:
	return {"generation": _conn_index, "session_id": _report.get("session_id"), "stream_id": _stream_id}


func _revoke_rigid3d(reason: String, extra: Dictionary = {}) -> bool:
	if _end_seen:
		if _rigid3d_end_revoked:
			return true
		_rigid3d_end_revoked = true
		reason = "end"
	var picture: Dictionary = _rigid3d_picture if not _rigid3d_picture.is_empty() else _rigid3d_session_key()
	_rigid3d_picture = {}
	return _rigid3d_observer.revoke(reason, picture, extra)


## The local fixture driver must get current readiness before each gesture.
func rigid3d_ready_picture() -> Dictionary:
	if _rigid3d_observer == null or _finished or _client.state() != WebSocketPeer.STATE_OPEN \
			or not _rigid3d_policies_active():
		return {}
	return _rigid3d_observer.current()


func _accept_rigid3d_picture(entry: Dictionary, meta: Dictionary) -> bool:
	var seq: int = entry["seq"]
	if not _rigid3d_submit_entry.is_empty():
		_fail(seq, "rigid3d-credit-overrun", "replacement while submitted credit is held")
		return false
	if not _rigid3d_picture.is_empty() and not _revoke_rigid3d("replacement", {"next_seq": seq}):
		_fail(seq, "rigid3d-observer", "could not revoke the replaced picture")
		return false
	var world: Dictionary = meta["rigid3d"]
	var camera_pose: Array = world["camera"]
	var list: String = "objects" if _rigid3d_shows_missing else "meshes"
	var placed: Array = world[list]
	var poses: Array[Dictionary] = []
	for object: Dictionary in placed:
		var object_pose: Array = object["pose"]
		if _rigid3d_shows_missing:
			var color: Color = object["color"]
			poses.append({
				"mesh": object["mesh"], "material": object["material"], "color": [color.r, color.g, color.b],
				"texture": object["texture"], "pose": _rigid3d_pose_values(object_pose),
			})
		else:
			poses.append({"color": object["color"], "pose": _rigid3d_pose_values(object_pose)})
	_rigid3d_picture = _rigid3d_session_key()
	_rigid3d_picture.merge({
		"seq": seq, "frame": entry["frame"], "encoding": entry["encoding"],
		"record_sha256": entry["record_sha256"], "viewport": [640, 360],
		"camera": _rigid3d_pose_values(camera_pose), list: poses,
	})
	if not _rigid3d_observer.event("accepted", _rigid3d_picture):
		_fail(seq, "rigid3d-observer", "could not record accepted picture")
		return false
	return true


static func _rigid3d_pose_values(columns: Array) -> Array:
	var values: Array = []
	for column: Vector3 in columns:
		values.append([column.x, column.y, column.z])
	return values


func _rigid3d_injects(fault: String, seq: int) -> bool:
	return _rigid3d_fault == fault and _rigid3d_fault_seq == seq


func _send_rigid3d_ack(seq: int, stage: String, now_us: int) -> bool:
	var sent: Error = _send(RsLiveClient.ack(_stream_id, seq, stage, now_us))
	if sent != OK:
		_fail(seq, "rigid3d-send", "%s ACK: %s" % [stage, error_string(sent)])
		return false
	return _record_rigid3d_ack(seq, stage, now_us)


func _record_rigid3d_ack(seq: int, stage: String, now_us: int) -> bool:
	if not _journal_rigid3d_ack(stage, now_us):
		_fail(seq, "rigid3d-observer", "could not record the successful %s ACK send" % stage)
		return false
	return true


func _journal_rigid3d_ack(stage: String, now_us: int) -> bool:
	_acks_sent[stage] = RsWire.as_int(_acks_sent[stage]) + 1
	return _rigid3d_observer.event("ack_sent", _rigid3d_picture, {"stage": stage, "sent_us": now_us})


func _record_rigid3d_submit(now_us: int) -> bool:
	_rigid3d_submit_drained = true
	_rigid3d_submit_entry["submitted_us"] = now_us
	_rigid3d_submit_entry["submitted_process_frame"] = Engine.get_process_frames()
	return _journal_rigid3d_ack("submitted", now_us)


## A queued submitted ACK counts as sent once an OPEN socket holds none of its bytes.
func _rigid3d_submit_unsent() -> bool:
	return not _rigid3d_submit_entry.is_empty() and not _rigid3d_submit_drained \
			and not (_client.state() == WebSocketPeer.STATE_OPEN and _client.outbound_buffered_amount() == 0)


## Settle the wire outcome before clearing the entry or invalidating the picture.
## A non-OPEN state cannot tell us whether that poll finished sending the ACK.
func _abort_rigid3d_submit() -> bool:
	if _rigid3d_submit_entry.is_empty() or _rigid3d_submit_drained:
		return true
	if not _rigid3d_submit_unsent():
		return _record_rigid3d_submit(Time.get_ticks_usec())
	var state: WebSocketPeer.State = _client.state()
	var buffered: int = _client.outbound_buffered_amount()
	var recorded: bool
	if state == WebSocketPeer.STATE_OPEN:
		if _end_seen:
			recorded = _rigid3d_observer.event("submit_unresolved", _rigid3d_picture, {"socket_state": state, "buffered": buffered})
		else:
			recorded = _rigid3d_observer.event("submit_aborted", _rigid3d_picture, {"buffered": buffered})
		_stream_report["closed_by"] = "receiver"
		_stream_report["close_code"] = null
	else:
		var code: int = _client.close_code()
		var outcome: Dictionary = {"socket_state": state}
		if _end_seen:
			outcome["buffered"] = buffered
		recorded = _rigid3d_observer.event("submit_unresolved", _rigid3d_picture, outcome)
		_stream_report["closed_by"] = "host"
		_stream_report["close_code"] = code
	_client.abort()
	return recorded


## Version 3: builds the meshes and textures the picture needs and the view does not hold, then
## its detached scene, into `staged`. Returns "" or "<code>: <detail>".
func _prepare_rigid3d_materials(world: Dictionary, staged: Array[Node3D]) -> String:
	var objects: Array = world["objects"]
	for object: Dictionary in objects:
		for kind: String in ["mesh", "texture"]:
			var hash_name: String = object[kind]
			if hash_name == "" or (_rigid3d.has_mesh(hash_name) if kind == "mesh" else _rigid3d.has_texture(hash_name)):
				continue
			# Empty when the payload was staged before the accepted world named it.
			var body: Dictionary = _applier.rigid3d_resource(hash_name)
			if body.is_empty() and _cache.has_in_memory(hash_name):
				var refused: String = _applier.stage(hash_name, _cache.raw(hash_name))
				if refused != "":
					return refused
				body = _applier.rigid3d_resource(hash_name)
			if body.is_empty():
				continue
			if not (_rigid3d.add_mesh(hash_name, body) if kind == "mesh" else _rigid3d.add_texture(hash_name, body)):
				return RsWire.err("rigid3d-apply", "failed to build the %s of payload %s" % [kind, hash_name])
	var drawn: Dictionary = _applier.rigid3d_drawn()
	if drawn.has("error"):
		return drawn["error"]
	var scene: Node3D = _rigid3d.stage_materials(drawn)
	if scene == null:
		return RsWire.err("rigid3d-apply", "failed to stage accepted world")
	staged.append(scene)
	if _rigid3d_session_due:
		_begin_rigid3d_session()
	return ""


## Version 3: the first picture of a connection is accepted and checked. What the last one drew goes
## in the same step as this one is applied, so no frame shows neither.
func _begin_rigid3d_session() -> void:
	_rigid3d_session_due = false
	_applier.dispose()
	_applier.begin_session()
	# Nothing else would let go of what only the last connection named.
	for hash_name: String in _cache.memory_hashes():
		if not _applier.names(hash_name):
			_cache.release(hash_name)
			_applier.unstage(hash_name)
	var needed: Array = _applier.needed()["hashes"]
	_cache.hold(needed)


## Version 3: looks for everything the newest picture lacks, in the cache directory or with a GET.
func _ask_missing() -> void:
	if _finished or _fetcher == null:
		return
	var need: Dictionary = _applier.needed()
	var mesh_hashes: Array = need["mesh_hashes"]
	var shader_hashes: Array = need["shader_hashes"]
	var mesh3d_hashes: Array = need["rigid3d_meshes"]
	var hashes: Array = need["hashes"]
	_cache.hold(hashes)
	var wanted: Array[String] = []
	for hash_name: String in hashes:
		if _cache.has_in_memory(hash_name) or _cache.reading(hash_name):
			continue
		var mesh: bool = mesh_hashes.has(hash_name)
		var shader: bool = shader_hashes.has(hash_name)
		var mesh3d: bool = mesh3d_hashes.has(hash_name)
		if _cache.ignore_cache or not _cache.cache_has(hash_name, mesh, shader, false, mesh3d):
			wanted.append(hash_name)
		else:
			_cache.read_ahead(hash_name, mesh, shader, false, mesh3d)
	_fetcher.want(wanted)


## Version 3, every frame: takes in what arrived. False after an error of the stream.
func _take_missing() -> bool:
	_fetcher.poll()
	if _rigid3d_fetched.is_empty():
		_rigid3d_fetched = _empty_resources()
	while not _fetcher.results.is_empty():
		var result: Dictionary = _fetcher.results.pop_front()
		var needed: Array = _applier.needed()["hashes"]
		# Nothing names it any more, and nothing would let go of it.
		if result["outcome"] == "ok" and not needed.has(result["hash"]):
			continue
		if not _take_fetched(result, _last_applied_seq, _rigid3d_fetched):
			return false
		_rigid3d_redraw_due = _rigid3d_redraw_due or result["outcome"] == "ok"
	var unread: String = _cache.collect_files(Time.get_ticks_usec() + _load_budget_us)
	_rigid3d_redraw_due = _rigid3d_redraw_due or _cache.collected
	_rigid3d_fetched["cache_hits"] = RsWire.as_int(_rigid3d_fetched["cache_hits"]) + _cache.read_hashes.size()
	_summary["cache_hits"] = RsWire.as_int(_summary["cache_hits"]) + _cache.read_hashes.size()
	_cache.read_hashes.clear()
	if unread != "":
		# A fault of the directory, not of the stream: the host still has the payload.
		_log("cache: %s; fetching instead" % unread)
		_cache.ignore_cache = true
		_ask_missing()
	return true


## Version 3: draws the accepted picture again with what has arrived, without a second `submitted`.
func _redraw_rigid3d() -> void:
	_rigid3d_redraw_due = false
	var entry: Dictionary = _rigid3d_shown["entry"]
	var meta: Dictionary = _rigid3d_shown["meta"]
	_rigid3d_redraws += 1
	_finish_apply({"seq": entry["seq"], "fallback": true}, meta, _rigid3d_fetched)
	_rigid3d_fetched = {}
	_ask_missing()
	if _rigid3d_observer.records() and not _rigid3d_picture.is_empty():
		RenderingServer.frame_post_draw.connect(_after_rigid3d_redraw.bind(_rigid3d_picture), CONNECT_ONE_SHOT)


func _after_rigid3d_redraw(picture: Dictionary) -> void:
	if _finished:
		return
	var path: String = _rigid3d_observer.readback(get_viewport(), picture, "redraw%d" % _rigid3d_redraws)
	if path == "" or not _rigid3d_observer.event("redrawn", picture, {"png": path}):
		_fail(picture["seq"], "rigid3d-observer", "could not record a redrawn picture")


## Whether an error or a loss leads to another connection (version 3). Nothing follows the end
## record or the quit timer, and a receiver that never had a session reports why.
func _rigid3d_reconnects() -> bool:
	return _rigid3d_shows_missing and _reconnect_on_loss and not _finished and not _end_seen \
			and _rigid3d_quit_us == 0 and (_session_seen or _reconnecting)


## Version 3: the connection is over. The picture stays, and the next connection opens after a wait.
func _lose_rigid3d_connection(reason: String, detail: String, code: int = -1) -> void:
	# Read before what follows cancels it.
	var unsettled: String = _rigid3d_unsettled()
	if unsettled != "":
		_rigid3d_lost_unsettled = unsettled
	if not _cancel_rigid3d_draw() or not _revoke_rigid3d("disconnect", {"lost": reason, "detail": detail}):
		_log("error: could not record the lost connection")
	if _fetcher != null:
		_fetcher.cancel()
		_fetcher = null
	_client.abort()
	_waiting.clear()
	_rigid3d_shown = {}
	_rigid3d_fetched = {}
	_rigid3d_redraw_due = false
	_rigid3d_loss = {"code": code, "reason": reason if detail == "" else "%s: %s" % [reason, detail]}
	if _rigid3d_opened_ms > 0 and Time.get_ticks_msec() - _rigid3d_opened_ms >= RIGID3D_STEADY_MS:
		_rigid3d_losses = 0
	var wait_ms: int = RIGID3D_RECONNECT_WAITS_MS[mini(_rigid3d_losses, RIGID3D_RECONNECT_WAITS_MS.size() - 1)]
	_rigid3d_losses += 1
	_deadline_msec = Time.get_ticks_msec() + wait_ms
	_live_phase = "reconnect-waiting"


func _cancel_rigid3d_draw() -> bool:
	var recorded: bool = _abort_rigid3d_submit()
	if not _rigid3d_post_draw.is_null() and RenderingServer.frame_post_draw.is_connected(_rigid3d_post_draw):
		RenderingServer.frame_post_draw.disconnect(_rigid3d_post_draw)
	_rigid3d_post_draw = Callable()
	_clear_rigid3d_submit()
	_submit_pending = false
	if _rigid3d_draw_suspended:
		_rigid3d_draw_suspended = false
		RenderingServer.set_render_loop_enabled(true)
	return recorded


func _after_rigid3d_draw(entry: Dictionary, generation: int) -> void:
	var seq: int = entry["seq"]
	if _finished or not _submit_pending or generation != _conn_index \
			or _rigid3d_picture.get("generation") != generation or _rigid3d_picture.get("seq") != seq:
		return
	_rigid3d_post_draw = Callable()
	if _rigid3d_injects("draw-failure", seq):
		_fail(seq, "rigid3d-draw", "injected readback failure")
		return
	var path: String = _rigid3d_observer.readback(get_viewport(), _rigid3d_picture)
	if path == "" and _rigid3d_observer.records():
		_fail(seq, "rigid3d-draw", "post-draw readback failed")
		return
	if not _rigid3d_observer.event("draw", _rigid3d_picture, {"png": path}):
		_fail(seq, "rigid3d-observer", "could not record post-draw readback")
		return
	if _rigid3d_injects("send-failure", seq):
		# Flush the previous stage, then exercise the actual ACK send on a closing socket.
		_client.poll()
		_client.close(1000, "replay submit send failure")
	if seq == _rigid3d_fault_seq and _rigid3d_fault.begins_with("submit-") \
			and not _queue_rigid3d_replay_filler(seq):
		return
	var was_open: bool = _client.state() == WebSocketPeer.STATE_OPEN
	var sent: Error = _send(RsLiveClient.ack(_stream_id, seq, "submitted", Time.get_ticks_usec()))
	var now_us: int = Time.get_ticks_usec()
	if sent == OK or (was_open and _client.state() != WebSocketPeer.STATE_OPEN):
		# A send failure that closes the socket may have queued the ACK before
		# the write error. Its outcome is unresolved.
		_rigid3d_submit_entry = entry
		_rigid3d_submit_png = path
		_rigid3d_submit_generation = generation
		_rigid3d_submit_deadline_us = now_us + RIGID3D_SUBMIT_TIMEOUT_US
	if sent != OK or _client.state() != WebSocketPeer.STATE_OPEN:
		_fail(seq, "rigid3d-send", "submitted ACK: %s" % error_string(sent if sent != OK else ERR_CONNECTION_ERROR))
		return
	var buffered: int = _client.outbound_buffered_amount()
	if buffered == 0:
		if not _record_rigid3d_submit(now_us):
			_fail(seq, "rigid3d-observer", "could not record the successful submitted ACK send")
			return
		if _rigid3d_replay_filler_frames > 0 and _rigid3d_replay_partial_wire_bytes > 0:
			_rigid3d_observer.event("submit_probe", _rigid3d_picture, {
				"buffered": buffered, "filler_wire_bytes": _rigid3d_replay_filler_wire_bytes,
			})
		if _rigid3d_replay_filler_frames > 0:
			_fail(seq, "rigid3d-replay-backpressure", "submitted ACK never queued behind replay filler")
			return
		_settle_rigid3d_submit(entry, path)
		return
	if _rigid3d_replay_filler_frames > 0 and _rigid3d_replay_partial_wire_bytes > 0:
		# Hold before the next poll so the peer can measure the exact TCP prefix.
		_note_rigid3d_replay_waiting(buffered)


func _queue_rigid3d_replay_filler(seq: int) -> bool:
	if _rigid3d_replay_partial_wire_bytes > 0:
		return _queue_rigid3d_partial_filler(seq)
	var filler: String = "R".repeat(RIGID3D_REPLAY_FILLER_BYTES)
	var target_buffered: int = 1
	if _rigid3d_fault in ["submit-timeout", "submit-quit", "submit-end-before-drain", "submit-end-disconnect",
			"submit-end-timeout", "submit-end-quit", "submit-end-peer-close", "received-backlog", "idle-backlog"]:
		# A partial frame alone can drain into the kernel on a later poll.
		# Queue enough filler to outlast that progress, with room for the ACK.
		target_buffered = RIGID3D_REPLAY_TIMEOUT_HIGH_WATER
		_client.peer.outbound_buffer_size = target_buffered + 2 * RIGID3D_REPLAY_FILLER_BYTES
	for index: int in range(RIGID3D_REPLAY_MAX_FILLER_FRAMES):
		var sent: Error = _client.send_text(filler)
		if sent != OK:
			_fail(seq, "rigid3d-replay-backpressure", "replay filler send: %s" % error_string(sent))
			return false
		if _client.outbound_buffered_amount() >= target_buffered:
			_rigid3d_replay_filler_frames = index + 1
			return true
	_fail(seq, "rigid3d-replay-backpressure", "replay filler did not reach %d buffered bytes" % target_buffered)
	return false


## Replay only: filler that later sends queue behind, with no submitted ACK of its own.
func _queue_rigid3d_replay_backlog(seq: int) -> bool:
	if not _queue_rigid3d_replay_filler(seq):
		return false
	var frames: int = _rigid3d_replay_filler_frames
	_rigid3d_replay_filler_frames = 0
	if not _rigid3d_observer.event("backlog", _rigid3d_picture, {
		"buffered": _client.outbound_buffered_amount(), "filler_frames": frames,
	}):
		_fail(seq, "rigid3d-observer", "could not record the replay backlog")
		return false
	return true


## All these masked replay payloads have an eight-byte WebSocket header.
func _queue_rigid3d_partial_filler(seq: int) -> bool:
	var remaining: int = _rigid3d_replay_partial_wire_bytes
	var max_wire: int = RIGID3D_REPLAY_FILLER_BYTES + 8
	while remaining > 0:
		var wire_size: int = mini(remaining, max_wire)
		if remaining > wire_size and remaining - wire_size < 134:
			wire_size = remaining - 134
		var sent: Error = _client.send_text("R".repeat(wire_size - 8))
		if sent != OK:
			_fail(seq, "rigid3d-replay-backpressure", "partial replay filler send: %s" % error_string(sent))
			return false
		_rigid3d_replay_filler_frames += 1
		_rigid3d_replay_filler_wire_bytes += wire_size
		remaining -= wire_size
	return true


func _note_rigid3d_replay_waiting(buffered: int) -> bool:
	_rigid3d_replay_submit_waiting = true
	if not _rigid3d_observer.event("submit_waiting", _rigid3d_picture, {
		"buffered": buffered, "filler_frames": _rigid3d_replay_filler_frames,
		"queued_us": _rigid3d_submit_deadline_us - RIGID3D_SUBMIT_TIMEOUT_US,
		"filler_wire_bytes": _rigid3d_replay_filler_wire_bytes,
	}):
		_fail(_rigid3d_submit_entry["seq"], "rigid3d-observer", "could not record queued replay submit")
		return false
	return true


func _rigid3d_submit_expired(now_us: int) -> bool:
	if now_us < _rigid3d_submit_deadline_us:
		return false
	var quit_us: int = _rigid3d_quit_due(now_us)
	if quit_us > 0 and _rigid3d_submit_deadline_us >= quit_us:
		# The session was only waiting for this send before it could end.
		_fail(_rigid3d_submit_entry["seq"], "rigid3d-send", "submitted ACK was not sent when the quit timer ended the session")
	else:
		_fail(_rigid3d_submit_entry["seq"], "rigid3d-send-timeout", "submitted ACK did not drain within 5000 ms")
	return true


func _advance_rigid3d_submit() -> bool:
	var seq: int = _rigid3d_submit_entry["seq"]
	if _rigid3d_submit_generation != _conn_index or _rigid3d_picture.get("seq") != seq \
			or _rigid3d_picture.get("generation") != _rigid3d_submit_generation:
		_fail(seq, "rigid3d-send", "submitted ACK no longer matches the pending picture")
		return false
	if not _rigid3d_submit_drained:
		if _rigid3d_submit_expired(Time.get_ticks_usec()):
			return false
		var buffered: int = _client.outbound_buffered_amount()
		if _rigid3d_replay_filler_frames > 0 and not _rigid3d_replay_submit_waiting:
			if not _note_rigid3d_replay_waiting(buffered):
				return false
		return true
	if _rigid3d_replay_filler_frames > 0 and not _rigid3d_replay_submit_waiting:
		_fail(seq, "rigid3d-replay-backpressure", "submitted ACK drained before the peer released replay backpressure")
		return false
	return _settle_rigid3d_submit(_rigid3d_submit_entry, _rigid3d_submit_png)


func _clear_rigid3d_submit() -> void:
	_rigid3d_submit_entry = {}
	_rigid3d_submit_png = ""
	_rigid3d_submit_generation = 0
	_rigid3d_submit_deadline_us = 0
	_rigid3d_submit_drained = false
	_rigid3d_replay_filler_frames = 0
	_rigid3d_replay_filler_wire_bytes = 0
	_rigid3d_replay_deadline_held = false
	_rigid3d_replay_submit_waiting = false


func _settle_rigid3d_submit(entry: Dictionary, path: String) -> bool:
	var seq: int = entry["seq"]
	# The send was recorded before any newly arrived packets were processed.
	_applier.rigid3d_submitted()
	_rigid3d_lost_unsettled = ""
	if _end_seen:
		if not _revoke_rigid3d("end"):
			_fail(seq, "rigid3d-observer", "could not record stream end")
			return false
	elif _rigid3d_injects("observer-failure", seq) or not _rigid3d_observer.ready(_rigid3d_picture, path):
		_fail(seq, "rigid3d-observer", "readiness unavailable after successful submitted ACK send")
		return false
	if _conn_index == 1:
		_marked_first_submitted = true
	_clear_rigid3d_submit()
	_submit_pending = false
	return not _rigid3d_injects("idle-backlog", seq) or _queue_rigid3d_replay_backlog(seq)


## RS_RECEIVER_SHOT_FINAL (G6c): `final.png`, the last applied transaction's state after the end
## record, so a realtime leg's final state is shot whatever host frame its freeze landed at.
func _after_final_shot() -> void:
	if _finished:
		return
	var image: Image = get_viewport().get_texture().get_image()
	var path: String = _shot_dir.path_join("final.png")
	var made: Error = DirAccess.make_dir_recursive_absolute(_shot_dir)
	if image == null or made != OK or image.save_png(path) != OK:
		_fail(_last_seq_or_null(), "shot-failed", "the final shot could not be saved to %s" % path)
		return
	_shots.append({
		"stream": _conn_index,
		"seq": _last_applied_seq,
		"step": null,
		"final": true,
		"frame": _last_applied_frame,
		"path": path,
		"state_path": null,
		"process_frame": Engine.get_process_frames(),
		"applied_through": _last_applied_seq,
	})
	_log("final shot seq %d frame %d -> %s" % [_last_applied_seq, _last_applied_frame, path])
	_submit_pending = false


## RS_RECEIVER_RESYNC: the first transaction applied inside the resync step's window is refused
## unapplied (`skipped: "resync"`, a `resync` message instead of the applied ack), and so is every
## patch after it until a full transaction arrives. Returns true when `entry` was refused.
func _refuse_for_resync(entry: Dictionary) -> bool:
	if _resync_step < 0:
		return false
	var seq: int = entry["seq"]
	var frame: int = entry["frame"]
	if _awaiting_full:
		if entry["encoding"] == "full":
			_awaiting_full = false
			_log("resync: full transaction seq %d arrived" % seq)
			return false
	elif not _resync_done:
		var window: Dictionary = _window_of(_resync_step)
		if window["shot"] or frame < RsWire.as_int(window["from"]) or frame > RsWire.as_int(window["to"]):
			return false
		_resync_done = true
		_awaiting_full = true
		_live_report["resync"] = {"step": _resync_step, "seq": seq, "frame": frame, "reason": "injected"}
	else:
		return false
	entry["skipped"] = "resync"
	_echo_drop(seq)
	_send(RsLiveClient.resync(_stream_id, seq, "injected"))
	_log("resync: refused seq %d (frame %d) unapplied; ignoring patches until a full transaction" % [seq, frame])
	return true


## {host, port} of a ws://127.0.0.1:<port>/... or ws://[::1]:<port>/... URL ({} otherwise): the
## HTTP fetches go to the WebSocket's own host and port (render-stream.md "Out-of-band resources").
static func _url_origin(url: String) -> Dictionary:
	var rest: String = url.trim_prefix("ws://")
	var host: String = ""
	var port_text: String = ""
	if rest.begins_with("[::1]:") or rest.begins_with("127.0.0.1:"):
		return RsLiveClient.loopback_origin(url)
	elif RsConfig.get_env("RS_RECEIVER_ALLOW_LAN").strip_edges() == "1":
		# CAR2: ws://<IPv4>:<port>/... (the gate 8 lan leg).
		var m: RegExMatch = RegEx.create_from_string("^([0-9]{1,3}(\\.[0-9]{1,3}){3}):(.*)$").search(rest)
		if m == null:
			return {}
		host = m.get_string(1)
		port_text = m.get_string(3)
	else:
		return {}
	var slash: int = port_text.find("/")
	if slash >= 0:
		port_text = port_text.substr(0, slash)
	if not port_text.is_valid_int() or port_text.to_int() < 1 or port_text.to_int() > 65535:
		return {}
	return {"host": host, "port": port_text.to_int()}


## The last accepted seq, or null before the first transaction (a failure's `seq`).
func _last_seq_or_null() -> Variant:
	if _last_seq() > 0:
		return _last_seq()
	return null


## The seq of the last accepted transaction (0 before the first).
func _last_seq() -> int:
	return _applier.last_seq if _applier != null else 0


## G7xn: RS_RECEIVER_CORE and RS_RECEIVER_CORE_EXT. Loads the adapter. Logs and returns false (a
## usage error) when RS_RECEIVER_CORE names anything but rust (G7gd removed the GDScript core) or
## the adapter does not load.
func _parse_core_env() -> bool:
	var hsr: String = RsConfig.get_env("RS_RECEIVER_HSR")
	if hsr != "" and hsr != "off" and hsr != "skip-covered-readers":
		_log("error: RS_RECEIVER_HSR must be off or skip-covered-readers (got %s)" % JSON.stringify(hsr))
		return false
	_hsr_enabled = hsr == "skip-covered-readers"
	var kind: String = RsConfig.get_env("RS_RECEIVER_CORE").strip_edges()
	if kind != "" and kind != "rust":
		_log("error: RS_RECEIVER_CORE must be rust or unset (got %s); G7gd removed the GDScript core" % JSON.stringify(kind))
		return false
	var path: String = RsConfig.get_env("RS_RECEIVER_CORE_EXT").strip_edges()
	if path == "":
		path = RsRustApplier.DEFAULT_EXTENSION
	var problem: String = RsRustApplier.load_core(path)
	if problem != "":
		_log("error: RS_RECEIVER_CORE=rust, but the adapter is unavailable: %s" % problem)
		return false
	_log("core rust (%s)" % path)
	return true




## A fresh core (RsRustApplier).
func _new_applier() -> void:
	var viewport: RID = get_viewport().get_viewport_rid()
	var canvas: RID = get_viewport().find_world_2d().canvas
	_cache.parameters_only = parameters_only
	_applier = RsRustApplier.new(viewport, canvas)
	# Live, the core takes only what the hello offered; a replay takes what was recorded.
	if _rigid3d == null and (canvas2d or not _live):
		_applier.enable_canvas2d(get_viewport())
	if static_shaders:
		_applier.set_static_shaders(true)
	if static_particles:
		_applier.set_static_particles(true)
	if _background_requested:
		_applier.set_static_background(static_background, get_viewport())
	_applier.set_digest_policy(2 if _digest_none else 0)
	_applier.set_summary_uploads(_log_mode == "summary")
	_apply_delivery()
	# G7o3 (D31): payloads are verified and decoded by the core as they arrive (the cache stages
	# them), not in the frame; the verify-in-frame sabotage keeps the pre-G7o3 path.
	_cache.stager = null if _sabotage == "verify-in-frame" else _applier
	_cache.retention_core = _applier


## RS_RECEIVER_TEXTURE_ENCODINGS and
## RS_RECEIVER_GPU_FORMAT_MASK, checked against the texture-format list in render-stream.md "Hello", and
## (G8ku) RS_RECEIVER_VARIANT_POLICY and RS_RECEIVER_TRANSCODE_LOG.
## Logs and returns false on a malformed value.
func _parse_delivery_env() -> bool:
	var policy: String = RsConfig.get_env("RS_RECEIVER_VARIANT_POLICY").strip_edges()
	if policy != "" and policy != "keep" and policy != "upgrade":
		_log("error: RS_RECEIVER_VARIANT_POLICY must be keep or upgrade (got %s)" % JSON.stringify(policy))
		return false
	_variant_upgrade = policy == "upgrade"
	_transcode_log = RsConfig.get_env("RS_RECEIVER_TRANSCODE_LOG").strip_edges() == "1"
	var encodings: String = RsConfig.get_env("RS_RECEIVER_TEXTURE_ENCODINGS").strip_edges()
	if encodings != "":
		var seen: Array[String] = []
		for name: String in encodings.split(","):
			if not TEXTURE_ENCODINGS.has(name) or seen.has(name):
				_log("error: RS_RECEIVER_TEXTURE_ENCODINGS must list distinct names from %s (got %s)" % [",".join(TEXTURE_ENCODINGS), JSON.stringify(encodings)])
				return false
			seen.append(name)
		_texture_encodings = encodings
	var mask: String = RsConfig.get_env("RS_RECEIVER_GPU_FORMAT_MASK").strip_edges()
	_gpu_format_mask = []
	if mask != "":
		for family: String in mask.split(","):
			if not GPU_FAMILIES.has(family):
				_log("error: RS_RECEIVER_GPU_FORMAT_MASK must list families from %s (got %s)" % [",".join(GPU_FAMILIES), JSON.stringify(mask)])
				return false
			_gpu_format_mask.append(family)
	return true


## G8kp: gpu_formats from RenderingServer.has_os_feature (Godot's feature names, Q3) minus the mask,
## handed to the core with the configured preference.
func _apply_delivery() -> void:
	var detected: Array[String] = []
	var effective: Array[String] = []
	for family: String in GPU_FAMILIES:
		if not RenderingServer.has_os_feature(family):
			continue
		detected.append(family)
		if not _gpu_format_mask.has(family):
			effective.append(family)
	_gpu_formats_detected = ",".join(detected) if not detected.is_empty() else "none"
	_gpu_formats = ",".join(effective) if not effective.is_empty() else "none"
	_max_texture_side = _applier.max_texture_side()
	_applier.set_max_texture_side(_max_texture_side)
	var refused: String = _applier.set_delivery(_limited_encodings(_texture_encodings), _gpu_formats)
	if refused != "":
		_log("warning: the core refused the delivery preference (%s); every texture stays decoded" % refused)
	_applier.set_variant_upgrade(_variant_upgrade)
	_applier.set_transcode_log(_transcode_log)


## Accepts a render-stream/24 session and records the active delivery preferences.
func _accept_session(data: PackedByteArray, offset: int) -> Dictionary:
	for key: String in BACKBUFFER_COUNTERS:
		if not _summary.has(key):
			_summary[key] = 0
	var receiver_block: Dictionary = _report["receiver"]
	receiver_block["texture_delivery"] = {
		"texture_encodings": _hello_texture_encodings(),
		"gpu_formats": _gpu_formats,
		"gpu_formats_detected": _gpu_formats_detected,
		"gpu_format_mask": ",".join(_gpu_format_mask),
		"variant_policy": "upgrade" if _variant_upgrade else "keep",
	}
	if _movement_active and not _applier.enable_movement():
		return {"kind": "error", "errors": PackedStringArray(["unsupported: movement requires a compatible receiver core"])}
	if parameters_only and not _applier.enable_parameters_only():
		return {"kind": "error", "errors": PackedStringArray(["unsupported: parametersOnly requires a compatible receiver core"])}
	if _rigid3d != null and (not _rigid3d_policies_active()
			or not _applier.enable_rigid3d_version(_rigid3d_version)):
		return {"kind": "error", "errors": PackedStringArray(["rigid3d-policy: native core or receiver policies unavailable"])}
	return _applier.accept_session(data, offset)


## Any later record.
func _accept_record(data: PackedByteArray, offset: int) -> Dictionary:
	var accepted: Dictionary = _applier.accept(data, offset)
	_take_released()
	return accepted


func _send(message: Dictionary) -> Error:
	var sent: Error
	if message.get("type") == "ack":
		sent = _client.send_ack(str(message["stream_id"]), RsWire.as_int(message["seq"]), str(message["stage"]), RsWire.as_int(message["t_us"]))
	else:
		sent = _client.send(message)
	if sent != OK:
		_log("warning: could not send %s (%s)" % [RsLiveClient.encode(message), error_string(sent)])
	return sent


## Start the measured session window only after the first successful apply, excluding join
## and resource-fetch time. Reconnects and later applies do not restart the session timer.
func _note_live_applied(now_us: int) -> void:
	_prefetch_first_applied = true
	if _live_first_applied_us < 0:
		_live_first_applied_us = now_us


func _maybe_finish_live(now_us: int) -> bool:
	if not _live or _finished or _quit_after_s == 0 or _live_first_applied_us < 0:
		return false
	if now_us - _live_first_applied_us < _quit_after_s * 1000000:
		return false
	if _rigid3d_observer != null:
		if not _rigid3d_quit_settled(now_us):
			return _finished
		if not _cancel_rigid3d_draw() or not _revoke_rigid3d("quit-after"):
			_fail(null, "rigid3d-observer", "could not record quit-after invalidation")
			return true
	if _rigid3d_observer != null and _live_phase == "draining":
		# The close for the end record is already under way: report it as the end of draining does.
		_stream_report["closed_by"] = "receiver"
		_stream_report["close_code"] = 1000
	elif _rigid3d == null or (_client != null and _client.state() == WebSocketPeer.STATE_OPEN):
		if _client != null:
			_client.close(1000, "quit-after")
		_stream_report["closed_by"] = "receiver"
		_stream_report["close_code"] = 1000
	_finish_live()
	return true


## The 3D quit timer's due time once `now_us` has reached it, else 0. It is the first apply plus
## RS_RECEIVER_QUIT_AFTER_S, so every limit counts from the timer however late a frame looks.
func _rigid3d_quit_due(now_us: int) -> int:
	if _rigid3d_quit_us == 0 and _quit_after_s > 0 and _live_first_applied_us >= 0:
		var due_us: int = _live_first_applied_us + _quit_after_s * 1000000
		if now_us >= due_us:
			_rigid3d_quit_us = due_us
	return _rigid3d_quit_us


## A 3D session's connect failure after the quit timer says that the session was already ending.
func _after_quit_timer(detail: String) -> String:
	if _rigid3d_observer == null or _rigid3d_quit_due(Time.get_ticks_usec()) == 0:
		return detail
	return RIGID3D_QUIT_CONTEXT + detail


## The quit timer's wait in a 3D session: true once every accepted picture is settled and its
## acknowledgements are sent, so the session may end "ok". Until then the receiver runs on; this
## fails it at the limit of what it waits for, never later than the fetch timeout plus 10 s after
## the timer. A picture that a lost connection left unsettled fails the session unless a picture
## already in flight on a later connection is settled.
func _rigid3d_quit_settled(now_us: int) -> bool:
	_rigid3d_quit_due(now_us)
	var left: String = _rigid3d_unsettled()
	var state: WebSocketPeer.State = _client.state()
	var open: bool = state == WebSocketPeer.STATE_OPEN
	var draining: bool = _live_phase == "draining"
	var closing: bool = state == WebSocketPeer.STATE_CLOSING and not draining
	if _rigid3d_lost_unsettled != "" and not closing and not (open and left != ""):
		_fail_rigid3d_quit("live-disconnected", "a lost connection had left %s" % _rigid3d_lost_unsettled)
		return false
	if left == "" and open and _client.outbound_buffered_amount() > 0:
		left = "outbound bytes still buffered"
	if draining or (open and left == ""):
		return true
	var fetch_us: int = _fetch_timeout_ms * 1000
	var limit_us: int = _rigid3d_quit_us + fetch_us + RIGID3D_QUIT_MARGIN_US
	var reason: String = "live-connect-failed"
	var detail: String = "no new connection was open"
	if closing:
		reason = "live-disconnected"
		detail = "the connection had not finished closing"
	elif open:
		detail = "left %s" % left
		if not _pending_apply.is_empty():
			limit_us = mini(limit_us, _rigid3d_quit_us + fetch_us)
			reason = "resource-unavailable"
		elif not _rigid3d_submit_entry.is_empty():
			# The ACK's own send deadline is enforced where the send is observed.
			reason = "rigid3d-send"
		else:
			var from_us: int = maxi(_rigid3d_quit_us, _rigid3d_quit_fetch_us)
			limit_us = mini(limit_us, from_us + RIGID3D_SUBMIT_TIMEOUT_US)
			var undrawn: bool = not _waiting.is_empty() or _submit_pending or _fallback_due
			reason = "rigid3d-draw" if undrawn else "rigid3d-send"
	if now_us >= limit_us:
		_fail_rigid3d_quit(reason, detail)
	return false


func _fail_rigid3d_quit(reason: String, detail: String) -> void:
	_fail(_last_seq_or_null(), reason, RIGID3D_QUIT_CONTEXT + detail)


func _finish_live() -> void:
	if _rigid3d_observer != null and _rigid3d_lost_unsettled != "":
		# No later picture of the stream replaced the one lost with its connection.
		_fail(_last_seq_or_null(), "live-disconnected", "the stream ended after a lost connection had left %s" % _rigid3d_lost_unsettled)
		return
	if _cache.background:
		var unwritten: String = _cache.flush_files()
		if unwritten != "":
			_fail_with_error(_last_seq_or_null(), unwritten)
			return
	var missed: Array[int] = []
	for window: Dictionary in _windows:
		if not window["shot"]:
			missed.append(window["step"])
	_report["shots_missed"] = missed
	_report["status"] = "ok"
	_write_report()
	_log_hsr()
	_log("ok: %d transactions received, %d shots, %d missed windows, acks %s, %d RS calls, closed by %s (%s)" % [_transactions.size(), _shots.size(), missed.size(), JSON.stringify(_acks_sent), _applier.rs_calls, str(_stream_report["closed_by"]), str(_stream_report["close_code"])])
	_quit(EXIT_OK)


# --------------------------------------------------------------------------- shared exit paths


func _fail_with_error(seq: Variant, error: String) -> void:
	var colon: int = error.find(": ")
	if colon < 0:
		_fail(seq, error, "")
	else:
		_fail(seq, error.substr(0, colon), error.substr(colon + 2))


func _fail(seq: Variant, reason: String, detail: String) -> void:
	# A view of the wrong size stays wrong on every connection.
	if reason != "viewport-mismatch" and _rigid3d_reconnects() and _rigid3d_observer.append_failure.is_empty():
		_log("stream error: seq %s %s: %s" % [str(seq), reason, detail])
		_lose_rigid3d_connection(reason, detail)
		return
	_drop_rigid3d_bodies()
	if _rigid3d_observer != null:
		if not _cancel_rigid3d_draw():
			_log("error: could not record submitted ACK outcome")
		var event_reason: String = "disconnect" if reason == "live-disconnected" else reason
		if not _revoke_rigid3d(event_reason, {"failed_seq": seq, "detail": detail}):
			_log("error: could not record rigid3d invalidation")
		if not _rigid3d_observer.append_failure.is_empty():
			_report["rigid3d_observation_failure"] = _rigid3d_observer.append_failure
			_report["rigid3d_observation_failure"]["readiness_cleared"] = _rigid3d_observer.current().is_empty()
		if not _rigid3d_shows_missing:
			_rigid3d.clear()
		if _fetcher != null:
			_fetcher.cancel()
	_report["status"] = "replay-failure"
	_report["failure"] = {"seq": seq, "reason": reason, "detail": detail}
	if _live and _client != null and _client.state() == WebSocketPeer.STATE_OPEN:
		_client.close(1000, "replay-failure")
		_stream_report["closed_by"] = "receiver"
		_stream_report["close_code"] = 1000
	_write_report()
	_log("replay-failure: seq %s %s: %s" % [str(seq), reason, detail])
	_quit(EXIT_REPLAY_FAILURE)


## A disabled mirror retains its report path but has no file to hash or upload.
func _received_sha256() -> String:
	if _received_cap == 0:
		return "".sha256_text()
	return RsWire.sha256_hex(FileAccess.get_file_as_bytes(_received_path))


func _write_report() -> void:
	if _cache.background:
		# The report describes the directory: an error here has no transaction left to fail.
		var unwritten: String = _cache.flush_files()
		_take_prefetch_writes()
		_prefetch_maybe_log()
		if unwritten != "":
			_log("cache: " + unwritten)
	if _ablate != "":
		_report["ablation"] = _ablation
		_log("ablation %s" % JSON.stringify(_ablation))
	if _cache_report != null and _cache.dir != "":
		var cache_report: Dictionary = _cache_report
		cache_report["entries_after"] = _cache.entries()
		cache_report["bytes_after"] = _cache.bytes()
	# G6s: unconditional (memory eviction needs no cache dir at all).
	_summary["evictions_memory"] = _cache.evictions_memory
	_summary["evictions_disk"] = _cache.evictions_disk
	_summary["refetch_after_evict"] = _cache.refetch_after_evict
	# W11d: the /11 store evidence (bounded), and each connection's coding stats.
	_report["w11"] = _w11
	if _live and _coding_on and _applier != null:
		var connections: Array[Dictionary] = _coding_reports.duplicate()
		connections.append(_applier.coding_stats())
		_live_report["coding"] = {"offer": _live_coding, "connections": connections, "resyncs": _coding_resyncs}
	if _applier != null:
		# W13d: the /13 accept path's evidence, in GSW's `w13` key names (W13c).
		var w13: Dictionary = _applier.w13_counters()
		w13["predict_resyncs"] = _predict_resyncs
		_report["w13"] = w13
		if _live:
			# GSW's `live.predict` shape (W13c): the resyncs and the core's w13 counters.
			var predict: Dictionary = w13.duplicate()
			predict["resyncs"] = _predict_resyncs
			_live_report["predict"] = predict
	if _applier != null:
		var floats: Array[float] = []
		for value: float in _applier.root_canvas_xform():
			floats.append(value)
		_viewport_report["canvas_transform"] = floats
	if _live:
		if _received_file != null:
			_received_file.flush()
		# G6s (live-buffer trim): `_data` only ever holds the message in flight; `_received_path`
		# is its exact byte-for-byte mirror, so the whole connection's sha256 is read back from
		# disk once here instead of carried in memory.
		var sha256: String = _received_sha256()
		_stream_report["received_sha256"] = sha256
		_stream_report["received_bytes"] = _data_received_bytes
		_report["recording"] = {"path": _received_path, "sha256": sha256, "bytes": _data_received_bytes}
	DirAccess.make_dir_recursive_absolute(_out_path.get_base_dir())
	var file: FileAccess = FileAccess.open(_out_path, FileAccess.WRITE)
	if file == null:
		_log("error: cannot write %s: %s" % [_out_path, error_string(FileAccess.get_open_error())])
		return
	RsRowLog.write_report_json(file, _report)
	file.close()
	_write_perf_report()


## A late frame writes once and starts a new interval; never catch up with a burst of writes.
func _maybe_flush_perf(now_ms: int) -> void:
	if _live and not _finished and _perf != null and _perf_flush_ms > 0 and now_ms >= _perf_flush_due_ms:
		_perf_flush_due_ms = now_ms + _perf_flush_ms
		_write_perf_report(false)


func _notification(what: int) -> void:
	if _live and not _finished and (what == NOTIFICATION_APPLICATION_PAUSED or what == NOTIFICATION_WM_CLOSE_REQUEST):
		_write_perf_report(false)


## RS_RECEIVER_PERF_OUT (G6r): render-stream-receiver-perf/1, written alongside applied.json on
## every exit path (_fail, _finish, _finish_live all call _write_report()).
func _write_perf_report(final: bool = true) -> void:
	if _perf == null:
		return
	var headless: bool = DisplayServer.get_name() == "headless"
	var viewport_rid: RID = get_viewport().get_viewport_rid() if is_inside_tree() else RID()
	# Acks (received/applied/submitted) are a live-transport concept; file mode has none, so
	# `counts` stays null there rather than a misleading all-zero (D9: declared, not guessed).
	_perf.payloads = _payload_counters(true)
	var doc: Dictionary = _perf.to_dict(viewport_rid, headless, _acks_sent if _live else null, final)
	if _summary.has("skip_readers_considered"):
		doc["hsr"] = {}
		for key: String in SKIP_READER_COUNTERS:
			doc["hsr"][key] = _summary.get(key, 0)
	if _ablate != "":
		doc["ablation"] = _ablation
	var temp_path: String = _perf_out_path + ".tmp"
	var file: FileAccess = FileAccess.open(temp_path, FileAccess.WRITE)
	if file == null:
		_log("error: cannot write %s: %s" % [_perf_out_path, error_string(FileAccess.get_open_error())])
		return
	var text: String = JSON.stringify(doc, "  ", false) + "\n"
	var encoded_bytes: int = text.to_utf8_buffer().size()
	var stored: bool = file.store_string(text)
	var written: Error = file.get_error()
	file.close()
	var staged_bytes: int = _staged_bytes(temp_path)
	if not stored or written != OK or staged_bytes != encoded_bytes:
		_log("error: cannot write %s: stored=%s, %s, %d of %d bytes" % [temp_path, str(stored), error_string(written), staged_bytes, encoded_bytes])
		DirAccess.remove_absolute(temp_path)
		return
	# Same-directory rename replaces an existing destination atomically on Linux: readers
	# retain the previous complete document until the new complete document takes its place.
	var renamed: Error = DirAccess.rename_absolute(temp_path, _perf_out_path)
	if renamed != OK:
		_log("error: cannot rename %s: %s" % [temp_path, error_string(renamed)])


## close() may lose buffered bytes without updating get_error(); stat before publishing.
func _staged_bytes(path: String) -> int:
	return FileAccess.get_size(path)


func _quit(code: int) -> void:
	if _rigid3d_observer != null:
		_cancel_rigid3d_draw()
		if not _rigid3d_picture.is_empty():
			_revoke_rigid3d("receiver-exit")
	_finished = true
	set_process(false)
	if _received_file != null:
		_received_file.close()
		_received_file = null
	if _client != null:
		_client.close(1000, "receiver exit")
	# Godot draws one more frame after quit(): the 3D world must leave it with the HUD.
	if _rigid3d != null:
		_rigid3d.clear()
	_dispose_applier()
	get_tree().quit(code)


## Hosted views can leave the tree without taking the standalone receiver's _quit path.
## Dispose while the viewport's borrowed canvas still exists, before its owner exits.
func _exit_tree() -> void:
	if _rigid3d != null:
		_cancel_rigid3d_draw()
		if not _rigid3d_picture.is_empty():
			_revoke_rigid3d("tree-exit")
		if _client != null:
			_client.close(1000, "tree-exit")
		_rigid3d.clear()
	_dispose_applier()
	var subviewport := get_viewport() as SubViewport
	if subviewport != null and not _unscaled_subviewport.is_empty():
		_restore_subviewport_scale(subviewport)


func _dispose_applier() -> void:
	_drop_rigid3d_bodies()
	if _fetcher != null and _prefetch_reserved >= 0:
		_fetcher.cancel()
	_reset_prefetch()
	if _client != null:
		_client.end_input_echo()
	if _applier != null:
		_note_payload_counters()
		var freed: int = _applier.dispose()
		_log("disposed: %d RIDs freed" % freed)
		_applier = null
	_cache.close_files()
	_cache.stager = null
	_cache.retention_core = null


## G7o3: the Rust core's payload counters (staged on arrival, refused, unstaged by an eviction,
## and at apply provided from the stage or verified in the frame) for perf.json's `payloads`:
## those of the cores this run disposed already, plus the live one's (`include_live`).
func _payload_counters(include_live: bool) -> Dictionary:
	var out: Dictionary = _payload_totals.duplicate()
	if include_live and _applier != null:
		var counters: Dictionary = _applier.payload_counters()
		for key: String in counters:
			out[key] = RsWire.as_int(out.get(key, 0)) + RsWire.as_int(counters[key])
	return out


func _note_payload_counters() -> void:
	_payload_totals = _payload_counters(true)


## A cache directory gives the receiver a source for payloads carried out of band.
func _has_cache() -> bool:
	return _cache.dir != ""



## An RS_RECEIVER_* value, or null when unset.
static func _env_or_null(variable: String) -> Variant:
	var value: String = RsConfig.get_env(variable).strip_edges()
	return null if value == "" else value


## File and live completion expose the same opt-in census to log consumers.
func _log_hsr() -> void:
	if not _hsr_enabled:
		return
	var counters: PackedStringArray = []
	for key: String in SKIP_READER_COUNTERS:
		counters.append("%s=%d" % [key, RsWire.as_int(_summary.get(key, 0))])
	_log("hsr: " + " ".join(counters))


func _log(text: String) -> void:
	print("[receiver] " + text)


## The core queries accepted state: suppress input until applied and during resource fetches.
func _unhandled_input(event: InputEvent) -> void:
	if _client == null or _applier == null or _last_applied_frame < 0 or not _pending_apply.is_empty():
		return
	if event is InputEventScreenTouch:
		var touch: InputEventScreenTouch = event
		if not touch.pressed:
			_tap_local_point(touch.position)
	elif event is InputEventMouseButton:
		var mouse: InputEventMouseButton = event
		if mouse.device != InputEvent.DEVICE_ID_EMULATION and mouse.button_index == MOUSE_BUTTON_LEFT and not mouse.pressed:
			_tap_local_point(mouse.position)


func _tap_local_point(local: Vector2) -> void:
	var presentation: Vector2 = _presentation_xform * local
	if _presentation_space_viewport and not _host_content_rect.has_point(presentation):
		return
	_client.tap(presentation, _applier)


## Enable before connecting. A local redraw never enters the apply or credit paths.
func enable_movement() -> void:
	_movement_active = true
	if _client != null:
		_client.movement_active = true


func _movement(request: Dictionary) -> Variant:
	if not _movement_active or _applier == null:
		return null
	return _applier.movement(request)


func movement_picture() -> Dictionary:
	var result: Variant = _movement({"op": "picture"})
	return result if result is Dictionary else {}


func movement_roots(ids: Array) -> Array:
	var result: Variant = _movement({"op": "roots", "ids": ids})
	return result if result is Array else []


## Host transforms from the applied picture, before any local overrides.
func movement_poses(ids: Array) -> Array:
	var result: Variant = _movement({"op": "poses", "ids": ids})
	return result if result is Array else []


## Presentation-space command bounds on the applied host picture. Omit
## empty or incomplete subtrees even when a Control supplies a hitbox.
func movement_bounds(ids: Array) -> Array:
	var result: Variant = _movement({"op": "bounds", "ids": ids})
	return result if result is Array else []


func movement_apply(frame: int, rows: Array) -> bool:
	return _movement({"op": "replace", "frame": frame, "rows": rows}) == true


func movement_pick(point: Vector2, handle: String = "") -> Dictionary:
	var result: Variant = _movement({"op": "pick", "point": [point.x, point.y], "handle": handle})
	return result if result is Dictionary else {}


func static_background_stats() -> Dictionary:
	return _applier.static_background_stats() if _applier != null and _background_requested else {}


func movement_clear() -> void:
	_movement({"op": "clear"})


func _make_live_client() -> RsLiveClient:
	var client := RsLiveClient.new()
	client.movement_active = _movement_active
	client.request_background = _background_requested
	client.input_echo_active = _echo_run > 0
	client.input_echo_ended.connect(_echo_end_session)
	return client


func live_client() -> RsLiveClient:
	if _client == null:
		_client = _make_live_client()
	return _client


## Input echo: the statistics surface opened with a fresh positive run, or closed (0). A change
## sends the run control on a granted session, drops every tag of the previous run, and turns
## tap tagging (RsLiveClient.take_tap_echo) on or off. At run 0 no echo work runs at all.
func set_input_echo(run: int) -> void:
	if run < 0 or run == _echo_run:
		return
	_echo_run = run
	if _client != null:
		_client.input_echo_active = run > 0
	if run == 0 and RenderingServer.frame_post_draw.is_connected(_echo_presented):
		RenderingServer.frame_post_draw.disconnect(_echo_presented)
	if _applier != null:
		_echo_send(_applier.input_echo({"op": "run", "run": run}))


## A session began while a run is active: a new core takes the run (its control comes back), and
## a reused core answers the control its new stream owes.
func _echo_session() -> void:
	if _client != null:
		_client.input_echo_active = true
	var answer: Dictionary = _applier.input_echo({"op": "run", "run": _echo_run})
	if answer.get("control") == null:
		answer = _applier.input_echo({"op": "take_control"})
	_echo_send(answer)


## Invalidate the closing stream immediately, even if recovery waits for a pending draw.
func _echo_end_session() -> void:
	if RenderingServer.frame_post_draw.is_connected(_echo_presented):
		RenderingServer.frame_post_draw.disconnect(_echo_presented)
	_echo_through = 0
	if _applier != null:
		_applier.input_echo({"op": "end"})


## Controls go only on a connection whose session arrived (never ahead of the hello); a
## session owes the control of a run set before it (_echo_session).
func _echo_send(answer: Dictionary) -> void:
	var control: Variant = answer.get("control")
	if control is String and _client != null and _session_seen:
		var text: String = control
		var sent: Error = _client.send_text(text)
		if sent != OK:
			_log("warning: could not send %s (%s)" % [control, error_string(sent)])


## An applied transaction: when tags wait for a presentation, the next frame_post_draw reports
## every one associated with it or a transaction folded into it. Independent of the credit stage.
func _echo_applied(seq: int) -> void:
	_echo_through = seq
	if RenderingServer.frame_post_draw.is_connected(_echo_presented):
		return
	var state: Dictionary = _applier.input_echo({"op": "state"})
	if RsWire.as_int(state.get("pending", 0)) == 0:
		return
	RenderingServer.frame_post_draw.connect(_echo_presented, CONNECT_ONE_SHOT)


func _echo_presented() -> void:
	if _echo_run == 0 or _applier == null:
		return
	var answer: Dictionary = _applier.input_echo({"op": "present", "through": _echo_through, "present_us": Time.get_ticks_usec()})
	var samples: Array = answer.get("samples", [])
	for value: Variant in samples:
		var sample: Dictionary = value
		# A signal handler can stop or replace the run mid-batch.
		var run: int = RsWire.as_int(sample["run"])
		if _echo_run <= 0 or run != _echo_run:
			continue
		input_presented.emit(run, RsWire.as_int(sample["seq"]), RsWire.as_int(sample["tap_us"]), RsWire.as_int(sample["present_us"]), str(sample["basis"]))


## A transaction that will never be presented (refused or skipped for a resync) loses its tags'
## associations; a repeated ID can still match a later transaction.
func _echo_drop(seq: int) -> void:
	if _echo_run > 0 and _applier != null:
		_applier.input_echo({"op": "drop", "seq_txn": seq})


## `encodings` with the texture limit right after an `astc` the effective formats can take.
func _limited_encodings(encodings: String) -> String:
	var out: PackedStringArray = encodings.split(",")
	var at: int = out.find("astc")
	if at >= 0 and _max_texture_side > 0 and _gpu_formats.split(",").has("astc"):
		out.insert(at + 1, "astcmax%d" % _max_texture_side)
	return ",".join(out)


## List the encodings the delivery selector can reach, including its decoded fallback.
func _hello_texture_encodings() -> String:
	var encodings: PackedStringArray = []
	for encoding: String in _texture_encodings.split(","):
		# The selector has no ETC1S path and needs an effective GPU family for block variants,
		# and the ASTC family for astc.
		if encoding == "etc1s" or (encoding == "block" and _gpu_formats == "none"):
			continue
		if encoding == "astc" and not _gpu_formats.split(",").has("astc"):
			continue
		encodings.append(encoding)
		if encoding == "decoded":
			return _limited_encodings(",".join(encodings))
	encodings.append("decoded")
	return _limited_encodings(",".join(encodings))


func _send_rigid3d_hello() -> bool:
	var facts: Dictionary = _native_hello_facts()
	if _rigid3d_fault == "hello-failure":
		facts["backing"] = [RsRigid3DView.SIZE.x + 1, RsRigid3DView.SIZE.y]
	var hello: String = _client.protocol_call("client_hello", JSON.stringify(facts))
	var parsed: Variant = JSON.parse_string(hello)
	if not parsed is Dictionary:
		_fail(null, "rigid3d-hello", "native encoder rejected the rigid3d offer")
		return false
	var offer: Dictionary = parsed
	if offer.get("type") != "hello" \
			or offer.get("protocol") != "render-stream/%d" % RsWire.VERSION or offer.get("rigid3d") != _rigid3d_version:
		_fail(null, "rigid3d-hello", "native encoder rejected the rigid3d offer")
		return false
	# The poll that completes the upgrade can also receive frames. A binary
	# record already waiting here cannot be a response to this offer.
	var queued: Array[Dictionary] = _client.take_packets()
	if not queued.is_empty():
		var first: Dictionary = queued[0]
		var binary: bool = first["binary"]
		if binary:
			_fail(null, "rigid3d-hello", "binary record queued before the rigid3d offer")
		else:
			var data: PackedByteArray = first["data"]
			_handle_host_error_text(data)
		return false
	var sent: Error = _client.peer.send_text(hello)
	if sent != OK:
		_fail(null, "rigid3d-hello", "could not send native hello: %s" % error_string(sent))
		return false
	return true


func _native_hello_facts() -> Dictionary:
	var presentation: Vector2i = DisplayServer.window_get_size() if DisplayServer.get_name() != "headless" else Vector2i(640, 360)
	if _client != null and _client.descriptor.has("presentation"):
		var size: Array = _client.descriptor["presentation"]
		presentation = Vector2i(RsWire.as_int(size[0]), RsWire.as_int(size[1]))
	var facts: Dictionary = {
		"protocol": RsWire.VERSION, "creditWindow": _credit_window, "creditStage": _credit_stage,
		"token": null if _token == "" else _token, "backing": [presentation.x, presentation.y],
		"css": [presentation.x, presentation.y], "dprMilli": 1000,
		"textureEncodings": _hello_texture_encodings(), "gpuFormats": _gpu_formats,
		"receiver": "godot-receiver", "receiverKind": "native", "inboundBufferBytes": _inbound_bytes,
		"manifestSha256": null if _manifest_sha256 == "" else _manifest_sha256, "liveCoding": _live_coding,
		"itemMeta": RsLiveClient.item_meta_request(_movement_active, _background_requested),
		"inputEcho": _client != null and _client.descriptor.get("inputEcho") == true,
	}
	if _rigid3d != null:
		facts.erase("itemMeta")
		facts.erase("inputEcho")
		facts["rigid3d"] = _rigid3d_version
	elif canvas2d:
		facts["canvas2d"] = 1
	return facts


func _reopen_live_client() -> Error:
	if not _check_live_destination(_url, not _client.descriptor.is_empty()):
		return ERR_INVALID_PARAMETER
	var opened: Error = _client.open(_url, _inbound_bytes)
	if opened == OK and not _client.descriptor.is_empty():
		_client.queue_descriptor_hello(_native_hello_facts())
	return opened
