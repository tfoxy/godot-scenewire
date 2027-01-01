//! Item queries and overrides.

use crate::*;

#[wasm_bindgen]
impl GswRs {
    // ------------------------------------------------------------- TAG2: client extensions

    /// Opt in before the session, when the hello requests identity and pointer filters.
    pub fn enable_movement(&mut self) {
        if self.validator.is_none() {
            self.movement = Some(Box::default());
        }
    }

    /// Only a successful replace or clear replies true. Install that whole table
    /// and compose it immediately when the applier has no waiting transaction.
    pub fn movement_request(&mut self, json: &str) -> String {
        let (Some(m), Some(a)) = (self.movement.as_mut(), self.applier.as_mut()) else {
            return "null".into();
        };
        let reply = m.request(json);
        if reply == "true" {
            let ratio = self.presentation_viewport.map_or([1., 1.], |p| backing_ratio(a.viewport(), &p));
            if let Err(error) = static_background::install_movement(self.static_background.as_ref(), self.validator.as_ref(), m, a, ratio) {
                self.error = error;
                return "false".into();
            }
            self.refresh_overrides();
        }
        reply
    }

    /// the `item_meta` record `live_accept` just
    /// returned `ACCEPT_ITEM_META` for: its meta JSON, read from the receive buffer (valid until
    /// the next `rx`). Empty when the buffer holds no record.
    pub fn item_meta_json(&self) -> String {
        if self.rx.len() < 8 {
            return String::new();
        }
        let len = wire::le_u32(&self.rx, 4) as usize;
        self.rx
            .get(8..8 + len)
            .map(|b| String::from_utf8_lossy(b).into_owned())
            .unwrap_or_default()
    }

    // ------------------------------------------------------------- /15 resource hints

    /// The `resource_hint` or `resource_unhint` record `live_accept` just returned
    /// `ACCEPT_RESOURCE_HINT` / `ACCEPT_RESOURCE_UNHINT` for: its meta JSON as received (canonical,
    /// and already checked against render-stream.md "Resource hint and unhint records", so the page parses it as is).
    /// Valid until the next `rx`.
    pub fn hint_json(&self) -> String {
        self.item_meta_json()
    }

