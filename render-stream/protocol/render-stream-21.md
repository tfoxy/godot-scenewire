# render-stream/21 wire format and loading previews

Status: **specified, not implemented**. /21 is [render-stream/20](render-stream-20.md) plus an
opt-in **loading preview**: a tiny RGBA8 image of a texture that a client may draw while that
texture's full payload is still on its way. Everything this text does not list is /20's, byte for
byte.

A preview is a client presentation aid, not content. It never delays a transaction or a payload, it
has no fidelity contract, and a client that ignores every preview is a correct /21 client.

## Version and negotiation

- Magic: `47 52 53 4C 0D 0A 1A 0A` (`GRSL`, /20's `GRSK` plus one). Recording suffix `.rs21`.
  Protocol strings: `render-stream/21` in the hello and session, `render-stream.21` on the transport.
- `GRC_STREAM_VERSION=21` offers, in preference order, `render-stream.21`, `.20`, `.19`, `.18`,
  `.17`, `.16` (each with the full `render-stream` prefix). Enabling /21 never disables an older
  version, and an older connection's session, transactions, records, coding and control replies stay
  byte-identical for the same captured frames and inputs.
- **Hello request.** A /21 client that wants previews sends
  `"loading_previews":{"page":<16|32|64>,"region":<0|16|32>}` as the last hello key (after
  `client_tweens` when present). The inner keys are exactly `page`, `region`, in that order, with one
  of the listed integer values. `page` is the maximum side of a whole-texture preview; `region` is the
  maximum side of a region preview, and `0` asks for no region previews. Any other shape or value is
  a control error; absence is off. Below /21 the key is a control error.
- **Grant.** A /21 session granted the request contains the same `"loading_previews"` object,
  byte for byte, immediately before `blocks` (after `client_tweens` when present). Without the
  request the key is absent, and so is every `loading_preview` record. A client that requested
  previews requires a grant equal to its request before it accepts transactions. There is no silent
  upgrade or downgrade.
- A /21 connection without the grant is /20's grammar and bytes under /21's version identifiers.
  The host does **no** preview work for it: no reduction, no cache lookup, no record.
- File sinks never carry previews: no grant, no records. A tap of a granted live connection records
  its session and its preview records with its transactions.

**Why a new version:** a new hello key, session key and record type, as for /15 hints and /17 tweens.

## The `loading_preview` record

```
{"type":"loading_preview","hash":<64 lowercase hex>,"region":null|[<x>,<y>,<w>,<h>],
 "width":<int 1..64>,"height":<int 1..64>,
 "blocks":[{"name":"rgba8","type":"u8","count":<width*height*4>}]}
```

- Keys are exactly these, in this order. The one block uses /2's `u8` block type (until now used only
  by the `resource` record) and holds `width*height*4` bytes: **straight (not premultiplied) RGBA8**,
  rows top to bottom, texels left to right, in the texture's stored colour space.
