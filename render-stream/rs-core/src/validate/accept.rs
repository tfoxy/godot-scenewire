//! Record acceptance, transaction orchestration and item metadata.

use super::*;

impl Validator {
    /// Select parameters-only playback at construction, before any record or cache lookup.
    /// A new validator is required to change policy.
    pub fn parameters_only(mut self) -> Self {
        assert_eq!(self.tx_count, 0);
        self.wire_shaders = Some(IdTable::default());
        self
    }

    /// Validates and applies one record (`record` includes its u32 length prefix; `offset` is its
    /// place in the recording, for messages). On an error nothing changes.
    pub fn accept(&mut self, record: &[u8], offset: usize) -> Result<Accepted, Error> {
        let Some(mut playback) = self.wire_shaders.take() else {
            return self.accept_wire(record, offset);
        };
        std::mem::swap(&mut playback, &mut self.state.shaders);
        let result = self.accept_wire(record, offset);
        if matches!(result, Ok(Accepted::Transaction)) {
            if self.delta.full {
                playback.clear();
                self.state.withheld_shaders.clear();
            }
            for id in &self.delta.shaders_removed {
                playback.remove(id);
                self.state.withheld_shaders.remove(id);
            }
            for &id in &self.delta.shaders_upserted {
                let mut shader = self.state.shaders[&id].clone();
                // No source or lookup key, even for a warm hash, a local library,
                // an animated canvas builtin or a particle switch declaration.
                if shader.source == Some(ShaderSource::Withheld) {
                    self.state.withheld_shaders.insert(id);
                } else {
                    self.state.withheld_shaders.remove(&id);
                }
                shader.source = None;
                shader.hash = None;
                shader.payload_bytes = 0;
                playback.insert(id, shader);
            }
        }
        self.wire_shaders = Some(std::mem::replace(&mut self.state.shaders, playback));
        result
    }