    /// The hinted payload selected with the demand fetcher's delivery preferences, or empty
    /// when no hint or selection is available. This does not change the accepted needed set.
    pub fn hint_select(&self, hash_hex: &str) -> String {
        let Some(h) = Hash::from_hex(hash_hex) else {
            return String::new();
        };
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return String::new();
        };
        // A hint can predate the pending key of the texture it names: prefetch nothing for it.
        if v.state().textures.values().any(|t| t.hash == Some(h) && a.delivery.awaits(t)) {
            return String::new();
        }
        let Some((hash, encoding, bytes)) = v.hint(&h).and_then(|h| a.delivery.select_hint(h))
        else {
            return String::new();
        };
        format!(
            "{{\"hash\":{},\"encoding\":{},\"bytes\":{}}}",
            json_str(&hash.to_hex()),
            json_str(encoding),
            bytes
        )
    }

    /// What this receiver already has of a hinted `hash_hex`: bit 0, the payload body is in the
    /// store or staged; bit 1, the newest accepted state already draws it (a texture with this hash is
    /// named by a command, material or canvas texture: a hint that trails its reference). A texture
    /// only listed in the table does not count: a host hints a texture created while armed right
    /// after the transaction that lists it, ahead of its first draw.
    pub fn hint_state(&self, hash_hex: &str) -> u32 {
        let Some(h) = Hash::from_hex(hash_hex) else {
            return 0;
        };
        let selected = match (self.validator.as_ref(), self.applier.as_ref()) {
            (Some(v), Some(a)) => v.hint(&h).and_then(|h| a.delivery.select_hint(h)),
            _ => None,
        };
        let held = self.payloads.has_body(&h)
            || self.stage.has(&h)
            || selected
                .is_some_and(|(hash, _, _)| self.payloads.has_body(&hash) || self.stage.has(&hash));
        let named = match (self.validator.as_ref(), self.applier.as_ref()) {
            (Some(v), Some(a)) if v.names_contains(&h) => v
                .state()
                .textures
                .iter()
                .any(|(id, t)| t.hash == Some(h) && a.texture_named(*id)),
            _ => false,
        };
        u32::from(held) | (u32::from(named) << 1)
    }

    /// The hinted hashes whose textures the last accepted transaction made named (first drawn by
    /// a command, or named by a material or canvas texture), as concatenated 64-hex hashes (empty
    /// when none). Merely listing an entry in the texture table is not a reference: a texture
    /// created while armed is listed at once and drawn later, which is what its hint announces.
    /// The walk is over the applier's prepared textures, never the whole state.
    pub fn hint_refs(&self) -> String {
        let mut out = String::new();
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return out;
        };
        if v.hints().next().is_none() {
            return out;
        }
        let textures = &v.state().textures;
        for id in a.prepared_textures() {
            if let Some(h) = textures.get(&id).and_then(|t| t.hash) {
                if v.hint(&h).is_some() {
                    out.push_str(&h.to_hex());
                }
            }
        }
        out
    }

    /// TAG2 `onItemsRemoved`: log the ids each apply removes (this applier and every later one).
    pub fn set_log_removed(&mut self, on: bool) {
        self.log_removed = on;
        if let Some(a) = self.applier.as_mut() {
            a.log_removed(on);
        }
    }

    /// TAG2: the ids removed since the last call (empty unless `set_log_removed(true)`).
    pub fn take_removed(&mut self) -> Vec<u32> {
        self.applier
            .as_mut()
            .map(Applier::take_removed)
            .unwrap_or_default()
    }

    /// Whether announced client tweens still need display ticks.
    pub fn tweens_active(&self) -> bool {
        self.applier.as_ref().is_some_and(|a| a.tweens.active())
    }
    /// The shell calls this before applying/drawing a new picture, or before an idle redraw.
    /// `picture` must never be true merely because bytes arrived or payloads are pending.
    pub fn tween_tick(&mut self, local_us: f64, picture: bool) -> i32 {
        if !self.opts.client_tweens {
            return 0;
        }
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        let new_picture = picture && self.tween_picture;
        let input = if new_picture {
            v.tween_time().map(|t| (t, self.tween_records.as_slice()))
        } else {
            None
        };
        let active = a.tweens.active();
        if let Some(ablation) = self.opts.ablation.as_ref() {
            a.tween_tick(ablation.projected(v.state()), &self.payloads, local_us, input);
        } else {
            a.tween_tick(v.state(), &self.payloads, local_us, input);
        }
        if new_picture {
            self.tween_records.clear();
            self.tween_picture = false;
        }
        self.stats.set_expected(a);
        i32::from(active || a.tweens.active())
    }
    /// Bit 0 requests a draw of a changed selection. Bit 1 asks for further clock samples.
    /// Bit 2 indicates a selection still bound to the displayed picture.
    pub fn flipbook_tick(&mut self, local_us: f64, picture: bool) -> i32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        if !v.session().client_flipbooks {
            return 0;
        }
        if self.transaction_pending {
            return (i32::from(a.flipbooks_animating()) << 1) | (i32::from(a.flipbooks_visible()) << 2);
        }
        let state = v.state();
        let changed = if picture && std::mem::take(&mut self.flipbook_picture) {
            v.tween_time().is_some_and(|time| {
                a.flipbook_picture(state, time, local_us, v.flipbook_begins())
            })
        } else {
            a.sample_flipbooks(local_us)
        };
        if changed {
            if let Some(ablation) = self.opts.ablation.as_mut() {
                render_stream_core::apply::ablation::revisit_web(
                    ablation, state, &self.payloads, a, true,
                );
            } else {
                a.reapply(state, &self.payloads);
            }
            self.stats.set_expected(a);
        }
        i32::from(changed)
            | (i32::from(a.flipbooks_animating()) << 1)
            | (i32::from(a.flipbooks_visible()) << 2)
    }

    pub fn tween_diagnostics_json(&self) -> String {
        let Some(a) = self.applier.as_ref() else {
            return "{}".into();
        };
        let d = &a.tweens.diagnostics;
        let (live, held) = a.tweens.counts();
        let mut json = format!("{{\"begins\":{},\"cancels\":{},\"claims_replaced\":{},\"completed\":{},\"retired_unowned\":{},\"unknown_cancels\":{},\"backward_anchor_holds\":{},\"tween_redraws\":{},\"live_tweens\":{},\"held_components\":{}}}",d.begins,d.cancels,d.claims_replaced,d.completed,d.retired_unowned,d.unknown_cancels,d.backward_anchor_holds,d.tween_redraws,live,held);
        if self.opts.live_configured {
            json.pop();
            json.push_str(&format!(",\"material_begins\":{},\"material_retired\":{},\"live_material_tweens\":{},\"held_material_components\":{}}}", d.material_begins, d.material_retired, a.tweens.materials.live_len(), a.tweens.materials.held_count()));
        }
        json
    }
    /// TAG2 (§3.2): the client's override table, whole (packed: an id each, 16 floats each:
    /// 6 affine, 4 modulate, 1 visible, 1 hold and raise, 4 clip outsets).
    /// 0, or -1 (`error`: `override-table`). Composed at the next apply, or `refresh_overrides`.
    pub fn set_overrides(&mut self, ids: &[u32], vals: &[f32]) -> i32 {
        let ratio = self.backing_ratio();
        let Some(a) = self.applier.as_mut() else {
            if ids.is_empty() {
                return 0;
            }
            self.error = "override-table: no session".into();
            return -1;
        };
        let scaled;
        let values = if ratio == [1.0, 1.0] { vals } else {
            scaled = backing_overrides(vals, ratio);
            &scaled
        };
        match static_background::install(self.static_background.as_ref(), self.validator.as_ref(), a, ids, values) {
            Ok(()) => {
                self.presentation_overrides = (ids.to_vec(), vals.to_vec());
                0
            },
            Err(e) => {
                self.error = e;
                -1
            }
        }
    }

    /// This instance decodes the raise flag in the packed override hold mode.
    pub fn override_raise_supported(&self) -> bool {
        true
    }

    /// Invalidate a cached root at the next apply. Redraws can keep sampling the old bake
    /// until then. Returns false when the root has no cached override.
    pub fn invalidate_static(&mut self, root: u32) -> bool {
        self.applier.as_mut().is_some_and(|a| a.invalidate_static(root))
    }

    /// Cached-subtree diagnostics, off the frame path, in rs-core-check's report shape.
    pub fn static_cache_json(&self) -> String {
        static_background::stats(self.static_background.as_ref(), self.validator.as_ref(), self.applier.as_ref())
    }

    /// TAG2 redraw path: compose a changed table now, with no transaction. 0 clean, 1 deferred
    /// (a transaction is accepted and not applied: its apply composes the table), 2 moved,
    /// 3 walked.
    pub fn refresh_overrides(&mut self) -> i32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        let r = if let Some(ablation) = self.opts.ablation.as_ref() {
            a.refresh_overrides(ablation.projected(v.state()), &self.payloads)
        } else {
            a.refresh_overrides(v.state(), &self.payloads)
        };
        self.stats.set_expected(a);
        match r {
            Refresh::Clean => 0,
            Refresh::Deferred => 1,
            Refresh::Moved => 2,
            Refresh::Walked => 3,
        }
    }

    /// TAG2 `ItemQuery` (I2: no allocation): writes the game's facts of item `id` (no override),
    /// from the newest accepted state, into the scratch row at `query_item_ptr` ([`QUERY_ROW`]
    /// floats: `[parent (-1: none), visible, has_xform, xform x6, has_rect, rect x4]`). Returns
    /// 1, or 0 (the row untouched) when the state holds no such item.
    pub fn query_item(&mut self, id: u32) -> u32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return 0;
        };
        let ratio = self.backing_ratio();
        u32::from(write_row(a, v.state(), id, &mut self.query.item, ratio))
    }

    /// The item parent id in the newest accepted state, or -1 if there is no item parent,
    /// no such item, or no state.
    pub fn query_parent(&self, id: u32) -> f64 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return -1.0;
        };
        a.query_parent(v.state(), id)
            .flatten()
            .map_or(-1.0, f64::from)
    }

    /// Internal extension composition base: tweens included, extension overrides excluded.
    /// Reuses the item scratch row, without changing public host query semantics or epochs.
    pub fn query_display_transform(&mut self, id: u32) -> u32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else { return 0; };
        let Some(xform) = a.query_display_transform(v.state(),id) else { return 0; };
        let ratio = self.backing_ratio();
        for (out,value) in self.query.item.iter_mut().zip(presentation_xform(xform, ratio)) { *out = value; }
        1
    }

    /// I2: the address of `query_item`'s row, fixed for this instance's lifetime (a caller's
    /// view of it is re-derived only when memory grows).
    pub fn query_item_ptr(&self) -> *const f64 {
        self.query.item.as_ptr()
    }

    /// I1: item `id`'s effective visibility (the game's, no override; `query_item`'s `visible`)
    /// from the ancestor walk alone: 1 visible, 0 not, 2 no such item (or no state).
    pub fn item_visible(&self, id: u32) -> u32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return 2;
        };
        match a.item_visible(v.state(), id) {
            Some(true) => 1,
            Some(false) => 0,
            None => 2,
        }
    }

    /// Room for a batch of `n` ids, written by the caller before an item batch query
    /// (`n` u32 at the returned address, valid until memory grows).
    pub fn query_ids(&mut self, n: usize) -> *mut u32 {
        self.query.ids.resize(n, 0);
        self.query.ids.as_mut_ptr()
    }

    /// Walk the ancestry of the first `n` batch ids. Returns the number of pairs written
    /// at `query_ancestry_ptr`, or zero when there is no state.
    pub fn query_ancestry(&mut self, n: usize) -> usize {
        let q = &mut self.query;
        q.ancestry_pairs.clear();
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return 0;
        };
        a.query_ancestry(v.state(), &q.ids[..n.min(q.ids.len())], &mut q.ancestry);
        q.ancestry_pairs.extend(
            q.ancestry
                .iter()
                .flat_map(|&(id, parent)| [f64::from(id), parent.map_or(-1.0, f64::from)]),
        );
        q.ancestry.len()
    }

    /// Address of the `[id, parent]` f64 pairs in first-visit order, with -1 for no
    /// parent. Read before the next ancestry query using the current memory buffer.
    pub fn query_ancestry_ptr(&self) -> *const f64 {
        self.query.ancestry_pairs.as_ptr()
    }

    /// I1: `query_item` for each of the first `n` batch ids, row after row ([`QUERY_ROW`] floats
    /// each); an id the state does not hold reads `[-1, 0, ...]` (no parent, not visible, no
    /// transform, no rect). Returns the rows' address (valid until the next batch or memory
    /// growth).
    pub fn query_items(&mut self, n: usize) -> *const f64 {
        let ratio = self.backing_ratio();
        let q = &mut self.query;
        let n = n.min(q.ids.len());
        q.rows.clear();
        q.rows.resize(n * QUERY_ROW, 0.0);
        if let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) {
            for (k, row) in q.rows.chunks_exact_mut(QUERY_ROW).enumerate() {
                if !write_row(a, v.state(), q.ids[k], row, ratio) {
                    row[0] = -1.0;
                }
            }
        } else {
            for row in q.rows.chunks_exact_mut(QUERY_ROW) {
                row[0] = -1.0;
            }
        }
        q.rows.as_ptr()
    }

    /// I1: `item_visible` for each of the first `n` batch ids, one byte each (1 visible, 0 not,
    /// 2 no such item). Returns the bytes' address (valid until the next batch or memory growth).
    pub fn items_visible(&mut self, n: usize) -> *const u8 {
        let q = &mut self.query;
        let n = n.min(q.ids.len());
        q.vis.clear();
        q.vis.resize(n, 2);
        if let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) {
            for (out, id) in q.vis.iter_mut().zip(&q.ids) {
                *out = match a.item_visible(v.state(), *id) {
                    Some(true) => 1,
                    Some(false) => 0,
                    None => 2,
                };
            }
        }
        q.vis.as_ptr()
    }

    /// I1: a number that changes whenever an item query (`query_item`, `item_visible`,
    /// `query_children`, `query_control_rect`, `query_subtree_rect`) may answer differently: an
    /// accepted transaction changed an item or a canvas, an apply created, freed or re-lowered
    /// an item record, or the state or applier was replaced. A transaction that changes no item
    /// (a static scene's new seq) keeps it. Only grows; f64 (exact far past any session's count).
    pub fn query_epoch(&mut self) -> f64 {
        let q = &mut self.query;
        let now = (
            q.gen,
            self.validator.as_ref().map_or(0, |v| v.items_epoch()),
            self.applier.as_ref().map_or(0, |a| a.items_epoch()),
        );
        if now != q.last {
            q.last = now;
            q.epoch += 1;
        }
        q.epoch as f64
    }

    /// `ItemQuery.controlRect`: global presentation px, before overrides; `[x, y, w, h]`,
    /// or empty when the item has no Control box.
    pub fn query_control_rect(&self, id: u32) -> Vec<f64> {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return Vec::new();
        };
        a.query_control_rect(v.state(), id)
            .map(|r| presentation_rect(r, self.backing_ratio()))
            .unwrap_or_default()
    }

    /// TAG2 `ItemQuery.subtreeRect`: `[x, y, w, h]`, or empty.
    pub fn query_subtree_rect(&self, id: u32) -> Vec<f64> {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return Vec::new();
        };
        a.query_subtree_rect(v.state(), id)
            .map(|r| presentation_rect(r, self.backing_ratio()))
            .unwrap_or_default()
    }

    /// HIT1: the client's mouse filters, whole (`ids[k]` takes `filters[k]`: 1 STOP/PASS, 2
    /// IGNORE or not a Control), which `hit_test` / `to_game` pick by; kept for every later
    /// applier of the session. 0, or -1 (`error`: `hit-filters`).
    pub fn set_hit_filters(&mut self, ids: &[u32], filters: &[u8]) -> i32 {
        if let Err(e) = check_hit_filters(ids, filters) {
            self.error = e;
            return -1;
        }
        self.hit_filters = (ids.to_vec(), filters.to_vec());
        if let Some(a) = self.applier.as_mut() {
            let _ = a.set_hit_filters(ids, filters);
        }
        0
    }

    /// ID2: the order `hit_test` / `to_game` pick by, kept for every later applier of the session:
    /// 0 HIT1's draw order (the default), 1 Godot's GUI tree order (`Applier::pick_tree`). 0, or
    /// -1 (`error`: `pick-order`).
    pub fn set_pick_order(&mut self, order: u32) -> i32 {
        let order = match PickOrder::from_code(order) {
            Ok(o) => o,
            Err(e) => {
                self.error = e.to_string();
                return -1;
            }
        };
        self.pick_order = order;
        if let Some(a) = self.applier.as_mut() {
            a.set_pick_order(order);
        }
        0
    }

    /// INP1 `ItemQuery.hitTest`: the topmost drawn item under the presentation-space point, or
    /// -1, picked by the HIT1 mouse filters when the client set any (`Applier::pick`). Reads the
    /// last walk's draw order; computes nothing until called. Returns f64 (not the
    /// core's u32 item id directly): wasm-bindgen maps i64 to BigInt, which the page's JSON would
    /// refuse to serialise.
    pub fn hit_test(&self, x: f64, y: f64) -> f64 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return -1.0;
        };
        let [x, y] = backing_point(x, y, self.backing_ratio());
        a.pick(v.state(), x, y).map_or(-1.0, f64::from)
    }

    /// INP1 `toGame`: `[item (-1: none), x, y]`, the point mapped through the inverse of the hit
    /// item's effective override; empty when that override is singular.
    pub fn to_game(&self, x: f64, y: f64) -> Vec<f64> {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return vec![-1.0, x, y];
        };
        let ratio = self.backing_ratio();
        let [bx, by] = backing_point(x, y, ratio);
        match a.to_game(v.state(), bx, by) {
            Some((item, p)) => vec![
                item.map_or(-1.0, f64::from),
                f64::from(p[0]) / ratio[0],
                f64::from(p[1]) / ratio[1],
            ],
            None => Vec::new(),
        }
    }

    /// [u32 pointer, u32 length, f32 pointer, f32 length, unchanged]. Lengths count elements.
    /// Read the buffers before another snapshot build, session change, reset or free.
    pub fn pick_snapshot(&mut self) -> Vec<u32> {
        let mut snapshot = match (&self.validator, &self.applier) {
            (Some(v), Some(a)) => PickSnapshot::build(a, v.state()),
            _ => PickSnapshot::empty(PickOrder::Drawn),
        };
        snapshot.set_ratio(self.backing_ratio());
        let (snapshot, unchanged) = self.pick_snapshot.update(snapshot);
        let (words, floats) = snapshot.buffers();
        vec![
            words.as_ptr() as u32,
            words.len() as u32,
            floats.as_ptr() as u32,
            floats.len() as u32,
            u32::from(unchanged),
        ]
    }

    /// TAG2 `ItemQuery.children`, in the state's order.
    pub fn query_children(&self, id: u32) -> Vec<u32> {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return Vec::new();
        };
        a.query_children(v.state(), id)
    }
}
