//! rigid3d version 2 against the vectors of `test/rigid3d/make_vectors_v2.py`, which writes them
//! without the host encoder.

use render_stream_core::{
    client::HelloParams,
    meta::{self, DecodeBufs, Decoded, TxMeta},
    rigid3d::materials::{Material, MeshRef, TextureRef, World},
    rigid3d::{MissingResources, Pose},
    state::{Command, Hash},
    validate::{Accepted, Options, Validator},
    wire,
};
use serde_json::{json, Value};

const REPLAY: &[u8] = include_bytes!("../test/rigid3d/v2/replay.rs24");
const RETIRE: &[u8] = include_bytes!("../test/rigid3d/v2/retire.rs24");
const LATE: &[u8] = include_bytes!("../test/rigid3d/v2/late.rs24");
const YAW: &[u8] = include_bytes!("../test/rigid3d/v2/yaw.rs24");
const BOUNDS: &[u8] = include_bytes!("../test/rigid3d/v2/bounds.rs24");
const BAD: &[u8] = include_bytes!("../test/rigid3d/v2/bad.rs24");
const BAD_LIST: &str = include_str!("../test/rigid3d/v2/bad.json");
const EXPECTED: &str = include_str!("../test/rigid3d/v2/expected.json");
const HELLO: &str = include_str!("../test/rigid3d/v2/hello.txt");
const V3: &[u8] = include_bytes!("../test/rigid3d/v2/v3-grants.rs24");
const PLATE: &[u8] = include_bytes!("../test/rigid3d/v2/plate.grg1");
const TEXTURE: &[u8] = include_bytes!("../test/rigid3d/v2/texture.grt1");
const VERSION_1: &[u8] = include_bytes!("../test/rigid3d/replay.rs24");

const MAX_PAYLOAD: u32 = 16_777_216;
const THREE_PAYLOADS: [&str; 3] = [
    "render-stream-mesh/1",
    "render-stream-shader/1",
    "render-stream-texture/1",
];
const FOUR_PAYLOADS: [&str; 4] = [
    "render-stream-mesh/1",
    "render-stream-mesh3d/1",
    "render-stream-shader/1",
    "render-stream-texture/1",
];

const RED: [f32; 3] = [1.0, 0.0, 0.0];
const BLUE: [f32; 3] = [0.0, 0.0, 1.0];
const WHITE: [f32; 3] = [1.0, 1.0, 1.0];
const CYAN: [f32; 3] = [0.0, 1.0, 1.0];
const A: [f32; 3] = [0.0, 0.0, -3.0];
const B: [f32; 3] = [2.0, 0.0, -5.0];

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
    Validator::new_rigid3d_materials(session, 0, opts()).unwrap()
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

fn parts(record: &[u8]) -> (Value, Vec<Vec<u8>>) {
    let meta_end = 8 + wire::le_u32(record, 4) as usize;
    let meta: Value = serde_json::from_slice(&record[8..meta_end]).unwrap();
    let mut at = meta_end + 4;
    let blocks = (0..wire::le_u32(record, meta_end))
        .map(|_| {
            let size = wire::le_u32(record, at) as usize;
            at += 4 + size;
            record[at - size..at].to_vec()
        })
        .collect();
    assert_eq!(at, record.len());
    (meta, blocks)
}

fn edit(record: &[u8], change: impl FnOnce(&mut Value, &mut Vec<Vec<u8>>)) -> Vec<u8> {
    let (mut meta, mut blocks) = parts(record);
    change(&mut meta, &mut blocks);
    framed(meta.to_string().as_bytes(), &blocks)
}

fn world_block(record: &[u8]) -> Vec<u8> {
    let (meta, blocks) = parts(record);
    assert_eq!(meta["blocks"].as_array().unwrap().len(), blocks.len());
    assert_eq!(meta["blocks"][blocks.len() - 1]["name"], "rigid3d");
    blocks.last().unwrap().clone()
}

