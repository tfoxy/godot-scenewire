# Running the capture on a streaming host

A reference for a product that embeds the capture in a running game (a "streaming host": a Godot
process that keeps running its scene while the capture mirrors it) and for whoever operates the
receivers in front of it. The host records and streams `render-stream/24`. The native Godot
receiver is documented in the [receiver guide](../receiver/README.md). The production browser
client is [@scenewire/render-stream-client](../../packages/render-stream-client/README.md).

Every `GRC_*` name below is read by the capture source (`capture/src/`); the pure self-test
`scripts/test/self-test-gate8z.ts` fails if this page names a variable the source does not.

## What a streaming host must not disable

A headless game process is often made cheap by throwing away exactly what the capture reads. A
host that streams must not:

- **hide, suspend or stop drawing its visuals.** The capture streams the canvas calls the scene
  makes; a scene that draws nothing streams nothing.
- **replace or evict the headless renderer's texture data.** Late-join adoption reads pre-arm
  textures back through `RenderingServer.texture_2d_get`, so a texture whose image was swapped for a
  placeholder adopts as that placeholder. The capture cannot detect such an evictor. To get the same
  memory saving safely, set `GRC_HEADLESS_TEXTURE_RELEASE=on` (below): the capture copies each
  VRAM-compressed texture first and only then hands the dummy renderer a 1x1 placeholder.

`Texture2D.get_image()` and `is_pixel_opaque()` on a released texture see the placeholder, as they
would under any evictor.

## Changing the live presentation

Call `RenderStreamCapture.set_presentation(options: Dictionary) -> int` on the Godot main thread
while capture is armed. The dictionary accepts integer `width` and `height` values from 1 to 16384.
Both are required under `GRC_ROOT_SIZE=presentation:<W>x<H>`. With stretch disabled, the requested
size must equal the logical size. Under `enforce-min-size`, supply both dimensions and match the
logical size. Under `observe`, dimensions are optional and capture reads the logical size from the
root window's content scale after relayout. Unknown options are rejected. With `GRC_STREAM_OUT` or
`GRC_STREAM_PATCH_OUT` active, the call returns a nonzero code and sets `last_refusal` to
`recording-active`.

In presentation mode, an accepted resize updates the window minimum and then its size before the
method returns. In observe mode, the caller can update `Window.content_scale_size` in the same
iteration. At the next capture frame after relayout, capture reads the new geometry and signals
`presentation_changed(info)`. The dictionary contains `root_size` in `WxH` format and `session_id`,
as in `armed(info)`. The root size also appears in `state()`. Requests made before the refresh
coalesce to the latest one. In presentation mode, a request for the active size with no refresh
pending queues the signal with the current session ID and keeps connections open. Disarming
cancels a pending refresh.

During the refresh, capture holds new hellos and pauses frame publication. When the new session
header is ready, it closes existing view connections with WebSocket or WebTransport close code
`4000` and reason `presentation`, without an end record. The replacement header has a fresh
session ID matching `presentation_changed(info)`. Held hellos and reconnecting viewers receive
that header followed by a full transaction starting at sequence 1.

## Associating host data with a captured picture

Hosts can check for both signals below before passing `"GRC_CAPTURE_FRAMES": "1"`
to `arm`, with or without a shader policy. Confirm `capture_frames` in
`armed(info)`. This option lasts one arm and affects every viewer of it. It dates live
transactions and their associated records by the original snapshot frame, including
when a texture worker delays publication. Other arms keep delivery callback numbering.

* `capture_sample(info)` runs synchronously on the main thread immediately after capture,
  before publication. Read the scene without changing it or calling back into capture.
  Save a bounded immutable sample keyed by `session_id` (String) and `frame` (int).
  This can precede the first `client_connected` signal.
* `capture_selected(info)` reports the same pair plus `connection` (int, as in
  `client_connected`), `stream_id` (String) and transaction `seq` (int). Capture emits
  this on the main thread after successful transport enqueue, possibly at the next
  frame callback. A selection does not establish receiver application or display.

Use only a matching sample for each viewer. Defer network writes, discard unmatched
or expired samples and clear state on disconnect, presentation replacement and disarm.
A sample may never be selected, or may be selected by several viewers with different
credit. Neither signal depends on input echo or timing instrumentation.

Connect methods to the signals of this singleton and of `RenderingServer`, or disconnect lambdas before
the game quits. A GDScript lambda that does not use `self` and is still connected at exit can crash Godot
4.5.1 and 4.7.2 on either object, and Godot 4.1.1 on `RenderingServer`. Godot 4.8 has the fix for the
fault found in 4.5.1 and 4.7.2.

## Static textures for withheld effects

In a `parametersOnly` arm, a host can replace one custom shader's input quad with a still image
in the outgoing stream. Call `RenderStreamCapture.set_static_texture(options: Dictionary) -> int`
on the main thread. Supply these ten fields.

- `object_id`, `material_id` and `texture_id` are the integer Godot instance IDs of the CanvasItem,
  its ShaderMaterial and a detached ImageTexture created during this arm. Preserve all 64 bits.
  Keep the image alive and unchanged. Use zero for the image to suppress the draw.
- `x`, `y`, `width` and `height` give the node-local destination. Coordinates must be finite and
  within ±16384, dimensions positive and at most 16384.
- `opacity_param` names a float material parameter (1–128 bytes). `opacity_min` and `opacity_full`
  are finite numbers with `0 <= min <= full` and `full > 0`. Below the minimum, or without a value
  or an available image, omit the item's draw. Otherwise multiply the original draw alpha by
  `min(1, value / full)`. Supply a neutral straight-alpha image to retain the original tint.

Only a sole non-tiled, non-transposed texture rectangle with the expected direct material and shader
qualifies. Other draws and children keep their ordinary behavior. Re-register after changing the
material or shader. Pass only `object_id` to remove a registration, or an empty dictionary to clear
all. Disarming clears all registrations. The result is 0 on acceptance, 2 off the main thread,
3 outside a strict arm, 31 for an invalid request and 44 at the 128-target limit.

## Offering Canvas 2D

