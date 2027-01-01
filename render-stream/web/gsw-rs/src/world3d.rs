//! The rigid3d version 3 world in the browser module (feature `world3d`, start option `rigid3d`):
//! the bodies it names, the applied world that `draw` shows, and the world pass's GL objects.

use crate::*;
use render_stream_core::meta::{self, DecodeBufs, TxMeta};
use render_stream_core::payload::{payload_kind, PayloadKind};
use render_stream_core::rigid3d::materials::{Material, World as NamedWorld};
use render_stream_core::rigid3d::resources::{Body, Resources};
use render_stream_core::rigid3d::{self, MissingResources};
use render_stream_core::state::TxStatus;
use render_stream_core::wire::Error;
use scenewire_canvas::canvas_items::world3d::{Camera, Object, Pose, World};

/// `draw` under the `rigid3d` option: the context was lost, so nothing was shown.
pub const DRAW_LOST: i32 = -2;
/// `needed_kinds` of a hash that only the world names.
const KIND_MESH: u8 = 5;
const KIND_TEXTURE: u8 = 6;

struct Applied {
    world: NamedWorld,
    missing: MissingResources,
}

#[derive(Default)]
pub(crate) struct World3d {
    /// The world of the last applied picture, the only one that is drawn.
    applied: Option<Applied>,
    /// The checked bodies, held while the applied or the newest accepted world names them, on a
    /// later connection too: the names are digests, and `check_held` compares the entries.
    resources: Resources,
    /// Every body between its arrival and its delivery: a later picture can name it for the
    /// world, for the 2D tables or for both.
    arrived: HashMap<Hash, Vec<u8>>,
    /// The body length of each 2D payload in the store, for the limit of a later session.
    lengths: HashMap<Hash, usize>,
    /// A transaction was accepted and `submitted` has not been sent for it.
    pending: bool,
    /// A body of the applied world arrived since the last draw.
    due: bool,
    /// The executor's objects, by payload hash.
    meshes: HashMap<Hash, u32>,
    textures: HashMap<Hash, u32>,
}

impl World3d {
    /// Decodes `body` if the newest accepted or the applied world names `hash`: whether one does.
    fn decode(&mut self, accepted: Option<&NamedWorld>, hash: Hash, body: &[u8]) -> Result<bool, Error> {
        let applied = self.applied.as_ref().map(|a| &a.world);
        let fresh = !self.resources.holds(&hash);
        for world in accepted.into_iter().chain(applied) {
            if self.resources.decode(world, hash, body)? {
                self.due |= fresh && applied.is_some_and(|w| w.hashes().any(|h| h == hash));
                return Ok(true);
            }
        }
        Ok(false)
    }

    /// Drops the bodies and GL objects that neither the applied nor the `accepted` world names.
    fn sweep(&mut self, accepted: Option<&NamedWorld>, x: Option<&mut CanvasItemsExecutor>) {
        let applied = self.applied.as_ref().map(|a| &a.world);
        let named: HashSet<Hash> = accepted.into_iter().chain(applied).flat_map(NamedWorld::hashes).collect();
        self.resources.retain(&named);
        self.free_objects(x, |hash| named.contains(hash));
    }

    /// Frees the GL objects that `keep` refuses. The executor ignores one of a lost context.
    fn free_objects(&mut self, x: Option<&mut CanvasItemsExecutor>, keep: impl Fn(&Hash) -> bool) {
        let Some(x) = x else { return };
        self.meshes.retain(|hash, handle| {
            keep(hash) || {
                x.free_world_mesh(*handle);
                false
            }
        });
        self.textures.retain(|hash, handle| {
            keep(hash) || {
                x.free_world_texture(*handle);
                false
            }
        });
    }

    /// The context was restored: every object is made again from its body.
    pub(crate) fn restored(&mut self, x: &mut CanvasItemsExecutor) {
        self.free_objects(Some(x), |_| false);
    }