fn assert_refused<T>(got: Result<T, wire::Error>, code: &str, detail: &str, case: &str) {
    let error = got.err().unwrap_or_else(|| panic!("{case}: accepted"));
    assert_eq!(error.code, code, "{case}: {error}");
    assert!(error.detail.contains(detail), "{case}: {error}");
}

fn hud(v: &Validator) -> [f32; 4] {
    let [Command::Rect { rect, color, .. }] = v.state().items[&1].commands.list.as_slice() else {
        panic!("expected one HUD rectangle");
    };
    assert_eq!(*rect, [308.0, 148.0, 24.0, 12.0]);
    *color
}

/// The camera at the origin, yawed about world Y.
fn camera(yaw_degrees: f64) -> Pose {
    let (s, c) = yaw_degrees.to_radians().sin_cos();
    let (s, c) = (s as f32, c as f32);
    Pose {
        basis: [[c, 0.0, s], [0.0, 1.0, 0.0], [-s, 0.0, c]],
        origin: [0.0; 3],
    }
}

fn assert_camera(world: &World, yaw_degrees: f64) {
    assert_eq!(world.camera, camera(yaw_degrees));
    assert_eq!(
        [world.fov_degrees, world.near, world.far],
        [90.0, 0.1, 20.0]
    );
}

fn plate_ref() -> MeshRef {
    MeshRef {
        hash: wire::sha256(PLATE).0,
        len: PLATE.len() as u32,
    }
}

fn texture_ref() -> TextureRef {
    TextureRef {
        hash: wire::sha256(TEXTURE).0,
        len: TEXTURE.len() as u32,
        width: 64,
        height: 64,
    }
}

/// An object as the Scene section states it: origin, whether it shows T, and its color.
type Thing = ([f32; 3], bool, [f32; 3]);

/// The Scene section's state table: the objects in order A then B, and the HUD color.
fn scene(state: &str) -> (Vec<Thing>, [f32; 4]) {
    let (objects, hud): (&[Thing], [f32; 3]) = match state {
        "0" => (&[(A, false, RED), (B, false, BLUE)], [0.0, 1.0, 0.0]),
        "1" => (&[(A, true, WHITE), (B, false, BLUE)], [1.0, 1.0, 0.0]),
        "2" => (&[(A, true, WHITE), (B, true, CYAN)], CYAN),
        "3" => (&[(B, true, CYAN)], WHITE),
        "4" => (&[(B, false, BLUE)], [1.0, 0.0, 1.0]),
        "R" => (
            &[(A, false, RED), (B, false, BLUE)],
            [1.0, 128.0 / 255.0, 0.0],
        ),
        _ => panic!("unknown state {state}"),
    };
    (objects.to_vec(), [hud[0], hud[1], hud[2], 1.0])
}

fn floats(value: &Value) -> Vec<f32> {
    value
        .as_array()
        .unwrap()
        .iter()
        .map(|v| v.as_f64().unwrap() as f32)
        .collect()
}

fn hashes(value: &Value) -> Vec<[u8; 32]> {
    value
        .as_array()
        .unwrap()
        .iter()
        .map(|v| Hash::from_hex(v.as_str().unwrap()).unwrap().0)
        .collect()
}

