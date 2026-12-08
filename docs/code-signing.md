# Code signing policy

Free code signing provided by [SignPath.io](https://about.signpath.io/), certificate by
[SignPath Foundation](https://signpath.org/).

This page describes which Scenewire files are signed, who can change and approve them, and what the signed
software does on a user's machine.

## Signed files

Scenewire's Windows release package (`scenewire-windows-x86_64-<version>.zip`, attached to each
[GitHub release](https://github.com/tfoxy/godot-scenewire/releases)) contains these files, which are signed
once signing is enabled for the project:

| File                        | What it is                                                                                                                                                                |
| --------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `render_stream_capture.dll` | The capture GDExtension. A Godot game loads it to stream its 2D canvas to receivers.                                                                                      |
| `render_stream_net.dll`     | The optional network module the capture loads for WebTransport and WebRTC carriers.                                                                                       |
| `grc_fmod.dll`              | The optional audio module. It renders sound for receivers through the FMOD libraries the host game has already loaded. It contains no FMOD code; see [NOTICE](../NOTICE). |

Each of these DLLs carries the product name `Scenewire` and the release version in its file properties. The
package also holds `render_stream_capture.gdextension`, `LICENSE`, `NOTICE`, `THIRD_PARTY_LICENSES.txt`,
`build-info.txt`, `SHA256SUMS` and `manifest.json`. These are not signed.

Releases made before signing is enabled contain unsigned DLLs. The `signed` field in a package's
`manifest.json` says whether its DLLs are signed.

Only files built from this repository's source are signed. Third-party binaries are never signed under this
certificate.

## How a release is built and signed

1. A maintainer pushes a version tag (`v<version>`) that matches the version in `package.json`.
2. The [native release workflow](../.github/workflows/native-release.yml) builds the files from source on
   GitHub Actions and, once signing is enabled, submits them to SignPath.
3. An approver reviews and approves the signing request in SignPath by hand. Nothing is signed without that
   approval.
4. The workflow attaches the package to a draft GitHub release, which a maintainer then publishes. Before
   signing is enabled, steps 2 and 3 skip SignPath and the package holds unsigned DLLs.

The signature confirms that a file came out of that automated build of this repository's source, including
its build scripts and workflow configuration.

## Team roles

| Role                     | Members                               |
| ------------------------ | ------------------------------------- |
| Committers and reviewers | [Tomás Fox](https://github.com/tfoxy) |
| Approvers                | [Tomás Fox](https://github.com/tfoxy) |

Committers may change the source without further review. Reviewers check every change from other
contributors before it is merged; see [Contribution review](contribution-review.md). Approvers approve each
signing request. All members use multi-factor authentication for GitHub and SignPath.

## Privacy

Scenewire does not collect telemetry, check for updates, or contact any server of its own.

- The host game sets the addresses and ports Scenewire listens on and the rules for admitting receivers.
  Receivers connect to the host; Scenewire does not open connections to fixed servers.
- The canvas and audio go only to the receivers admitted under those rules.
- If the host game enables an input track, admitted receivers send keyboard, gamepad and pointer input to
  the host game.
- Files are written only to locations the host game or its configuration sets, such as logs and recordings.

A game or mod that embeds Scenewire decides where the stream goes. Its own privacy policy covers what it
does with that data.

## Checking a download

For a signed release, open a DLL's Properties → Digital Signatures tab on Windows, or run
`Get-AuthenticodeSignature render_stream_capture.dll` in PowerShell. The signer should be SignPath
Foundation. To check that the package is complete, compare each file against `SHA256SUMS`:

```bash
sha256sum -c SHA256SUMS
```

## Installing and removing

Scenewire has no installer and does not change system settings. A Godot project or a game mod includes the
files next to its other extensions. To remove Scenewire, delete `render_stream_capture.gdextension` and the
three DLLs from that project or mod folder. Recordings, logs and caches that the host game had Scenewire write
stay where the host put them (for example the `GRC_STREAM_OUT`, `GRC_TEXTURE_CACHE_DIR` and
`GRC_EVIDENCE_DIR` locations, and the FMOD module's `take_cache_dir`); delete them there.

## Reporting a problem

To report a signed file that behaves differently from what this page describes, open an issue in this
repository or email the maintainer listed on the [GitHub profile](https://github.com/tfoxy). See
[SignPath Foundation's terms](https://signpath.org/terms) for how such reports are handled.