    /// The connection ended. With `keep_payloads` the applied world, the bodies and the GL objects
    /// stay, as the picture does.
    pub(crate) fn reset(&mut self, keep_payloads: bool, x: Option<&mut CanvasItemsExecutor>) {
        if !keep_payloads {
            self.free_objects(x, |_| false);
            *self = Self::default();
        }
        self.arrived.clear();
        self.pending = false;
        self.due = false;
    }

    pub(crate) fn has_arrived(&self, hash: &Hash) -> bool {
        self.arrived.contains_key(hash)
    }

    pub(crate) fn drop_arrived(&mut self, hash: &Hash) -> bool {
        self.arrived.remove(hash).is_some()
    }

    pub(crate) fn drawn(&mut self) {
        self.due = false;
    }

    pub(crate) fn take_due(&mut self) -> bool {
        std::mem::take(&mut self.due)
    }

    /// The applied world as the pass draws it, its missing GL objects made first. `None` before
    /// the first picture.
    pub(crate) fn frame(&mut self, x: &mut CanvasItemsExecutor) -> Result<Option<World>, ExecError> {
        match self.build(x) {
            // A lost context can refuse a call for another reason before its event.
            Err(_) if x.context().is_context_lost() => Err(ExecError::Lost),
            result => result,
        }
    }

    fn build(&mut self, x: &mut CanvasItemsExecutor) -> Result<Option<World>, ExecError> {
        let Some(Applied { world, missing }) = &self.applied else {
            return Ok(None);
        };
        for hash in world.hashes() {
            match self.resources.body(&hash) {
                Some(Body::Mesh(m)) if !self.meshes.contains_key(&hash) => {
                    let (at, uvs) = (m.positions.as_flattened(), m.uvs.as_flattened());
                    self.meshes.insert(hash, x.create_world_mesh(at, uvs, &m.indices)?);
                }
                Some(Body::Texture { width, height, rgba8 }) if !self.textures.contains_key(&hash) => {
                    let texture = x.create_world_texture((*width).into(), (*height).into(), rgba8)?;
                    self.textures.insert(hash, texture);
                }
                _ => {}
            }
        }
        let pose = |p: &rigid3d::Pose| Pose { basis: p.basis, origin: p.origin };
        let objects = world.objects.iter().filter_map(|object| {
            let mesh = *self.meshes.get(&Hash(world.meshes[usize::from(object.mesh)].hash))?;
            let (color, texture) = match object.material {
                Material::Flat { color } => (color, None),
                Material::Cutout { color, texture } => {
                    let entry = &world.textures[usize::from(texture)];
                    let texture = self.textures.get(&Hash(entry.hash)).copied();
                    if texture.is_none() && *missing == MissingResources::Omit {
                        return None;
                    }
                    (color, texture)
                }
            };
            Some(Object { pose: pose(&object.pose), mesh, color, texture, cutout: texture.is_some() })
        });
        Ok(Some(World {
            camera: Camera {
                pose: pose(&world.camera),
                fov_degrees: world.fov_degrees,
                near: world.near,
                far: world.far,
            },
            objects: objects.collect(),
        }))
    }
}

/// Whether the 2D tables name `hash`.
fn tables_name(state: &ResolvedState, hash: &Hash) -> bool {
    let by_variant = |v: &render_stream_core::state::TextureVariant| {
        v.hash == *hash || v.opacity.is_some_and(|(map, _)| map == *hash)
    };
    state.textures.values().any(|t| t.hash == Some(*hash) || t.variants.iter().any(by_variant))
        || state.meshes.values().flat_map(|m| &m.surfaces).any(|s| s.hash == Some(*hash))
        || state.shaders.values().any(|s| s.hash == Some(*hash))
}

/// The options that the rigid3d profile excludes.
pub(crate) fn check_options(o: &mut Opts) -> Result<(), String> {
    let decoded = o.texture_encodings.get_or_insert_with(|| "decoded".into()).as_str() == "decoded";
    for (conflict, name) in [
        (o.exec.damage, "damage redraw"),
        (!o.parameters_only, "a shaderMode other than parametersOnly"),
        (o.client_tweens, "client_tweens"),
        (o.client_flipbooks, "client_flipbooks"),
        (o.loading_previews.is_some(), "loading_previews"),
        (o.transcoder, "transcoder"),
        (!decoded, "texture_encodings other than decoded"),
    ] {
        if conflict {
            return Err(format!("rigid3d: not with {name}"));
        }
    }
    Ok(())
}

