//! Windowed credit (up to 8 at /18): a receiver may accept
//! several transactions before one apply, drawing only the last. The applier is delta-driven, so
//! `prepare` merges every prepared transaction's delta (`TxDelta::merge`). This checks the
//! result against applying each transaction on its own: after every grouped apply the painted
//! result (`paint_digest`, the scissors and the lowered items) equals the sequential applier's at
//! the same seq. It runs over the golden recordings, and over any real recordings named in
//! RS_CORE_MERGE_RECORDINGS (comma-separated paths).

use super::geom;
use super::payloads::PayloadStore;
use super::{Applier, Viewport, WHITE_TEXTURE};
use crate::state::{Hash, Id, TxDelta};
use crate::validate::{Accepted, Options, Validator};
use crate::wire;
use gsw_canvas_draw_list::Format;
use serde_json::{json, Value};
use std::path::PathBuf;

fn applier_for(v: &Validator) -> Applier {
    let s = v.session();
    let size = s.viewport.logical_size;
    Applier::new(Viewport {
        width: size[0] as u32,
        height: size[1] as u32,
        clear: s.clear_color,
        global_xform: geom::IDENTITY,
        cull_mask: s.viewport.canvas_cull_mask as u32,
        format: Format::Rgb10A2,
    })
}

/// Applies `data` twice in step: one applier per transaction, one per group of `group`
/// transactions (prepared one by one, applied once). Returns the grouped applies compared.
fn compare_grouped(name: &str, data: &[u8], group: usize) -> usize {
    let version = wire::version_of_magic(data).expect("a render-stream recording");
    let spans = wire::split_records(data, version).expect("framing");
    let mut v = Validator::new(spans[0].bytes(data), spans[0].offset, Options::new(version))
        .expect("session");
    let mut seq_applier = applier_for(&v);
    let mut grouped = applier_for(&v);
    let payloads = PayloadStore::default();
    let mut in_group = 0usize;
    let mut compared = 0usize;
    for span in &spans[1..] {
        if !matches!(
            v.accept(span.bytes(data), span.offset),
            Ok(Accepted::Transaction)
        ) {
            continue;
        }
        seq_applier.prepare(v.state(), v.delta());
        seq_applier.apply(v.state(), v.delta(), &payloads);
        seq_applier.list.consumed();
        grouped.prepare(v.state(), v.delta());
        in_group += 1;
        if in_group < group {
            continue;
        }
        in_group = 0;
        grouped.apply(v.state(), v.delta(), &payloads);
        grouped.list.consumed();
        let seq = v.state().seq;
        assert_eq!(
            grouped.paint_digest(),
            seq_applier.paint_digest(),
            "{name}: seq {seq}, groups of {group}: the grouped apply paints what applying each did"
        );
        assert_eq!(
            grouped.scissors(),
            seq_applier.scissors(),
            "{name}: seq {seq} scissors"
        );
        let lowered = |a: &Applier| {
            a.lowered_items()
                .into_iter()
                .map(|(id, l)| format!("{id:?} {l:?}"))
                .collect::<Vec<_>>()
        };
        assert_eq!(
            lowered(&grouped),
            lowered(&seq_applier),
            "{name}: seq {seq} lowered"
        );
        compared += 1;
    }
    compared
}

#[test]
fn grouped_apply_matches_sequential_on_goldens() {
    let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol");
    let mut compared = 0;
    for rel in [
        "golden-2/patch.rs2",
        "golden-3/patch.rs3",
        "golden-4/patch.rs4",
        "golden-5/patch.rs5",
        "golden-5/params.rs5",
        "golden-6/patch.rs6",
        "golden-6/rate.rs6",
        "golden-7/window2.rs7",
    ] {
        let Ok(data) = std::fs::read(dir.join(rel)) else {
            continue;
        };
        for group in [2, 3] {
            compared += compare_grouped(rel, &data, group);
        }
    }
    assert!(compared > 0, "no golden recording was compared");
}

/// /18 may deliver eight transactions before one draw. Delta merging and the based-coding
/// decoder are ordered per transaction; neither retention bound grows with the credit grant.
#[test]
fn group_of_eight_matches_sequential() {
    let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol");
    for rel in ["golden-6/patch.rs6", "golden-18/window8.rs18"] {
        let data = std::fs::read(dir.join(rel)).expect("window recording");
        assert!(
            compare_grouped(rel, &data, 8) > 0,
            "{rel}: an entire group of eight applied"
        );
    }
}

