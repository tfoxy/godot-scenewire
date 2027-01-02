//! One receiver stream through the core: the session, every record after it, the payloads the
//! applier needs, and the applier itself. `lib.rs` wraps this in the C ABI; the tests and the
//! check CLI drive it directly.
//!
//! Every answer the receiver reads is written as a Variant tree (`vt.rs`) in the exact shape
//! the former GDScript applier (`rs_applier.gd`, removed in G7gd) and `Rs2Decoder` give receiver.gd, so receiver.gd's own logic (failure
//! seqs, evidence, acks) runs unchanged on top of either core.

use crate::mm::MmStore;
use crate::ops::OpBuf;
use crate::plan::{FoundRootView, Library, Needed, Payloads, Planner, Sabotage};
use crate::vt::{gd, Vt};
use crate::world;
use render_stream_core::apply::dynamic::{body_sha256, DynamicMeshes};
use render_stream_core::apply::overrides::PickOrder;
use render_stream_core::apply::pick_snapshot::{PickSnapshot, PickSnapshotCache};
use render_stream_core::apply::retention::Retention;
use render_stream_core::canon;
use render_stream_core::meta::{self, DecodeBufs, TxMeta};
use render_stream_core::payload::{self, PayloadKind};
use render_stream_core::rigid3d::resources::{drawn_material, Resources};
use render_stream_core::state::RootView;
use render_stream_core::state::{Hash, ResolvedState, TxStatus};
use render_stream_core::validate::{Accepted, DigestPolicy, Options, Validator};
use render_stream_core::wire::{self, Error};
use std::collections::HashMap;

pub const KIND_ERROR: i32 = 0;
pub const KIND_RESOURCE: i32 = 1;
pub const KIND_TRANSACTION: i32 = 2;
pub const KIND_END: i32 = 3;
pub const KIND_SESSION: i32 = 4;
/// A patch received while recovering from a `predict-check` failure. Recovery waits for a full
/// transaction and discards the patch without applying or acknowledging it.
pub const KIND_HELD: i32 = 5;
/// a /13 `item_meta` record (kind "item_meta"). The
/// validator holds it for the transaction it describes; nothing to apply and nothing to ack.
/// Native clients request mouse_filter rows for tree picking; metadata commits with its
/// transaction. (5 is `KIND_HELD` here; GSW's wasm ABI calls it `ACCEPT_ITEM_META` = 5.)
pub const KIND_ITEM_META: i32 = 6;
/// a /15 `resource_hint` or `resource_unhint` record (kind "hint"; `record.meta` carries `type`
/// and `hash`). Hints are advisory (render-stream.md "Resource hint and unhint records"): the validator keeps
/// its hint table, there is nothing to apply and nothing to ack, and a receiver that never
/// prefetches may drop every one.
pub const KIND_HINT: i32 = 7;
/// Recorded announced tweens are validated but never evaluated by the native receiver.
pub const KIND_TWEEN: i32 = 8;
pub const KIND_FLIPBOOK: i32 = 9;
/// An `input_echo_ready` or associated `input_echo` record (kind "input_echo"; `record.meta`
/// carries `type`). The core's matcher consumes both: nothing to apply, nothing to ack.
pub const KIND_INPUT_ECHO: i32 = 10;

/// W13d (as GSW's W13c `peek_transaction`): a transaction record's `seq` and whether it is full,
/// read from its meta's canonical prefix (`{"type":"transaction","seq":N,"frame":N,"encoding":"…"`,
/// every version's key order). `None` for any other record (or one too short to say).
fn peek_transaction(record: &[u8]) -> Option<(i64, bool)> {
    let frame = wire::frame(record, 0).ok()?;
    let rest = frame
        .meta
        .strip_prefix(b"{\"type\":\"transaction\",\"seq\":")?;
    let digits = rest.iter().take_while(|c| c.is_ascii_digit()).count();
    let seq = std::str::from_utf8(&rest[..digits]).ok()?.parse().ok()?;
    let rest = rest[digits..].strip_prefix(b",\"frame\":")?;
    let digits = rest.iter().take_while(|c| c.is_ascii_digit()).count();
    let rest = rest[digits..].strip_prefix(b",\"encoding\":\"")?;
    Some((seq, rest.starts_with(b"full\"")))
}

const RIGID3D_QUADS: u32 = 1;
const RIGID3D_MISSING: u32 = 3;

#[derive(Default)]
pub struct Core {
    validator: Option<Validator>,
    /// The rigid3d version the receiver offered in hello; `None` for an ordinary receiver.
    rigid3d_offered: Option<u32>,
    canvas2d_enabled: bool,
    rigid3d_pending: bool,
    /// rigid3d 3: the world's decoded meshes and textures, each held while the newest
    /// accepted world or the drawn one names it. They are kept over a new session, as the
    /// drawn picture stays: the names are digests, and `check_held` compares the entries.
    rigid3d_resources: Resources,
    /// GUI filters are client-owned; native picking has no drawn-order fallback.
    hit_filters: HashMap<u32, u8>,
    pick_snapshot: PickSnapshotCache,
    movement: Option<render_stream_core::apply::movement::Movement>,
    pub planner: Planner,
    particle_epoch: Option<std::time::Instant>,
    provided: HashMap<Hash, Vec<u8>>,
    /// G7o3 (D31): payloads verified and checked when they arrived (`stage`, the receiver's fetch
    /// completion, inline record or cache read), waiting for the apply that first uses them.
    /// `provide` moves one into `provided` without hashing it again; `unstage` drops one the
    /// receiver's memory cache evicted, so this never outgrows the cache.
    staged: HashMap<Hash, Vec<u8>>,
    /// The last `needed()`'s payloads that become new textures (`Planner::uploadable`).
    uploadable: Vec<Hash>,
    /// G7o3: payload counters since the core was made (`payload_counters`).
    pub payloads: PayloadCounters,
    library: HashMap<String, Library>,
    /// The planner's RenderingServer calls from the last begin_session / apply / dispose.
    pub ops: OpBuf,
    /// The last Variant-tree answer.
    pub vt: Vt,
    /// The last text or byte answer (an error, a JSON document, a payload).
    pub text: Vec<u8>,
    session_meta: Vec<u8>,
    last_resource: Option<Hash>,
    /// G7o2 (D31): the next `session()` defers the per-record digest (`record.sha256` is "" in
    /// every answer; the caller fills it after the frame with `record_digest`).
    pub digest_deferred: bool,
    /// The next session skips evidence hashes, retaining all validation checks.
    pub digest_never: bool,
    /// W11d: the newest body of every /11 dynamic mesh surface,
    /// ingested right after each accepted transaction (the record's bytes are the caller's and are
    /// reused by the next message).
    pub dynamic: DynamicMeshes,
    /// PM2: the newest buffer of every `ok` /11
    /// multimesh, ingested at accept beside the dynamic bodies.
    pub multimeshes: MmStore,
    /// PM6a: the `particle_emits` of every transaction
    /// accepted since the last apply (copied at accept, with their floats), applied in order.
    pub particle_emits: Vec<render_stream_core::state::ParticleEmit>,
    /// W11d: the retention rule (H = C ∪ names(S_n) ∪ names(S_d)): queued after each accepted
    /// transaction, swept after each accept and each apply.
    retention: Retention,
    /// W11d: the hashes the rule dropped since the last `take_released`, for the receiver's
    /// `RsResourceCache` (the store): their staged copies are already gone.
    released_out: Vec<Hash>,
    /// W11d receiver sabotages (RS_RECEIVER_SABOTAGE, W11c's kinds): `stale-dynamic-rx` (a body
    /// whose surface's shape holds is not ingested), `no-prune` (the validator keeps C lifelong)
    /// and `ignore-released` (the rule hands nothing back: the cache keeps what left H).
    w11_sab: W11Sabotage,
    /// W11d evidence (`dynamic_sha256`): dynamic surfaces checked against the resolved
    /// `body_sha256`, and how many held a different body.
    dynamic_checked: i64,
    dynamic_mismatched: i64,
    /// W13d: a /13 transaction failed `predict-check` on this stream; until a full transaction
    /// arrives every patch is held unaccepted (`KIND_HELD`): it was predicted from the failed
    /// transaction, which this receiver's history never took. Cleared by the full and by a session.
    predict_await_full: bool,
    /// W13d evidence (`counters`' `w13_*`): `predict-check` failures and the patches held after
    /// them, since the core was made.
    predict_failures: i64,
    predict_dropped: i64,
    /// Input echo: this stream's matcher, fed by the ready and echo records accepted here.
    echo: render_stream_core::input_echo::Matcher,
}