#[wasm_bindgen]
impl GswRs {
    /// The client handed `submitted` for the last picture to the transport: the next transaction
    /// may arrive. One that arrives earlier is refused (`rigid3d-credit-overrun`).
    pub fn rigid3d_submitted(&mut self) {
        self.world3d.pending = false;
    }
}

impl GswRs {
    pub(crate) fn world_validator(&self, record: &[u8], offset: usize, opts: Options) -> Result<Validator, String> {
        for (conflict, name) in [
            (self.canvas2d_offered != 0, "canvas2d"),
            (self.movement.is_some() || self.static_background.is_some(), "item metadata"),
        ] {
            if conflict {
                return Err(format!("rigid3d: not with {name}"));
            }
        }
        Validator::new_rigid3d_browser(record, offset, opts).map_err(fail)
    }

    /// Before a transaction is accepted or held for a resync: refuses one that arrived before
    /// `rigid3d_submitted`, and one that is held although it could never be accepted.
    pub(crate) fn check_world_message(&self, len: usize, offset: usize) -> Result<(), String> {
        if !self.world3d.pending && !self.predict_await_full {
            return Ok(());
        }
        let mut tx = TxMeta::default();
        tx.expect_rigid3d_materials(true);
        let decoded =
            meta::decode_record(&self.rx[..len], offset, wire::LATEST, &mut DecodeBufs::default(), &mut tx)
                .map_err(fail)?;
        if !matches!(decoded, meta::Decoded::Transaction) {
            return Ok(());
        }
        if self.world3d.pending {
            return Err("rigid3d-credit-overrun: transaction arrived before submitted was sent".into());
        }
        if tx.blocks.is_empty()
            || tx.block_name(tx.blocks.len() - 1) != "rigid3d"
            || tx.status != Some(TxStatus::Ok)
        {
            return Err("rigid3d-transaction: a transaction needs a world and a successful capture".into());
        }
        self.validator.as_ref().map_or(Ok(()), |v| v.check_rigid3d_payloads(&tx, offset).map_err(fail))
    }

    pub(crate) fn world_accepted(&mut self) {
        self.world3d.pending = true;
    }

    /// Adds what the accepted world names and this module does not hold to the needed list, after
    /// the 2D tables' (`code`). A hash that is there already is not listed again.
    pub(crate) fn add_world_needs(&mut self, code: i32) -> i32 {
        let Some(v) = self.validator.as_ref().filter(|_| code >= 0) else {
            return code;
        };
        let world3d = &mut self.world3d;
        let Some(world) = v.rigid3d_materials_world() else {
            return code;
        };
        let store = &self.payloads;
        world3d.lengths.retain(|hash, _| store.has(hash));
        let over = world3d.lengths.iter().filter(|(hash, _)| tables_name(v.state(), hash));
        let checked = over
            .map(|(hash, len)| v.check_rigid3d_body(hash, *len))
            .collect::<Result<(), _>>()
            .and_then(|()| world3d.resources.check_held(world));
        if let Err(e) = checked {
            self.error = fail(e);
            return -1;
        }
        world3d.sweep(Some(world), self.executor.as_mut());
        if self.needed.is_empty() {
            self.needed_bytes.clear();
            self.needed_kinds.clear();
        }
        let missing = world.needed(|hash| world3d.resources.holds(hash));
        let meshes = missing.meshes.iter().map(|m| (Hash(m.hash), KIND_MESH));
        for (hash, kind) in meshes.chain(missing.textures.iter().map(|t| (Hash(t.hash), KIND_TEXTURE))) {
            if !self.needed.contains(&hash) {
                self.needed.push(hash);
                self.needed_bytes.extend_from_slice(&hash.0);
                self.needed_kinds.push(kind);
            }
        }
        self.stats.needed = self.needed.len() as u32;
        if self.needed.is_empty() { ACCEPT_TRANSACTION } else { ACCEPT_NEEDS_PAYLOADS }
    }

