# render-stream/20 wire format and texture opacity maps

/20 is [render-stream/19](render-stream-19.md) plus one optional trailing
`opacity` key on a texture delivery variant. It carries a conservative level-0
opacity proof for the texels delivered by that variant. All other /19 grammar,
tween grants, credit, publication, transport and resource rules remain unchanged.

## Version and negotiation

Magic is `47 52 53 4B 0D 0A 1A 0A` (`GRSK`), recording suffix `.rs20`,
protocol `render-stream/20`, transport `render-stream.20`.
`GRC_STREAM_VERSION=20` offers, in preference order,
`render-stream.20`, `.19`, `.18`, `.17`, `.16` (each with the full
`render-stream` prefix). Older connections keep their version's grammar.
There is no new hello capability; `texture_encodings`, `gpu_formats` and
`client_tweens` retain their existing meanings.

`GRC_OPACITY_MAPS=off|on` defaults to `off`. Off performs no map computation
and emits no opacity key: output for the same negotiated version and inputs is
byte-identical to output without maps. On attaches a map only when computed,
only to `block`, and only on /20 or later. /19 and older never see the key.
Clients that do not use maps ignore the optional reference and never request its
body; they allocate no opacity table. Optional inline bodies follow the same
variant rules as other delivery alternatives.

## Ordered variant keys

The existing keys remain `encoding`, `hash`, `payload_bytes`, `format`, `params`.
Only a `block` variant may append:

```json
"opacity":{"hash":"<64 lowercase SHA-256 hex digits>","payload_bytes":18}
```

The inner keys are exactly `hash`, `payload_bytes`, in that order. The byte count
is a positive exact JSON integer and counts the entire GOM1 body. Omission is
legal, including on /20; null is invalid. Wrong keys/order/types, non-block use,
or presence below /20 fail `meta-schema`. The same variant grammar applies in
`resource_hint`. Every earlier variant, including its opacity reference, remains
identical at equal texture version; changed content gets a new version and map.

The hash names the complete body using the existing resource SHA-256 rules.
Fetch it at the existing `/resources/sha256/<hash>` route, or carry it unchanged
in the existing resource record's u8 payload. Existing body coding, size limits,
inline/mixed/out-of-band delivery, digest checking and cache rules apply. Like
other alternative variant bodies, maps are named resources but are never required
inline. In `names(S)` table order the map hash immediately follows its variant
hash. Carried maps are pruned when no resolved texture names them. A carried
map must have the declared length and the owning texture's physical width and
height, otherwise `resource-payload`. A wrong digest is `resource-hash`.
No new resource record, block descriptor, endpoint or capability is introduced.

## GOM1 body

All multibyte integers are unsigned little-endian. The header is exactly 18 bytes:

| Offset | Bytes | Meaning |
| ------ | ----- | ------- |
| 0 | 8 | Magic `47 4F 4D 31 0D 0A 1A 0A` (`GOM1`) |
| 8 | 4 | Physical width in texels, nonzero |
| 12 | 4 | Physical height in texels, nonzero |
| 16 | 1 | `cell_log2`, 0..3; cell edge is `1 << cell_log2` |
| 17 | 1 | Flags: bit 0 whole-opaque, bit 1 whole-zero; other bits zero |

The host default is `cell_log2=2`. Whole-opaque means every in-texture texel has
alpha 255; whole-zero means every in-texture texel has alpha 0. Both flags set
is invalid. When either is set the body ends at byte 18, with no tables.

Otherwise partition the texture into 32×32-texel blocks, with
`bw=ceil(width/32)`, `bh=ceil(height/32)`, `n=bw*bh`. Starting at byte 18,
write `ceil(n/4)` class bytes. Blocks are row-major; block `i` occupies bits
`2*(i%4)` and `2*(i%4)+1` of byte `floor(i/4)`, least significant bit first.
Unused high bits of the last class byte are zero. Classes are:

| Value | Meaning |
| ----- | ------- |
| 0 | Neither whole-opaque nor whole-zero; no proven opaque cell |
| 1 | All in-texture texels opaque |
| 2 | All in-texture texels alpha zero |
| 3 | Mixed: a cell mask follows |

After the entire class table, append one mask for each class-3 block, in table
order. Let `side=32 >> cell_log2`. Each mask holds `side*side` bits and is padded
to a whole byte: 128/32/8/2 bytes for `cell_log2` 0/1/2/3. Cells are row-major,
LSB-first within each byte. A set bit proves **every in-texture texel** of that
cell has alpha 255. A clear bit means **not proven**, never transparent.
Cells wholly outside the texture are written zero and ignored; an edge cell
covers only its in-texture texels. Blocks at an edge use this same full mask
size. No trailing bytes are legal.

Classes and flags describe in-texture texels only. The producer computes the
map from the engine-decoded level 0 of the same block variant it delivers,
using exact alpha 255 tests; alpha 254 must never prove a cell. A format whose
decode cannot preserve alpha 255 exactly gets no map. UASTC/ETC1S variants get
no map because client transcoding can alter alpha. The map proves nothing about
lower mip levels. A sampler that can read those levels cannot use this proof
unless the texture has no mipmaps. Existing physical/logical size mapping and
sampling-footprint checks still apply.

## Validation errors

Decode in this order; reject before constructing a proof table:

1. `opacity-magic`: the complete eight-byte magic is absent or wrong.
2. `opacity-length`: the remaining fixed header is truncated.
3. `opacity-dimensions`: width or height is zero.
4. `opacity-cell`: `cell_log2` is outside 0..3.
5. `opacity-flags`: unknown flag bits or both whole flags set.
6. `opacity-length`: table/mask sizes cannot be represented, a whole-map body
   has a tail, or the exact class-table-plus-masks length disagrees with the body.
7. `opacity-padding`: unused class bits or out-of-texture cell bits are nonzero.

All four class values are defined. Decoding cannot verify the producer's alpha
assertions without texels; consumers trust only a hash-verified map associated
with the selected variant and matching its physical dimensions. Missing,
invalid, stale or unused maps provide no proof. Map-backed `Opacity` tables
answer opaque-cell queries conservatively and expose no positive-alpha table
(`nonzero` is absent). Table identities are never reused for changed content.

## Acceptance plan

- Pin a texture entry with and without the key, old-version rejection, non-block
  rejection, ordered inner/outer keys, and /20 without maps.
- Commit whole-opaque, whole-zero, mixed and malformed GOM1 vectors covering
  every named decoder error; run them through `rs-core-check goldens` alongside
  all unchanged /2–/19 vectors. Include inline carrying, shape, hash, lifetime
  and resource naming checks.
- Derive maps from deterministic random RGBA8 texels for every cell size, encode
  in the test, decode, then compare `region`, `texel`, `any` and `all` with a
  brute-force conservative cell proof. Pin edge cells and alpha 254 fail-closed.
- Run offline release tests for rs-core and rust-draw-list, build rs-core-check,
  and run the complete golden suite. No TypeScript change is needed.
- Capture integration follows separately: default-off/version gating, in-memory
  caching once per variant, persistent `CacheKey{source,"opacity","gom1/cell2"}`,
  exact-alpha BPTC/ETC2 decode tests, and cost in milliseconds per megatexel.
