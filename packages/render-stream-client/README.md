# @scenewire/render-stream-client

A browser client for a render-stream host: it connects, applies the stream's transactions in a
wasm core, draws them on a WebGL2 canvas and returns credit. `createRenderStreamClient` is the entry
point; `client.stats()` reports what it is doing.

`lowLatencyCanvas: true` requests Chrome's low-latency canvas by passing `desynchronized: true`
on the first WebGL2 context request. The default is `false`. The browser sets the attributes for
the canvas's lifetime, so use a fresh canvas to change the request. The option applies on the main
thread and in the worker. `client.stats().lowLatencyCanvas` reports whether the browser granted
the setting for the stream canvas and is `false` before the context exists.
On a granted canvas, supported cores upload each changed item texture once per frame so queued
draws can keep reading the previous texture storage.

With a granted low-latency canvas, the client draws on every presenting callback by default
(`lowLatencyGate: false`). Set `lowLatencyGate: true` or call `client.setLowLatencyGate?.(true)`
to opt into checking the GPU fence from two draws ago before drawing again. An unfinished draw
can defer presentation for up to four consecutive frame callbacks while the client continues
processing transactions. `client.stats().lowLatencyGateSkips` counts callbacks skipped by the
gate. The setter takes effect without reconnecting.

If you enable the gate, you can call `client.noteLocalInput?.()` for each local pointer, keyboard
or gamepad event you send to the host. The GPU gate lets frames through for 300 ms after the
latest call so the host's response can draw promptly. `client.stats().lowLatencyGateInputBypasses`
counts callbacks that would otherwise have been skipped.

With the low-latency canvas granted, the client fences every draw in either gate setting.
`client.stats().lowLatencyFenceLag` gives the p50, p95 and maximum number of frame callbacks
from a draw to the first callback that observes its fence signalled. `n` counts observed signals
among the latest 120 draws. All four values start at zero. The client tracks up to four outstanding
fences and evicts the oldest at capacity. `client.stats().lowLatencyFenceDropped` counts these
evictions across connections.

On a normal WebGL2 canvas, set `measureGpuLag: true` to collect the same fence stats while drawing
through pending fences. The option defaults to `false` and works on the main thread and in the worker.

`clientTweens: true` opts into local playback of announced Godot tweens, including material
parameters.
`loadingPlaceholder: "none"` omits draws whose CanvasTexture diffuse or named material sampler
has a pending image payload, until that payload arrives. The default, `"white"`, preserves the
white texture fallback; direct image draws already skip missing payloads. Unset sampler hints,
freed or unset diffuse textures, and untextured primitives keep their usual appearance. This
option is client-local and requires no host grant or protocol change.

`loadingPlaceholder: "preview"` requests loading previews from the host. The session grant must
match the request. Pending plain images, CanvasTexture diffuse textures and named material
samplers draw their loading preview with linear filtering, or stay omitted until a preview or
full payload arrives. Region and nine-patch draws prefer an exact region preview, then the page
preview. `loadingPreview: { page: 64, region: 32 }` sets the requested maximum sides in pixels
using the default sizes. `page` accepts 16, 32 or 64, and `region`
accepts 0, 16 or 32. Region 0 requests page previews only. Full pixels replace previews, and static
subtree caches keep waiting for full pixels.

## Receiver in a worker

The default entry point, `createRenderStreamClient`, runs the receiver on the main thread. To opt
in, use `createRenderStreamWorkerClient` from `@scenewire/render-stream-client/worker`. It returns
a client synchronously and defaults `receiverThread` to `"worker"`. Select `receiverThread: "main"`
to use the same client interface with the main-thread receiver.

Define `setup(init)` in a module that can run in either scope. It returns `{ extensions }`, with
optional `pointerTargets` configuration for synchronous pointer target resolution. The same
function runs in the worker after it receives the canvas, or on the main thread when you select
`"main"` or the client falls back. In `"main"` mode, supplying `extensions` directly bypasses
`setup`. Pass structured-cloneable data as `init`.

```ts
// receiver-setup.ts
import type { RenderStreamWorkerSetup } from "@scenewire/render-stream-client/worker-entry";

export const setup: RenderStreamWorkerSetup<{ publishFrameSeq: boolean }> = (
  init,
) => ({
  extensions: init.publishFrameSeq
    ? [{ id: "frame-seq", publish: (frame) => frame.seq }]
    : [],
});
```

In your dedicated worker module, call `startRenderStreamWorker(setup)` once. The helper handles
startup, canvas adoption and the receiver lifecycle.

Extensions that run in the worker can import helpers such as `queryEpoch` and `queryItemRows`
from `@scenewire/render-stream-client/extensions`. That subpath carries no DOM or client code.

```ts
// stream-worker.ts
import { startRenderStreamWorker } from "@scenewire/render-stream-client/worker-entry";
import { setup } from "./receiver-setup";

startRenderStreamWorker(setup);
```

Use a lazy `import()` behind your application's opt-in so the default bundle carries no receiver
worker code. Keep the literal `new Worker(new URL(..., import.meta.url), { type: "module" })`
inside the factory so bundlers such as Vite can find the worker entry. The factory lets the
client create the worker at `connect()` after checking for browser support.

