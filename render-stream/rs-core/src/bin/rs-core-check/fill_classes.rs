//! Optional identity and ablation membership alongside fill's executor accounting.

use gsw_canvas_draw_list::DrawList;
use render_stream_core::{
    apply::{ablation, lower::census_item_rows, payloads::PayloadStore, Applier},
    state::{Command, Id, ParentKind, ResolvedState},
};
use serde_json::{json, Value};
use std::collections::{BTreeSet, HashMap};

pub(super) struct Attribution {
    rows: HashMap<u32, Id>,
    pub items: Value,
}

impl Attribution {
    pub fn new(a: &Applier, state: &ResolvedState, payloads: &PayloadStore) -> Self {
        let classes = ablation::classify_shared(state, *a.viewport(), payloads);
        let items: Vec<Value> = state
            .items
            .iter()
            .map(|(&id, item)| {
                let mut ancestors = Vec::new();
                let mut seen = BTreeSet::from([id]);
                let mut parent = item.parent;
                while let Some(p) = parent.filter(|p| p.kind == ParentKind::Item) {
                    if !seen.insert(p.id) {
                        break;
                    }
                    let Some(it) = state.items.get(&p.id) else {
                        break;
                    };
                    if it.clip || it.canvas_group.is_some() {
                        ancestors.push(p.id);
                    }
                    parent = it.parent;
                }
                let particles: Vec<Id> = item
                    .commands
                    .list
                    .iter()
                    .filter_map(|c| match c {
                        Command::Particles { particles, .. } => Some(*particles),
                        _ => None,
                    })
                    .collect();
                let multimeshes: Vec<Id> = item
                    .commands
                    .list
                    .iter()
                    .filter_map(|c| match c {
                        Command::Multimesh { multimesh, .. } => Some(*multimesh),
                        _ => None,
                    })
                    .collect();
                let hash = ablation::effective_material(state, id)
                    .and_then(|id| state.materials.get(&id))
                    .and_then(|m| m.shader)
                    .and_then(|id| state.shaders.get(&id))
                    .and_then(|s| s.hash)
                    .map(|h| h.to_hex());
                json!({"id": id, "classes": classes.items.get(&id),
                "local_rect": classes.rects.get(&id), "clip": item.clip,
                "clip_ancestors": ancestors, "children": item.children,
                "shader_hash": hash, "particles": particles, "multimeshes": multimeshes,
                "canvas_group": item.canvas_group.map(|g| json!({
                    "mode": g.mode_value(), "blur_mipmaps": g.blur_mipmaps,
                    "clear_margin": g.clear_margin, "fit_margin": g.fit_margin,
                    "fit_empty": g.fit_empty,
                }))})
            })
            .collect();
        Self {
            rows: census_item_rows(a),
            items: json!(items),
        }
    }

    pub fn item_ids(&self, list: &DrawList, d: usize) -> Option<BTreeSet<Id>> {
        let draw = &list.draws[d];
        list.indices[draw.first_index as usize..(draw.first_index + draw.index_count) as usize]
            .iter()
            .map(|&i| {
                list.vertices
                    .get(i as usize)
                    .and_then(|v| self.rows.get(&v.item).copied())
            })
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use gsw_canvas_draw_list::{Draw, Vertex};

    #[test]
    fn identities_include_every_row_and_refuse_partial_attribution() {
        let attribution = Attribution {
            rows: HashMap::from([(7, 42), (2, 99)]),
            items: Value::Null,
        };
        let mut list = DrawList::default();
        list.vertices = [7, 2, 7]
            .map(|item| Vertex {
                item,
                ..Default::default()
            })
            .to_vec();
        list.indices = vec![0, 1, 2];
        list.draws.push(Draw {
            index_count: 3,
            ..Default::default()
        });
        assert_eq!(
            attribution.item_ids(&list, 0),
            Some(BTreeSet::from([42, 99]))
        );
        list.vertices[1].item = 8;
        assert_eq!(attribution.item_ids(&list, 0), None);
    }
}
