//! The built-in background hold composes only cache overrides with the client's own table.
use crate::*;
use render_stream_core::apply::{movement::Movement, overrides::OVERRIDE_FLOATS};
use render_stream_core::item_meta::{ItemMetaTable, STATIC_BACKGROUND_GROUP};
use render_stream_core::state::ParentKind;

const CACHED: [f32; OVERRIDE_FLOATS] = [
    1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
];

#[derive(Default)]
pub(super) struct Background {
    pub enabled: bool,
    pub roots: Vec<Id>,
}

impl Background {
    /// Only metadata changes (or switching on) require a scan of the identity table.
    pub fn observe(&mut self, meta: &ItemMetaTable) {
        self.roots.clear();
        let Some(bit) = meta.grant.as_ref().and_then(|g| {
            g.groups
                .iter()
                .position(|name| name == STATIC_BACKGROUND_GROUP)
        }) else {
            return;
        };
        self.roots.extend(
            meta.rows
                .keys()
                .copied()
                .filter(|id| meta.groups(*id).is_some_and(|mask| mask & (1 << bit) != 0)),
        );
    }

    fn marked<'a>(&'a self, state: &'a ResolvedState) -> impl Iterator<Item = Id> + 'a {
        self.roots
            .iter()
            .copied()
            .filter(move |id| state.items.contains_key(id))
    }
}

fn under(state: &ResolvedState, mut id: Id, root: Id) -> bool {
    for _ in 0..=state.items.len() {
        if id == root {
            return true;
        }
        let Some(parent) = state.items.get(&id).and_then(|item| item.parent) else {
            return false;
        };
        if parent.kind != ParentKind::Item {
            return false;
        }
        id = parent.id;
    }
    false
}

pub(super) fn install(
    background: Option<&Background>,
    validator: Option<&Validator>,
    applier: &mut Applier,
    ids: &[Id],
    values: &[f32],
) -> Result<(), String> {
    let (Some(background), Some(v)) = (background.filter(|b| b.enabled), validator) else {
        return applier.set_overrides(ids, values);
    };
    install_marked(background, v.state(), applier, ids, values)
}

fn install_marked(
    background: &Background,
    state: &ResolvedState,
    applier: &mut Applier,
    ids: &[Id],
    values: &[f32],
) -> Result<(), String> {
    // Validate the original table's length before appending any rows.
    if values.len() != ids.len() * OVERRIDE_FLOATS {
        return applier.set_overrides(ids, values);
    }
    let roots: Vec<_> = background
        .marked(state)
        .filter(|root| {
            // A writer anywhere in the subtree needs live rows. The outermost mark owns
            // a nested subtree, so it also owns that decision for any inner mark.
            !ids.iter().any(|id| under(state, *id, *root))
                && !background
                    .marked(state)
                    .any(|other| other != *root && under(state, *root, other))
        })
        .collect();
    if roots.is_empty() {
        return applier.set_overrides(ids, values);
    }
    let mut combined_ids = ids.to_vec();
    let mut combined_values = values.to_vec();
    for &root in &roots {
        combined_ids.push(root);
        combined_values.extend(CACHED);
    }
    applier.set_background_overrides(&combined_ids, &combined_values, &roots)
}

pub(super) fn install_movement(
    background: Option<&Background>,
    validator: Option<&Validator>,
    movement: &Movement,
    applier: &mut Applier,
) -> Result<(), String> {
    if !background.is_some_and(|b| b.enabled) {
        return movement.install(applier);
    }
    let (ids, values) = movement.packed();
    install(background, validator, applier, &ids, &values)?;
    movement.install_order(applier);
    Ok(())
}

pub(super) fn install_current(
    background: Option<&Background>,
    validator: Option<&Validator>,
    movement: Option<&Movement>,
    applier: &mut Applier,
    presentation: &(Vec<Id>, Vec<f32>),
    ratio: [f64; 2],
) -> Result<(), String> {
    if let Some(movement) = movement {
        return install_movement(background, validator, movement, applier);
    }
    install(
        background,
        validator,
        applier,
        &presentation.0,
        &backing_overrides(&presentation.1, ratio),
    )
}

pub(super) fn stats(
    background: Option<&Background>,
    validator: Option<&Validator>,
    applier: Option<&Applier>,
) -> String {
    let mut json = static_stats::json(applier);
    if let Some(background) = background {
        let marked: Vec<_> =
            validator.map_or_else(Vec::new, |v| background.marked(v.state()).collect());
        json.pop();
        json.push_str(&format!(
            ",\"background\":{{\"enabled\":{},\"markedRoots\":{:?}}}}}",
            background.enabled, marked
        ));
    }
    json
}