    fn accept_wire(&mut self, record: &[u8], offset: usize) -> Result<Accepted, Error> {
        if self.end_seen {
            return Err(Error::new(
                "trailing-bytes",
                format!("data follows the end record (record at offset {offset})"),
            ));
        }
        // TAG1: the ask and an orphan are judged from the canonical meta's prefix, before the
        // record's own schema (an unasked viewer is told `item-meta-unexpected` whatever it holds).
        if record.len() >= 8 + item_meta::PREFIX.len()
            && wire::le_u32(record, 4) as usize >= item_meta::PREFIX.len()
            && &record[8..8 + item_meta::PREFIX.len()] == item_meta::PREFIX
        {
            self.item_meta_precheck(offset)?;
        }
        if !self.session.client_tweens && record.get(8..).is_some_and(|m|m.starts_with(b"{\"type\":\"tween\"")) {
            return Err(Error::new("meta-schema","tween without grant"));
        }
        if self.flipbooks.is_none()
            && record
                .get(8..)
                .is_some_and(|m| m.starts_with(b"{\"type\":\"flipbook\""))
        {
            return Err(Error::new("meta-schema", "flipbook without grant"));
        }
        if !self.session.input_echo
            && record
                .get(8..)
                .is_some_and(|m| m.starts_with(b"{\"type\":\"input_echo"))
        {
            return Err(Error::new("meta-schema", "input_echo without grant"));
        }
        let t = prof::start();
        let decoded = meta::decode_record_with(
            record,
            offset,
            self.opts.version,
            &mut self.bufs,
            &mut self.tx,
            !self.general_parser,
        );
        prof::add(prof::META, t);
        let mut tween_error = None;
        let decoded = match decoded {
            Err(e)
                if record
                    .get(8..)
                    .is_some_and(|m| m.starts_with(b"{\"type\":\"tween\""))
                    && matches!(e.code, "tween-offset" | "tween-time" | "tween-entry") =>
            {
                let header = crate::tweens::check_schema(record, offset)?;
                tween_error = Some(e);
                Decoded::Tween(Box::new(header))
            }
            other => other?,
        };
        // render-stream.md "Associated record order": input_echo, flipbook, tween, item_meta,
        // then the transaction, with nothing in between.
        if self.input_echo_pending.is_some()
            && !matches!(
                decoded,
                Decoded::Transaction | Decoded::ItemMeta(_) | Decoded::Tween(_) | Decoded::Flipbook(_)
            )
        {
            return Err(Error::new(
                "input-echo-association",
                "orphan or interposed input_echo record",
            ));
        }
        if self.flipbooks.as_ref().is_some_and(|f| f.pending.is_some())
            && !matches!(decoded, Decoded::Transaction | Decoded::ItemMeta(_) | Decoded::Tween(_))
        {
            return Err(Error::new("flipbook-association", "orphan or interposed flipbook record"));
        }
        if self.tween_pending.is_some()
            && !matches!(decoded, Decoded::Transaction | Decoded::ItemMeta(_))
        {
            return Err(Error::new(
                "tween-association",
                "orphan or interposed tween record",
            ));
        }
        self.plain_ok = false;
        self.pruned.clear();
        self.released.clear();
        self.bodies.clear();
        self.mm_buffers.clear();
        self.pt_emits.clear();
        self.input_echo_tx = None;
        self.input_echo_ready = None;
        let accepted = match decoded {
            Decoded::InputEchoReady(r) => {
                // Standalone: outside any associated record sequence (an open one is refused
                // above, or here when an item_meta record is waiting).
                self.item_meta_orphan(offset, "an input_echo_ready record")?;
                self.bytes_total += record.len() as u64;
                self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
                self.input_echo_ready = Some(r);
                Accepted::InputEchoReady { run: r.run }
            }
            Decoded::InputEcho(r) => {
                self.item_meta_orphan(offset, "an input_echo record")?;
                if self.tween_pending.is_some()
                    || self.flipbooks.as_ref().is_some_and(|f| f.pending.is_some())
                {
                    return Err(Error::new(
                        "input-echo-association",
                        "input_echo must come first in its associated records",
                    ));
                }
                self.bytes_total += record.len() as u64;
                self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
                self.input_echo_pending = Some(r);
                Accepted::InputEcho
            }
            Decoded::LoadingPreview(p) => {
                self.item_meta_orphan(offset, "a loading_preview record")?;
                if self.session.loading_previews.is_none() {
                    return Err(Error::new("meta-schema", "loading_preview without grant"));
                }
                if !self.preview_named(&p.hash) {
                    return Err(Error::new("preview-unknown", "preview hash is neither named nor hinted"));
                }
                let res = &self.session.resources;
                let inline = res.delivery == "inline" || self.hints.get(&p.hash).is_some_and(|h| h.payload_bytes <= res.inline_max_bytes)
                    || self.state.textures.values().any(|t| t.kind == TextureKind::Image && t.status == EntryStatus::Ok && t.hash == Some(p.hash) && t.payload_bytes <= res.inline_max_bytes);
                if inline {
                    return Err(Error::new("preview-inline", "preview payload travels inline"));
                }
                let grant = self.session.loading_previews.unwrap();
                let max = if p.region.is_some() { grant.region } else { grant.page };
                if p.width.max(p.height) > max {
                    return Err(Error::new("preview-size", "preview exceeds granted maximum"));
                }
                if let Some([x,y,w,h]) = p.region {
                    // Resolved entries carry logical overrides; hints only carry stored dimensions.
                    let sizes: Vec<_> = self.state.textures.values().filter(|t|
                        t.kind == TextureKind::Image && t.status == EntryStatus::Ok && t.hash == Some(p.hash))
                        .map(|t| t.logical_size()).collect();
                    let inside = |size: [i64; 2]| u64::from(x) + u64::from(w) <= size[0] as u64
                        && u64::from(y) + u64::from(h) <= size[1] as u64;
                    let valid = if sizes.is_empty() {
                        self.hints.get(&p.hash).is_some_and(|h| inside([h.width, h.height]))
                    } else { sizes.into_iter().all(inside) };
                    if !valid { return Err(Error::new("preview-region", "preview region outside logical texture")); }
                }
                self.bytes_total += record.len() as u64;
                self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
                let hash = p.hash;
                self.preview = Some(p);
                Accepted::LoadingPreview { hash }
            }
            Decoded::Flipbook(r) => {
                let Some(flipbooks) = &mut self.flipbooks else {
                    return Err(Error::new("meta-schema", "flipbook without grant"));
                };
                if self.item_meta_pending.is_some() {
                    return Err(Error::new("flipbook-association", "flipbook follows item_meta"));
                }
                self.bytes_total += record.len() as u64;
                self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
                flipbooks.pending = Some(r);
                Accepted::Flipbook
            }
            Decoded::Tween(r) => {
                self.item_meta_orphan(offset, "a tween record")?;
                if !self.session.client_tweens {
                    return Err(Error::new("meta-schema", "tween without grant"));
                }
                self.bytes_total += record.len() as u64;
                self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
                self.tween_pending = Some(r);
                self.tween_error = tween_error;
                Accepted::Tween
            }
            Decoded::Session(_) => {
                return Err(Error::new(
                    "duplicate-session",
                    format!("a second session record at offset {offset}"),
                ))
            }
            Decoded::Resource(r) => {
                self.item_meta_orphan(offset, "a resource record")?;
                self.accept_resource(record, offset, r)?
            }
            Decoded::Transaction => self.accept_transaction13(record, offset)?,
            Decoded::End(e) => {
                self.item_meta_orphan(offset, "the end record")?;
                self.accept_end(e)?
            }
            Decoded::ItemMeta(r) => self.accept_item_meta(record, offset, r)?,
            Decoded::ResourceHint(h) => {
                self.item_meta_orphan(offset, "a resource_hint record")?;
                self.accept_hint(record, offset, h)?
            }
            Decoded::ResourceUnhint(hash) => {
                self.item_meta_orphan(offset, "a resource_unhint record")?;
                self.accept_unhint(record, offset, hash)?
            }
        };
        let t = prof::start();
        let digest = match self.opts.digest {
            DigestPolicy::Inline => Some(wire::record_sha256(record)),
            DigestPolicy::Deferred | DigestPolicy::Never => None,
        };
        prof::add(prof::RECORD_DIGEST, t);
        self.digests.push(digest);
        Ok(accepted)
    }

