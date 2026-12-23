# Gate 8 ASTC fixture

The fixture of gate 8's `g8astc` group (`scripts/run-gate8.sh --legs g8astc`), which streams it from a
live-only host under `GRC_TEXTURE_DELIVERY=astc`: no recording, wait frame or encode drain, so a
texture's encode is still unfinished when the first transaction names it. `gate8_astc.gd` makes every
texture at runtime from integer arithmetic. Each has its own size.

- The first wave (frame 1) has an opaque `backdrop`, `glass` drawn over it (opaque on its left
  quarter, translucent in the middle, clear on the right), `rgb`, `bc1` (DXT1 blocks the host decodes), `npot`
  and `mip`, plus two the encoder never takes: `small` by size and `gray` by format. `wide` has a side over 4096, so a
  viewer with that limit gets it as `astc4096` and one without a limit as `astc`.
- The second wave (`RS_FIXTURE_WAVE_FRAME`, default 90) creates `late` over the backdrop and `late_rgb`
  while viewers are connected, and updates `updated` in place, which ends its eligibility.
- A wrong opacity proof for `glass` or `late` would let a receiver skip the backdrop below them.
- Rendered with `RS_FIXTURE_SHOT_DIR` and no extension, the fixture writes its own reference shots.

`expected.json` names what each texture must get. `lib/gate8-astc-checks.ts` reads it.
