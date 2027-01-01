use render_stream_core::{
    client::HelloParams,
    meta::{self, DecodeBufs, Decoded, TxMeta},
    rigid3d::Color,
    state::Command,
    validate::{Accepted, Options, Validator},
    wire,
};
use serde_json::{json, Value};

const REPLAY: &[u8] = include_bytes!("../test/rigid3d/replay.rs24");
const REPLAY_V3: &[u8] = include_bytes!("../test/rigid3d/v3/replay.rs24");
const RECONNECT: &[u8] = include_bytes!("../test/rigid3d/reconnect.rs24");
const YAW: &[u8] = include_bytes!("../test/rigid3d/yaw.rs24");
const HELLO: &str = include_str!("../test/rigid3d/hello.txt");

fn records(data: &[u8]) -> Vec<&[u8]> {
    wire::split_records(data, wire::LATEST)
        .unwrap()
        .iter()
        .map(|span| span.bytes(data))
        .collect()
}

fn opts() -> Options {
    Options::new(wire::LATEST)
}

fn native(session: &[u8]) -> Validator {
    Validator::new_rigid3d(session, 0, opts()).unwrap()
}

fn accept(v: &mut Validator, record: &[u8]) {
    assert!(matches!(
        v.accept(record, 0).unwrap(),
        Accepted::Transaction
    ));
}

fn framed(meta: &[u8], blocks: &[Vec<u8>]) -> Vec<u8> {
    let mut record = vec![0; 4];
    record.extend((meta.len() as u32).to_le_bytes());
    record.extend(meta);
    record.extend((blocks.len() as u32).to_le_bytes());
    for block in blocks {
        record.extend((block.len() as u32).to_le_bytes());
        record.extend(block);
    }
    let size = (record.len() - 4) as u32;
    record[..4].copy_from_slice(&size.to_le_bytes());
    record
}

fn edit(record: &[u8], change: impl FnOnce(&mut Value, &mut Vec<Vec<u8>>)) -> Vec<u8> {
    let meta_end = 8 + wire::le_u32(record, 4) as usize;
    let mut meta: Value = serde_json::from_slice(&record[8..meta_end]).unwrap();
    let mut at = meta_end + 4;
    let mut blocks: Vec<_> = (0..wire::le_u32(record, meta_end))
        .map(|_| {
            let size = wire::le_u32(record, at) as usize;
            at += 4 + size;
            record[at - size..at].to_vec()
        })
        .collect();
    assert_eq!(at, record.len());
    change(&mut meta, &mut blocks);
    framed(meta.to_string().as_bytes(), &blocks)
}

fn without_grant(session: &[u8]) -> Vec<u8> {
    edit(session, |meta, _| {
        meta.as_object_mut().unwrap().shift_remove("rigid3d");
    })
}

fn without_world(record: &[u8]) -> Vec<u8> {
    edit(record, |meta, blocks| {
        meta["blocks"].as_array_mut().unwrap().pop().unwrap();
        blocks.pop().unwrap();
    })
}

fn assert_code<T>(got: Result<T, wire::Error>, expected: &str) {
    let error = got.err().expect("expected rejection");
    assert_eq!(error.code, expected, "{error}");
}

fn hello_facts() -> Value {
    json!({
        "protocol": 24, "receiver": "godot-receiver", "receiverKind": "native",
        "creditStage": "submitted", "creditWindow": 1, "inboundBufferBytes": 16777216,
        "token": null, "manifestSha256": null, "backing": [640, 360], "css": [640, 360],
        "dprMilli": 1000, "textureEncodings": "decoded", "gpuFormats": "none",
        "liveCoding": "", "rigid3d": 1,
    })
}