    fn accept_resource(
        &mut self,
        record: &[u8],
        offset: usize,
        r: ResourceMeta,
    ) -> Result<Accepted, Error> {
        if self.session.rigid3d_missing.is_some() {
            // Every payload of this session is fetched, whatever the record holds.
            return Err(Error::new(
                "rigid3d-resource",
                format!(
                    "record at offset {offset}: a rigid3d {} session takes no resource inside the stream",
                    self.session.rigid3d_version
                ),
            ));
        }
        if self.carried.contains_key(&r.hash) && !self.skipping {
            // /11: "h ∈ C" (C is pruned after every transaction); /2-/10: ever carried. W11d:
            // after a transport skip the host may re-carry a hash a skipped transaction pruned.
            return Err(Error::new(
                "resource-duplicate",
                format!(
                    "record at offset {offset}: hash {} is still carried (in C)",
                    r.hash.to_hex()
                ),
            ));
        }
        let b = self.bufs.blocks[0];
        let bytes = &record[b.start..b.start + b.len];
        let len = b.len as i64;
        let carried = match payload::payload_kind(bytes, self.opts.version) {
            PayloadKind::OpacityMap => {
                let map = payload::decode_opacity(bytes)?;
                Carried::Opacity { width: map.width, height: map.height, len }
            }
            PayloadKind::Shader => {
                payload::decode_shader(bytes)?;
                Carried::Shader { len }
            }
            PayloadKind::Mesh => {
                let m = payload::decode_mesh(bytes)?;
                Carried::Mesh {
                    primitive: m.primitive,
                    format: m.format,
                    vertex_count: m.vertex_count,
                    index_count: m.index_count,
                    len,
                }
            }
            PayloadKind::Ktx2 => Carried::Ktx2 {
                shape: payload::decode_ktx2(bytes)?,
                len,
            },
            PayloadKind::Texture => {
                let t = payload::decode_texture_v(bytes, self.opts.version)?;
                Carried::Texture {
                    format: t.format,
                    width: t.width,
                    height: t.height,
                    mipmaps: t.mipmaps,
                    len,
                }
            }
        };
        if self.opts.verify_payload_hashes {
            let actual = wire::sha256(bytes);
            if actual != r.hash {
                return Err(Error::new(
                    "resource-hash",
                    format!(
                        "record at offset {offset}: payload sha256 {} disagrees with declared hash {}",
                        actual.to_hex(),
                        r.hash.to_hex()
                    ),
                ));
            }
        }
        self.carried.insert(r.hash, carried);
        self.since_tx.push(r.hash);
        // P3-SP: reuse the last payload's buffer (one allocation per growth, not per record).
        let mut buf = self.last_inline.take().map(|(_, v)| v).unwrap_or_default();
        buf.clear();
        buf.extend_from_slice(bytes);
        self.last_inline = Some((r.hash, buf));
        self.resource_records += 1;
        self.resource_bytes += r.bytes;
        self.bytes_total += record.len() as u64;
        self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
        Ok(Accepted::Resource { hash: r.hash })
    }

