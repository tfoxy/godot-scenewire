# Changelog

What changed in Scenewire, written for the people streaming Godot games with it. Consumers build the
packages from source; each `v*` tag marks a source release and also drafts a GitHub release with the
Windows DLL package.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[semantic versioning](https://semver.org/spec/v2.0.0.html) across every package in `packages/` and the
native DLLs, which are released together on one tag. Sections are drafted from the `Changelog:` trailers
on commits — see [docs/commit-and-release.md](docs/commit-and-release.md).

## [Unreleased]

### Changed

- Scenewire is now licensed under the [Apache License, Version 2.0](LICENSE), and every package in
  `packages/` ships the `LICENSE` and `NOTICE` files. The NOTICE file travels with copies, and
  Apache-2.0 has an express patent grant. Releases up to and including 0.2.0 were released under the
  MIT License.

## [0.2.0] - 2026-12-11

First release as Scenewire. This repository was godot-scene-web; in December 2026 the scene renderer
moved to [godot-scene-web](https://github.com/tfoxy/godot-scene-web), which keeps the history of the
scene packages, and the streaming stack stayed here under the new name.

Scenewire streams a running Godot game's 2D canvas to native and browser receivers:

- A capture GDExtension observes an unmodified official Godot 4.5.1 release template on Windows, Linux
  and macOS and sends the canvas over the versioned render-stream wire protocol (now render-stream/23),
  with optional audio and input tracks.
- `@scenewire/render-stream-client` plays the stream live in a browser over a Rust core compiled to
  WebAssembly; a native Godot receiver plays it too.
- `@scenewire/input` captures keyboard, gamepad and pointer input in Godot's vocabulary, and
  `@scenewire/direct-peer` provides serverless WebRTC data channels.

### Added

- Windows release package: each tag builds `render_stream_capture.dll`, `render_stream_net.dll` and
  `grc_fmod.dll` from source in CI and attaches them to a GitHub release with `SHA256SUMS`, a manifest
  and the licence texts of every bundled third-party component. Every DLL carries the product name
  Scenewire and the release version in its file properties.
- A [code signing policy](docs/code-signing.md) for those DLLs. Releases made before code signing is
  enabled are unsigned; the package's `manifest.json` says which.

[Unreleased]: https://github.com/tfoxy/godot-scenewire/compare/v0.2.0...HEAD
[0.2.0]: https://github.com/tfoxy/godot-scenewire/compare/v0.1.0...v0.2.0