#[test]
fn hello_exact_bytes_and_incompatible_offers() {
    let facts = hello_facts();
    assert_eq!(
        HelloParams {
            facts: facts.clone()
        }
        .encode()
        .unwrap()
        .as_bytes(),
        HELLO.trim_end().as_bytes()
    );
    for (key, value) in [
        ("rigid3d", json!(true)),
        ("rigid3d", json!("1")),
        ("rigid3d", json!(4)),
        ("receiverKind", json!("gsw-canvas")),
        ("creditStage", json!("applied")),
        ("creditWindow", json!(2)),
        ("itemMeta", json!({"fields":["mouse_filter"]})),
        ("inputEcho", json!(true)),
        ("clientTweens", json!(true)),
        ("clientFlipbooks", json!(true)),
        ("loadingPreviews", json!({"page":16,"region":0})),
        ("liveCoding", json!("zstd")),
        ("gpuFormats", json!("s3tc")),
        ("textureEncodings", json!("block,decoded")),
        ("backing", json!([800, 600])),
        ("css", json!([800, 600])),
        ("dprMilli", json!(2000)),
    ] {
        let mut facts = facts.clone();
        facts[key] = value;
        assert!(HelloParams { facts }.encode().is_err(), "{key}");
    }
    let mut facts = facts;
    facts["token"] = json!("1".repeat(64));
    facts["manifestSha256"] = json!("2".repeat(64));
    let hello: Value = serde_json::from_str(
        &HelloParams {
            facts: facts.clone(),
        }
        .encode()
        .unwrap(),
    )
    .unwrap();
    assert_eq!(hello["token"], facts["token"]);
    assert_eq!(hello["manifest_sha256"], facts["manifestSha256"]);
}