    /// /15 `resource_hint` (render-stream.md "Resource hint and unhint records"): `hint-inline`, then
    /// `hint-duplicate`. No `seq`, no credit, not a resource record: it counts only in
    /// `bytes_total` and `max_record_bytes`.
    fn accept_hint(
        &mut self,
        record: &[u8],
        offset: usize,
        h: Box<ResourceHint>,
    ) -> Result<Accepted, Error> {
        let res = &self.session.resources;
        // ASTC mode may advertise only block and ASTC, also in hints.
        let delivery = res.texture_delivery.as_ref();
        if delivery.is_some_and(|d| d.mode == "astc")
            || h.variants
                .iter()
                .any(|v| v.encoding.is_astc())
        {
            let mut hashes = vec![h.hash];
            for v in &h.variants {
                let valid = delivery.is_some_and(|d| {
                    d.mode == "astc"
                        && meta::mode_offers(d.mode, v.encoding)
                        && match v.encoding {
                            VariantEncoding::Block => {
                                v.format
                                    .as_deref()
                                    .is_some_and(|f| payload::block_format(f).is_some())
                                    && v.params.is_none()
                            }
                            VariantEncoding::Astc | VariantEncoding::Astc4096 => {
                                v.encoding.body_size(h.width, h.height).is_some()
                                    && v.astc_params_match()
                                    && v.format.as_deref() == Some("ASTC_4x4")
                                    && d.encoder.as_ref().is_some_and(|e| {
                                        v.params
                                            .as_deref()
                                            .is_some_and(|p| p.starts_with(&format!("{e}/")))
                                    })
                            }
                            _ => false,
                        }
                });
                if !valid || hashes.contains(&v.hash) {
                    return Err(Error::new("delivery-entry", format!(
                        "record at offset {offset}: resource_hint carries an invalid or duplicate variant in ASTC delivery"
                    )));
                }
                hashes.push(v.hash);
            }
        }
        if res.delivery == "inline" || h.payload_bytes <= res.inline_max_bytes {
            return Err(Error::new(
                "hint-inline",
                format!(
                    "record at offset {offset}: a resource_hint for {} (payload_bytes {}) in a session whose delivery is \"{}\" with inline_max_bytes {}",
                    h.hash.to_hex(),
                    h.payload_bytes,
                    res.delivery,
                    res.inline_max_bytes
                ),
            ));
        }
        if self.hints.contains_key(&h.hash) {
            return Err(Error::new(
                "hint-duplicate",
                format!(
                    "record at offset {offset}: hash {} is already hinted",
                    h.hash.to_hex()
                ),
            ));
        }
        let hash = h.hash;
        self.hints.insert(hash, h);
        self.hints_fresh.push(hash);
        self.bytes_total += record.len() as u64;
        self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
        Ok(Accepted::ResourceHint { hash })
    }

    /// /15 `resource_unhint`: `hint-unknown`.
    fn accept_unhint(
        &mut self,
        record: &[u8],
        offset: usize,
        hash: Hash,
    ) -> Result<Accepted, Error> {
        if self.hints.remove(&hash).is_none() {
            return Err(Error::new(
                "hint-unknown",
                format!(
                    "record at offset {offset}: hash {} is not hinted",
                    hash.to_hex()
                ),
            ));
        }
        if !self.preview_named(&hash) {
            self.preview_name_removals += 1;
        }
        self.hints_fresh.retain(|h| *h != hash);
        self.bytes_total += record.len() as u64;
        self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
        Ok(Accepted::ResourceUnhint { hash })
    }