#[wasm_bindgen]
impl GswRs {
    /// Calling before the session opts into the group, including when starting off.
    pub fn set_static_background(&mut self, enabled: bool) {
        if self.static_background.is_none() && self.validator.is_some() {
            return;
        }
        let background = self
            .static_background
            .get_or_insert_with(Background::default);
        if background.enabled == enabled {
            return;
        }
        background.enabled = enabled;
        if enabled {
            if let Some(v) = self.validator.as_ref() {
                background.observe(v.item_meta());
            }
        } else {
            background.roots.clear();
        }
        let ratio = self.backing_ratio();
        if let Some(a) = self.applier.as_mut() {
            // Compose on the next apply/reapply. That path owns the draw and its uploads.
            if let Err(error) = install_current(
                self.static_background.as_ref(),
                self.validator.as_ref(),
                self.movement.as_deref(),
                a,
                &self.presentation_overrides,
                ratio,
            ) {
                self.error = error;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use render_stream_core as fixture_core;
    use render_stream_core::apply::static_cache::StaticState;
    use render_stream_core::item_meta::{ItemMetaCol, ItemMetaRequest, ItemMetaRow};
    include!("../../../rs-core/src/apply/ablation_fixture.rs");

    fn mark(background: &mut Background, root: Id) {
        let mut meta = ItemMetaTable {
            grant: Some(ItemMetaRequest {
                groups: vec![STATIC_BACKGROUND_GROUP.into()],
                ..Default::default()
            }),
            ..Default::default()
        };
        meta.rows.insert(
            root,
            ItemMetaRow::Node(vec![ItemMetaCol::Uint(1)].into_boxed_slice()),
        );
        background.observe(&meta);
    }

    #[test]
    #[wasm_bindgen]
    pub fn background_structure_and_override_lifecycle() {
        let mut parent = item(1, ON_ROOT, rect_cmds([0., 0., 32., 32.], [1.; 4]));
        parent.children.push(2);
        let child = item(
            2,
            Parent {
                kind: ParentKind::Item,
                id: 1,
            },
            rect_cmds([0., 0., 10., 10.], [1.; 4]),
        );
        let foreground = item(5, ON_ROOT, rect_cmds([32., 0., 16., 16.], [1.; 4]));
        let mut state = state_with(vec![parent, child, foreground]);
        let mut background = Background {
            enabled: true,
            ..Default::default()
        };
        mark(&mut background, 1);
        let mut a = Applier::new(viewport());
        a.cover_walk = false;
        let store = PayloadStore::default();
        let mut moved = CACHED;
        moved[11] = 0.;
        moved[4] = 4.;
        // A transform on the foreground coexists with the background's hold.
        install_marked(&background, &state, &mut a, &[5], &moved).unwrap();
        a.apply(&state, &full_delta(&state), &store);
        assert_eq!(a.static_cache.stats(1).unwrap().state, StaticState::Baked);
        assert!(a.overrides().any(|(id, o)| id == 5 && o.xform[4] == 4.));
        a.settle_cover();
        super::super::finish_successful_draw(&mut a, None);

        // Structural edits refresh, while the next ordinary frame keeps the new bake.
        state.seq += 1;
        state.items.get_mut(&1).unwrap().children.push(3);
        state.items.insert(
            3,
            item(
                3,
                Parent {
                    kind: ParentKind::Item,
                    id: 1,
                },
                rect_cmds([1., 1., 8., 8.], [1.; 4]),
            ),
        );
        let delta = TxDelta {
            items_upserted: vec![1, 3],
            items_commands: vec![3],
            ..Default::default()
        };
        install_marked(&background, &state, &mut a, &[5], &moved).unwrap();
        a.apply(&state, &delta, &store);
        assert_eq!(a.static_cache.stats(1).unwrap().bakes, 2);
        a.settle_cover();
        super::super::finish_successful_draw(&mut a, None);

        // A transform within the root releases it and still composes the caller's row.
        install_marked(&background, &state, &mut a, &[2], &moved).unwrap();
        a.refresh_overrides(&state, &store);
        assert!(a.static_cache.is_empty());
        assert!(a.overrides().any(|(id, o)| id == 2 && o.xform[4] == 4.));
        install_marked(&background, &state, &mut a, &[], &[]).unwrap();
        a.refresh_overrides(&state, &store);
        assert_eq!(a.static_cache.stats(1).unwrap().state, StaticState::Baked);

        // Remove the old root and mark a new prefix in its place.
        let mut next = state_with(vec![
            item(4, ON_ROOT, rect_cmds([0., 0., 32., 32.], [1.; 4])),
            state.items[&5].clone(),
        ]);
        next.seq = state.seq + 1;
        mark(&mut background, 4);
        let mut delta = full_delta(&next);
        delta.items_removed = vec![1, 2, 3];
        install_marked(&background, &next, &mut a, &[], &[]).unwrap();
        a.apply(&next, &delta, &store);
        assert!(a.static_cache.stats(1).is_none());
        assert_eq!(a.static_cache.stats(4).unwrap().state, StaticState::Baked);
        assert_eq!(a.static_cache.totals().registrations, 3);
    }

    fn metadata_record(fields: bool, group: Option<&str>) -> Vec<u8> {
        let fields_json = if fields {
            r#"["instance_id","mouse_filter"]"#
        } else {
            "[]"
        };
        let groups = group.map_or("[]".into(), |g| format!(r#"["{g}"]"#));
        let mut row = "1".to_string();
        if fields {
            row.push_str(r#","123",0"#);
        }
        if group.is_some() {
            row.push_str(",1");
        }
        let json = format!(
            r#"{{"type":"item_meta","form":"full","grant":{{"fields":{fields_json},"groups":{groups},"meta_keys":[]}},"strings_from":0,"strings":[],"items":[[{row}]],"blocks":[]}}"#
        );
        let mut record = Vec::new();
        record.extend((json.len() as u32 + 8).to_le_bytes());
        record.extend((json.len() as u32).to_le_bytes());
        record.extend(json.as_bytes());
        record.extend(0u32.to_le_bytes());
        record
    }

    /// The wasm session validator, real metadata record and real apply path, with a fake GL
    /// context supplied by the Node runner (no draw is needed to inspect the prepared bake).
    #[wasm_bindgen]
    pub fn background_negotiated_session(canvas: JsValue) {
        std::panic::set_hook(Box::new(|p| {
            web_sys::console::error_1(&p.to_string().into())
        }));
        let data = include_bytes!("../../../protocol/golden-24/rate-window2.rs24");
        let spans = wire::split_records(data, 24).unwrap();
        for (movement, fields, group) in [
            (false, false, Some(STATIC_BACKGROUND_GROUP)),
            (true, true, Some(STATIC_BACKGROUND_GROUP)),
            (true, true, None),
            (true, false, Some(STATIC_BACKGROUND_GROUP)),
        ] {
            let mut g = GswRs::new(canvas.clone(), r#"{"live_protocol":24}"#).unwrap();
            if movement {
                g.enable_movement();
            }
            g.set_static_background(false);
            g.rx = data[..spans[1].offset].to_vec();
            assert_eq!(g.live_session(g.rx.len(), 24.), 0, "{}", g.error());
            g.rx = metadata_record(fields, group);
            assert_eq!(g.live_accept(g.rx.len()), ACCEPT_ITEM_META, "{}", g.error());
            g.rx = spans[1].bytes(data).to_vec();
            assert!(g.live_accept(g.rx.len()) >= 0, "{}", g.error());
            assert_eq!(g.apply(), 0, "{}", g.error());
            assert!(g.applier.as_ref().unwrap().static_cache.is_empty());
            g.set_static_background(true);
            assert_eq!(g.reapply(), 1);
            if group.is_some() {
                assert_eq!(
                    g.applier
                        .as_ref()
                        .unwrap()
                        .static_cache
                        .stats(1)
                        .unwrap()
                        .state,
                    StaticState::Baked
                );
            } else {
                assert!(g.applier.as_ref().unwrap().static_cache.is_empty());
                assert!(g.static_cache_json().contains("\"markedRoots\":[]"));
            }
            if movement && fields {
                let roots = g.movement_request(r#"{"op":"roots","ids":["123"]}"#);
                let roots = fixture_core::json::Doc::parse(roots.as_bytes())
                    .ok()
                    .expect("valid movement root response");
                let rows = roots.arr(roots.root()).unwrap();
                assert_eq!(rows.len(), 1);
                let generation = roots
                    .as_num(roots.get(rows[0], "itemGeneration").unwrap())
                    .unwrap();
                let request = format!(
                    r#"{{"op":"replace","frame":1,"rows":[{{"instanceId":"123","root":"1","itemGeneration":{generation},"handle":"1","generation":1,"flags":3,"bounds":[0,0,4,4],"pose":[1,0,0,1,0,0],"drawn":[1,0,0,1,5,0],"raised":false,"order":0}}]}}"#
                );
                assert_eq!(g.movement_request(&request), "true");
                let a = g.applier.as_ref().unwrap();
                assert!(a.static_cache.is_empty());
                assert!(a.overrides().any(|(id, o)| id == 1 && o.xform[4] == 5.));
                assert_eq!(g.movement_request(r#"{"op":"clear"}"#), "true");
                if group.is_some() {
                    assert!(g.applier.as_ref().unwrap().static_cache.stats(1).is_some());
                }
            }
            g.set_static_background(false);
            assert_eq!(g.reapply(), 1);
            assert!(g.applier.as_ref().unwrap().static_cache.is_empty());
        }
        // Movement accepts no other group, even with the built-in hold enabled for a session.
        let mut g = GswRs::new(canvas, r#"{"live_protocol":24}"#).unwrap();
        g.enable_movement();
        g.set_static_background(false);
        g.rx = data[..spans[1].offset].to_vec();
        assert_eq!(g.live_session(g.rx.len(), 24.), 0);
        g.rx = metadata_record(true, Some("other"));
        assert_eq!(g.live_accept(g.rx.len()), -1);
    }
}
