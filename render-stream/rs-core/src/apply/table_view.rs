//! Lowering table views and shared render-state helpers.
use super::*;

impl TableView<'_> {
    /// An `ok` image with pixels, or an `ok` placeholder: how it draws.
    fn drawable(&self, t: &crate::state::Texture) -> lower::TexDraw {
        use lower::TexDraw;
        match (t.status, t.kind) {
            (EntryStatus::Freed, _) => TexDraw::White,
            (EntryStatus::Unsupported, _) => TexDraw::Skip,
            (EntryStatus::Ok, TextureKind::Placeholder) => TexDraw::Sized(4, 4, false),
            (EntryStatus::Ok, TextureKind::Image) => match self
                .kept
                .get(&t.id)
                .copied()
                .or_else(|| self.delivery.select(t).map(|s| s.hash))
            {
                Some(h) if self.payloads.textures.contains_key(&h) => {
                    // render-stream.md "Textures and variants": Godot draws at the logical size
                    // (GLES3 texture_set_size_override sets width/height, the allocation keeps
                    // its own), so region UVs, nine-patch and TEXTURE_PIXEL_SIZE follow it; the
                    // payload and its upload keep the entry's width/height.
                    let [w, h] = t.logical_size();
                    TexDraw::Sized(w as u32, h as u32, t.mipmaps)
                }
                _ if self.loading_placeholder == LoadingPlaceholder::Preview
                    && t.hash.is_some_and(|h| self.previews.contains_key(&(h, None, t.logical_size().map(|n| n.max(1) as u32)))) => {
                    let [w, h] = t.logical_size();
                    TexDraw::Sized(w as u32, h as u32, false)
                }
                _ => TexDraw::Skip,
            },
            (EntryStatus::Ok, TextureKind::Canvas) => TexDraw::Skip,
            // viewport-surfaces-design.md Q5: a viewport's render target
            // draws at the viewport's size (Godot's render-target texture; never mipmapped), its
            // texels the surface pass's, or transparent until one ran. A proxy draws its target,
            // one hop (Godot refuses a proxy of a proxy).
            (EntryStatus::Ok, TextureKind::Viewport) => viewport_draw(self.state, t),
            (EntryStatus::Ok, TextureKind::Proxy) => match t.target.and_then(|g| self.state.textures.get(&g)) {
                Some(g) if g.kind == TextureKind::Proxy => TexDraw::Skip,
                Some(g) if g.kind == TextureKind::Canvas => TexDraw::Skip,
                Some(g) => self.drawable(g),
                None => TexDraw::Skip,
            },
        }
    }
}

/// How an `ok` `viewport` texture draws: at its viewport's size (at least 1x1), or not at all
/// when the table no longer holds the viewport.
fn viewport_draw(state: &ResolvedState, t: &crate::state::Texture) -> lower::TexDraw {
    match t.viewport.and_then(|v| state.viewports.get(&v)) {
        Some(vp) => lower::TexDraw::Sized(vp.size[0].max(1) as u32, vp.size[1].max(1) as u32, false),
        None => lower::TexDraw::Skip,
    }
}

/// The texture a draw of wire texture `t` binds (render-stream/16): an `ok` proxy's target, one
/// hop; anything else itself.
pub(super) fn proxy_hop(state: &ResolvedState, t: Id) -> Id {
    match state.textures.get(&t) {
        Some(e) if e.kind == TextureKind::Proxy && e.status == EntryStatus::Ok => {
            e.target.unwrap_or(t)
        }
        _ => t,
    }
}

/// The indirect dependencies of a canvas texture or proxy, following a single proxy hop.
/// A named target remains a dependency across changes to its kind or drawability.
pub(super) fn texture_links(state: &ResolvedState, id: Id) -> [Option<Id>; 2] {
    let Some(texture) = state.textures.get(&id) else {
        return [None, None];
    };
    let (diffuse, sampled) = match (texture.status, texture.kind) {
        (EntryStatus::Ok, TextureKind::Canvas) => {
            let diffuse = texture.canvas.as_ref().and_then(|c| c.diffuse);
            (diffuse, diffuse.and_then(|id| state.textures.get(&id)))
        }
        (EntryStatus::Ok, TextureKind::Proxy) => (None, Some(texture)),
        _ => return [None, None],
    };
    let target = sampled
        .filter(|t| t.kind == TextureKind::Proxy && t.status == EntryStatus::Ok)
        .and_then(|t| t.target);
    [diffuse, target]
}

