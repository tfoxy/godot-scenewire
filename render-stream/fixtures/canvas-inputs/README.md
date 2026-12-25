# Canvas inputs fixture

What a canvas draws from resources the capture does not see in the usual way. One headless scene;
`scripts/run-canvas-inputs.sh` records it and `scripts/check-canvas-inputs.ts` judges the
recording and the hook log. Nothing is rendered.

## Cases

- **A texture first seen through `texture_replace`.** Two placeholders and their sources exist
  before the capture loads. In the call that loads it, one placeholder is replaced after a material
  names it and one before. Both are published as adopted `image` textures with the source's size,
  both materials are `ok`, and the hook log gives every texture the ID the stream does, including
  one created afterwards.
- **A 3D-format mesh a canvas draws.** One quad is built twice, from 2D vertices and from 3D vertices
  with depth, normals, tangents and UV2. Both meshes are `ok`, both are drawn, and their surfaces are
  the same payload.

## Running

```bash
bash render-stream/scripts/run-canvas-inputs.sh \
  --calibration render-stream/calibration/godot-4.5.1-stable-linux-release.json
```

For another engine version pass its `--calibration`, `--binary` and `--editor`. The runner imports
and records private copies of the project under `<out>/projects/`, so two versions can run side by
side.