/// W11d: the /11 receiver sabotages the core implements (`evict-carried` is receiver.gd's).
#[derive(Default, Clone, Copy, Debug)]
pub struct W11Sabotage {
    pub stale_dynamic_rx: bool,
    pub no_prune: bool,
    pub ignore_released: bool,
    /// W13d ("Sabotages"): `no-predict-reset`, a full is
    /// un-predicted against the history like a patch (rs-core `Options::no_predict_reset`).
    pub no_predict_reset: bool,
}

/// `_frame()`'s two `truncated` checks: the record at `offset` as a slice, its length prefix
/// included.
fn frame_at(data: &[u8], offset: usize) -> Result<&[u8], Error> {
    let size = data.len();
    if offset + 4 > size {
        return Err(Error::new(
            "truncated",
            format!("record length prefix at offset {offset} runs past the end of the input ({size} bytes)"),
        ));
    }
    let record_len = wire::le_u32(data, offset) as usize;
    let end = offset + 4 + record_len;
    if end > size {
        return Err(Error::new(
            "truncated",
            format!("record at offset {offset} declares record_len {record_len}, which runs past the end of the input ({size} bytes)"),
        ));
    }
    Ok(&data[offset..end])
}

/// G7o3: where each payload's verification happened. `in_frame` counts payloads `provide` had
/// to hash inside the frame because nothing was staged for them (the pre-G7o3 path).
#[derive(Default, Clone, Copy, Debug, PartialEq, Eq)]
pub struct PayloadCounters {
    pub staged: i64,
    pub refused: i64,
    pub unstaged: i64,
    pub provided_staged: i64,
    pub provided_in_frame: i64,
    pub provided_in_frame_bytes: i64,
}

fn err_text(e: &Error) -> String {
    format!("{}: {}", e.code, e.detail)
}

/// Godot's Basis constructor takes columns. Keep the decoded values and transpose once here.
pub(crate) fn write_pose(v: &mut Vt, pose: &render_stream_core::rigid3d::Pose) {
    v.array(4);
    for column in 0..3 {
        let [x, y, z] = pose.basis.map(|row| f64::from(row[column]));
        v.math_f(gd::VECTOR3, &[x, y, z]);
    }
    let [x, y, z] = pose.origin.map(f64::from);
    v.math_f(gd::VECTOR3, &[x, y, z]);
}

fn write_rigid3d(v: &mut Vt, world: &render_stream_core::rigid3d::World) {
    use render_stream_core::rigid3d::Color;

    v.dict(5);
    v.key("camera");
    write_pose(v, &world.camera);
    v.key("fov");
    v.float(f64::from(world.fov_degrees));
    v.key("near");
    v.float(f64::from(world.near));
    v.key("far");
    v.float(f64::from(world.far));
    v.key("meshes");
    v.array(world.meshes.len());
    for mesh in &world.meshes {
        v.dict(4);
        v.key("pose");
        write_pose(v, &mesh.pose);
        v.key("vertices");
        v.array(mesh.vertices.len());
        for vertex in mesh.vertices {
            let [x, y, z] = vertex.map(f64::from);
            v.math_f(gd::VECTOR3, &[x, y, z]);
        }
        v.key("indices");
        v.array(mesh.indices.len());
        for index in mesh.indices {
            v.int(i64::from(index));
        }
        v.key("color");
        v.int(match mesh.color {
            Color::Red => 1,
            Color::Blue => 2,
        });
    }
}

impl Core {
    pub fn new() -> Core {
        Core {
            planner: Planner::new(),
            ..Core::default()
        }
    }

    /// One-way selection on a fresh receiver. Reconnects keep the policy.
    pub fn enable_parameters_only(&mut self) -> bool {
        if self.validator.is_some() {
            return self.planner.parameters_only;
        }
        self.staged
            .retain(|_, bytes| payload::payload_kind(bytes, wire::LATEST) != PayloadKind::Shader);
        self.provided
            .retain(|_, bytes| payload::payload_kind(bytes, wire::LATEST) != PayloadKind::Shader);
        self.library.clear();
        self.planner.parameters_only = true;
        true
    }

    /// Takes the `canvas2d` grant in the sessions that follow; a core that was not told to
    /// refuses it. `found` is what the receiver's viewport has, which dispose puts back.
    /// `taken_instance` is the highest `n` of the project's own `gsw_g<n>_` global names, or 0.
    pub fn enable_canvas2d(&mut self, found: FoundRootView, taken_instance: u64) {
        render_stream_core::shader_globals::reserve_instances(taken_instance);
        self.canvas2d_enabled = true;
        self.planner.set_found_root_view(found);
    }

    /// Rigid3d uses the locked-down native profile and may only be enabled before negotiation.
    pub fn enable_rigid3d(&mut self) -> bool {
        self.offer_rigid3d(RIGID3D_QUADS)
    }

    /// [`Core::enable_rigid3d`] for version 3, whose world names meshes and textures, and which also
    /// draws while resources are missing.
    pub fn enable_rigid3d_missing(&mut self) -> bool {
        self.offer_rigid3d(RIGID3D_MISSING)
    }

    fn rigid3d_missing(&self) -> bool {
        self.rigid3d_offered == Some(RIGID3D_MISSING)
    }

    /// One version for the receiver's life: its hello offers one.
    fn offer_rigid3d(&mut self, version: u32) -> bool {
        if !self.planner.parameters_only
            || self.validator.is_some()
            || self.movement.is_some()
            || self.rigid3d_offered.is_some_and(|v| v != version)
        {
            return false;
        }
        self.rigid3d_offered = Some(version);
        true
    }

    /// rigid3d 3: the decoded arrays of one world resource into `vt`, once.
    pub fn rigid3d_resource(&mut self, hash_hex: &str) {
        match Hash::from_hex(hash_hex) {
            Some(h) => world::read(&mut self.rigid3d_resources, &h, &mut self.vt),
            None => {
                self.vt.clear();
                self.vt.dict(0);
            }
        }
    }

    /// rigid3d 3: the newest accepted world as it is drawn with the resources held now, into `vt`.
    /// An empty Dictionary without one. Err when a held resource was checked against another entry.
    pub fn rigid3d_drawn(&mut self) -> Result<(), String> {
        self.vt.clear();
        let v = self.validator.as_ref();
        let world = v.and_then(Validator::rigid3d_materials_world);
        let missing = v.and_then(|v| v.session().rigid3d_missing);
        let (Some(world), Some(missing)) = (world, missing) else {
            self.vt.dict(0);
            return Ok(());
        };
        let held = &self.rigid3d_resources;
        held.check_held(world).map_err(|e| err_text(&e))?;
        world::write_picture(&mut self.vt, world, |object| {
            drawn_material(world, object, missing, |h| held.holds(h))
        });
        Ok(())
    }

    /// Decodes `bytes` if the newest accepted world names `h`: `Ok(false)` when it does not.
    fn decode_world(&mut self, h: Hash, bytes: &[u8]) -> Result<bool, String> {
        let Some(named) = self
            .validator
            .as_ref()
            .and_then(Validator::rigid3d_materials_world)
        else {
            return Ok(false);
        };
        self.rigid3d_resources
            .decode(named, h, bytes)
            .map_err(|e| format!("resource-invalid: payload {}: {}", h.to_hex(), err_text(&e)))
    }

    /// Called by the native receiver only after its submitted ACK send succeeds.
    pub fn rigid3d_submitted(&mut self) {
        self.rigid3d_pending = false;
    }

    /// Select the next session's digest policy: 0 inline, 1 deferred, 2 never.
    /// Invalid values leave the selection unchanged.
    pub fn set_digest_policy(&mut self, policy: i32) -> bool {
        if !(0..=2).contains(&policy) {
            return false;
        }
        self.digest_deferred = policy == 1;
        self.digest_never = policy == 2;
        true
    }

    pub fn set_sabotage(&mut self, name: &str) {
        let (name, selector) = if let Some(text) = name.strip_prefix("ablate=") {
            ("", Some(text))
        } else if let Some((name, text)) = name.split_once(";ablate=") {
            (name, Some(text))
        } else {
            (name, None)
        };
        self.planner.ablation_error = None;
        self.planner.ablation = match selector.filter(|s| !s.is_empty()) {
            Some(text) => match crate::ablation::NativeAblation::parse(text) {
                Ok(a) => Some(a),
                Err(e) => {
                    self.planner.ablation_error = Some(e);
                    None
                }
            },
            None => None,
        };
        self.planner.sab = Sabotage::parse(name);
        self.w11_sab = W11Sabotage {
            stale_dynamic_rx: name == "stale-dynamic-rx",
            no_prune: name == "no-prune",
            ignore_released: name == "ignore-released",
            no_predict_reset: name == "no-predict-reset",
        };
        // receiver.gd opens the core (and so names the sabotage) after the session record.
        if let Some(v) = self.validator.as_mut() {
            v.set_no_prune(self.w11_sab.no_prune);
            v.set_no_predict_reset(self.w11_sab.no_predict_reset);
        }
    }

