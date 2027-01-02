# render-stream

render-stream is an engine-side capture of Godot's 2D canvas. A GDExtension loaded into an
**supported Godot release build** ([supported engines](#supported-engines)) observes every `RenderingServer` canvas,
texture, mesh, shader and material call the running game makes, mirrors the resulting canvas
state, and publishes it as a versioned wire protocol (currently `render-stream/23`; every version's
spec is in [`protocol/`](protocol/)). Receivers
replay that stream onto their own renderer, live over WebSocket (or an opt-in carrier) or from a
recording file:

- the native receiver, a Godot project replaying onto its own `RenderingServer`;
- the [browser client package](../packages/render-stream-client/) over Scenewire's Rust/WebGL canvas executor.

The receivers share one Rust core that decodes, validates and resolves the stream. The capture runs
headless (no window, no GPU work on the host) and is the streaming backend of a real product
(STS2 Couch Co-op, a Slay the Spire 2 mod). Downstream release builds take `capture/`, `rs-core/`,
`rs-net/`, `web/gsw-rs/`, `third_party/`, `scripts/build-rs-net.sh` and `scripts/lib/quiet.sh`
from this tree, so keep those buildable on their own.

## Layout

| Path                          | What it is                                                                                                                                                                                                                                                                                                                                                                               |
| ----------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `capture/`                    | The capture GDExtension (C++, CMake): `RenderingServer` hooks, the mirror, codecs for every wire version, the live listener and HTTP payload server, texture decode/encode workers. `capture/test/` holds its ctest unit tests; `capture/vendor/` the vendored `gdextension_interface.h`, zlib and zstd (see `PROVENANCE.md`); `capture/tools/calibrate.py` derives calibration records. |
| `calibration/`                | Committed Linux and Windows x86-64 records and per-slice macOS arm64/x86-64 records. Records must match the exact engine binary or slice; `abi/` holds engine-version ABI tables for the optional live fallback. `forks/` lists the calls a fork adds to one of those tables.                                                                                                            |
| `rs-core/`                    | `render-stream-core`, the shared Rust core: decode, validation, resolution, the packed draw list, plus the `rs-core-check` CLI.                                                                                                                                                                                                                                                          |
| `rs-core-capi/`               | The core's C ABI as a staticlib, linked into the native receiver's GDExtension adapter.                                                                                                                                                                                                                                                                                                  |
| `rs-net/`                     | `render-stream-net`, an optional runtime-loaded Rust module for the capture: WebTransport and TLS for the live listener (patched `wtransport` vendored under `rs-net/vendor/`).                                                                                                                                                                                                          |
| `receiver/`                   | The native receiver (a Godot project with a GDExtension adapter over the core). See [receiver/README.md](receiver/README.md).                                                                                                                                                                                                                                                            |
| `web/gsw-rs/`                 | `rs-gsw-wasm`: the core and the canvas-items executor in one wasm module.                                                                                                                                                                                                                                                                                                                |
| `web/basis-transcoder/`       | The KTX2/Basis transcoder wasm and its Web Worker, for the browser client's compressed texture variants.                                                                                                                                                                                                                                                                                 |
| `web/client-*/`, `web/bench/` | Browser check pages for the client package legs, and decode benches.                                                                                                                                                                                                                                                                                                                     |
| `decode-proto-rs/`            | A small Rust decode prototype and its wasm bench.                                                                                                                                                                                                                                                                                                                                        |
| `benches/`                    | Committed instruction-count baselines for the capture benches.                                                                                                                                                                                                                                                                                                                           |
| `third_party/`                | Vendored third-party sources (`basis_universal`), with provenance.                                                                                                                                                                                                                                                                                                                       |
| `protocol/`                   | The wire specs (below), golden vectors (`golden-24/`), per-receiver feature manifests (`features/`) and the [capture environment reference](protocol/streaming-host.md).                                                                                                                                                                                                                 |
| `fixtures/`                   | Godot scene fixtures the gate runners capture and replay; each has a README.                                                                                                                                                                                                                                                                                                             |
| `scripts/`                    | Build scripts, gate runners (`run-gate*.sh`), checkers (`check-gate*.ts`), the smoke tier, the quiet lock and the self-tests. See [scripts/README.md](scripts/README.md).                                                                                                                                                                                                                |

## Prerequisites

- The repo's mise toolchain (`mise exec -- ...`), a C++20 compiler and CMake, stable Rust with the
  `wasm32-unknown-unknown` target, and `wasm-bindgen` CLI 0.2.129. The KTX2/Basis transcoder build uses emscripten 4.0.11.
- Hosts, fixtures, capture and reference renders use the official Godot 4.5.1 Linux release export template at
  `~/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64` (its sha256 is in
  `calibration/godot-4.5.1-stable-linux-release.json`). The repo's mise pin supplies the Godot 4.5.1
  editor for fixture imports (see
  [fixtures/spike/README.md](fixtures/spike/README.md)).
- The native receiver uses Godot 4.8. Install the editor with `mise install godot@4.8-stable`
  and extract `templates/linux_release.x86_64` from `Godot_v4.8-stable_export_templates.tpz` to
  `~/.cache/godot-render-stream/templates/4.8-stable/linux_release.x86_64`. Make the template
  executable. The [receiver setup](receiver/README.md#build) checks both binaries against the
  SHA-256 hashes in [receiver-engine.sh](scripts/lib/receiver-engine.sh).
- Rendered legs run inside a private `gamescope --backend headless`, never Xvfb or the desktop.
- Cargo builds are offline: every crate comes from the local registry, pinned by each crate's
  `Cargo.lock`.

## Building

On Linux, every build script holds the machine-wide quiet lock shared (`scripts/lib/quiet.sh`), so
it waits while a timing measurement runs. Native macOS builds use the hosted runner's Apple tools.
Run them from anywhere; paths are resolved from the script.

When `rig` is installed and the default machine lock is used, an exclusive quiet acquire takes
the entire CPU pool and `ext:gsw-quiet` in one hold. Shared command wrappers (`quiet_run shared`
and `quiet.sh shared -- command`) use `rig exec` for executable files so builds join the machine-wide
CPU/memory queue. Shell functions, builtins and aliases keep the in-process shared path and are not
CPU-accounted. In-process shared acquires and light commands keep their existing behavior. Ancestor holds nest
without another rig request; timing legs still acquire and release individually. Rig acquisitions
and releases are logged with `via=rig`. An exclusive acquire needs a quiet run the user approved
(`rig quiet --help`) and otherwise fails at once with exit 77. Set `GSW_QUIET_VIA_RIG=0` to use the
standalone quiet lock for shared holds;
private locks (including `RS_QUIET_LOCK_DIR`) and installations without rig use it automatically.
Rig waits use the remaining quiet wait budget, or 60 minutes when no budget is set.
An exclusive acquire under any rig hold that includes the CPU pool without a quiet ancestor
fails immediately with exit 2:
the job already owns part of the CPU pool and cannot wait for the entire pool. A hold of only non-pool resources
can coexist with a separate exclusive quiet hold.

```bash
S=render-stream/scripts

# Capture GDExtension: configure, build and run its ctest suite.
# Prints capture/build/render_stream_capture.gdextension.
bash $S/build-capture.sh [Release|Debug]

# macOS only: Apple clang + the Xcode SDK, separate arm64/x86_64 builds, then lipo and
# ad-hoc signing. Builds the capture dylib and native tests, including running-slice
# fingerprint checks and live calibration derivation from the main image.
bash $S/build-capture.sh --target macos
# Check every slice's imports (only /usr/lib/ and /System/Library/ are allowed) and signatures:
python3 -I $S/m-imports.py --require-universal $S/../capture/build/macos/bundle/bin/* $S/../capture/build/macos/bundle/*.dylib
python3 -I $S/m-sign.py $S/../capture/build/macos/bundle/bin/* $S/../capture/build/macos/bundle/*.dylib

# Optional net module (WebTransport, TLS), after build-capture.sh:
# capture/build/librender_stream_net.so.
bash $S/build-rs-net.sh [--no-test]
# macOS: install both Rust Apple targets first, then build the signed universal module
# into capture/build/macos/bundle/, with native host-slice crate tests and binary checks.
rustup target add aarch64-apple-darwin x86_64-apple-darwin
bash $S/build-rs-net.sh --target macos

# Shared Rust core: the rs-core-check CLI and the rs-gsw-wasm module for the browser client,
# into artifacts/render-stream/rs-core/<sha>/ (latest -> newest).
bash $S/build-rs-core.sh [--native-only|--wasm-only]

# Native receiver adapter: receiver/ext/build/librs_core_ext.so.
# Needed once per checkout before any native receiver launch.
bash $S/build-rs-core-ext.sh [--no-test]

# KTX2/Basis transcoder wasm for the browser client:
bash $S/build-basis-transcoder.sh
```

`scripts/calibrate.sh --check` re-derives the committed 4.5.1 calibration records and diffs them.
`scripts/check-calibration-4.7.2.sh` does the same for the 4.7.2 ABI table and Linux record, and checks the profile's CanvasTexture code patterns against the template.
`scripts/check-calibration-4.1.1.sh` does the same for the 4.1.1 ABI table and Linux record.
`scripts/verify-fork-calibration.sh ENGINE` judges whether that table, with the insertions under `calibration/forks/`, and the private layouts the capture reads hold for a fork of 4.7.2. It only reads the file and enables nothing; `scripts/test/self-test-fork-calibration.py --fork ENGINE` checks the verifier itself.
On 4.7.2 the capture's `counters.json` also has `viewport_view_count_other` and `particle_residual_nonzero`: calls whose view count or residual time the wire does not carry.
`scripts/prepare-textures.sh --cache <dir> (--project <dir> | --images <dir> | --list <file>)`
fills the capture's persisted texture cache before a session runs.

Build outputs and run evidence go under the repo's ignored `artifacts/render-stream/` (or the
ignored `build/` directories next to the sources). Nothing generated is committed.

To compare Canvas 2D version 2 on a headless display and in a private gamescope session
with llvmpipe, build capture and the release `rs-core-check` binary, then run from the repo root
with `T47` set to the 4.7.2 Linux release template.

```bash
render-stream/scripts/run-skeletons-2d.sh \
  --calibration render-stream/calibration/godot-4.7.2-stable-linux-release.json \
  --binary "$T47" --out artifacts/skeletons-2d
```

The fixture checks 4- and 8-weight meshes, a correction at pre-draw, detachment,
reattachment and freeing a skeleton still named by both items. Use an empty output directory.

Canvas 2D version 3 uses the engine's point light IDs on both headless and rendered hosts.
The fixture verifies light state changes, engine light and canvas order, item masks, unsupported
reports and matching full and patch recordings. The rendered leg runs the Vulkan mobile renderer
on llvmpipe and saves the engine's PNG picture at every step in `rendered/pictures/`.

```bash
render-stream/scripts/run-lights-2d.sh \
  --calibration render-stream/calibration/godot-4.7.2-stable-linux-release.json \
  --binary "$T47" --out artifacts/lights-2d
```

## Calibration records and hook versions

### Supported engines

The capture supports these builds on Linux x86-64. Any other engine refuses to arm with
`fingerprint-mismatch`. Windows and macOS support is for 4.5.1 alone: neither was examined for 4.1.1
or 4.7.2, so those builds are refused there.

| Engine                                     | Chosen by                                                                                                            | Refused on it                     |
| ------------------------------------------ | -------------------------------------------------------------------------------------------------------------------- | --------------------------------- |
| Godot 4.5.1 official, and its MegaDot fork | version string                                                                                                       | nothing                           |
| Godot 4.1.1 official                       | version string                                                                                                       | see [Godot 4.1.1](#godot-411)     |
| Godot 4.7.2 official                       | version string                                                                                                       | audio hooks                       |
| One fork of Godot 4.7.2, four calls added  | version string `Godot Engine v4.7.2.stable.custom_build` and GNU build ID `e8990dcbf06af83ac5afcfef1d5a0bc494eed6c1` | audio hooks, CanvasTexture lookup |

4.5.1 is chosen by the version string `Godot Engine v4.5.1.stable.official` or
`Godot Engine v4.5.1.stable.mono.official`, or by one that contains `MegaDot v4.5.1.`. Any other build
of 4.5.1, a custom build among them, is refused.

The fork's build ID is read from the running image's own note. Its version string is what any
custom build of 4.7.2 reports, so another build ID, or none, is refused. A record or ABI table for
the fork must also name exactly the fork's slots (`slot-mask-mismatch`), except that it may omit the
four `global_shader_parameter_*` calls required for Canvas 2D and the five `skeleton_*` calls
required only for Canvas 2D version 2 or later, and the 16 optional point-light and item light
mask calls. A record or table for official 4.7.2 may omit a call,
but may not move one or name a call the capture does not have. All of
these checks run on the offline-record path and on the live-table path, before the capture calls any
engine slot.

- For the live-table path, set `GRC_ABI_TABLE` to
  `calibration/abi/godot-4.7.2-custom_build-e8990dcbf06a-rendering-server.json`.
- For the offline-record path, run `scripts/verify-fork-calibration.sh ENGINE --out <dir>` and set
  `GRC_CALIBRATION` to `<dir>/record.json`. The record holds addresses of that binary, so it is not
  committed.

Audio hooks are off on 4.7.2 because its audio driver ABI is not reproduced. On the fork,
`GRC_CANVAS_TEXTURE_RESOLVE` reports `canvas-create-unproven`: the engine's
`canvas_texture_create` wrapper is not the one the lookup reads.

4.7.2 adds uncompressed image formats that the wire has no names for. A texture in one of them is
refused by name and the rest of the stream continues.

#### Godot 4.1.1

Godot 4.1.1 has its own extension descriptor, `capture/build/render_stream_capture_4_1.gdextension`,
and needs its saved record: set `GRC_CALIBRATION` to
`calibration/godot-4.1.1-stable-linux-release.json`. Deriving the record in the running game does not
work there. Load the extension from a script, after the SceneTree exists. A load without one, for
example through the project's extension list, is refused as `frame-callback-unavailable`.

Two runners check this engine with the cached official files:
`capture/test/rs_engine_411_lifecycle.sh <descriptor>` starts, arms, detaches and ends the capture,
with and without draws, and `scripts/run-engine-411.sh --engine 4.1.1 --out <empty dir>` compares each
published state with the pixels drawn.

Every outermost draw publishes one state, so two draws in one process frame give two transactions.
As on the other engines, a change made in a `frame_post_draw` handler goes out with the draw that has
just ended, although that draw did not show it.

While the host does not draw, for example with its window minimized, in low-processor mode with
nothing changed, with the render loop off or under `--headless`, connected viewers still get every
finished iteration, and a viewer that joins gets the current state. The capture then publishes from the
engine's own `RenderingServer.sync` call, after `_process` and the deferred calls and before the next
physics step. Four details follow from that:

- The first iteration without a draw is not sent, and the first one that draws again is sent twice, once
  before its draw.
- A draw that a script forces is sent as well, at that moment. If a `frame_pre_draw` handler does so under
  `--headless`, a viewer can get that state as its first one, before the finished iterations.
- Without a connected viewer an iteration that does not draw publishes nothing, so a recording to a file
  holds only drawn states.
- `RenderingServer.force_sync()` is the same call. A script that uses it in the middle of `_process`
  while the host does not draw can have that unfinished moment sent, and a viewer that was not ready again
  in time then misses the finished one. In a physics step it sends nothing.

`scripts/check-undrawn-411.ts <empty dir>` checks this on a headless host, and the live 3D runs `6` and
`6l` compare the pictures.

Not supported on 4.1.1:

| What                                                 | What happens                                                                                          |
| ---------------------------------------------------- | ----------------------------------------------------------------------------------------------------- |
| A renderer on its own thread                         | refused as `render-thread-separate`                                                                   |
| `GRC_CANVAS2D`                                       | refused by name                                                                                       |
| MultiMeshes and particles in the 2D canvas           | the item is reported as `unsupported-op`, and the rest of the stream continues                        |
| Meshes with 3D positions or normals in the 2D canvas | refused as `mesh-format`                                                                              |
| Shaders and materials under `--headless`             | the engine creates none there: items are sent without them, and no error is given                     |
| SubViewport contents                                 | the session says `"viewports": "unavailable"`                                                         |
| Resources loaded before capture, found by path       | the search is off (`census-unavailable`): a late stream can lack textures and fonts it saw only by ID |
| A shader that already existed and has a `#` line     | refused as `shader-adopt-include`                                                                     |
| CanvasTexture lookup in the engine's storage         | off (`engine-not-examined`)                                                                           |
| Audio hooks                                          | off: the audio driver ABI is not reproduced                                                           |
| Three details of injected input                      | see [Godot 4.1](../docs/input.md#godot-41)                                                            |

`GRC_CALIBRATION=<record.json>` selects the preferred offline calibration record. Its exact engine
identity must match; an unreadable, invalid or mismatched record refuses to arm. A committed offline
record, with call census where the platform supports it, stays the preferred path.

The offline tools accept macOS universal binaries with `--arch arm64` or `--arch x86_64`.
Each slice's record carries its `LC_UUID`, CPU type/subtype, slice offset/size and slice sha256;
the whole-file sha256 is informational. The reader resolves dyld rebase/bind opcodes and
64-bit chained fixups, including pure-virtual slots bound to `___cxa_pure_virtual`.
At runtime, the capture verifies the running slice's UUID and CPU identity from dyld's main-image
header and hashes that slice from the executable file. The load bias is dyld's slide; pure slots
must hold the address resolved by `dlsym(RTLD_DEFAULT, "__cxa_pure_virtual")`.
`scripts/fetch-macos-template.sh` verifies the cached stock Godot 4.5.1 release template,
or extracts it from the digest-pinned export-template archive when missing. Set
`GRC_MACOS_TEMPLATE` to override its cache path.

The pinned Godot 4.5.1 macOS release template's offline census, using LLVM 20.1.8:

| Count                                     | arm64 | x86_64 |
| ----------------------------------------- | ----- | ------ |
| RS vtable slots                           | 588   | 588    |
| Pure slots bound to `___cxa_pure_virtual` | 548   | 548    |
| Direct API calls/jumps                    | 0     | 0      |
| API guards                                | 0     | 0      |
| Indirect calls in slots 300–587           | 2327  | 1256   |
| Indirect jumps in slots 300–587           | 488   | 3      |
| Constructor calls                         | 1     | 1      |
| Vtable address references                 | 3     | 3      |
| Direct Object-prefix calls/jumps          | 6     | 6      |

On Linux and Windows x86-64 and macOS arm64/x86-64, when `GRC_CALIBRATION` is empty,
`GRC_ABI_TABLE=<table.json>` enables a fallback that derives the record from the running process's
Itanium RTTI and constant main-image data. The memory reader never writes or changes protection. For
Godot 4.5.1 use `calibration/abi/godot-4.5.1-rendering-server.json`. Derivation requires the concrete
and base type names, a unique abstract vtable and a complete match of the header's virtual-slot
pattern. It then runs the same live slot-mask and behavioural checks and hook plan as the record
path. Any derivation failure refuses with `derive-failed` and its detail; no engine memory is
written before all checks pass. A set `GRC_CALIBRATION` always takes priority over `GRC_ABI_TABLE`.
A Linux dynamically linked PIE engine whose pure slots resolve outside the executable is unsupported by live
derivation and refuses with `derive-failed`.

`result.json` and `calibration-check.json` report `calibration_source: "record"` or `"derived"`.
Derived mode reports `derive_census: "not-run"` and includes a passing informational check with that
name and detail: runtime derivation does not disassemble the executable or run a call census.
The derived record omits `devirtualized_slots` and `dropped_families` on Linux and writes empty
arrays on Windows and macOS. The macOS reader uses dyld's mapped segments and constant sections,
including `__DATA,__const` when its parent segment is writable. Its derived record leaves the
informational whole-file hash empty; the verified slice hash identifies the engine.
Windows reads sections from the loaded main module's PE headers and requires
Itanium RTTI; MSVC layouts refuse. The Windows record carries both the PE image hash and the
whole-file hash; deriving it requires the executable file to remain readable.
With `GRC_EVIDENCE_DIR` set, a successful derivation writes `derived-calibration.json` in the same
schema as `capture/tools/calibrate.py`. Use that record as the input for producing and reviewing a
committed offline record, including an offline census on supported platforms. The record's
`calibrator.version` describes its hook coverage; missing required hooks still refuse to arm.
`run-gate4.sh` accepts `--abi-table <table>` in place of `--calibration <record>` to exercise the fallback.

## Testing

- **Unit tests**: `build-capture.sh` runs the capture's ctest suite; `build-rs-net.sh` and
  `build-rs-core-ext.sh` run their crates' tests; `cargo test --offline --release` in `rs-core/`
  runs the core's tests, and `rs-core-check goldens` (built by `build-rs-core.sh`) checks it against
  the golden vectors.
- **Pure self-tests** (no engine, no lock):
  `bash render-stream/scripts/test/run-pure-self-tests.sh` runs every
  `scripts/test/self-test-*.ts` and each golden directory's `make_golden.py --check`.
- **Gate runners**: `scripts/run-gate-minus1.sh`, `run-gate0.sh` … `run-gate8.sh` and
  `run-gate55.sh` drive the fixtures through capture, reference render and receiver replay, then
  call their `check-gate*.ts` checker, which writes `result.json` and exits non-zero unless the
  gate passes. Native runners take `--extension <capture .gdextension> --calibration <record>`;
  `run-gate7.sh` runs the browser receivers over sources made by the native runners.
- **Smoke tier**: `bash render-stream/scripts/validate-increment.sh --plan` maps the
  current diff to the gates and receivers it can reach; without `--plan` it runs them.
  GPU stress is opt-in: gate 6's `gpu-heavy` calibration and leg, and `rate-uncapped`,
  are reported SKIPPED (`gpu stress: opt-in`) by default. Set `RS_GPU_STRESS=1`,
  use `run-gate6.sh --legs gpu-heavy,rate-uncapped`, or select those leaves through
  `G6C_LEGS=gpu-heavy,rate-uncapped`. Selecting the whole `g6c` group does not opt in.
  Calibration fails on unavailable or nonpositive timing and refuses iterations above
  the absolute ceiling; it never launches the gpu-heavy leg after a calibration failure.
  Device runs (`g7x`) require `RS_DEVICE_LEGS=1` or an explicit
  `validate-increment.sh --only <g7x run id>`. `remote-validate.sh --and-local` prints
  refusals for GPU stress and device legs unless these same opt-ins are present.
  Use `--plan --tier full` to inspect exclusions before running validation.

Usage, flags and environment for all of these are in [scripts/README.md](scripts/README.md).

### macOS capture test selection

Native macOS ctests use `--repeat until-pass:2`. A failed test gets one retry with
the same bounds. `m-run.json`, `validate-summary.json` and the job summary list every
retried test and both attempts' statuses and durations, including exhausted retries.
Recovered tests also appear under `known_flakes`; final ctest failures still fail the job.

The Ubuntu `macos-bundle` job prepares the digest-pinned universal release template,
both committed per-slice records and the gate −1 fixture's editor import. Each native
macOS job attaches its signed universal capture dylib and runs `lib/m1-driver.py` through
`lib/m-run.py --runtime-bundle`: control, validate, arm, refuse-shift and refuse-image.
The template runs directly with `--headless --path`, without patching or re-signing it.
The arm leg requires ColorRect and Label capture and disarm while the process is running.
The negative tests shift the record's prefix/slots by one and change the record's slice
SHA-256 identity, respectively; neither changes the running template. Darwin validates
15 calibration checks plus `hook_plan` (the Linux/Windows fingerprint sequences have
13 calibration checks). Each job uses its native stock record, with no Rosetta fallback.
Passing and failing runtime evidence is retained under the job artifact's `m1/` directory.

The two `macos-live` jobs use the native capture and net dylibs with the stock template,
a separate imported tag-scene fixture and the browser client core. Each uses Chrome for
Testing 148.0.7778.96 (`mac-arm64` or `mac-x64`) with SwiftShader and verifies the full
browser version over CDP. `fetch-cft-macos.py` checks both the official zip and inner
executable SHA-256 before extraction. A missing or mismatched pin fails closed.

The default live run covers ws, WebTransport through `auto`, and the wrong-hash and
no-WebTransport fallbacks. Negative tests reject a wrong hash and a wrong token.
Every page must end and its recording must match the host tap byte for byte. Live
legs have no retry. Evidence, including a validation summary on launch failure, is
retained in `job-macos-live-<arch>`. A separate host checks a late join after the
first page applies 30 transactions. Another host runs the checker's opt-in wss
leg with a per-run certificate and SPKI pin. Its private key stays outside the
uploaded artifact tree and is removed on success or failure.

For a local Linux control, build the capture, then run:

```sh
python3 -I -B $S/lib/m1-bundle.py --target linux --out "$PWD/.local/mruntime"
for leg in control validate arm refuse-shift refuse-image; do
  python3 -I -B "$PWD/.local/mruntime/m1/m1-driver.py" \
    --config "$PWD/.local/mruntime/m1/m1.json" --leg "$leg" || break
done
```

The same bundle also carries the Windows file-sink leg table and its imported gate 0,
g1a, g2a and g8t fixtures. `lib/mfile-driver.py` reuses the Windows driver for Linux and
each native macOS slice. All 22 headless capture legs run twice; the g8 workers legs
`gate8/workers/capture` and `gate8/workers/sabotage-publish-before-ready/capture` are
excluded because publication follows worker-thread wall-clock readiness. Rendered,
receiver and decode-cost legs remain outside this file-sink comparison.

The Ubuntu `macos-bundle` job records both Linux references. The required Ubuntu
`macos-equiv` job uses `cmp-rec.ts` to compare both repeats on each native slice and
all four Linux/macOS repeat pairs. Every expected recording must be present, with
no extra recordings. Resource-store bytes and fixture step schedules must agree.
Missing native artifacts fail the gate. Both sinks from a separate macOS
`GRC_TEXTURE_DECODE=off` negative test must differ in decoded content from Linux's
engine-decode captures; missing or corrupt recordings do not count as detection.

The comparison uses the existing Windows masks, with no additional macOS mask:

| Mask                                                                   | Reason                                                                              |
| ---------------------------------------------------------------------- | ----------------------------------------------------------------------------------- |
| Session `session_id` and `stream.stream_id`                            | Each capture creates fresh run identifiers.                                         |
| Session `engine.sha256` (cross-platform pairs only)                    | The pinned Linux executable and native macOS slices have distinct identities.       |
| End timing statistics (`encode_ns_total`, `snapshot_ns_total`)         | These measure elapsed execution time.                                               |
| End byte accounting allowed by `cmp-rec.ts` for session length changes | Different identity lengths may change accounting, without changing content records. |

Every other differing record retains its index and field paths in `m-equiv.json`
and the failing evidence. A content difference requires investigation; do not add a
mask for it. Run `mfile-linux-ref.sh --out <absolute-output>` for local Linux repeats.
Use `mfile-driver.py --check-against-runner <gate-output>` with an imported bundle's
config and `--gate` to check the leg table's environment and arguments against the
corresponding gate runner.

The `macos` remote job runs the native slice of the signed universal test bundle on each
architecture. Alongside the codec, ABI and Darwin platform tests, it runs `rs_ws`,
`rs_carrier_set`, `rs_texture_cache` and `rs_publish`. The publisher checks writer
`FD_CLOEXEC` through libproc on Darwin and procfs on Linux. TLS cases within `rs_ws` are
skipped because this capture-only bundle has neither the net module nor an OpenSSL client;
they require the separate net-module validation.

`rs_sigpipe` resets loopback peers and checks that accepted and connected sockets, for both
IPv4 and IPv6, return `EPIPE` without terminating. `rs_sigpipe_no_nosigpipe` compiles the
Darwin backend with the test-only `GRC_TEST_NO_NOSIGPIPE` switch. Each child must terminate
from `SIGPIPE` (shell status 141). The parent resets the signal disposition and unblocks it
before each case, consumes the reset before sending, and checks the actual terminating signal.
This switch is never defined for the capture library.

The common CMake file's `grc_linux_only` calls describe exclusions from the Windows bundle.
They are not Darwin capability checks. The macOS selection reviews those targets separately:

| Common target(s)                                      | macOS selection and reason                                                                                    |
| ----------------------------------------------------- | ------------------------------------------------------------------------------------------------------------- |
| `abi_table`, `pe_image_test`, `calib_pe_checks_test`  | Deferred: offline PE fixtures belong to calibration validation.                                               |
| `calib_derive`, `calib_derive_files`                  | Deferred: offline ELF/PE derivation fixtures; live Mach-O identity is not yet supported.                      |
| `calib_fingerprint_test`                              | Linux only: ELF/procfs fault injection uses GNU linker wrapping; Darwin has its own refusal test.             |
| `rs_publish_test`                                     | Enabled: POSIX files and golden data work on Darwin; descriptor enumeration uses libproc.                     |
| `rs_track_test`                                       | Deferred: eligible POSIX transport suite, beyond the capture platform tests selected here.                    |
| `rs_carrier_ext_test`                                 | Deferred: Darwin supports dlopen/RTLD_NOLOAD; consumer registration validation is separate.                   |
| `rs_ws_echo`                                          | Deferred: helper for engine/Node interop runners, not a ctest.                                                |
| `rs_live_test`, `rs_live_window_test`, `rs_live_host` | Deferred: live-host/session integration and interop helpers are separate from the selected platform suites.   |
| `rs_live_coding_tool`                                 | Deferred: sh/cmp exist on Darwin; coded-recording golden comparisons are separate from platform validation.   |
| `rs_item_meta_reentry_source`                         | Deferred: source-tree inspection, independent of the Darwin backend.                                          |
| `rs_sha256_bench`, `rs_registry_bench`                | Deferred: benchmarks, not ctests.                                                                             |
| `rs_texture_release_test`                             | Deferred: contains a wall-clock cost assertion unsuitable for hosted-runner correctness validation.           |
| `rs_vtable_test`, `rs_standby_test`                   | Deferred: fake-vtable dispatch/source inspection; the native ABI convention probe runs on both architectures. |
| `rs_basis_encode_test`                                | Enabled: engine-free encoder test, with architecture-specific SIMD selection.                                 |
| `rs_basis_level_bench`                                | Deferred: benchmark, not a ctest.                                                                             |
| `rs_basis_roundtrip`                                  | Deferred: requires Godot and a renderer runner; the capture tests are engine-free.                            |
| `rs_setting_test`                                     | Enabled: Darwin supports setenv.                                                                              |
| `rs_warm_test`, `rs_evict_test`                       | Deferred: engine-free policy suites, beyond the selected platform validation.                                 |

## Wire specs

[render-stream/24](protocol/render-stream.md) specifies the canvas stream, including recording
framing, live transport, resource delivery and feature negotiation. The host and receivers use
this version. [Audio](protocol/render-stream-audio-1.md) has its own wire spec.