/// Compare one accepted picture with `expected.json` and with the Scene section.
fn assert_picture(v: &Validator, expected: &Value, state: &str, yaw: f64) {
    assert!(
        v.rigid3d_world().is_none(),
        "version 1 world under version 2"
    );
    let world = v.rigid3d_materials_world().unwrap();
    let (objects, color) = scene(state);
    let textured = objects.iter().any(|(_, textured, _)| *textured);

    assert_eq!(expected["state"], state);
    assert_eq!(expected["camera_yaw"].as_f64(), Some(yaw));
    assert_camera(world, yaw);
    assert_eq!(hud(v), color, "state {state}");
    assert_eq!(floats(&expected["hud"]), color, "state {state}");

    assert_eq!(world.meshes, [plate_ref()]);
    assert_eq!(hashes(&expected["meshes"]), [plate_ref().hash]);
    let textures = if textured {
        vec![texture_ref()]
    } else {
        vec![]
    };
    assert_eq!(world.textures, textures, "state {state}");
    assert_eq!(
        hashes(&expected["textures"]),
        textures.iter().map(|t| t.hash).collect::<Vec<_>>()
    );

    let listed = expected["objects"].as_array().unwrap();
    assert_eq!(world.objects.len(), objects.len(), "state {state}");
    assert_eq!(listed.len(), objects.len(), "state {state}");
    for ((object, listed), (origin, textured, color)) in
        world.objects.iter().zip(listed).zip(objects)
    {
        assert_eq!(
            object.pose,
            Pose {
                basis: camera(0.0).basis,
                origin
            }
        );
        assert_eq!(object.mesh, 0);
        let material = if textured {
            Material::Cutout { color, texture: 0 }
        } else {
            Material::Flat { color }
        };
        assert_eq!(object.material, material, "state {state}");
        assert_eq!(listed["object"], if origin == A { "A" } else { "B" });
        assert_eq!(floats(&listed["origin"]), origin);
        assert_eq!(floats(&listed["color"]), color);
        assert_eq!(listed["texture"].is_null(), !textured);
        if textured {
            let named = Hash::from_hex(listed["texture"].as_str().unwrap()).unwrap();
            assert_eq!(named.0, texture_ref().hash);
        }
    }
}

fn hello_facts() -> Value {
    json!({
        "protocol": 24, "receiver": "godot-receiver", "receiverKind": "native",
        "creditStage": "submitted", "creditWindow": 1, "inboundBufferBytes": 16777216,
        "token": null, "manifestSha256": null, "backing": [640, 360], "css": [640, 360],
        "dprMilli": 1000, "textureEncodings": "decoded", "gpuFormats": "none",
        "liveCoding": "", "rigid3d": 2,
    })
}

#[test]
fn hello_exact_bytes_for_version_2() {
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
        ("rigid3d", json!("2")),
        ("rigid3d", json!(0)),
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
}

