//! rigid3d version 4 against the vectors of `test/rigid3d/make_vectors_v4.py`, which writes them
//! without the host encoder.

use render_stream_core::{
    payload,
    rigid3d::scene::{Material, Sampling, Transparency, World},
    state::Hash,
    validate::{Accepted, Options, Validator},
    wire,
};

const REPLAY: &[u8] = include_bytes!("../test/rigid3d/v4/replay.rs24");
const BLOCK: &[u8] = include_bytes!("../test/rigid3d/v4/block.grg2");
const TEXTURE: &[u8] = include_bytes!("../test/rigid3d/v3/texture.grt1");

fn records(data: &[u8]) -> Vec<Vec<u8>> {
    wire::split_records(data, wire::LATEST)
        .unwrap()
        .iter()
        .map(|span| span.bytes(data).to_vec())
        .collect()
}

fn receiver(session: &[u8]) -> Validator {
    Validator::new_rigid3d_scene(session, 0, Options::new(wire::LATEST)).unwrap()
}

/// The start of the world block, the last block of a picture's record.
fn block_at(record: &[u8]) -> usize {
    let tag = b"{\"name\":\"rigid3d\",\"type\":\"u8\",\"count\":";
    let at = record.windows(tag.len()).position(|w| w == tag).unwrap() + tag.len();
    let digits = record[at..].iter().take_while(|b| b.is_ascii_digit());
    let count: usize = digits.fold(0, |n, d| n * 10 + usize::from(d - b'0'));
    record.len() - count
}

/// The record with another world block, whose count in the description follows.
fn with_block(record: &[u8], block: &[u8]) -> Vec<u8> {
    let at = block_at(record);
    let meta_len = wire::le_u32(record, 4) as usize;
    let meta = std::str::from_utf8(&record[8..8 + meta_len]).unwrap();
    let old = format!(
        "\"rigid3d\",\"type\":\"u8\",\"count\":{}",
        record.len() - at
    );
    let new = format!("\"rigid3d\",\"type\":\"u8\",\"count\":{}", block.len());
    let meta = meta.replace(&old, &new);
    let mut out = vec![0; 4];
    out.extend((meta.len() as u32).to_le_bytes());
    out.extend(meta.as_bytes());
    out.extend(&record[8 + meta_len..at - 4]);
    out.extend((block.len() as u32).to_le_bytes());
    out.extend(block);
    let size = (out.len() - 4) as u32;
    out[..4].copy_from_slice(&size.to_le_bytes());
    out
}

fn origins(world: &World) -> Vec<(u32, [f32; 3])> {
    let objects = world.objects.iter();
    objects.map(|o| (o.number, o.pose.origin)).collect()
}

