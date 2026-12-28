//! rigid3d version 2 payload bodies, names and the refusal of in-stream resources, against the
//! vectors of `test/rigid3d/make_vectors_v2.py`.

use std::collections::HashSet;

use render_stream_core::{
    apply::retention::Retention,
    rigid3d::materials::{MeshRef, TextureRef, World},
    state::Hash,
    validate::{Accepted, Options, Validator},
    wire,
};
use serde_json::Value;

const REPLAY: &[u8] = include_bytes!("../test/rigid3d/v2/replay.rs24");
const RETIRE: &[u8] = include_bytes!("../test/rigid3d/v2/retire.rs24");
const LATE: &[u8] = include_bytes!("../test/rigid3d/v2/late.rs24");
const BOUNDS: &[u8] = include_bytes!("../test/rigid3d/v2/bounds.rs24");
const INLINE: &[u8] = include_bytes!("../test/rigid3d/v2/inline.rs24");
const SHARED: &[u8] = include_bytes!("../test/rigid3d/v2/shared.rs24");
const BODIES: &[u8] = include_bytes!("../test/rigid3d/v2/bodies.bin");
const BODY_LIST: &str = include_str!("../test/rigid3d/v2/bodies.json");
const PLATE: &[u8] = include_bytes!("../test/rigid3d/v2/plate.grg1");
const TEXTURE: &[u8] = include_bytes!("../test/rigid3d/v2/texture.grt1");
const VERSION_1: &[u8] = include_bytes!("../test/rigid3d/replay.rs24");

fn records(data: &[u8]) -> Vec<&[u8]> {
    wire::split_records(data, wire::LATEST)
        .unwrap()
        .iter()
        .map(|span| span.bytes(data))
        .collect()
}

fn native(session: &[u8]) -> Validator {
    Validator::new_rigid3d_materials(session, 0, Options::new(wire::LATEST)).unwrap()
}