A host whose capture has [`canvas2d`](render-stream.md#canvas-2d) on sets `canvas2d` in its
product's stream descriptor to the capture's own version, the value of `GRC_CANVAS2D` (1, 2 or 3).
It refuses a viewer that does not offer exactly that version, and the browser client then ends
with the failed status reason `canvas2d-required`. The specification says which versions each
receiver takes. The option is off by default.

## Offering a 3D scene

Experimental. `GRC_RIGID3D=4` streams the meshes that the host registers, as a
[rigid3d version 4](render-stream.md#version-4) world, together with the 2D canvas. It is off by
default. It needs `GRC_LIVE_AUTH=token`, and `GRC_RESOURCE_INLINE_MAX_BYTES` and
`GRC_TEXTURE_PENDING` unset (or `0` and `hold`), and cannot be combined with `GRC_CANVAS2D`. Every
viewer must offer version 4. Arm explicitly with the option `"GRC_CAPTURE_FRAMES": "1"`, and without
a file sink, because a recording cannot hold this grant. Every `GRC_SHADER_POLICY` is allowed. The
window may have any size and stretch that an ordinary stream takes, and the stream's live coding
applies. The capture does not look at the 3D scene itself: the host says what is in it.
[`adapter_v4.gd`](../fixtures/rigid3d-adapter/adapter_v4.gd) does so for a list of mesh instances.

Four methods of `RenderStreamCapture` carry the scene. All are for the main thread, while the capture
is armed, and not for a `capture_sample` handler. Every key is required.

- `add_rigid3d_mesh({"surfaces": [...]}) -> int`. One to 16 surfaces. Each is `{"vertices", "uvs", "indices"}`
  with a `PackedVector3Array`, a `PackedVector2Array` of the same length and a `PackedInt32Array` of
  triangles.
- `add_rigid3d_texture({"width", "height", "data"}) -> int`. `data` is a `PackedByteArray` of RGBA8
  without mipmaps. A side may have up to 4096 texels.
- `release_rigid3d_resource(handle) -> int`. A view in place keeps what it names.
- `set_rigid3d_view({"camera", "fov", "near", "far", "materials", "objects"}) -> int`. It replaces
  the whole view, and the next capture sends it. `camera` is a `Transform3D` without scale, and
  `fov` the vertical angle in degrees. `fov`, `near` and `far` are floats.
  - A material is `{"color", "texture", "uv_offset", "uv_scale", "two_sided", "repeat", "sampling",
    "transparency", "cutoff"}`. `texture` is a handle, or 0. `sampling` and `transparency` are the
    numbers of the wire's material.
  - An object is `{"number", "transform", "mesh", "materials"}`: its lasting number (1 to
    4294967295, never given to another object of the session), its global `Transform3D`, the handle
    of its mesh and, for each surface, an index into the view's `materials`.

An addition answers with a handle above 0. A handle is never given out twice and ends with the arm. A
mesh or texture is read and hashed only when it is added. A view costs the tables alone. Keep the
order of `materials` from view to view, and add resources before the view that uses them: both keep
unchanged pictures small.

A refusal answers with a code, negated for an addition: 2 off the main thread, 3 when not armed, 44
in a `capture_sample` handler and 31 for an invalid argument. `state().last_refusal` gives the reason.
A view refused with 31 also removes the view in place, and nothing is sent until a valid one is
set. An empty dictionary does that on purpose. The 2D canvas stops with it, so a host that follows a live
scene leaves out what it cannot carry and always sends a valid view, with an empty `objects` list if
nothing is left.

A texture that only the 3D scene uses is still announced to viewers by the resource hints
(`GRC_RESOURCE_HINTS`), at its full size. Turn them off if no 2D item needs them.

Not supported: smooth transparency, lights, bones, blend shapes, custom shaders, orthographic
cameras, a transparent root viewport, and 3D in any viewport but the root.

## Reporting input delivery

A host supporting [input echo](render-stream.md#input-echo) advertises `inputEcho: true`
in its product's stream descriptor. The receiver negotiates the feature and activates a run
while its input-delay readout is visible.

When the game's input path successfully delivers a tagged tap on the main thread, call
`RenderStreamCapture.mark_input_applied(info: Dictionary)` with the received tag's
`stream_id`, `run` and `seq`, plus `verified`. Set `verified` to false for plain delivery.
Set it to true only when the game also marked the visual state showing that tap's effect
before capture. The host checks the stream and run against its active viewers and attaches
the delivered IDs to the next snapshot. Games pass the tag through unchanged and do not need
to mint or track stream IDs.

## Resident attachment lifecycle

`Engine.get_singleton("RenderStreamCapture")` exposes `attach(options: Dictionary = {}) -> int`,
`detach(options: Dictionary = {}) -> int` and `state() -> Dictionary`. Call them on the main thread.
Both options dictionaries must be empty. The singleton and library remain resident after detach;
use these methods for repeated streaming sessions in one process.

Attachment and streaming are separate states. Loading in `GRC_MODE=standby` starts attached.
For a rendered host, load the extension before scene resources are created with
`GRC_MODE=detached` to start in lean detached mode, then attach only when a receiver needs a stream.
Both modes default to `GRC_ADOPT=arm`; set it explicitly when configuring the host.
`arm()` starts a stream; `disarm()` ends it and returns to attached standby. To stop capture work,
wait for `disarmed`, then call `detach()`. On the next request,
call `attach()`, then `arm()`. An attach does not arm automatically. Each new arm is a new stream;
receivers connect using its new `armed` information.

`detach()` is synchronous: success means the lean table is installed, attachment hook admission is
closed, capture workers have joined, the live hub and listeners are closed, and the capture frame
callback is unregistered. The dormant singleton still accepts explicit control calls. The net module,
if loaded, stays mapped; detach does not unload it. During a draw that began while
attached, for example in a `frame_pre_draw` or `frame_post_draw` handler, it returns `44` (`busy`)
and changes nothing; call it deferred. Do not unload the extension during a draw or in a
`frame_pre_draw` handler of a headless host, and do not call `detach()` from a script `Logger`: the
game can hang or crash. Defer the unload instead.

Lean detached mode retains descriptors that the renderer cannot return later: CanvasTexture
channels and settings, texture logical size (size override), texture-proxy base and viewport bindings,
multimesh allocation format and mesh binding, material-to-shader bindings,
shader default-texture bindings (including their indices), and particle configuration and links.
Registry-only hooks update these descriptors and retire freed RIDs. It releases attachment state
and payload copies: image pixels, mesh and multimesh buffers, shader code and material parameter
values. It runs no capture frame callback, mirror, encoder, payload worker or listener. Detach
therefore leaves a small amount of descriptor tracking active; it does not unload the extension.

`attach()` synchronously rebuilds capture state and restores standby interception and the frame
callback. With `GRC_ADOPT=arm`, the next arm recovers the current scene and rendered resource data
using the retained descriptors, as described below. Consumer carriers destroyed by detach must
be registered again before arming.

Check `state()["supports_parameters_only"]` before requesting
`arm({"GRC_SHADER_POLICY": "parametersOnly"})`. This is the only per-arm shader override.
Confirm `shader_mode` in `armed(info)` or the active state. The selection applies to every
viewer of that arm. Receivers must enforce their own policy even on source streams.

Set `parameters_only` and `reject_resource_redirects` on the native receiver before it
enters the tree. On web pass `shaderMode: "parametersOnly"` and
`rejectResourceRedirects: true` to the client. Redirect rejection covers built-in HTTP
resource requests, including the worker fallback. Custom transports own their requests.
Source-dependent effects such as custom fragment shading and particle animation may be
absent. Both receivers still apply the blend and light modes of a `CanvasItemMaterial` from its
settings, without host code. Web playback can also use particle process keys.

On a receiver that runs shader code, `static_shaders` (native) and `staticShaders` (web) hold
every material shader's `TIME` at its first value. Both can change during play.

`static_particles` (native) and `staticParticles` (web) are off by default and independent of
shader time. Enabling the option warms each GPU emitter once and holds that frame. A restart
or configuration change warms it again. Emission transforms and velocities alone leave the
frame in place. CPU particles keep moving.

The receiver advances the emitter by its authored preprocess time, capped at twice the
lifetime. Without a positive preprocess time it advances a repeating emitter by one lifetime
and a one-shot by 0.4 lifetimes. A one-shot lasts `lifetime * (2 - explosiveness)` seconds
from when the receiver first sees it emitting or from its latest restart.

The native receiver checks expiry and applies changes to `static_particles` when it next
applies a transaction. A burst can therefore remain visible while the stream is idle.
Switching off restarts live simulation with the host's settings. The receiver discards
individual emits and process-time requests received while frozen.

`state()["attachment_state"]` is `attached`, `detaching`, `detached`, `attaching` or `refused`.
It is independent of `state()["state"]`, the stream phase; after a successful detach the stream
phase can still read `standby`, while `can_arm` is false. A failed teardown or rebuild sets the
attachment state to `refused`; rejected calls leave it unchanged.
The attach/detach transitions are synchronous and have no completion signal: inspect their return
code and, on failure, `state()["last_refusal"]`.

| Code | Meaning for `attach()` / `detach()` |
| ---- | ---------------------------------- |
| `0` | Completed successfully. Attaching while already attached or detaching while already detached is idempotent. |
| `2` | `not-main-thread`, `capture-shutdown`, `attach-failed` or `detach-failed`. Engine shutdown is terminal; it cannot be followed by re-attach. |
| `31` | Nonempty options dictionary: `attach-config-invalid` or `detach-config-invalid`. |
| `44` | `busy` when the current attachment or stream state cannot accept the transition; detach also reports `detach-while-armed` for an armed or ended stream. Disarm and wait for standby before detaching. |

`arm()` while `attachment_state != attached` returns `3` with `last_refusal: capture-detached`.
After engine shutdown, `arm()` and `disarm()` return `2` with `last_refusal: capture-shutdown`.

`state()["materials_refused"]` and `state()["shaders_refused"]` count the materials and the
material shaders that adoption could not resolve in the current arm. Items that use them reach
viewers without that material, so a nonzero count can explain a missing effect.

## Late attach on a rendered host

Load the extension early, before the resources it must track are created. A typical windowed host
uses `GRC_MODE=detached`, `GRC_ADOPT=arm` and `GRC_ROOT_SIZE=observe`, alongside its calibration
and sink configuration. For each session, on the main thread:

1. Call `attach({})` and check for return code `0`.
2. Register any consumer carriers, then call `arm()` with the normal stream options.
3. Wait for `armed` and connect the receiver using that stream's information.
4. When idle, call `disarm()`, wait for `disarmed`, then call `detach({})`.

During arm and subsequent adoption of referenced RIDs, capture recovers these resources:

| Resource | Recovery on a rendered host |
| -------- | --------------------------- |
| Scene nodes and canvas items | Walk the live tree and request redraw under the attached hooks. |
| Textures and meshes | Read current payloads from the renderer. Supported compressed texture images are decoded for delivery. Texture proxies retain their identity and latest base/viewport binding, adopt their dependencies, and keep following frame updates after attach. |
| CanvasTexture | Use retained channel and shading settings, then adopt its texture dependencies. |
| Shaders and materials | Read shader code and current parameter values through renderer getters; use retained shader bindings and indexed default-texture bindings. |
| Multimeshes, including CPU particle multimeshes | Use the retained allocation descriptor and mesh link; read the instance buffer, visible count and custom AABB from the renderer. The buffer stride is never used to infer format. |
| GPU particles | Use retained configuration and dependency links; recover materials and draw-pass meshes, then restart active emitters before their first published snapshot. Completed one-shots remain stopped. |

Readback runs on the main thread during adoption, once per adopted resource in that stream. It can
stall the first publication while the GPU returns data; it does not add a recurring readback to
each frame. Detach releases those payload copies, so a later stream reads the current data again.

The consumer does not need to re-issue resource setters when lean tracking observed their creation.
GPU particle adoption can restart the host's active effect, including its authored preprocess;
it does not preserve the effect's previous simulation phase. Dependency and sub-emitter links are
installed before the restart. Only emitters whose `particles_get_emitting` is true at adoption are
restarted. A stopped emitter with live particles remaining (a one-shot tail or a just-stopped
continuous emitter) is adopted stopped: the receiver shows none of those remaining particles,
while the host can show them for at most one lifetime.

Loading the extension for the first time after resource creation has narrower support. Renderer
readback cannot recover descriptors that have no getter: untracked multimeshes and GPU emitters
remain typed `preload-multimesh` / `preload-particles` refusals, and runtime CanvasTextures or raw
material bindings without a recoverable owner can also be refused. Attaching late to an already
loaded lean capture is the supported path for these resources. Calling only `particles_restart()`
or re-sending a few setters cannot supply the missing creation descriptor.
For a `ParticleProcessMaterial` created before the extension loads and used by a tracked emitter,
capture can recover its parameter values through the material's getters and publish its built-in
shader key when the original shader binding is unavailable.

Headless hosts retain the existing dummy-renderer adoption limits: the readbacks above require a
real renderer holding the current resource data. Use attached standby when a headless host must
retain resource updates that the dummy renderer cannot return.

## Capture environment

Set before the capture's GDExtension loads.

Development diagnostics are enabled in the default build. To build without diagnostic evidence,
taps, latency tracing, or perf histograms, pass `--no-dev-paths` to both
`render-stream/scripts/build-capture.sh` and `render-stream/scripts/build-rs-net.sh`. The equivalent
build settings are CMake `SCENEWIRE_DEV_PATHS=OFF` and Rust's `--no-default-features` (keep any
transport features the build needs).

`GRC_EVIDENCE_DIR` is optional in both builds. Without it the capture writes nothing to disk:
the live token reaches API consumers in the `armed` info, track credentials stay in memory (the
`audio` one is served by the audio cue ABI's `credential` entry, `capture/src/grc_audio_cue.h`),
and the TLS pair can come from the environment as PEM text. With it set, the capture also writes
`live-token`, `live-track-<kind>-token` (or `live-track-cap-key` with `GRC_LIVE_TRACK_CAPS=hmac`),
the WebTransport certificate fingerprint `live-cert-sha256`, `derived-calibration.json`, and, in
development builds, diagnostic evidence; files are mode 0600 where they hold a secret.

### Arming and the stream

| Variable | Effect |
| -------- | ------ |
| `GRC_CALIBRATION` | The calibration record for the exact engine binary. The hooks install only when it matches. |
| `GRC_MODE` | `validate` (default: check the seam, publish nothing), `arm` (hook and stream now), `standby` (load attached and wait for an arm), or `detached` (load with lean descriptor tracking; call `attach()` before `arm()`). |
| `GRC_EVIDENCE_DIR` | Optional. Directory for credential files, derived calibration, and diagnostic evidence such as `result.json` in development builds. Unset, nothing is written and credentials stay in memory. |
| `GRC_STREAM_VERSION` | Leave unset or empty, or set `24`. File sinks write `render-stream/24`, and the live listener accepts only `render-stream.24`. Any other value refuses the load before hooks install, including in validate-only and sinkless modes. |
| `GRC_VIEWPORTS` | `on` (default) or `off`, read at load. With `on`, the capture mirrors non-root viewports such as a `SubViewport`, a `SubViewportContainer`, or an embedded window. If calibration lacks a viewport hook, the session reports `"viewports":"unavailable"` and behaves as with `off`. With `off`, the host sends an empty viewport table and reports unsupported uses as `non-root-viewport`. The client can disable its viewport rendering with `viewports: false` without restarting the host. |
| `GRC_CANVAS2D` | `1`, `2` or `3` makes the stream [Canvas 2D](#canvas-2d-capture). Unset or empty is off, and any other value refuses the load. Read at load. |
| `GRC_HEADLESS_SKELETONS` | With Canvas 2D version 2 or 3, `synthesize` gives each skeleton created on a headless display a distinct RID. Unset, empty or `off` leaves engine IDs unchanged. |
| `GRC_SKELETON_ROUND` | With Canvas 2D version 2 or 3, [rounding](#skeleton-capture) defaults to `16,4096`. Set `off` for exact poses or `P,T` for other grids, read at arm. |
| `GRC_GLOBALS` | `project` states that no script has touched a global shader parameter yet, so the capture reads the project's declarations: see [`GRC_GLOBALS=project`](#grc_globalsproject). Unset or empty states nothing. It is read only with `GRC_CANVAS2D=1`, `2` or `3`: there, any other value refuses the load, and without the switch the variable is ignored. Read at load. |
| `GRC_RESOURCE_HINTS` | `on` (default) sends `create` and `warm` hints for eligible out-of-band textures, `off` disables hints, and `integrator` hints only pristine textures listed in `GRC_RESOURCE_HINT_PATHS`, with cause `integrator`. Integrator mode requires the texture registry (`GRC_ADOPT=arm`), even on hosts that arm immediately. Browser clients keep hints when the `resourceHints` option is enabled. The native 2D receiver can prefetch integrator hints to its disk cache with `RS_RECEIVER_PREFETCH_BYTES` (default 0). |
| `GRC_RESOURCE_HINT_PATHS` | Comma-separated `res://` texture paths, highest priority first. The host trims whitespace, logs and drops empty entries and entries without the `res://` prefix, and keeps the first occurrence of each path. List order applies to sources ready in the same frame. An unset or empty list after parsing disables integrator hints. The host logs and ignores this setting in `on` mode. |
| `GRC_STREAM_OUT`, `GRC_STREAM_PATCH_OUT` | File sinks: a recording with full transactions, and one with patches. |
| `GRC_RESOURCE_STORE_DIR` | The out-of-band payload store a file sink's resources are written to. |
| `GRC_ADOPT` | `arm`: at arm, walk the scene tree and adopt existing canvases, layers, items, textures, meshes, glyph atlases, materials and shaders, so a running game can be captured mid-session. Must arm on the main thread. |
| `GRC_UNKNOWN_ITEM` | `strict` (default) or `skip`. Under `skip`, capture counts and ignores calls on unknown canvases or items. It withholds known items with an unknown ancestor while continuing to record their state and draws. Each item withheld in the previous snapshot gets a fresh wire ID when it returns. |
| `GRC_ROOT_SIZE` | Root window policy: `observe` (the windowed-host recipe below), `enforce-min-size`, or `presentation:<W>x<H>` (the headless root takes the game's logical size at arm, so the scene relays out under the hooks). |
| `GRC_MIRROR_MAX_ITEMS`, `GRC_MIRROR_MAX_COMMANDS` | Mirror caps (items; commands per item). A scene over a cap ends the stream with a typed reason, so raise them for a large game. |
| `GRC_RESOURCE_MAX_PAYLOAD_BYTES`, `GRC_RESOURCE_BUDGET_BYTES` | Per-payload ceiling and the host resource store's budget. |
| `GRC_RESOURCE_INLINE_MAX_BYTES` | Live and file sinks carry payloads up to and including this size as resource records before the transaction that first names them (default 0, off). The limit applies to each GOM1 opacity map independently of its texture. Texture variant bodies stay out of band. |
| `GRC_RESOURCE_HINT_BUDGET_BYTES` | Budget for the at-rest bytes of hinted payloads the current state does not name yet (default 268435456, 256 MiB). This includes the coded body, its gzip sibling once made, and variant bodies other than generated ASTC, so the budget admits the same hints under `GRC_TEXTURE_DELIVERY=astc` as under `passthrough`. The host omits hints beyond the budget in priority order and withdraws any it already sent. Hinted bodies do not count toward `GRC_RESOURCE_BUDGET_BYTES`. |
| `GRC_OPACITY_MAPS` | `on` enables GOM1 opacity maps for block, UASTC and ASTC variants. UASTC maps prove opacity for the ASTC 4x4 transcode, and ASTC maps for the delivered blocks. Default `off`. |
| `GRC_RESOURCE_FORMATS` | Comma-separated list of permitted texture formats at any height. The default is `L8,LA8,R8,RG8,RGB8,RGBA8,RGBAH,RF,RGF,RGBF,RGBAF`. These float formats cost 4 to 16 bytes per pixel. Set `L8,LA8,R8,RG8,RGB8,RGBA8` to restrict payloads to 8-bit channels (1 to 4 bytes per pixel) and refuse all floats. An explicit list replaces the default. Only a list naming `RH`, `RGH` or `RGBH` permits that format. |
| `GRC_SHADER_POLICY` | `source` (default) serves game shader code, including particle programs on a `ShaderMaterial`. `params` withholds that code and `exclude` marks the program unsupported with `shader-excluded`. Both can still serve engine templates. `parametersOnly` withholds all source, including canvas and particle templates, and retains parameter data. On /24 it uses the existing `params` wire spelling. |
| `GRC_ITEM_META` | Opt-in per-item metadata, as comma-separated grants (`groups`, `meta`, or column names, including identity columns). See [Marking a decorative background](#marking-a-decorative-background). |
| `GRC_PERF_TIMELINE_MAX_BYTES` | Development builds only. Bounds the perf timeline evidence file by rotating it (unbounded when unset). Set it on a long-running host. |

Integrator mode hints eligible listed textures that already exist when the stream arms, using the
late-arm warm pass.
A listed texture created while armed gets a hint only if its path is in the registry when capture
consumes its ready body and before a transaction names the texture. A texture that misses this
window is fetched on its first draw. For example, a threaded load can assign the texture's final
path too late to hint it.

In development builds, `result.json` → `stream.gate8.hints` reports `integrator_listed` (distinct paths after parsing),
`sources_integrator` (matching pristine sources before delivery and budget checks), and
`integrator_missing` (listed paths with no matching source during this arm). Without
`GRC_ADOPT=arm`, the registry is off and every listed path is reported missing. The host also logs
`integrator_missing` at disarm or stream finish.

For a windowed host, use `GRC_ROOT_SIZE=observe`. Before arming, the consumer sets the root
Window's `content_scale_mode` to `canvas_items`, `content_scale_size` to W×H and
`content_scale_aspect` to `keep`. Godot letterboxes that logical presentation inside the host's
current window. The capture writes neither the window size nor its minimum size; the session's
`presentation_size` and the browser's backing store are W×H.

When window and presentation sizes differ, the session reports `host_size_status: degenerate-window`
and the browser reports `presentation_check: mismatch` / `oversampling-mismatch`. These diagnostics
are expected and harmless for this recipe: the receiver still draws. Glyph rasterisation and
StyleBoxFlat AA follow the host's stretch (window/logical), so fidelity follows the host window's
resolution. Resizing the window while armed keeps capture and drawing going at W×H without
re-arming, provided the logical size and aspect stay fixed. Godot updates its stretch and font
oversampling. The existing session retains its recorded geometry and may report
`global-canvas-transform`. To refresh the session geometry, use
[`set_presentation`](#changing-the-live-presentation).

### One-shot viewport drawings

While armed, capture retains the drawing inputs of a one-shot viewport even
when no viewer is connected. With `GRC_VIEWPORTS=on`, a viewer joining after
those inputs change or are freed can still draw the last picture. This
applies to `once` and `disabled` viewports with `clear: always` whose drawing
occurs during the arm. Particles, shader time and shader globals stay live,
and drawings before the arm and clear modes `never` and `next_frame` are
outside this retention. A drawing whose reached inputs are incomplete in its
callback, such as one awaiting staged adoption, is also outside this
retention. An entry in the state's `failures` does not stop it.
With `GRC_TEXTURE_PENDING=publish`, a viewer receiving a one-shot drawing
while a reached image is still `delivery-pending` draws without that image
and does not redraw when the image becomes `ok` unless the viewport draws again.

The state does not record whether an inner viewport had already drawn when
the holder drew. If the holder comes before the inner viewport in drawing
order, a late viewer samples an empty inner viewport. A copy also draws a
`disabled` inner viewport that has never drawn.

A new drawing, target reallocation or viewport removal releases the held
inputs, except where another retained drawing still depends on them. A change
out of the retained update or clear mode also releases the inputs, even while
the viewport is inactive. A drawing made while a `set_presentation` change is
pending keeps the inputs of the first callback after the change. The
host gives up all retained inputs if they exceed the stream's resource
budget, then continues with the current inputs if the snapshot fits.

### Marking a decorative background

Choose one `CanvasItem` whose entire subtree is decorative. Its draws must come first after
the clear, with no other draws interleaved. Keep characters, controls and effects that convey
game state outside that subtree. In the Godot editor, add the root to the group
`scenewire_background_root`, or do it when building the scene in GDScript.

```gdscript
background.add_to_group("scenewire_background_root")
```

Set `GRC_ITEM_META=groups` or append `groups` to the existing comma-separated grants.
This permits the receiver's full list of requested groups. Keep any field grants needed for
movement. A host can grant those fields independently while declining groups.

The host keeps streaming the scene normally. Each receiver can hold the marked subtree as
one picture, including its animations, shaders and particles. With no grant or no matching
root, drawing stays live. See the [web client](../../packages/render-stream-client/README.md#static-background)
and [native receiver](../receiver/README.md#static-background) for the connection options
and other reasons a receiver may keep drawing live.

### Canvas 2D capture

With `GRC_CANVAS2D=1` the stream carries the [`canvas2d`](render-stream.md#canvas-2d) grant,
version 1:

- the session states the host renderer's mipmap sampling, in file sinks too;
- every transaction carries `root_view`: the root viewport's canvas cull mask, its two 2D snap
  flags and the default clear colour. `GRC_VIEWPORTS=off` does not remove it;
- canvas textures carry their normal and specular maps, specular colour and shininess. While a live
  one has a map that cannot be delivered, such as an `RGBH` texture under the default
  policy, the transaction lists the session-level `canvas-texture-channel` entry.

A live viewer must offer the grant. One that does not gets the error `canvas2d-required` and a
close with code 1008, before the session and any resource. Without the switch the offer is
accepted and not granted.

The load is refused with a value other than `1`, `2` or `3`, or with `GRC_RIGID3D`. The stream is refused as
`canvas2d-hooks-unavailable`, `canvas2d-clear-color-unavailable` or `canvas2d-sampling-unreadable`
when the engine does not give the capture what the grant states. `canvas2d-hooks-unavailable` means
the calibration lacks one of the root view's three setters, one of the five canvas texture calls
(`canvas_texture_create`, `_set_channel`, `_set_shading_parameters`, `_set_texture_filter` and
`_set_texture_repeat`) or one of the four calls that change a global shader parameter
(`global_shader_parameter_add`, `_remove`, `_set` and `_set_override`). The capture hooks the four
global calls only with the switch.

A headless host's renderer gives every canvas texture the null RID. By default the capture gives
each one that is created after the load an identity of its own (`GRC_HEADLESS_CANVAS_TEXTURE`), and
the stream describes it, with its maps and shading, as on any host. With that default off, and for a
canvas texture that predates the load, draws that name it are `canvas-texture-headless`. On other
hosts a canvas texture that predates the load is adopted only where its colour and shininess can be
read from a cached resource, so `GRC_CANVAS_TEXTURE_RESOLVE` does not apply to this stream.

#### Skeleton capture

`GRC_CANVAS2D=2` includes version 1 and adds [skeletons](render-stream.md#skeletons).
A live viewer must offer version 2. The calibration must also name skeleton creation,
allocation, 2D bone and base setters, attachment and the batch setter where the engine
provides it. A missing call gives `canvas2d-hooks-unavailable` with the call name.
A headless display requires the pre-draw pump (`GRC_PREDRAW_PUMP=1`) so the pose
includes changes made in `frame_pre_draw`. The skeleton shim is opt-in and refuses
other displays with `skeleton-shim-not-headless`.

Only items referencing a known 2D allocation carry a skeleton ID. A non-null skeleton
created before capture or during standby, or a 3D skeleton, gives the item an
unsupported `canvas_item_attach_skeleton` report. A null RID means no attachment.
A nonfinite base or bone transform also makes the attachment unsupported until the
entire pose is finite again.
A pose leaves the stream with its last reference and can return with the same ID.

Rounding defaults to `GRC_SKELETON_ROUND=16,4096` when the variable is unset.
A host needs exact poses only if it wants the engine's bits. Set
`GRC_SKELETON_ROUND=off` to send exact poses, or set `GRC_SKELETON_ROUND=P,T`
to use other grids, for example `64,16384`.
Both numbers must be positive powers of two, P at most 4096 and T at most 1048576.
Invalid settings refuse the stream. Position and basis grids start at 1/P and 1/T.
At each publication the capture uses the current skinned vertices, item, canvas
and draw transforms to refine the grids for the whole skeleton. It compensates the
origin for basis rounding at the centre of the transformed bounds. The base stays
exact. Each pose starts from the exact engine values.

The rounding error bound is 1/8 pixel per bent point on the host canvas before
`vertex()`. It covers ordinary mesh commands and the first four influences per
point. It excludes later shader deformation and receiver scaling. If the required
precision exceeds either limit, a base or item transform is singular, point data is
unknown or the four weights sum to more than 1 + 4/65535, capture sends the exact pose.

#### Global shader parameters

A transaction's `globals` lists the global shader parameters that the capture knows, each with the
value shaders see (the override where one is set), cast by the declared type as Godot casts it. A
patch lists only those that changed, and `removed_globals` names those the capture no longer knows. A
shader that reads global uniforms is `ok` while the capture knows each of them with the type the
shader declares. Otherwise it is refused as `shader-global-uniform`. It changes, and its materials
with it, as the globals do.

The capture knows a global when it knows both its declaration and its value:

- Godot refuses an add of a declared name without saying so, so an add alone proves nothing. A name
  that the capture has seen removed and then added is known. With `GRC_GLOBALS=project`, so is every
  other name that is added.
- Godot also drops an add when its buffer of global values is full. The call returns nothing and
  Godot logs an error, so the capture sends the global as declared. The same holds for a project
  setting that does not fit.
- A `mat2` given fewer than four numbers is not known, because the engine draws whatever its memory
  held.
- A sampler is known while its texture is one the stream carries. Once the engine frees the texture,
  the global is left out: Godot then draws plain white whatever the hint, and no value says that.
- On a GL host the stream carries a texture that was loaded before the capture only where its class
  is seen to be 2D. A project sampler's cached resource and a texture that a call gives as an object
  show it. A call that gives such a texture by its bare `RID` does not. Unless something else has
  proved the texture by then, it is refused for the rest of the stream and the global is left out.

#### `GRC_GLOBALS=project`

Godot loads the `shader_globals/` project settings straight into its storage, so no call shows the
capture what a project declares. `GRC_GLOBALS=project` makes the capture read those settings. The
loader that sets it guarantees that it loads the capture with `GDExtensionManager.load_extension`
from the `_enter_tree` of an autoload, before any other script sets, adds, removes or overrides a
global shader parameter. The capture cannot check this. After a call that it did not see, it goes on
sending the project's value.

A listed extension is refused: the engine has no `RenderingServer` singleton at its scene level, so
the hooks would go in only at startup, after scripts' static initialisers and `_init` had run unseen.

The capture refuses the statement, logs `[grc] globals: GRC_GLOBALS=project refused` with the reason
and goes on as without it when a process frame has run, when it has seen a global call, when it
installs its hooks after the load, or when the engine cannot be asked.

The capture loads no resource. It looks a sampler's resource up in the engine's cache once, at load.
A sampler whose resource is not cached then is unknown until a call sets it. A headless engine does
not load the settings' textures, so there a project sampler is unknown unless something else has
loaded its resource.

#### Point light capture

`GRC_CANVAS2D=3` includes version 2 and adds [point lights](render-stream.md#point-lights)
and item light masks. A live viewer must offer version 3. The calibration must also name
point light creation and setters, canvas attachment and the item light mask setter.
A missing call refuses the stream with `canvas2d-hooks-unavailable` and its name.
The pre-draw pump is required on a headless display, as in version 2. Point lights
use the engine's own IDs on both headless and rendered displays.
The published transform is the last one set by the game. Physics interpolation of
light transforms is not captured, as for item transforms.

Enabled point lights attached to a carried canvas are listed when their texture can
be delivered. A light retains its ID through detachments and changes of mode or texture.
The stream represents the engine's light order within each canvas and gives the root
viewport's canvas order precedence. Inconsistent orders across viewports, enabled
attached directional lights, point light shadows and undeliverable light textures
produce session-level unsupported reports. Lights or non-default item light masks
set before capture or during standby produce the session-level `canvas-light` report.
In such a session, removing one of those early lights can also leave the published order
of the later lights on its canvas different from the engine's.

### Textures

| Variable | Effect |
| -------- | ------ |
| `GRC_TEXTURE_DECODE` | `engine` (default) decodes block-compressed textures (BC, RGTC, ETC2, ASTC) on the host with the engine's own `Image::decompress`, so every receiver can draw them. |
| `GRC_TEXTURE_WORKERS` | `sync` (default) or a pool size: copy, decode and hash textures on capture-owned workers instead of the calling thread. Worker recordings are not reproducible run to run. |
| `GRC_TEXTURE_PENDING` | With workers: `hold` (default) keeps a transaction back until its decodes finish; `publish` sends unfinished entries as `delivery-pending` and supplies them later. A rigid3d stream of version 3 or 4 (`GRC_RIGID3D`) refuses to start with `publish`. |
| `GRC_RIGID3D_MISSING` | With `GRC_RIGID3D=3` or `4` only: what a receiver shows for a 3D object whose texture it does not have yet. `omit` (default) leaves the object out, `solid` draws it in its material's color. |
| `GRC_HEADLESS_TEXTURE_RELEASE` | `off` (default) or `on`: on a `headless` display server, a VRAM-compressed texture the capture has copied reaches the dummy renderer as a 1x1 placeholder. Pre-arm textures (which adoption reads back), refused textures and non-VRAM textures keep their data. Ignored on a rendered host (reported `not-headless`). The stream is unchanged. |
| `GRC_HEADLESS_CANVAS_TEXTURE`, `GRC_HEADLESS_PARTICLES`, `GRC_PREDRAW_PUMP` | Unset (`auto`) enables the headless defaults. Godot's headless dummy renderer allocates no `CanvasTexture` or GPU-particles identity and never emits `frame_pre_draw`, so the capture supplies them. `off` disables the corresponding default. |

#### Delivery variants and the host cache

| Variable | Effect |
| -------- | ------ |
| `GRC_HTTP_ENCODING` | `zstd,gzip` (default), a single `zstd` or `gzip`, either order of the two, or `off`: the content codings of payload GETs, most preferred first, negotiated per request (a request that takes neither gets identity bytes). The first is how texture bodies are held at rest. With a second one, a coded texture is also coded in it once, when the first GET that takes only the second coding asks for it, on background threads (for the default pair, a parallel level-3 deflate on up to four threads), and kept beside the first (two small coded bodies, never an identity copy); that GET, and any other while the copy is being made, is answered at once with a chunked response that follows the encode, and gets identity bytes only when the copy cannot be made. Carriers that fetch whole bodies (WebTransport, WebRTC and consumer carriers) cannot follow an encode, so while a viewer is connected on one, every served or hinted texture is coded ahead; a request there that finds no copy yet gets identity bytes. Browsers send `zstd` only to loopback and https origins, and a plain-http LAN page sends `gzip, deflate`, so the default serves such a page gzip. Before the default listed both codings, that page got identity bytes. |
| `GRC_TEXTURE_DELIVERY` | `passthrough` (default: `decoded` plus the game's own `block` bytes where the host decodes), `rgba` (`decoded` only), `basis-uastc` (adds a KTX2 UASTC variant) or `astc` (adds an ASTC 4x4 variant for receivers that can upload it, and one reduced to 4096 for receivers that cannot upload the full size, see below). `decoded` is always offered. |
| `GRC_TEXTURE_PREPARE_ONLY` | Set to `1` to arm the texture hooks and warm a persistent cache without starting a recording, live listener or resource store. UASTC and ASTC preparation also derives their opacity maps. Set `GRC_TEXTURE_CACHE_DIR` and omit the sink and store settings. |
| `GRC_TEXTURE_ENCODE_WORKERS` | Encode pool size for the UASTC or ASTC variants, from 0 to 64 (default 2). A prepare instance can set this to the host's available hardware threads, up to 64. With 0, one background worker looks up and verifies cached variants without encoding. On a miss the host offers `decoded` and, when available, `block`. |
| `GRC_TEXTURE_UASTC_LEVEL`, `GRC_TEXTURE_BASIS_MIN_PX` | UASTC encoder level (part of the cache key), and the smallest texture, in texels, that gets a UASTC or ASTC variant (default 16384). |
| `GRC_TEXTURE_CACHE_DIR`, `GRC_TEXTURE_CACHE_MAX_BYTES` | A persistent cache for decoded payloads, KTX2 files and ASTC payloads with an optional LRU byte budget. Must be outside any git repository. The cache keys files by source, encoding and encoder parameters and verifies them before serving. Later sessions reuse those payloads and hashes while they remain cached. |
| `GRC_TEXTURE_CACHE_ENCODINGS` | Comma-separated encodings to persist, such as `uastc` to reserve the budget for KTX2, or `astc,opacity`. By default all encodings can be written. Existing entries remain readable. Host decodes missing from the cache are regenerated and served as usual. |

In a live-only `basis-uastc` stream, the host looks up or encodes UASTC when at least one
connected receiver has an accepted hello that can select it. The host follows the receiver's
encoding order. A receiver that prefers `decoded`, or that prefers an available `block` with
a supported format and size, has no UASTC demand for that texture. The host accounts for
WebGL's BC alignment requirement when evaluating those choices. An unavailable or unsupported
block can still make UASTC the first choice.

A late hello or reconnect can start work on textures the host already holds. The host admits
deferred textures in order, with at most twice the configured worker count outstanding,
counting one worker in lookup-only mode. When the last interested receiver leaves, the host
stops starting work and abandons jobs still waiting to run. Jobs already running can finish and
attach to their original texture version if it is still current.

With texture workers and live receivers only, the host does not keep a decoded body that no
connected receiver would fetch, because each of them takes that texture's `block` variant. The entry
still names the decoded hash. A request for it waits while the host decodes the texture again and then
gets the same response as before. When a receiver that needs decoded bodies connects, the host makes
the ones it holds without waiting for requests. A receiver on a carrier that fetches whole bodies gets
its first state once they are made.

A decode can fail for a while, for example when memory is short, and a stream that is
ending starts no new one. A request that needs that body is answered 503 and may be repeated.
Nothing published changes. A receiver on a carrier that fetches whole bodies keeps waiting while the host
tries again. Recordings, stores, prepare instances and ASTC sources always keep the decoded body.

Decoded textures publish as soon as they are ready. Even a warm cache lookup runs in the
background. A UASTC variant can be selected if it is available by the first fetch or on rejoin.
A receiver keeping its decoded texture may continue to use it after UASTC becomes available.
Recordings, prepare-only sessions, and sessions with an explicit encode drain or test wait
frame prepare UASTC independently of live hellos.

With `GRC_TEXTURE_DELIVERY=astc`, each connection gets the delivery its hello can use. A receiver whose
`texture_encodings` and `gpu_formats` both list `astc` gets a session of mode `astc`. Any other
receiver gets a `passthrough` session, and the same bytes a `passthrough` host would send it. Both
kinds can watch one host. The demand rules above apply to ASTC as they do to UASTC, for textures
of the same formats and sizes. A texture updated in place gets no variant.

A receiver can state the largest texture side it uploads with `astcmax<N>` in `texture_encodings`. For a
texture with a longer side, and an `N` of at least 4096, the host prepares `astc4096` instead of `astc`: the same
encoding of the image reduced so its longest side is 4096. That holds even if the texture has an original block,
which is over the limit too. An `N` under 4096 leaves such textures `decoded`. Without the token there is no limit.
The host encodes only the variants its receivers use, so a phone limited to 4096 causes no full-size encode, and
receivers of both kinds cause one encode of each. The reduction averages areas with colour weighted by alpha and
runs on the encode workers. Each variant has its own job, cache entry, opacity map and outcome, and one can fail
without the other.

A live-only `astc` stream names the variants it is preparing in a texture's `pending` key, such as
`"pending":"astc"`, in the first transaction that names the texture, so a receiver waits for its variant instead of
fetching a decoded body it would replace. A name goes when its variant is attached. It also goes, and the receiver falls back to the block or decoded body,
when the encode fails, a lookup finds nothing, the encode pool is unavailable, or the last
receiver that wanted it leaves. A failure is final for that content. With
`GRC_TEXTURE_ENCODE_WORKERS=0` and no cache directory nothing is ever pending. Transactions never wait for
an encode, and other receivers draw the texture meanwhile.

A texture is not hinted to a receiver while the variant that receiver would use is still coming. The hint goes out once
that encode settles, with the variant if there is one. Other receivers are hinted at once. A hinted
texture the scene does not name yet is encoded too, after every texture the scene is waiting for. A stream with a
file sink encodes every eligible texture without waiting for demand, declares mode `astc` in the
recording and marks nothing pending. Such a stream and a prepare-only instance make both variants of a texture with
a side over 4096.

In development builds, `result.json` reports under `stream.gate8.delivery_stats` the codec, the variants built, cache
hits, the encode and queue times, and how many pending names were published, settled by a variant, and
dropped without one. The `astc4096_*` counters say how much of those totals was the reduced variant. `perf-timeline.jsonl` carries the running totals.

Capture processes on the same host can share a cache directory on a local filesystem. Use a
capture build with shared-cache support in every process and set the same byte budget for
predictable eviction. Leave the cache's index and lock files in place while any process uses it.
When several processes encode the same cold texture at once, the first write determines the
cached payload. Other processes use that payload if it is still available and verifies. Set
`GRC_TEXTURE_CACHE_ENCODINGS=uastc` in every process sharing a UASTC-only cache. The CLI accepts
the same allowlist as `--cache-encodings uastc`. For ASTC, use `astc,opacity` and
`prepare-textures.sh --codec astc`, or `GRC_TEXTURE_DELIVERY=astc` in a prepare-only instance.
To persist UASTC opacity maps with that allowlist, use `uastc,opacity` in both the prepare
and streaming processes. A cache entry prepared without a map gains one on its first lookup
with `GRC_OPACITY_MAPS=on`. The cached KTX2 can be reused as is.

`scripts/prepare-textures.sh --cache <dir> (--project <dir> | --images <dir> | --list <file>)`
warms that cache before any session, headless on the pinned template, computing the same source
keys the hooks compute. It prints each file's result as it becomes available and reports the drain
before exiting.

To prepare textures from inside a Godot game, load the capture extension in a separate headless
instance with `GRC_MODE=arm` and the calibration for that binary. The prepare-only mode writes
payloads only to the cache. Set these variables before loading the extension.

```sh
GRC_MODE=arm
GRC_CALIBRATION=/absolute/path/to/calibration.json
GRC_STREAM_VERSION=24
GRC_TEXTURE_PREPARE_ONLY=1
GRC_TEXTURE_DECODE=engine
GRC_TEXTURE_CACHE_DIR=/absolute/shared/texture-cache
GRC_TEXTURE_CACHE_ENCODINGS=uastc,opacity
GRC_TEXTURE_DELIVERY=basis-uastc
GRC_TEXTURE_ENCODE_DRAIN=1
```

Prepare-only arms default to a 128 MiB decoded payload limit. For a streaming seat to offer
a prepared texture whose decoded payload exceeds the normal 64 MiB limit, raise
`GRC_RESOURCE_MAX_PAYLOAD_BYTES` on that seat, for example to `134217728` for 128 MiB.

From C#, get the singleton with `Engine.GetSingleton("RenderStreamCapture")`. Once it is armed,
load the textures on the main thread. After each load, use `capture.Call("prepare_texture", options)`
with a Godot dictionary containing `"rid"` set to `unchecked((long)texture.GetRid().Id)`.
A return value of 0 accepts the request. Other return codes mean no completion will be emitted.
Keep the texture alive and unmodified until `texture_prepare_done`. With one request at a time,
await `ToSignal(capture, "texture_prepare_done")` after an accepted call. To prepare in parallel,
connect to `texture_prepare_done` and match completions by RID. The capture accepts up to two
outstanding requests per encode worker, or one in lookup-only mode. Godot emits the signal on the
main thread after the capture frame callback returns. The handler or `ToSignal` continuation can
release the completed texture, submit the next request, or call `disarm` directly. The signal
carries one dictionary containing the same `rid` and a `status` string. The possible
statuses are `encoded`, `cache-hit`, `declined-updated`,
`declined-format` (including float images refused by the host format policy),
`declined-small`, `cache-miss` (lookup-only mode),
`store-failed` (encoding succeeded and the cache write or verification failed), `failed`,
`unavailable` (the capture has no usable image for the RID), and `cancelled` (stream teardown).

After the last completion, call `disarm` with `{"linger_ms": 0}` and wait for `disarmed` before
quitting. With `GRC_TEXTURE_ENCODE_DRAIN=1`, disarm completes after the encode pool has drained.
Godot also emits `disarmed` after the capture frame callback returns. The script uses the same signals.

#### Integrator: UASTC in the product client

Set `GRC_TEXTURE_DELIVERY=basis-uastc` on the host and pass
`textureTranscoder: { wasmUrl: "/core/basis_transcoder.wasm" }` when creating the browser client.
Serve `basis_transcoder.wasm` and `basis-worker.js` from the client core build output on the page's
origin. The worker URL defaults to the file beside the transcoder wasm. Both the main-thread and receiver-worker
client can use it. Once the worker starts, the client offers `block,uastc,decoded`. It upgrades to
newly available variants on contexts with neither BPTC nor S3TC and otherwise keeps the resident
variant. If a verified UASTC payload fails to transcode, the client refuses that variant for the
session and fetches the decoded replacement for each texture that still uses it.
Both client modes use the adopted WebGL2 context's maximum texture side to select a payload.
When either side exceeds the limit, the receiver fetches the decoded payload and scales it
for upload. If the executor encounters an oversized compressed upload, the receiver refuses the
variant for the session and fetches its decoded replacement while the stream continues.

The client core build uses Emscripten 4.0.11 for the transcoder. Point `EMSDK_DIR` at an SDK with
that version activated if it lives outside `~/.cache/godot-render-stream/emsdk`.

### Live listener and carriers

| Variable | Effect |
| -------- | ------ |
| `GRC_LIVE_LISTEN` | `<host>:<port>` for the WebSocket listener and its payload GETs. Loopback unless exposed. |
| `GRC_LIVE_EXPOSE` | `loopback` (default) or `lan` (then `GRC_LIVE_LISTEN` may name `0.0.0.0`, `::` or a host IP, and `GRC_LIVE_AUTH=token` is required). |
| `GRC_LIVE_AUTH` | `none` or `token`: a bearer token the receivers present in their hello and on every GET. |
| `GRC_LIVE_ALLOWED_ORIGINS` | The browser origins allowed to connect (origin check and CORS). |
| `GRC_LIVE_MAX_CONNECTIONS`, `GRC_LIVE_MAX_MESSAGE_BYTES` | Admitted viewers across carriers (1..64, default 1) and the message ceiling. Viewers share each published snapshot. Excess WebSocket upgrades receive 503. |
| `GRC_LIVE_MAX_TRACKS` | Separate admission limit across track kinds and carriers (1..64, default 4). Set at load time when tracks are enabled. |
| `GRC_LIVE_CREDIT_WINDOW_MAX` | The largest credit window granted to a receiver, from 1 to 8. Default 8. |
| `GRC_LIVE_CODING` | Live message coding. Use `zstd-base` (default), `zstd` or `off`. |
| `GRC_PUBLISH_FPS` | `uncapped` or a target rate from 1 to 240 for publication. Each connection schedules against that period independently and may publish more slowly when it runs out of credit. |
| `GRC_LIVE_TLS_CERT`, `GRC_LIVE_TLS_KEY` | The product's certificate pair as PEM file paths: the WebSocket listener also serves `wss`. Needs the net module (`scripts/build-rs-net.sh`). |
| `GRC_LIVE_TLS_CERT_PEM`, `GRC_LIVE_TLS_KEY_PEM` | The same pair as PEM text (the certificate chain, leaf first, and its key), so no file is needed. Both or neither, and never together with the path pair. A refusal names the variable, never its contents. The capture leaves the environment alone (a re-arm reads it again) and drops its own copies once the carriers start. |
| `GRC_LIVE_LAN_PLAINTEXT` | Whether the WebSocket listener also serves plaintext to LAN peers beside `wss`. |
| `GRC_LIVE_CARRIERS` | Which carriers start: `ws`, `wt` (WebTransport, in the net module), and consumer carriers registered through `grc_carrier_register` (`capture/src/grc_carrier.h`) or the `RenderStreamCarrier` engine class. |
| `GRC_LIVE_WT_LISTEN`, `GRC_LIVE_WT_CERT` | WebTransport's listen address (same syntax and loopback rule as `GRC_LIVE_LISTEN`) and certificate (`self`, a hash-pinned self-signed one, or `tls`, the pair above, as paths or as PEM text). |
| `GRC_LIVE_WT_CONGESTION` | The congestion control of what WebTransport sends: `cubic` (default, also when empty) or `bbr` (the QUIC library's BBR, which it marks experimental, with part of its window kept open while it measures the path every 10 s, and room for what arrives before the peer acknowledges). Another value fails `wt` with `carrier-config-invalid`. `evidence/live-carriers.json` states the controller in force as `wt`'s `congestion`. A net module that predates the setting keeps `cubic`, and the capture logs that. Nothing on the wire changes. |
| `GRC_LIVE_NET_MODULE` | Path of the net module when it is not beside the capture library. |
| `GRC_LIVE_TRACKS` | Opt-in tracks beside the view connection (for example the input track carrying `gsw-input/1`, `docs/input.md`). Ignored without `GRC_LIVE_LISTEN`. |
| `GRC_LIVE_TAP_DIR` | Development builds only. Keep a copy of the uncoded live messages here. A tap closed for a presentation change ends without an end record. |

## Receivers

The adaptive effective window `w_eff` bounds transactions in flight at the negotiated credit
stage, adapting to the smoothed patch round trip above the measured minimum and to missed
publications with new content. Credit at `applied` counts only transactions the viewer has yet to apply. A slow viewer can
fold several applied transactions into one draw. Use `GRC_PUBLISH_FPS` to cap host publication.

A receiver connecting to the host uses `render-stream.24` and sends `render-stream/24` in its hello.

- Use `RS_RECEIVER_PROTOCOL=24` on the native receiver or the browser client's endpoint `protocol`
  option to select `/24` explicitly. The hello carries `texture_encodings` and `gpu_formats`.
- Variant choice is the same rule everywhere (rs-core `delivery.rs`): the first encoding in the
  receiver's `texture_encodings` that the entry lists, `block` only when the format's family is in
  its `gpu_formats`, `decoded` last. `RS_RECEIVER_TEXTURE_ENCODINGS`, `RS_RECEIVER_GPU_FORMAT_MASK`
  and `RS_RECEIVER_VARIANT_POLICY=keep|upgrade` override it.
- The browser client transcodes `uastc` in a Web Worker to whatever its WebGL context can upload (ASTC, ETC, BC or
  RGBA8), verifying the KTX2 first. A failed transcode (`delivery-transcode-failed`) falls back to
  `decoded` on every receiver.
- `RS_RECEIVER_CREDIT_WINDOW=2` (the default) lets a receiver keep two transactions in
  flight. Every viewer costs the host its own copy of every message.
- A receiver's memory grows with payload churn; `RS_RECEIVER_MEMORY_BUDGET_BYTES` bounds the store,
  and a reconnect starts the receiver's sets afresh.

The native receiver's feature manifest `entries` say `supported`,
`typed-unsupported`, `unobserved` or `declared-unverified` for every feature, and its `limits` list
the formats and encodings it accepts. Receiver configuration is documented in
[../receiver/README.md](../receiver/README.md).

## Transport

Keep the listener on loopback and front it with the product's own server: an HTTP/1.1 reverse proxy
that forwards the WebSocket upgrade and every payload GET, rewrites `Host` and adds
`X-Forwarded-*`. The wire does not change behind such a proxy. TLS, LAN exposure and the origin
allowlist are then the product's. The browser's HTTP cache is keyed by port, so keep one port
across sessions.

Alternatively the capture serves the LAN itself, opt-in: `GRC_LIVE_EXPOSE=lan` with `wss` on the
product's certificate, or WebTransport with a self-signed, hash-pinned certificate (`wt`). A
consumer that owns its own wire registers a carrier instead.
