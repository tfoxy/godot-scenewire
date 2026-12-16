//! Default-off, host-only pass inventory. No executor or draw-list mutation.
//! `fill --passes on` replaces fill sampling with ordered operations, draws and identities.

use gsw_canvas_draw_list::{
    cover::{self, CoverFacts, ProgramFacts},
    DrawList, ScreenOpKind, BUILTIN_PROGRAM, DRAW_GROUP_CLIP, DRAW_GROUP_COMPOSITE,
    DRAW_SCREEN_OPS, DRAW_TO_BACK_BUFFER, DRAW_UNTEXTURED,
};
use render_stream_core::{
    apply::{lower::census_item_rows, programs::ProgramEntry, Applier},
    state::{Id, ResolvedState},
};
use serde_json::{json, Value};
use std::collections::{BTreeSet, HashMap};

struct Facts<'a>(&'a Applier, &'a BTreeSet<String>);
impl CoverFacts for Facts<'_> {
    fn opacity(&self, _: u32) -> Option<&gsw_canvas_draw_list::opacity::Opacity> {
        None
    }
    fn program(&self, slot: u32) -> ProgramFacts {
        self.0
            .binding_key(slot)
            .filter(|k| !self.1.contains(&k.hash.to_hex()))
            .and_then(|k| self.0.program_entry(&k.hash))
            .map_or(ProgramFacts::UNKNOWN, |entry| match entry {
                ProgramEntry::Ready(p) => ProgramFacts {
                    reads_screen: p.screen.is_some(),
                    vertex_stage: p.vertex,
                    vertex_moves: p.vertex_moves,
                    alpha: p.alpha,
                },
                _ => ProgramFacts::UNKNOWN,
            })
    }
}

fn ids(list: &DrawList, d: usize, rows: &HashMap<u32, Id>) -> BTreeSet<Id> {
    let draw = &list.draws[d];
    list.indices[draw.first_index as usize..(draw.first_index + draw.index_count) as usize]
        .iter()
        .filter_map(|&i| list.vertices.get(i as usize))
        .filter_map(|v| rows.get(&v.item).copied())
        .collect()
}

#[derive(Default)]
struct Pass {
    back: bool,
    ops: Vec<usize>,
    draws: Vec<usize>,
}

// Same maximal-back-work definition as fill::account and the bypass diagnostic. Separately
// retain literal draw-framebuffer changes: screen_op always returns to the target, even when
// the next draw writes back to the back buffer. Those binds are not coalesced by the executor.
fn sequence(list: &DrawList) -> (Vec<Pass>, Vec<Value>) {
    let mut passes = vec![Pass::default()];
    let mut switches = vec![json!({"target": "target", "reason": "initial"})];
    let mut bound_back = false;
    let mut bind = |back: bool, reason: Value| {
        if bound_back != back {
            switches
                .push(json!({"target": if back { "back" } else { "target" }, "reason": reason}));
            bound_back = back;
        }
    };
    let mut ops = list.screen_ops.iter().enumerate().peekable();
    for (d, draw) in list.draws.iter().enumerate() {
        while ops.peek().is_some_and(|(_, op)| op.before as usize <= d) {
            let (i, op) = ops.next().unwrap();
            if !passes.last().unwrap().back {
                passes.push(Pass {
                    back: true,
                    ..Default::default()
                });
            }
            passes.last_mut().unwrap().ops.push(i);
            if op.kind == ScreenOpKind::Clear || (op.region[2] > 0 && op.region[3] > 0) {
                bind(true, json!({"op": i}));
                bind(false, json!({"op_return": i}));
            }
        }
        if draw.index_count == 0 {
            continue;
        }
        let back = draw.flags & DRAW_TO_BACK_BUFFER != 0;
        if passes.last().unwrap().back != back {
            passes.push(Pass {
                back,
                ..Default::default()
            });
        }
        passes.last_mut().unwrap().draws.push(d);
        bind(back, json!({"draw": d}));
    }
    (passes, switches)
}