```ts
// receiver.ts
import { createRenderStreamClient } from "@scenewire/render-stream-client";
import type { RenderStreamClientOptions } from "@scenewire/render-stream-client";

export async function mountReceiver(
  options: Pick<RenderStreamClientOptions, "canvas" | "core" | "endpoint">,
  useWorker: boolean,
) {
  if (!useWorker) {
    const client = createRenderStreamClient(options);
    client.connect();
    return client;
  }

  const { createRenderStreamWorkerClient } =
    await import("@scenewire/render-stream-client/worker");
  const { setup } = await import("./receiver-setup");
  const client = createRenderStreamWorkerClient({
    ...options,
    receiverThread: "worker",
    worker: () =>
      new Worker(new URL("./stream-worker.ts", import.meta.url), {
        type: "module",
      }),
    setup,
    init: { publishFrameSeq: true },
  });
  client.connect();
  return client;
}
```

Worker mode throws `TypeError` if you supply a `transport` function, `extensions`, `recorder` or
`resourceMemory`. Declare extensions through `setup` and select the main thread for a custom
transport, a recorder or a resource memory.

### Extension data on the main thread

`SplitExtension` is available from both worker subpaths. The existing extension hooks run where
the receiver draws. Three optional hooks let the page exchange data with the extension.

- `publish(frame)` runs after a draw. Return a structured-cloneable value or `undefined` to keep
  the previous value. On the main thread, `client.published(id)` returns `undefined` until a
  value arrives. `client.onPublished(listener)` calls the listener with the extension id when a
  value arrives and returns an unsubscribe function.
- `annotateHit(item, query, frame)` supplies a structured-cloneable value for a pick candidate.
  Return `null` to omit it. Read it synchronously with `client.hitAnnotation(id, item)`, which
  returns `null` when there is no annotation. The worker refreshes annotations on the first draw
  of a connection, on a change to the pick snapshot (the candidates' drawn geometry and hit
  filtering) or a candidate's ancestor chain, and on the next draw after an item metadata
  batch, item removal, or control message delivered to an extension. The built-in
  pointer-target annotation also triggers a refresh when its target's transform changes.
  Annotations should depend only on these inputs and on extension state changed by `onControl`
  or the item hooks. An annotation based on another query answer, such as another item's
  transform or rect or a subtree rect, can stay stale until one of these inputs changes.
  Worker picking is on by default and can be disabled with `hits: false`.
- `onControl(message)` receives the structured-cloneable message sent by
  `client.control(id, message)`. Call `session.requestRedraw()` from the extension if the message
  changes what it draws.

In worker mode, synchronous hit answers come from the latest draw snapshot the page has received.
`client.published(id)` keeps the latest value the extension supplied in the current connection,
which can come from an earlier draw. A control message can change a later draw. With the
main-thread receiver, `hitAnnotation` queries the live receiver on demand and `control` calls
the hook directly.

### Startup and canvas ownership

`client.receiverThread()` reports `"pending"` during worker startup, `"worker"` once the canvas
transfers off the page, or `"main"` once the main-thread receiver is created. If worker startup
fails before the transfer, the client tries the main thread on the same canvas.
`client.fallbackReason()` names the reason for the attempt or returns `null` if there was no fallback.

If fallback throws before creating the main-thread receiver, for example if `setup` throws,
`receiverThread()` stays `"pending"` and `fallbackReason()` still names the attempted fallback.
Watch `onStatus` for the terminal `failed` status with reason `receiver-worker`.

| Fallback reason       | When it applies                                                                  |
| --------------------- | -------------------------------------------------------------------------------- |
| `no-offscreen`        | Creation detects missing `Worker`, `OffscreenCanvas` or canvas transfer support. |
| `worker-start`        | The factory or startup message fails, or the worker errors before it is ready.   |
| `worker-timeout`      | The worker does not become ready before the startup deadline.                    |
| `worker-core-load`    | The worker cannot load the receiver core.                                        |
| `worker-no-raf`       | `requestAnimationFrame` is unavailable in the worker.                            |
| `no-offscreen-webgl2` | The worker cannot create a WebGL2 context on a probe `OffscreenCanvas`.          |
| `transfer-failed`     | `canvas.transferControlToOffscreen()` throws.                                    |

After `transferControlToOffscreen()` succeeds, the worker owns the backing size and fallback ends.
Use CSS for page layout and never write `canvas.width` or `canvas.height` after transfer. A fatal
worker error at that point reports a failed status with reason `receiver-worker`. Create a new
client with a fresh canvas to recover.

Enabling the latency probe with `?latProbe=1` requires a probe-enabled WASM build. In worker
mode, marks such as `lat:f<N>:s` and `lat:f<N>:e` are emitted on the worker thread. Inspect them
in a trace that includes the worker thread.

## Pacing

`pacing` selects credit settings and, for `saver`, client presentation slots. With `pacing`
omitted, you can set `creditWindow` directly to an integer from 1 through 8. The default window
is 8 and the default credit stage is `applied`.

| Preset                    | Credit request        |
| ------------------------- | --------------------- |
| `fidelity` (default)      | `applied`, window 8   |
| `saver`                   | `applied`, window 8   |
| `balanced` trial          | `submitted`, window 3 |
| `balanced` after fallback | `applied`, window 8   |

