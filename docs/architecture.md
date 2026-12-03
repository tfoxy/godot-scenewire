# Architecture

Scenewire mirrors the canvas of a running Godot game and sends it to receivers that render it on their own devices.

1. The GDExtension in [`capture/`](../render-stream/capture/) observes Godot's RenderingServer calls and turns the mirrored canvas state into versioned stream transactions. The host can serve a live session or write a recording.
2. The [shared Rust core](../render-stream/rs-core/) decodes and validates transactions and resolves retained state into a draw list. The [native receiver](../render-stream/receiver/README.md) uses the core through its C API and replays draws on Godot's RenderingServer. Its web export runs the same receiver in the browser.
3. The browser canvas receiver uses [`rs-gsw-wasm`](../render-stream/web/gsw-rs/) to run the core and the [Rust canvas executor](../packages/canvas-rs/rust-prototype/README.md) in WebAssembly. The [TypeScript client](../packages/render-stream-client/README.md) manages the live session and presentation.

The capture's [network module](../render-stream/rs-net/) adds optional WebTransport and TLS. The direct-peer package provides WebRTC data channels to an ICE-lite peer. The [input protocol](input.md) carries keyboard, gamepad and pointer events back to the game.

The [wire specs](../render-stream/protocol/) define the contracts between capture and receivers. The [validation runners](../render-stream/scripts/README.md) exercise those contracts with recordings and live sessions.