    /// the receiver's `texture_encodings` and `gpu_formats`,
    /// as its hello states them; the planner then fetches and uploads D3's choice per texture.
    /// False (error in `text`) for a list with invalid separators or unrecognized format names.
    pub fn set_delivery(&mut self, encodings: &str, gpu_formats: &str) -> bool {
        match render_stream_core::delivery::DeliveryPrefs::parse(encodings, gpu_formats) {
            Ok(mut p) => {
                // G8ku: the D6 policy is not part of the hello; a new preference keeps it.
                p.upgrade = self.planner.delivery.upgrade;
                p.refused = std::mem::take(&mut self.planner.delivery.refused);
                // G8kwh: nor is WebGL's alignment rule.
                p.bc_aligned_only = self.planner.delivery.bc_aligned_only;
                p.astc_session = self.planner.delivery.astc_session;
                p.max_texture_side = self.planner.delivery.max_texture_side;
                self.planner.delivery = p;
                true
            }
            Err(e) => {
                self.text = e.into_bytes();
                false
            }
        }
    }

    /// the receiver could not transcode the variant `hash_hex`
    /// (`delivery-transcode-failed`); D3 then chooses the entry's next preference, `decoded` at
    /// last. False for a malformed hash.
    pub fn refuse_variant(&mut self, hash_hex: &str) -> bool {
        match Hash::from_hex(hash_hex) {
            Some(h) => {
                let st = self.validator.as_ref().map(|v| v.state());
                self.planner.refuse_variant(st, h);
                true
            }
            None => false,
        }
    }

    /// Draw a picture at once, without what needs a missing image or mesh. Chosen before the first
    /// session, after `enable_parameters_only`: an image that a shader samples would not be waited
    /// for. Refused with a static background, which keeps its old picture while content is missing.
    pub fn enable_omit_missing(&mut self) -> bool {
        if self.validator.is_none()
            && self.planner.parameters_only
            && self.planner.background.is_none()
        {
            self.planner.omit_missing = true;
        }
        self.planner.omit_missing
    }

    /// The receiver does not have `hash_hex`, which `needed` named: applies leave out the images and
    /// meshes that need it, and `needed` keeps naming it while the state does. Providing it ends
    /// that. False without `enable_omit_missing` or for a malformed hash.
    pub fn mark_missing(&mut self, hash_hex: &str) -> bool {
        match Hash::from_hex(hash_hex).filter(|_| self.planner.omit_missing) {
            Some(h) => {
                self.planner.missing.insert(h);
                true
            }
            None => false,
        }
    }

    /// Whether the newest accepted picture names `hash_hex`, also where nothing draws it.
    pub fn names(&self, hash_hex: &str) -> bool {
        let v = self.validator.as_ref();
        v.zip(Hash::from_hex(hash_hex)).is_some_and(|(v, h)| {
            let world = v.rigid3d_materials_world();
            v.names_contains(&h) || world.is_some_and(|w| w.hashes().any(|x| x == h))
        })
    }

    pub fn state(&self) -> Option<&ResolvedState> {
        self.validator.as_ref().map(|v| v.state())
    }

    /// The `{record, errors, kind}` Dictionary of a record that failed: `kind` is "" when the
    /// record itself did not decode (receiver.gd then takes the failure seq from the meta, or the
    /// next expected seq), else the record's type; `record.meta` carries an integer `seq` when the
    /// meta has one.
    fn write_failure(&mut self, record: &[u8], offset: usize, e: &Error) {
        let decode_failed = {
            let mut bufs = DecodeBufs::default();
            let mut tx = TxMeta::default();
            // The world block's layout is the grant's.
            tx.expect_rigid3d(self.rigid3d_offered.unwrap_or(0));
            meta::decode_record(record, offset, wire::LATEST, &mut bufs, &mut tx).is_err()
        };
        let parsed: Option<serde_json::Value> = wire::frame(record, offset)
            .ok()
            .and_then(|f| serde_json::from_slice(f.meta).ok());
        let obj = parsed.as_ref().and_then(|v| v.as_object());
        let kind = if decode_failed {
            String::new()
        } else {
            obj.and_then(|o| o.get("type"))
                .and_then(|t| t.as_str())
                .unwrap_or("")
                .to_string()
        };
        let seq = obj.and_then(|o| o.get("seq")).and_then(|s| {
            s.as_i64()
                .or_else(|| s.as_f64().filter(|f| f.fract() == 0.0).map(|f| f as i64))
        });
        let v = &mut self.vt;
        v.clear();
        v.dict(3);
        v.key("record");
        v.dict(1);
        v.key("meta");
        match seq {
            Some(s) => {
                v.dict(1);
                v.key("seq");
                v.int(s);
            }
            None => v.dict(0),
        }
        v.key("errors");
        v.strings(&[&err_text(e)]);
        v.key("kind");
        v.str(&kind);
    }

    /// Naming the option before the session opts into metadata even when starting off.
    pub fn set_static_background(&mut self, enabled: bool) -> bool {
        if (self.validator.is_some() && self.planner.background.is_none())
            || self.planner.omit_missing
        {
            return false;
        }
        self.ops.clear();
        let background = self.planner.background.get_or_insert_with(Default::default);
        background.enabled = enabled;
        if enabled {
            if let Some(v) = &self.validator {
                background.observe(v.item_meta());
            }
        } else {
            self.planner.release_background(&mut self.ops);
        }
        true
    }

    /// The session record at `offset` of `data` (a new stream: the validator restarts), of a
    /// render-stream/24 stream, whose magic the caller has checked. Writes
    /// `{record: {offset, byte_length, sha256, meta_json, blocks}, errors, kind}`.
    pub fn session(&mut self, data: &[u8], offset: usize, version: u8) -> i32 {
        self.validator = None;
        self.rigid3d_pending = false;
        self.planner.drawn_world.clear();
        if let Some(movement) = &mut self.movement {
            movement.invalidate();
        }
        if version != wire::LATEST {
            let e = Error::new(
                "bad-magic",
                format!("the receiver core supports render-stream/24 (got /{version})"),
            );
            self.write_failure(&[], offset, &e);
            return KIND_ERROR;
        }
        self.hit_filters.clear();
        self.provided.clear();
        self.library.clear();
        self.planner.touched.clear();
        self.dynamic.clear();
        self.multimeshes.clear();
        self.particle_emits.clear();
        self.retention.clear();
        self.released_out.clear();
        self.dynamic_checked = 0;
        self.dynamic_mismatched = 0;
        self.predict_await_full = false;
        let record = match frame_at(data, offset) {
            Ok(r) => r,
            Err(e) => {
                self.write_failure(&[], offset, &e);
                return KIND_ERROR;
            }
        };
        let opts = Options {
            version: wire::LATEST,
            digest: if self.digest_never {
                DigestPolicy::Never
            } else if self.digest_deferred {
                DigestPolicy::Deferred
            } else {
                DigestPolicy::Inline
            },
            verify_payload_hashes: true,
            early_prune: false,
            no_predict_reset: self.w11_sab.no_predict_reset,
            canvas2d: Some(u8::from(self.canvas2d_enabled)),
            // Recordings may include unrelated grants. Only movement requires a
            // specific request shape. Background discovery looks up its group by name.
            item_meta: if self.movement.is_some() {
                use render_stream_core::item_meta::{
                    ItemMetaAsk, ItemMetaRequest, STATIC_BACKGROUND_GROUP, V2_FIELDS,
                };
                ItemMetaAsk::Asked(ItemMetaRequest {
                    fields: V2_FIELDS.iter().map(|name| name.to_string()).collect(),
                    groups: if self.planner.background.is_some() {
                        vec![STATIC_BACKGROUND_GROUP.into()]
                    } else {
                        vec![]
                    },
                    ..Default::default()
                })
            } else {
                Default::default()
            },
        };
        let session = match self.rigid3d_offered {
            Some(RIGID3D_MISSING) => Validator::new_rigid3d_browser(record, offset, opts),
            Some(_) => Validator::new_rigid3d(record, offset, opts),
            None => Validator::new(record, offset, opts),
        };
        let mut validator = match session {
            Ok(v) => v,
            Err(e) => {
                self.write_failure(record, offset, &e);
                return KIND_ERROR;
            }
        };
        if self.planner.parameters_only {
            validator = validator.parameters_only();
        }
        validator.set_no_prune(self.w11_sab.no_prune);
        self.session_meta = wire::frame(record, offset)
            .map(|f| f.meta.to_vec())
            .unwrap_or_default();
        let s = validator.session();
        self.planner.delivery.astc_session = s.resources.astc_delivery();
        self.planner.set_canvas2d(s.canvas2d.is_some());
        self.echo.begin_session(&s.stream.stream_id, s.input_echo);
        // PFB: whether the host's particles shaders read their colour uniforms linearized.
        self.planner.host_linear_colors =
            render_stream_core::apply::particles::host_linearizes_particle_colors(
                &s.engine.rendering_method,
            );
        let digest = validator.record_digests()[0]
            .map(|h| h.to_hex())
            .unwrap_or_default();
        let v = &mut self.vt;
        v.clear();
        v.dict(3);
        v.key("record");
        v.dict(5);
        v.key("offset");
        v.int(offset as i64);
        v.key("byte_length");
        v.int(record.len() as i64);
        v.key("sha256");
        v.str(&digest);
        v.key("meta_json");
        v.str(std::str::from_utf8(&self.session_meta).unwrap_or(""));
        v.key("blocks");
        v.array(5);
        let f32s = |v: &mut Vt, xs: &[f32]| {
            let wide: Vec<f64> = xs.iter().map(|x| *x as f64).collect();
            v.packed_f(gd::PACKED_FLOAT32_ARRAY, wide.len(), &wide);
        };
        f32s(v, &s.clear_color);
        f32s(v, &s.root_canvas_xform);
        f32s(v, &s.host_visible_rect);
        f32s(v, &s.host_final_xform);
        f32s(v, &[s.content_scale_factor]);
        v.key("errors");
        v.strings(&[]);
        v.key("kind");
        v.str("session");
        self.validator = Some(validator);
        KIND_SESSION
    }

