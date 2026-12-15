# render-stream/capture

The Godot extension (a GDExtension plus the hooks it installs) that records what a running game draws and
publishes it as render-stream records. Build it with `render-stream/scripts/build-capture.sh`; tests are in
`test/` and run through ctest.

## What lives where (`src/`)

| Files                                                                                                        | Owns                                                                                                                    |
| ------------------------------------------------------------------------------------------------------------ | ----------------------------------------------------------------------------------------------------------------------- |
| `entry.cpp`                                                                                                  | GDExtension entry point, the arming decision, stream start and stop, the per-frame callback, evidence files, live setup |
| `hooks.cpp`, `vtable.*`, `iface.*`                                                                           | The recording hooks on the engine's rendering server, shadow vtables, the GDExtension C interface subset                |
| `calib*.cpp`, `macho_image.*`, `pe_image.*`, `rs_canvas_texture_derive.*`                                    | Calibration records, process fingerprints and the live checks that gate any write into engine memory                    |
| `rs_registry.*`, `rs_adopt.*`, `rs_reload.*`, `rs_warm.*`, `rs_standby.*`                                    | The late-arm resource registry and arm-time adoption of existing resources                                              |
| `rs2_codec.*`, `rs2_diff.*`, `rs13_predict.*`, `rs_publish.*`, `rs_item_meta*.*`, `rs_gate8_policy.*`        | Wire encoding, diffing, record sinks, item metadata and the policy that selects the wire features                       |
| `rs_texture_*.*`, `rs_basis_encode.*`, `rs_payload_rest.*`, `rs_hold.*`, `rs_evict.*`, `rs_resource_store.*` | Texture delivery, encoding, the cache, payloads at rest, the content-addressed store                                    |
| `rs_live*.*`, `rs_ws.*`, `rs_http_coding.*`, `rs_expose.*`, `rs_carrier*.*`, `rs_net_module.*`               | Live delivery: credit windows, the WebSocket server, carriers, exposure policy                                          |
| `rs_tracks*.*`, `rs_track_caps.*`, `rs_audio*.*`, `audio_driver_*.*`, `grc_audio_*.h`                        | Tracks (input, audio, others) and the audio capture path                                                                |
| `rs_tweens*.*`, `rs_flipbooks*.*`, `rs_hints.*`                                                              | Client-side tweens and flip-books, and resource hints                                                                   |
| `rs_capture_*.*`, `rs_root_query.*`, `rs_variant.*`, `rs_setting.*`, `rs_platform_*.*`                       | The engine-facing capture API class, root viewport query, variant helpers, settings and environment reads, OS shims     |
| `report.*`, `rs_histogram.*`, `rs_resource_log.*`                                                            | JSON writer and evidence helpers, histograms, the resource log                                                          |

`cmake/capture-sources.cmake` lists the library's sources. Tests that read a source file by path
(`test/*-source-test.py`, `rs_detach_release`, `rs_standby`) name it in `CMakeLists.txt` or in the script.

## The retained canvas mirror

| Source                    | Owns                                                                                                  |
| ------------------------- | ----------------------------------------------------------------------------------------------------- |
| `rs_mirror.cpp`           | Session setup, process-wide mirror, canvas and item state, and basic drawing commands                 |
| `rs_mirror_textures.cpp`  | Textures and proxies, textured drawing commands, texture filtering, texture adoption and placeholders |
| `rs_mirror_meshes.cpp`    | Meshes, mesh surfaces and multimeshes                                                                 |
| `rs_mirror_particles.cpp` | Particle emitters and particle commands                                                               |
| `rs_mirror_materials.cpp` | Canvas textures, shaders, materials, and shader and material adoption                                 |
| `rs_mirror_publish.cpp`   | Published item and canvas state, full walks and shadow comparisons                                    |
| `rs_mirror_snapshot.cpp`  | Snapshot assembly, resource publication and resource recovery                                         |
| `rs_mirror_surfaces.cpp`  | Viewport surfaces, render targets and viewport 3D state                                               |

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

## Finding an entry point

The big files are searched by symbol, not by line number. One narrow search finds the definition:
`rg -n -m1 'void stream_start(' src/entry.cpp`.

| To change                                            | Symbol                                               | File                |
| ---------------------------------------------------- | ---------------------------------------------------- | ------------------- |
| Whether and how the capture arms                     | `attempt(const char *phase)`                         | `entry.cpp`         |
| Per-frame work                                       | `on_frame()`                                         | `entry.cpp`         |
| What a stream turns on (policies, workers, carriers) | `stream_start()`                                     | `entry.cpp`         |
| Evidence files                                       | `emit(`, `emit_at_rest()`                            | `entry.cpp`         |
| Perf counters and timeline                           | `perf_arm()`                                         | `entry.cpp`         |
| Live listeners, drain, close                         | `live_drain(`, `live_close_begin()`, `live_finish(`  | `entry.cpp`         |
| Track credentials and tracks                         | `tracks_write_credentials(`, `refresh_live_tracks()` | `entry.cpp`         |
| Item metadata grant                                  | `item_meta_configure()`                              | `entry.cpp`         |
| Resource hints                                       | `hints_start()`                                      | `entry.cpp`         |
| Texture preparation                                  | `texture_prepare_emit(`                              | `entry.cpp`         |
| Re-arm and release                                   | `rearm_kept_release()`                               | `entry.cpp`         |
| Teardown                                             | `deinitialize(`                                      | `entry.cpp`         |
| Which engine functions are hooked                    | `kSpecs`                                             | `hooks.cpp`         |
| A texture hook                                       | `texture_2d_create`                                  | `hooks.cpp`         |
| Registry on resource creation                        | `registry_create`                                    | `hooks.cpp`         |
| Live frame delivery                                  | `on_frame_shared`                                    | `rs_live_frame.cpp` |
| Reset the canvas mirror                              | `Mirror::reset()`                                    | `rs_mirror.cpp`     |
| Arm-time adoption                                    | `adopt_resources_begin`                              | `rs_adopt.cpp`      |
| Track hub                                            | `TrackHub::`                                         | `rs_tracks.cpp`     |

## Reading this directory

- `entry.cpp`, `hooks.cpp` and `rs_adopt.cpp` are thousands of lines. Search the
  symbol first (`rg -n -m1 <symbol> <file>`), then read that function's range, not the file.
- For other searches use `rg -l` or `rg -c` first, name one file, and cap with `-m`.
- Build output goes to a log; read its tail.
- `CMakeLists.txt` is long. Search the target or test name, then read around it.