#[test]
fn grant_requires_explicit_native_constructor() {
    let session = records(REPLAY)[0];
    assert_code(Validator::new(session, 0, opts()), "rigid3d-grant");
    assert!(native(session).session().rigid3d);
    let ordinary = without_grant(session);
    assert!(
        !Validator::new(&ordinary, 0, opts())
            .unwrap()
            .session()
            .rigid3d
    );
    assert_code(
        Validator::new_rigid3d(&ordinary, 0, opts()),
        "rigid3d-grant",
    );

    let meta = wire::frame(session, 0).unwrap().meta;
    let duplicate = std::str::from_utf8(meta)
        .unwrap()
        .replace(r#""rigid3d":1"#, r#""rigid3d":1,"rigid3d":1"#);
    let decoded = edit(session, |_, _| {});
    let duplicate = {
        let end = 8 + meta.len();
        let mut bytes = session[..4].to_vec();
        bytes.extend((duplicate.len() as u32).to_le_bytes());
        bytes.extend(duplicate.as_bytes());
        bytes.extend(&decoded[end..]);
        let len = (bytes.len() - 4) as u32;
        bytes[..4].copy_from_slice(&len.to_le_bytes());
        bytes
    };
    assert!(Validator::new_rigid3d(&duplicate, 0, opts()).is_err());

    for (key, value) in [
        ("rigid3d", json!(true)),
        ("rigid3d", json!("1")),
        ("rigid3d", json!(4)),
        ("client_tweens", json!(true)),
        ("input_echo", json!(true)),
        ("loading_previews", json!({"page":16,"region":0})),
        ("client_flipbooks", json!(true)),
    ] {
        let bad = edit(session, |meta, _| {
            let fields = meta.as_object_mut().unwrap();
            let blocks = fields.shift_remove("blocks").unwrap();
            if matches!(key, "input_echo" | "client_tweens") {
                let version = fields.shift_remove("rigid3d").unwrap();
                fields.insert(key.into(), value);
                fields.insert("rigid3d".into(), version);
            } else {
                fields.insert(key.into(), value);
            }
            fields.insert("blocks".into(), blocks);
        });
        assert_code(Validator::new_rigid3d(&bad, 0, opts()), "rigid3d-grant");
    }
    for bad in [
        edit(session, |m, _| m["publication"]["credit_window"] = json!(2)),
        edit(session, |m, _| m["stream"]["transport"] = json!("file")),
        edit(session, |m, _| m["stream"]["connection"] = Value::Null),
    ] {
        assert_code(Validator::new_rigid3d(&bad, 0, opts()), "rigid3d-grant");
    }
}

#[test]
fn grant_requires_fixed_presentation_size() {
    let session = records(REPLAY)[0];
    assert_eq!(
        native(session).session().viewport.presentation_size,
        Some([640, 360])
    );

    let resized = edit(session, |meta, blocks| {
        let viewport = &mut meta["viewport"];
        viewport["logical_size"] = json!([800, 600]);
        viewport["presentation_size"] = json!([800, 600]);
        viewport["host_window_size"] = json!([800, 600]);
        let visible_rect = meta["blocks"]
            .as_array()
            .unwrap()
            .iter()
            .position(|descriptor| descriptor["name"] == "host_visible_rect")
            .unwrap();
        blocks[visible_rect] = [0.0_f32, 0.0, 800.0, 600.0]
            .into_iter()
            .flat_map(f32::to_le_bytes)
            .collect();
    });
    assert_code(Validator::new_rigid3d(&resized, 0, opts()), "rigid3d-grant");

    let ordinary = without_grant(&resized);
    let ordinary = Validator::new(&ordinary, 0, opts()).unwrap();
    assert_eq!(
        ordinary.session().viewport.presentation_size,
        Some([800, 600])
    );
}

#[test]
fn grant_requires_opaque_black_clear_color() {
    let session = records(REPLAY)[0];
    assert_eq!(native(session).session().clear_color, [0.0, 0.0, 0.0, 1.0]);

    let with_red = |red: f32| {
        edit(session, |meta, blocks| {
            let clear_color = meta["blocks"]
                .as_array()
                .unwrap()
                .iter()
                .position(|descriptor| descriptor["name"] == "clear_color")
                .unwrap();
            blocks[clear_color][..4].copy_from_slice(&red.to_le_bytes());
        })
    };
    let colored = with_red(1.0);
    let nonfinite = with_red(f32::NAN);
    for changed in [&colored, &nonfinite] {
        assert_code(Validator::new_rigid3d(changed, 0, opts()), "rigid3d-grant");
    }

    let ordinary = Validator::new(&without_grant(&colored), 0, opts()).unwrap();
    assert_eq!(ordinary.session().clear_color, [1.0, 0.0, 0.0, 1.0]);
}

fn with_viewport(session: &[u8], field: &str, value: Value) -> Vec<u8> {
    edit(session, |meta, _| meta["viewport"][field] = value)
}

fn with_block(session: &[u8], name: &str, values: &[f32]) -> Vec<u8> {
    edit(session, |meta, blocks| {
        let at = meta["blocks"]
            .as_array()
            .unwrap()
            .iter()
            .position(|descriptor| descriptor["name"] == name)
            .unwrap();
        blocks[at] = values.iter().flat_map(|v| v.to_le_bytes()).collect();
    })
}

/// Each case is a changed session and what a validator without the grant answers for it:
/// accepted (`None`) or a refusal code. Under the grant, every case is refused by `field`.
fn assert_window_refused(field: &str, cases: &[(Vec<u8>, Option<&str>)]) {
    for (i, (changed, ordinary)) in cases.iter().enumerate() {
        let got = Validator::new(&without_grant(changed), 0, opts());
        assert_eq!(got.err().map(|e| e.code), *ordinary, "{field} case {i}");
    }
    for (i, (changed, _)) in cases.iter().enumerate() {
        let error = Validator::new_rigid3d(changed, 0, opts())
            .err()
            .unwrap_or_else(|| panic!("{field} case {i} accepted"));
        assert_eq!(error.code, "rigid3d-grant", "{field} case {i}: {error}");
        assert!(error.detail.contains(field), "{field} case {i}: {error}");
    }
}

#[test]
fn grant_names_a_changed_presentation_size() {
    let session = records(REPLAY)[0];
    let changed = with_viewport(session, "presentation_size", json!([641, 360]));
    assert_window_refused("presentation_size", &[(changed, Some("viewport-entry"))]);
}

#[test]
fn grant_requires_fixed_logical_size() {
    let session = records(REPLAY)[0];
    let changed = with_viewport(session, "logical_size", json!([800, 600]));
    assert_window_refused("logical_size", &[(changed, Some("viewport-entry"))]);
}

#[test]
fn grant_requires_fixed_host_window_size() {
    let session = records(REPLAY)[0];
    let changed = with_viewport(session, "host_window_size", json!([800, 600]));
    assert_window_refused("host_window_size", &[(changed, Some("viewport-entry"))]);
}

#[test]
fn grant_requires_disabled_stretch() {
    let session = records(REPLAY)[0];
    let cases = ["canvas_items", "viewport"].map(|mode| {
        let changed = edit(session, |meta, _| {
            meta["viewport"]["stretch"]["mode"] = json!(mode);
        });
        (changed, None)
    });
    assert_window_refused("stretch", &cases);
}

#[test]
fn grant_requires_unit_content_scale() {
    let session = records(REPLAY)[0];
    let cases =
        [2.0, f32::NAN].map(|scale| (with_block(session, "content_scale_factor", &[scale]), None));
    assert_window_refused("content_scale_factor", &cases);
}

#[test]
fn grant_requires_the_full_visible_rect() {
    let session = records(REPLAY)[0];
    let cases = [
        ([1.0, 0.0, 640.0, 360.0], None),
        ([0.0, 1.0, 640.0, 360.0], None),
        ([f32::NAN, 0.0, 640.0, 360.0], None),
        ([0.0, 0.0, 641.0, 360.0], Some("viewport-entry")),
    ]
    .map(|(rect, ordinary)| (with_block(session, "host_visible_rect", &rect), ordinary));
    assert_window_refused("host_visible_rect", &cases);
}

fn assert_identity_required(name: &str) {
    let session = records(REPLAY)[0];
    let cases = [
        [1.0, 0.0, 0.0, 1.0, 1.0, 0.0],
        [2.0, 0.0, 0.0, 2.0, 0.0, 0.0],
        [1.0, 0.0, 0.0, 1.0, 0.0, f32::NAN],
    ]
    .map(|xform| (with_block(session, name, &xform), None));
    assert_window_refused(name, &cases);
}

#[test]
fn grant_requires_identity_root_canvas_transform() {
    assert_identity_required("root_canvas_xform");
}

#[test]
fn grant_requires_identity_host_final_transform() {
    assert_identity_required("host_final_xform");
}

#[test]
fn grant_accepts_the_session_a_real_host_sends() {
    let session = records(REPLAY)[0];
    let real = edit(session, |meta, _| {
        meta["viewport"]["stretch"]["aspect"] = json!("keep");
        meta["viewport"]["root_size_policy"] = json!("presentation");
    });
    let validator = native(&real);
    let viewport = &validator.session().viewport;
    assert_eq!(viewport.stretch.aspect, "keep");
    assert_eq!(viewport.root_size_policy, "presentation");
}

/// Every change to the window or the clear color that the tests above refuse under the version 1
/// grant is refused under the version 3 grant too. The unchanged session is a valid grant, so
/// each refusal is the change's own.
#[test]
fn version_3_grant_requires_the_same_window() {
    let session = records(REPLAY_V3)[0];
    let grant = |session: &[u8]| Validator::new_rigid3d_browser(session, 0, opts());
    let valid = grant(session).unwrap();
    assert!(valid.session().rigid3d && valid.session().rigid3d_missing.is_some());
    let real = edit(session, |meta, _| {
        meta["viewport"]["stretch"]["aspect"] = json!("keep");
        meta["viewport"]["root_size_policy"] = json!("presentation");
    });
    grant(&real).unwrap();

    let resized = edit(session, |meta, _| {
        for field in ["logical_size", "presentation_size", "host_window_size"] {
            meta["viewport"][field] = json!([800, 600]);
        }
    });
    let resized = with_block(&resized, "host_visible_rect", &[0.0, 0.0, 800.0, 600.0]);
    let mut cases = vec![("presentation_size", resized)];
    for (field, size) in [
        ("presentation_size", [641, 360]),
        ("logical_size", [800, 600]),
        ("host_window_size", [800, 600]),
    ] {
        cases.push((field, with_viewport(session, field, json!(size))));
    }
    for mode in ["canvas_items", "viewport"] {
        let changed = edit(session, |meta, _| {
            meta["viewport"]["stretch"]["mode"] = json!(mode);
        });
        cases.push(("stretch", changed));
    }
    for scale in [2.0, f32::NAN] {
        let changed = with_block(session, "content_scale_factor", &[scale]);
        cases.push(("content_scale_factor", changed));
    }
    for rect in [
        [1.0, 0.0, 640.0, 360.0],
        [0.0, 1.0, 640.0, 360.0],
        [f32::NAN, 0.0, 640.0, 360.0],
        [0.0, 0.0, 641.0, 360.0],
    ] {
        let changed = with_block(session, "host_visible_rect", &rect);
        cases.push(("host_visible_rect", changed));
    }
    for name in ["root_canvas_xform", "host_final_xform"] {
        for xform in [
            [1.0, 0.0, 0.0, 1.0, 1.0, 0.0],
            [2.0, 0.0, 0.0, 2.0, 0.0, 0.0],
            [1.0, 0.0, 0.0, 1.0, 0.0, f32::NAN],
        ] {
            cases.push((name, with_block(session, name, &xform)));
        }
    }
    for red in [1.0, f32::NAN] {
        let changed = with_block(session, "clear_color", &[red, 0.0, 0.0, 1.0]);
        cases.push(("clear_color", changed));
    }
    for (i, (field, changed)) in cases.iter().enumerate() {
        let error = grant(changed)
            .err()
            .unwrap_or_else(|| panic!("case {i} ({field}) accepted"));
        assert_eq!(error.code, "rigid3d-grant", "case {i} ({field}): {error}");
        assert!(error.detail.contains(field), "case {i} ({field}): {error}");
    }
}

#[test]
fn negotiated_constructor_rejects_valid_unsolicited_item_meta() {
    let [session, full, ..] = records(REPLAY)[..] else {
        panic!("missing replay records")
    };
    let item_meta = framed(
        br#"{"type":"item_meta","form":"full","grant":{"fields":["mouse_filter"],"groups":[],"meta_keys":[]},"strings_from":0,"strings":[],"items":[[1,2]],"blocks":[]}"#,
        &[],
    );

    let mut ordinary = Validator::new(&without_grant(session), 0, opts()).unwrap();
    assert!(matches!(
        ordinary.accept(&item_meta, 0).unwrap(),
        Accepted::ItemMeta
    ));
    accept(&mut ordinary, &without_world(full));
    assert_eq!(ordinary.item_meta().rows.len(), 1);

    let mut negotiated = native(session);
    assert_code(negotiated.accept(&item_meta, 0), "item-meta-unexpected");
    assert!(negotiated.item_meta_pending().is_none());
    assert!(negotiated.rigid3d_world().is_none());
    assert_eq!(negotiated.state().seq, 0);
    accept(&mut negotiated, full);
}

#[test]
fn full_camera_patch_removal_yaw_and_reconnect() {
    let r = records(REPLAY);
    let mut v = native(r[0]);
    assert!(v.rigid3d_world().is_none());
    let green = [0.0, 1.0, 0.0, 1.0];
    let yellow = [1.0, 1.0, 0.0, 1.0];
    let white = [1.0; 4];
    for (i, (&record, (camera_x, colors, hud))) in r[1..]
        .iter()
        .zip([
            (0.0, &[Color::Red, Color::Blue][..], green),
            (0.0, &[Color::Red, Color::Blue][..], yellow),
            (0.5, &[Color::Red, Color::Blue][..], yellow),
            (0.5, &[Color::Blue][..], white),
        ])
        .enumerate()
    {
        accept(&mut v, record);
        assert_eq!(v.state().seq, i as i64 + 1);
        let world = v.rigid3d_world().unwrap();
        assert_eq!(world.camera.origin, [camera_x, 0.0, 0.0]);
        assert_eq!(
            world.meshes.iter().map(|m| m.color).collect::<Vec<_>>(),
            colors
        );
        let [Command::Rect { rect, color, .. }] = v.state().items[&1].commands.list.as_slice()
        else {
            panic!("expected one HUD rectangle");
        };
        assert_eq!(*rect, [308.0, 148.0, 24.0, 12.0]);
        assert_eq!(*color, hud);
    }

    let reconnect = records(RECONNECT);
    let mut fresh = native(reconnect[0]);
    assert_ne!(
        fresh.session().stream.stream_id,
        v.session().stream.stream_id
    );
    assert!(fresh.rigid3d_world().is_none());
    accept(&mut fresh, reconnect[1]);
    assert_eq!(fresh.state().seq, 1);
    assert_eq!(fresh.rigid3d_world(), v.rigid3d_world());

    let yaw = records(YAW);
    let mut v = native(yaw[0]);
    accept(&mut v, yaw[1]);
    let camera = &v.rigid3d_world().unwrap().camera;
    assert_eq!(camera.origin, [0.0; 3]);
    assert!((camera.basis[0][2] - 0.17364818).abs() < 1e-7);
    assert!((camera.basis[2][0] + 0.17364818).abs() < 1e-7);
}

fn assert_decode(record: &[u8], code: Option<&str>) {
    for fast in [false, true] {
        let mut bufs = DecodeBufs::default();
        let mut tx = TxMeta::default();
        let decoded = meta::decode_record_with(record, 0, wire::LATEST, &mut bufs, &mut tx, fast);
        match code {
            Some(code) => assert_code(decoded, code),
            None => assert!(matches!(decoded.unwrap(), Decoded::Transaction)),
        }
    }
}

#[test]
fn descriptor_and_world_rejection_boundaries() {
    let full = records(REPLAY)[1];
    assert_decode(full, None);
    let with_viewports = edit(full, |meta, blocks| {
        let descriptors = meta["blocks"].as_array_mut().unwrap();
        let at = descriptors.len() - 1;
        descriptors.insert(at, json!({"name":"viewport_f32","type":"f32","count":0}));
        blocks.insert(at, Vec::new());
    });
    assert_decode(&with_viewports, None);

    let empty = edit(full, |meta, blocks| {
        meta["blocks"][9]["count"] = json!(61);
        let world = blocks.last_mut().unwrap();
        world.truncate(61);
        world[60] = 0;
    });
    assert_decode(&empty, None);
    let mut v = native(records(REPLAY)[0]);
    accept(&mut v, &empty);
    assert!(v.rigid3d_world().unwrap().meshes.is_empty());

    for count in [0, 62, 266, 268, 4097, 9007199254740991u64] {
        let bad = edit(full, |meta, _| meta["blocks"][9]["count"] = json!(count));
        assert_decode(&bad, Some("rigid3d-count"));
    }
    let bad_type = edit(full, |meta, _| meta["blocks"][9]["type"] = json!("f32"));
    assert_decode(&bad_type, Some("meta-schema"));
    let duplicate = edit(full, |meta, blocks| {
        let descriptors = meta["blocks"].as_array_mut().unwrap();
        descriptors.push(descriptors.last().unwrap().clone());
        blocks.push(blocks.last().unwrap().clone());
    });
    assert_decode(&duplicate, Some("meta-schema"));
    let misplaced = edit(full, |meta, blocks| {
        meta["blocks"].as_array_mut().unwrap().swap(8, 9);
        blocks.swap(8, 9);
    });
    assert_decode(&misplaced, Some("meta-schema"));
    let trailing = edit(full, |_, blocks| blocks.last_mut().unwrap().push(0));
    assert_decode(&trailing, Some("block-length"));

    for (at, value) in [
        (0, f32::NAN),
        (36, f32::INFINITY),
        (36, 32.01),
        (0, -1.0),
        (4, 0.001),
        (0, 1.001),
        (48, 89.0),
        (52, 0.11),
        (56, 21.0),
        (61, f32::NAN),
        (61 + 36, -32.01),
        (61 + 48, -0.1),
        (61 + 56, 0.5),
    ] {
        let invalid = edit(full, |_, blocks| {
            blocks.last_mut().unwrap()[at..at + 4].copy_from_slice(&value.to_le_bytes());
        });
        assert_decode(&invalid, Some("rigid3d-world"));
    }

    for (at, value) in [
        (60, 1),
        (60, 3),
        (60, 255),
        (61 + 96, 4),
        (61 + 97, 2),
        (61 + 102, 0),
    ] {
        let invalid = edit(full, |_, blocks| blocks.last_mut().unwrap()[at] = value);
        assert_decode(&invalid, Some("rigid3d-world"));
    }
}

/// Rewrites the first mesh of a world block as the symmetric quad with these half sizes.
fn with_half_sizes(record: &[u8], a: f32, b: f32) -> Vec<u8> {
    edit(record, |_, blocks| {
        let vertices = [[-a, b, 0.0], [a, b, 0.0], [a, -b, 0.0], [-a, -b, 0.0]];
        let world = blocks.last_mut().unwrap();
        // The camera takes 61 bytes, and the mesh's twelve pose values precede its vertices.
        for (i, value) in vertices.iter().flatten().enumerate() {
            let at = 61 + 4 * (12 + i);
            world[at..at + 4].copy_from_slice(&value.to_le_bytes());
        }
    })
}

#[test]
fn quad_half_sizes_stay_in_bounds() {
    let r = records(REPLAY);
    let below = f32::from_bits(0.125f32.to_bits() - 1);
    let above = f32::from_bits(4f32.to_bits() + 1);
    for (value, accepted) in [
        (below, false),
        (-0.5, false),
        (above, false),
        (0.125, true),
        (4.0, true),
    ] {
        for (a, b) in [(value, 0.5), (0.5, value)] {
            let quad = with_half_sizes(r[1], a, b);
            let mut v = native(r[0]);
            let got = v.accept(&quad, 0);
            assert_eq!(got.is_ok(), accepted, "half sizes {a} and {b}");
            if accepted {
                let vertices = v.rigid3d_world().unwrap().meshes[0].vertices;
                assert_eq!(vertices[1], [a, b, 0.0]);
            } else {
                assert_code(got, "rigid3d-world");
            }
        }
    }
}

/// Both meta decoders and a fresh validator give this picture the same answer.
fn assert_picture(session: &[u8], record: &[u8], code: Option<&str>) {
    assert_decode(record, code);
    let mut v = native(session);
    match code {
        Some(code) => assert_code(v.accept(record, 0), code),
        None => accept(&mut v, record),
    }
}

/// The wire bounds a world at two meshes, also when the length and the count agree on more.
#[test]
fn world_holds_at_most_two_meshes() {
    let r = records(REPLAY);
    // The replay's picture has two meshes of 103 bytes after its 61 camera bytes.
    let mut v = native(r[0]);
    accept(&mut v, r[1]);
    assert_eq!(v.rigid3d_world().unwrap().meshes.len(), 2);
    assert_picture(r[0], r[1], None);
    let three = edit(r[1], |meta, blocks| {
        let world = blocks.last_mut().unwrap();
        world.extend_from_within(61..61 + 103);
        world[60] = 3;
        assert_eq!(world.len(), 61 + 3 * 103);
        meta["blocks"][9]["count"] = json!(world.len());
    });
    assert_picture(r[0], &three, Some("rigid3d-count"));
}

/// Rewrites the basis at this byte of the world block as axis-aligned rows of these lengths.
fn with_row_lengths(record: &[u8], start: usize, lengths: [f32; 3]) -> Vec<u8> {
    edit(record, |_, blocks| {
        let world = blocks.last_mut().unwrap();
        for (row, length) in lengths.into_iter().enumerate() {
            for column in 0..3 {
                let value = if row == column { length } else { 0.0 };
                let at = start + 4 * (3 * row + column);
                world[at..at + 4].copy_from_slice(&value.to_le_bytes());
            }
        }
    })
}

/// A rigid basis has unit rows. Reciprocal row lengths keep the rows orthogonal and the
/// determinant at 1, so no other pose rule can refuse these.
#[test]
fn basis_rows_have_unit_length() {
    let r = records(REPLAY);
    // The tolerance of 0.0001 applies to a row's squared length.
    let stretched = |excess: f64| {
        let long = (1.0 + excess).sqrt() as f32;
        [long, long.recip(), 1.0]
    };
    // The camera's basis starts the block; the first mesh's follows the 61 camera bytes.
    for start in [0, 61] {
        for (lengths, code) in [
            ([2.0, 0.5, 1.0], Some("rigid3d-world")),
            (stretched(0.00011), Some("rigid3d-world")),
            (stretched(0.00009), None),
        ] {
            assert_picture(r[0], &with_row_lengths(r[1], start, lengths), code);
        }
    }
}

#[test]
fn rejected_pictures_do_not_replace_world_or_hud() {
    let r = records(REPLAY);
    let mut ordinary = Validator::new(&without_grant(r[0]), 0, opts()).unwrap();
    assert_code(ordinary.accept(r[1], 0), "rigid3d-transaction");
    let mut v = native(r[0]);
    assert_code(v.accept(&without_world(r[1]), 0), "rigid3d-transaction");
    accept(&mut v, r[1]);
    let world = v.rigid3d_world().unwrap().clone();
    let state = v.state().clone();
    let stale_frame = edit(r[2], |meta, _| meta["frame"] = json!(10));
    let failed_capture = edit(r[2], |meta, _| {
        meta["status"] = json!("capture-failure");
        meta["failures"] = json!([{"reason":"root-query-failed","detail":"fixture"}]);
    });
    let bad_prediction = edit(r[2], |meta, _| {
        meta["predict_check"] = json!("0000000000000000")
    });
    let invalid_canvas = edit(r[2], |meta, _| meta["items"][0]["parent"]["id"] = json!(2));
    let invalid_world = edit(r[2], |_, blocks| blocks.last_mut().unwrap()[60] = 3);
    for (bad, code) in [
        (r[1], "seq-gap"),
        (stale_frame.as_slice(), "frame-order"),
        (failed_capture.as_slice(), "rigid3d-transaction"),
        (bad_prediction.as_slice(), "predict-check"),
        (invalid_canvas.as_slice(), "dangling-parent"),
        (invalid_world.as_slice(), "rigid3d-world"),
    ] {
        assert_code(v.accept(bad, 0), code);
        assert_eq!(v.rigid3d_world(), Some(&world));
        assert_eq!(v.state(), &state);
    }
    accept(&mut v, r[2]);
    assert_eq!(v.rigid3d_world().unwrap().meshes[0].pose.origin[0], 0.75);
}