    /// G7o2 (D31's deferred digest): the record at `offset` of `data`'s SHA-256 (hex, what an
    /// inline `record.sha256` would have been), into text. Err when there is no record there.
    pub fn record_digest(&mut self, data: &[u8], offset: usize) -> Result<(), String> {
        let record = frame_at(data, offset).map_err(|e| e.to_string())?;
        self.text = wire::record_sha256(record).to_hex().into_bytes();
        Ok(())
    }

    /// RsApplier.begin_session(): the session's RenderingServer calls.
    pub fn begin_session(&mut self) {
        self.ops.clear();
        let v = self.validator.as_ref().expect("a session");
        let s = v.session();
        if self.planner.background.is_some() {
            self.planner.release_background(&mut self.ops);
            let size = s.viewport.presentation_size.unwrap_or(s.viewport.logical_size);
            let view = RootView {
                canvas_cull_mask: s.viewport.canvas_cull_mask as u32,
                snap_2d: s.viewport.snap_2d.unwrap_or_default().into(),
                clear_color: s.clear_color,
            };
            self.planner.background.as_mut().unwrap().begin(
                size.map(|n| n.max(1) as u32), s.host_final_xform, view,
            );
        }
        if let Some(ablation) = self.planner.ablation.as_mut() {
            let size = s
                .viewport
                .presentation_size
                .unwrap_or(s.viewport.logical_size);
            ablation.viewport = Some(render_stream_core::apply::Viewport {
                width: size[0].max(1) as u32,
                height: size[1].max(1) as u32,
                clear: s.clear_color,
                global_xform: render_stream_core::apply::geom::presentation_xform(s),
                cull_mask: s.viewport.canvas_cull_mask as u32,
                format: gsw_canvas_draw_list::Format::Rgb10A2,
            });
        }
        if self.planner.parameters_only || self.planner.skip_readers.is_some() {
            self.planner.skip_viewport = [0, 0, s.viewport.logical_size[0] as i32, s.viewport.logical_size[1] as i32];
            self.planner.skip_cull_mask = s.viewport.canvas_cull_mask as u32;
        }
        // rigid3d 3 begins a session when its first picture is accepted: see `dispose`.
        let touched = self
            .rigid3d_missing()
            .then(|| std::mem::take(&mut self.planner.touched));
        self.planner.begin_session(
            &mut self.ops,
            s.clear_color,
            s.root_canvas_xform,
            s.viewport.canvas_cull_mask,
        );
        self.planner.touched = touched.unwrap_or_default();
        let root_view = s.canvas2d.is_some().then(|| RootView {
            canvas_cull_mask: s.viewport.canvas_cull_mask as u32,
            snap_2d: s.viewport.snap_2d.unwrap_or_default().into(),
            clear_color: s.clear_color,
        });
        self.planner.begin_root_view(&mut self.ops, root_view);
    }