    /// /15 `hint-meta`, on the transaction's resolved state: the `ok` image entries it carries
    /// against every hint, and every entry against the hints made since the last transaction
    /// (an untouched entry already held against the older hints).
    fn check_hint_meta(&self, offset: usize) -> Result<(), Error> {
        let check = |t: &Texture| -> Result<(), Error> {
            if t.kind != TextureKind::Image || t.status != EntryStatus::Ok {
                return Ok(());
            }
            let Some(h) = t.hash.and_then(|x| self.hints.get(&x)) else {
                return Ok(());
            };
            let mut differs = t.format.as_deref() != Some(&*h.format)
                || t.source_format != h.source_format
                || t.width != h.width
                || t.height != h.height
                || t.mipmaps != h.mipmaps
                || t.payload_bytes != h.payload_bytes;
            for v in &t.variants {
                if let Some(hv) = h.variants.iter().find(|x| x.encoding == v.encoding) {
                    differs |= hv.hash != v.hash || hv.payload_bytes != v.payload_bytes
                        || hv.format != v.format
                        || hv.params != v.params
                        || hv.opacity != v.opacity;
                }
            }
            if differs {
                return Err(Error::new(
                    "hint-meta",
                    format!(
                        "record at offset {offset}, {}: texture {} with hinted hash {} disagrees with its resource_hint",
                        where_(self.tx.seq),
                        t.id,
                        h.hash.to_hex()
                    ),
                ));
            }
            Ok(())
        };
        let mut ids: Vec<Id> = self.tx.textures.iter().map(|t| t.id).collect();
        if !self.hints_fresh.is_empty() {
            ids.extend(
                self.state
                    .textures
                    .values()
                    .filter(|t| t.hash.is_some_and(|x| self.hints_fresh.contains(&x)))
                    .map(|t| t.id),
            );
        }
        ids.sort_unstable();
        ids.dedup();
        for id in ids {
            if let Some(t) = self.state.textures.get(&id) {
                check(t)?;
            }
        }
        Ok(())
    }

    fn accept_end(&mut self, e: EndMeta) -> Result<Accepted, Error> {
        // /11 `resource-unnamed` (decision 6): no record may follow the last transaction.
        if let Some(h) = self.since_tx.first() {
            return Err(Error::new(
                "resource-unnamed",
                format!(
                    "the resource record for hash {} follows the last transaction (no transaction names it)",
                    h.to_hex()
                ),
            ));
        }
        // W11d: transactions a transport skip never let the validator see count too; their bytes
        // and kinds are unknown, so the end stats are not checked after one.
        if e.transactions != self.tx_count + self.skipped_tx {
            return Err(Error::new(
                "end-count-mismatch",
                format!(
                    "end record says {} transactions, but {} were seen",
                    e.transactions, self.tx_count
                ),
            ));
        }
        let s = e.stats;
        if self.skipped_tx > 0 {
            self.end_seen = true;
            return Ok(Accepted::End);
        }
        if s[0] as u64 != self.bytes_total
            || s[0] < 0
            || s[4] as u64 != self.max_record_bytes
            || s[4] < 0
            || s[5] != self.full_count
            || s[6] != self.patch_count
            || s[7] != self.resource_records
            || s[8] != self.resource_bytes
            || s[5].checked_add(s[6]) != Some(e.transactions)
        {
            return Err(Error::new(
                "end-stats-mismatch",
                "end record stats disagree with the recording",
            ));
        }
        self.end_seen = true;
        Ok(Accepted::End)
    }

    // --------------------------------------------------------------------------------- transaction

    /// /13: un-predict the three blocks against (H1, H2) into the plain /12 record,
    /// `predict-check`, then every /12 rule on that record ([`Self::accept_transaction`]), then
    /// R(T). Nothing changes on an error.
    fn accept_transaction13(&mut self, record: &[u8], offset: usize) -> Result<Accepted, Error> {
        if self.tx.has_rigid3d != self.session.rigid3d {
            let detail = if self.session.rigid3d {
                "granted transaction is missing its rigid3d block"
            } else {
                "rigid3d block without a grant"
            };
            return Err(Error::new("rigid3d-transaction", detail));
        }
        if self.session.rigid3d && self.tx.status != Some(TxStatus::Ok) {
            return Err(Error::new("rigid3d-transaction", "rigid3d capture failed"));
        }
        self.check_rigid3d_payloads(&self.tx, offset)?;
        // TAG1: one branch for a stream without item_meta records.
        if self.item_meta_pending.is_some() || self.item_meta.grant.is_some() {
            self.item_meta_form(offset)?;
        }
        let t = prof::start();
        let no_reset = self.opts.no_predict_reset;
        // W13p: the plain record is written into a buffer the history recycles, and kept there
        // (the bodies it carries are read in place as H1 and H2).
        let mut plain = self.history.take_plain();
        let (h1, h2) = self.history.refs(self.tx.is_full(), false, no_reset);
        let r = crate::predict::unpredict_record(
            record,
            &self.tx,
            &mut self.bufs.blocks,
            h1,
            h2,
            &mut self.pred_scratch,
            &mut plain,
        );
        prof::add(prof::PRE_CHECKS, t);
        let r = match r {
            Ok((declared, computed)) if declared == computed => {
                self.accept_transaction(&plain, offset, record.len())
            }
            Ok((declared, computed)) => Err(Error::new(
                "predict-check",
                format!(
                    "record at offset {offset}, {}: predict_check {:016x}, the reconstructed blocks hash to {:016x}",
                    where_(self.tx.seq),
                    declared,
                    computed
                ),
            )),
            Err(e) => Err(e),
        };
        if r.is_ok() {
            self.history.accept_plain(
                &self.tx,
                plain,
                &self.bufs.blocks,
                no_reset,
                &mut self.pred_scratch,
            );
            self.plain_ok = true;
        } else {
            self.history.return_plain(plain);
        }
        r
    }