#[test]
fn a_scene_is_read_as_the_vectors_state_it() {
    let records = records(REPLAY);
    let mut v = receiver(&records[0]);
    assert!(matches!(
        v.accept(&records[1], 0).unwrap(),
        Accepted::Transaction
    ));
    let world = v.rigid3d_scene_world().unwrap().clone();

    assert_eq!(world.camera.origin, [0.0, 40.0, 2.5]);
    assert_eq!(
        [world.fov_degrees, world.near, world.far],
        [65.5, 0.05, 4000.0]
    );
    assert_eq!(
        origins(&world),
        [
            (3, [0.0, 0.0, -50.0]),
            (7, [1.0, 2.0, 3.0]),
            (4_000_000_000, [0.0, 0.0, -3.0])
        ]
    );
    assert_eq!(
        world.objects[0].pose.basis,
        [[0.0, 0.0, 1.0], [0.0, 1.0, 0.0], [-1.0, 0.0, 0.0]]
    );
    assert_eq!(
        world.objects[1].pose.basis,
        [[-2.0, 0.0, 0.0], [0.0, 0.5, 0.0], [0.0, 0.0, 3.0]]
    );
    let used: Vec<_> = world
        .objects
        .iter()
        .map(|o| (o.mesh, world.object_materials(o).to_vec()))
        .collect();
    assert_eq!(used, [(0, vec![0, 1]), (1, vec![2]), (0, vec![1, 0])]);
    let flat = Material {
        color: [0.5, 0.25, 1.0, 1.0],
        uv_offset: [0.0, 0.0],
        uv_scale: [1.0, 1.0],
        texture: None,
        two_sided: false,
        repeat: false,
        sampling: Sampling::Nearest,
        transparency: Transparency::None,
    };
    let tiled = Material {
        color: [0.5, 0.5, 0.5, 1.0],
        uv_offset: [0.25, 0.5],
        uv_scale: [4.0, -2.0],
        texture: Some(0),
        two_sided: true,
        repeat: true,
        sampling: Sampling::LinearMipmaps,
        ..flat
    };
    let cutout = Material {
        color: [1.0, 1.0, 1.0, 0.75],
        texture: Some(1),
        sampling: Sampling::Linear,
        transparency: Transparency::Cutout(0.25),
        ..flat
    };
    assert_eq!(world.materials, [flat, tiled, cutout]);

    let surfaces = world.meshes[0].decode_body(BLOCK).unwrap();
    assert_eq!(surfaces[0].positions[1], [6.0, 1.0, 0.0]);
    assert_eq!(surfaces[0].uvs[1], [2.5, 0.0]);
    assert_eq!(surfaces[1].indices, [0, 1, 2]);
    world.textures[0].decode_body(TEXTURE).unwrap();
    let mut one_surface = world.meshes[0];
    one_surface.surfaces = 1;
    assert_eq!(
        one_surface.decode_body(BLOCK).unwrap_err().code,
        "payload-shape"
    );

    // The second picture lets go of what only object 7 used, and a receiver may drop it.
    let named = |v: &Validator, hash: [u8; 32]| v.names_contains(&Hash(hash));
    assert!(named(&v, world.meshes[1].hash) && named(&v, world.textures[1].hash));
    v.accept(&records[2], 0).unwrap();
    let next = v.rigid3d_scene_world().unwrap();
    assert_eq!(next.camera.origin, [0.0, 41.0, 2.5]);
    assert_eq!(
        next.objects.iter().map(|o| o.number).collect::<Vec<_>>(),
        [3, 8, 4_000_000_000]
    );
    assert!(!named(&v, world.meshes[1].hash) && !named(&v, world.textures[1].hash));
    assert!(named(&v, world.meshes[0].hash));
}

/// Offsets into the first picture's block.
const COUNTS: usize = 60;
const MESHES: usize = 68;
const TEXTURES: usize = MESHES + 2 * 37;
const MATERIALS: usize = TEXTURES + 2 * 40;
const OBJECTS: usize = MATERIALS + 3 * 42;
const SECOND_OBJECT: usize = OBJECTS + 58;