    /// One record after the session. Writes RsApplier.accept_record()'s `{record, errors, kind}`:
    /// `record` has offset, byte_length, sha256 and a `meta` with what receiver.gd reads.
    pub fn accept(&mut self, data: &[u8], offset: usize) -> i32 {
        let record = match frame_at(data, offset) {
            Ok(r) => r,
            Err(e) => {
                self.write_failure(&[], offset, &e);
                return KIND_ERROR;
            }
        };
        let mut rigid3d_recovery_tx = None;
        if self.rigid3d_offered.is_some() {
            if data.len() - offset != record.len() {
                let error = Error::new("live-framing", "expected exactly one record per message");
                self.write_failure(record, offset, &error);
                return KIND_ERROR;
            }
            if self.rigid3d_pending || self.predict_await_full {
                // Decode before replacing a picture or holding a patch. This enforces credit
                // and validates worlds even for patches that will be skipped during recovery.
                let mut tx = TxMeta::default();
                tx.expect_rigid3d(self.rigid3d_offered.unwrap_or(0));
                let result = meta::decode_record(
                    record, offset, wire::LATEST, &mut DecodeBufs::default(), &mut tx,
                );
                let error = match result {
                    Ok(meta::Decoded::Transaction) if self.rigid3d_pending => Some(Error::new(
                        "rigid3d-credit-overrun", "transaction arrived before submitted credit returned",
                    )),
                    Ok(meta::Decoded::Transaction)
                        if tx.block_name(tx.blocks.len() - 1) != "rigid3d" || tx.status != Some(TxStatus::Ok) =>
                    {
                        Some(Error::new("rigid3d-transaction", "recovery transaction requires a complete world and successful capture"))
                    }
                    // What accept() would check against the session, for a patch it
                    // never sees.
                    Ok(meta::Decoded::Transaction) => match self
                        .validator
                        .as_ref()
                        .map_or(Ok(()), |v| v.check_rigid3d_payloads(&tx, offset))
                    {
                        Ok(()) => {
                            rigid3d_recovery_tx = Some((tx.seq, tx.is_full()));
                            None
                        }
                        Err(error) => Some(error),
                    },
                    Err(error) => Some(error),
                    _ => None,
                };
                if let Some(error) = error {
                    self.write_failure(record, offset, &error);
                    return KIND_ERROR;
                }
            }
        }
        // W13d: while a `predict-check` failure awaits its full transaction, patches are held.
        if self.predict_await_full {
            let transaction = if self.rigid3d_offered.is_some() {
                rigid3d_recovery_tx
            } else {
                peek_transaction(record)
            };
            match transaction {
                Some((seq, false)) => {
                    self.predict_dropped += 1;
                    // TAG1: an item_meta record before this patch described it.
                    if let Some(v) = self.validator.as_mut() {
                        v.discard_item_meta_pending();
                    }
                    let v = &mut self.vt;
                    v.clear();
                    v.dict(3);
                    v.key("record");
                    v.dict(3);
                    v.key("offset");
                    v.int(offset as i64);
                    v.key("byte_length");
                    v.int(record.len() as i64);
                    v.key("meta");
                    v.dict(1);
                    v.key("seq");
                    v.int(seq);
                    v.key("errors");
                    v.strings(&[]);
                    v.key("kind");
                    v.str("held");
                    return KIND_HELD;
                }
                Some((_, true)) => self.predict_await_full = false,
                None => {}
            }
        }
        let meta_change = self
            .validator
            .as_ref()
            .and_then(|v| v.item_meta_pending())
            .map(|m| {
                (
                    m.full,
                    m.items.iter().map(|(id, _)| *id).collect::<Vec<_>>(),
                )
            });
        let result = match self.validator.as_mut() {
            Some(v) => v.accept(record, offset),
            None => Err(Error::new("missing-session", "no session")),
        };
        let accepted = match result {
            Ok(a) => a,
            Err(e) => {
                // W13d (render-stream.md "Limits and validation"): a /13 transaction whose
                // reconstructed blocks miss `predict_check` (W13r: or whose zero runs fail)
                // changed nothing; the receiver resyncs it (reason `coding`) and the patches
                // before the full are held above.
                if render_stream_core::predict::is_coding_error(e.code) {
                    self.predict_await_full = true;
                    self.predict_failures += 1;
                }
                self.write_failure(record, offset, &e);
                return KIND_ERROR;
            }
        };
        if matches!(accepted, Accepted::Transaction) {
            if let Err(e) = self.ingest_dynamic(record) {
                self.write_failure(record, offset, &e);
                return KIND_ERROR;
            }
        }
        if self.rigid3d_offered.is_some() && matches!(accepted, Accepted::Transaction) {
            self.rigid3d_pending = true;
        }
        let validator = self.validator.as_ref().unwrap();
        match accepted {
            Accepted::InputEchoReady { .. } => {
                if let Some(r) = validator.input_echo_ready() {
                    self.echo.on_ready(r);
                }
            }
            Accepted::Transaction => {
                if let Some(r) = validator.input_echo() {
                    self.echo.on_transaction(r);
                }
            }
            _ => {}
        }
        if matches!(accepted, Accepted::Transaction) {
            if let Some(movement) = &mut self.movement {
                let ids = match &meta_change {
                    Some((true, _)) => None,
                    Some((false, ids)) => Some(ids.as_slice()),
                    None => Some(&[][..]),
                };
                movement.observe(
                    validator.state(),
                    validator.delta(),
                    validator.item_meta(),
                    ids,
                    validator.session(),
                );
            }
            for id in &validator.delta().items_removed {
                self.hit_filters.remove(id);
                if let Some(bg) = self.planner.background.as_mut() {
                    bg.removed(*id);
                }
            }
            if let Some((full, ids)) = meta_change {
                if let Some(bg) = self.planner.background.as_mut().filter(|bg| bg.enabled) {
                    bg.observe(validator.item_meta());
                }
                if full {
                    self.hit_filters.clear();
                }
                for id in ids {
                    if let Some(filter) =
                        render_stream_core::client::hit_filter(validator.item_meta(), id)
                    {
                        self.hit_filters.insert(id, filter);
                    }
                }
            }
        }
        let digest = validator
            .record_digests()
            .last()
            .copied()
            .flatten()
            .map(|h| h.to_hex())
            .unwrap_or_default();
        let kind;
        let v = &mut self.vt;
        v.clear();
        v.dict(3);
        v.key("record");
        v.dict(4);
        v.key("offset");
        v.int(offset as i64);
        v.key("byte_length");
        v.int(record.len() as i64);
        v.key("sha256");
        v.str(&digest);
        v.key("meta");
        match accepted {
            Accepted::Flipbook => {
                kind = KIND_FLIPBOOK;
                v.dict(1);
                v.key("type");
                v.str("flipbook");
            }
            Accepted::InputEchoReady { .. } | Accepted::InputEcho => {
                kind = KIND_INPUT_ECHO;
                v.dict(1);
                v.key("type");
                v.str(if matches!(accepted, Accepted::InputEcho) {
                    "input_echo"
                } else {
                    "input_echo_ready"
                });
            }
            Accepted::Tween => {
                kind = KIND_TWEEN;
                v.dict(1);
                v.key("type");
                v.str("tween");
            }
            Accepted::Resource { hash } => {
                kind = KIND_RESOURCE;
                self.last_resource = Some(hash);
                v.dict(2);
                v.key("type");
                v.str("resource");
                v.key("hash");
                v.str(&hash.to_hex());
            }
            Accepted::End => {
                kind = KIND_END;
                v.dict(1);
                v.key("type");
                v.str("end");
            }
            Accepted::ItemMeta => {
                kind = KIND_ITEM_META;
                v.dict(1);
                v.key("type");
                v.str("item_meta");
            }
            Accepted::ResourceHint { hash } => {
                kind = KIND_HINT;
                let hint = validator.hint(&hash).expect("accepted hint");
                v.dict(4);
                v.key("type");
                v.str("resource_hint");
                v.key("hash");
                v.str(&hash.to_hex());
                v.key("priority");
                v.int(hint.priority);
                v.key("cause");
                v.str(hint.cause.as_str());
            }
            Accepted::LoadingPreview { hash } => {
                kind = KIND_HINT;
                v.dict(2);
                v.key("type");
                v.str("loading_preview");
                v.key("hash");
                v.str(&hash.to_hex());
            }
            Accepted::ResourceUnhint { hash } => {
                kind = KIND_HINT;
                v.dict(2);
                v.key("type");
                v.str("resource_unhint");
                v.key("hash");
                v.str(&hash.to_hex());
            }
            Accepted::Transaction => {
                kind = KIND_TRANSACTION;
                self.planner.touched.merge(validator.delta());
                let st = validator.state();
                let world = validator.rigid3d_world();
                let named = validator.rigid3d_materials_world();
                v.dict(7 + usize::from(world.is_some() || named.is_some()));
                v.key("type");
                v.str("transaction");
                v.key("seq");
                v.int(st.seq);
                v.key("frame");
                v.int(st.frame);
                v.key("encoding");
                v.str(st.encoding.as_str());
                v.key("status");
                v.str(st.status.as_str());
                v.key("failures");
                v.array(st.failures.len());
                for f in &st.failures {
                    v.dict(2);
                    v.key("reason");
                    v.str(f.reason);
                    v.key("detail");
                    v.str(&f.detail);
                }
                v.key("unsupported");
                v.array(st.unsupported.len());
                for u in &st.unsupported {
                    v.dict(3);
                    v.key("op");
                    v.str(&u.op);
                    v.key("item");
                    v.opt_int(u.item.map(|i| i as i64));
                    v.key("reason");
                    v.str(u.reason);
                }
                if let Some(world) = world {
                    v.key("rigid3d");
                    write_rigid3d(v, world);
                }
                if let Some(named) = named {
                    v.key("rigid3d");
                    world::write_picture(v, named, |object| Some(object.material));
                }
            }
        }
        v.key("errors");
        v.strings(&[]);
        v.key("kind");
        v.str(match kind {
            KIND_RESOURCE => "resource",
            KIND_END => "end",
            KIND_ITEM_META => "item_meta",
            KIND_HINT => "hint",
            KIND_TWEEN => "tween",
            KIND_FLIPBOOK => "flipbook",
            KIND_INPUT_ECHO => "input_echo",
            _ => "transaction",
        });
        kind
    }

    /// W11d: the accepted transaction's dynamic bodies into `dynamic` (before `record` is gone),
    /// then the retention rule's queue and sweep. `stale-dynamic-rx` skips each body whose surface
    /// already holds one of the same shape (so a pose change is ignored, a shape change is not).
    fn ingest_dynamic(&mut self, record: &[u8]) -> Result<(), Error> {
        let v = self
            .validator
            .as_ref()
            .expect("an accepted transaction has a validator");
        let st = v.state();
        // W13d: at /13 the validator's block ranges index the reconstructed /12 record
        // (`record_view`), not the predicted one `accept` was given; below /13 it is `record`.
        let record = v.record_view(record);
        if self.w11_sab.stale_dynamic_rx {
            let held = &self.dynamic;
            let bodies: Vec<_> = v
                .dynamic_bodies()
                .iter()
                .filter(|b| {
                    let now = st
                        .meshes
                        .get(&b.mesh)
                        .and_then(|m| m.surfaces.get(b.surface as usize));
                    let had = held
                        .get(b.mesh)
                        .and_then(|m| m.surfaces.get(b.surface as usize))
                        .and_then(|g| g.as_ref());
                    !matches!((now, had), (Some(s), Some(g))
                        if s.primitive == g.layout.primitive
                            && s.format == g.layout.format
                            && s.vertex_count as usize == g.layout.vertex_count
                            && s.index_count as usize == g.layout.index_count)
                })
                .cloned()
                .collect();
            self.dynamic.ingest(st, &bodies, record)?;
        } else {
            self.dynamic.ingest(st, v.dynamic_bodies(), record)?;
        }
        // PM2: the transaction's multimesh buffers, before `record` goes back to the caller.
        self.multimeshes.ingest(st, v.multimesh_buffers(), record);
        // PM6a: the transaction's emits, applied in order by the next apply.
        self.particle_emits
            .extend(v.particle_emits().iter().cloned());
        self.retention.note(v);
        self.sweep();
        Ok(())
    }