fn observe_list(
    a: &Applier,
    state: &ResolvedState,
    list: &DrawList,
    missing: &BTreeSet<String>,
) -> Value {
    let rows = census_item_rows(a);
    let facts = Facts(a, missing);
    let (passes, switches) = sequence(list);
    let draws: Vec<_> = list.draws.iter().enumerate().map(|(d, draw)| {
        let bounds = cover::draw_bounds(list, d, &facts);
        let reads_screen = draw.program != BUILTIN_PROGRAM && facts.program(draw.program - 1).reads_screen;
        let item_ids = ids(list, d, &rows);
        json!({"draw": d, "items": item_ids, "flags": draw.flags,
            "bounds": [bounds.x0, bounds.y0, (bounds.x1-bounds.x0).max(0), (bounds.y1-bounds.y0).max(0)],
            "texture": draw.texture, "textured": draw.flags & DRAW_UNTEXTURED == 0,
            "program": draw.program, "blend": draw.blend, "indices": draw.index_count,
            "backdrop_sample": reads_screen,
            "composite": draw.flags & (DRAW_GROUP_CLIP | DRAW_GROUP_COMPOSITE) != 0})
    }).collect();
    // A static pass has the root's rows/bindings, but owns its already-covered draw order.
    let root_list = std::ptr::eq(list, &a.list);
    let restored = root_list.then(|| a.unmerged_list());
    let unmerged = restored.as_ref().unwrap_or(list);
    let merged_index = |old: usize| {
        let c = &unmerged.draws[old];
        list.draws.iter().position(|d| {
            d.first_index == c.first_index
                && d.index_count == c.index_count
                && d.flags & !DRAW_SCREEN_OPS == c.flags & !DRAW_SCREEN_OPS
        })
    };
    let groups: Vec<_> = unmerged
        .screen_ops
        .iter()
        .filter(|o| matches!(o.kind, ScreenOpKind::Copy | ScreenOpKind::Clear))
        .filter_map(|op| {
            let first = op.before as usize;
            let end = (first..unmerged.draws.len())
                .find(|&d| unmerged.draws[d].flags & DRAW_TO_BACK_BUFFER == 0)?;
            let owners = ids(&unmerged, end, &rows);
            let modes: Vec<_> = owners
                .iter()
                .filter_map(|id| state.items.get(id))
                .filter_map(|it| it.canvas_group)
                .map(|g| g.mode_value())
                .collect();
            if modes.is_empty() {
                return None;
            }
            let children: Vec<_> = (first..end).filter_map(merged_index).collect();
            let composite = merged_index(end);
            let dead = list
                .group_cells
                .iter()
                .find(|g| children.first().is_some_and(|d| g.draws.start == *d));
            Some(
                json!({"owners": owners, "modes": modes, "children": children,
                "composite": composite, "dead_cells": dead.map(|g| &g.rects)}),
            )
        })
        .collect();
    json!({"surface": list.target.surface, "size": [list.target.width, list.target.height],
        "format": format!("{:?}", list.target.format), "opaque": list.target.opaque,
        "back_buffer_passes": passes.iter().filter(|p| p.back).count(),
        "target_passes": passes.iter().filter(|p| !p.back).count(),
        "passes": passes.iter().enumerate().map(|(i,p)| json!({"id": i,
            "target": if p.back {"back"} else {"target"}, "ops": p.ops, "draws": p.draws})).collect::<Vec<_>>(),
        "draw_fbo_switches": switches,
        "ops": list.screen_ops.iter().map(|o| json!({"before": o.before, "kind": format!("{:?}",o.kind),
            "region": o.region, "mipmaps": o.mipmaps, "sample_mips": o.sample_mips})).collect::<Vec<_>>(),
        "groups": groups, "draws": draws})
}

pub(super) fn observe(a: &Applier, state: &ResolvedState, missing: &BTreeSet<String>) -> Value {
    let mut surfaces = Vec::new();
    if let Some(set) = &a.surfaces {
        for (list, clear) in set.passes() {
            let surface = set.applier(list.target.surface).unwrap_or(a);
            let mut entry = observe_list(surface, state, list, missing);
            entry["clear"] = json!(clear);
            surfaces.push(entry);
        }
    }
    surfaces.push(observe_list(a, state, &a.list, missing));
    json!({"seq": state.seq, "missing_hashes": missing, "surfaces": surfaces})
}

#[cfg(test)]
mod tests {
    use super::*;
    use gsw_canvas_draw_list::{fill, Draw, ScreenOp};

    #[test]
    fn pass_inventory_is_opt_in_and_replays_real_wire() {
        let recording = std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("../protocol/golden-24/scene-full.rs24")
            .display()
            .to_string();
        for on in [false, true] {
            let mut raw = vec![recording.clone()];
            if on {
                raw.extend(["--passes".into(), "on".into()]);
            }
            let mut out = Vec::new();
            assert_eq!(
                super::super::replay(&crate::Args::parse(&raw).unwrap(), None, &mut out),
                std::process::ExitCode::SUCCESS
            );
            let lines: Vec<Value> = String::from_utf8(out)
                .unwrap()
                .lines()
                .map(|s| serde_json::from_str(s).unwrap())
                .collect();
            assert!(!lines.is_empty());
            assert!(lines.iter().all(|l| l.get("surfaces").is_some() == on));
            if on {
                assert!(lines
                    .iter()
                    .all(|l| l["surfaces"].as_array().unwrap().len() == 1));
            }
        }
    }

    #[test]
    fn merged_openings_match_fill_but_keep_executor_returns() {
        let mut list = DrawList::default();
        list.draws = [0, DRAW_TO_BACK_BUFFER, DRAW_TO_BACK_BUFFER, DRAW_GROUP_CLIP]
            .map(|flags| Draw {
                flags,
                index_count: 3,
                ..Default::default()
            })
            .to_vec();
        for before in [1, 2] {
            list.screen_ops.push(ScreenOp {
                before,
                kind: ScreenOpKind::Copy,
                region: [0, 0, 10, 10],
                mipmaps: false,
                sample_mips: false,
            });
        }
        let (passes, switches) = sequence(&list);
        let fill = fill::account(&list, &Default::default());
        assert_eq!(
            passes.iter().filter(|p| p.back).count(),
            fill.back_buffer_passes as usize
        );
        assert_eq!(
            passes.iter().filter(|p| !p.back).count(),
            fill.target_passes as usize
        );
        assert_eq!(passes.len(), 3);
        assert_eq!(passes[1].ops, vec![0, 1]);
        assert_eq!(passes[1].draws, vec![1, 2]);
        assert_eq!(
            switches.iter().filter(|s| s["target"] == "target").count() - 1,
            3
        );
    }

    #[test]
    fn copy_only_and_clear_groups_keep_empty_draw_semantics() {
        let mut list = DrawList::default();
        list.draws = vec![
            Draw::default(),
            Draw {
                index_count: 3,
                ..Default::default()
            },
        ];
        list.screen_ops.push(ScreenOp {
            before: 0,
            kind: ScreenOpKind::Clear,
            region: [0; 4],
            mipmaps: false,
            sample_mips: false,
        });
        let (passes, switches) = sequence(&list);
        assert_eq!(passes.len(), 3);
        assert!(passes[1].draws.is_empty());
        assert_eq!(passes[2].draws, vec![1]);
        assert_eq!(switches.len(), 3);
    }
}
