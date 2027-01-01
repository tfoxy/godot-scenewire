# render-stream scripts

Build scripts, gate runners, checkers, the smoke tier and their self-tests. Every script documents
its own flags in its header comment; this page is the map and the conventions they share. Paths
below are relative to `render-stream/scripts/` unless they start at the repo root.

TypeScript entry points run through the repo's toolchain with the source condition:

```bash
mise exec -- pnpm exec tsx --conditions=development render-stream/scripts/<file>.ts ...
```

## Conventions every runner follows

- **Host engine.** Captures, fixtures and references run on the official Godot 4.5.1 Linux release
  template (`--binary`, default `~/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64`)
  with the committed calibration record (`--calibration`, normally
  `../calibration/godot-4.5.1-stable-linux-release.json`). Runners import fixtures with the
  4.5.1 editor selected by `mise exec -- godot`.
- **Native receiver.** [Install Godot 4.8](../README.md#prerequisites) alongside the host engine.
  [receiver-engine.sh](lib/receiver-engine.sh) prepares `receiver-engine.x86_64` in the receiver
  project. Live sessions and replays run this release template from that directory without
  `--path`. Imports and `--script` tests use the 4.8 editor with `--path`. A change in the editor
  hash triggers a fresh import.
  For paired comparisons, set `RS_RECEIVER_TEMPLATE` and `RS_RECEIVER_EDITOR` to absolute paths
  in a separate worktree for each receiver build. The runners record the overrides' hashes in
  `receiver-binary.json` and `receiver-editor.json` alongside the host's `binary.json`.
- **No desktop display.** Headless legs strip `DISPLAY` and `WAYLAND_DISPLAY`. Rendered legs
  (references, rendered receivers) share one private `gamescope --backend headless` per run
  (`lib/gamescope.sh`), never Xvfb and never a desktop window.
- **Clean environment per launch.** Every launch strips every inherited `GRC_*` and `RS_*` variable
  and passes only what its leg needs; each leg records it in `env.txt`.
- **Evidence goes to `--out`.** The default is `artifacts/render-stream/<gate>/<UTC>/` at the repo
  root, which is ignored; an explicit `--out` must be empty or absent. Nothing a run writes is
  committed.
- **An evidence volume is optional.** Without `--out`, the native runners and `validate-increment.sh` can
  write to another mounted volume and link the run from its default path. Set `GSW_EVIDENCE_ROOT=DIR`, or
  put `DIR` in `${XDG_CONFIG_HOME:-~/.config}/godot-scenewire/evidence-root`. A run that would hold an
  exclusive timing leg stays in the checkout, and so does all of gate 7. A run on the volume never starts a
  timing leg. The runner exits `2` before any leg if the volume is unmounted or has less than
  `GSW_EVIDENCE_MIN_FREE_GB` (default 3) free. An empty `GSW_EVIDENCE_ROOT` turns this off. See
  `lib/evidence-out.sh`.
- **Raw evidence is pruned once a run has passed.** Recordings, stores and `resources.jsonl` cost
  hundreds of MB a leg. `python3 lib/prune-run-evidence.py <run or parent dir>` removes them from
  passing runs, leaving result.json, reports, logs and shots and a `PRUNED.json` listing. Failing runs
  stay whole. `GSW_KEEP_EVIDENCE=1` or a `KEEP-EVIDENCE` file keeps a run you will rejudge or replay.
  Do not prune a native run that gate 7 will still replay as a source (`--source gate<N>=<dir>`).
- **Exit codes.** `0` when every check passes, `1` when a check fails, `2` for a usage error or a
  refused precondition (nothing run). `75` means a quiet-lock wait budget was exhausted:
  verdicts are incomplete; inspect `quiet.sh status` and rerun. `77` means the run needs quiet time the
  user has not approved: do not retry, ask (below).

## Measurement isolation: the quiet lock

`lib/quiet.sh` (TS twin `lib/quiet-lock.ts`) is one machine-wide lock, shared by every checkout on
the box, so timing measurements are not disturbed by other heavy work. Runners take it **per leg**,
never for a whole run.

- **Path**: `${XDG_RUNTIME_DIR:-/tmp}/godot-scene-web/quiet.lock`. `GSW_QUIET_LOCK` or
  `GSW_QUIET_DIR` override it. `RS_QUIET_LOCK_DIR=<temp dir>` gives a run a **private** lock: use it
  for tooling tests and synthetic runs, never for a gate run that shares the machine.
- **Exclusive** holds are for timing legs (rate, cadence, pacing and bench measurements): nothing
  else heavy runs meanwhile. A runner marks them with `LEGS_TIMING_GROUP` or `timing_leg`
  (`lib/legs.sh`).
- **Approval.** An exclusive hold stops every other agent, so where `rig` is installed the user approves
  each run first (`rig quiet --help`). Every exclusive hold goes through rig, which counts it. Without
  approval it fails at once with exit 77. A whole gate still runs its correctness legs, skips the timing
  groups, lists them in `<out>/quiet-not-run.txt` and ends INCOMPLETE, never as a pass. Asking for a timing
  group by name (`--legs g6c`, `g7-p`, `g7-bench`) is refused. Prefer skipping a timing leg the change
  cannot affect, or a measure that load does not move (counts, CPU time, paired A/B runs).
- **Paced but shared.** g1d, g2c-pins, g5f, g55f, g6l and g6s run at real pace but judge frames, pixels and
  sizes, so they hold the lock shared (`LEGS_SHARED_GROUPS`). If one fails under load, fix the leg or its
  check. Do not take the lock exclusive.
- **Shared** holds are for correctness legs, every build script and every checker. Shared holders
  run together but wait while a timing leg holds the lock or is waiting for it. A waiting exclusive
  acquirer leaves a marker, so a stream of shared holders cannot starve it.
- **Nesting** is a logged no-op: a process whose ancestor already holds the lock (a runner calling a
  build script) does not take it again. Never wrap a runner in `quiet.sh` or `flock`; its legs lock
  themselves.
- **Crashes** free the lock: a holder process owns each hold and exits when its owner dies.

```bash
# Heavy work outside a runner (a cargo build, a pnpm suite):
bash render-stream/scripts/lib/quiet.sh shared -- <command...>
# Exclusive, for a one-off measurement the user approved:
rig quiet run --approval ID -- bash render-stream/scripts/lib/quiet.sh exclusive [--label L] -- <command...>
# Holds nothing, runs niced (pure self-tests only):
bash render-stream/scripts/lib/quiet.sh light -- <command...>
# Current holders, waiters and share window:
bash render-stream/scripts/lib/quiet.sh status
```

Direct lock users can set `GSW_QUIET_WAIT_BUDGET_S` to bound waiting in seconds (unset or `0`
means unlimited). Set `GSW_QUIET_WAIT_LEDGER` to a writable file to share one cumulative budget
across acquisitions and child runners; without it each acquisition gets its own budget. A spent
budget creates `<ledger>.exhausted`, logs a `wait-budget` event, and exits **75** without running
the command (the TS twin also exits 75). Nested holds remain no-ops. Start a fresh ledger and
remove its `.exhausted` sentinel before a new direct run.

Tuning knobs (rarely needed): `GSW_QUIET_MARKER_MAX_S` (stale-marker age, default 3600),
`GSW_QUIET_SHARE_PCT` / `GSW_QUIET_SHARE_MAX_S` / `GSW_QUIET_SHARE_LINGER_S` (the share window after
an exclusive release, kept only while shared work waits on the lock itself), `GSW_QUIET_SCHED=v1` (the older admission order), and core pinning with
`RS_TIMING_CPUSET` / `RS_BACKGROUND_CPUSET` (off by default). Each run writes
`<out>/quiet-lock.jsonl` and `<out>/quiet-lock-summary.json`. Self-tests:
`test/self-test-quiet.sh` (private lock), `test/self-test-quiet-sched.sh` (scheduling) and
`test/self-test-quiet-approval.py` (approval, and no idle gap between a run's exclusive legs).

## Build scripts

| Script                                                              | Builds                                                                                                                                                                                                                            |
| ------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `build-capture.sh [build type]`                                     | The capture GDExtension (CMake) and its ctest suite; prints the `.gdextension` path under `capture/build/`. Local builds keep only functions and lines in the debug info; `SCENEWIRE_FULL_DEBUG_INFO=1` adds variables and types. |
| `build-rs-net.sh [--no-test]`                                       | The optional net module `capture/build/librender_stream_net.so` (WebTransport, TLS). Run after `build-capture.sh`.                                                                                                                |
| `build-rs-core.sh [--native-only\|--wasm-only]`                     | `rs-core-check` and `rs-gsw-wasm` into `artifacts/render-stream/rs-core/<sha>/` (`latest` points at the newest).                                                                                                                  |
| `build-rs-core-ext.sh [--no-test]`                                  | The native receiver's adapter `receiver/ext/build/librs_core_ext.so`. Needed before any native receiver launch.                                                                                                                   |
| `build-basis-transcoder.sh`                                         | GSW's KTX2/Basis transcoder wasm.                                                                                                                                                                                                 |
| `prepare-textures.sh --cache DIR (--project\|--images\|--list) ...` | Warms the capture's persisted texture cache, headless, before any session.                                                                                                                                                        |
| `calibrate.sh [--check]`                                            | Re-derives pinned Linux and Windows records (`--check` diffs); fetches a missing Windows template.                                                                                                                                |

Every build holds the quiet lock shared and is incremental; cargo builds are offline (`--offline`,
pinned lockfiles).

## Gate runners and checkers

Each gate is a runner (`run-gate<N>.sh`) and a checker (`check-gate<N>.ts`). The runner drives the
fixtures under `../fixtures/` through their legs (capture, reference render, receiver replay,
sabotage and fault legs that must fail a named check) and writes evidence under `--out`; then it
runs the checker, which classifies every leg, evaluates every check, writes
`<out>/result.json` and prints one line per check.

| Runner               | Gate                                                                                                                                                     |
| -------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `run-gate-minus1.sh` | The capture seam: the hooks on the pinned binary, against the spike fixture, headless and rendered.                                                      |
| `run-gate0.sh`       | First stream: a recording replayed pixel-exact by the receiver.                                                                                          |
| `run-gate1.sh`       | Retained state, patches and the live WebSocket transport (stall, reconnect, resync).                                                                     |
| `run-gate2.sh`       | Textures: payloads, the resource store, cache and live HTTP GETs, auth.                                                                                  |
| `run-gate3.sh`       | Clipping, including transformed clips and `clip_ignore`.                                                                                                 |
| `run-gate4.sh`       | Text: atlases, layout, i18n, MSDF, rich text.                                                                                                            |
| `run-gate5.sh`       | Geometry, meshes and styleboxes.                                                                                                                         |
| `run-gate55.sh`      | Materials and shaders.                                                                                                                                   |
| `run-gate6.sh`       | A full scene at presentation size, canvas layers, HD, live cadence, soak and perf legs.                                                                  |
| `run-gate7.sh`       | Core checks on native recordings, native pacing checks and replay benchmarks.                                                                            |
| `run-gate8.sh`       | Late-join adoption, compressed and float textures, delivery variants, host cache, presentation size, canvas groups, particles, multimesh, item metadata. |

For the native particle playback check, run
`render-stream/scripts/test/run-static-particles.sh [--out DIR]` after building rs-net, capture
and rs-core-ext. It captures `gate8-pt` and compares screenshots half a second apart on Mobile
and Compatibility. Both renderers must hold a visible repeating emitter, resume motion when
switched to live playback, and show a one-shot disappear and return on restart.

With the same builds, `render-stream/scripts/test/run-static-background.sh [--out DIR]`
compares a live frame with the held background, checks foreground motion and one-shot
particles, then checks refresh, live playback and removal on both renderers. Set
`RS_LEG_SHARDS=2` to replay Mobile and Compatibility in parallel for either check.

The numbered native runners share one shape:

```bash
bash render-stream/scripts/run-gate<N>.sh \
  --extension /abs/capture/build/render_stream_capture.gdextension \
  --calibration /abs/render-stream/calibration/godot-4.5.1-stable-linux-release.json \
  [--binary /abs/linux_release.x86_64] [--out DIR] [--legs <group>,<group>]
```

`--extension` and `--calibration` are required. `--legs` selects leg groups by id (`g1a,g1d`,
`g6a,g6h`, `g8t`, ...); the runner's header lists its groups, and groups not selected are
reported `not-run`. Some experiment groups run only when named. The pnpm aliases
`pnpm render-stream:gate0` … `render-stream:gate8` (and `:gate55`, `:gate-minus1`) run the same
scripts. A checker can be rerun on existing evidence:

```bash
mise exec -- pnpm exec tsx --conditions=development \
  render-stream/scripts/check-gate0.ts --out <evidence dir>
```

### Cache soak

The budgeted soak legs use a 256 KiB receiver memory budget and a 4 MiB disk budget. In
`soak-scene` and `sabotage-soak-no-evict`, the changing texture stays drawn until the freeze at
365 s, so both legs keep delivering new texture content throughout the measured window.
The budgeted legs require memory and disk samples, including samples in the measured
window from 60 to 360 s, and both eviction counters. The healthy scene must exercise
both eviction budgets and stay within each budget plus one payload at every sample.
The no-evict sabotage must report zero memory and disk evictions and exceed both
budget-derived bounds. The retain-superseded leg must exercise memory eviction and
stay within both cache bounds.

### Gate 7

`run-gate7.sh --legs <group,...>` runs the shared core checks on recordings (`g7-0` through
`g7-5`), the native pace fixture (`g7-dev`), or the native replay benchmark (`g7-bench`).
Use `--live` with `g7-r` for live pacing or `g7-p` for the presentation matrix.

- `--make-sources` runs the native gates that produce the source recordings and caches the results.
  Use `--source gate0=/abs/run,...` to supply existing runs.
- `--credit-window 1|2` sets the credit window for live runs.
- `--plan-only` writes the run plans without launching an engine.

Browsers are the repo-pinned Chromium revision (`lib/browser-harness.ts`, checked by sha256), kept
under `~/.cache/godot-render-stream/ms-playwright/` (`RS_PRIVATE_BROWSERS_DIR` overrides). The
harness never downloads a browser. The `g55s` leg runs `test/self-test-browser-harness.ts`
before checking screen copies in the client.

### Other runners

`run-hc1.sh` (capture-scale quiet-path legs), `run-repeated-layers.sh` (a scrolling `Parallax2D` and a mirrored
`ParallaxLayer`, the host's picture against the browser's), `run-particle-programs.sh` (particle shaders of a
game's own, frozen after their preprocess: the engine's picture against the browser's, square by square, for early
and late viewers, after a lost WebGL context and a live restart, with a changed-constant control, and against the
native receiver's replay; needs `build-rs-core-ext.sh`; flags as `run-once-late.sh`, plus `--core` and `--vulkan`
for a Vulkan Mobile host), `run-client-carrier-check.sh` (the client package
over the `ws` and `wt` carriers; needs `build-rs-net.sh`), `run-g7x-*.sh` (the GSW Rust arm's desktop
correctness checks, page-level sabotages and native reference shots), and the benches `bench-capture-scale.sh`, `bench-instr.sh` and
`bench-live-scale.sh`, each with its header usage.

### Capture instruction-count bench

`bench-capture-instr.sh` compares two built Linux x86-64 capture extensions using Valgrind Callgrind.
The headless capture-scale fixture runs in file mode at a fixed simulation rate, with synchronous
texture preparation and file writes. It runs 241 frames by default.

```bash
bash render-stream/scripts/bench-capture-instr.sh \
  --old /abs/old/render_stream_capture.gdextension \
  --new /abs/new/render_stream_capture.gdextension \
  --workload adopt --repeats 2
```

- `--workload born` (default) arms capture at startup and exercises recording as the fixture creates
  its RenderingServer objects.
- `--workload adopt` arms capture after the scene is populated. It adds ColorRects with shader
  materials for the arm-time node walk. Redraws and mesh updates reference pre-arm resources to
  exercise lazy adoption. Set `--arm-frame K` to choose the arm frame (default 12). It must satisfy
  `8 <= K < frames - 121`.
- `--global none|float|same|sampler` (born only) measures the `GRC_CANVAS2D` global shader parameter
  calls on a small scene: no global, or one global set every frame to a new float, to the float it
  has, or to the sampler's own texture. Pass the same extension as `--old` and `--new`, and compare
  each run with `--global none`.

The bench alternates old and new builds and requires matching workload settings, equal stream
work, and the exact expected callback and fixture interval counts. The adoption workload also
requires the configured node, shader material, shader, and parameter work, including instance
parameters, plus successful lazy adoption of textures and meshes. Its fixed drain budget lets
texture adoption finish in the arm frame, and the bench checks that the queue is empty afterward.

The bench counts inclusive instructions on calls entering the capture library. The total includes
both the outer entry and re-entry through a named outside object (capture → engine → capture).
The outer entry's inclusive count already includes the re-entry cost. The bench skips entry arcs
from unresolved callers reached only from inside capture and reports their inclusive costs and
the counts of unresolved callers in each class.
The verdict compares medians for the total, the frame callback, the recording hooks as a group
(excluding texture creation), and entry points at or above the baseline share cutoff.

Both workloads also report `src:rs_adopt`, the self instruction count within the capture library
attributed to source filenames matching `rs_adopt*`. Callgrind's line attribution includes inlined
code under its original source file. A source item is judged only when it is at least 0.1% of
capture instructions: the adoption workload judges `src:rs_adopt` and `src:hooks`, while arming at
birth runs too little of that code for a percentage limit to mean anything. For each judged item, the growth limit is the larger of the
configured threshold (1% by default) and three times that item's spread across baseline runs.
To measure same-build spread, pass the same extension on both sides and compute
`(max - min) / min` across all runs for the item.

`bench-capture-instr.json` records the workload and scene settings, each run, the item verdicts,
the adoption source's share of capture instructions, the top 30 source basenames by self
instruction count, and the largest per-function changes. If supplied, `--out` must name an empty or
absent directory. Cache effects, branch prediction, and real-time frame pacing require separate
timing measurements.

## Smoke tier: `validate-increment.sh`

`validate-increment.sh` maps a diff to the receivers, cores, gates and gate 7 groups it can reach
(`smoke-map.json`, through `lib/smoke-plan.py`) and runs only those, in phases: `setup` (pure
self-tests, lock tests, builds, crates), `native` (native correctness gates), `g7` (gate 7 groups),
then `timing` (timing-sensitive live groups, last so their exclusive legs never stall a correctness
run). A changed file no rule matches reaches every target.

```bash
bash render-stream/scripts/validate-increment.sh [--base main] [--out DIR] \
  [--plan] [--tier smoke|full] [--milestone] [--only id,id] [-j N] [--timing-jobs N] \
  [--paths p1,p2] [--fast-frames on|off] [--fast-fps N]
```

- `--plan` prints the plan (targets, sabotage decision, runs) and exits.
- `--tier smoke` (default) runs one representative leg per reached live group and receiver and
  one receiver leg per file group; `--tier full` runs every leg of the reached groups.
- `receiver-wt` builds the capture and the native receiver's adapter, then runs
  `test/run-receiver-wt.sh`: two headless receivers, over WebSocket and WebTransport, against
  `rs_live_host`, and a headless Godot that plays the host's audio track (`test/receiver-audio.ts`;
  Linux only, needs `cc`). Over each carrier it also plays the host's MP3 sample through a relay that
  holds the later part of the file, to check that it is heard while it arrives and asked for once.
  It is local only: no hosted job sets up Godot, the capture build and the adapter for it.
- `rigid3d-replay` builds the native receiver's adapter and plays recorded rigid 3D streams to the receiver:
  `receiver/tests/rigid3d/run-rigid3d-replay.sh` and `run-materials-replay.sh`, side by side
  with the self-tests of their checkers. The second also plays version 3, with `rigid3d-native.ts`, and always
  draws with llvmpipe. It needs no capture build. Hosted runs draw on Xvfb with llvmpipe.
- `rigid3d-live` runs the checker self-tests and all seven native live cases in `run-rigid3d-live.sh`.
  It compares the native receiver's pictures with the host's through clicks, late joins,
  a return to a host that all players had left, refusal and recovery, and camera rotation. The logs must not
  hold a connection token. Build capture first for a local `--only rigid3d-live` run.
  The default host is Godot 4.5.1. With capture and the receiver extension built, run
  `bash render-stream/scripts/run-rigid3d-live.sh --host 4.1.1 <out> [run ...]` to use the cached
  Godot 4.1.1 editor and release template with the same 4.8 receiver. It defaults to cases
  `1`, `3`, `3g`, `5`, `6` and `6l`. In `6` and `6l`, for 4.1.1 only, the host stops drawing before the
  player joins, by the render loop switch and in low-processor mode. Case `5` checks the initial boxes and HUD with a turned camera and no
  clicks. Cases `2` and `4` require rigid3d version 2. Case `2m` is `2` under version 3. All three require the
  4.5.1 host.
  Outside hosted CI the check then runs `b`: the browser client in the pinned Chromium, with real mouse
  clicks while a texture is late, the picture's connection is cut or the graphics context is lost, and after
  a reload. Its control `bx` clicks on another object than planned and has to end with "wrong pick". Run
  one alone with `bash render-stream/scripts/run-rigid3d-live.sh <out> b`; both need the 4.5.1 host.
- `input-godot` runs the input addon's Godot self-tests (`pnpm test:input-godot`).
- `canvas-pixel` builds the canvas-items test wasm and runs
  `render-stream/web/canvas-pixel/test/canvasItemsProgramPixel.test.ts` with
  `GSW_CANVAS_ITEMS_PIXEL=1`. Both tiers run every case; any failure fails the run. The run
  holds the shared quiet lock. The Rust executor, client shader helper and program fixtures
  reach this run. The Rust-versus-TypeScript executor parity suite lives in the sibling
  [godot-scene-web repo](https://github.com/tfoxy/godot-scene-web) and uses this repo's test wasm build.
  It is refused remotely: the program suite rejects llvmpipe and SwiftShader, including the hosted
  lavapipe renderer, and does not implement the gate 7 CI renderer allowance. The remote plan lists
  the reason; `scripts/remote-validate.sh --and-local` includes it locally.
- `--milestone` runs every target with every sabotage leg; with an explicit `--base REF` it is the
  delta sweep over the targets the diff since `REF` reaches.
- `--base REF` diffs `REF...HEAD` plus uncommitted and untracked files (default `main`); `--paths`
  replaces the diff with an explicit list. `--only` runs selected run ids from the plan.
- Sabotage legs run only when a checker, runner, sabotage or mutation file is in the diff;
  otherwise the runners get `RS_SABOTAGE_TIER=skip` and those checks are reported
  skipped-by-tier.
- `--max-lock-wait S` bounds cumulative lock waiting for the entire invocation, including all
  child runners. Default **10800 s (3 h)**, or `RS_VALIDATE_MAX_LOCK_WAIT_S`; `0` disables it.
  An explicitly set `GSW_QUIET_WAIT_BUDGET_S` takes precedence over both. The invocation exports
  one `GSW_QUIET_WAIT_LEDGER=<out>/quiet-wait-ledger` and starts with a queue-status line.
- `--fast-frames on` (default) runs allowlisted live correctness legs faster than real time; timing
  legs always run in real time.

It writes `<out>/plan.json`, one directory per run (with `command.txt`: the env and argv it
launched) and `<out>/validate-summary.json`, prints one line per run and exits non-zero when any
run fails. The summary always includes `lock_wait_budget` (`budget_s`, `spent_s`, `exhausted`).
An exhausted budget prints **INCOMPLETE, not code failures** and exits **75**; check
`quiet.sh status`, then rerun. `python3 lib/smoke-plan.py --self-test --map smoke-map.json` tests the map.

Run just the canvas-items program pixel suite, including its wasm build:

```bash
bash render-stream/scripts/validate-increment.sh --tier full --only canvas-pixel \
  --paths packages/canvas-rs/rust-prototype/src/canvas_items/gl.rs --out .local/canvas-pixel
```

**Source cache.** `source-cache.sh` keeps passing native source runs, keyed by their inputs
(host template, receiver template and editor, capture library, calibration, receiver core and every source-shaping file;
`gate7-tool.ts source-key` prints the key), so the native and browser halves of a validation share
one set. Entries live in the main checkout's ignored `artifacts/render-stream/source-cache/`
(`GSW_SOURCE_CACHE` overrides) and are read-only. `run-gate7.sh --no-source-cache` or
`RS_SOURCE_CACHE=0` bypasses it; `source-cache.sh list` and `source-cache.sh prune [--keep N |
--keep-days N]` manage it (`GSW_SOURCE_CACHE_KEEP`, default 3 keys).

## Hosted macOS validation

Hosted arm64 macOS jobs are suspended. The native, live and swap checks on Intel
macOS and the Intel file-sink equivalence comparison still run. The arm64
comparison and the RTC macOS job (desktop Safari, iPhone Simulator Safari and
Apple library sizes for both architectures) are suspended as well.

The remote wrapper lists the suspended checks before dispatch and in its final
report, including when collecting a run. Merged summaries record the checks in
`remote.suspended` and on the affected run rows. These checks are reported as
not run and do not count as passed. Every remaining shard and verdict is required.

When the suspension is lifted, set `MACOS_ARM64 = True` in
`render-stream/scripts/lib/remote-matrix.py` to restore the previous jobs and
shard counts. The arm64 caches will be cold until `remote-cache-seed.yml` runs again.

## Late-load CanvasTextures

`GRC_CANVAS_TEXTURE_RESOLVE=1` enables adoption of CanvasTextures created before the capture
loads. The reusable capture library leaves this off by default; couch enables it in its
capture environment. No resolver work runs before attach, and resolution uses the existing
adoption budget and cache.

On Linux x86-64 Godot/MegaDot 4.5.1 builds, the resolver can derive the storage location from
the calibrated RenderingServer implementation. It requires the supported instruction forms,
main-image ranges, backend RTTI, typed owner layout and an attach-time sentinel check to agree.
An exact `canvas_texture_storage` calibration record takes precedence. Unexpected code, layout
or self-check results leave the existing `no-image` refusal, with a counted
`canvas-texture-unresolved:<reason>` in `canvas-texture-resolver.json`.

In `canvas-texture-resolver.json`, `canvas_textures_resolved` counts distinct wrappers on their
first successful resolve per arm. `canvas_texture_rereads` counts additional successful storage
reads of wrappers already resolved in that arm, including retries while channel textures are
staged. Both counters accumulate across arms and reset on detach; cache hits increment neither.
The cache and first-success tracking clear each arm. Refusal counts are unchanged, and resolve
timing totals include every read, including retries.

Before any resolved channel enters readback, RenderingDevice backends require a live RD texture
with `texture_type == TEXTURE_TYPE_2D`. Other dimensions refuse `not-2d`; an unavailable or
failed type query refuses `type-unknown`. GLES3 has no public type getter, so `gl_compatibility`
refuses `gles-untyped` without reading channel images. These checks apply to resolver-discovered
channels of a class-proven or census CanvasTexture; the general adoption path is unchanged. On GL an
unregistered pre-load wrapper (the fixture's raw `canvas_texture_create` RIDs) is refused
`not-2d-unproven` before the resolver runs, whatever the resolver flag or self-check says.

Windows and macOS currently refuse `platform-unrecorded` without speculative memory reads,
even with the switch enabled. They need independently validated instruction profiles and heap
readers before resolution can run. macOS GLES3 validation does not establish Metal support.

Run the late-load proof without an exact storage record:

```bash
flock --close /tmp/gsw-rendered-probe.lock bash render-stream/scripts/probe-canvas-textures.sh \
  --derived --renderer forward_plus --correctness-only --out .local/canvas-textures-vulkan
```

Use `--renderer gl_compatibility` to prove the GLES3 strict-guard refusal (`not-2d-unproven`, zero no-image
refusals), `--negative-control` for the disabled path, or
`--bad-derivation-control` to mutate a local instruction copy and assert refusal before any
storage/owner read. `--calibration FILE` selects exact-record validation instead of `--derived`;
`--bad-record-control` expects a sentinel mismatch from an intentionally incorrect layout.
On `gl_compatibility` each control keeps its resolver-row assertions but expects the strict-guard refusals
(zero no-image, every wrapper `not-2d-unproven`) and an empty `canvas_textures_unresolved`; the Forward+
controls expect the three no-image refusals and the per-RID resolver reason counts.
Omit `--correctness-only` only for a real-time timing run after checking load and quiet-lock
status; raw resolve counters in a correctness run are not timing evidence.

## Common environment

Most runs need none of these; runners set what their legs need.

| Variable                                                       | Effect                                                                                                                             |
| -------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------- |
| `RS_QUIET_LOCK_DIR`                                            | A private quiet-lock directory (tooling tests and synthetic runs only).                                                            |
| `RS_LEG_SHARDS=N`                                              | Run file-mode legs on N parallel workers, each with its own gamescope (gates 0–3 and gate 7 file groups; default serial).          |
| `RS_FAST_FRAMES=all\|host\|receiver`, `RS_FAST_FRAMES_MAX_FPS` | Run allowlisted live correctness legs unthrottled (default off; 61..1000 fps, default 240).                                        |
| `RS_SABOTAGE_TIER=skip`                                        | Skip sabotage legs; their checks are reported skipped-by-tier.                                                                     |
| `RS_SMOKE_LEGS`                                                | The smoke tier's leg selection (set by `validate-increment.sh`).                                                                   |
| `RS_SKIP_TIMING_GROUPS=1`                                      | Skip exclusive-lock timing groups (set only by the hosted-runner workflow).                                                        |
| `RS_SOURCE_CACHE=0`                                            | Do not look up or publish gate 7 sources in the cache.                                                                             |
| `GATE7_CREDIT_WINDOW`                                          | The live credit window for gate 7 runs (same as `--credit-window`).                                                                |
| `RS_PRIVATE_BROWSERS_DIR`                                      | The root of the pinned Chromium copy.                                                                                              |
| `RS_RECEIVER_*`                                                | Receiver configuration, normally set per leg by the runner; see [../receiver/README.md](../receiver/README.md).                    |
| `GRC_*`                                                        | Capture configuration, set per leg by the runner; see [../protocol/streaming-host.md](../protocol/streaming-host.md).              |
| `GRC_PLATFORM_FAULT=narrow-path\|plain-rename`                 | Windows test sabotage: narrow file open or non-replacing rename; cached lazily at the first open or replacement, ignored on POSIX. |
| `RS_FIXTURE_*`                                                 | Fixture-scene controls (frames to quit at, shot frames, variants), read by the fixtures' own scripts.                              |

## Self-tests

- `bash test/run-pure-self-tests.sh [--out DIR] [-j N] [--lock-tests] [--only name,name] [--list]`
  runs every golden directory's `make_golden.py --check` and every `test/self-test-*.ts` that needs
  no engine, browser or build, niced and holding no lock. `--lock-tests` adds the two lock
  self-tests. Each prints PASS/FAIL; the script exits non-zero on any failure.
- Shell self-tests under `test/`: `self-test-quiet.sh`, `self-test-quiet-sched.sh`,
  `self-test-source-cache.sh`, `self-test-validate-tier.sh`, `self-test-par-legs.sh`,
  `self-test-fast-frames.sh`, `self-test-socket-owners.sh`, `self-test-free-port.sh`,
  `self-test-wire-budget.sh` and the bench self-tests. All use private locks and temporary
  directories.
- `test/self-test-gamescope-teardown.sh` uses TERM-resistant stand-ins to check that SIGKILL
  teardown lets the caller continue even when stderr has lost its reader, and reports a failure
  within its deadline if a worker thread survives. It runs without a compositor or GPU in the
  pure suite.
- Checkers are tested against fabricated evidence trees: each `test/self-test-gate*.ts` drives its
  gate's `lib/gate*-checks.ts`. `python3 lib/tier-verdict.py --self-test` tests the tier verdict.
  `python3 lib/prune-run-evidence.py --self-test` tests the evidence pruner.
- `test/self-test-browser-harness.ts` (needs Chromium), `test/self-test-rs-core.ts` and
  `test/self-test-rs-core-wasm.mjs` (need a core build) are not pure; `run-gate7.sh` runs them.
- `test/run-rs-ws-interop.sh` checks the capture's WebSocket server against Node and Godot clients.

## Dependency boundary

`mise exec -- pnpm check-scenewire-boundary` checks render-stream, its client, input,
direct-peer, browser-harness and the two Rust canvas crates for dependencies on the
scene-web stack. It scans tracked and unignored new source/configuration files,
including package specifiers, relative paths, shell paths and Cargo path dependencies.
Comments, documentation and the smoke planner's explicit changed-path test inputs
are metadata. Computed paths are not evaluated. Symlinks are resolved before checking.

The check runs in both `pnpm check` and `pnpm test` (the validator's `pnpm-test` path).
Its Vitest self-test creates an isolated repository, injects a forbidden import and
asserts that the command fails, then removes the violation and asserts success.