/// Resolve only a named image payload, preserving unset, freed and unsupported whites.
/// Return its id so binding invalidation also follows CanvasTexture/proxy dependencies.
pub(super) fn pending_image(
    state: &ResolvedState,
    id: Id,
    delivery: &crate::delivery::DeliveryPrefs,
    kept: &HashMap<Id, Hash, payloads::HashBuild>,
    payloads: &PayloadStore,
) -> Option<Id> {
    let mut t = state.textures.get(&id)?;
    if t.status != EntryStatus::Ok {
        return None;
    }
    if t.kind == TextureKind::Canvas {
        t = state.textures.get(&t.canvas.as_ref()?.diffuse?)?;
        if t.status != EntryStatus::Ok {
            return None;
        }
    }
    if t.kind == TextureKind::Proxy {
        t = state.textures.get(&t.target?)?;
    }
    if t.status != EntryStatus::Ok || t.kind != TextureKind::Image {
        return None;
    }
    let Some(hash) = kept
        .get(&t.id)
        .copied()
        .or_else(|| delivery.select(t).map(|s| s.hash))
    else {
        // No payload is chosen yet, but one is coming: loading, like a fetch in flight.
        return delivery.awaits(t).then_some(t.id);
    };
    // A released entry keeps its metadata while its pixels are fetched again: still pending.
    (!payloads.has_pixels(&hash)).then_some(t.id)
}

/// Whether a resident texture of `kind` can be bound by a draw: an image or placeholder on the
/// GPU, or (render-stream/16) a viewport's surface alias.
pub(super) fn bindable(kind: TextureKind) -> bool {
    matches!(
        kind,
        TextureKind::Image | TextureKind::Placeholder | TextureKind::Viewport
    )
}

impl TableView<'_> {
    /// PM3: a multimesh's floats when GLES3 would draw it (`ok`, `TRANSFORM_2D`, a mesh set) and
    /// the store holds its whole buffer.
    fn mm_floats(&self, m: &crate::state::Multimesh) -> Option<&[f32]> {
        if m.status != EntryStatus::Ok
            || m.format != crate::state::MultimeshFormat::D2
            || m.mesh.is_none()
        {
            return None;
        }
        let want = m.instances.max(0) as usize * m.stride() as usize;
        self.payloads
            .multimeshes
            .get(m.id)
            .map(|b| &b.floats[..])
            .filter(|f| f.len() == want)
    }

    /// PM3: what an `add_multimesh` lowering read of `m`, but its floats.
    fn mm_key(&self, m: &crate::state::Multimesh, drawable: bool) -> u64 {
        use std::hash::{Hash as _, Hasher as _};
        let mut h = std::collections::hash_map::DefaultHasher::new();
        (
            drawable,
            m.status.as_str(),
            m.mesh,
            m.instances,
            m.visible,
            m.colors,
            m.custom,
        )
            .hash(&mut h);
        for v in m.custom_aabb.unwrap_or([0.0; 6]) {
            h.write_u32(v.to_bits());
        }
        h.finish()
    }
}