- `hash` is the `hash` of an `ok` image texture entry (the `decoded` payload's hash), never a variant
  hash.
- **Page preview** (`region` is `null`): the preview stands for that texture's whole level 0.
  Normalized texture coordinates `[0,1]²` map onto the whole preview, so a client samples it at the
  UVs the draw already uses. `max(width,height)` is at most the granted `page`.
- **Region preview** (`region` is four exact JSON integers, `x,y >= 0`, `w,h >= 1`): the preview
  stands for the rectangle `[x, x+w) × [y, y+h)` of the texture, in the texture's **logical** pixels
  (its `size_override` when present, else its width and height), entirely inside the texture.
  `max(width,height)` is at most the granted `region`; a grant with `region` `0` never carries one.
  The rectangle is the **region key** of a draw: for a draw whose source rectangle (a texture rect
  region or nine-patch source, in logical pixels) spans `[sx0,sx1]` by `[sy0,sy1]` after ordering
  each pair ascending, the key is `x=floor(sx0)`, `y=floor(sy0)`, `w=ceil(sx1)-x`, `h=ceil(sy1)-y`,
  clamped to the texture. A client that draws with that source maps its source rectangle into the
  key rectangle to find its coordinates within the region preview. A host sends region previews only
  for keys of source rectangles it has seen drawn with that texture.
- `width` and `height` are the host's choice within those maxima. They need not keep the aspect
  ratio. How the host reduces the texels, including how it treats alpha, is the host's choice and may
  change without a version bump; a preview carries no fidelity or opacity claim beyond its own texels.

### Placement and ordering

- Like /15's hints: a preview follows the session record and may stand between any two records,
  except between an `item_meta` record and its transaction (`item-meta-orphan`) and between a tween
  record and its transaction (`tween-association`). It carries no `seq`, consumes no credit and is not
  counted in the end record's `transactions` or `resource_records`; it counts in `bytes_total` and
  `max_record_bytes`. Live: one record per binary message, before any negotiated live-coding wrapper.
- **A preview never delays anything.** The host computes it after the texture's hash is published
  (never on the path that makes a texture drawable), and sends it after the transaction of the frame
  in which it became ready. Previews ride the next frame's message sequence; a client typically draws
  nothing (or its own fallback) for the first frames a texture is named, then the preview, then the
  full texture. The host bounds the preview bytes it sends per frame per connection.
- A host sends a preview for hash h on a connection only while some texture entry in that
  connection's resolved state names h, or h is hinted on it (/15), and only when the payload does not
  travel inline (`resources.delivery` is not `inline` and `payload_bytes > inline_max_bytes`).
  It sends at most one preview per (hash, region key) per connection while h stays named or hinted,
  and at most 256 region previews per hash per connection. A region preview may arrive before, after
  or without the page preview of the same hash. A connection that opens later gets the previews that
  apply to its first full transaction, after that transaction.

### Client lifetime

Previews are keyed by (hash, region key), with `null` for the page preview. A client keeps a preview
while a resolved texture entry or an active hint names its hash, and may drop it when none does. A
later record for a key it already holds replaces the earlier preview. A region draw uses the region
preview of its own key when present, else the page preview, else the client's own fallback; every
other draw uses the page preview, else the fallback.
A preview does not change how a client must treat a transaction or a payload: the full payload is
still required and still fetched as before, and the preview is never baked into cached content.

### Invariants and codes

| code | rule |
| ---- | ---- |
| `meta-schema` | a key, key order, type or range above is wrong; the record or either key below /21; a record on a stream whose session has no grant |
| `preview-length` | the block's `count` is not `width*height*4` |
| `preview-unknown` | `hash` is neither named by an `ok` image entry of the resolved state nor hinted on this stream |
| `preview-inline` | `hash` names a payload that travels inline (`payload_bytes ≤ inline_max_bytes`, or `resources.delivery` is `inline`) |
| `preview-size` | `max(width,height)` exceeds the granted `page` (page preview) or `region` (region preview), or a region preview under a grant whose `region` is `0` |
| `preview-region` | the region rectangle is not inside the named texture's logical size |

## Host behaviour (as specified for the capture)

- Previews are computed only when at least one connection holds the grant, on a lazy low-priority
  worker that runs after publication, from the body the mirror already holds.
- They are cached per (content hash, region key, size) in memory and, for page previews, in the
  persistent texture cache under `CacheKey{hash,"preview",<kernel id>/<size>}`, so a warm start does
  not inflate the body again. Distinct granted sizes on different connections are computed separately.
- Region keys come from the texture rect region and nine-patch commands the mirror already records;
  a region preview is computed only for a key some granted connection with `region` > 0 can use.
- Each send is checked against the texture's current version and hash; a stale result is dropped.
- Counters under `loading_previews` in capture state: `computed`, `cache_hits`, `records_sent`,
  `bytes_sent`, `stale_dropped`, and per-preview compute time.

## Acceptance plan

- Golden vectors: granted sessions for each allowed `page`/`region` pair shape, page and region
  records with each edge size (1×1, the granted maximum, non-square), a region at the texture edge, and
  invalid vectors for every code above, plus the hello/session key below /21 and on an ungranted
  session. All /2–/20 vectors unchanged.
- An ungranted /21 connection's transactions and records are byte-identical to /20's for the same
  frames, apart from the version identifiers, and the capture does zero preview jobs for it.
- Client: the TS and WASM protocol caps reach /21; `loadingPlaceholder: "preview"` sends the hello key
  and requires the grant.

## Versioning

As /20: changing framing, a key or its order, a block layout, an enum spelling, a payload format, a
schema table or the predictor requires a new protocol version.
