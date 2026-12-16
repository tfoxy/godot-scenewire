use super::{Applier, Viewport};
use crate::meta::{LoadingPreview, PreviewRegion};
use crate::state::{EntryStatus, Hash, TextureKind};
use crate::validate::{Accepted, Options, Validator};
use crate::wire;
use std::collections::HashMap;

type PreviewKey = (Hash, Option<PreviewRegion>);

#[derive(Default)]
struct Reference {
    previews: HashMap<PreviewKey, LoadingPreview>,
    revision: u64,
}

impl Reference {
    fn accept(&mut self, v: &Validator, accepted: Accepted) {
        if matches!(accepted, Accepted::LoadingPreview { .. }) {
            let p = v.loading_preview().unwrap();
            self.previews.insert((p.hash, p.region), p.clone());
            self.revision += 1;
        }
        self.prune(v);
    }

    fn prune(&mut self, v: &Validator) {
        let before = self.previews.len();
        self.previews.retain(|(hash, _), _| {
            v.hint(hash).is_some()
                || v.state().textures.values().any(|t| {
                    t.kind == TextureKind::Image
                        && t.status == EntryStatus::Ok
                        && t.hash.as_ref() == Some(hash)
                })
        });
        self.revision += u64::from(self.previews.len() != before);
    }

    fn check(&self, a: &Applier) {
        assert_eq!(a.loading_preview_revision(), self.revision);
        assert_eq!(a.loading_previews.len(), self.previews.len());
        for (&(hash, region), preview) in &self.previews {
            assert_eq!(a.loading_preview_region(&hash, region), Some(preview));
        }
    }
}

fn applier() -> Applier {
    Applier::new(Viewport {
        width: 16,
        height: 16,
        clear: [0.; 4],
        global_xform: super::geom::IDENTITY,
        cull_mask: u32::MAX,
        format: gsw_canvas_draw_list::Format::Rgba8,
    })
}

fn record(meta: serde_json::Value, body: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    crate::predict::make_record(&mut out, &[meta.to_string().as_bytes()], body);
    out
}

fn repack(bytes: &[u8], change: impl FnOnce(&mut serde_json::Value)) -> Vec<u8> {
    let body = 8 + wire::le_u32(bytes, 4) as usize;
    let mut meta = serde_json::from_slice(&bytes[8..body]).unwrap();
    change(&mut meta);
    record(meta, &bytes[body..])
}

#[test]
fn loading_preview_prunes_match_always_pruning() {
    let data = include_bytes!("../../../protocol/golden-24/preview-p16-r16.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let span = |index: usize| spans[index].bytes(data);
    let mut v = Validator::new(span(0), spans[0].offset, Options::new(24)).unwrap();
    let mut a = applier();
    let mut reference = Reference::default();

    let hint = span(1);
    let preview = span(2);
    let full = &repack(span(3), |meta| {
        let textures = meta["textures"].as_array_mut().unwrap();
        let mut second = textures[0].clone();
        second["id"] = 2.into();
        textures.push(second);
    });
    let noop = repack(full, |meta| {
        meta["seq"] = 2.into();
        meta["frame"] = 2.into();
    });
    let change_hash = |seq: i64, first_id: usize| {
        repack(full, |meta| {
            meta["seq"] = seq.into();
            meta["frame"] = seq.into();
            for id in first_id..=2 {
                let texture = &mut meta["textures"][id - 1];
                texture["hash"] = "ab".repeat(32).into();
                texture["version"] = 2.into();
            }
        })
    };
    let accepted = v.accept(hint, 0).unwrap();
    reference.accept(&v, accepted);
    a.accept_loading_previews(&v, accepted);
    let original_hash = v.hints().next().unwrap().hash.to_hex();
    let unhint = |hash: &str| {
        record(
            serde_json::json!({"type":"resource_unhint", "hash":hash, "blocks":[]}),
            &[0; 4],
        )
    };
    let hinted_only = "cd".repeat(32);
    let add_hint = repack(hint, |meta| meta["hash"] = hinted_only.clone().into());
    let add_region = repack(preview, |meta| {
        meta["hash"] = hinted_only.clone().into();
        meta["region"] = serde_json::json!([0, 0, 1, 1]);
    });
    for (message, removed) in [
        (preview, 0),
        (full, 0),
        (&noop, 0),
        (&unhint(&original_hash), 0),
        (&change_hash(3, 2), 0),
        (&add_hint, 0),
        (&add_region, 0),
        (&change_hash(4, 2), 0),
        (&change_hash(5, 1), 1),
    ] {
        let accepted = v.accept(message, 0).unwrap();
        reference.accept(&v, accepted);
        a.accept_loading_previews(&v, accepted);
        reference.check(&a);
        assert_eq!(v.preview_name_removals(), removed);
    }

    // A rebuilding applier can have accepted a newer transaction than the one it inherits.
    let accepted = v.accept(&unhint(&hinted_only), 0).unwrap();
    assert_eq!(v.preview_name_removals(), 2);
    let mut rebuilt = applier();
    rebuilt.accept_loading_previews(&v, accepted);
    rebuilt.inherit_loading_previews(&mut a, &v);
    reference.prune(&v);
    reference.check(&rebuilt);
    assert!(rebuilt.loading_previews.is_empty());

    for message in [&add_hint, &add_region, &unhint(&hinted_only)] {
        let accepted = v.accept(message, 0).unwrap();
        reference.accept(&v, accepted);
        rebuilt.accept_loading_previews(&v, accepted);
        reference.check(&rebuilt);
    }
    assert_eq!(v.preview_name_removals(), 3);
}
