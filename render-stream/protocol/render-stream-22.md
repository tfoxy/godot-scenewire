# render-stream/22 wire format and client flip-books

Status **specified**. /22 is [render-stream/21](render-stream-21.md) plus opt-in client
flip-books. A producer announces an ordered set of texture frames for one draw. The client
selects frames as time advances between transactions. Everything this text does not list is
/21's, byte for byte.

## Version and negotiation

- Magic `47 52 53 4D 0D 0A 1A 0A` (`GRSM`, /21's `GRSL` plus one). The recording
  suffix is `.rs22`. Use `render-stream/22` in the hello and session and
  `render-stream.22` on the transport.
- `GRC_STREAM_VERSION=22` offers `render-stream.22`, `render-stream.21`,
  `render-stream.20`, `render-stream.19`, `render-stream.18`, `render-stream.17` and
  `render-stream.16`, in that order. Existing versions keep their session, transaction,
  resource, coding and control bytes for the same captured frames and inputs.
- A /22 client requesting flip-books sends `"client_flipbooks":true` as the last hello key,
  after `loading_previews` when present. Any value other than `true`, or the presence of
  that key below /22, is a control error. Absence leaves the feature off.
- A granted session echoes `"client_flipbooks":true` immediately before `blocks`, after
  `loading_previews` when present. Live clients require the grant to match the request.
  An application selects /22 explicitly when enabling flip-books. There is no silent
  upgrade or downgrade. A client without the option keeps its protocol selection and
  hello bytes.
- An ungranted /22 connection uses /21's grammar and bytes under /22's version identifiers.
  The host does no flip-book work for it. Ordinary file sinks do not grant flip-books. A
  tap of a granted connection preserves the session, flip-book records and transactions.

## Wire additions

A transaction with either a flip-book or a tween grant carries one `t_us` immediately
after `frame`. Use the [tween capture clock](render-stream-17.md#transaction-timestamp)
and keep the timestamp of the actual snapshot, including when the host sends it later.
The timestamp is nondecreasing and is present even between announcements.

The `flipbook` record and its events have these exact keys in order.

```
{"type":"flipbook","seq":<transaction seq>,"frame":<transaction frame>,
 "t_us":<transaction t_us>,"events":[<begin or cancel>,...],"blocks":[]}

{"op":"begin","flipbook_id":<decimal string>,"item":<stream item id>,
 "command":<zero-based command index>,"begin_us":<nonnegative integer>,
 "fps":<number>,"loop":<boolean>,
 "frames":[[<texture id>,<sx>,<sy>,<sw>,<sh>,<dx>,<dy>,<dw>,<dh>],...]}

{"op":"cancel","flipbook_id":<decimal string>}
```

- As for tween IDs, `flipbook_id` represents a signed 64-bit integer with canonical
  decimal spelling. A live ID can name only one item. A begin on its own item can
  replace it, and an ID can be reused after its previous announcement is retired.
  A cancel of an unknown ID has no effect.
- JSON integers are exact within /0's safe integer bound. Item and texture IDs use
  the ordinary positive stream IDs. The command index counts every entry in the
  item's command list, including unsupported entries. The target must be
  `add_texture_rect` or `add_texture_rect_region` in the associated transaction's
  resolved host state.
- `fps` is finite, greater than 0 and at most 120. The frame table contains 1 through
  64 rows. A source rectangle uses the frame texture's logical pixels, including its
  size override when present. The destination rectangle uses the target command's
  coordinate space. Both rectangles allow fractional coordinates. All components
  must be finite in binary32, with positive widths and heights.
- Every frame texture must be in the resolved texture table. Keep it named while the
  flip-book is live, even if no captured command draws it. Deliver it through the
  ordinary resource and hint path. If a frame's payload is unavailable for drawing,
  draw the captured command unchanged for that frame. A frame's payload never holds
  an otherwise drawable transaction.

### Association and lifetime

Use the [tween association rules](render-stream-17.md#association-coalescing-and-lifetime).
Omit the flip-book record when there are no events. Send at most one per transaction,
after any resource records and immediately before the optional tween record, optional
item_meta record and transaction, in that order. The tween and item_meta ordering is
the same as in /21. No other record may intervene. The flip-book record's `seq`, `frame`
and `t_us` match the transaction. The record uses no credit and counts toward
`bytes_total` and `max_record_bytes` in the end stats. Live framing and coding use
the ordinary record path.

The client buffers events until the associated transaction is ready to draw. Apply
events in wire order after updating the host scene for that transaction. An item removal
or a new command list (changed `content_version`) clears that item's existing
flip-book. A begin in the same transaction can then bind to the new list. A begin for
an item that already has a flip-book replaces it. A begin followed by its cancel
in the same transaction leaves no flip-book.

Credit stalls and snapshot coalescing keep eligible pending events in order, attaching
them to the next sent transaction captured at or after the calls. The host retains
each live flip-book even when there are no granted connections. The first full state
on a granted connection and every later full state, including a resync, replay a begin
for each flip-book still live in that state. Replay keeps the original `begin_us`.
A flip-book cancelled or retired before that full state is omitted. Session replacement,
disconnect, disarm and resync clear client playback and pending events before applying
any begins associated with the resulting full state.

### Client evaluation

Use the [tween clock mapping](render-stream-17.md#time-follows-the-displayed-picture)
from drawn host timestamps to local monotonic time. Clamp elapsed time to zero before
`begin_us`. For `N` frames at mapped host time `t`, let
`n = floor(max(0, t - begin_us) * fps / 1000000)`. Select `n mod N` if looping and
`min(n, N - 1)` otherwise. A non-looping book holds the last frame until retired.

Substitute the texture, source rectangle and destination rectangle. Use the captured
draw's modulate and flags, including flips carried by the signs of the original widths
and heights. The substitution is presentation state. The host scene, prediction
history and transaction digests still use the captured draw. While no flip-book is
active, the feature adds no client animation work. Playback requests a redraw only
when a live frame index changes or the selected frame gains its payload.

## Host API

Call `flipbook_begin({flipbook_id, object_id, frames, fps, started_usec?, loop})`
and `flipbook_cancel(id)` on the `RenderStreamCapture` singleton from the Godot main
thread. `object_id` is a canvas item node's instance ID. The node must supply a single
eligible texture draw. Each frame is either a `Texture2D` or a dictionary with exactly
`{texture: Texture2D, rect: Rect2}`. A texture supplied on its own uses the captured
command's destination at bind time, with positive extents on the wire. A dictionary's
`rect` is the node-local rectangle it would pass to `Texture2D.draw_rect`, with finite
components and positive extents.

A plain texture uses its full logical size as the source. An `AtlasTexture` uses its
image-backed atlas page and region. For a dictionary frame, resolve both rectangles as
Godot 4.5.1 does for `AtlasTexture.draw_rect`. Start with the texture's logical size,
offset the source by the region minus the margin, intersect it with the atlas region
and carry the clipping and scale into the destination. Nested atlas frames require a
zero margin on each inner atlas and a region fully contained within the inner atlas.
The API rejects sources that need to create a rendering-server texture to read the
frame. Supply `started_usec` from `Time.get_ticks_usec()` or omit it to use the
announcing capture frame's timestamp. If there are no granted connections at the call,
the default is the host clock at the call so a late join preserves the elapsed phase. `begin_us` may name an older start
but cannot be later than the associated frame.

The caller keeps the frame textures alive while the book is needed. If a frame page
is freed, the host retires its book. The host checks the begin's target in its capture
frame even if nobody has requested flip-books yet. An ungranted connection gets no
flip-book records, extra texture entries, playback sampling or texture readback. As
with tween announcements, the host reports acceptance and rejection through session
counters under `client_flipbooks` in capture state and reports.

## Validation

| Code                    | Violation                                                                  |
| ----------------------- | -------------------------------------------------------------------------- |
| `meta-schema`           | Grant or record below /22, ungranted record, bad keys, types or ID spelling |
| `flipbook-association`  | Missing timestamp, duplicate, orphan, interposed record or mismatch        |
| `flipbook-time`         | Decreasing transaction time or begin after its associated frame             |
| `flipbook-fps`          | FPS outside the finite interval (0, 120]                                   |
| `flipbook-frames`       | Wrong frame count, malformed row or invalid rectangle                      |
| `flipbook-target`       | Missing item, invalid command index or command of the wrong kind           |
| `flipbook-texture`      | Frame names a texture missing from the resolved table                      |
| `flipbook-id`           | Live ID already belongs to another item                                    |

Record fields are checked before association with the transaction. Check target
commands and texture references against the resulting host state before accepting that
transaction. Invalid records never reach playback. Canonical decoding preserves
flip-book metadata under `render-stream-22-decoded/1`. The resolved output uses
`render-stream-22-resolved/1` and preserves captured commands.

## Versioning

Changes to framing, keys or their order, block layout, payload formats or predictor
inputs require a new version.