    fn accept_transaction(
        &mut self,
        record: &[u8],
        offset: usize,
        wire_len: usize,
    ) -> Result<Accepted, Error> {
        if self.opts.early_prune {
            // Sabotage `early-prune`: C ← C ∩ names(S_base) before this transaction is resolved,
            // which drops the records it brings.
            let names = &self.names;
            self.carried.retain(|h, _| names.contains_key(h));
        }
        if self.session.client_tweens && self.tx.t_us.is_none() {
            return Err(Error::new("tween-association", "granted transaction missing t_us"));
        }
        if let Some(flipbooks) = &self.flipbooks {
            let time = self.tx.t_us.ok_or_else(|| {
                Error::new("flipbook-association", "granted transaction missing t_us")
            })?;
            if flipbooks.pending.as_ref()
                .is_some_and(|r| r.seq != self.tx.seq || r.frame != self.tx.frame || r.time != time)
            {
                return Err(Error::new("flipbook-association", "flipbook transaction mismatch"));
            }
            if self.tween_time.is_some_and(|old| time < old) {
                return Err(Error::new("flipbook-time", "decreasing t_us"));
            }
        } else if !self.session.client_tweens && self.tx.t_us.is_some() {
            return Err(Error::new("meta-schema", "t_us requires a tween grant"));
        }
        if self
            .input_echo_pending
            .as_ref()
            .is_some_and(|r| r.seq_txn != self.tx.seq || r.frame != self.tx.frame)
        {
            return Err(Error::new(
                "input-echo-association",
                "input_echo transaction mismatch",
            ));
        }
        if let Some(time) = self.tx.t_us {
            if self
                .tween_pending
                .as_ref()
                .is_some_and(|r| r.seq != self.tx.seq || r.frame != self.tx.frame || r.time != time)
            {
                return Err(Error::new(
                    "tween-association",
                    "tween transaction mismatch",
                ));
            }
        }
        let t = prof::start();
        let pre = self.pre_checks(offset);
        prof::add(prof::PRE_CHECKS, t);
        pre?;
        if self.session.canvas2d.is_some() {
            let param_f64 = self.bufs.blocks.get(5).map(|b| &record[b.start..b.start + b.len]);
            lift_canvas2d(&mut self.tx, F64s(param_f64.unwrap_or(&[])), offset)?;
        }
        let t = prof::start();
        let blocks = &self.bufs.blocks;
        let blk = |i: usize| -> &[u8] {
            blocks
                .get(i)
                .map(|b| &record[b.start..b.start + b.len])
                .unwrap_or(&[])
        };
        // `bl[9]` is /12's optional `pt_f32`, `bl[10]` /16's optional `viewport_f32` (each empty
        // when absent).
        let tx = &self.tx;
        let pt = if tx.has_pt_f32 { blk(meta::PT_F32_BLOCK) } else { &[] };
        let vp = match tx.viewport_f32_index() {
            Some(i) => blk(i),
            None => &[],
        };
        let poses = tx.skeleton_f32.map_or(&[][..], blk);
        tx.skeleton_layout(poses.len() / 4).map_err(|code| {
            Error::new(code, format!("record at offset {offset}: invalid skeleton_f32 layout"))
        })?;
        if poses.chunks_exact(4).any(|b| !f32::from_le_bytes(b.try_into().unwrap()).is_finite()) {
            return Err(Error::new("meta-schema", format!("record at offset {offset}: nonfinite skeleton transform")));
        }
        let lights = tx.light_f32.map_or(&[][..], blk);
        tx.light_layout(lights.len() / 4).map_err(|code| {
            Error::new(code, format!("record at offset {offset}: invalid light_f32 layout"))
        })?;
        if lights.chunks_exact(4).any(|b| !f32::from_le_bytes(b.try_into().unwrap()).is_finite()) {
            return Err(Error::new("meta-schema", format!("record at offset {offset}: nonfinite light value")));
        }
        let bl = [
            blk(0),
            blk(1),
            blk(2),
            blk(3),
            blk(4),
            blk(5),
            blk(6),
            blk(7),
            blk(8),
            pt,
            vp,
            poses,
            lights,
        ];
        let u8_start = blocks.get(7).map(|b| b.start).unwrap_or(0);
        let mm_start = blocks.get(8).map(|b| b.start).unwrap_or(0);
        self.apply(bl, u8_start, mm_start);
        self.reindex_dirty();
        prof::add(prof::RESOLVE, t);
        let t = prof::start();
        let mut result = self.post_checks(offset);
        if result.is_ok() && self.item_meta_pending.is_some() {
            // TAG1 `item-meta-id`: judged on the target state, so after this transaction applied
            // (and rolled back with it).
            result = self.item_meta_ids(offset);
        }
        if result.is_ok() && !self.hints.is_empty() {
            result = self.check_hint_meta(offset);
        }
        // /19 checks the ordinary scene first, then the associated tween's floats, timing
        // and entry references. A malformed record never reaches playback or commits scene state.
        if result.is_ok() {
            if let Some(e) = &self.tween_error {
                result = Err(e.clone());
            } else if self
                .tx
                .t_us
                .is_some_and(|time| self.tween_time.is_some_and(|old| time < old))
            {
                result = Err(Error::new("tween-time", "decreasing t_us"));
            }
        }
        let registry = if result.is_ok() {
            if let Some(time) = self.tx.t_us.filter(|_| self.session.client_tweens) {
                match self.tween_registry.transaction(
                    time,
                    self.tween_pending.as_deref(),
                    &self.state,
                ) {
                    Ok(next) => Some(next),
                    Err(e) => {
                        result = Err(e);
                        None
                    }
                }
            } else {
                None
            }
        } else {
            None
        };
        if result.is_ok() {
            if let Some(flipbooks) = &mut self.flipbooks {
                result = flipbooks.transaction(&self.state, self.tx.is_full());
            }
        }
        if let Err(e) = result {
            self.rollback();
            return Err(e);
        }
        self.commit();
        if self.session.rigid3d {
            self.rigid3d_world = self.tx.rigid3d.take();
            self.rigid3d_named = self.tx.rigid3d_named.take();
            self.rigid3d_scene = self.tx.rigid3d_scene.take();
        }
        if let Some(registry) = registry {
            self.tween_registry = registry;
        }
        self.tween_time = self.tx.t_us;
        self.tween_ready = self.tween_pending.take();
        self.input_echo_tx = self.input_echo_pending.take();
        self.tween_error = None;
        self.hints_fresh.clear();
        if self.item_meta_pending.is_some() || !self.item_meta.rows.is_empty() {
            self.item_meta_commit();
        }
        prof::add(prof::POST_CHECKS, t);
        self.bytes_total += wire_len as u64;
        self.max_record_bytes = self.max_record_bytes.max(wire_len as u64);
        Ok(Accepted::Transaction)
    }

