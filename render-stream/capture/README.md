# render-stream/capture

The Godot extension (a GDExtension plus the hooks it installs) that records what a running game draws and
publishes it as render-stream records. Build it with `render-stream/scripts/build-capture.sh`; tests are in
`test/` and run through ctest.

## Build output paths

Capture and rs-net both accept `--no-dev-paths`. Use the same mode for both builds so
the capture can load the net module from its own build tree.

| Target       | Default capture directory | Capture directory with `--no-dev-paths` |
| ------------ | ------------------------- | --------------------------------------- |
| Linux        | `build/`                  | `build/no-dev-paths/`                   |
| Linux libc++ | `build-libcxx/`           | `build-libcxx/no-dev-paths/`            |
| Windows      | `build-windows/`          | `build-windows/no-dev-paths/`           |
| macOS        | `build/macos/`            | `build/macos/no-dev-paths/`             |

The directories are relative to `render-stream/capture/`. In the default Linux
toolchain's build directory, rs-net installs `librender_stream_net.so`. The Windows
build installs `rs-net/render_stream_net.dll` and stages a copy in `bundle/bin/`
beside the capture DLL. The macOS build installs `bundle/librender_stream_net.dylib`.
Each rs-net install records the mode in the `dev_paths` field of `rs-net-build.json`
beside the library.

## What lives where (`src/`)

| Files                                                                                                                       | Owns                                                                                                                                                      |
| --------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `entry*.cpp`, `entry_internal.h`                                                                                            | GDExtension entry point, the arming decision, stream start and stop, the per-frame callback, evidence files, live setup                                   |
| `hooks*.*`, `vtable.*`, `iface.*`                                                                                           | The recording hooks on the engine's rendering server, shadow vtables, the GDExtension C interface subset                                                  |
| `calib*.cpp`, `macho_image.*`, `pe_image.*`, `rs_canvas_texture_derive.*`                                                   | Calibration records, process fingerprints and the live checks that gate any write into engine memory                                                      |
| `rs_registry.*`, `rs_adopt*.*`, `rs_reload.*`, `rs_warm.*`, `rs_standby.*`                                                  | The late-arm resource registry and arm-time adoption of existing resources                                                                                |
| `rs2_codec.*`, `rs2_diff.*`, `rs13_predict.*`, `rs_publish.*`, `rs_item_meta*.*`, `rs_gate8_policy.*`                       | Wire encoding, diffing, record sinks, item metadata and the policy that selects the wire features                                                         |
| `rs_texture_*.*`, `rs_basis_encode.*`, `rs_astc_*.*`, `rs_payload_rest.*`, `rs_hold.*`, `rs_evict.*`, `rs_resource_store.*` | Texture delivery, encoding, the cache, payloads at rest, the content-addressed store                                                                      |
| `rs_live*.*`, `rs_ws.*`, `rs_http_coding.*`, `rs_expose.*`, `rs_carrier*.*`, `rs_net_module.*`                              | Live delivery: credit windows, the WebSocket server, carriers, exposure policy                                                                            |
| `rs_tracks*.*`, `rs_track_caps.*`, `rs_audio*.*`, `audio_driver_*.*`, `grc_audio_*.h`                                       | Tracks (input, audio, others) and the audio capture path                                                                                                  |
| `rs_globals.*`, `rs_project_globals.*`                                                                                      | `GRC_CANVAS2D` global shader parameters: declarations, values and overrides with Godot's casts, and the project settings read under `GRC_GLOBALS=project` |
| `rs_tweens*.*`, `rs_flipbooks*.*`, `rs_hints.*`                                                                             | Client-side tweens and flip-books, and resource hints                                                                                                     |
| `rs_capture_*.*`, `rs_root_query.*`, `rs_variant.*`, `rs_setting.*`, `rs_platform_*.*`                                      | The engine-facing capture API class, root viewport query, variant helpers, settings and environment reads, OS shims                                       |
| `report.*`, `rs_histogram.*`, `rs_resource_log.*`                                                                           | JSON writer and evidence helpers, histograms, the resource log                                                                                            |

`cmake/capture-sources.cmake` lists the library's sources. Tests that read a source file by path
(`test/*-source-test.py`, `rs_detach_release`, `rs_standby`) name it in `CMakeLists.txt` or in the script.

## The retained canvas mirror