    /// A whole body that the caller wrote through `alloc_payload` arrived.
    pub(crate) fn world_payload(&mut self, len: usize, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        let mut stream = PayloadStream::new(hash, wire::LATEST, !self.opts.skip_payload_hash, len);
        stream.write(&self.payload_buf[..len]);
        self.shrink_payload_buf();
        self.world_arrival(stream)
    }

    /// Any body of a rigid3d session, complete: checked against the limit, its hash and what the
    /// newest picture names it for, and kept until it is provided, restored or dropped.
    pub(crate) fn world_arrival(&mut self, stream: PayloadStream) -> i32 {
        match self.keep_body(stream) {
            Ok(()) => {
                self.verify.staged += 1;
                0
            }
            Err(e) => {
                self.verify.refused += 1;
                self.error = fail(e);
                -1
            }
        }
    }

    fn keep_body(&mut self, stream: PayloadStream) -> Result<(), Error> {
        let hash = *stream.expected();
        let Some(v) = self.validator.as_ref() else {
            return Err(Error::new("resource-unavailable", "a payload arrived before a session"));
        };
        v.check_rigid3d_body(&hash, stream.len())?;
        let body = stream.into_body()?;
        // After a context loss the drawn picture's 2D textures are fetched again, although the
        // newest tables may name them no more.
        let redrawn = self.payloads.has(&hash) && !self.payloads.has_body(&hash);
        if redrawn || tables_name(v.state(), &hash) {
            self.stage_table_body(&hash, &body)?;
        }
        // Last: what the world holds is drawn at the next draw, whoever asks for it.
        let accepted = self.validator.as_ref().and_then(Validator::rigid3d_materials_world);
        self.world3d.decode(accepted, hash, &body)?;
        self.world3d.arrived.insert(hash, body);
        Ok(())
    }

    fn stage_table_body(&mut self, hash: &Hash, body: &[u8]) -> Result<(), Error> {
        let kind = payload_kind(body, wire::LATEST);
        // The store already draws from it, or the session draws without it.
        if self.payloads.has_body(hash)
            || kind == PayloadKind::Shader
            || (kind == PayloadKind::OpacityMap && !self.payloads.opacity_maps_enabled())
        {
            return Ok(());
        }
        self.stage.stage(body, hash, wire::LATEST, !self.opts.skip_payload_hash)?;
        self.stage.mark_refetchable(hash);
        Ok(())
    }

    /// Delivers the arrived body `hash` to whatever names it now, which can be more than did when
    /// it arrived. True when that leaves nothing for the 2D store to take from the stage.
    pub(crate) fn deliver_world_body(&mut self, hash: &Hash) -> Result<bool, Error> {
        let (Some(body), Some(v)) = (self.world3d.arrived.remove(hash), self.validator.as_ref()) else {
            return Ok(false);
        };
        let world = self.world3d.decode(v.rigid3d_materials_world(), *hash, &body)?;
        if !self.stage.has(hash) && (!world || tables_name(v.state(), hash)) {
            self.stage_table_body(hash, &body)?;
        }
        if self.stage.has(hash) {
            self.world3d.lengths.insert(*hash, body.len());
            return Ok(false);
        }
        Ok(true)
    }

    /// Whether the needed list has `hash` for the world alone, so that no 2D draw waits for it.
    pub(crate) fn world_need(&self, hash: &Hash) -> bool {
        let at = self.needed.iter().position(|h| h == hash);
        at.and_then(|i| self.needed_kinds.get(i)).is_some_and(|kind| *kind >= KIND_MESH)
    }

    /// The accepted 2D state was applied: its world becomes the drawn one with it.
    pub(crate) fn apply_world(&mut self) {
        let Some(v) = self.validator.as_ref() else { return };
        let (Some(world), Some(missing)) = (v.rigid3d_materials_world(), v.session().rigid3d_missing) else {
            return;
        };
        let world3d = &mut self.world3d;
        world3d.applied = Some(Applied { world: world.clone(), missing });
        world3d.sweep(None, self.executor.as_mut());
    }
}
