# Canvas inputs fixture

What a canvas draws from resources the capture does not see in the usual way, and what the
`canvas2d` switch adds. `scripts/run-canvas-inputs.sh` records the two scenes and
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
| `refuse-value`    | `GRC_CANVAS2D=2`               | refused, no recording (headless)                              |
| `refuse-rigid3d`  | `GRC_CANVAS2D=1 GRC_RIGID3D=1` | refused, no recording (headless)                              |

`c2d-off` leaves out the texture version check: for an adopted canvas texture the hook log counts
the calls that replay it, while the stream publishes it at version 1. With `canvas2d` the log
states the published entry.

## Running

```bash
bash render-stream/scripts/run-canvas-inputs.sh \
  --calibration render-stream/calibration/godot-4.5.1-stable-linux-release.json
```

For another engine version pass its `--calibration`, `--binary` and `--editor`. The runner imports
and records private copies of the project under `<out>/projects/`, so two versions can run side by
side.