| Source                    | Owns                                                                                                                        |
| ------------------------- | --------------------------------------------------------------------------------------------------------------------------- |
| `rs_mirror.cpp`           | Session setup, process-wide mirror, canvas and item state, and basic drawing commands                                       |
| `rs_mirror_textures.cpp`  | Textures and proxies, textured drawing commands, texture filtering, texture adoption and placeholders                       |
| `rs_mirror_meshes.cpp`    | Meshes, mesh surfaces and multimeshes                                                                                       |
| `rs_mirror_particles.cpp` | Particle emitters and particle commands                                                                                     |
| `rs_mirror_materials.cpp` | Canvas textures with their maps and shading, shaders, materials, global shader parameters, and shader and material adoption |
| `rs_mirror_publish.cpp`   | Published item and canvas state, full walks and shadow comparisons                                                          |
| `rs_mirror_snapshot.cpp`  | Snapshot assembly, resource publication and resource recovery                                                               |
| `rs_mirror_surfaces.cpp`  | Viewport surfaces, render targets and viewport 3D state                                                                     |

`rs_mirror_internal.h` defines the shared helpers and nine inline member functions used by the mirror sources.
`rs_mirror.h` defines `peek_item` and `queue_proxy_use` inline so the wrappers in that header can call them.

## The live hub

| Source                    | Owns                                                                                                                                                               |
| ------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `rs_live.cpp`             | Compact JSON line messages, the control-message parser and `parse_control`, the transport adapter, latency statistics, and formation defaults                      |
| `rs_live_connections.cpp` | Hub construction, connection lookup and close, `on_event`, `handle_text`, viewer queries, delivery and send schedules, and HTTP resource requests                  |
| `rs_live_formation.cpp`   | Transaction coding memos, `send_transaction`, the `form_*` steps, previews, hints, `run_job`, `complete`, and `submit_batch`                                       |
| `rs_live_frame.cpp`       | Presentation and session template changes, `sync`, frame logs, `on_frame` and `on_frame_shared`, `finish`, hold and payload views, summaries, and the latency file |

`rs_live_internal.h` holds Hub's nested types, the shared JSON-line helpers, and three inline member definitions.

## The entry point

| Source               | Owns                                                                                        |
| -------------------- | ------------------------------------------------------------------------------------------- |
| `entry.cpp`          | GDExtension registration, initialization, startup, and release of resources kept for re-arm |
| `entry_state.cpp`    | Shared state and helpers for environment reads, sizing, sabotage settings, and live tokens  |
| `entry_start.cpp`    | Stream startup, policy parsing, and carrier setup                                           |
| `entry_frame.cpp`    | Frame callbacks, stream publication, API arm and disarm, shutdown, and detach               |
| `entry_arm.cpp`      | Arming checks and decisions, capture API dispatch, and attachment setup                     |
| `entry_evidence.cpp` | Evidence files, resource and thread accounting, geometry, and particle logs                 |
| `entry_perf.cpp`     | Performance timeline, performance reporting, and swap-cycle sampling                        |
| `entry_live.cpp`     | Live delivery, carriers, tracks, connection close, and hold policy                          |
| `entry_hints.cpp`    | Resource logs, item metadata, and resource hints                                            |
| `entry_finish.cpp`   | File sinks, sibling workers, encoder and stream finalization, and at-rest evidence          |

`entry_internal.h` holds the shared types, the `extern` state declarations, and eight inline helpers.

## Arm-time adoption

| Source                   | Owns                                                                                                                                           |
| ------------------------ | ---------------------------------------------------------------------------------------------------------------------------------------------- |
| `rs_adopt.cpp`           | Engine-free adoption plan application, the canvas and viewport walks, and the arm-time pass                                                    |
| `rs_adopt_state.cpp`     | Shared state and variables with startup initialization or destruction                                                                          |
| `rs_adopt_census.cpp`    | Font and theme census, census walks, and census queries                                                                                        |
| `rs_adopt_textures.cpp`  | Texture, CanvasTexture, proxy, mesh and multimesh adoption, texture reload, atlas lookup, and refusal records                                  |
| `rs_adopt_resources.cpp` | Resource staging and adoption, off-main queues and frame drains, texture proofs, warm and reload passes, eviction, and restore                 |
| `rs_adopt_materials.cpp` | Uniforms, the node map and node-added hook, shader descriptors, material and shader adoption, instance parameters, and global sampler textures |
| `rs_adopt_particles.cpp` | Process materials, the pre-draw pump, and adoption of emitters created before arm                                                              |
| `rs_adopt_nodes.cpp`     | Item identity, mouse-filter watches, adoption release and reset, and viewport textures reached through nodes                                   |

`rs_adopt_internal.h` holds the shared types, the `extern` state declarations, and 19 inline helpers.

## The hooks

