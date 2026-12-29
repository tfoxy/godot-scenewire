# Canvas inputs fixture

What a canvas draws from resources the capture does not see in the usual way, and what the
`canvas2d` switch adds. `scripts/run-canvas-inputs.sh` records the scenes and
`scripts/check-canvas-inputs.ts` judges the recordings and the hook log.

## Late-load resources

`canvas_inputs.tscn`, headless.

- **A texture first seen through `texture_replace`.** Two placeholders and their sources exist
  before the capture loads. In the call that loads it, one placeholder is replaced after a material
  names it and one before. Both are published as adopted `image` textures with the source's size,
  both materials are `ok`, and the hook log gives every texture the ID the stream does, including
  one created afterwards.
- **A 3D-format mesh a canvas draws.** One quad is built twice, from 2D vertices and from 3D vertices
  with depth, normals, tangents and UV2. Both meshes are `ok`, both are drawn, and their surfaces are
  the same payload.

## Canvas 2D

`canvas2d.tscn`, rendered in a private gamescope session with Mesa llvmpipe, because a headless
engine gives every canvas texture the null RID. Images are told apart by their sizes.

Before the capture loads, the scene sets the root cull mask and builds a canvas texture with a
normal map, a specular map and its own shading, saved as a project file as a loaded one would be.
It loads the capture, and before the deferred arm builds a second canvas texture and calls the
cull mask and transform snap setters on the `RenderingServer`. Armed, it changes one value at a
time: the cull mask, the vertex snap flag, the clear colour, a normal map, the specular colour, the
shininess, a specular map for one that cannot be delivered, and that map back.

| Leg               | Switches                       | Judged                                                        |
| ----------------- | ------------------------------ | ------------------------------------------------------------- |
| `c2d`             | `GRC_CANVAS2D=1`               | the session's grant and every value, each change in one patch |
| `c2d-noviewports` | and `GRC_VIEWPORTS=off`        | the same                                                      |
| `c2d-off`         | none                           | no `canvas2d` key anywhere                                    |
| `refuse-value`    | `GRC_CANVAS2D=4`               | refused, no recording (headless)                              |
| `refuse-rigid3d`  | `GRC_CANVAS2D=1 GRC_RIGID3D=1` | refused, no recording (headless)                              |
| `refuse-globals`  | and `GRC_GLOBALS=off`          | refused, no recording (headless)                              |
| `globals-unread`  | `GRC_GLOBALS=off` alone        | armed: the variable is not read without the switch (headless) |

`c2d-off` leaves out the texture version check: for an adopted canvas texture the hook log counts
the calls that replay it, while the stream publishes it at version 1. With `canvas2d` the log
states the published entry.

## Global shader parameters

`GRC_GLOBALS=project` is true only of a capture that was loaded before any script changed a global.
`early-globals/` is a project for that: its only autoload loads the capture from `_enter_tree`. Its
scene draws one flat area for each shader and changes the globals a few frames apart: an override,
a set under it and its release, sets to the values already held, an add and a remove, a sampler set
by a texture object and by its `RID`, a texture freed while a global holds it and replaced, and a
texture that was loaded before the capture, given as an object. One shader reads a `sampler3D`
global, which the stream has no form for. `expected.json` states the project's start values and the
colour of each area after the last change, for replays in the clients.

| Leg                | Start                                         | Judged                                             |
| ------------------ | --------------------------------------------- | -------------------------------------------------- |
| `globals-headless` | loaded by the autoload                        | values, what a patch sends and each shader's state |
| `globals-rendered` | the same, in the gamescope session            | the same, and the engine's colours                 |
| `globals-listed`   | the project lists the extension               | the statement is refused, no global is known       |
| `globals-late`     | `canvas_inputs.tscn`, loaded on a later frame | the same                                           |

The expected values come from the scene's step log and `expected.json`, frame by frame. The
project's own sampler is known from the start only where the engine has loaded its texture: in the
rendered leg. A headless engine has not, so there it is unknown until a call sets it.

`--only globals` judges these legs alone.

## Mip levels

