#[test]
fn canvas_passes_computed_once_per_classification_update() {
    let (s, a, store) = surface_fixture();
    for spec in ["drop:alpha0", "drop:shader:*", ""] {
        let mut selector = Ablation::parse(spec).unwrap();
        for delta in [full_delta(&s), TxDelta::default()] {
            super::CANVAS_PASS_CALLS.with(|calls| calls.set(0));
            selector.classify_cached(&s, &delta, &store, &a);
            assert_eq!(
                super::CANVAS_PASS_CALLS.with(|calls| calls.get()),
                1,
                "{spec}: canvas reachability must be shared by config and classification"
            );
        }
    }
}

use std::collections::{BTreeMap, BTreeSet};

// Independent pre-optimization reachability oracle, including its cycle handling.
fn original_canvas_passes(
    state: &ResolvedState,
    root: Viewport,
) -> BTreeMap<Id, Vec<(Viewport, geom::Xform)>> {
    let mut out = BTreeMap::<Id, Vec<_>>::new();
    for (&id, c) in &state.canvases {
        if c.attached {
            out.entry(id).or_default().push((root, c.xform));
        }
    }
    if state.viewports.is_empty() {
        return out;
    }
    let mut reached = BTreeSet::new();
    loop {
        let mut sampled = BTreeSet::new();
        for item in state.items.values() {
            let mut parent = item.parent;
            let mut seen = BTreeSet::new();
            while let Some(p) = parent {
                if p.kind == ParentKind::Canvas {
                    if out.contains_key(&p.id) {
                        let material = super::effective_material(state, item.id)
                            .and_then(|id| state.materials.get(&id));
                        let samplers = material
                            .into_iter()
                            .flat_map(|m| &m.params)
                            .chain(&item.instance_params)
                            .filter_map(|p| match p.value {
                                ParamValue::Tex(id) => Some(id),
                                _ => None,
                            });
                        let defaults = material
                            .and_then(|m| m.shader)
                            .and_then(|id| state.shaders.get(&id))
                            .into_iter()
                            .flat_map(|s| &s.default_textures)
                            .map(|t| t.tex);
                        for tex in item
                            .commands
                            .list
                            .iter()
                            .filter_map(Command::tex)
                            .chain(samplers)
                            .chain(defaults)
                        {
                            let tex = fixture_core::apply::proxy_hop(state, tex);
                            if let Some(v) = state.textures.get(&tex).and_then(|t| t.viewport) {
                                sampled.insert(v);
                            }
                        }
                    }
                    break;
                }
                if !seen.insert(p.id) {
                    break;
                }
                parent = state.items.get(&p.id).and_then(|i| i.parent);
            }
        }
        let mut added = false;
        for id in sampled {
            if reached.contains(&id) {
                continue;
            }
            let Some(v) = state.viewports.get(&id) else {
                continue;
            };
            if !v.active || v.size[0] <= 1 || v.size[1] <= 1 {
                continue;
            }
            let due = match v.update {
                ViewportUpdate::Always | ViewportUpdate::WhenVisible => true,
                ViewportUpdate::Once | ViewportUpdate::Disabled => v.once_seq > 0,
                ViewportUpdate::WhenParentVisible => {
                    v.parent.is_some_and(|p| p == 0 || reached.contains(&p))
                }
            };
            if !due {
                continue;
            }
            reached.insert(id);
            added = true;
            if v.disable_2d {
                continue;
            }
            let viewport = Viewport {
                width: v.size[0] as u32,
                height: v.size[1] as u32,
                global_xform: v.global_xform,
                cull_mask: v.canvas_cull_mask,
                ..root
            };
            for (row, xf) in v.canvases.iter().zip(&v.canvas_xforms) {
                out.entry(row.canvas).or_default().push((viewport, *xf));
            }
        }
        if !added {
            break;
        }
    }
    out
}

