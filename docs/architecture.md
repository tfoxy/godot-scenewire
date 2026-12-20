# Architecture

Scenewire mirrors the canvas of a running Godot game and sends it to receivers that render it on their own devices.

1. The GDExtension in [`capture/`](../render-stream/capture/) observes Godot's RenderingServer calls and turns the mirrored canvas state into versioned stream transactions. The host can serve a live session or write a recording.
2. The [shared Rust core](../render-stream/rs-core/) decodes and validates transactions and resolves retained state into a draw list. The [native receiver](../render-stream/receiver/README.md) uses the core through its C API and replays draws on Godot's RenderingServer.
3. The browser client uses [`rs-gsw-wasm`](../render-stream/web/gsw-rs/) to run the core and the [Rust canvas executor](../packages/canvas-rs/rust-prototype/README.md) in WebAssembly. The [TypeScript client](../packages/render-stream-client/README.md) manages the live session and presentation.

The capture's [network module](../render-stream/rs-net/) adds optional WebTransport and TLS. The direct-peer package provides WebRTC data channels to an ICE-lite peer. The [input protocol](input.md) carries keyboard, gamepad and pointer events back to the game.

The [wire specs](../render-stream/protocol/) define the contracts between capture and receivers. The [validation runners](../render-stream/scripts/README.md) exercise those contracts with recordings and live sessions.

## Following a canvas mesh

A mesh has two parts on the wire. The [mesh entry](../render-stream/protocol/render-stream.md#meshes) describes its surfaces. The surface bytes travel separately. To trace a missing mesh, first check which kind of surface the capture sent.

1. **Capture.** [RenderingServer hooks](../render-stream/capture/src/hooks_meshes.cpp) feed the [mesh mirror](../render-stream/capture/src/rs_mirror_meshes.cpp). The mirror maps engine RIDs to stream IDs and records [surface metadata](../render-stream/capture/src/rs2_snapshot_mesh.h).
2. **Encoding.** For a static surface, [the payload encoder](../render-stream/capture/src/rs_mesh_payload.cpp) builds a GRM1 payload. Its hash identifies the resource. For a dynamic surface, [the transaction encoder](../render-stream/capture/src/rs2_codec.cpp) writes the body into `mesh_u8` or reuses the base transaction’s bytes in a patch.
3. **Decoding.** In the shared Rust core, [metadata checks](../render-stream/rs-core/src/meta/resources.rs) validate the entry. [The mesh decoder](../render-stream/rs-core/src/payload/mesh.rs) handles both full payloads and raw bodies. [Transaction application](../render-stream/rs-core/src/validate/apply_tx.rs) updates the [resolved meshes](../render-stream/rs-core/src/state/mesh.rs).
4. **Drawing.** The [native planner](../render-stream/rs-core-capi/src/plan/geometry.rs) emits operations such as `MeshAddSurface`. The [Godot adapter](../render-stream/receiver/ext/rs_core_ext.cpp) executes them. In the browser, [mesh residency](../render-stream/rs-core/src/apply/meshes.rs) tracks uploads and [command lowering](../render-stream/rs-core/src/apply/lower.rs) converts `Command::Mesh` into canvas geometry.

To check decoding without drawing a frame, build `rs-core-check` in release mode and run `render-stream/rs-core/target/release/rs-core-check goldens --dir render-stream/protocol --only 24` from the repository root. The [Rust golden checks](../render-stream/rs-core/src/goldens.rs) use the [version 24 fixtures](../render-stream/protocol/golden-24/). The [TypeScript reference decoder](../render-stream/scripts/lib/render-stream-2.ts) independently checks 2D recordings. Both production receivers use Rust.

## Following a viewport's 3D flag

1. **Capture and adoption.** The [hook state](../render-stream/capture/src/hooks_state.cpp) keeps instance-to-scenario membership and per-scenario counts. The [viewport hooks](../render-stream/capture/src/hooks_viewports.cpp) update membership on `instance_set_scenario`, including in [standby](../render-stream/capture/src/rs_standby.cpp), and forward camera, scenario and 3D-disable changes while streaming. When capture starts, [`hooks_seed_mirror_scenarios`](../render-stream/capture/src/hooks.cpp) calls `seed_scenario_instances` before the adoption walk. [Viewport adoption](../render-stream/capture/src/rs_adopt.cpp) reads the camera, scenario and 3D-disable state and checks the recorded membership.
2. **Mirror.** [`update_3d`](../render-stream/capture/src/rs_mirror_surfaces.cpp) sets the current `renders_3d` flag for a non-root viewport when it has a camera, 3D is enabled and its scenario contains an instance. A camera over an empty scenario leaves the flag false. The first instance entering or the last one leaving triggers recomputation. Disabling 3D, detaching the camera, or [freeing the last instance or its scenario](../render-stream/capture/src/rs_mirror.cpp) can clear the flag. The `renders_3d` statistic counts each viewport once, the first time its flag becomes true. The `viewport-3d` unsupported reason stays recorded for the session even after the flag clears.
3. **Wire and resolved state.** The [transaction encoder](../render-stream/capture/src/rs2_codec.cpp) writes `renders_3d` as a Boolean in each emitted viewport entry. The Rust core [checks the metadata](../render-stream/rs-core/src/meta/instances.rs), and [transaction application](../render-stream/rs-core/src/validate/apply_tx.rs) copies the flag into the [resolved viewport](../render-stream/rs-core/src/state/viewport.rs).

[`test_3d_hdr_msaa`](../render-stream/capture/test/rs_mirror_viewport_test.cpp) covers the empty scenario, membership changes, disable and free, and the sticky reason and ever-seen count.