fn accept(v: &mut Validator, record: &[u8]) {
    assert!(matches!(
        v.accept(record, 0).unwrap(),
        Accepted::Transaction
    ));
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

fn p() -> Hash {
    wire::sha256(PLATE)
}

fn t() -> Hash {
    wire::sha256(TEXTURE)
}

/// The validator names exactly `held`, and the last picture released exactly `released`.
fn assert_names(v: &Validator, held: &[Hash], released: &[Hash], case: &str) {
    assert_eq!(v.names_len(), held.len(), "{case}");
    for hash in held {
        assert!(v.names_contains(hash), "{case}: {}", hash.to_hex());
        v.check_fetch(hash).unwrap();
    }
    let mut released = released.to_vec();
    released.sort_by_key(|h| h.0);
    assert_eq!(v.released(), released, "{case}");
}

#[test]
fn the_plate_decodes_to_the_scenes_two_panels() {
    let mesh = plate_ref().decode_body(PLATE).unwrap();
    // Left panel x -1.5..0 at z 0, right panel x 0..1.5 at z 0.5, both y -1.5..1.5.
    assert_eq!(
        mesh.positions,
        [
            [-1.5, 1.5, 0.0],
            [0.0, 1.5, 0.0],
            [0.0, -1.5, 0.0],
            [-1.5, -1.5, 0.0],
            [0.0, 1.5, 0.5],
            [1.5, 1.5, 0.5],
            [1.5, -1.5, 0.5],
            [0.0, -1.5, 0.5],
        ]
    );
    // U = (x + 1.5) / 3, V = (1.5 - y) / 3.
    for (position, uv) in mesh.positions.iter().zip(&mesh.uvs) {
        assert_eq!(*uv, [(position[0] + 1.5) / 3.0, (1.5 - position[1]) / 3.0]);
    }
    assert_eq!(mesh.indices, [0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7]);
}

#[test]
fn the_texture_decodes_to_the_scenes_sixteen_blocks() {
    let texture = texture_ref().decode_body(TEXTURE).unwrap();
    assert_eq!(
        (texture.width, texture.height, texture.mipmaps),
        (64, 64, false)
    );
    assert_eq!(texture.format, "RGBA8");
    const HOLE: [u8; 4] = [255, 0, 255, 0];
    let solid = |r, g, b| [r, g, b, 255];
    let rows = [
        [
            solid(255, 128, 0),
            solid(0, 255, 0),
            solid(128, 0, 255),
            solid(255, 255, 0),
        ],
        [
            solid(0, 128, 255),
            solid(255, 0, 128),
            HOLE,
            solid(255, 255, 255),
        ],
        [
            solid(128, 255, 0),
            solid(255, 0, 255),
            solid(0, 255, 128),
            solid(192, 192, 192),
        ],
        [
            HOLE,
            solid(0, 0, 255),
            solid(255, 64, 64),
            solid(64, 64, 255),
        ],
    ];
    for (at, pixel) in texture.data.chunks_exact(4).enumerate() {
        let (x, y) = (at % 64, at / 64);
        assert_eq!(pixel, rows[y / 16][x / 16], "pixel {x},{y}");
    }
    assert_eq!(texture.data.len(), 64 * 64 * 4);
}

fn number(value: &Value) -> u32 {
    value.as_u64().unwrap() as u32
}

fn values(value: &Value) -> Vec<f32> {
    let list = value.as_array().unwrap();
    list.iter().map(|v| v.as_f64().unwrap() as f32).collect()
}

/// What each refusal's detail says, so that a case is refused by its own rule.
fn detail(case: &str) -> String {
    match case {
        "mesh-magic" => "GRG1 magic",
        "mesh-header-cut" => "header is cut short",
        "mesh-2-vertices" => "vertex count 2 is outside",
        "mesh-1025-vertices" => "vertex count 1025 is outside",
        "mesh-0-indices" => "index count 0 is not",
        "mesh-4-indices" => "index count 4 is not",
        "mesh-3075-indices" => "index count 3075 is not",
        "mesh-one-byte-short" => "payload is 87 bytes, 3 vertices and 3 indices take 88",
        "mesh-one-byte-long" => "payload is 89 bytes, 3 vertices and 3 indices take 88",
        "mesh-position-above-4"
        | "mesh-position-below-minus-4"
        | "mesh-position-nan"
        | "mesh-position-infinite" => "position of vertex 2",
        "mesh-uv-above-1" | "mesh-uv-below-0" | "mesh-uv-nan" => "UV of vertex 2",
        "mesh-index-equals-count" => "index 4 is 3, not below the vertex count 3",
        "mesh-index-largest-u32" => "index 2 is 4294967295, not below",
        "mesh-wrong-bytes" => {
            return format!("disagrees with the named hash {}", p().to_hex());
        }
        "mesh-wrong-length" => "payload is 88 bytes, the world entry names 224",
        "texture-narrower" => "RGBA8 32x64",
        "texture-shorter" => "RGBA8 64x32",
        "texture-sides-swapped" => "RGBA8 2x1 mipmaps=false, the world entry names RGBA8 1x2",
        "texture-rgb8" => "payload is RGB8 64x64",
        "texture-mipmaps" => "mipmaps=true",
        "texture-is-a-mesh" => "GRT1 magic",
        "texture-data-short" => "expected 16384",
        "texture-wrong-bytes" => {
            return format!("disagrees with the named hash {}", t().to_hex());
        }
        "texture-wrong-length" => "the world entry names 16496",
        _ => panic!("no expected detail for {case}"),
    }
    .to_string()
}

#[test]
fn every_body_case_is_checked_against_its_world_entry() {
    let list: Vec<Value> = serde_json::from_str(BODY_LIST).unwrap();
    let mut rest = BODIES;
    let (mut accepted, mut refused) = (0, 0);
    for case in &list {
        let (body, tail) = rest[4..].split_at(wire::le_u32(rest, 0) as usize);
        rest = tail;
        let name = case["name"].as_str().unwrap();
        let entry = &case["entry"];
        let hash = Hash::from_hex(entry["hash"].as_str().unwrap()).unwrap().0;
        let len = number(&entry["len"]);
        let got = if case["kind"] == "mesh" {
            MeshRef { hash, len }.decode_body(body).map(|mesh| {
                if let Some(expected) = case.get("positions") {
                    let positions: Vec<_> =
                        expected.as_array().unwrap().iter().map(values).collect();
                    assert_eq!(mesh.positions.as_flattened(), positions.concat(), "{name}");
                    let uvs: Vec<_> = case["uvs"].as_array().unwrap().iter().map(values).collect();
                    assert_eq!(mesh.uvs.as_flattened(), uvs.concat(), "{name}");
                    assert_eq!(values(&case["indices"]), [0.0, 1.0, 2.0], "{name}");
                    assert_eq!(mesh.indices, [0, 1, 2], "{name}");
                }
                if let Some(count) = case.get("vertex_count") {
                    assert_eq!(mesh.positions.len() as u32, number(count), "{name}");
                    assert_eq!(mesh.uvs.len() as u32, number(count), "{name}");
                    assert_eq!(mesh.indices.len() as u32, number(&case["index_count"]));
                    assert_eq!(
                        mesh.positions.last().unwrap()[..],
                        values(&case["last_position"])
                    );
                    assert_eq!(mesh.uvs.last().unwrap()[..], values(&case["last_uv"]));
                    assert_eq!(*mesh.indices.last().unwrap(), number(&case["last_index"]));
                }
            })
        } else {
            let entry = TextureRef {
                hash,
                len,
                width: number(&entry["width"]) as u16,
                height: number(&entry["height"]) as u16,
            };
            entry.decode_body(body).map(|texture| {
                assert_eq!(texture.width, i64::from(entry.width), "{name}");
                assert_eq!(texture.height, i64::from(entry.height), "{name}");
                if let Some(pixels) = case.get("pixels") {
                    let data: Vec<f32> = texture.data.iter().map(|&b| f32::from(b)).collect();
                    assert_eq!(data, values(pixels), "{name}");
                }
            })
        };
        match (case["code"].as_str(), got) {
            (None, Ok(())) => accepted += 1,
            (Some(code), Err(error)) => {
                assert_eq!(error.code, code, "{name}: {error}");
                assert!(error.detail.contains(&detail(name)), "{name}: {error}");
                refused += 1;
            }
            (code, got) => panic!("{name}: expected {code:?}, got {got:?}"),
        }
    }
    assert!(rest.is_empty());
    assert_eq!((accepted, refused), (5, 29));
}

#[test]
fn no_resource_travels_inside_a_version_2_stream() {
    let inline = records(INLINE);
    let [granted, ordinary, valid, wrong_hash, mesh] = inline[..] else {
        panic!("inline.rs24 holds two sessions and three resource records");
    };
    let replay = records(REPLAY);
    let mut v = native(granted);
    accept(&mut v, replay[1]);
    let world = v.rigid3d_materials_world().unwrap().clone();
    let state = v.state().clone();
    for (record, case) in [(valid, "valid T"), (wrong_hash, "wrong hash"), (mesh, "P")] {
        let error = v.accept(record, 0).unwrap_err();
        assert_eq!(error.code, "rigid3d-resource", "{case}: {error}");
        assert_eq!(v.rigid3d_materials_world(), Some(&world), "{case}");
        assert_eq!(v.state(), &state, "{case}");
        assert_eq!(v.carried_len(), 0, "{case}");
        assert_eq!(v.inline_payload(&t()), None, "{case}");
    }
    // The connection's validator is as it was, and takes the next picture.
    accept(&mut v, replay[2]);

    // The same record under a session with the same resource rules and no grant.
    let mut plain = Validator::new(ordinary, 0, Options::new(wire::LATEST)).unwrap();
    assert_eq!(plain.session().resources.inline_max_bytes, 0);
    assert!(matches!(
        plain.accept(valid, 0).unwrap(),
        Accepted::Resource { hash } if hash == t()
    ));
    assert_eq!(
        plain.accept(wrong_hash, 0).unwrap_err().code,
        "resource-hash"
    );
}

#[test]
fn the_names_are_the_newest_worlds() {
    let replay = records(REPLAY);
    let mut v = native(replay[0]);
    let steps: [(&[Hash], &[Hash]); 5] = [
        (&[p()], &[]),
        (&[p(), t()], &[]),
        (&[p(), t()], &[]),
        (&[p(), t()], &[]),
        (&[p()], &[t()]),
    ];
    for (at, (held, released)) in steps.iter().enumerate() {
        accept(&mut v, replay[at + 1]);
        assert_names(&v, held, released, &format!("replay picture {at}"));
    }

    let retire = records(RETIRE);
    let mut v = native(retire[0]);
    accept(&mut v, retire[1]);
    accept(&mut v, retire[2]);
    assert_names(&v, &[p(), t()], &[], "state 1");
    accept(&mut v, retire[3]);
    assert_names(&v, &[p()], &[t()], "state R");

    let late = records(LATE);
    let mut v = native(late[0]);
    accept(&mut v, late[1]);
    assert_names(&v, &[p(), t()], &[], "late join");

    let bounds = records(BOUNDS);
    let mut v = native(bounds[0]);
    accept(&mut v, bounds[1]);
    let all: Vec<Hash> = v.rigid3d_materials_world().unwrap().hashes().collect();
    assert_eq!(all.len(), 4);
    assert_eq!([all[0], all[2]], [p(), t()]);
    assert_names(&v, &all, &[], "largest");
    accept(&mut v, bounds[2]);
    assert_names(&v, &[], &all, "empty");
}

#[test]
fn a_hash_named_by_2d_and_3d_is_held_until_neither_names_it() {
    let shared = records(SHARED);
    let [session, both, only_2d, neither, back_1, still_neither, again, only_3d, back_2, last] =
        shared[..]
    else {
        panic!("shared.rs24 holds a session and nine transactions");
    };
    let u_hash = wire::sha256(b"second texture");
    let mut v = native(session);
    let refuse = |v: &mut Validator, record: &[u8]| {
        let error = v.accept(record, 0).unwrap_err();
        assert_eq!(error.code, "id-reused", "{error}");
    };
    accept(&mut v, both);
    assert_names(&v, &[p(), t()], &[], "both");
    accept(&mut v, only_2d);
    assert_names(&v, &[p(), t()], &[], "the 2D table only");
    accept(&mut v, neither);
    assert_names(&v, &[p()], &[t()], "neither");

    // Refused after its names were counted: none of them may stay.
    refuse(&mut v, back_1);
    assert_names(&v, &[p()], &[], "refused picture that names T");
    accept(&mut v, still_neither);
    assert_names(&v, &[p()], &[], "after the refusal");

    accept(&mut v, again);
    assert_names(&v, &[p(), t()], &[], "both again");
    accept(&mut v, only_3d);
    assert_names(&v, &[p(), t()], &[], "the world only");

    refuse(&mut v, back_2);
    assert_names(&v, &[p(), t()], &[], "refused picture that drops T");
    assert!(!v.names_contains(&u_hash));
    accept(&mut v, last);
    assert_names(&v, &[p()], &[t()], "neither again");
}

#[test]
fn retention_keeps_what_the_drawn_world_names() {
    let replay = records(REPLAY);
    let mut v = native(replay[0]);
    let mut retention = Retention::default();
    let mut held: HashSet<Hash> = HashSet::new();
    let mut drawn: Option<World> = None;
    for record in &replay[1..5] {
        accept(&mut v, record);
        retention.note(&v);
        drawn = v.rigid3d_materials_world().cloned();
        held.extend(drawn.as_ref().unwrap().hashes());
    }
    assert_eq!(held, HashSet::from([p(), t()]));
    let drawn = drawn.unwrap();
    let sweep = |v: &Validator, r: &mut Retention, held: &mut HashSet<Hash>, shown: &World| {
        r.sweep_with(v, || shown.hashes().collect(), |h| held.remove(h))
    };
    // State 4 is accepted, and state 3, which shows T, is still the drawn picture.
    accept(&mut v, replay[5]);
    retention.note(&v);
    assert_eq!(sweep(&v, &mut retention, &mut held, &drawn), 0);
    assert!(held.contains(&t()));
    let drawn = v.rigid3d_materials_world().unwrap();
    assert_eq!(sweep(&v, &mut retention, &mut held, drawn), 1);
    assert_eq!(held, HashSet::from([p()]));
}

#[test]
fn a_receiver_needs_only_what_it_does_not_hold() {
    let replay = records(REPLAY);
    let mut v = native(replay[0]);
    let mut held = HashSet::new();
    let steps: [(&[MeshRef], &[TextureRef]); 5] = [
        (&[plate_ref()], &[]),
        (&[], &[texture_ref()]),
        (&[], &[]),
        (&[], &[]),
        (&[], &[]),
    ];
    for (at, (meshes, textures)) in steps.iter().enumerate() {
        accept(&mut v, replay[at + 1]);
        let world = v.rigid3d_materials_world().unwrap();
        let needed = world.needed(|h| held.contains(h));
        assert_eq!(needed.meshes, *meshes, "picture {at}");
        assert_eq!(needed.textures, *textures, "picture {at}");
        held.extend(world.hashes());
    }
}

#[test]
fn version_1_names_nothing() {
    let replay = records(VERSION_1);
    let mut v = Validator::new_rigid3d(replay[0], 0, Options::new(wire::LATEST)).unwrap();
    for record in &replay[1..] {
        if v.accept(record, 0).unwrap() == Accepted::Transaction {
            assert_names(&v, &[], &[], "version 1");
        }
    }
}
