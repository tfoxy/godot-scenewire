// C ABI of render-stream/rs-core-capi (Rust staticlib), mirrored by hand from its
// src/lib.rs, src/ops.rs and src/vt.rs.
//
// Every answer lands in one of three per-handle buffers the caller reads right after the call:
// rsc_vt (a Variant tree, vt.rs), rsc_text (bytes) and rsc_ops_words/rsc_ops_arena
// (RenderingServer calls, ops.rs). The buffers stay valid until the next call on the handle.

#pragma once

#include <cstddef>
#include <cstdint>

extern "C" {

struct RsCore;

RsCore *rsc_new();
void rsc_free(RsCore *h);
uint32_t rsc_op_count();
int32_t rsc_set_hsr(RsCore *h, const uint8_t *name, size_t len);
void rsc_set_sabotage(RsCore *h, const uint8_t *name, size_t len);
void rsc_set_full_scan(RsCore *h, int32_t on);
int32_t rsc_set_static_particles(RsCore *h, int32_t on);
// Call before the session even for an initial false. On success (1), execute
// rsc_ops_words immediately. A late first opt-in returns 0.
int32_t rsc_set_static_background(RsCore *h, int32_t on);
// After consuming the buffer and completing the draw, report its ticket
// (success = 1, failure = 0). On 1 execute rsc_ops_words immediately, even
// for failure. On 0 the ticket is stale or already consumed. Ignore it.
int32_t rsc_background_drawn(RsCore *h, uint64_t ticket, int32_t success);
// 1 with JSON in rsc_text, 0 when the option was absent.
int32_t rsc_static_background_stats(RsCore *h);
// Size-versioned policy: incomplete/missing fields read as zero; trailing bytes ignored.
// shader_time: 0 Live, 1 Pinned, 2 Quantised (hz=0 means Live).
// damage: 0 Off, 1 Static, 2 Stepped. Unsupported executor features emit no annotations.
struct rsc_policy {
  uint32_t shader_time;
  uint32_t shader_time_hz;
  uint32_t damage;
};
// 1 success, 0 invalid (error in text, old policy retained). nullptr + size 0 resets.
int32_t rsc_set_policy(RsCore *h, const struct rsc_policy *policy, uint32_t struct_size);
// Executor-declared capability bits. Reserved bits stay clear until implemented.
enum {
  RSC_POLICY_CAP_DAMAGE = 1,
  RSC_POLICY_CAP_TARGET_CLASS = 2, // reserved
  RSC_POLICY_CAP_SCALED_COPY = 4,  // reserved
  RSC_POLICY_CAP_RUN_CACHE = 8,    // reserved
};
uint32_t rsc_policy_caps(RsCore *h);
// the hello's texture_encodings and gpu_formats; 1, or 0
// with the error in text.
int32_t rsc_set_delivery(RsCore *h, const uint8_t *encodings, size_t encodings_len,
                         const uint8_t *gpu_formats, size_t gpu_formats_len);
// G8ku: D6 keep (0) or upgrade (1); and a SHA-256 hex (64 bytes, no NUL) of `len` bytes.
void rsc_set_max_texture_side(RsCore *h, int64_t side);
void rsc_set_variant_upgrade(RsCore *h, int32_t on);
// G8kwh: WebGL's BC alignment rule (D3 skips BC payloads of a texture not 4-aligned): 1 on, 0 off.
void rsc_set_bc_aligned_only(RsCore *h, int32_t on);
// PFB: the receiver renders with gl_compatibility (it uploads a particles material's colours as
// given, so a RendererRD host's linearized colours are converted before material_set_param).
void rsc_set_gl_compatibility(RsCore *h, int32_t on);
// G8kf: the receiver could not transcode this variant (hex hash); D3 skips it from now on. 1, or 0
// for a malformed hash.
int32_t rsc_refuse_variant(RsCore *h, const uint8_t *hash, size_t hlen);
int32_t rsc_check_variant(RsCore *h, const uint8_t *hash, size_t hlen, const uint8_t *data, size_t len);
// Uploads of the last apply that Godot refused: texture handles, bit 31 set when left without a RID.
// Then execute the ops; rsc_text is the refused hashes, comma-separated.
void rsc_uploads_failed(RsCore *h, const uint32_t *words, size_t n);
void rsc_sha256_hex(const uint8_t *data, size_t len, uint8_t *out);
// Apply stats: uploads/mesh_uploads become row counts; upload_count excludes placeholders.
// Off by default; the RenderingServer operation stream is identical in either mode.
void rsc_set_summary_uploads(RsCore *h, int32_t on);
// G7o2 (D31): the next session defers the record digest; rsc_record_digest fills it later
// (text: the record at `offset`'s sha256 hex; 1, or 0 with the error in text).
void rsc_set_digest_deferred(RsCore *h, int32_t on);
// Before session creation, disable source for this handle and all its reconnects.
int32_t rsc_enable_parameters_only(RsCore *h);
void rsc_enable_canvas2d(RsCore *h, uint32_t canvas_cull_mask, bool snap_transforms,
                         bool snap_vertices, uint64_t taken_instance);
int32_t rsc_enable_rigid3d(RsCore *h);
void rsc_rigid3d_submitted(RsCore *h);
// rigid3d 3: selected like rsc_enable_rigid3d, and one of the two for the receiver's life.
// With rsc_enable_omit_missing, a picture is drawn while resources are missing.
int32_t rsc_enable_rigid3d_missing(RsCore *h);
// rigid3d 3: the newest accepted world as it is drawn with what is held now, into vt. 1, or 0 with
// the error in text.
int32_t rsc_rigid3d_drawn(RsCore *h);
// rigid3d 3: a world resource's decoded arrays into vt, once; an empty Dictionary otherwise.
void rsc_rigid3d_resource(RsCore *h, const uint8_t *hash, size_t hlen);
// Next session: 0 inline, 1 deferred, 2 never. Returns 0 for an invalid policy.
int32_t rsc_set_digest_policy(RsCore *h, int32_t policy);
int32_t rsc_record_digest(RsCore *h, const uint8_t *data, size_t len, size_t offset);
// 4 (session) or 0 (error); vt: {record, errors, kind}. The wire version must be 24.
int32_t rsc_session(RsCore *h, const uint8_t *data, size_t len, size_t offset, uint32_t version);
// Native picking is GUI tree order only, with no drawn-order fallback. With no filters,
// rsc_pick returns -1 and rsc_to_game returns [-1, x, y] (no native overrides yet).
// set_hit_filters: 1 success, 0 invalid (text holds the error); replaces the whole table.
int32_t rsc_set_hit_filters(RsCore *h, const uint32_t *ids, const uint8_t *filters, size_t n);
int64_t rsc_pick(RsCore *h, float x, float y);
// false for a singular override; out is unchanged. true writes [item|-1, game_x, game_y].
bool rsc_to_game(RsCore *h, float x, float y, double out[3]);
struct RscPickSnapshot {
  const uint32_t *u32_ptr;
  size_t u32_len;
  const float *f32_ptr;
  size_t f32_len;
  bool unchanged;
};
// GUI tree order; lengths count elements; false leaves out untouched; buffers are borrowed until the next snapshot build or rsc_free.
bool rsc_pick_snapshot(RsCore *h, RscPickSnapshot *out);
// Pure client helpers: UTF-8 input; 1 success or 0 error. text holds the result or {"error":...}.
int32_t rsc_client_hello(RsCore *h, const uint8_t *data, size_t len);
int32_t rsc_resolve_descriptor(RsCore *h, const uint8_t *data, size_t len);
int32_t rsc_parse_host_error(RsCore *h, const uint8_t *data, size_t len);
int32_t rsc_encode_ack(RsCore *h, const uint8_t *data, size_t len);
int32_t rsc_subprotocol(RsCore *h, const uint8_t *data, size_t len);
// ops.
void rsc_begin_session(RsCore *h);
// 1 resource, 2 transaction, 3 end, 5 held, 6 item_meta, 7 hint, 8 tween, 0 error;
// vt: {record, errors, kind}. Advisory hints and recorded tweens require no apply.
int32_t rsc_accept(RsCore *h, const uint8_t *data, size_t len, size_t offset);
// text: the last resource record's payload; 0 when there is none.
int32_t rsc_resource_payload(RsCore *h);
// vt: {hashes, ids, mesh_hashes, shader_hashes, library}.
void rsc_needed(RsCore *h);
// 1 kept, 0 with "<code>: <detail>" in text.
int32_t rsc_provide(RsCore *h, const uint8_t *hash, size_t hlen, const uint8_t *data, size_t len);
// G7o3: a payload as it arrives: 1 staged (verified, decoded), 0 with "<code>: <detail>" in text.
int32_t rsc_stage(RsCore *h, const uint8_t *hash, size_t hlen, const uint8_t *data, size_t len);
// Textures ahead of the apply that first draws them. rsc_uploadable: the staged-or-not hashes of the
// last rsc_needed that will become new textures, comma-separated, in text. rsc_upload: 1 with one
// Texture2dUpload in ops, else 0 (not staged, not a texture, or done already). The next rsc_apply
// adopts the slots it can use; the caller frees every other slot when that apply is over.
void rsc_uploadable(RsCore *h);
int32_t rsc_upload(RsCore *h, const uint8_t *hash, size_t hlen);
// G7o3: drops a staged payload (evicted by the receiver's memory cache).
void rsc_unstage(RsCore *h, const uint8_t *hash, size_t hlen);
// Before the first session, after rsc_enable_parameters_only and without a static background: draw a
// picture without what needs a missing image or mesh. 1 when on.
int32_t rsc_enable_omit_missing(RsCore *h);
// Instead of rsc_provide, for a hash rsc_needed named that the receiver does not have. 1 when taken.
int32_t rsc_mark_missing(RsCore *h, const uint8_t *hash, size_t hlen);
// 1 when the newest accepted picture names `hash`, also where nothing draws it.
int32_t rsc_names(RsCore *h, const uint8_t *hash, size_t hlen);
void rsc_provide_library(RsCore *h, const uint8_t *hash, size_t hlen, int32_t ok,
                         const uint8_t *body, size_t blen);
// 1 with ops and the stats vt, 0 with "<code>: <detail>" in text.
int32_t rsc_apply(RsCore *h);
// ops; returns the RID count.
int64_t rsc_dispose(RsCore *h);
// text: JSON.
void rsc_state_json(RsCore *h);
// vt: Dictionary.
void rsc_counters(RsCore *h);
const uint8_t *rsc_vt(RsCore *h, size_t *n);
const uint8_t *rsc_text(RsCore *h, size_t *n);
const uint32_t *rsc_ops_words(RsCore *h, size_t *n);
const uint8_t *rsc_ops_arena(RsCore *h, size_t *n);

// W11t: the /11 live coding's decoder, one handle per
// connection. rsc_coding_decode on every WebSocket message before rsc_session/rsc_accept:
// 1 decoded (*out valid until the next call), 2 uncoded (*out = data), 0 skipped (no apply, no
// ack), -1 error (rsc_coding_error; resync rsc_coding_seq when it is not 0). Bound by the shim
// since W11d (RsCore.coding_*).
typedef struct RscCoding RscCoding;
RscCoding *rsc_coding_new(const uint8_t *offer, size_t len, uint64_t max_bytes);
void rsc_coding_free(RscCoding *h);
int32_t rsc_coding_decode(RscCoding *h, const uint8_t *data, size_t len, const uint8_t **out,
                          size_t *out_len);
uint64_t rsc_coding_seq(RscCoding *h);
const uint8_t *rsc_coding_error(RscCoding *h, size_t *n);
const uint8_t *rsc_coding_stats(RscCoding *h, size_t *n);

// W11d: the /11 receiver API. rsc_accept and rsc_apply
// ingest dynamic bodies and run the retention rule; vt: the hashes it dropped since the last call
// (an Array of hex Strings) for the receiver's cache to forget.
void rsc_take_released(RsCore *h);
// inline-fetch-zero before every origin fetch: 1 allowed, 0 with the error in text.
int32_t rsc_check_fetch(RsCore *h, const uint8_t *hash, size_t hlen);
// Selected hinted payload as JSON in text (empty if unavailable).
void rsc_hint_select(RsCore *h, const uint8_t *hash, size_t hlen);
// After a coding error the receiver resyncs: the next transaction is the full one, at any seq.
void rsc_transport_skip(RsCore *h);
// Evidence; text: GSW's `dynamic_sha256` digest (hex) of the dynamic bodies held.
void rsc_dynamic_sha256(RsCore *h);
// One movement request. A positive result means execute the local op buffer.
int32_t rsc_movement(RsCore *h, const uint8_t *data, size_t len);
// Input echo: one JSON operation on the stream's matcher; text: the JSON answer. 1 ok, 0 error.
int32_t rsc_input_echo(RsCore *h, const uint8_t *data, size_t len);

// --- WebTransport (src/wt.rs): a handle holds at most one connection. Only rsc_wt_free and
// rsc_wt_shutdown wait for a network thread. rsc_wt_data holds the last answer's bytes.
struct RscWt;
RscWt *rsc_wt_new();
void rsc_wt_free(RscWt *h);
// Joins every handle's network threads; the handles stay usable, with no connection.
void rsc_wt_shutdown();
// hashes: certificate SHA-256, comma-separated; connect_timeout_ms 0 is the default; prefix: 32 hex
// digits that start the connection's first destination ID, or empty. 1, or 0 with the reason in data.
int32_t rsc_wt_open(RscWt *h, const uint8_t *url, size_t url_len, const uint8_t *hashes, size_t hashes_len,
                    uint64_t inbound_buffer_bytes, uint32_t connect_timeout_ms, const uint8_t *prefix, size_t prefix_len);
int32_t rsc_wt_state(RscWt *h);      // a WebSocketPeer.State value
int32_t rsc_wt_close_info(RscWt *h); // the code, reason in data; -1 until closed
// 0 pending (or no connection), 1 opened, 2 the connect timed out, 3 failed; kept once it leaves 0.
int32_t rsc_wt_connect_outcome(RscWt *h);
uint64_t rsc_wt_available(RscWt *h);
int32_t rsc_wt_take_message(RscWt *h); // 1 binary, 2 text, 0 none
int32_t rsc_wt_send_text(RscWt *h, const uint8_t *data, size_t len);
void rsc_wt_close(RscWt *h, uint16_t code, const uint8_t *reason, size_t len);
// Fails once nothing has arrived for stall_ms; 0 sets no limit.
uint64_t rsc_wt_get(RscWt *h, const uint8_t *path, size_t path_len, const uint8_t *token, size_t token_len,
                    const uint8_t *accept, size_t accept_len, uint32_t stall_ms);
void rsc_wt_cancel(RscWt *h, uint64_t id);
// 1 a reply (body in data), 2 no reply (reason in data), 0 none.
int32_t rsc_wt_take_response(RscWt *h, uint64_t *id, uint16_t *status, uint8_t *coding);
const uint8_t *rsc_wt_data(RscWt *h, size_t *len);

// --- Audio track (src/audio.rs): render-stream-audio/1 over WebTransport or a WebSocket, a handle
// per track and a render object per playback of its stream. Only rsc_audio_free and rsc_audio_shutdown
// wait for a network thread. A WebSocket's name lookup still in the resolver is not waited for: it
// may be left running, and the library stays loaded for it. A reason or a count holds neither token
// nor the URL's path.
struct RscAudio;
struct RscAudioRender;
// The mixer's counts over the current track, then the client's own; all zero without a track.
struct RscAudioCounters {
  uint64_t voices_refused, sample_voices_refused, lane_blocks_late, lane_blocks_over_limit;
  uint64_t sample_voices_stopped, samples_unplayable, sample_fetches_failed, sample_voices_silent;
  uint64_t overflow_epochs, lane_reports_lost, takes_not_kept, commands_pending, slots_in_use;
  uint64_t sample_events_in_use, lane_lead_us, sample_bytes;
  uint64_t connections;  // connections whose track-ready arrived
};
RscAudio *rsc_audio_new();
void rsc_audio_free(RscAudio *h);  // a render side still held mixes silence
// Joins every handle's network threads; the handles stay usable and are closed.
void rsc_audio_shutdown();
// Replaces the track and starts to connect. hashes and prefix as rsc_wt_open's; credential: the
// audio credential; view_token: the asset requests' token, or empty; sample_rate: the output's.
// 1, or 0 with the reason in rsc_audio_reason and the track closed.
int32_t rsc_audio_open(RscAudio *h, const uint8_t *url, size_t url_len, const uint8_t *hashes, size_t hashes_len,
                       uint32_t connect_timeout_ms, const uint8_t *prefix, size_t prefix_len, const uint8_t *credential,
                       size_t credential_len, const uint8_t *view_token, size_t view_token_len, uint32_t sample_rate);
// rsc_audio_open over a WebSocket. url: ws:// or wss://; resource_base: what the asset paths are
// appended to, on the url's host and port; authorities_pem: what is trusted for wss, as PEM text,
// empty for the built-in Mozilla list. The other arguments are rsc_audio_open's.
int32_t rsc_audio_open_websocket(RscAudio *h, const uint8_t *url, size_t url_len, const uint8_t *resource_base,
                                 size_t resource_base_len, uint32_t connect_timeout_ms, const uint8_t *authorities_pem,
                                 size_t authorities_pem_len, const uint8_t *credential, size_t credential_len,
                                 const uint8_t *view_token, size_t view_token_len, uint32_t sample_rate);
// Makes the next connection when it is due, and mixes a render side no playback holds. Never blocks.
void rsc_audio_poll(RscAudio *h);
int32_t rsc_audio_state(RscAudio *h);  // 0 closed, 1 connecting, 2 playing, 3 waiting to reconnect, 4 given up
const uint8_t *rsc_audio_reason(RscAudio *h, size_t *len);  // why it ended or did not open, or empty
void rsc_audio_set_volume(RscAudio *h, double volume);
void rsc_audio_set_output_latency(RscAudio *h, double seconds);
void rsc_audio_counters(RscAudio *h, RscAudioCounters *out);
// Lane blocks reported since the last call, four words each: lane, epoch, block, outcome (0 played,
// 1 late, 2 dropped); len counts words.
const int64_t *rsc_audio_take_lane_reports(RscAudio *h, size_t *len);
void rsc_audio_close(RscAudio *h);
// The render side for one playback: null without an open track and while another playback holds it.
RscAudioRender *rsc_audio_take_render(RscAudio *h);
// frames frames of interleaved stereo, silence once its track is closed, replaced or freed. For one
// real-time thread: never allocates, locks or blocks.
void rsc_audio_render_mix(RscAudioRender *r, float *out, size_t frames);
void rsc_audio_render_free(RscAudioRender *r);  // gives it back; not for the real-time thread

}  // extern "C"