impl lower::Tables for TableView<'_> {
    fn region_preview(&self, wire: Id, source: [f32; 4]) -> Option<(Id, [u32; 2], crate::meta::PreviewRegion)> {
        if self.loading_placeholder != LoadingPlaceholder::Preview { return None; }
        let id = loading_previews::image_id(self.state, wire)?;
        if pending_image(self.state, wire, self.delivery, self.kept, self.payloads).is_none() { return None; }
        let t = self.state.textures.get(&id)?;
        let size = t.logical_size().map(|n| n.max(1) as u32);
        let key = crate::meta::preview_region_key(source.map(f64::from), size)?;
        let p = self.previews.get(&(t.hash?, Some(key), size))?;
        Some((p.id, size, key))
    }

    fn texture_draw(&self, id: Id) -> lower::TexDraw {
        use lower::TexDraw;
        let Some(t) = self.state.textures.get(&id) else {
            return TexDraw::Skip;
        };
        if t.kind == TextureKind::Canvas && t.status == EntryStatus::Ok {
            // A canvas texture draws its diffuse; RID() (unset, freed, not drawable) is white.
            let drawn = match t
                .canvas
                .as_ref()
                .and_then(|c| c.diffuse)
                .and_then(|d| self.state.textures.get(&d))
            {
                Some(d) if d.kind != TextureKind::Canvas => match self.drawable(d) {
                    TexDraw::Skip
                        if self.loading_placeholder != LoadingPlaceholder::White
                            && pending_image(
                                self.state,
                                d.id,
                                self.delivery,
                                self.kept,
                                self.payloads,
                            )
                            .is_some() =>
                    {
                        TexDraw::Skip
                    }
                    TexDraw::Skip => TexDraw::White,
                    other => other,
                },
                _ => TexDraw::White,
            };
            // Its shading applies to a white diffuse too.
            return if drawn == TexDraw::White
                && t.canvas
                    .as_ref()
                    .is_some_and(|c| maps::shades(c, self.lighting_enabled))
            {
                TexDraw::CanvasWhite
            } else {
                drawn
            };
        }
        self.drawable(t)
    }
    fn mesh(&self, id: Id) -> Option<(Vec<&MeshGeometry>, Rect)> {
        let m = self.state.meshes.get(&id)?;
        if m.status != EntryStatus::Ok {
            return None;
        }
        // The resident surfaces (G7t: native residency, so the mesh sabotages act on pixels).
        let (surfaces, custom) = self.meshes.drawn(id, self.payloads)?;
        let mut aabb: Option<[f32; 6]> = None;
        for g in &surfaces {
            // MeshStorage::mesh_get_aabb: the surfaces' AABBs merged (AABB::merge).
            aabb = Some(match aabb {
                None => g.aabb,
                Some(a) => {
                    let lo = [
                        a[0].min(g.aabb[0]),
                        a[1].min(g.aabb[1]),
                        a[2].min(g.aabb[2]),
                    ];
                    let hi = [
                        (a[0] + a[3]).max(g.aabb[0] + g.aabb[3]),
                        (a[1] + a[4]).max(g.aabb[1] + g.aabb[4]),
                        (a[2] + a[5]).max(g.aabb[2] + g.aabb[5]),
                    ];
                    [
                        lo[0],
                        lo[1],
                        lo[2],
                        hi[0] - lo[0],
                        hi[1] - lo[1],
                        hi[2] - lo[2],
                    ]
                }
            });
        }
        let c = custom;
        let rect = if c.iter().any(|v| *v != 0.0) {
            [c[0], c[1], c[3], c[4]]
        } else {
            let a = aabb.unwrap_or([0.0; 6]);
            [a[0], a[1], a[3], a[4]]
        };
        Some((surfaces, rect))
    }
    fn multimesh_key(&self, id: Id) -> Option<u64> {
        let m = self.state.multimeshes.get(&id)?;
        Some(self.mm_key(m, self.mm_floats(m).is_some()))
    }
    fn multimesh(&self, id: Id) -> Option<lower::MultimeshDraw> {
        let m = self.state.multimeshes.get(&id)?;
        let stride = m.stride() as usize;
        let count = m.drawn_instances().max(0) as usize;
        let floats = self.mm_floats(m);
        let drawable = floats.is_some();
        let mesh = m.mesh.filter(|_| drawable);
        let custom = m.custom_aabb.unwrap_or([0.0; 6]);
        let rect = if custom.iter().any(|v| *v != 0.0) {
            [custom[0], custom[1], custom[3], custom[4]]
        } else {
            // _multimesh_re_create_aabb over the drawn instances: each instance's transform of
            // the mesh's AABB, merged (AABB() when none).
            let mesh_rect = mesh.and_then(|mid| self.mesh(mid)).map(|(_, r)| r);
            let mut out: Option<Rect> = None;
            if let (Some(f), Some(r)) = (floats, mesh_rect) {
                for i in 0..count {
                    let d = &f[i * stride..i * stride + 8];
                    let t: Xform = [d[0], d[4], d[1], d[5], d[3], d[7]];
                    let b = geom::xform_rect(&t, &r);
                    out = Some(match out {
                        Some(a) => geom::merge(&a, &b),
                        None => b,
                    });
                }
            }
            out.unwrap_or([0.0; 4])
        };
        Some(lower::MultimeshDraw {
            mesh,
            count: if drawable { count as u32 } else { 0 },
            rect,
            key: self.mm_key(m, drawable),
        })
    }
    fn particles(&self, id: Id) -> Option<lower::MultimeshDraw> {
        use std::hash::{Hash as _, Hasher as _};
        let p = self.state.particles.get(&id)?;
        let mesh = particles_mesh(self.state, id);
        let amount = p.amount.max(0) as usize;
        let drawable = particles_drawable(self.state, self.payloads, p);
        let aabb = p.floats.as_ref().map(|f| f.custom_aabb).unwrap_or([0.0; 6]);
        let rect = [aabb[0], aabb[1], aabb[3], aabb[4]];
        let mut h = std::collections::hash_map::DefaultHasher::new();
        (drawable, p.status.as_str(), mesh, p.amount).hash(&mut h);
        if self.payloads.particles.get(id).is_some_and(|b| b.gpu) {
            true.hash(&mut h);
        }
        for v in rect {
            v.to_bits().hash(&mut h);
        }
        Some(lower::MultimeshDraw {
            mesh: mesh.filter(|_| drawable),
            count: if drawable { amount as u32 } else { 0 },
            rect,
            key: h.finish(),
        })
    }
}