#[test]
fn grouped_apply_matches_sequential_on_recordings() {
    let Ok(list) = std::env::var("RS_CORE_MERGE_RECORDINGS") else {
        eprintln!("window_tests: no real recordings (RS_CORE_MERGE_RECORDINGS unset)");
        return;
    };
    for path in list.split(',').filter(|p| !p.is_empty()) {
        let data = std::fs::read(path).expect("RS_CORE_MERGE_RECORDINGS: a readable recording");
        for group in [2, 3] {
            let n = compare_grouped(path, &data, group);
            eprintln!("window_tests: {path}: {n} grouped applies of {group} matched");
            assert!(n > 0, "{path}: nothing compared");
        }
    }
}

const IMAGE_HASH: Hash = Hash([7; 32]);

fn image(id: Id, hash: Hash, freed: bool) -> Value {
    let mut texture = json!({
        "id": id, "origin": "created", "adopted_content": null, "kind": "image",
        "status": "ok", "reason": null, "version": 1,
        "hash": hash.to_hex(), "format": "RGBA8", "source_format": null,
        "width": 4, "height": 4, "mipmaps": false, "payload_bytes": 64,
        "variants": [], "canvas": null,
    });
    if freed {
        for (key, value) in [
            ("status", json!("freed")),
            ("version", json!(2)),
            ("hash", json!(null)),
            ("format", json!(null)),
            ("width", json!(0)),
            ("height", json!(0)),
            ("payload_bytes", json!(0)),
        ] {
            texture[key] = value;
        }
    }
    texture
}

// One canvas with textured rects, then patches carrying only texture edits.
fn texture_tx(
    seq: u64,
    rect_textures: &[Id],
    mut textures: Vec<Value>,
    viewports: bool,
) -> Vec<u8> {
    let full = seq == 1;
    let (mut canvases, mut items) = (Vec::new(), Vec::new());
    let (mut item_f32, mut canvas_f32, mut cmd_f32) = (Vec::new(), Vec::new(), Vec::new());
    if full {
        canvases.push(json!({
            "id": 1, "origin": "root-query", "role": "root", "attached": true,
            "layer": 0, "sublayer": 0, "items": (1..=rect_textures.len()).collect::<Vec<_>>(),
        }));
        for (i, &texture) in rect_textures.iter().enumerate() {
            items.push(json!({
                "id": i + 1, "origin": "created", "parent": {"kind": "canvas", "id": 1},
                "children": [], "visible": true, "draw_index": i, "z_index": 0,
                "z_relative": true, "behind": false, "clip": false, "custom_rect": false,
                "visibility_layer": u32::MAX, "texture_filter": "default", "texture_repeat": "default",
                "material": null, "use_parent_material": false, "instance_params": [],
                "canvas_group": null, "copy_to_backbuffer": null, "content_version": 1,
                "commands": [{"op": "add_texture_rect", "tex": texture, "tile": false, "transpose": false, "f": cmd_f32.len()}],
            }));
            item_f32.extend(geom::IDENTITY);
            item_f32.extend([1.; 8]);
            item_f32.extend([0.; 4]);
            cmd_f32.extend([16. + i as f32 * 12., 0., 8., 8., 1., 1., 1., 1.]);
        }
        canvas_f32.extend(geom::IDENTITY);
        canvas_f32.extend([1.; 4]);
    }

    let mut blocks: Vec<(&str, &str, &[f32])> = vec![
        ("item_f32", "f32", &item_f32),
        ("canvas_f32", "f32", &canvas_f32),
        ("cmd_f32", "f32", &cmd_f32),
        ("cmd_i32", "i32", &[]),
        ("mesh_f32", "f32", &[]),
        ("param_f64", "f64", &[]),
        ("backbuffer_f32", "f32", &[]),
        ("mesh_u8", "u8", &[]),
        ("mm_f32", "f32", &[]),
    ];
    let mut viewport = None;
    if full && viewports {
        viewport = Some(json!({
            "id": 1, "origin": "adopted", "parent": 0, "active": true, "active_seq": 1,
            "size": [64, 48], "transparent": false, "update": "always", "once_seq": 0,
            "clear": "always", "clear_seq": 0, "disable_2d": false, "renders_3d": false,
            "hdr_2d": false, "msaa_2d": 0, "canvas_cull_mask": u32::MAX,
            "default_texture_filter": "linear", "default_texture_repeat": "disabled",
            "snap_2d": [false, false], "canvases": [[1, 0, 0]], "f": 0,
        }));
        textures.insert(
            0,
            json!({
                "id": 3, "origin": "adopted", "adopted_content": "current", "kind": "viewport",
                "status": "ok", "reason": null, "version": 1, "hash": null, "format": null,
                "source_format": null, "width": 0, "height": 0, "mipmaps": false,
                "payload_bytes": 0, "variants": [], "viewport": 1, "canvas": null,
            }),
        );
        blocks.push((
            "viewport_f32",
            "f32",
            &[1., 0., 0., 1., 0., 0., 1., 0., 0., 1., 0., 0.],
        ));
    }
    let mut meta = json!({
        "type": "transaction", "seq": seq, "frame": seq,
        "encoding": if full { "full" } else { "patch" },
        "base_seq": if full { None } else { Some(seq - 1) },
        "status": "ok", "failures": [], "unsupported": if full { json!([]) } else { json!(null) },
        "default_texture_filter": "nearest", "default_texture_repeat": "disabled",
        "removed_canvases": [], "removed_items": [], "removed_textures": [],
        "removed_meshes": [], "removed_shaders": [], "removed_materials": [],
        "canvases": canvases, "items": items, "textures": textures, "meshes": [],
        "shaders": [], "materials": [], "viewports": viewport.map(|v| [v]),
        "predict_check": "ef46db3751d8e999",
        "blocks": blocks.iter().map(|(name, ty, data)| json!({"name": name, "type": ty, "count": data.len()})).collect::<Vec<_>>(),
    });
    if !(full && viewports) {
        meta.as_object_mut().unwrap().shift_remove("viewports");
    }
    let mut body = (blocks.len() as u32).to_le_bytes().to_vec();
    for (_, _, data) in blocks {
        body.extend_from_slice(&((data.len() * 4) as u32).to_le_bytes());
        for value in data {
            body.extend_from_slice(&value.to_le_bytes());
        }
    }
    let mut record = Vec::new();
    crate::predict::make_record(&mut record, &[meta.to_string().as_bytes()], &body);
    record
}