`mips.tscn`. Every level of every texture is one plain colour, so the colour of a reduced draw says
which level was sampled. `mips.json` states the colours, the textures and each draw with the level
it shows, for the scene, the checker and replays in the clients. A texture's level `n` holds colour
`n + shift` of the list: two textures of equal bytes would share one payload.

| Texture   | Made as       | Delivered as, besides the decoded body                                                |
| --------- | ------------- | ------------------------------------------------------------------------------------- |
| `decoded` | 64x64 RGBA8   | nothing (too small for an encode)                                                     |
| `block`   | 64x64 DXT1    | the `block` variant, its own bytes                                                    |
| `encoded` | 128x128 RGBA8 | nothing under `passthrough`, `astc` under `astc`, `uastc` (Basis) under `basis-uastc` |
| `late`    | 32x32 RGBA8   | nothing                                                                               |

Each of the first three is drawn 16 and 8 pixels wide with all four mipmap filters and, as a
control that shows level 0, with `nearest`. `encoded` is also sampled by a shader's own
`filter_linear_mipmap` uniform on an item without mipmaps, and `decoded` is drawn through a mesh
surface. `late` is drawn with `nearest` first and takes `linear_mipmaps` later, after a receiver
has had the chance to drop its pixels.

| Leg                        | Recording                                 | Judged                                       |
| -------------------------- | ----------------------------------------- | -------------------------------------------- |
| `mips-<delivery>`          | headless, `GRC_CANVAS2D=1`                | the delivery, every body and every draw      |
| `mips-<delivery>-rendered` | the same in the gamescope session         | the same, the engine's colours, equal bodies |
| `mips-off`                 | headless `passthrough`, no `GRC_CANVAS2D` | the same bodies and draws, no `canvas2d` key |

`<delivery>` is `passthrough`, `astc` or `basis-uastc`: a capture generates one encoding, so ASTC and
Basis are recordings of their own. The encodes are attached at one frame
(`GRC_TEXTURE_ENCODE_WAIT_FRAME`), which waits for them.

The checker reads every body without a decoder, because each format states a plain block as such:
BC1 with equal endpoints, an ASTC void-extent block and UASTC's solid mode. A body must hold the
whole chain down to 1x1, each level in its colour, and a texture must have exactly the variants in
the table, so a decoded body cannot stand in for another kind. `tolerance` allows 2 of 255 for a
receiver's conversion; the channels are all 0 or 255, which these encoders and formats keep exactly.

`--only mips` judges these legs alone. `scripts/test/canvas-mips-checks.test.ts` alters one value of
each kind and expects the check to fail.

### Replay in the production client

With `--core DIR` (a build of `packages/render-stream-client/scripts/build-web.sh`), the runner then
replays `mips-<delivery>`, `mips-off` and `globals-rendered` through the browser client in headless
Chromium. `scripts/client-replay-check.ts --canvas-mips --source <out> --core DIR` does the same for
a finished run; `--renderer gpu` draws on the GPU instead of SwiftShader, and `--renderer phone` in
the running Chrome of the phone that `ANDROID_SERIAL` names, one leg after another.

A mips leg joins the recording at the first transaction that offers every encoded variant, and
asserts, in order: the body each texture was uploaded from, the level colour of every draw, a second
fetch of the `late` texture's body and nobody else's, and every draw again in the first frame after a
lost context is restored. A format the context lacks is reported as `NOT COVERED` and fails the run
on either renderer, because the decoded fallback was checked in its place; the last line then says
that a format is missing. The other checks still run and report. The `globals-rendered` leg replays the patch sink: the `color` area before and
after the patch of frame 39, and every area of `early-globals/expected.json` at the end.

Each leg writes `result.json`, shots and, for the mips legs, the client's memory and the draw calls
of a whole frame, under `<out>/client-run/`.

## Running

```bash
bash render-stream/scripts/run-canvas-inputs.sh \
  --calibration render-stream/calibration/godot-4.5.1-stable-linux-release.json
```

For another engine version pass its `--calibration`, `--binary` and `--editor`. The runner imports
and records private copies of the project under `<out>/projects/`, so two versions can run side by
side.