/// Whether emitter `p` draws: it has a mesh, and a simulated buffer of its present `amount`.
pub(super) fn particles_drawable(
    state: &ResolvedState,
    store: &PayloadStore,
    p: &crate::state::Particles,
) -> bool {
    let floats = p.amount.max(0) as usize * particles::PT_INSTANCE_FLOATS;
    p.status == EntryStatus::Ok
        && p.mode == crate::state::ParticlesMode::D2
        && particles_mesh(state, p.id).is_some()
        && store.particles.get(p.id).is_some_and(|b| b.gpu || b.floats.len() == floats)
}

/// PM6b: an emitter's first draw pass mesh (GLES3 draws `particles_get_draw_pass_mesh(p, 0)`).
pub(super) fn particles_mesh(state: &ResolvedState, id: Id) -> Option<Id> {
    state
        .particles
        .get(&id)
        .and_then(|p| p.draw_passes.first().copied().flatten())
}

impl<'p> ParamIndex<'p> {
    pub(super) fn new(params: &'p [Param]) -> Self {
        let map = (params.len() > 8).then(|| {
            let mut m: HashMap<&'p str, &'p Param> = HashMap::with_capacity(params.len());
            for p in params {
                if p.value != crate::state::ParamValue::Nil {
                    m.entry(&*p.name).or_insert(p);
                }
            }
            m
        });
        ParamIndex { params, map }
    }

    pub(super) fn get(&self, name: &str) -> Option<&'p Param> {
        match &self.map {
            Some(m) => m.get(name).copied(),
            None => programs::param(self.params, name),
        }
    }
}

pub(super) fn canvas_modulate(state: &ResolvedState, canvas: Id, ignore_root: bool) -> [f32; 4] {
    match state.canvases.get(&canvas) {
        Some(c) if c.root && ignore_root => WHITE,
        Some(c) => c.modulate,
        None => WHITE,
    }
}

/// G7o4: an item's row flags: [`ITEM_UNTEXTURED`] when every draw of its lowering is white and
/// not MSDF (so the builtin program draws it as the white texel whatever texture is bound).
pub(super) fn row_flags(lowered: &Lowered) -> u32 {
    if !lowered.draws.is_empty()
        && lowered
            .draws
            .iter()
            .all(|d| d.tex.is_white() && d.msdf.is_none())
    {
        ITEM_UNTEXTURED
    } else {
        0
    }
}

pub(super) fn mul4(a: [f32; 4], b: [f32; 4]) -> [f32; 4] {
    [a[0] * b[0], a[1] * b[1], a[2] * b[2], a[3] * b[3]]
}

pub(super) const WHITE: [f32; 4] = [1.0; 4];
pub(super) const Z_MIN: i64 = -4096;
pub(super) const Z_MAX: i64 = 4096;

/// Resolve the item's z in its canvas, including Godot's per-level clamp.
pub fn absolute_z(parent_z: i64, it: &Item) -> i64 {
    if it.z_relative {
        (parent_z + it.z_index).clamp(Z_MIN, Z_MAX)
    } else {
        it.z_index
    }
}

/// A canvas filter and repeat as [`Sampler`] bits. `mips` is the session's `canvas2d` sampling:
/// with it a mipmap filter asks for the levels below level 0, which [`mips::sampled_levels`]
/// takes back for a texture without them.
pub(super) fn sampler_bits(
    filter: Filter,
    repeat: Repeat,
    force_repeat: bool,
    mips: Option<mips::MipSampling>,
) -> u32 {
    let levels = mips.map_or(0, |m| match filter {
        Filter::NearestMipmaps | Filter::LinearMipmaps => m.bits(false),
        Filter::NearestMipmapsAnisotropic | Filter::LinearMipmapsAnisotropic => m.bits(true),
        _ => 0,
    });
    let linear = matches!(
        filter,
        Filter::Linear | Filter::LinearMipmaps | Filter::LinearMipmapsAnisotropic
    );
    let wrap = if force_repeat {
        Sampler::REPEAT
    } else {
        match repeat {
            Repeat::Enabled => Sampler::REPEAT,
            Repeat::Mirror => Sampler::MIRROR,
            _ => Sampler::CLAMP,
        }
    };
    (if linear { Sampler::LINEAR } else { 0 }) | wrap | levels
}