#[test]
fn freeing_pending_texture_redraws_white_in_every_apply_path() {
    // Reuse just the /24 patch session header. Both transactions are built here.
    let fixture = include_bytes!("../../../protocol/golden-24/scene-patch.rs24");
    let session = wire::split_records(fixture, 24).unwrap()[0];
    let txs = [
        texture_tx(1, &[10], vec![image(10, IMAGE_HASH, false)], false),
        texture_tx(2, &[], vec![image(10, IMAGE_HASH, true)], false),
    ];
    let store = PayloadStore::default();
    for deferred in [false, true] {
        for count in 1..=txs.len() {
            let mut v = Validator::new(session.bytes(fixture), session.offset, Options::new(24))
                .expect("patch session");
            let mut sequential = applier_for(&v);
            let mut grouped = applier_for(&v);
            for (index, record) in txs[..count].iter().enumerate() {
                assert!(matches!(
                    v.accept(record, 0).unwrap(),
                    Accepted::Transaction
                ));
                sequential.prepare(v.state(), v.delta());
                grouped.prepare(v.state(), v.delta());
                if deferred && index == 0 {
                    sequential.defer(IMAGE_HASH);
                    grouped.defer(IMAGE_HASH);
                }
                sequential.apply(v.state(), v.delta(), &store);
                sequential.list.consumed();
            }
            grouped.apply(v.state(), v.delta(), &store);
            let mut fresh = applier_for(&v);
            fresh.prepare(v.state(), v.delta());
            if deferred && count == 1 {
                fresh.defer(IMAGE_HASH);
            }
            fresh.apply(v.state(), v.delta(), &store);

            let expected_textures = if count == 1 {
                &[][..]
            } else {
                &[WHITE_TEXTURE]
            };
            for (path, applier) in [
                ("fresh", &fresh),
                ("grouped", &grouped),
                ("sequential", &sequential),
            ] {
                let textures: Vec<_> = applier.list.draws.iter().map(|draw| draw.texture).collect();
                assert_eq!(
                    textures, expected_textures,
                    "{path} seq {count} deferred={deferred}"
                );
                assert_eq!(
                    applier.paint_digest(),
                    fresh.paint_digest(),
                    "{path} seq {count} deferred={deferred}"
                );
            }
        }
    }
}

