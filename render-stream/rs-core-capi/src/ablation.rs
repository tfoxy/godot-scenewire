//! Native opt-in adapter for the shared content diagnostics. No cover/reflection metadata.
use crate::plan::{Library, Payloads};
use render_stream_core::apply::{ablation::Ablation, payloads::PayloadStore, Viewport};
use render_stream_core::state::*;

pub struct NativeAblation {
    pub selector: Ablation,
    payloads: PayloadStore,
    mm_serials: std::collections::BTreeMap<Id, u64>,
    pub viewport: Option<Viewport>,
}

impl NativeAblation {
    pub fn parse(text: &str) -> Result<Self, String> {
        Ok(Self {
            selector: Ablation::parse(text)?,
            payloads: PayloadStore::default(),
            mm_serials: Default::default(),
            viewport: None,
        })
    }

    pub fn project<'a>(
        &'a mut self,
        st: &'a ResolvedState,
        payloads: &Payloads,
        delta: &TxDelta,
    ) -> Result<(&'a ResolvedState, &'a [Id]), String> {
        // Raw payloads leave the C adapter after each apply. Retain only diagnostic code/geometry,
        // so later frames classify the same resolved content without a second resource fetch.
        let shader_code = self
            .selector
            .actions
            .iter()
            .any(|a| a.class == "screenreader");
        for (&hash, bytes) in payloads.provided {
            if (shader_code && bytes.starts_with(b"GRP1")) || bytes.starts_with(b"GRM1") {
                self.payloads
                    .provide(bytes, &hash, payloads.version, false)
                    .map_err(|e| format!("{}: {}", e.code, e.detail))?;
            }
        }
        for shader in st.shaders.values().filter(|_| shader_code) {
            if let Some(hash) = shader.hash {
                if let Some(Library::Ok(code)) = payloads.library.get(&hash.to_hex()) {
                    self.payloads.shaders.insert(hash, code.clone());
                }
            }
        }
        self.mm_serials
            .retain(|id, _| st.multimeshes.contains_key(id));
        let mut bytes = Vec::new();
        let mut refs = Vec::new();
        for &id in st.multimeshes.keys() {
            if let Some(body) = payloads.multimeshes.get(id) {
                if self.mm_serials.get(&id) == Some(&body.serial) {
                    continue;
                }
                refs.push(render_stream_core::validate::MmBufferRef {
                    multimesh: id,
                    start: bytes.len(),
                    floats: body.bytes.len() / 4,
                });
                bytes.extend_from_slice(&body.bytes);
                self.mm_serials.insert(id, body.serial);
            }
        }
        self.payloads.multimeshes.ingest(st, &refs, &bytes);
        let viewport = self.viewport.ok_or("ablate: missing native viewport")?;
        // noop and covered are deliberately absent from the common classifier.
        Ok(self.selector.project_shared_cached(
            st,
            delta,
            &self.payloads,
            viewport,
            payloads.dynamic,
        ))
    }
}

#[cfg(test)]
// The shared fixture file included below is used in part and owned by rs-core.
#[allow(unused_imports, clippy::unnecessary_cast)]
mod tests {
    use super::*;
    use render_stream_core as fixture_core;
    use render_stream_core::apply::ablation::classify_shared;
    include!("../../rs-core/src/apply/ablation_fixture.rs");

    #[test]
    fn regression_native_drop_text_preserves_group_activation() {
        let (s, _, _) = grouped_text();
        let mut native = NativeAblation::parse("drop:text").unwrap();
        native.viewport = Some(viewport());
        let provided = Default::default();
        let library = Default::default();
        let dynamic = Default::default();
        let mm = Default::default();
        let payloads = Payloads {
            provided: &provided,
            library: &library,
            dynamic: &dynamic,
            multimeshes: &mm,
            particle_emits: &[],
            version: 10,
        };
        let projected = native.project(&s, &payloads, &full_delta(&s)).unwrap().0;
        let owner = &projected.items[&6];
        assert!(owner.canvas_group.is_some());
        assert!(
            !owner.commands.list.is_empty(),
            "native group activation lost"
        );
        assert!(owner
            .commands
            .list
            .iter()
            .all(|c| matches!(c, Command::SetTransform { .. })));
        assert_eq!(projected.items[&11], s.items[&11]);
    }

    #[test]
    fn regression_native_multimesh_bounds_and_counts() {
        let (s, _, store) = clipped_multimesh();
        let mut native = NativeAblation::parse("drop:particles").unwrap();
        native.viewport = Some(viewport());
        native.payloads.meshes = store.meshes;
        let provided = Default::default();
        let library = Default::default();
        let dynamic = Default::default();
        let mut mm = crate::mm::MmStore::default();
        let bytes: Vec<_> = store
            .multimeshes
            .get(1)
            .unwrap()
            .floats
            .iter()
            .flat_map(|f| f.to_le_bytes())
            .collect();
        mm.ingest(
            &s,
            &[render_stream_core::validate::MmBufferRef {
                multimesh: 1,
                start: 0,
                floats: bytes.len() / 4,
            }],
            &bytes,
        );
        let payloads = Payloads {
            provided: &provided,
            library: &library,
            dynamic: &dynamic,
            multimeshes: &mm,
            particle_emits: &[],
            version: 11,
        };
        let projected = native.project(&s, &payloads, &full_delta(&s)).unwrap().0;
        assert_eq!(projected.items[&1].custom_rect_rect, [0.0, 0.0, 8.0, 8.0]);
        assert_eq!(projected.items[&2], s.items[&2]);
        let stats: serde_json::Value = serde_json::from_str(&native.selector.json()).unwrap();
        assert!(stats[0]["draws_removed"].as_u64().unwrap() > 0);
    }