#[test]
fn a_block_that_breaks_a_rule_is_refused_and_the_picture_stays() {
    let records = records(REPLAY);
    let good = records[1][block_at(&records[1])..].to_vec();
    let f = |v: f32| v.to_le_bytes().to_vec();
    let w = |v: u16| v.to_le_bytes().to_vec();
    let nan = f(f32::NAN);
    let cases: Vec<(usize, Vec<u8>, &str)> = vec![
        (0, f(2.0), "camera pose"),
        (48, f(180.0), "projection"),
        (52, f(0.0), "projection"),
        (56, f(0.05), "projection"),
        (COUNTS, w(1025), "above its limit"),
        (COUNTS + 2, w(513), "above its limit"),
        (COUNTS + 4, w(1025), "above its limit"),
        (COUNTS + 6, w(1025), "above its limit"),
        (COUNTS + 6, w(4), "exceed the block"),
        (COUNTS + 6, w(2), "do not fill the block"),
        (MESHES + 36, vec![0], "surface count"),
        (MESHES + 36, vec![17], "surface count"),
        (
            MESHES + 37,
            good[MESHES..MESHES + 32].to_vec(),
            "duplicate mesh",
        ),
        (TEXTURES + 36, w(0), "texture side"),
        (TEXTURES + 38, w(4097), "texture side"),
        (
            TEXTURES + 40,
            good[TEXTURES..TEXTURES + 32].to_vec(),
            "duplicate texture",
        ),
        (MATERIALS, f(1.001), "material color"),
        (MATERIALS + 12, nan.clone(), "material color"),
        (MATERIALS + 28, f(f32::INFINITY), "offset or scale"),
        (MATERIALS + 32, f(-0.1), "cutout limit"),
        (MATERIALS + 36, w(2), "texture index"),
        (MATERIALS + 42 + 36, w(65535), "unused"),
        (MATERIALS + 38, vec![2], "sides or repeat"),
        (MATERIALS + 39, vec![2], "sides or repeat"),
        (MATERIALS + 40, vec![4], "sampling"),
        (MATERIALS + 41, vec![2], "smooth"),
        (MATERIALS + 41, vec![3], "transparency"),
        (OBJECTS, vec![0; 4], "numbers"),
        (SECOND_OBJECT, 3u32.to_le_bytes().to_vec(), "numbers"),
        (OBJECTS + 4, nan, "pose is not finite"),
        (OBJECTS + 52, w(2), "mesh index"),
        (OBJECTS + 54, w(3), "material index"),
        (SECOND_OBJECT + 54, w(0), "unused"),
    ];
    let mut v = receiver(&records[0]);
    v.accept(&records[1], 0).unwrap();
    let held = v.rigid3d_scene_world().unwrap().clone();
    for (at, bytes, detail) in cases {
        let mut block = good.clone();
        block[at..at + bytes.len()].copy_from_slice(&bytes);
        let case = format!("{detail} at {at}");
        let refused = |v: &mut Validator, record: &[u8]| v.accept(record, 0).err().expect(&case);
        let error = refused(&mut receiver(&records[0]), &with_block(&records[1], &block));
        assert_eq!(error.code, "rigid3d-world", "{case}: {error}");
        assert!(error.detail.contains(detail), "{case}: {error}");
    }
    let bad = with_block(&records[2], &good[..good.len() - 2]);
    assert_eq!(v.accept(&bad, 0).err().unwrap().code, "rigid3d-world");
    assert_eq!(v.rigid3d_scene_world(), Some(&held));
    let empty = with_block(&records[1], &good[..67]);
    assert_eq!(
        receiver(&records[0]).accept(&empty, 0).err().unwrap().code,
        "rigid3d-count"
    );
}

/// What only the session knows: its payload limit, and whether it permits the world's textures.
#[test]
fn a_world_beyond_its_session_is_refused() {
    let records = records(REPLAY);
    let mut block = records[1][block_at(&records[1])..].to_vec();
    block[MESHES + 32..MESHES + 36].copy_from_slice(&16_777_217u32.to_le_bytes());
    let refused =
        |session: &[u8], record: &[u8]| receiver(session).accept(record, 0).err().unwrap();
    let error = refused(&records[0], &with_block(&records[1], &block));
    assert!(error.detail.contains("max_payload_bytes"), "{error}");
    let mut no_rgba8 = records[0].clone();
    let tag = b"\"RGBA8\"";
    let at = no_rgba8.windows(tag.len()).position(|w| w == tag).unwrap();
    no_rgba8[at..at + tag.len()].copy_from_slice(b"\"RGBAF\"");
    let error = refused(&no_rgba8, &records[1]);
    assert!(error.detail.contains("permitted_formats"), "{error}");
}