/// Resolves material state once for the walk and single-item proofs. Diagnostics are returned
/// separately so a read-only proof cannot change applier bookkeeping.
pub(super) fn resolve_material(
    state: &ResolvedState,
    material: Option<Id>,
    sabotage: &ApplySabotage,
    programs: &HashMap<Hash, ProgramEntry, payloads::HashBuild>,
    deferred: &HashSet<Hash, payloads::HashBuild>,
    linking: &HashSet<Hash, payloads::HashBuild>,
) -> (MaterialEff, Option<ApplyShortcut>) {
    let mut note = None;
    let eff = (|| {
        if sabotage.ignore_material {
            return NO_MATERIAL;
        }
        let Some(mid) = material else {
            return NO_MATERIAL;
        };
        let Some(m) = state.materials.get(&mid) else {
            return NO_MATERIAL;
        };
        let shader = m.shader.and_then(|sid| state.shaders.get(&sid));
        let reads_screen = shader.is_some_and(|s| s.uses.contains(&ShaderUse::ScreenTexture));
        if m.status != EntryStatus::Ok {
            note = Some(ApplyShortcut::MaterialUnsupportedDefault);
            return refused(reads_screen);
        }
        let Some(s) = shader else {
            return NO_MATERIAL;
        };
        if s.status != EntryStatus::Ok {
            note = Some(ApplyShortcut::MaterialUnsupportedDefault);
            return refused(reads_screen);
        }
        // A shader drawn by its program (custom, or a `particles_animation` template) whose code
        // a live client deferred (still loading, or unavailable) and that has no program: the
        // owner's own draws (and every user inheriting the material) are omitted until the code
        // arrives and compiles; descendants with their own material, and the traversal, stay.
        // A program still linking omits the same draws until it is registered.
        if !deferred.is_empty() || !linking.is_empty() {
            if let Some(h) = s.hash {
                let by_program = s
                    .builtin
                    .as_ref()
                    .is_none_or(|b| b.particles_animation && !sabotage.no_flipbook);
                if by_program
                    && (deferred.contains(&h) || linking.contains(&h))
                    && !programs.contains_key(&h)
                {
                    let why = if deferred.contains(&h) {
                        ApplyShortcut::ShaderUnavailable
                    } else {
                        ApplyShortcut::ShaderLinking
                    };
                    note = Some(why);
                    return MaterialEff {
                        skip: true,
                        ..NO_MATERIAL
                    };
                }
            }
        }
        let blend_of = |b: BlendMode| match b {
            BlendMode::Mix => Blend::Mix,
            BlendMode::Add => Blend::Add,
            BlendMode::Sub => Blend::Sub,
            BlendMode::Mul => Blend::Mul,
            BlendMode::PremulAlpha => Blend::PremulAlpha,
            BlendMode::Disabled => Blend::Disabled,
        };
        // PM3: a `particles_animation` template draws as its item-space program once one is
        // defined (the flipbook is its vertex() over INSTANCE_CUSTOM.z); until then, or when
        // refused, as the builtin it names.
        let flipbook = !sabotage.no_flipbook
            && s.builtin.as_ref().is_some_and(|b| b.particles_animation)
            && s.hash
                .is_some_and(|h| matches!(programs.get(&h), Some(ProgramEntry::Ready(_))));
        if let (Some(b), false) = (&s.builtin, flipbook) {
            return MaterialEff {
                blend: blend_of(b.blend_mode),
                unshaded: b.light_mode == LightMode::Unshaded,
                light_only: b.light_mode == LightMode::LightOnly,
                program: None,
                screen: None,
                skip: false,
            };
        }
        // G7s: a custom shader draws as its item-space program; a refused one (transpile,
        // compile, or withheld code without a library) as no material, like the native
        // receiver's shaderless material; one the adapter never registered with the builtin
        // program (`slice-shader-builtin`, typed `gsw-shader-builtin`).
        match s.hash.and_then(|h| programs.get(&h).map(|e| (h, e))) {
            Some((hash, ProgramEntry::Ready(info))) => MaterialEff {
                blend: blend_of(info.blend),
                unshaded: info.light == LightMode::Unshaded,
                light_only: info.light == LightMode::LightOnly,
                program: Some((mid, hash)),
                // The wire's `uses` decides whether GLES3 copies here; the code says if with mips.
                screen: reads_screen.then(|| info.screen.unwrap_or(false)),
                skip: false,
            },
            Some((_, ProgramEntry::Refused { reason, .. })) => {
                if *reason == super::globals::SHADER_GLOBAL {
                    note = Some(ApplyShortcut::ShaderGlobal);
                }
                refused(reads_screen)
            }
            None => {
                note = Some(ApplyShortcut::ShaderBuiltin);
                refused(reads_screen)
            }
        }
    })();
    (eff, note)
}