#[test]
fn version_3_takes_both_receivers_and_states_the_mode() {
    for kind in ["native", "gsw-canvas", "web-export"] {
        let mut facts = hello_facts();
        facts["receiverKind"] = json!(kind);
        facts["rigid3d"] = json!(3);
        let expected = HELLO
            .trim_end()
            .replace(r#""rigid3d":2"#, r#""rigid3d":3"#)
            .replace("native", kind);
        let got = HelloParams { facts }.encode();
        assert_eq!(got.ok(), (kind != "web-export").then_some(expected), "{kind}");
    }

    let browser = |session: &[u8]| Validator::new_rigid3d_browser(session, 0, opts());
    let grants = records(V3);
    let r = records(REPLAY);
    for (grant, mode) in grants.iter().zip([MissingResources::Omit, MissingResources::Solid]) {
        let mut v = browser(grant).unwrap();
        assert_eq!(v.session().rigid3d_missing, Some(mode));
        for record in &r[1..] {
            accept(&mut v, record);
        }
        assert!(v.rigid3d_materials_world().is_some() && v.rigid3d_payload_limit().is_some());
        for other in [Validator::new, Validator::new_rigid3d, Validator::new_rigid3d_materials] {
            assert_refused(other(grant, 0, opts()), "rigid3d-grant", "", "another offer");
        }
    }
    assert_refused(browser(r[0]), "rigid3d-grant", "another version", "version 2");

    let moved = |meta: &mut Value| {
        let mode = meta.as_object_mut().unwrap().shift_remove("missing_resources");
        meta["missing_resources"] = mode.unwrap(); // after `blocks`
    };
    let cases: [(&str, &str, &dyn Fn(&mut Value)); 7] = [
        ("no mode", "rigid3d-grant", &|m| {
            m.as_object_mut().unwrap().shift_remove("missing_resources");
        }),
        ("unknown mode", "rigid3d-grant", &|m| m["missing_resources"] = json!("black")),
        ("mode type", "rigid3d-grant", &|m| m["missing_resources"] = json!(1)),
        ("mode with version 2", "rigid3d-grant", &|m| m["rigid3d"] = json!(2)),
        ("mode without rigid3d", "meta-schema", &|m| {
            m.as_object_mut().unwrap().shift_remove("rigid3d");
        }),
        ("another place", "meta-schema", &moved),
        ("no bearer auth", "rigid3d-grant", &|m| m["resources"]["auth"] = json!("none")),
    ];
    for (case, code, change) in cases {
        let bad = edit(grants[0], |meta, _| change(meta));
        assert_refused(browser(&bad), code, "", case);
    }
}

#[test]
fn every_picture_matches_the_scene() {
    let expected: Value = serde_json::from_str(EXPECTED).unwrap();
    // The plate is 8 vertices and 12 indices; T is too large to fit in a world block.
    assert_eq!(PLATE.len(), 16 + 20 * 8 + 4 * 12);
    assert!(TEXTURE.len() > 16 * 1024);

    let mut streams = Vec::new();
    for (name, data, states, yaw) in [
        ("replay", REPLAY, &["0", "1", "2", "3", "4"][..], 0.0),
        ("retire", RETIRE, &["0", "1", "R"][..], 0.0),
        ("late", LATE, &["2"][..], 0.0),
        ("yaw", YAW, &["1"][..], 10.0),
    ] {
        let r = records(data);
        let listed = expected[name].as_array().unwrap();
        assert_eq!(r.len(), states.len() + 1, "{name}");
        assert_eq!(listed.len(), states.len(), "{name}");
        let mut v = native(r[0]);
        assert!(v.session().rigid3d && v.session().rigid3d_materials);
        assert!(v.rigid3d_materials_world().is_none());
        assert_eq!(v.session().resources.payloads, FOUR_PAYLOADS);
        assert!(!streams.contains(&v.session().stream.stream_id));
        streams.push(v.session().stream.stream_id.clone());
        for (i, ((&record, &state), listed)) in r[1..].iter().zip(states).zip(listed).enumerate() {
            accept(&mut v, record);
            assert_eq!(v.state().seq, i as i64 + 1);
            assert_picture(&v, listed, state, yaw);
        }
    }
    assert_eq!(expected.as_object().unwrap().len(), streams.len());
}

#[test]
fn largest_and_empty_world_blocks() {
    let r = records(BOUNDS);
    assert_eq!(world_block(r[1]).len(), 467);
    assert_eq!(world_block(r[2]).len(), 63);

    let mut v = native(r[0]);
    accept(&mut v, r[1]);
    let world = v.rigid3d_materials_world().unwrap();
    assert_camera(world, 0.0);
    // The second entry of each table names a payload that no vector carries.
    let second_mesh = MeshRef {
        hash: wire::sha256(b"second mesh").0,
        len: 88,
    };
    let second_texture = TextureRef {
        hash: wire::sha256(b"second texture").0,
        len: 16500,
        width: 64,
        height: 64,
    };
    assert_eq!(world.meshes, [plate_ref(), second_mesh]);
    assert_eq!(world.textures, [texture_ref(), second_texture]);
    let cutout = |color, texture| Material::Cutout { color, texture };
    assert_eq!(
        world
            .objects
            .iter()
            .map(|o| (o.pose.origin, o.mesh, o.material))
            .collect::<Vec<_>>(),
        [
            (A, 0, cutout(WHITE, 0)),
            (B, 1, cutout(CYAN, 1)),
            ([-2.0, 0.0, -5.0], 0, Material::Flat { color: RED }),
            ([0.0, 2.0, -5.0], 1, Material::Flat { color: BLUE }),
        ]
    );
    assert!(world
        .objects
        .iter()
        .all(|o| o.pose.basis == camera(0.0).basis));
    assert_eq!(hud(&v), scene("0").1);

    accept(&mut v, r[2]);
    let world = v.rigid3d_materials_world().unwrap();
    assert_camera(world, 0.0);
    assert!(world.meshes.is_empty() && world.textures.is_empty() && world.objects.is_empty());
    assert_eq!(hud(&v), scene("1").1);
}

#[test]
fn limits_are_inclusive() {
    let r = records(REPLAY);
    // State 1: mesh count at 60, its entry from 61, texture count at 97, its entry from 98.
    let (mesh_len, texture_len, width, height) = (93, 130, 134, 136);
    for side in [1_u16, 256] {
        let changed = edit(r[2], |meta, blocks| {
            meta["seq"] = json!(1);
            meta["encoding"] = json!("full");
            meta["base_seq"] = Value::Null;
            let (first, first_blocks) = parts(r[1]);
            for key in ["canvases", "items", "unsupported"] {
                meta[key] = first[key].clone();
            }
            meta["blocks"] = first["blocks"].clone();
            let mut world = blocks.pop().unwrap();
            *blocks = first_blocks;
            blocks.pop().unwrap();
            for at in [mesh_len, texture_len] {
                world[at..at + 4].copy_from_slice(&MAX_PAYLOAD.to_le_bytes());
            }
            for at in [width, height] {
                world[at..at + 2].copy_from_slice(&side.to_le_bytes());
            }
            meta["blocks"].as_array_mut().unwrap().last_mut().unwrap()["count"] =
                json!(world.len());
            blocks.push(world);
        });
        let mut v = native(r[0]);
        accept(&mut v, &changed);
        let world = v.rigid3d_materials_world().unwrap();
        assert_eq!(world.meshes[0].len, MAX_PAYLOAD);
        assert_eq!(world.textures[0].len, MAX_PAYLOAD);
        assert_eq!(
            [world.textures[0].width, world.textures[0].height],
            [side, side]
        );
    }
}

#[test]
fn neither_end_takes_the_other_version() {
    let v2 = records(REPLAY)[0];
    let v1 = records(VERSION_1)[0];
    let other = "rigid3d grant has another version than the offer";
    assert_refused(
        Validator::new_rigid3d(v2, 0, opts()),
        "rigid3d-grant",
        other,
        "version 2 at a version 1 receiver",
    );
    assert_refused(
        Validator::new_rigid3d_materials(v1, 0, opts()),
        "rigid3d-grant",
        other,
        "version 1 at a version 2 receiver",
    );
    for session in [v1, v2] {
        assert_refused(
            Validator::new(session, 0, opts()),
            "rigid3d-grant",
            "unsolicited rigid3d grant",
            "a receiver that offered nothing",
        );
    }
    let ungranted = edit(v2, |meta, _| {
        meta.as_object_mut().unwrap().shift_remove("rigid3d");
    });
    assert_refused(
        Validator::new_rigid3d_materials(&ungranted, 0, opts()),
        "rigid3d-grant",
        "required rigid3d grant is missing",
        "no grant",
    );
    // Each session is accepted by the receiver that offered its version.
    native(v2);
    Validator::new_rigid3d(v1, 0, opts()).unwrap();
}

/// Sessions without version 2 are held to the checks they had before it: the list is a sorted
/// array of strings, and this decoder does not compare the names.
#[test]
fn other_sessions_keep_their_payload_check() {
    let v1 = records(VERSION_1)[0];
    let ordinary = edit(v1, |meta, _| {
        meta.as_object_mut().unwrap().shift_remove("rigid3d");
    });
    let with_list = |session: &[u8], list: &[&str]| {
        edit(session, |meta, _| {
            meta["resources"]["payloads"] = json!(list);
        })
    };
    let unsorted = [
        "render-stream-texture/1",
        "render-stream-mesh/1",
        "render-stream-shader/1",
    ];
    for list in [&THREE_PAYLOADS[..], &FOUR_PAYLOADS[..]] {
        let session = with_list(v1, list);
        let v = Validator::new_rigid3d(&session, 0, opts()).unwrap();
        assert_eq!(v.session().resources.payloads, list);
        assert!(!v.session().rigid3d_materials);
        let session = with_list(&ordinary, list);
        let v = Validator::new(&session, 0, opts()).unwrap();
        assert_eq!(v.session().resources.payloads, list);
    }
    assert_refused(
        Validator::new_rigid3d(&with_list(v1, &unsorted), 0, opts()),
        "meta-schema",
        "not sorted ascending",
        "version 1",
    );
    assert_refused(
        Validator::new(&with_list(&ordinary, &unsorted), 0, opts()),
        "meta-schema",
        "not sorted ascending",
        "ordinary",
    );
}

/// The rule that each `bad.json` case breaks, as the detail text of its refusal.
const BAD_DETAILS: &[(&str, &str)] = &[
    ("version-3", "invalid or incompatible rigid3d grant"),
    (
        "version-1-at-a-version-2-receiver",
        "another version than the offer",
    ),
    ("payload-missing", "exactly its four resources.payloads"),
    ("payload-extra", "exactly its four resources.payloads"),
    ("payload-doubled", "exactly its four resources.payloads"),
    (
        "payload-out-of-order",
        "\"payloads\" is not sorted ascending",
    ),
    ("inline-delivery", "inline_max_bytes 0 and bearer auth"),
    ("mixed-delivery", "inline_max_bytes 0 and bearer auth"),
    ("directory-fetch", "inline_max_bytes 0 and bearer auth"),
    ("no-bearer-auth", "inline_max_bytes 0 and bearer auth"),
    ("credit-window-2", "a live stream with credit window 1"),
    ("file-stream", "a live stream with credit window 1"),
    ("presentation-800x600", "presentation_size of 640"),
    ("clear-color-red", "opaque black session clear_color"),
    ("block-short", "invalid rigid3d descriptor count"),
    ("block-long", "invalid rigid3d descriptor count"),
    ("block-of-version-1", "invalid rigid3d descriptor count"),
    ("counts-do-not-fill-the-block", "table counts do not match"),
    ("three-meshes", "invalid rigid3d mesh table"),
    ("three-textures", "invalid rigid3d texture table"),
    ("five-objects", "invalid rigid3d object table"),
    ("camera-scaled", "camera pose"),
    ("camera-fov", "camera projection"),
    ("object-scaled", "object pose"),
    ("object-origin-outside", "object pose"),
    ("duplicate-mesh", "duplicate rigid3d mesh entry"),
    ("duplicate-texture", "duplicate rigid3d texture entry"),
    ("unused-mesh", "unused rigid3d table entry"),
    ("unused-texture", "unused rigid3d table entry"),
    ("mesh-order", "mesh index is out of range or order"),
    ("texture-order", "texture index is out of range or order"),
    ("mesh-index-range", "mesh index is out of range or order"),
    ("material-kind-0", "invalid rigid3d material kind"),
    ("material-kind-3", "invalid rigid3d material kind"),
    ("color-above-1", "color is outside 0..1"),
    ("color-negative", "color is outside 0..1"),
    ("color-nan", "color is outside 0..1"),
    ("flat-with-texture", "flat rigid3d material names a texture"),
    (
        "cutout-without-texture",
        "texture index is out of range or order",
    ),
    (
        "texture-index-range",
        "texture index is out of range or order",
    ),
    ("texture-width-0", "texture side is outside 1..256"),
    ("texture-width-257", "texture side is outside 1..256"),
    ("texture-height-0", "texture side is outside 1..256"),
    ("texture-height-257", "texture side is outside 1..256"),
    ("mesh-over-max-payload", "exceeds max_payload_bytes"),
    ("texture-over-max-payload", "exceeds max_payload_bytes"),
    ("world-missing", "missing its rigid3d block"),
    ("capture-failure", "rigid3d capture failed"),
];

/// Refusals the record decoder makes by itself, on both of its paths.
fn assert_decode_refused(record: &[u8], code: &str, detail: &str, case: &str) {
    for fast in [false, true] {
        let mut bufs = DecodeBufs::default();
        let mut tx = TxMeta::default();
        tx.expect_rigid3d_materials(true);
        let decoded = meta::decode_record_with(record, 0, wire::LATEST, &mut bufs, &mut tx, fast);
        assert!(!matches!(decoded, Ok(Decoded::Session(..))), "{case}");
        assert_refused(decoded, code, detail, case);
    }
}

#[test]
fn every_bad_record_is_refused_for_its_rule() {
    let list: Value = serde_json::from_str(BAD_LIST).unwrap();
    let list = list.as_array().unwrap();
    let bad = records(BAD);
    let good = records(REPLAY);
    assert_eq!(bad.len(), list.len());
    assert_eq!(
        list.iter()
            .map(|case| case["name"].as_str().unwrap())
            .collect::<Vec<_>>(),
        BAD_DETAILS
            .iter()
            .map(|(name, _)| *name)
            .collect::<Vec<_>>()
    );

    for ((case, &record), &(name, detail)) in list.iter().zip(&bad).zip(BAD_DETAILS) {
        let code = case["code"].as_str().unwrap();
        match case["kind"].as_str().unwrap() {
            "session" => {
                assert_refused(
                    Validator::new_rigid3d_materials(record, 0, opts()),
                    code,
                    detail,
                    name,
                );
                // Its detail names more than the version, so show that only the version differs.
                if name == "version-3" {
                    native(&edit(record, |meta, _| meta["rigid3d"] = json!(2)));
                }
            }
            "transaction" => {
                let mut v = native(good[0]);
                assert_refused(v.accept(record, 0), code, detail, name);
                assert!(v.rigid3d_materials_world().is_none(), "{name}");
                assert_eq!(v.state().seq, 0, "{name}");
                accept(&mut v, good[1]);
                if code != "rigid3d-transaction" && !name.ends_with("over-max-payload") {
                    assert_decode_refused(record, code, detail, name);
                }
                // The capture failure case carries a legal world: only its status refuses it.
                if name == "capture-failure" {
                    let ok = edit(record, |meta, _| {
                        meta["status"] = json!("ok");
                        meta["failures"] = json!([]);
                    });
                    accept(&mut native(good[0]), &ok);
                }
            }
            kind => panic!("{name}: unknown kind {kind}"),
        }
    }
}

#[test]
fn a_world_texture_needs_rgba8_among_the_permitted_formats() {
    let r = records(REPLAY);
    let without = edit(r[0], |meta, _| {
        let formats = meta["resources"]["permitted_formats"]
            .as_array_mut()
            .unwrap();
        formats.retain(|f| f != "RGBA8");
    });
    let mut v = native(&without);
    // State 0 names no texture.
    accept(&mut v, r[1]);
    let world = v.rigid3d_materials_world().unwrap().clone();
    assert!(world.textures.is_empty());
    let state = v.state().clone();
    assert_refused(
        v.accept(r[2], 0),
        "rigid3d-world",
        "the world names a texture and permitted_formats has no RGBA8",
        "a session without RGBA8",
    );
    assert_eq!(v.rigid3d_materials_world(), Some(&world));
    assert_eq!(v.state(), &state);
    let mut v = native(r[0]);
    accept(&mut v, r[1]);
    accept(&mut v, r[2]);
    assert_eq!(
        v.rigid3d_materials_world().unwrap().textures,
        [texture_ref()]
    );
}

#[test]
fn a_rejected_picture_keeps_the_world_and_hud() {
    let r = records(REPLAY);
    let mut v = native(r[0]);
    accept(&mut v, r[1]);
    let world = v.rigid3d_materials_world().unwrap().clone();
    let state = v.state().clone();
    // The first object's material kind: 63 bytes of camera and counts, one mesh, then 49.
    let kind = edit(r[2], |_, blocks| {
        let block = blocks.last_mut().unwrap();
        let at = block.len() - 2 * 63 + 49;
        block[at] = 3;
    });
    let over = edit(r[2], |_, blocks| {
        blocks.last_mut().unwrap()[93..97].copy_from_slice(&(MAX_PAYLOAD + 1).to_le_bytes());
    });
    for (bad, detail) in [
        (&kind, "invalid rigid3d material kind"),
        (&over, "exceeds max_payload_bytes"),
    ] {
        assert_refused(v.accept(bad, 0), "rigid3d-world", detail, detail);
        assert_eq!(v.rigid3d_materials_world(), Some(&world));
        assert_eq!(v.state(), &state);
    }
    accept(&mut v, r[2]);
    assert_eq!(
        v.rigid3d_materials_world().unwrap().textures,
        [texture_ref()]
    );
}
