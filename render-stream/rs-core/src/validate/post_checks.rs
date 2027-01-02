//! Post-application checks and resource-name tracking.

use super::*;

impl Validator {
    // --------------------------------------------------------------------------------- checks

    /// Everything `accept` checks after `applyTransaction`, in order.
    pub(super) fn post_checks(&mut self, offset: usize) -> Result<(), Error> {
        if let Some(id) = self.cv_stable {
            return Err(Error::new(
                "content-version-stable",
                format!("record at offset {offset}: item {id}'s commands equal the base's, but its content_version moved"),
            ));
        }
        self.check_shader_time(offset)?;
        self.check_invariants()?;
        self.check_delivery(offset)?;
        self.check_adoption(offset)?;
        self.check_versions(offset)?;
        self.check_resources(offset)?;
        self.check_unnamed(offset)?;
        self.check_id_reuse(offset)?;
        self.check_viewports(offset)?;
        // An inherited reference can become invalid only on removal.
        if self.session.canvas2d.is_some_and(|g| g.version >= 2) {
            let missing = |id: &Id| !self.state.skeletons.contains_key(id);
            let dangling = if self.removed.skeletons.is_empty() {
                self.tx.items.iter().filter_map(|it| it.skeleton).find(missing)
            } else {
                self.state.items.values().filter_map(|it| it.skeleton).find(missing)
            };
            if let Some(id) = dangling {
                return Err(Error::new("skeleton-ref", format!("record at offset {offset}: missing skeleton {id}")));
            }
        }
        Ok(())
    }

    /// /11: computes the transaction's change to names(S) from its undo log (each changed or
    /// removed entry's old names out, its new names in: O(delta)) into `names_delta`, then checks
    /// `resource-unnamed`: every record accepted since the previous transaction is in names(S).
    fn check_unnamed(&mut self, offset: usize) -> Result<(), Error> {
        let inline_max = self.session.resources.inline_max_bytes;
        let delta = &mut self.names_delta;
        delta.clear();
        let st = &self.state;
        let mut add = |h: Hash, required: bool, decoded_image: bool, by: i64| {
            let e = delta.entry(h).or_default();
            e.all += by;
            if decoded_image {
                e.preview_images += by;
            }
            if required {
                e.required += by;
            }
        };
        let mut ids: [Vec<Id>; 3] = Default::default();
        for u in &self.undo {
            match u {
                Undo::Texture(id, prev) => {
                    if let Some(p) = prev {
                        texture_names(p, inline_max, &mut |h, r, image| add(h, r, image, -1));
                    }
                    ids[0].push(*id);
                }
                Undo::Mesh(id, prev) => {
                    if let Some(p) = prev {
                        mesh_names(p, inline_max, &mut |h, r| add(h, r, false, -1));
                    }
                    ids[1].push(*id);
                }
                Undo::Shader(id, prev) => {
                    if let Some(p) = prev {
                        shader_names(p, inline_max, &mut |h, r| add(h, r, false, -1));
                    }
                    ids[2].push(*id);
                }
                _ => {}
            }
        }
        for v in ids.iter_mut() {
            sorted_dedup(v);
        }
        for id in &ids[0] {
            if let Some(t) = st.textures.get(id) {
                texture_names(t, inline_max, &mut |h, r, image| add(h, r, image, 1));
            }
        }
        for id in &ids[1] {
            if let Some(m) = st.meshes.get(id) {
                mesh_names(m, inline_max, &mut |h, r| add(h, r, false, 1));
            }
        }
        for id in &ids[2] {
            if let Some(s) = st.shaders.get(id) {
                shader_names(s, inline_max, &mut |h, r| add(h, r, false, 1));
            }
        }
        // rigid3d 3 and 4: the world's payloads are named as the tables' are, and are never inline.
        for (world, by) in [(&self.rigid3d_named, -1), (&self.tx.rigid3d_named, 1)] {
            for hash in world.iter().flat_map(|w| w.hashes()) {
                add(hash, false, false, by);
            }
        }
        for (world, by) in [(&self.rigid3d_scene, -1), (&self.tx.rigid3d_scene, 1)] {
            for hash in world.iter().flat_map(|w| w.hashes()) {
                add(hash, false, false, by);
            }
        }
        // W11d: the records before a transport skip named skipped states (transport_skip).
        let since_tx: &[Hash] = if self.skipping { &[] } else { &self.since_tx };
        for h in since_tx {
            let now = self.names.get(h).map_or(0, |n| n.all)
                + self.names_delta.get(h).map_or(0, |n| n.all);
            if now <= 0 {
                return Err(Error::new(
                    "resource-unnamed",
                    format!(
                        "record at offset {offset}: the resource record for hash {} is not named by this transaction's resolved state",
                        h.to_hex()
                    ),
                ));
            }
        }
        Ok(())
    }