namespace rsc {

// ops.rs: RidRef words (kind << 29 | handle).
constexpr uint32_t KIND_ITEM = 0;
constexpr uint32_t KIND_CANVAS = 1;
constexpr uint32_t KIND_TEXTURE = 2;
// G8ku: plan.rs KTX2_FORMAT, the image-format code of a KTX2 payload in a texture op.
constexpr int64_t KTX2_FORMAT = 1000;
constexpr uint32_t KIND_MESH = 3;
constexpr uint32_t KIND_SHADER = 4;
constexpr uint32_t KIND_MATERIAL = 5;
constexpr uint32_t KIND_SPECIAL = 6;
constexpr uint32_t KIND_NONE = 7;

// ops.rs: opcodes (operands documented there).
enum Op : uint32_t {
  SetDefaultClearColor = 1,
  ViewportSetCanvasTransform = 2,
  ViewportSetCanvasCullMask = 3,
  FreeRid = 4,
  Texture2dPlaceholderCreate = 5,
  TextureReplaceWithPlaceholder = 6,
  CanvasTextureCreate = 7,
  CanvasTextureSetChannel = 8,
  CanvasTextureSetFilter = 9,
  CanvasTextureSetRepeat = 10,
  Texture2dCreate = 11,
  Texture2dUpdate = 12,
  TextureReplaceWithImage = 13,
  MeshCreate = 14,
  MeshClear = 15,
  MeshAddSurface = 16,
  MeshSetCustomAabb = 17,
  MeshSurfaceUpdateRegion = 18,
  ShaderCreate = 19,
  ShaderSetCode = 20,
  ShaderSetDefaultTexture = 21,
  MaterialCreate = 22,
  MaterialSetShader = 23,
  MaterialSetParam = 24,
  CanvasCreate = 25,
  ViewportAttachCanvas = 26,
  ViewportRemoveCanvas = 27,
  ViewportSetCanvasStacking = 28,
  CanvasSetModulate = 29,
  ViewportSetDefaultFilter = 30,
  ViewportSetDefaultRepeat = 31,
  CanvasItemCreate = 32,
  ItemSetParent = 33,
  ItemSetTransform = 34,
  ItemSetModulate = 35,
  ItemSetSelfModulate = 36,
  ItemSetVisible = 37,
  ItemSetClip = 38,
  ItemSetCustomRect = 39,
  ItemSetVisibilityLayer = 40,
  ItemSetZIndex = 41,
  ItemSetZRelative = 42,
  ItemSetDrawBehindParent = 43,
  ItemSetDrawIndex = 44,
  ItemSetDefaultFilter = 45,
  ItemSetDefaultRepeat = 46,
  ItemSetMaterial = 47,
  ItemSetUseParentMaterial = 48,
  ItemSetInstanceParam = 49,
  ItemClear = 50,
  AddRect = 51,
  AddTextureRect = 52,
  AddTextureRectRegion = 53,
  AddMsdfTextureRectRegion = 54,
  AddLine = 55,
  AddPolyline = 56,
  AddMultiline = 57,
  AddCircle = 58,
  AddPrimitive = 59,
  AddPolygon = 60,
  AddTriangleArray = 61,
  AddNinePatch = 62,
  AddSetTransform = 63,
  AddClipIgnore = 64,
  AddMesh = 65,
  ItemSetCopyToBackbuffer = 66,
  // item, i64 mode, f32 clear_margin, bool fit_empty, f32 fit_margin, bool blur_mipmaps (CG1, /10)
  ItemSetCanvasGroupMode = 67,
  // PM2: /11 multimesh (multimesh handles live in the KIND_MESH table).
  MultimeshCreate = 68,
  MultimeshAllocate = 69,
  MultimeshSetMesh = 70,
  MultimeshSetCustomAabb = 71,
  MultimeshSetVisibleInstances = 72,
  MultimeshSetBuffer = 73,
  AddMultimesh = 74,
  // UIT: item, bool (canvas_item_set_use_identity_transform, through its vtable slot).
  ItemSetUseIdentityTransform = 75,
  // PM6a: /12 GPU particles (emitter handles live in the KIND_MESH table); operands in ops.rs.
  ParticlesCreate = 76,
  ParticlesSetBool = 77,
  ParticlesSetInt = 78,
  ParticlesSetFloat = 79,
  ParticlesSetSeed = 80,
  ParticlesSetCustomAabb = 81,
  ParticlesSetEmissionTransform = 82,
  ParticlesSetEmitterVelocity = 83,
  ParticlesSetTrails = 84,
  ParticlesSetTrailBindPoses = 85,
  ParticlesSetRid = 86,
  ParticlesSetDrawPasses = 87,
  ParticlesSetDrawPassMesh = 88,
  ParticlesRestart = 89,
  ParticlesEmit = 90,
  AddParticles = 91,
  TextureSetSizeOverride = 92,
  GlobalShaderAdd = 93,
  GlobalShaderSet = 94,
  GlobalShaderRemove = 95,
  CanvasTextureSetShading = 96,
  ViewportSetSnap2d = 97,
  Texture2dUpload = 98,
  Texture2dAdopt = 99,
  OP_COUNT = 100,
};

// Optional commands in rsc_ops_words, enabled by rsc_set_static_background.
// Keep the base opcode table and its load-time check independent of opt-in.
enum BackgroundOp : uint32_t {
  // Reuse one viewport. Render its canvas once before sampling on the root.
  // rid canvas, u32 width/height, stretch6, canvas xform6, clear4, u32 mask,
  // u32 snap transforms/vertices (0 off, 1 on, 2 inherit owner), u32 filter/repeat, u64 ticket (low word first).
  // Keep the prefix live on first draw or show the previous complete image
  // on refresh. A new Bake supersedes any unreported ticket.
  BackgroundBake = 256,
  // No operands. Replace the prefix with the completed viewport image at 1:1.
  BackgroundShow = 257,
  // No operands. Release the viewport and display before the canvas is freed.
  BackgroundRelease = 258,
  // No operands. Cancel the pending update and keep the displayed image.
  BackgroundCancel = 259,
};

// PM6a: the `which` operand of the generic particles setters (ops.rs PT_*).
enum PtBool : uint32_t { PT_BOOL_EMITTING, PT_BOOL_ONE_SHOT, PT_BOOL_INTERPOLATE, PT_BOOL_FRACTIONAL_DELTA, PT_BOOL_LOCAL, PT_BOOL_COUNT };
enum PtInt : uint32_t { PT_INT_MODE, PT_INT_AMOUNT, PT_INT_FIXED_FPS, PT_INT_DRAW_ORDER, PT_INT_TRANSFORM_ALIGN, PT_INT_COUNT };
enum PtFloat : uint32_t {
  PT_FLOAT_AMOUNT_RATIO, PT_FLOAT_LIFETIME, PT_FLOAT_PRE_PROCESS_TIME, PT_FLOAT_EXPLOSIVENESS,
  PT_FLOAT_RANDOMNESS, PT_FLOAT_SPEED_SCALE, PT_FLOAT_COLLISION_BASE_SIZE, PT_FLOAT_INTERP_TO_END,
  PT_FLOAT_REQUEST_PROCESS_TIME, PT_FLOAT_COUNT
};
enum PtRid : uint32_t { PT_RID_PROCESS_MATERIAL, PT_RID_SUBEMITTER, PT_RID_COUNT };

// vt.rs tags.
constexpr uint8_t T_NIL = 0;
constexpr uint8_t T_BOOL = 1;
constexpr uint8_t T_INT = 2;
constexpr uint8_t T_FLOAT = 3;
constexpr uint8_t T_STRING = 4;
constexpr uint8_t T_ARRAY = 5;
constexpr uint8_t T_DICT = 6;
constexpr uint8_t T_MATH = 7;
constexpr uint8_t T_PACKED = 8;
constexpr uint8_t T_RID = 9;
constexpr uint8_t T_PACKED_STRINGS = 10;
constexpr uint8_t T_BYTES = 11;

}  // namespace rsc