    // -------------------------------------------------------------------------------- item_meta

    /// TAG1 rules 1 and 2, before the record is decoded.
    fn item_meta_precheck(&self, offset: usize) -> Result<(), Error> {
        if self.opts.item_meta == ItemMetaAsk::NotAsked {
            return Err(Error::new(
                "item-meta-unexpected",
                format!("record at offset {offset}: an item_meta record on a stream whose viewer did not ask for one"),
            ));
        }
        if self.item_meta_pending.is_some() {
            return Err(Error::new(
                "item-meta-orphan",
                format!("record at offset {offset}: an item_meta record follows an item_meta record, not a transaction"),
            ));
        }
        Ok(())
    }

    /// TAG1: a record while an `item_meta` record awaits its transaction.
    fn item_meta_orphan(&self, offset: usize, what: &str) -> Result<(), Error> {
        if self.item_meta_pending.is_some() {
            return Err(Error::new(
                "item-meta-orphan",
                format!("record at offset {offset}: {what} follows an item_meta record, not a transaction"),
            ));
        }
        Ok(())
    }

    /// TAG1 rules 3-5 on a decoded record (its record-local schema already held), then it waits
    /// for its transaction. Nothing changes on an error.
    fn accept_item_meta(
        &mut self,
        record: &[u8],
        offset: usize,
        r: Box<ItemMetaRecord>,
    ) -> Result<Accepted, Error> {
        let err = |code: &'static str, d: String| {
            Error::new(code, format!("record at offset {offset}: {d}"))
        };
        if let (ItemMetaAsk::Asked(req), Some(g)) = (&self.opts.item_meta, &r.grant) {
            if !g.within(req) {
                return Err(err(
                    "item-meta-schema",
                    format!(
                        "the grant {} is not within the request {}",
                        g.to_json(),
                        req.to_json()
                    ),
                ));
            }
        }
        if !r.full {
            let Some(g) = self.item_meta.grant.as_ref() else {
                return Err(err(
                    "item-meta-form",
                    "a delta item_meta record before any full one granted".into(),
                ));
            };
            item_meta::check_rows(&r.items, g).map_err(|d| err("item-meta-schema", d))?;
            let size = self.item_meta.strings.len() as u64;
            if r.strings_from != size {
                return Err(err(
                    "item-meta-string",
                    format!(
                        "a delta's strings_from is {}, the table holds {size} strings",
                        r.strings_from
                    ),
                ));
            }
            item_meta::check_indices(&r.items, g, size + r.strings.len() as u64)
                .map_err(|d| err("item-meta-string", d))?;
        }
        self.item_meta_pending = Some(r);
        self.bytes_total += record.len() as u64;
        self.max_record_bytes = self.max_record_bytes.max(record.len() as u64);
        Ok(Accepted::ItemMeta)
    }

    /// TAG1: the transaction's form against the record before it (`item-meta-form`), or its
    /// absence before a full on a granted stream (`item-meta-missing`).
    pub(super) fn item_meta_form(&self, offset: usize) -> Result<(), Error> {
        let full = self.tx.is_full();
        let at = || format!("record at offset {offset}, {}", where_(self.tx.seq));
        match &self.item_meta_pending {
            Some(p) if p.full != full => Err(Error::new(
                "item-meta-form",
                format!(
                    "{}: a {} item_meta record precedes a {} transaction",
                    at(),
                    if p.full { "full" } else { "delta" },
                    if full { "full" } else { "patch" }
                ),
            )),
            None if full && self.item_meta.grant.is_some() => Err(Error::new(
                "item-meta-missing",
                format!("{}: a full transaction on a granted stream without a full item_meta record before it", at()),
            )),
            _ => Ok(()),
        }
    }

    /// TAG1 `item-meta-id`: every pending row names an item of the (applied) target state.
    fn item_meta_ids(&self, offset: usize) -> Result<(), Error> {
        let Some(p) = &self.item_meta_pending else {
            return Ok(());
        };
        match p.items.iter().find(|(id, _)| !self.state.items.contains_key(id)) {
            Some((id, _)) => Err(Error::new(
                "item-meta-id",
                format!(
                    "record at offset {offset}, {}: the item_meta record before it has a row for item {id}, which its target state does not hold",
                    where_(self.tx.seq)
                ),
            )),
            None => Ok(()),
        }
    }

    /// TAG1: after a committed transaction, its record into the table, then the rows of the
    /// items it removed dropped.
    fn item_meta_commit(&mut self) {
        let t = &mut self.item_meta;
        if let Some(p) = self.item_meta_pending.take() {
            let p = *p;
            if p.full {
                t.grant = p.grant;
                t.strings = p.strings;
                t.rows.clear();
            } else {
                t.strings.extend(p.strings);
            }
            t.rows.extend(p.items);
        }
        if !t.rows.is_empty() {
            for id in &self.delta.items_removed {
                t.rows.remove(id);
            }
        }
    }
}