    /// /11: names(S) ← names(S) + delta, then the prune C ← C ∩ names(S). Every hash of C was
    /// named by the base or brought by a record that S names (`resource-unnamed`), so a hash
    /// leaves C exactly when its count drops to zero here.
    pub(super) fn commit_names(&mut self) {
        self.since_tx.clear();
        for (h, d) in self.names_delta.drain() {
            if d.all == 0 && d.required == 0 && d.preview_images == 0 {
                continue;
            }
            let e = self.names.entry(h).or_default();
            e.all += d.all;
            e.required += d.required;
            let previews_before = e.preview_images;
            e.preview_images += d.preview_images;
            if previews_before > 0 && e.preview_images == 0 && !self.hints.contains_key(&h) {
                self.preview_name_removals += 1;
            }
            if e.all <= 0 {
                self.names.remove(&h);
                self.released.push(h);
                if !self.no_prune && self.carried.remove(&h).is_some() {
                    self.pruned.push(h);
                }
            }
        }
        if self.skipping && !self.no_prune {
            // W11d (transport_skip): a record of a skipped transaction may name nothing S names,
            // so C is pruned to names(S) whole once, here.
            let names = &self.names;
            let (released, pruned) = (&mut self.released, &mut self.pruned);
            self.carried.retain(|h, _| {
                let keep = names.contains_key(h);
                if !keep {
                    released.push(*h);
                    pruned.push(*h);
                }
                keep
            });
        }
        self.released.sort_unstable_by(|a, b| a.0.cmp(&b.0));
        self.released.dedup();
        self.pruned.sort_unstable_by(|a, b| a.0.cmp(&b.0));
    }

    /// P3-TM (render-stream.md "Transaction record"; `shader-time`): a /10 transaction carries
    /// `shader_time` exactly when its resolved state holds an `ok` shader whose `uses` names
    /// `time`.
    fn check_shader_time(&self, offset: usize) -> Result<(), Error> {
        let reads = self
            .state
            .shaders
            .values()
            .any(|s| s.status == EntryStatus::Ok && s.uses.contains(&ShaderUse::Time));
        if reads != self.tx.shader_time_f.is_some() {
            return Err(Error::new(
                "shader-time",
                format!(
                    "record at offset {offset}: \"shader_time\" must be present exactly when the state holds an ok shader that uses time (it reads: {reads})"
                ),
            ));
        }
        Ok(())
    }

    /// `checkDeliveryInvariants` (render-stream.md "Textures and variants"; `delivery-entry`): variants
    /// sit only on an ok image; they are sorted by encoding with at most one each; every one is an
    /// encoding the session's mode offers; a `block` variant carries a block format and null
    /// params; a Basis variant carries null format and params that start with the session's
    /// encoder; no variant repeats a hash of its entry; and a block format is never the base
    /// payload of an ok entry (legal only as a variant). Over what the transaction carries.
    fn check_delivery(&self, offset: usize) -> Result<(), Error> {
        let Some(delivery) = &self.session.resources.texture_delivery else {
            return Ok(());
        };
        for t in &self.tx.textures {
            let err = |msg: String| {
                Error::new(
                    "delivery-entry",
                    format!("record at offset {offset}: texture {}: {msg}", t.id),
                )
            };
            let ok_image = t.kind == TextureKind::Image && t.status == EntryStatus::Ok;
            if let Some(f) = t.format.as_deref().filter(|f| ok_image && payload::block_format(f).is_some()) {
                return Err(err(format!(
                    "the base payload format {f} is a block format (legal only as a variant)"
                )));
            }
            if !t.variants.is_empty() && !ok_image {
                return Err(err("only an \"ok\" image entry carries variants".into()));
            }
            let settled = |v: &TextureVariant| t.pending.has(v.encoding);
            if t.pending.any()
                && (!ok_image
                    || delivery.mode != "astc"
                    || self.session.stream.transport == "file"
                    || t.variants.iter().any(settled))
            {
                return Err(err(
                    "pending requires a live ok image without the named variants in astc mode"
                        .into(),
                ));
            }
            if t.pending.astc4096 && astc4096_size(t.width, t.height).is_none() {
                return Err(err("pending astc4096 on an entry within 4096".into()));
            }
            let mut previous: Option<usize> = None;
            let mut hashes: Vec<Hash> = t.hash.into_iter().collect();
            for v in &t.variants {
                let order = VariantEncoding::ALL.iter().position(|&e| e == v.encoding).unwrap();
                let name = v.encoding.as_str();
                if previous.is_some_and(|p| order <= p) {
                    return Err(err(format!(
                        "variants are not sorted by encoding with at most one each ({name})"
                    )));
                }
                previous = Some(order);
                if !meta::mode_offers(delivery.mode, v.encoding) {
                    return Err(err(format!(
                        "a {name} variant, but the session's mode \"{}\" does not offer it",
                        delivery.mode
                    )));
                }
                if v.payload_bytes < 1 {
                    return Err(err(format!("a {name} variant has payload_bytes 0")));
                }
                if hashes.contains(&v.hash) {
                    return Err(err(format!("a {name} variant repeats a hash of the same entry")));
                }
                hashes.push(v.hash);
                if v.encoding == VariantEncoding::Block {
                    match v.format.as_deref() {
                        Some(f) if payload::block_format(f).is_some() => {}
                        other => {
                            return Err(err(format!(
                                "a block variant's format {} is not a block format",
                                other.unwrap_or("null")
                            )))
                        }
                    }
                    if v.params.is_some() {
                        return Err(err("a block variant has params".into()));
                    }
                } else {
                    if v.encoding.is_astc() {
                        if v.format.as_deref() != Some("ASTC_4x4") {
                            return Err(err(format!("an {name} variant requires format ASTC_4x4")));
                        }
                        if v.encoding.body_size(t.width, t.height).is_none() {
                            return Err(err(format!("an {name} variant on an entry within 4096")));
                        }
                        if !v.astc_params_match() {
                            return Err(err(format!("an {name} variant has another size's params")));
                        }
                    } else if v.format.is_some() {
                        return Err(err(format!("a {name} variant has a format")));
                    }
                    let Some(encoder) = &delivery.encoder else {
                        return Err(err(format!(
                            "a {name} variant, but the session declares no encoder"
                        )));
                    };
                    let prefixed = v
                        .params
                        .as_deref()
                        .is_some_and(|p| p.starts_with(&format!("{encoder}/")));
                    if !prefixed {
                        return Err(err(format!(
                            "a {name} variant's params do not start with the declared encoder {encoder}"
                        )));
                    }
                }
            }
        }
        Ok(())
    }

