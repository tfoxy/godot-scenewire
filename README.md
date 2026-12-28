# Scenewire

Scenewire streams a running Godot game to other devices. Instead of encoding the screen as video, it captures what the engine draws and sends those drawing instructions, and each receiver draws the picture again on its own screen. The picture stays sharp at the receiver's resolution, the stream needs little bandwidth, and players can send keyboard, gamepad and pointer input back to the game.

Scenewire works with 2D games today: everything Godot draws on its 2D canvas, including Control-based UI. Support for 3D games is planned.

Looking for a way to render Godot scene files on the web? That is [godot-scene-web](https://github.com/tfoxy/godot-scene-web), which split off from this repository in December 2026.

## Who uses it

[STS2 Couch Co-op](https://github.com/tfoxy/sts2-couch-coop) is a Slay the Spire 2 mod that lets several people play one game together from their own phones and browsers. It streams the game to each player with Scenewire.

## How it works

1. **Capture.** A GDExtension loaded by the game watches the calls the game makes to Godot's `RenderingServer` and keeps a copy of the canvas. It works with games exported with the official, unmodified Godot 4.5.1 release templates on Windows, Linux and macOS, and the game can run headless, with no window or GPU work.
2. **Stream.** The capture sends changes to that copy over a [versioned wire protocol](render-stream/protocol/), live over WebSocket (optionally WebTransport or WebRTC) or into a recording file. It can also carry the game's audio.
3. **Receive.** A browser client draws the stream with WebGL2, and the native receiver draws it with Godot 4.8. Both decode it with the same Rust core. The game stays on Godot 4.5.1.

[Architecture](docs/architecture.md) explains the parts in more detail, and [Running the capture on a streaming host](render-stream/protocol/streaming-host.md) is the guide for embedding the capture in a game.

## Status

Scenewire is young. The wire protocol and the package APIs still change between releases, and the JavaScript packages are not published to npm: projects that use Scenewire build it from source. Issues and questions are welcome.

## Downloads

Windows builds of the capture extension and its optional network and audio modules are published on [GitHub releases](https://github.com/tfoxy/godot-scenewire/releases), with checksums and the licences of every bundled component. Code signing for these DLLs is provided free by [SignPath.io](https://about.signpath.io/), with a certificate by the [SignPath Foundation](https://signpath.org/). Releases made before code signing is enabled are unsigned; each package's `manifest.json` says which. The [Code signing policy](docs/code-signing.md) explains what is signed and how to check a download.

## Repository layout

- [`render-stream/`](render-stream/README.md): the capture GDExtension, the shared Rust core, the network module, the native receiver, the protocol specs, and the build and test scripts.
- [`packages/render-stream-client`](packages/render-stream-client/README.md): the browser client, which runs the Rust core compiled to WebAssembly.
- `packages/input`: captures keyboard, gamepad and pointer input in the browser and encodes it in Godot's terms ([input protocol](docs/input.md)).
- `packages/direct-peer`: WebRTC data channels between a browser and the game, without a separate server.
- [`packages/canvas-rs`](packages/canvas-rs/rust-prototype/README.md): the Rust canvas renderer the browser client draws with.
- `packages/browser-harness`: browser and image-comparison tools for the tests and benchmarks.

## Building

The tools are managed with [mise](https://mise.jdx.dev/). From the repository root:

```bash
mise exec -- pnpm install --frozen-lockfile
mise exec -- pnpm test
mise exec -- pnpm build
```

The capture extension, the receivers and the integration checks have their own build scripts and prerequisites. See [render-stream](render-stream/README.md) and [Build and validation scripts](render-stream/scripts/README.md).

## Docs

- [Architecture](docs/architecture.md)
- [Running the capture on a streaming host](render-stream/protocol/streaming-host.md)
- [Render-stream protocol versions](render-stream/protocol/)
- [Input protocol (`gsw-input/1`)](docs/input.md)
- [Code signing policy](docs/code-signing.md)
- [Commits and releases](docs/commit-and-release.md)
- [Changelog](CHANGELOG.md)

## Contributing

Small, focused bug-fix PRs are welcome. Please discuss features and larger changes in an issue first. [CONTRIBUTING.md](CONTRIBUTING.md) covers scope, licensing, credit and review.

## License

Scenewire is released under the [Apache License, Version 2.0](LICENSE). Redistributions must keep the [NOTICE](NOTICE) file, which also explains that the optional FMOD module includes no FMOD code.