    #[test]
    fn native_and_web_match_all_shared_classes_without_reflection() {
        use fixture_core::apply::ablation::apply_web;
        use std::collections::HashMap;
        let (mut s, mut web, store) = synthetic();
        s.items.get_mut(&2).unwrap().commands.list = vec![Command::Mesh {
            mesh: 99,
            tex: None,
            transform: geom::IDENTITY,
            modulate: [1.0; 4],
        }];
        let text = "drop:alpha0,plain:shader:*,drop:shader:01,drop:particles,drop:mesh,drop:text,drop:clipgroup,drop:screenreader,drop:fullscreen";
        let mut native = NativeAblation::parse(text).unwrap();
        native.viewport = Some(viewport());
        // Code travels through the same library path as withheld native shader payloads.
        let library = store
            .shaders
            .iter()
            .map(|(h, c)| (h.to_hex(), Library::Ok(c.clone())))
            .collect();
        let provided = HashMap::new();
        let dynamic = fixture_core::apply::dynamic::DynamicMeshes::default();
        let mm = crate::mm::MmStore::default();
        let payloads = Payloads {
            provided: &provided,
            library: &library,
            dynamic: &dynamic,
            multimeshes: &mm,
            particle_emits: &[],
            version: 10,
        };
        let projected = native
            .project(&s, &payloads, &full_delta(&s))
            .unwrap()
            .0
            .clone();
        let mut selector = Ablation::parse(text).unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut web);
        let n: serde_json::Value = serde_json::from_str(&native.selector.json()).unwrap();
        let w: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
        for (n, w) in n.as_array().unwrap().iter().zip(w.as_array().unwrap()) {
            assert_eq!(n["item_ids"], w["item_ids"], "{}", n["action"]);
            assert!(n["distinct_items"].as_u64().unwrap() > 0, "{}", n["action"]);
            assert_eq!(n["shader_hash_prefixes"], w["shader_hash_prefixes"]);
        }
        assert_eq!(projected.items[&3].children, s.items[&3].children);
        assert_eq!(projected.items[&3].xform, s.items[&3].xform);
        assert_eq!(projected.items[&8].material, None);
        assert!(projected.items[&8].instance_params.is_empty());
        assert_eq!(projected.items[&7].canvas_group, None);
        // Exercise the actual planner, including statistics propagation and a second unchanged apply.
        let mut planner = crate::plan::Planner::new();
        planner.ablation = Some(native);
        let mut ops = crate::ops::OpBuf::default();
        let mut stats = crate::vt::Vt::new();
        planner.begin_session(&mut ops, 10, [0.0; 4], geom::IDENTITY, u32::MAX as i64);
        planner.apply(&s, &payloads, &mut ops, &mut stats).unwrap();
        assert!(stats
            .out
            .windows("ablation_json".len())
            .any(|w| w == b"ablation_json"));
        let projected_before = planner
            .ablation
            .as_ref()
            .unwrap()
            .selector
            .projected_items();
        ops.clear();
        planner.apply(&s, &payloads, &mut ops, &mut stats).unwrap();
        assert_eq!(ops.rs_calls, 0, "unchanged native apply must emit no calls");
        assert_eq!(
            planner
                .ablation
                .as_ref()
                .unwrap()
                .selector
                .projected_items(),
            projected_before,
            "unchanged native apply must re-project nothing"
        );
        let n: serde_json::Value =
            serde_json::from_str(&planner.ablation.as_ref().unwrap().selector.json()).unwrap();
        assert_eq!(n[2]["item_ids"], serde_json::json!([3, 10]));
    }

    #[test]
    fn native_cover_classes_match_nothing_and_invalid_selector_fails_apply() {
        let (s, _, store) = synthetic();
        let mut selector = Ablation::parse("drop:noop,drop:covered").unwrap();
        let classes = classify_shared(&s, viewport(), &store);
        assert_eq!(
            selector.matched(&classes),
            vec![Vec::<Id>::new(), Vec::new()]
        );
        assert_eq!(selector.project(&s, &classes), s);
        let mut core = crate::core::Core::new();
        core.set_sabotage("ignore-clip;ablate=plain:text");
        assert!(core.planner.ablation_error.is_some());
        assert!(core.planner.sab.ignore_clip);
        core.set_sabotage("ablate=drop:text");
        assert!(core.planner.ablation.is_some());
    }
}