    /// `checkAdoptionInvariants` (`adoption-entry`,
    /// `decode-entry`), over what the transaction carries: an "adopted" origin on any canvas, item,
    /// texture, mesh, shader or material needs a session that declares `adoption`, and a texture's
    /// `source_format` is non-null only on an "ok" image whose payload format differs from it, in
    /// a session whose `resources.decode` is "engine". Any entry an earlier transaction carried
    /// was checked then, so this is the whole-state check TypeScript runs.
    fn check_adoption(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let e = |code: &'static str, msg: String| {
            Error::new(code, format!("record at offset {offset}: {msg}"))
        };
        if self.session.adoption.is_none() {
            let adopted = |what: &str, id: Id| {
                e(
                    "adoption-entry",
                    format!("{what} {id} has origin \"adopted\", but the session declares no adoption"),
                )
            };
            for c in &tx.canvases {
                if c.origin == Origin::Adopted {
                    return Err(adopted("canvas", c.id));
                }
            }
            for i in &tx.items {
                if i.origin == Origin::Adopted {
                    return Err(adopted("item", i.id));
                }
            }
            for t in &tx.textures {
                if t.origin == Origin::Adopted {
                    return Err(adopted("texture", t.id));
                }
            }
            for m in &tx.meshes {
                if m.origin == Origin::Adopted {
                    return Err(adopted("mesh", m.id));
                }
            }
            for s in &tx.shaders {
                if s.origin == Origin::Adopted {
                    return Err(adopted("shader", s.id));
                }
            }
            for m in &tx.materials {
                if m.origin == Origin::Adopted {
                    return Err(adopted("material", m.id));
                }
            }
            for p in &tx.particles {
                if p.origin == Origin::Adopted {
                    return Err(adopted("particles", p.id));
                }
            }
            for vp in &tx.viewports {
                if vp.origin == Origin::Adopted && vp.bad.is_none() {
                    return Err(adopted("viewport", vp.id));
                }
            }
        }
        // render-stream.md "Non-root viewports": an adopted viewport or proxy entry holds no bytes
        // to distrust, so its adopted_content is "current".
        for t in &tx.textures {
            if matches!(t.kind, TextureKind::Viewport | TextureKind::Proxy)
                && t.origin == Origin::Adopted
                && t.adopted_content != Some(AdoptedContent::Current)
            {
                return Err(e(
                    "adoption-entry",
                    format!(
                        "texture {}: an adopted {} entry's adopted_content must be \"current\"",
                        t.id,
                        t.kind.as_str()
                    ),
                ));
            }
        }
        let decode_engine = self.session.resources.decode == Some("engine");
        for t in &tx.textures {
            let Some(source) = &t.source_format else {
                continue;
            };
            if t.kind != TextureKind::Image || t.status != EntryStatus::Ok {
                return Err(e(
                    "decode-entry",
                    format!("texture {}: source_format needs an \"ok\" image entry", t.id),
                ));
            }
            if t.format.as_deref() == Some(&**source) {
                return Err(e(
                    "decode-entry",
                    format!(
                        "texture {}: source_format equals the payload format {source}",
                        t.id
                    ),
                ));
            }
            if !decode_engine {
                return Err(e(
                    "decode-entry",
                    format!(
                        "texture {} declares source_format {source}, but the session's resources.decode is not \"engine\"",
                        t.id
                    ),
                ));
            }
        }
        Ok(())
    }
}