fn proxy(id: Id, target: Id, version: u64) -> Value {
    json!({
        "id": id, "origin": "created", "adopted_content": null, "kind": "proxy",
        "status": "ok", "reason": null, "version": version, "hash": null, "format": null,
        "source_format": null, "width": 0, "height": 0, "mipmaps": false,
        "payload_bytes": 0, "variants": [], "target": target, "canvas": null,
    })
}

fn canvas_texture(id: Id, diffuse: Option<Id>, version: u64) -> Value {
    json!({
        "id": id, "origin": "created", "adopted_content": null, "kind": "canvas",
        "status": "ok", "reason": null, "version": version, "hash": null, "format": null,
        "source_format": null, "width": 0, "height": 0, "mipmaps": false,
        "payload_bytes": 0, "variants": [],
        "canvas": {"diffuse": diffuse, "filter": "default", "repeat": "default"},
    })
}

#[test]
fn repointed_pending_proxy_redraws_white_when_its_new_target_is_freed() {
    let new_hash = Hash([8; 32]);
    let txs = [
        texture_tx(
            1,
            &[12],
            vec![
                image(10, IMAGE_HASH, false),
                image(11, new_hash, false),
                proxy(12, 10, 1),
            ],
            true,
        ),
        texture_tx(2, &[], vec![proxy(12, 11, 2)], true),
        texture_tx(3, &[], vec![image(11, new_hash, true)], true),
    ];
    compare_texture_replays("proxy repoint", &txs, Some(&[&[], &[], &[WHITE_TEXTURE]]));
}

#[test]
fn proxy_target_changing_from_canvas_to_pending_then_freed_redraws_white() {
    let mut pending = image(10, IMAGE_HASH, false);
    pending["version"] = json!(2);
    let mut freed = image(10, IMAGE_HASH, true);
    freed["version"] = json!(3);
    let txs = [
        texture_tx(
            1,
            &[12],
            vec![canvas_texture(10, None, 1), proxy(12, 10, 1)],
            true,
        ),
        texture_tx(2, &[], vec![pending], true),
        texture_tx(3, &[], vec![freed], true),
    ];
    compare_texture_replays(
        "proxy target kind change",
        &txs,
        Some(&[&[], &[], &[WHITE_TEXTURE]]),
    );
}

fn compare_texture_replays(name: &str, txs: &[Vec<u8>], expected: Option<&[&[Id]]>) {
    let fixture = include_bytes!("../../../protocol/golden-24/window1.rs24");
    let session = wire::split_records(fixture, 24).unwrap()[0];
    let store = PayloadStore::default();
    for count in 1..=txs.len() {
        let mut v = Validator::new(session.bytes(fixture), session.offset, Options::new(24))
            .expect("viewport session");
        let mut indexed = applier_for(&v);
        let mut scanned = applier_for(&v);
        scanned.always_scan_dependencies = true;
        let mut grouped = applier_for(&v);
        let mut grouped_patches = applier_for(&v);
        for (index, record) in txs[..count].iter().enumerate() {
            assert!(matches!(
                v.accept(record, 0)
                    .unwrap_or_else(|err| panic!("{name}: seq {}: {err}", index + 1)),
                Accepted::Transaction
            ));
            for applier in [&mut indexed, &mut scanned] {
                applier.prepare(v.state(), v.delta());
                applier.apply(v.state(), v.delta(), &store);
                applier.list.consumed();
            }
            grouped.prepare(v.state(), v.delta());
            grouped_patches.prepare(v.state(), v.delta());
            if count > 1 && index == 0 {
                grouped_patches.apply(v.state(), v.delta(), &store);
                grouped_patches.list.consumed();
            }
        }
        grouped.apply(v.state(), v.delta(), &store);
        grouped_patches.apply(v.state(), v.delta(), &store);
        let mut fresh = applier_for(&v);
        fresh.prepare(v.state(), v.delta());
        fresh.apply(v.state(), v.delta(), &store);
        for (path, applier) in [
            ("fresh", &fresh),
            ("scan", &scanned),
            ("grouped", &grouped),
            ("grouped patches", &grouped_patches),
            ("indexed", &indexed),
        ] {
            if let Some(expected) = expected {
                let textures: Vec<_> = applier.list.draws.iter().map(|draw| draw.texture).collect();
                assert_eq!(textures, expected[count - 1], "{name}: {path} seq {count}");
            }
            assert_eq!(
                applier.list.draws, fresh.list.draws,
                "{name}: {path} seq {count} draws"
            );
            assert_eq!(
                applier.paint_digest(),
                fresh.paint_digest(),
                "{name}: {path} seq {count} paint"
            );
        }
    }
}