Choose `balanced` for short round trips, such as the same machine or a LAN: it can save sends
while keeping draws and content age about unchanged. At `submitted`, the client returns credit
for every transaction folded into a draw, so window N allows at most N transactions sent and not
yet drawn. On slower networks that bound costs draws; balanced detects starvation and falls back
to fidelity by itself, so the first few seconds of such a connection draw fewer frames until the
trial trips. A host that publishes faster than the viewer's display makes content fresher only
under fidelity: with balanced's bound on undrawn transactions, the extra host frames are not drawn
sooner. The host grants a window up to the requested size when it receives the hello.

```ts
const client = createRenderStreamClient({
  canvas,
  core,
  endpoint,
  pacing: "balanced",
});
client.connect();
// Later, change the preset (created clients always have this optional interface method).
client.setPacing?.("fidelity");
```

`pacing` owns both knobs: combining it with an explicit `creditWindow` or `creditStage` throws
`TypeError`, as does any preset other than `fidelity`, `balanced` or `saver`. An explicit knob at creation
also prevents `setPacing`. A client created with neither knob may adopt a preset later, even if
it was created without `pacing`.

### Saver

Choose `saver` for battery- or heat-limited viewers on weaker devices that cannot hold the display
rate steadily. It presents on a fixed display divisor, typically halving or thirding draws with
headroom, at a small content-age cost. It keeps fidelity's applied credit and window; sends and
bandwidth are unchanged because the host is not told. Transactions arriving between presentation
slots fold into the next draw. Saver runs no starvation trial. For slower networks, choose fidelity
when keeping content fresh matters more than cutting viewer draw work.

Saver first measures the idle display grid, then presents every callback while measuring callback
capacity for three seconds starting two seconds after the first draw. It chooses the smallest
integer divisor `k >= 2` whose rate fits within 85% of that capacity. It continuously refits the
display grid, excludes callback stalls over 100 ms, and lowers the presentation rate if missed slots
persist. After a clean interval it may try the next faster divisor, reverting if it cannot hold it.
An eligible callback with nothing new to draw is stale; an eligible slot with no callback is missed.

A new connection, becoming visible again, context restore, and `setPacing` reset saver measurement.
Selecting saver again also resets it. `frameCap: "automatic"` is allowed: when engaged, the cap
skips every other saver slot. Client tweens and payload revisits can still force a presentation.

### Balanced trial and runtime changes

The trial runs while balanced has not fallen back and the connection uses `submitted`, at any
session grant. It samples only after the connection's first drawn frame (`streaming`,
`firstFrame: true`). A cycle opens when a draw returns submitted credit for at least one
transaction, and closes when the next transaction arrives. It is starved if a frame callback that
began while the cycle was open presents with a usable context: a presentation opportunity found
nothing new after credit returned. This definition also applies with several transactions in
flight. The callback that opened the cycle does not count; callbacks skipped by `frameCap` do
not count either.

A cycle is skipped entirely if at any point while open a pending transaction waits on payloads,
any deferred payload remains, or the fetcher is busy, even if that work finishes before the next
transaction arrives. Start-up and payload fetches are not credit round-trip starvation; at long
RTT, steady streaming still fills the ring with starved cycles. The tracker keeps the last
`PACING_TRIAL_CYCLES` (32) completed, unskipped cycles and trips only when all 32 samples are
present and their starved share is greater than `PACING_TRIP_SHARE` (0.5): 17/32 trips, 16/32 does
not. These constants are defined in `src/pacing.ts`.

Idle content is one long cycle, hence one sample: a static stretch barely moves the share. The
sample ring and open cycle reset for each connection/session.

On fallback the client closes with code 1000 and reason `"pacing fallback"`, then opens a new
connection with the fidelity hello, retaining its wasm core and payload store. The fallback is
sticky across later reconnects and backoff retries. `setPacing(preset)` resets it, including when
selecting `balanced` again; `setEndpoint` with a different endpoint also resets it.

`setPacing` quietly reconnects while connecting or streaming only if the resolved hello changes
(close code 1000, reason `"pacing changed"`). Otherwise credit settings take effect on the next
connection, while saver presentation changes immediately. Selecting the same preset and hello is a
no-op unless resetting a fallback or saver measurement; after
disposal every call is a no-op. A quiet reconnect emits no `connecting` status. The new session
emits `streaming` with `firstFrame: false`, then its first drawn transaction emits it with
`firstFrame: true`, once each per connection. Real failures retain the existing retry/backoff
behaviour. The method is optional on `RenderStreamClient` so consumer test doubles remain valid;
created clients always provide it. `RenderStreamPacing` is exported from the package entry point.

### Pacing stats

`stats()` sets these fields before disposal. They are optional on `RenderStreamStats` for
compatibility with consumer stats literals, like the frame-cap fields.

| Field                 | Meaning                                                                                                                                                                                        |
| --------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `pacing`              | Selected preset, or `null` when no preset has been selected.                                                                                                                                   |
| `pacingFallback`      | Whether balanced has fallen back to fidelity.                                                                                                                                                  |
| `creditStage`         | Current connection's resolved hello stage, or the next connection's before connecting.                                                                                                         |
| `creditWindowGranted` | Session's granted window; `null` before a session.                                                                                                                                             |
| `starvedCycleShare`   | Starved samples / samples in the last 32 eligible completed cycles (after the first drawn frame, excluding payload work) during balanced's trial; `null` before a sample or outside the trial. |
| `draws`               | Presented stream draws over all connections, including revisits and restored redraws; uses the loop's `drawSerial` counter.                                                                    |