    /// W11d: drops every queued hash that left H (`Retention::sweep_with`): its staged copy here,
    /// and it is handed to the receiver (`take_released`), whose cache forgets it.
    fn sweep(&mut self) {
        let Some(v) = self.validator.as_ref() else {
            return;
        };
        let planner = &self.planner;
        let staged = &mut self.staged;
        let out = &mut self.released_out;
        let ignore = self.w11_sab.ignore_released;
        self.retention.sweep_with(
            v,
            || planner.displayed_hashes(),
            |h| {
                if ignore {
                    return false;
                }
                staged.remove(h);
                out.push(*h);
                true
            },
        );
    }

    /// Input echo: one JSON operation on the matcher (rs-core `input_echo::call`). The answer
    /// goes to `text`; 1 success, 0 error.
    pub fn input_echo(&mut self, input: &[u8]) -> i32 {
        let answer = render_stream_core::input_echo::call(&mut self.echo, input);
        let ok = !answer.starts_with("{\"error\"");
        self.text = answer.into_bytes();
        i32::from(ok)
    }

    /// W11d: the hashes the retention rule dropped since the last call (hex, into `vt` as an
    /// Array of Strings), for the receiver's cache to forget.
    pub fn take_released(&mut self) {
        let v = &mut self.vt;
        v.clear();
        let hex: Vec<String> = self.released_out.drain(..).map(|h| h.to_hex()).collect();
        let refs: Vec<&str> = hex.iter().map(|s| s.as_str()).collect();
        v.strings(&refs);
    }

    /// The selected hinted payload as JSON in text, or empty when unavailable.
    pub fn hint_select(&mut self, hash_hex: &str) {
        self.text.clear();
        let (Some(v), Some(h)) = (self.validator.as_ref(), Hash::from_hex(hash_hex)) else {
            return;
        };
        if let Some((hash, encoding, bytes)) = v.hint_select(&h, &self.planner.delivery) {
            self.text = serde_json::json!({
                "hash": hash.to_hex(), "encoding": encoding, "bytes": bytes
            })
            .to_string()
            .into_bytes();
        }
    }

    /// W11d (`inline-fetch-zero`): may the receiver fetch
    /// `hash_hex` from the origin (HTTP, or the store directory in file mode) now? Err is
    /// "<code>: <detail>". Every fetch is allowed below /11.
    pub fn check_fetch(&self, hash_hex: &str) -> Result<(), String> {
        let (Some(v), Some(h)) = (self.validator.as_ref(), Hash::from_hex(hash_hex)) else {
            return Ok(());
        };
        v.check_fetch(&h).map_err(|e| err_text(&e))
    }

    /// W11d (rs-core `Validator::transport_skip`): the live coding skipped transactions (a
    /// `coding` resync); the next must be the full transaction the resync forces.
    pub fn transport_skip(&mut self) {
        self.ops.clear();
        if let Some(movement) = &mut self.movement {
            movement.invalidate();
            self.planner.redraw_movement(movement, &mut self.ops);
        }
        if let Some(v) = self.validator.as_mut() {
            v.transport_skip();
        }
    }

    /// W11d evidence (GSW's `dynamic_sha256`, W11c): into `text`, the hex SHA-256 over every
    /// dynamic mesh the newest accepted state holds, ascending by id, each surface's (id u32 LE,
    /// surface u32 LE, the held body's SHA-256 or 32 zero bytes): equal to the TypeScript
    /// `resolvedDynamicDigest` of the resolved state exactly when every body held is right. Each
    /// surface held against the resolved `body_sha256` also counts into `dynamic_checked` and
    /// `dynamic_mismatched`. Hashes every body: evidence only (a full log).
    pub fn dynamic_sha256(&mut self) {
        self.text.clear();
        let Some(st) = self.validator.as_ref().map(|x| x.state()) else {
            return;
        };
        let mut ids: Vec<_> = st
            .meshes
            .iter()
            .filter(|(_, m)| m.is_dynamic())
            .map(|(id, _)| *id)
            .collect();
        ids.sort_unstable();
        let mut digest = Vec::new();
        for id in ids {
            let m = &st.meshes[&id];
            let held = self.dynamic.get(id);
            for (k, s) in m.surfaces.iter().enumerate() {
                let got = held
                    .and_then(|d| d.surfaces.get(k))
                    .and_then(|g| g.as_ref())
                    .map(body_sha256);
                self.dynamic_checked += 1;
                if got != s.body_sha256 {
                    self.dynamic_mismatched += 1;
                }
                digest.extend_from_slice(&id.to_le_bytes());
                digest.extend_from_slice(&(k as u32).to_le_bytes());
                digest.extend_from_slice(&got.map_or([0u8; 32], |h| h.0));
            }
        }
        self.text = wire::sha256(&digest).to_hex().into_bytes();
    }

    /// The last resource record's verified inline payload, into `text`.
    pub fn resource_payload(&mut self) -> bool {
        let (Some(v), Some(h)) = (self.validator.as_ref(), self.last_resource) else {
            return false;
        };
        match v.inline_payload(&h) {
            Some(p) => {
                self.text.clear();
                self.text.extend_from_slice(p);
                true
            }
            None => false,
        }
    }

    pub fn needed_raw(&self) -> Needed {
        match self.validator.as_ref() {
            Some(v) => self.planner.needed(v.state()),
            None => Needed::default(),
        }
    }

    /// RsApplier.needed()'s `{hashes, ids, mesh_hashes, shader_hashes}` plus `library` (the
    /// `withheld` shader hashes whose library code the apply reads) and (G8ku) `ktx2_hashes` (the
    /// `uastc` variants D3 chose: KTX2 payloads, `<hash>.ktx2` in a store or cache) and, only when
    /// there are any, `variant_hashes` (every variant chosen that `check_variant` must pass).
    pub fn needed(&mut self) {
        let n = self.needed_raw();
        self.uploadable = match self.validator.as_ref() {
            Some(v) => self.planner.uploadable(v.state(), &n),
            None => Vec::new(),
        };
        // rigid3d 3: what the newest world names and this core does not hold.
        let materials = self.rigid3d_missing();
        let missing = self
            .validator
            .as_ref()
            .and_then(Validator::rigid3d_materials_world)
            .map(|w| w.needed(|h| self.rigid3d_resources.holds(h)))
            .unwrap_or_default();
        let meshes = missing
            .meshes
            .iter()
            .map(|m| Hash(m.hash))
            .collect::<Vec<_>>();
        let textures = missing
            .textures
            .iter()
            .map(|t| Hash(t.hash))
            .collect::<Vec<_>>();
        // One fetch for a hash the 2D tables need too, or the world names twice.
        let mut hashes = n.hashes.clone();
        for h in meshes.iter().chain(&textures) {
            if !hashes.contains(h) {
                hashes.push(*h);
            }
        }
        let v = &mut self.vt;
        v.clear();
        v.dict(6 + usize::from(!n.variant_hashes.is_empty()) + 2 * usize::from(materials));
        v.key("hashes");
        v.array(hashes.len());
        for h in &hashes {
            v.str(&h.to_hex());
        }
        if materials {
            for (key, list) in [("rigid3d_meshes", &meshes), ("rigid3d_textures", &textures)] {
                v.key(key);
                v.array(list.len());
                for h in list.iter() {
                    v.str(&h.to_hex());
                }
            }
        }
        v.key("ids");
        v.array(n.texture_ids.len());
        for id in &n.texture_ids {
            v.int(*id as i64);
        }
        v.key("mesh_hashes");
        v.array(n.mesh_hashes.len());
        for h in &n.mesh_hashes {
            v.str(&h.to_hex());
        }
        v.key("shader_hashes");
        v.array(n.shader_hashes.len());
        for h in &n.shader_hashes {
            v.str(&h.to_hex());
        }
        v.key("library");
        v.array(n.library.len());
        for h in &n.library {
            v.str(h);
        }
        v.key("ktx2_hashes");
        v.array(n.ktx2_hashes.len());
        for h in &n.ktx2_hashes {
            v.str(&h.to_hex());
        }
        if !n.variant_hashes.is_empty() {
            v.key("variant_hashes");
            v.array(n.variant_hashes.len());
            for h in &n.variant_hashes {
                v.str(&h.to_hex());
            }
        }
    }

    /// Whether `bytes` can be uploaded as the compressed variant `hash_hex` of the accepted state
    /// ([`Planner::variant_fits`]).
    pub fn check_variant(&self, hash_hex: &str, bytes: &[u8]) -> bool {
        match (Hash::from_hex(hash_hex), self.validator.as_ref()) {
            (Some(h), Some(v)) => self.planner.variant_fits(v.state(), h, bytes),
            _ => false,
        }
    }