#[derive(Clone, Copy, PartialEq)]
enum TextureEntry {
    Image,
    FreedImage,
    Canvas(Option<usize>),
    Proxy(usize),
}

const TEXTURE_IDS: [Id; 3] = [10, 11, 12];

impl TextureEntry {
    fn wire(self, slot: usize, version: u64) -> Value {
        let id = TEXTURE_IDS[slot];
        match self {
            Self::Image | Self::FreedImage => {
                let mut entry = image(id, Hash([version as u8; 32]), self == Self::FreedImage);
                entry["version"] = json!(version);
                entry
            }
            Self::Canvas(diffuse) => canvas_texture(id, diffuse.map(|d| TEXTURE_IDS[d]), version),
            Self::Proxy(target) => proxy(id, TEXTURE_IDS[target], version),
        }
    }
}

fn choose(seed: &mut u64, len: usize) -> usize {
    // xorshift64*, with a nonzero seed.
    *seed ^= *seed >> 12;
    *seed ^= *seed << 25;
    *seed ^= *seed >> 27;
    (seed.wrapping_mul(0x2545_f491_4f6c_dd1d) % len as u64) as usize
}

#[test]
fn randomized_texture_edits_match_fresh_at_every_transaction() {
    use TextureEntry::{Canvas, FreedImage, Image, Proxy};

    for seed in 1..=96 {
        let mut rng = seed;
        let item_count = 1 + choose(&mut rng, 3);
        let rects: Vec<_> = (0..item_count)
            .map(|_| TEXTURE_IDS[choose(&mut rng, TEXTURE_IDS.len())])
            .collect();
        let mut entries = [Image; TEXTURE_IDS.len()];
        let mut txs = vec![texture_tx(
            1,
            &rects,
            entries
                .iter()
                .enumerate()
                .map(|(i, e)| e.wire(i, 1))
                .collect(),
            true,
        )];
        for seq in 2..=10 {
            let mut edits = Vec::new();
            for (slot, &entry) in entries.iter().enumerate() {
                if entry == FreedImage {
                    continue;
                }
                let mut choices = vec![Image, Canvas(None)];
                if seq >= 4 && entry == Image {
                    choices.push(FreedImage);
                }
                // Point at earlier slots to avoid cycles. A proxy can target a canvas but
                // cannot target another proxy. A canvas diffuse cannot target a canvas.
                for (target, earlier) in entries[..slot].iter().enumerate() {
                    if !matches!(earlier, Proxy(_)) {
                        choices.push(Proxy(target));
                    }
                    if !matches!(earlier, Canvas(_)) {
                        choices.push(Canvas(Some(target)));
                    }
                }
                let used_as_target = entries.contains(&Proxy(slot));
                let used_as_diffuse = entries.contains(&Canvas(Some(slot)));
                edits.extend(choices.into_iter().filter_map(|choice| {
                    if (used_as_target && matches!(choice, Proxy(_)))
                        || (used_as_diffuse && matches!(choice, Canvas(_)))
                    {
                        return None;
                    }
                    (choice != entry || choice == Image).then_some((slot, choice))
                }));
            }
            let mut upserts = Vec::new();
            if !edits.is_empty() {
                let (slot, choice) = edits[choose(&mut rng, edits.len())];
                entries[slot] = choice;
                upserts.push(choice.wire(slot, seq));
            }
            txs.push(texture_tx(seq, &[], upserts, true));
        }
        compare_texture_replays(&format!("seed {seed}"), &txs, None);
    }
}

#[test]
fn merge_is_the_ascending_union() {
    let mut a = TxDelta {
        seq: 4,
        items_upserted: vec![1, 3, 5],
        items_removed: vec![2],
        items_commands: vec![3],
        ..TxDelta::default()
    };
    let b = TxDelta {
        seq: 5,
        items_upserted: vec![2, 3, 6],
        items_removed: vec![5],
        items_commands: vec![6],
        defaults_changed: true,
        ..TxDelta::default()
    };
    a.merge(&b);
    assert_eq!(a.seq, 5);
    assert_eq!(a.items_upserted, vec![1, 2, 3, 5, 6]);
    assert_eq!(a.items_removed, vec![2, 5]);
    assert_eq!(a.items_commands, vec![3, 6]);
    assert!(a.defaults_changed && !a.full);
}