#[test]
fn canvas_passes_remain_fresh_after_graph_and_viewport_changes() {
    let (mut s, mut a, store) = surface_fixture();
    s.items.get_mut(&1).unwrap().self_modulate[3] = 0.0;
    let mut selectors = [
        Ablation::parse("drop:alpha0").unwrap(),
        Ablation::parse("drop:shader:*").unwrap(),
    ];
    let mut delta = full_delta(&s);
    for step in 0..10 {
        let fresh = original_canvas_passes(&s, *a.viewport());
        assert_eq!(
            format!("{:?}", super::canvas_passes(&s, *a.viewport())),
            format!("{fresh:?}"),
            "walk at step {step}"
        );
        for selector in &mut selectors {
            selector.classify_cached(&s, &delta, &store, &a);
            assert!(
                super::same_passes(&selector.cache.as_ref().unwrap().passes, &fresh),
                "cached passes at step {step}"
            );
            assert_cache_matches_fresh(selector, &s, &delta, &store, &a);
        }
        delta = TxDelta::default();
        match step {
            0 => {
                s.canvases.get_mut(&1).unwrap().xform[4] = 3.0;
                delta.canvases_upserted.push(1);
            }
            1 => {
                s.viewports.get_mut(&2).unwrap().size = [32, 16];
            }
            2 => {
                let mut vp = *a.viewport();
                vp.width = 128;
                vp.cull_mask = 7;
                a.set_viewport(vp);
            }
            3 => {
                s.items.get_mut(&9).unwrap().parent = Some(Parent {
                    kind: ParentKind::Canvas,
                    id: 2,
                });
                delta.items_upserted.push(9);
            }
            4 => {
                s.canvases.get_mut(&2).unwrap().attached = true;
                delta.canvases_upserted.push(2);
            }
            5 => {
                s.items.get_mut(&9).unwrap().parent = Some(ON_ROOT);
                delta.items_upserted.push(9);
            }
            6 => {
                s.items.remove(&9);
                delta.items_removed.push(9);
            }
            7 => {
                s.canvases.remove(&2);
                delta.canvases_removed.push(2);
            }
            8 => {
                s.viewports.remove(&2);
            }
            _ => {}
        }
    }
}

#[test]
fn canvas_ancestor_memo_matches_parent_walk_for_cycles_and_missing_parents() {
    let (mut s, _, _) = surface_fixture();
    // Include sparse ids as well as shared paths, cycles, missing parents and detached items.
    for id in [10, 11, 12, 13, 14, 70000] {
        s.items.insert(id, item(id, ON_ROOT, Commands::default()));
    }
    let ids: Vec<_> = s.items.keys().copied().collect();
    for seed in 0..48_u32 {
        for (index, &id) in ids.iter().enumerate() {
            s.items.get_mut(&id).unwrap().parent = match (seed + index as u32) % 7 {
                0 => None,
                1 => Some(ON_ROOT),
                2 => Some(Parent {
                    kind: ParentKind::Canvas,
                    id: 2,
                }),
                3 => Some(Parent {
                    kind: ParentKind::Item,
                    id: 999,
                }),
                _ => Some(Parent {
                    kind: ParentKind::Item,
                    id: ids[((seed as usize * 3) + index) % ids.len()],
                }),
            };
        }
        let memo = super::item_canvases(&s);
        for &id in &ids {
            let mut parent = s.items[&id].parent;
            let mut seen = std::collections::BTreeSet::new();
            let mut expected = None;
            while let Some(p) = parent {
                if p.kind == ParentKind::Canvas {
                    expected = Some(p.id);
                    break;
                }
                if !seen.insert(p.id) {
                    break;
                }
                parent = s.items.get(&p.id).and_then(|item| item.parent);
            }
            assert_eq!(memo.get(&id), Some(&expected), "seed {seed}, item {id}");
        }
        assert_eq!(
            format!("{:?}", super::canvas_passes(&s, viewport())),
            format!("{:?}", original_canvas_passes(&s, viewport())),
            "seed {seed}"
        );
    }
}

#[test]
fn structural_pass_config_preserves_debug_float_identity() {
    let (s, a, _) = surface_fixture();
    let passes = super::canvas_passes(&s, *a.viewport());
    for value in [
        0.0,
        -0.0,
        1.0,
        f32::INFINITY,
        f32::NEG_INFINITY,
        f32::NAN,
        f32::from_bits(0xffc00001),
    ] {
        for other in [0.0, -0.0, 1.0, f32::INFINITY, f32::NEG_INFINITY, f32::NAN] {
            let mut left = passes.clone();
            let mut right = passes.clone();
            left.get_mut(&1).unwrap()[0].0.clear[0] = value;
            right.get_mut(&1).unwrap()[0].0.clear[0] = other;
            left.get_mut(&2).unwrap()[0].1[0] = value;
            right.get_mut(&2).unwrap()[0].1[0] = other;
            assert_eq!(
                super::same_passes(&left, &right),
                format!("{left:?}") == format!("{right:?}")
            );
        }
    }
}
