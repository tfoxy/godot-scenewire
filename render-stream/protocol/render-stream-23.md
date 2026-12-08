# render-stream/23

Render-stream/23 extends [render-stream/22](render-stream-22.md) with optional opacity references
on UASTC texture variants. The variant keys and [GOM1 body](render-stream-20.md#gom1-body) are
unchanged.

- The file magic is `GRSN\r\n\x1a\n` and the suffix is `.rs23`. The hello and session name
  `render-stream/23` and the WebSocket subprotocol is `render-stream.23`.
- `GRC_STREAM_VERSION=23` offers `render-stream.23` through `render-stream.16` in descending order.
  The hello has the same fields as /22.
- The existing `opacity` reference is legal on `block` and `uastc` variants. Below /23 an
  opacity reference on a `uastc` variant is a `meta-schema` error.
- The map on a `uastc` variant proves alpha 1.0 for the ASTC 4x4 transcode only. The producer
  derives the proof from the level-0 ASTC blocks transcoded from the delivered UASTC bytes,
  using linear LDR decode. A receiver can use it only with that transcode target.