Saver also sets the following fields. Each is `null` outside saver; rate and slot fields remain
`null` until there is a measurement or an eligible slot.

| Field                  | Meaning                                                                                               |
| ---------------------- | ----------------------------------------------------------------------------------------------------- |
| `saverDivisor`         | Display divisor `k`; 1 while measuring uncapped capacity.                                             |
| `saverDisplayHz`       | Measured display rate in Hz.                                                                          |
| `saverCapacityHz`      | Callback capacity in Hz from the uncapped measurement window.                                         |
| `saverMissedSlotShare` | Eligible slots without a callback / eligible slots over the last two seconds, excluding stalls.       |
| `saverStaleSlotShare`  | Eligible callback slots without a fresh transaction drawn / eligible slots over the last two seconds. |

## Rigid3D world

`rigid3d: 3` receives the experimental [rigid3d version 3 world](../../render-stream/protocol/render-stream.md#version-3)
and draws it behind the 2D canvas. It needs a core built with `scripts/build-web.sh --world3d`; the
default core refuses it. `rigid3dOptions` fills in the fixed profile and throws an error that names
any option in conflict with it:

```ts
import { rigid3dOptions } from "@scenewire/render-stream-client/world3d";

const client = createRenderStreamClient({
  ...options,
  ...rigid3dOptions(options),
});
```

The same options work with `createRenderStreamWorkerClient`. The canvas must be 640 × 360 CSS pixels
at a device pixel ratio of 1, and extensions cannot request item metadata. `setDamageRedraw(true)`,
a `setBackingScale` other than 1 and `setPacing` throw.

## Extension clip outsets

`overrides.set(id, { clipOutset: [left, top, right, bottom] })` widens the clip that
this item imposes on its children. The four edges are nonnegative presentation pixels,
applied to the transformed clip box before intersecting it with the ancestor clip.
Set the override on the item with `clip_contents`; it has no effect on a non-clipping
item. Omitted or zero edges preserve the existing clip.

`set` replaces the entire override, so include any transform, modulate, visibility or
freeze values you want to keep. Transform helpers and `freeze` preserve `clipOutset`;
`get` returns all four edges. Rebuild the wasm core and glue together with the client:
the client-side override row now has 16 floats. The stream wire format is unchanged.

## Transparent clear

`transparentClear: true` clears the stream canvas to alpha 0, allowing the page to composite an
underlay beneath it. Set it when creating the client. The default is `false`, which keeps the
host's clear colour and blending unchanged. The executor uses an alpha-enabled, premultiplied
WebGL2 context and an RGBA8 root target for 8-bit alpha coverage. Only the root canvas changes; non-root viewport surfaces keep their host clears.
The option does not change the wire or require a host restart.

## Static background

The background draws live by default. Pass `staticBackground: true` to
`createRenderStreamClient` or `createRenderStreamWorkerClient` to hold it on this device.
To start live and allow switching later, pass `staticBackground: false`.
Both values request the `scenewire_background_root` group in the connection hello. Omitting
the option leaves the feature off and makes `client.setStaticBackground(on)` a no-op.
An older Wasm core without this feature refuses to start with either value. Update the core
with the client or omit the option.

The host marks the background's root `CanvasItem` with that Godot group and grants `groups`
in `GRC_ITEM_META`. Call `client.setStaticBackground(true)` to hold the subtree as a single
texture. Animations, shader effects and particles inside it stand still regardless of
`staticShaders` and `staticParticles`. Everything outside keeps its own settings. Call
`client.setStaticBackground(false)` to resume live drawing from current scene state. The
method is optional on the `RenderStreamClient` interface for test doubles.

The receiver refreshes the picture when the subtree structure, inherited drawing state,
target or resource availability changes. If the target stays the same and the subtree
remains eligible, the last complete picture stays visible while the replacement waits
for resources or shader programs. The subtree must draw first after the clear, with
nothing interleaved. Drawing stays live if a screen read depends on pixels across that
boundary, a canvas group encloses the subtree, refreshes are too frequent or the texture
exceeds size or memory limits.
`MovementReceiver` works alongside this option. While it overrides an item in the subtree,
the background draws live.

Check `client.stats().staticCache`. An empty `background.markedRoots` means the host granted
no matching group or supplied no marked root. The `roots` entries report `pending`, `baked`
or `live`, with a fallback `reason` when available.

## Particle process shaders

The client runs custom particle process shaders on WebGL2. Emitters sharing a code hash
share a program. Simulation starts once the program links and its textures are ready.
A withheld or refused shader leaves the emitter undrawn. Particle evidence records the
reason once per code hash, or by shader ID when playback omits the hash.

During preprocessing and process requests, emitters take turns using a shared budget of
200,000 particle updates per frame. An emitter larger than the budget can run one pass
when it goes first. Ordinary simulation steps run in full. Godot's built-in process
materials continue to use the CPU simulation.

## Static GPU particles

`staticParticles: true` warms each GPU emitter to a representative frame, uploads it once, and
holds it until a restart or reconfiguration. Per-frame emission transforms and velocities update
future spawn inputs without warming or uploading the held frame. The default is `false`. CPU
particles remain live.
The warm uses the authored preprocess, capped at twice the lifetime; without preprocess it uses
0.4 lifetimes for a one-shot and one lifetime for a repeating emitter. Long warms use the normal
paced settling slices and draw nothing until ready.

`client.setStaticParticles(on)` switches at runtime: enabling warms current emitters, and disabling
starts fresh live simulations. A created client always has this method; it is optional on the
`RenderStreamClient` interface for consumer test doubles. Frozen emitters do not schedule further
simulation or redraws. A one-shot retires after `lifetime * (2 - explosiveness)` seconds from first
sight emitting, checked on the next apply or presentation. If nothing else redraws, retirement can
appear late; there is no expiry timer. The host and wire are unchanged.

## Cover depth tiles

`coverTiles` defaults to `true`. Use `coverTiles: false` at creation or
`client.setCoverTiles(false)` at runtime in scenes where depth tiles save little fill.
Enable them again with `client.setCoverTiles(true)`. The setting survives reconnects
and protocol rebuilds; it changes only work skipped under later opaque draws, so pixels
stay the same. Runtime changes wake the client and settle before the next draw.
The setter is optional on `RenderStreamClient` for existing test doubles.

## Canvas backing scale

`backingScale` defaults to `1`. Choose any finite value in `(0, 1]` at creation, or
call `client.setBackingScale(0.5)` at runtime. The backing width and height are the
presentation dimensions multiplied by the scale, floored and clamped to at least one pixel;
they are independent of CSS size and device pixel ratio. Pointer picking and query rectangles
continue to use presentation pixels. Retained movement supports backing scales throughout a
session, with poses, picks and bounds in presentation pixels. The browser fits the actual
backing-sized picture into the canvas CSS box. With `object-fit: none` or `scale-down`, a lower
scale can therefore display a smaller picture; pointer mapping and overlay rectangles follow
that displayed picture.

Reducing the scale softens text and UI. Fill-proportional GPU time scales with the square of
the scale (`s²`); other work does not necessarily scale with it. A runtime change causes one
full redraw. It preserves retained scene and resource state, including viewport surfaces and
frozen subtrees. The setting survives reconnects and protocol rebuilds.

`client.getBackingScale()` returns `{ scale, backingWidth, backingHeight, presentationWidth, presentationHeight }`,
or `null` before the core exists. Dimensions are zero until a session is adopted. Both methods
are optional on `RenderStreamClient` for existing test doubles. The hello's backing dimensions
are the canvas size at connect time; later scale changes do not update that hello.

When the page turns the canvas with CSS, call `client.setPictureTurn?.(quarterTurns)`
with `0`, `1`, `2` or `3` clockwise quarter turns (`1` means `rotate(90deg)`, the
default is `0`). The method can be called before `connect()` and whenever the turn
changes. It maps page points and overlay rectangles through the declared turn and
reports the scaled CSS size in the picture's orientation in the next hello. The
page applies the CSS transform itself. The backing size and rendering are independent
of the turn. Invalid values throw `TypeError`.

## Static shaders

`staticShaders: true` pins every material shader's `TIME` to the first carried shader time applied
while enabled, rounded to float32. It defaults to `false`. Transactions without a TIME reader keep
0.0 and do not capture a pin. Particle simulation continues to use the carried host clock.

`client.setStaticShaders(on)` switches at runtime and re-applies within the next frame callback, after
any transaction already applied has been drawn, without waiting for a host transaction. Disabling resumes the carried time; enabling again captures a fresh
pin. The pin survives a coding resync within one wasm core; a new core may capture a fresh value.
The setter is optional on `RenderStreamClient` for test doubles; created clients always have it.
Older wasm glue without this optional export ignores the option. The host and wire are unchanged.

## Idle frame cap

`frameCap` trades ambient smoothness for battery and heat over long sessions on a GPU-bound device:
presenting half the frames halves the fill. Change it at runtime with
`client.setFrameCap(mode, bounds?)` (`setFrameCap` and `wake` are optional on the `RenderStreamClient` type, so test doubles need not
implement them; a created client always has both).

| Value           | Behaviour                                                                                                                                                                                                                                                      |
| --------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `off` (default) | Every frame callback presents. Nothing is measured.                                                                                                                                                                                                            |
| `automatic`     | After `FRAME_CAP_QUIET_MS` (1.5 s) with no input and only ambient motion, the client presents every other frame callback (30 fps on a 60 Hz panel). The first frame callback after an input or a real change presents again, and the quiet period starts over. |

- **Ambient motion** is judged per transaction from how far changed visible content moved on screen
  and how much its colours stepped, not from damage area. Scene content (items, canvases, an
  emitter's transform) and animation content (the host's per-frame animation systems: skeletal
  bodies, CPU particle instances, a looping flipbook) have separate bounds, set with the
  `frameCapBounds` option or `setFrameCap(mode, bounds)`; a field left out takes its default:

  | Bound                | Default                                    | Counts as ambient                                                   |
  | -------------------- | ------------------------------------------ | ------------------------------------------------------------------- |
  | `motionPx`           | `IDLE_MOTION_MAX_PX`, 1 px                 | a background drifting by a fraction of a pixel                      |
  | `colorStep`          | `IDLE_COLOR_STEP_MAX`, 8/255               | a glow pulse whose swing takes half a second or more                |
  | `animationPx`        | `IDLE_ANIMATION_MAX_PX`, 128 px            | an idle skeleton and background layers sweeping, motes drifting     |
  | `animationColorStep` | `IDLE_ANIMATION_COLOR_STEP_MAX`, unbounded | slot colours cycling and flashing (set a step to make flashes wake) |

  All are per transaction (presentation px; colour channels 0..1). Only what is shown counts: a
  part or particle off screen, or faint (at most 4/255 of it reaches a pixel), on both sides of a
  transaction moves invisibly. Shaders driven by time and a GPU emitter's own simulation are
  ambient too.

- **A real change** wakes the cap: an item added, removed, reordered, shown or hidden, a change of
  content (new text, a sprite frame, another shape), material, clip or resource, an emitter
  restarted, toggled or reconfigured (amount, lifetime, process material, ...), a multimesh
  reallocated, a flipbook frame not shown before, motion or a colour step past the thresholds, a
  payload that arrives late, a resync or a new session.
- **Input** wakes the cap: a pointer, touch, key or wheel event anywhere in the canvas's document.
  A consumer with its own input layer, or a gamepad, calls `client.wake()` for each input.
- **The stream is unaffected.** Every transaction is still received, applied and acked as it
  arrives, and fetches, holds and revisits run as before, so the host keeps its rate. A transaction
  first shown by a later frame is acked `submitted` with that frame. With
  `creditStage: "submitted"` and credit window 1 the host is paced by the presented frames, as it
  always is at that stage.
- A core built without the motion measure never engages the cap.

`stats()` reports `frameCap`, `frameCapEngaged` (capped right now), `cappedFrames` (frame callbacks
while engaged), `skippedFrames` (those that presented nothing) and `frameCapWake`, what last woke
the cap or kept it awake (`input`, `session`, `payload`, `motion`, `colour`, `resource`, ...): when
the cap never engages on a scene that looks idle, it names what the scene keeps changing.
Under saver, `cappedFrames` and `skippedFrames` count saver-eligible slots rather than all callbacks.

## Viewport surfaces

For a host running with `GRC_STREAM_VERSION=24`, set `protocol: 24` on the endpoint. The client
offers `render-stream.24`. The stream carries the host's non-root viewports, such as an embedded
window or a `SubViewport` shown through a `ViewportTexture` or `SubViewportContainer`. The client
draws each into its own surface.

| Option          | Default | Effect                                                                                                                                                                                                  |
| --------------- | ------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `viewports`     | `true`  | With `false`, the client still applies the viewport table, draws viewport textures as transparent, and counts the affected surfaces in `stats().surfacesSkipped`.                                       |
| `resourceHints` | `false` | Enables the hint table, idle prefetch and hint stats. `"integrator"` prefetches only integrator hints after the first applied picture. The host's `GRC_RESOURCE_HINTS` controls whether it sends hints. |

The host's own switch is `GRC_VIEWPORTS=on|off` (default on), documented with the other `GRC_*`
variables in `render-stream/protocol/streaming-host.md`. `stats()` reports
`surfacesRendered`, `surfacesSkipped`, `surfacesUnchanged`, `surfacesAllocated` and `surfacePixels`
(the last apply's; all 0 on a stream with no viewport surface). Items inside a surface are not
pickable on the client (`pick_tree` stays root-only).

## ASTC textures

`directAstc` (default `true`) offers ASTC 4x4 textures encoded by the host. The client offers them
only when the canvas's context lists the ASTC extension and a one-block test upload before the hello
succeeds. They need no transcoder worker. While the host prepares a texture, the client draws it as
one still loading, or keeps the copy it already has, and does not fetch the uncompressed one.
Transactions do not wait for it.

The offer states the context's `MAX_TEXTURE_SIZE`. A texture over it is drawn from a copy the host
reduces to 4096 pixels on its longest side, or from the uncompressed one if the limit is lower.

After the first frame that uploads ASTC, the client reads the context's error state once. If the
context rejected an upload, the client stops using ASTC, fetches another encoding for the affected
textures and leaves ASTC out of later hellos. A restored context repeats both checks.

`directAstc: false` keeps the offer to the game's own compressed blocks and uncompressed textures,
plus UASTC with `textureTranscoder`.

## Resource hint prefetch

With `resourceHints: true`, the client keeps the host's hints in `hints()` and fetches their payloads
while idle: no demand GET is queued or in flight, and no accepted transaction is waiting on
payloads. Hints start in ascending `priority`, then arrival order. Demand GETs take priority; demand
for a hash already being prefetched joins that GET.

With `resourceHints: "integrator"`, the table and stats cover all hints, while idle prefetch
selects only hints of cause `integrator` and waits for the first applied picture on each connection.
A hint GET is attempted once per connection, including when demand joins it. If it fails,
joined demand starts a fresh GET with its normal retries. Later GETs for a hash whose hint
failed bypass stored bodies for the client's lifetime, including reconnects. An unjoined body
with a decoded length different from its announced size is discarded and disables further
prefetch for that connection.

| Option                | Default             | Effect                                                                                                                                             |
| --------------------- | ------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------- |
| `prefetchMaxInFlight` | `2`                 | Maximum concurrent hint GETs, capped at 3 to leave one of the four GET slots for demand. `0` disables prefetch.                                    |
| `prefetchBudgetBytes` | `67108864` (64 MiB) | Per-connection payload byte budget for completed and in-flight hint GETs. A hint starts only if its selected payload fits in the remaining budget. |

Prefetch uses the same encoding and variant selection as demand. Payloads are verified and staged
in wasm memory, so a later transaction can use them without another GET; GPU upload waits until
first draw. An older core without hint selection keeps the table but does not prefetch. An unhint
prevents a new hint GET; one already in flight may finish and keep its bytes. Connection end clears
the scheduler and its byte budget. With `resourceHints: false` (the default), no hint GETs run and
hint stats are absent.

### Hint stats

On a `resourceHints` client, `stats()` includes these fields. Counters accumulate across connections;
`hintsPending` counts current entries.

| Field                                           | Meaning                                                                                                            |
| ----------------------------------------------- | ------------------------------------------------------------------------------------------------------------------ |
| `hintsReceived`, `unhintsReceived`              | Hint and unhint records received.                                                                                  |
| `hintsPending`                                  | Hints whose payload is neither held nor already referenced by an accepted transaction.                             |
| `hintsReferenced`, `hintsLate`, `hintsDropped`  | Hints first referenced after arrival, hints arriving after a reference, and hints dropped by the table's bound.    |
| `hintLeadMsMin`, `hintLeadMsMax`, `hintLeadLog` | Shortest and longest hint-to-first-reference lead in ms (`null` before a reference), and the recent reference log. |
| `hintsPrefetched`                               | Hint GETs successfully verified and staged.                                                                        |
| `hintPrefetchBytes`                             | Payload bytes successfully prefetched, in bytes.                                                                   |
| `hintPrefetchFailed`                            | Hint payloads whose fetching (after retries) or verification failed.                                               |
| `getRetries`                                    | Additional fast GET attempts after temporary failures, for demand and hints.                                       |

## Keeping resource files for the next receiver

A page that replaces its receiver, for example when a phone turns, can keep the resource files in
memory instead of asking the browser for them again. Make one `ResourceMemory` and give it to each
receiver in turn:

```ts
import {
  createRenderStreamClient,
  ResourceMemory,
} from "@scenewire/render-stream-client";

const resourceMemory = new ResourceMemory({ maxBytes: 128 << 20 });
let receiver = createRenderStreamClient({
  canvas,
  core,
  endpoint,
  resourceMemory,
});
// Later:
receiver.dispose();
receiver = createRenderStreamClient({
  canvas: nextCanvas,
  core,
  endpoint,
  resourceMemory,
});
```

- **What it holds.** Whole resource files under their SHA-256, at most `maxBytes` in all. `bytes`
  is what it holds now. Over the limit, the least recently used files go. A file larger than the
  limit is not kept.
- **What goes in.** A file the receiver fetched and accepted after its content was checked against
  its hash. A refused, partial or aborted file, and any answer but 200, is not kept.
- **A held file** is not requested and waits for no request slot. It is staged, decoded and
  uploaded as a downloaded file is, in the same order. A held file that a receiver refuses is
  dropped, so the next receiver asks the host for it.
- **`clear()`** frees every file at once. A running receiver carries on, asks the host for what it
  needs next and may keep it again.
- **Hashing.** Held files staged as they arrive are not hashed again. A KTX2 file that is
  transcoded, and every held file while a `recorder` is set, is hashed once more in wasm.
- **Copies.** A file fetched by the HTTP workers is kept without a copy. A body streamed on the
  main thread is copied once. There, one whose length differs from its `Content-Length` (behind a
  compressing proxy) is not kept.
- **Both carriers** use it: WebSocket and WebTransport. The WebTransport carrier also keeps its own
  cache of up to 64 MiB for each receiver, a second copy while that receiver lives. Sound samples
  are not kept.
- **Main thread only.** The worker receiver refuses the option.

`stats()` counts the files served from it, over every connection, as `resourceMemoryHits` and
`resourceMemoryHitBytes`. Both are present once a receiver with a memory has connected.

## Payloads that arrive late or not at all

`fetchInWorker` defaults to `true`: WebSocket resource GETs run in a small pool of dedicated
workers per transport, one per wire slot, created on first demand. Each worker hashes the body
it fetched (a native SHA-256 when the page has `crypto.subtle`, otherwise an incremental one as
chunks arrive) and transfers it with its digest; staging accepts that digest only for the hash it
requested and skips the wasm hash, so the main thread only copies the bytes. Download slots refill
on completion without waiting for a frame. Set `fetchInWorker: false` to use main-thread fetching;
unavailable worker APIs or a worker that fails before it starts also select that fallback for the
transport's lifetime, with one warning. A worker that fails later is retired alone, and only its
request falls back. WebTransport keeps its own resource path. Demand and
prefetch share four wire slots. A new GET starts only with a free wire slot and less than
64 MiB buffered for staging, with no body count limit; requests already in flight may finish
above that byte threshold, and a single oversized body can drain without blocking the queue.
Bodies that stop being wanted while waiting are released without staging. Ready demand bodies
stage in request issue order before advisory bodies, without waiting for outstanding GETs.

Textures, meshes and shader code are content-addressed payloads, fetched over HTTP when a
transaction needs one the client does not hold. Up to four GETs run at once, and every body is
verified (SHA-256) and decoded before use.

- **Loading.** By default (`resourceHoldMs: 0`) a transaction never waits for a payload. What draws
  a missing payload is left out and everything else is drawn, the way a web page shows text before
  its images. Each payload pops in on the first frame after it arrives, with no transaction needed.
  An image that changes in place, with the same size and format, is drawn with its old content until
  the new content arrives. Nothing else is drawn from an older payload.
- **Shader code** follows the same rule. A material whose code has not arrived draws nothing of its
  own, and neither does anything that inherits that material. Items with their own material, child
  transforms, clipping and input are unaffected. When the code arrives it is compiled before the
  draw that uses it. A shader the client cannot compile is a different case: it draws without its
  material, as Godot draws a shaderless one.
- **Particles.** An emitter whose process material depends on code that has not arrived is
  suspended, so its old output is not drawn. It restarts from a fresh simulation once the code
  arrives. Other emitters keep running.
- **Unavailable payloads.** The client never gives up the stream over a payload the host cannot
  serve. A GET that ends in one of these outcomes settles on its own:
  - `missing`: 404 or 410.
  - `temporary`: 408, 429, a 5xx status, a network error, or no progress for `fetchTimeoutMs`.

  The other GETs keep going. `temporary` failures get three fast retries after delays of 250, 500
  and 1000 ms on the loop clock. After those attempts a named demand is reported as unavailable
  and keeps retrying after 2 s, then every 4 s, with a little jitter. Due retries resume on the
  next frame callback after a page has paused. Textures, meshes and shaders (including due retries) precede
  opacity proofs in the demand queue. Proofs precede advisory prefetch. Prefetch retries remain
  limited to three additional attempts and obey the idle, hint and priority rules above.

  A temporarily unavailable demand joins the drawing when it arrives and leaves the unavailable
  count. A `missing` result is final while the stream keeps naming it. A later transaction naming
  a payload again after one that did not, or a reconnect, fetches it afresh.

- **Obsolete payloads.** Once the stream no longer names a payload, its queued GET is dropped. A GET
  already in flight finishes, and its body is kept only if the stream names the payload again.
- **Fatal errors.** These still fail the stream with a `failed` status: a 401 or 403, any other
  status, a request that cannot be made, a body that fails verification or decoding, and protocol
  errors.
- **Context restore.** After a WebGL context restore, the client refetches any resident payload it
  no longer holds. One that cannot be fetched is dropped from the GPU, what drew it is left out, and
  the rest is redrawn. Temporarily unavailable payloads continue on the slow demand retry schedule
  while the accepted state names them.

### Diagnostics

`stats().resources` (`ResourceDiagnostics`) reports unavailable payloads. It never changes the
status.

| Field                           | Meaning                                                                                                                                                                                                                                                |
| ------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `unavailable`                   | Payloads unavailable now.                                                                                                                                                                                                                              |
| `found`, `missing`, `temporary` | Findings since the client started.                                                                                                                                                                                                                     |
| `recent`                        | The last `RESOURCE_LOG_MAX` findings, one per hash, each with its `hash`, `kind` (0 texture, 1 mesh, 2 shader, 3 KTX2, 4 opacity proof), `seq` (the transaction that first needed it), `reason`, HTTP `status`, `detail`, `restore`, `count` and `at`. |

The object stays the same until something changes, so polling it is cheap.

`stats().deferredPayloads` counts payloads still loading that the drawn frame went without.

## Shader readiness

`stats().programs` reports `defined`, `refused`, `library_reads`, and `identical_glsl`: distinct code hashes defined with byte-identical fragment and vertex GLSL to an earlier program, without deduplicating programs or comparing uniform defaults; counters reset when the wasm instance is replaced.

Live mode defines pending custom shaders in slices of 4 ms or three programs per call,
always attempting at least one. Shaders beyond the slice stay held: their materials' draws
are omitted until a later frame defines and links them. Held shaders progress even when
no transaction arrives. A reset clears the held list.

Program links settle only after their completion signal (or a signalled WebGL fence when
parallel shader compilation is unavailable). Each poll starts another settle only while
its 8 ms budget remains, always settling at least one ready program. A status read already
in progress can overrun the budget. Pending materials stay omitted; a failed link uses
the existing shaderless refusal behavior. File replay
defines every shader before its first apply. Older wasm builds without `hold_program` keep
unbudgeted definition.

### Draw batching

Omitting `drawBatching` preserves `canvas_items::batching::DEFAULT` in the Rust executor
(texture slots, mask `1`). Changing that single constant changes the default for direct
executors, clients and the options probe. With mask `1` the executor batches builtin draws
across up to four texture/sampler pairs; the pixels are the same as without it. `setDrawBatching(value)` changes it at runtime;
the next frame redraws the retained scene. `false` or mask `0` uses the original programs.

Numeric masks are unsigned 32-bit integers. Bit `1` enables texture slots; every other bit
is reserved and has no effect.
Slot programs link lazily; draws use the original single-texture path until both are
ready, and keep that path if linking fails. Older wasm glue without the setter ignores
the option. The setting persists across connection and protocol changes.