    /// Godot refused uploads of the last apply ([`Planner::uploads_failed`]): the calls that stop
    /// drawing from them into `ops`, the refused hashes (hex, comma-separated) into `text`.
    pub fn uploads_failed(&mut self, failed: &[(u32, bool)]) {
        self.ops.clear();
        self.text.clear();
        let Some(v) = self.validator.as_ref() else {
            return;
        };
        let refused = self.planner.uploads_failed(v.state(), failed, &mut self.ops);
        let hex: Vec<String> = refused.iter().map(Hash::to_hex).collect();
        self.text = hex.join(",").into_bytes();
    }

    /// The SHA-256 check against `hash_hex` (`resource-hash-mismatch`) and the decode by magic
    /// (`resource-invalid`): what `stage` and an unstaged `provide` both run. Err is
    /// "<code>: <detail>".
    fn verify(&mut self, hash_hex: &str, bytes: &[u8]) -> Result<Hash, String> {
        let Some(h) = Hash::from_hex(hash_hex) else {
            return Err(format!(
                "resource-unavailable: {hash_hex:?} is not a sha256 hex name"
            ));
        };
        if wire::sha256(bytes) != h {
            return Err(format!(
                "resource-hash-mismatch: payload {hash_hex} ({} bytes) does not hash to its name",
                bytes.len()
            ));
        }
        // rigid3d 3: a payload the world names is checked against its world entry instead.
        if self.decode_world(h, bytes)? {
            return Ok(h);
        }
        self.check_payload_limit(h, bytes.len())?;
        let decoded = match payload::payload_kind(bytes, wire::LATEST) {
            PayloadKind::Texture => payload::decode_texture(bytes).map(|_| ()),
            PayloadKind::Mesh => payload::decode_mesh(bytes).map(|_| ()),
            PayloadKind::Shader if self.planner.parameters_only => {
                return Err("resource-invalid: unexpected shader payload".into());
            }
            PayloadKind::Shader => payload::decode_shader(bytes).map(|_| ()),
            PayloadKind::Ktx2 => payload::decode_ktx2(bytes).map(|_| ()),
            PayloadKind::OpacityMap => Ok(()),
        };
        if let Err(e) = decoded {
            return Err(format!(
                "resource-invalid: payload {hash_hex}: {}",
                err_text(&e)
            ));
        }
        Ok(h)
    }

    /// rigid3d 3: no payload body is longer than the session's `max_payload_bytes`. A world
    /// payload is held to its entry's length, which is within it.
    fn check_payload_limit(&self, h: Hash, len: usize) -> Result<(), String> {
        self.validator.as_ref().map_or(Ok(()), |v| {
            v.check_rigid3d_body(&h, len).map_err(|e| err_text(&e))
        })
    }

    /// G7o3 (D31): a payload as it arrives, ahead of the transaction that uses it: verified and
    /// decoded now (`verify`), then held until `provide` names it. A refused payload stages
    /// nothing and drops an earlier copy staged under the same name. Err is "<code>: <detail>".
    pub fn stage(&mut self, hash_hex: &str, bytes: &[u8]) -> Result<(), String> {
        match self.verify(hash_hex, bytes) {
            Ok(h) => {
                self.staged.insert(h, bytes.to_vec());
                self.payloads.staged += 1;
                Ok(())
            }
            Err(e) => {
                if let Some(h) = Hash::from_hex(hash_hex) {
                    self.staged.remove(&h);
                }
                self.payloads.refused += 1;
                Err(e)
            }
        }
    }

    /// G7o3: the receiver's memory cache evicted (or cleared) `hash_hex`; its staged copy goes.
    pub fn unstage(&mut self, hash_hex: &str) {
        if let Some(h) = Hash::from_hex(hash_hex) {
            if self.staged.remove(&h).is_some() {
                self.payloads.unstaged += 1;
            }
        }
    }

    pub fn uploadable(&mut self) {
        let list: Vec<String> = self.uploadable.iter().map(Hash::to_hex).collect();
        self.text = list.join(",").into_bytes();
    }

    /// Makes one staged payload's texture ahead of the apply that first uses it. The drawn state
    /// does not change: nothing names the texture until that apply adopts it. False when the
    /// payload is not staged, is not an image, or was uploaded already.
    pub fn upload(&mut self, hash_hex: &str) -> bool {
        self.ops.clear();
        let Some(h) = Hash::from_hex(hash_hex) else {
            return false;
        };
        let Some(bytes) = self.staged.get(&h) else {
            return false;
        };
        self.planner.upload(h, bytes, &mut self.ops)
    }

    pub fn staged_len(&self) -> usize {
        self.staged.len()
    }

    /// A payload for the next apply. A staged one (verified when it arrived) moves into the
    /// apply's set without being hashed again, and `bytes` is not read. Anything else is verified
    /// against its name (`resource-hash-mismatch`) and decoded by its magic (`resource-invalid`)
    /// here, inside the frame, before it is kept. Err is "<code>: <detail>".
    ///
    /// Under `omit_missing`, bytes of another kind than a 2D table names them for count as missing.
    pub fn provide(&mut self, hash_hex: &str, bytes: &[u8]) -> Result<(), String> {
        if let Some(h) = Hash::from_hex(hash_hex) {
            // A receiver has freed the last connection's picture when it applies the next one's
            // first: that apply must not fail for such an entry. The browser omits it too.
            if self.planner.omit_missing && self.tables_mistake(h, bytes) {
                self.planner.missing.insert(h);
                return Ok(());
            }
            if let Some(staged) = self.staged.remove(&h) {
                // Staged for the 2D tables, possibly before the world named it.
                if !self.decode_world(h, &staged)? {
                    // Possibly staged under another session's limit.
                    self.check_payload_limit(h, staged.len())?;
                }
                self.provided.insert(h, staged);
                self.payloads.provided_staged += 1;
                return Ok(());
            }
        }
        let h = self.verify(hash_hex, bytes)?;
        self.provided.insert(h, bytes.to_vec());
        self.payloads.provided_in_frame += 1;
        self.payloads.provided_in_frame_bytes += bytes.len() as i64;
        Ok(())
    }

    /// Whether a 2D table names `h` as an image or a mesh and `bytes` are none.
    fn tables_mistake(&self, h: Hash, bytes: &[u8]) -> bool {
        self.state().is_some_and(|st| {
            let surfaces = st.meshes.values().flat_map(|m| &m.surfaces);
            (st.textures.values().any(|t| t.hash == Some(h))
                && payload::decode_texture(bytes).is_err())
                || (surfaces.into_iter().any(|s| s.hash == Some(h))
                    && payload::decode_mesh(bytes).is_err())
        })
    }

    /// RsResourceCache.library_code()'s answer for a `withheld` shader's hash.
    pub fn provide_library(&mut self, hash_hex: &str, ok: bool, code_or_detail: &str) {
        if self.planner.parameters_only {
            return;
        }
        let r = if ok {
            Library::Ok(code_or_detail.to_string())
        } else {
            Library::Missing(code_or_detail.to_string())
        };
        self.library.insert(hash_hex.to_string(), r);
    }

    /// RsApplier.apply_state(): the RenderingServer calls into `ops`, the statistics into `vt`.
    /// The provided payloads and library results are dropped afterwards (the shim has copied what
    /// the calls need). Err is "<code>: <detail>".
    pub fn apply(&mut self) -> Result<(), String> {
        self.ops.clear();
        self.vt.clear();
        let Some(v) = self.validator.as_ref() else {
            return Err("missing-session: apply before a session".into());
        };
        // rigid3d 3: nothing of the picture changes when a held payload was checked against another
        // entry. What is missing is left out.
        let named = v.rigid3d_materials_world();
        let world_ready = named.map_or(Ok(()), |w| {
            self.rigid3d_resources
                .check_held(w)
                .map_err(|e| err_text(&e))
        });
        let payloads = Payloads {
            provided: &self.provided,
            library: &self.library,
            dynamic: &self.dynamic,
            multimeshes: &self.multimeshes,
            particle_emits: &self.particle_emits,
        };
        let r = world_ready.and_then(|()| {
            if !v.state().particles.is_empty() {
                let epoch = self.particle_epoch.get_or_insert_with(std::time::Instant::now);
                self.planner.particle_time = epoch.elapsed().as_secs_f64();
            }
            self.planner
                .apply(v.state(), &payloads, &mut self.ops, &mut self.vt)
        });
        if r.is_ok() {
            // This picture is now the drawn one: its names replace the last picture's.
            if let Some(named) = named {
                self.planner.drawn_world = named.hashes().collect();
                let drawn = self.planner.drawn_world.iter().copied().collect();
                self.rigid3d_resources.retain(&drawn);
            }
            if let Some(movement) = &mut self.movement {
                movement.applied();
                let textures_changed = std::mem::take(&mut self.planner.movement_textures_changed);
                movement.capture_native_bounds(v.state(), v.flipbook_begins().map(|b| b.item), textures_changed, |id| {
                    self.planner.movement_texture_available(v.state(), id)
                });
                self.planner.redraw_movement(movement, &mut self.ops);
            }
            if self.planner.background.as_ref().is_some_and(|bg| bg.enabled) {
                self.planner.plan_background(v.state(), &mut self.ops);
            }
        }
        self.particle_emits.clear();
        self.provided.clear();
        self.library.clear();
        // The caller frees the slots this apply did not adopt.
        self.planner.uploaded.clear();
        // W11d: what the apply stopped drawing may now leave the store.
        self.sweep();
        r
    }