| Source                | Owns                                                                                                                                            |
| --------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------- |
| `hooks.cpp`           | Hook planning, image bindings, placeholders, `OffmainGuard`, test controls, counter access, and resource adoption, release, and reset           |
| `hooks_state.cpp`     | Shared state, startup initialization, and the `kSpecs` hook table                                                                               |
| `hooks_canvas.cpp`    | Canvas item creation, clearing, drawing and setters, and their capture helpers                                                                  |
| `hooks_textures.cpp`  | Texture payloads and their worker, texture and CanvasTexture hooks, and texture cache reporting                                                 |
| `hooks_meshes.cpp`    | Mesh payloads, mesh hooks, and mesh adoption                                                                                                    |
| `hooks_materials.cpp` | Shader and material hooks, shader source and material parameter capture, canvas modulation, light attachment, and global shader parameter calls |
| `hooks_viewports.cpp` | Viewport and canvas hooks, texture proxies, scenarios, and the draw hook                                                                        |
| `hooks_particles.cpp` | Multimesh and particle hooks and their recording helpers                                                                                        |
| `hooks_lean.cpp`      | Registry-only thunks and the hooks shared by both thunk kinds                                                                                   |
| `hooks_json.cpp`      | Counter snapshots and JSON writers                                                                                                              |

`hooks_internal.h` holds the shared types, `extern` state declarations, `thunk_ptr` declarations,
and 24 inline helpers. The source file that defines a hook also defines its `thunk_ptr<Id>()`.
`kSpecs` takes the hook's `AttachmentThunk` through that accessor so the thunk can inline the
hook in the same translation unit.

## Finding an entry point

Search for a definition by symbol with `rg -n -m1 -F 'void stream_start(' src/entry_start.cpp`.

| To change                                            | Symbol                                                 | File                     |
| ---------------------------------------------------- | ------------------------------------------------------ | ------------------------ |
| Whether and how the capture arms                     | `attempt(const char *phase)`                           | `entry_arm.cpp`          |
| Per-frame work                                       | `on_frame()`                                           | `entry_frame.cpp`        |
| What a stream turns on (policies, workers, carriers) | `stream_start()`                                       | `entry_start.cpp`        |
| Evidence files                                       | `emit(`                                                | `entry_evidence.cpp`     |
| At-rest evidence                                     | `emit_at_rest()`                                       | `entry_finish.cpp`       |
| Start performance counters and timeline              | `perf_arm()`                                           | `entry_frame.cpp`        |
| Live listeners, drain, close                         | `live_drain(`, `live_close_begin()`                    | `entry_live.cpp`         |
| Live shutdown and linger                             | `live_finish(`, `live_close_and_stop(`, `live_linger(` | `entry_frame.cpp`        |
| Track credentials and tracks                         | `tracks_write_credentials(`, `refresh_live_tracks()`   | `entry_live.cpp`         |
| Item metadata grant                                  | `item_meta_configure()`                                | `entry_hints.cpp`        |
| Resource hints                                       | `hints_start()`                                        | `entry_hints.cpp`        |
| Texture preparation                                  | `texture_prepare_emit(`                                | `entry_finish.cpp`       |
| Re-arm and release                                   | `rearm_kept_release()`                                 | `entry.cpp`              |
| Teardown                                             | `deinitialize(`                                        | `entry_frame.cpp`        |
| Which engine functions are hooked                    | `kSpecs`                                               | `hooks_state.cpp`        |
| A texture hook                                       | `hook_texture_2d_create`                               | `hooks_textures.cpp`     |
| Registry on resource creation                        | `registry_create`                                      | `hooks_internal.h`       |
| Recording `canvas_item_add_rect`                     | `hook_add_rect`                                        | `hooks_canvas.cpp`       |
| Planning which hooks to attach                       | `hooks_plan`                                           | `hooks.cpp`              |
| Live frame delivery                                  | `on_frame_shared`                                      | `rs_live_frame.cpp`      |
| Reset the canvas mirror                              | `Mirror::reset()`                                      | `rs_mirror.cpp`          |
| Arm-time adoption                                    | `adopt_at_arm`                                         | `rs_adopt.cpp`           |
| Resource adoption setup                              | `adopt_resources_begin`                                | `rs_adopt_resources.cpp` |
| Materializing referenced resources                   | `materialize(`                                         | `rs_adopt_resources.cpp` |
| Per-frame adoption drain                             | `adopt_frame_drain`                                    | `rs_adopt_resources.cpp` |
| Material adoption at arm                             | `adopt_materials_at_arm`                               | `rs_adopt_materials.cpp` |
| Particle adoption                                    | `adopt_particles_resolve`                              | `rs_adopt_particles.cpp` |
| Item identity                                        | `item_identity`                                        | `rs_adopt_nodes.cpp`     |
| Track hub                                            | `TrackHub::`                                           | `rs_tracks.cpp`          |

## Reading this directory

- The hooks files are each at most 1,800 lines. Search the symbol first
  (`rg -n -m1 <symbol> <file>`), then read the function's range.
- For other searches use `rg -l` or `rg -c` first, name one file, and cap with `-m`.
- Build output goes to a log; read its tail.
- `CMakeLists.txt` is long. Search the target or test name, then read around it.