/// The limits are inclusive, and a block at all of them has the length the contract states.
#[test]
fn the_largest_block_is_read() {
    let records = records(REPLAY);
    let good = &records[1][block_at(&records[1])..];
    let mut block = good[..COUNTS].to_vec();
    for count in [1024u16, 512, 1024, 1024] {
        block.extend(count.to_le_bytes());
    }
    let name = |n: u32| wire::sha256(&n.to_le_bytes()).0;
    for n in 0..1024 {
        block.extend(name(n));
        block.extend(100u32.to_le_bytes());
        block.push(16);
    }
    for n in 0..512 {
        block.extend(name(2000 + n));
        block.extend(100u32.to_le_bytes());
        block.extend([0, 16, 0, 16]); // 4096 x 4096
    }
    for n in 0..1024u16 {
        let mut material = good[MATERIALS..MATERIALS + 42].to_vec();
        material[36..38].copy_from_slice(&(n % 512).to_le_bytes());
        block.extend(material);
    }
    for n in 0..1024u16 {
        block.extend((u32::from(n) + 1).to_le_bytes());
        block.extend(&good[OBJECTS + 4..OBJECTS + 52]);
        block.extend(n.to_le_bytes());
        (0..16).for_each(|_| block.extend(n.to_le_bytes()));
    }
    assert_eq!(block.len(), 189_508);
    let mut v = receiver(&records[0]);
    v.accept(&with_block(&records[1], &block), 0).unwrap();
    assert_eq!(v.rigid3d_scene_world().unwrap().objects.len(), 1024);
    block.push(0);
    let over = with_block(&records[1], &block);
    assert_eq!(
        receiver(&records[0]).accept(&over, 0).err().unwrap().code,
        "rigid3d-count"
    );
}

/// A grant of version 4 is taken only by a receiver that offered it, and is held to its own
/// payload list.
#[test]
fn versions_do_not_mix() {
    let session = &records(REPLAY)[0];
    let code = |r: Result<Validator, wire::Error>| r.err().expect("accepted").code;
    let opts = || Options::new(wire::LATEST);
    assert_eq!(
        code(Validator::new_rigid3d_browser(session, 0, opts())),
        "rigid3d-grant"
    );
    assert_eq!(code(Validator::new(session, 0, opts())), "rigid3d-grant");
    let v3 = &records(include_bytes!("../test/rigid3d/v3/replay.rs24"))[0];
    assert_eq!(
        code(Validator::new_rigid3d_scene(v3, 0, opts())),
        "rigid3d-grant"
    );
    let mut old_mesh = session.clone();
    let tag = b"render-stream-mesh3d/2";
    let at = old_mesh.windows(tag.len()).position(|w| w == tag).unwrap();
    old_mesh[at + tag.len() - 1] = b'1';
    assert_eq!(
        code(Validator::new_rigid3d_scene(&old_mesh, 0, opts())),
        "rigid3d-grant"
    );
}

#[test]
fn a_malformed_mesh_body_is_refused() {
    let put = |at: usize, value: [u8; 4]| {
        let mut body = BLOCK.to_vec();
        body[at..at + 4].copy_from_slice(&value);
        body
    };
    let word = |at: usize, value: u32| put(at, value.to_le_bytes());
    // The header is 12 + 2 * 8 bytes, the first surface 4 * 20 + 6 * 4.
    let second = 28 + 104;
    for (body, code) in [
        (word(0, 0), "payload-magic"),
        (BLOCK[..10].to_vec(), "payload-length"),
        (BLOCK[..20].to_vec(), "payload-length"),
        (BLOCK[..BLOCK.len() - 1].to_vec(), "payload-length"),
        ([BLOCK, &[0]].concat(), "payload-length"),
        (word(8, 0), "payload-size"),
        (word(8, 17), "payload-size"),
        (word(12, 2), "payload-size"),
        (word(16, 0), "payload-size"),
        (word(16, 7), "payload-size"),
        // Sizes near the top of u32, which would wrap a 32-bit length.
        (word(12, u32::MAX), "payload-length"),
        (word(16, u32::MAX), "payload-length"),
        (put(28, f32::NAN.to_le_bytes()), "payload-value"),
        (
            put(second + 36, f32::INFINITY.to_le_bytes()),
            "payload-value",
        ),
        // 3 is a vertex of the first surface only.
        (word(second + 60, 3), "payload-index"),
    ] {
        let got = payload::decode_mesh3d_surfaces(&body).err().map(|e| e.code);
        assert_eq!(got, Some(code), "{} bytes", body.len());
    }
}
