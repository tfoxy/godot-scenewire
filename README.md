# Scenewire

Scenewire streams a running Godot game's 2D canvas to native and browser receivers. A GDExtension captures canvas state from the game and sends it over a versioned wire protocol. Receivers can play the stream live or replay a recording.

For rendering Godot scene files on the web, see [godot-scene-web](https://github.com/tfoxy/godot-scene-web).

## Packages

- `@scenewire/render-stream-client` runs the live browser receiver over the shared Rust core compiled to WebAssembly.
- `@scenewire/input` captures keyboard, gamepad and pointer input and encodes it in Godot's vocabulary.
- `@scenewire/direct-peer` provides WebRTC data channels to an ICE-lite peer.
- `packages/canvas-rs` contains the Rust canvas executor used by the browser receiver.
- `@scenewire/browser-harness` provides browser and image comparison tools for tests and benchmarks.

## Commands

```bash
mise exec -- pnpm install --frozen-lockfile
mise exec -- pnpm test
mise exec -- pnpm build
```

The capture extension, receiver builds and integration checks have their own entry points. See [Render-stream](render-stream/README.md) for prerequisites and build commands.

## Downloads

Windows builds of the capture extension and its optional modules are published on [GitHub releases](https://github.com/tfoxy/godot-scenewire/releases). Code signing for these DLLs is provided free by [SignPath.io](https://about.signpath.io/), with a certificate by the [SignPath Foundation](https://signpath.org/). Releases made before code signing is enabled are unsigned; each package's `manifest.json` says which. See the [Code signing policy](docs/code-signing.md) for what is signed and how to check it.

## Docs

- [Architecture](docs/architecture.md)
- [Render-stream protocol versions](render-stream/protocol/)
- [Input protocol (`gsw-input/1`)](docs/input.md)
- [Build and validation scripts](render-stream/scripts/README.md)
- [Commits and releases](docs/commit-and-release.md)
- [Code signing policy](docs/code-signing.md)

## Contributing

Small, focused bug-fix PRs are welcome. Please discuss features and substantial changes in an issue first. See [CONTRIBUTING.md](CONTRIBUTING.md) for scope, licensing, credit, and review expectations.