    /// RsApplier.dispose(): frees every RID the applier made; returns how many.
    pub fn dispose(&mut self) -> i64 {
        self.ops.clear();
        self.planner.uploaded.clear();
        if self.rigid3d_missing() {
            // The next connection's first picture was accepted while the last one was still drawn:
            // what it changed is still to be applied, and its world may name what is held.
            let touched = std::mem::take(&mut self.planner.touched);
            let freed = self.planner.dispose(&mut self.ops);
            self.planner.touched = touched;
            return freed;
        }
        self.planner.dispose(&mut self.ops)
    }

    /// The resolved state as receiver.gd's state dump carries it: its resolved
    /// `state` object (the TypeScript form, which `statesEqual()` compares), without the
    /// skip-session `unknown_items` account the GDScript dump does not carry either.
    pub fn state_json(&mut self) {
        self.text.clear();
        let Some(v) = self.validator.as_ref() else {
            return;
        };
        let st = v.state();
        if st.unknown_items.is_some() {
            let mut copy = st.clone();
            copy.unknown_items = None;
            canon::write_state(&mut self.text, &copy);
        } else {
            canon::write_state(&mut self.text, st);
        }
    }

    /// Counters receiver.gd reads off the applier and the stream.
    pub fn counters(&mut self) {
        let p = &self.planner;
        let (last_seq, transactions) = match self.validator.as_ref() {
            Some(v) => (v.state().seq, v.transactions()),
            None => (0, 0),
        };
        let resident = p.resident();
        let xf = p.root_canvas_xform();
        let v = &mut self.vt;
        v.clear();
        let pc = self.payloads;
        let staged_now = self.staged.len() as i64;
        // Retention and dynamic-geometry counters for the active session.
        let w11: Vec<(&str, i64)> = match self.validator.as_ref() {
            Some(val) => vec![
                ("w11_names", val.names_len() as i64),
                ("w11_carried", val.carried_len() as i64),
                ("w11_dynamic_meshes", self.dynamic.len() as i64),
                ("w11_dynamic_surfaces", self.dynamic.surfaces() as i64),
                ("w11_dynamic_bytes", self.dynamic.bytes() as i64),
                ("w11_bodies_total", self.dynamic.bodies_total as i64),
                ("w11_body_bytes_total", self.dynamic.body_bytes_total as i64),
                ("w11_released_total", self.retention.released_total as i64),
                ("w11_released_pending", self.retention.pending_len() as i64),
                ("w11_dynamic_checked", self.dynamic_checked),
                ("w11_dynamic_mismatched", self.dynamic_mismatched),
            ],
            _ => vec![],
        };
        // Prediction counters for the active session.
        let w13: Vec<(&str, i64)> = match self.validator.as_ref() {
            Some(val) => {
                let (b, a, m) = val.prediction_history().h1().counts();
                vec![
                    ("w13_predict_failures", self.predict_failures),
                    ("w13_predict_dropped", self.predict_dropped),
                    ("w13_no_predict_reset", self.w11_sab.no_predict_reset as i64),
                    ("w13_history_units", (b + a + m) as i64),
                ]
            }
            _ => vec![],
        };
        let w11: Vec<(&str, i64)> = w11.into_iter().chain(w13).collect();
        v.dict(20 + w11.len());
        v.key("rs_calls");
        v.int(p.rs_calls);
        v.key("created_rids");
        v.int(p.created_rids);
        v.key("freed_by_apply");
        v.int(p.freed_by_apply);
        v.key("disposed_frees");
        v.int(p.disposed_frees);
        v.key("owned_rids");
        v.int(p.owned_rids());
        for (k, n) in ["items", "textures", "meshes", "shaders", "materials"]
            .iter()
            .zip(resident)
        {
            v.key(k);
            v.int(n);
        }
        v.key("root_canvas_xform");
        let wide: Vec<f64> = xf.iter().map(|x| *x as f64).collect();
        v.packed_f(gd::PACKED_FLOAT32_ARRAY, wide.len(), &wide);
        v.key("last_seq");
        v.int(last_seq);
        v.key("transactions");
        v.int(transactions);
        // G7o3: where payloads were verified (`stage` on arrival, or `provide` in the frame).
        for (k, n) in [
            ("payloads_staged", pc.staged),
            ("payloads_refused", pc.refused),
            ("payloads_unstaged", pc.unstaged),
            ("payloads_provided_staged", pc.provided_staged),
            ("payloads_provided_in_frame", pc.provided_in_frame),
            (
                "payloads_provided_in_frame_bytes",
                pc.provided_in_frame_bytes,
            ),
            ("payloads_staged_now", staged_now),
        ] {
            v.key(k);
            v.int(n);
        }
        for (k, n) in w11 {
            v.key(k);
            v.int(n);
        }
    }
}

impl render_stream_core::apply::overrides::PickSource for Core {
    fn hit_filter(&self, id: u32) -> Option<u8> {
        self.hit_filters.get(&id).copied()
    }
    fn display_local_xform(&self, _id: u32, item: &render_stream_core::state::Item) -> [f32; 6] {
        item.xform
    }
    fn override_of(&self, id: u32) -> Option<render_stream_core::apply::overrides::Override> {
        self.movement.as_ref()?.override_of(id)
    }
    fn drawn_rect(&self, _id: u32) -> Option<[f32; 4]> {
        None
    }
    fn viewport_xform(&self) -> [f32; 6] {
        // The receiver has already localized input to presentation pixels.
        self.validator
            .as_ref()
            .map_or(render_stream_core::apply::geom::IDENTITY, |v| {
                render_stream_core::apply::geom::presentation_xform(v.session())
            })
    }
    fn has_overrides(&self) -> bool {
        self.movement.as_ref().is_some_and(|m| m.native().next().is_some())
    }
}

impl Core {
    /// Returns true only when the native adapter has local drawing operations to execute.
    pub fn movement_request(&mut self, request: &str) -> bool {
        self.ops.clear();
        if request == "enable" && self.validator.is_none() {
            self.movement.get_or_insert_with(Default::default);
            self.text = b"true".to_vec();
            return false;
        }
        let Some(movement) = self.movement.as_mut() else {
            self.text = b"false".to_vec();
            return false;
        };
        self.text = movement.request(request).into_bytes();
        if self.text == b"true" {
            self.planner.redraw_movement(movement, &mut self.ops);
        }
        !self.ops.words.is_empty()
    }

    pub fn set_hit_filters(&mut self, ids: &[u32], filters: &[u8]) -> Result<(), String> {
        render_stream_core::apply::overrides::check_hit_filters(ids, filters)?;
        self.hit_filters.clear();
        self.hit_filters
            .extend(ids.iter().copied().zip(filters.iter().copied()));
        Ok(())
    }

    pub fn pick(&self, x: f32, y: f32) -> i64 {
        self.state()
            .and_then(|state| render_stream_core::apply::overrides::pick_tree(self, state, x, y))
            .map_or(-1, i64::from)
    }

    pub fn pick_snapshot(&mut self) -> (&PickSnapshot, bool) {
        let next = self.state().map_or_else(
            || PickSnapshot::empty(PickOrder::Tree),
            |state| PickSnapshot::build_tree(self, state),
        );
        self.pick_snapshot.update(next)
    }

    pub fn to_game(&self, x: f32, y: f32) -> Option<[f64; 3]> {
        let Some(state) = self.state() else {
            return Some([-1.0, x as f64, y as f64]);
        };
        let hit = render_stream_core::apply::overrides::pick_tree(self, state, x, y);
        render_stream_core::apply::overrides::map_pick_to_game(self, state, hit, x, y)
            .map(|(id, p)| [id.map_or(-1.0, f64::from), p[0] as f64, p[1] as f64])
    }
}
