//! rigid3d version 2 through the C API's core, against the vectors of
//! `rs-core/test/rigid3d/make_vectors_v2.py`: what `needed` lists, the once-only decoded arrays and
//! the retention of what the newest and the drawn picture name.

use render_stream_core::state::Hash;
use render_stream_core::wire;
use rs_core_capi::core::{Core, KIND_ERROR, KIND_HELD, KIND_SESSION, KIND_TRANSACTION};
use rs_core_capi::vt;

macro_rules! vector {
    ($name:literal) => {
        include_bytes!(concat!("../../rs-core/test/rigid3d/", $name)).as_slice()
    };
}

const REPLAY: &[u8] = vector!("v2/replay.rs24");
const RETIRE: &[u8] = vector!("v2/retire.rs24");
const BOUNDS: &[u8] = vector!("v2/bounds.rs24");
const DRAWN: &[u8] = vector!("v2/drawn.rs24");
const PLATE: &[u8] = vector!("v2/plate.grg1");
const TEXTURE: &[u8] = vector!("v2/texture.grt1");
const SMALL: &[u8] = vector!("v2/small.grt1");
const BAD_INDEX: &[u8] = vector!("v2/bad-index.rs24");
const BAD_INDEX_MESH: &[u8] = vector!("v2/bad-index.grg1");
const SIZE: &[u8] = vector!("v2/size.rs24");
const SHARED: &[u8] = vector!("v2/shared.rs24");
const V3: &[u8] = vector!("v2/v3-grants.rs24");
const LIMIT: &[u8] = vector!("v2/limit.rs24");
const VERSION_1: &[u8] = vector!("replay.rs24");

#[derive(Debug, PartialEq)]
enum Value {
    Nil,
    Int(i64),
    Float(f64),
    Str(String),
    Array(Vec<Value>),
    Dict(Vec<(String, Value)>),
    Math(u8, Vec<f64>),
    Packed(u8, Vec<f64>),
    Bytes(Vec<u8>),
    Other,
}

impl Value {
    fn get(&self, key: &str) -> Option<&Value> {
        match self {
            Value::Dict(entries) => entries.iter().find(|(k, _)| k == key).map(|(_, v)| v),
            _ => panic!("not a Dictionary: {self:?}"),
        }
    }
    fn at(&self, key: &str) -> &Value {
        self.get(key).unwrap_or_else(|| panic!("no {key}"))
    }
    fn list(&self) -> &[Value] {
        match self {
            Value::Array(a) => a,
            _ => panic!("not an Array: {self:?}"),
        }
    }
    fn text(&self) -> &str {
        match self {
            Value::Str(s) => s,
            _ => panic!("not a String: {self:?}"),
        }
    }
    fn keys(&self) -> Vec<&str> {
        match self {
            Value::Dict(entries) => entries.iter().map(|(k, _)| k.as_str()).collect(),
            _ => panic!("not a Dictionary: {self:?}"),
        }
    }
}

struct Reader<'a>(&'a [u8]);

impl Reader<'_> {
    fn take<const N: usize>(&mut self) -> [u8; N] {
        let (head, tail) = self.0.split_at(N);
        self.0 = tail;
        head.try_into().unwrap()
    }
    fn u8(&mut self) -> u8 {
        self.take::<1>()[0]
    }
    fn u32(&mut self) -> usize {
        u32::from_le_bytes(self.take()) as usize
    }
    fn raw(&mut self) -> Vec<u8> {
        let len = self.u32();
        let (head, tail) = self.0.split_at(len);
        self.0 = tail;
        head.to_vec()
    }
    fn string(&mut self) -> String {
        String::from_utf8(self.raw()).unwrap()
    }
    fn numbers(&mut self, ty: u8, count: usize) -> Vec<f64> {
        let ints = [
            vt::gd::PACKED_INT32_ARRAY,
            vt::gd::PACKED_INT64_ARRAY,
            vt::gd::VECTOR2I,
        ]
        .contains(&ty);
        (0..count)
            .map(|_| {
                let bytes = self.take::<8>();
                if ints {
                    i64::from_le_bytes(bytes) as f64
                } else {
                    f64::from_le_bytes(bytes)
                }
            })
            .collect()
    }
    fn value(&mut self) -> Value {
        match self.u8() {
            vt::T_NIL => Value::Nil,
            vt::T_BOOL => {
                self.u8();
                Value::Other
            }
            vt::T_INT => Value::Int(i64::from_le_bytes(self.take())),
            vt::T_FLOAT => Value::Float(f64::from_le_bytes(self.take())),
            vt::T_STRING => Value::Str(self.string()),
            vt::T_ARRAY => {
                let n = self.u32();
                Value::Array((0..n).map(|_| self.value()).collect())
            }
            vt::T_DICT => {
                let n = self.u32();
                Value::Dict((0..n).map(|_| (self.string(), self.value())).collect())
            }
            vt::T_MATH => {
                let ty = self.u8();
                let n = usize::from(self.u8());
                Value::Math(ty, self.numbers(ty, n))
            }
            vt::T_PACKED => {
                let ty = self.u8();
                let n = self.u32();
                let components = match ty {
                    vt::gd::PACKED_VECTOR2_ARRAY => 2,
                    vt::gd::PACKED_VECTOR3_ARRAY => 3,
                    _ => 1,
                };
                Value::Packed(ty, self.numbers(ty, n * components))
            }
            vt::T_PACKED_STRINGS => {
                let n = self.u32();
                Value::Array((0..n).map(|_| Value::Str(self.string())).collect())
            }
            vt::T_BYTES => Value::Bytes(self.raw()),
            tag => panic!("Variant tag {tag}"),
        }
    }
}

fn tree(core: &Core) -> Value {
    let mut reader = Reader(&core.vt.out);
    let value = reader.value();
    assert!(reader.0.is_empty());
    value
}

/// A stream's messages: the session, then the pictures.
fn messages(data: &[u8]) -> Vec<Vec<u8>> {
    wire::split_records(data, wire::LATEST)
        .unwrap()
        .iter()
        .map(|span| span.bytes(data).to_vec())
        .collect()
}

fn p() -> String {
    wire::sha256(PLATE).to_hex()
}

fn t() -> String {
    wire::sha256(TEXTURE).to_hex()
}

/// A native receiver that offered version 2, with `session` accepted.
fn native(session: &[u8]) -> Core {
    let mut core = Core::new();
    assert!(core.enable_parameters_only());
    assert!(core.enable_rigid3d_materials());
    assert_eq!(core.session(session, 0, 24), KIND_SESSION);
    core.begin_session();
    core
}

fn accept(core: &mut Core, record: &[u8]) {
    let kind = core.accept(record, 0);
    assert_eq!(kind, KIND_TRANSACTION, "{:?}", tree(core));
}

fn strings(value: &Value) -> Vec<String> {
    value.list().iter().map(|v| v.text().to_string()).collect()
}

/// `needed()`'s hashes, world meshes and world textures.
fn needed(core: &mut Core) -> [Vec<String>; 3] {
    core.needed();
    let need = tree(core);
    ["hashes", "rigid3d_meshes", "rigid3d_textures"].map(|key| strings(need.at(key)))
}

fn released(core: &mut Core) -> Vec<String> {
    core.take_released();
    strings(&tree(core))
}

/// Gives `needed()` what it lists, applies the picture and returns the submitted credit.
fn apply(core: &mut Core) {
    for hash in needed(core)[0].clone() {
        let body = [PLATE, TEXTURE, SMALL]
            .into_iter()
            .find(|body| wire::sha256(body).to_hex() == hash)
            .unwrap();
        core.stage(&hash, body).unwrap();
        core.provide(&hash, body).unwrap();
    }
    core.apply().unwrap();
    core.rigid3d_submitted();
}

fn read(core: &mut Core, hash: &str) -> Value {
    core.rigid3d_resource(hash);
    tree(core)
}

#[test]
fn a_version_is_offered_once_and_refuses_the_other() {
    let v2 = messages(REPLAY);
    let v1 = messages(VERSION_1);

    let mut ordinary = Core::new();
    assert!(!ordinary.enable_rigid3d_materials());
    assert_eq!(ordinary.session(&v2[0], 0, 24), KIND_ERROR);

    let mut quads = Core::new();
    assert!(quads.enable_parameters_only());
    assert!(quads.enable_rigid3d());
    assert!(!quads.enable_rigid3d_materials());
    assert_eq!(quads.session(&v2[0], 0, 24), KIND_ERROR);
    assert_eq!(quads.session(&v1[0], 0, 24), KIND_SESSION);

    let mut materials = Core::new();
    assert!(materials.enable_parameters_only());
    assert!(materials.enable_rigid3d_materials());
    assert!(!materials.enable_rigid3d());
    assert_eq!(materials.session(&v1[0], 0, 24), KIND_ERROR);
    assert_eq!(materials.session(&v2[0], 0, 24), KIND_SESSION);
}

#[test]
fn ordinary_and_version_1_needed_have_no_world_fields() {
    let v1 = messages(VERSION_1);
    let mut core = Core::new();
    assert!(core.enable_parameters_only());
    assert!(core.enable_rigid3d());
    assert_eq!(core.session(&v1[0], 0, 24), KIND_SESSION);
    accept(&mut core, &v1[1]);
    core.needed();
    assert_eq!(
        tree(&core).keys(),
        [
            "hashes",
            "ids",
            "mesh_hashes",
            "shader_hashes",
            "library",
            "ktx2_hashes"
        ]
    );
}

#[test]
fn the_picture_names_poses_materials_and_hashes() {
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    accept(&mut core, &replay[1]);
    apply(&mut core);
    // State 1: A is cutout white with T, B is flat blue.
    accept(&mut core, &replay[2]);
    let answer = tree(&core);
    let world = answer.at("record").at("meta").at("rigid3d");
    assert_eq!(world.keys(), ["camera", "fov", "near", "far", "objects"]);
    let objects = world.at("objects").list();
    let row = |object: &Value| {
        (
            object.at("mesh").text().to_string(),
            object.at("material") == &Value::Int(2),
            object.at("texture").text().to_string(),
        )
    };
    assert_eq!(row(&objects[0]), (p(), true, t()));
    assert_eq!(row(&objects[1]), (p(), false, String::new()));
    let color = |rgb: [f64; 3]| Value::Math(vt::gd::COLOR, vec![rgb[0], rgb[1], rgb[2], 1.0]);
    assert_eq!(objects[0].at("color"), &color([1.0, 1.0, 1.0]));
    assert_eq!(objects[1].at("color"), &color([0.0, 0.0, 1.0]));
    let origin = &objects[1].at("pose").list()[3];
    assert_eq!(origin, &Value::Math(vt::gd::VECTOR3, vec![2.0, 0.0, -5.0]));
}

#[test]
fn resources_are_listed_until_decoded_and_read_once() {
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    accept(&mut core, &replay[1]);
    assert_eq!(needed(&mut core), [vec![p()], vec![p()], vec![]]);
    core.stage(&p(), PLATE).unwrap();
    assert_eq!(needed(&mut core), [Vec::<String>::new(), vec![], vec![]]);

    let mesh = read(&mut core, &p());
    assert_eq!(mesh.keys(), ["positions", "uvs", "indices"]);
    let Value::Packed(ty, positions) = mesh.at("positions") else {
        panic!("{mesh:?}");
    };
    assert_eq!(
        (*ty, positions.len()),
        (vt::gd::PACKED_VECTOR3_ARRAY, 8 * 3)
    );
    assert_eq!(positions[..3], [-1.5, 1.5, 0.0]);
    let Value::Packed(ty, uvs) = mesh.at("uvs") else {
        panic!("{mesh:?}");
    };
    assert_eq!((*ty, uvs.len()), (vt::gd::PACKED_VECTOR2_ARRAY, 8 * 2));
    let Value::Packed(ty, indices) = mesh.at("indices") else {
        panic!("{mesh:?}");
    };
    assert_eq!((*ty, indices.len()), (vt::gd::PACKED_INT32_ARRAY, 12));
    assert_eq!(read(&mut core, &p()), Value::Dict(vec![]));
    core.apply().unwrap();
    core.rigid3d_submitted();

    // State 1: only T is new, and the held plate is neither listed nor decoded again.
    accept(&mut core, &replay[2]);
    assert_eq!(needed(&mut core), [vec![t()], vec![], vec![t()]]);
    core.stage(&p(), PLATE).unwrap();
    assert_eq!(read(&mut core, &p()), Value::Dict(vec![]));
    core.stage(&t(), TEXTURE).unwrap();
    core.provide(&t(), TEXTURE).unwrap();
    let texture = read(&mut core, &t());
    assert_eq!(texture.at("width"), &Value::Int(64));
    assert_eq!(texture.at("height"), &Value::Int(64));
    let Value::Bytes(rgba8) = texture.at("rgba8") else {
        panic!("{texture:?}");
    };
    assert_eq!(rgba8.len(), 64 * 64 * 4);
    assert_eq!(rgba8[..4], [255, 128, 0, 255]);
    assert_eq!(read(&mut core, &t()), Value::Dict(vec![]));
}

#[test]
fn a_picture_with_a_missing_resource_is_not_applied() {
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    accept(&mut core, &replay[1]);
    apply(&mut core);
    accept(&mut core, &replay[2]);
    let refused = core.apply().unwrap_err();
    assert!(refused.starts_with("resource-unavailable: "), "{refused}");
    assert!(refused.contains(&t()), "{refused}");
    assert!(core.ops.words.is_empty(), "the HUD must not change");
}

#[test]
fn a_refused_body_names_its_code_and_detail() {
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    accept(&mut core, &replay[1]);
    // The right name, a body that is not the named one.
    let refused = core.stage(&p(), TEXTURE).unwrap_err();
    assert!(refused.starts_with("resource-hash-mismatch: "), "{refused}");
    // The entry's length is wrong: the plate's name with a longer length in the world block.
    let mut picture = replay[1].clone();
    patch_entry(
        &mut picture,
        PLATE,
        0,
        &(PLATE.len() as u32 + 4).to_le_bytes(),
    );
    let mut core = native(&replay[0]);
    accept(&mut core, &picture);
    let refused = core.stage(&p(), PLATE).unwrap_err();
    assert!(
        refused.starts_with("resource-invalid: ") && refused.contains("payload-length: "),
        "{refused}"
    );
}

/// Overwrites bytes of `payload`'s world table entry, `at` bytes past its hash.
fn patch_entry(picture: &mut [u8], payload: &[u8], at: usize, bytes: &[u8]) {
    let hash = wire::sha256(payload).0;
    let found = picture.windows(32).rposition(|w| w == hash).unwrap();
    picture[found + 32 + at..][..bytes.len()].copy_from_slice(bytes);
}

/// The receiver frees the last connection's picture before it applies the next one's first. A
/// failure there would leave it without any.
#[test]
fn version_3_omits_an_image_whose_held_body_is_a_mesh() {
    let mut core = Core::new();
    assert!(core.enable_parameters_only() && core.enable_omit_missing());
    assert!(core.enable_rigid3d_missing());
    assert_eq!(core.session(&messages(V3)[0], 0, 24), KIND_SESSION);
    core.begin_session();
    // The HUD's image entry names the plate, which the world names as its mesh.
    let mut picture = messages(DRAWN)[1].clone();
    let at = picture
        .windows(64)
        .position(|w| w == t().as_bytes())
        .unwrap();
    picture[at..at + 64].copy_from_slice(p().as_bytes());
    accept(&mut core, &picture);
    apply(&mut core);
    assert!(!core.ops.words.is_empty());
}

#[test]
fn a_held_texture_named_with_another_size_is_refused() {
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    for picture in &replay[1..3] {
        accept(&mut core, picture);
        apply(&mut core);
    }
    // State 2 names T again, here 32 texels wide.
    let mut picture = replay[3].clone();
    patch_entry(&mut picture, TEXTURE, 4, &32u16.to_le_bytes());
    accept(&mut core, &picture);
    let refused = core.apply().unwrap_err();
    assert!(refused.starts_with("resource-invalid: "), "{refused}");
    assert!(core.ops.words.is_empty());
}

#[test]
fn the_drawn_picture_keeps_its_names_until_the_next_is_applied() {
    let retire = messages(RETIRE);
    let mut core = native(&retire[0]);
    accept(&mut core, &retire[1]);
    apply(&mut core);
    // State 1 waits for T.
    accept(&mut core, &retire[2]);
    assert_eq!(released(&mut core), Vec::<String>::new());
    apply(&mut core);
    // State R arrives after state 1 was applied: it no longer names T, the drawn picture does.
    accept(&mut core, &retire[3]);
    assert_eq!(released(&mut core), Vec::<String>::new());
    assert_eq!(needed(&mut core), [Vec::<String>::new(), vec![], vec![]]);
    apply(&mut core);
    assert_eq!(released(&mut core), [t()]);
}

#[test]
fn a_waiting_picture_releases_nothing_the_drawn_one_names() {
    let bounds = messages(BOUNDS);
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    for picture in &replay[1..3] {
        accept(&mut core, picture);
        apply(&mut core);
    }
    // The next picture names neither P nor T and two payloads nobody has, so it waits.
    let mut picture = bounds[1].clone();
    let (seq, frame) = (b"\"seq\":1,\"frame\":10,", b"\"seq\":3,\"frame\":30,");
    let at = picture.windows(seq.len()).position(|w| w == seq).unwrap();
    picture[at..at + seq.len()].copy_from_slice(frame);
    patch_hash(&mut picture, PLATE);
    patch_hash(&mut picture, TEXTURE);
    accept(&mut core, &picture);
    let [hashes, meshes, textures] = needed(&mut core);
    assert_eq!((hashes.len(), meshes.len(), textures.len()), (4, 2, 2));
    assert!(core.apply().is_err());
    assert_eq!(released(&mut core), Vec::<String>::new());
    let held = core.planner.displayed_hashes();
    for hash in [p(), t()] {
        assert!(held.contains(&Hash::from_hex(&hash).unwrap()));
    }
}

/// Renames `payload` in the picture's world tables to a hash nobody can provide.
fn patch_hash(picture: &mut [u8], payload: &[u8]) {
    let hash = wire::sha256(payload).0;
    let found = picture.windows(32).rposition(|w| w == hash).unwrap();
    picture[found] ^= 0xff;
}

#[test]
fn a_hash_named_by_2d_and_3d_is_fetched_once_and_kept_while_either_draws_it() {
    let drawn = messages(DRAWN);
    let small = wire::sha256(SMALL).to_hex();
    let mut core = native(&drawn[0]);
    // Both the 2D item and the world draw T.
    accept(&mut core, &drawn[1]);
    assert_eq!(needed(&mut core), [vec![t(), p()], vec![p()], vec![t()]]);
    apply(&mut core);
    // The world drops T; the 2D item still draws it.
    accept(&mut core, &drawn[2]);
    apply(&mut core);
    assert_eq!(released(&mut core), Vec::<String>::new());
    // The world names it again: decoded again from the bytes the receiver already holds.
    accept(&mut core, &drawn[3]);
    assert_eq!(needed(&mut core), [vec![t()], vec![], vec![t()]]);
    core.provide(&t(), TEXTURE).unwrap();
    assert!(matches!(read(&mut core, &t()), Value::Dict(d) if !d.is_empty()));
    core.apply().unwrap();
    core.rigid3d_submitted();
    // Neither names T in the next picture, which waits for another texture.
    accept(&mut core, &drawn[4]);
    assert_eq!(needed(&mut core), [vec![small], vec![], vec![]]);
    assert!(core.apply().is_err());
    assert_eq!(released(&mut core), Vec::<String>::new());
    apply(&mut core);
    assert_eq!(released(&mut core), [t()]);
}

/// After a reconnect the receiver drops the bodies that the first picture does not name.
#[test]
fn a_picture_names_an_image_that_nothing_draws() {
    let shared = messages(SHARED);
    let mut core = native(&shared[0]);
    // In state 4 only the 2D table names T, then nothing does.
    for (picture, named) in shared[1..4].iter().zip([true, true, false]) {
        accept(&mut core, picture);
        assert_eq!((core.names(&p()), core.names(&t())), (true, named));
        apply(&mut core);
    }
}

#[test]
fn a_new_session_holds_nothing() {
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    accept(&mut core, &replay[1]);
    apply(&mut core);
    assert_eq!(core.session(&replay[0], 0, 24), KIND_SESSION);
    assert!(core.planner.displayed_hashes().is_empty());
    accept(&mut core, &replay[1]);
    assert_eq!(needed(&mut core), [vec![p()], vec![p()], vec![]]);
}

#[test]
fn a_second_picture_before_credit_is_refused_as_such() {
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    accept(&mut core, &replay[1]);
    assert_eq!(core.accept(&replay[2], 0), KIND_ERROR);
    let answer = tree(&core);
    let error = answer.at("errors").list()[0].text();
    assert!(error.starts_with("rigid3d-credit-overrun: "), "{error}");
}

#[test]
fn bytes_staged_before_the_world_named_them_are_decoded_when_provided() {
    let drawn = messages(DRAWN);
    let mut core = native(&drawn[0]);
    for picture in &drawn[1..3] {
        accept(&mut core, picture);
        apply(&mut core);
    }
    // Only the 2D table names T when its bytes are staged.
    core.stage(&t(), TEXTURE).unwrap();
    accept(&mut core, &drawn[3]);
    core.provide(&t(), TEXTURE).unwrap();
    core.apply().unwrap();
}

/// The replay's failure legs require these codes: both streams are accepted, and only the named
/// body is refused when it arrives.
#[test]
fn a_replayed_failure_is_refused_by_its_body_alone() {
    let longer = [TEXTURE, &[0]].concat();
    for (stream, body, code, detail) in [
        (
            BAD_INDEX,
            BAD_INDEX_MESH,
            "resource-invalid",
            "payload-index: ",
        ),
        (SIZE, SMALL, "resource-invalid", "payload-shape: "),
        // A grown body no longer has its name, so that check speaks before `payload-length`.
        (
            REPLAY,
            longer.as_slice(),
            "resource-hash-mismatch",
            "(16497 bytes)",
        ),
    ] {
        let messages = messages(stream);
        let mut core = native(&messages[0]);
        accept(&mut core, &messages[1]);
        core.stage(&p(), PLATE).unwrap();
        apply(&mut core);
        core.rigid3d_submitted();
        accept(&mut core, &messages[2]);
        let name = if body == longer.as_slice() {
            t()
        } else {
            Hash(wire::sha256(body).0).to_hex()
        };
        let refused = core.stage(&name, body).unwrap_err();
        assert!(
            refused.starts_with(code) && refused.contains(detail),
            "{refused}"
        );
    }
}

/// The error line and `kind` of the record just refused.
fn failure(core: &Core) -> (String, String) {
    let answer = tree(core);
    let error = answer.at("errors").list()[0].text().to_string();
    (error, answer.at("kind").text().to_string())
}

/// A receiver that offered no rigid3d version, or version 1.
fn other(session: &[u8], version_1: bool) -> Core {
    let mut core = Core::new();
    assert!(core.enable_parameters_only());
    if version_1 {
        assert!(core.enable_rigid3d());
    }
    assert_eq!(
        core.session(session, 0, 24),
        KIND_SESSION,
        "{:?}",
        tree(&core)
    );
    core.begin_session();
    core
}

#[test]
fn a_2d_texture_declared_above_the_limit_refuses_the_picture_under_version_2_only() {
    let limit = messages(LIMIT);
    // The limit is the texture's own length.
    let mut core = native(&limit[0]);
    accept(&mut core, &limit[4]);
    apply(&mut core);
    // One byte below it. The world names the plate alone.
    let mut core = native(&limit[1]);
    assert_eq!(core.accept(&limit[4], 0), KIND_ERROR);
    let (error, kind) = failure(&core);
    assert!(
        error.starts_with("rigid3d-world: ") && error.contains("a declared payload exceeds"),
        "{error}"
    );
    assert_eq!(kind, "transaction");
    // The same table under the same limit, without the grant and under version 1.
    for (session, picture, version_1) in [(2, 5, false), (3, 6, true)] {
        let mut core = other(&limit[session], version_1);
        accept(&mut core, &limit[picture]);
        core.stage(&t(), TEXTURE).unwrap();
        core.provide(&t(), TEXTURE).unwrap();
    }
}

#[test]
fn a_body_above_the_limit_is_refused_at_stage_and_at_provide() {
    let limit = messages(LIMIT);
    let over = |refused: Result<(), String>| {
        let error = refused.unwrap_err();
        assert!(
            error.starts_with("resource-invalid: ")
                && error.contains("over the session's max_payload_bytes 16495"),
            "{error}"
        );
    };
    let mut core = native(&limit[1]);
    over(core.stage(&t(), TEXTURE));
    assert_eq!(core.staged_len(), 0);
    over(core.provide(&t(), TEXTURE));
    // A body exactly at the limit is taken on both ways.
    let mut core = native(&limit[0]);
    core.provide(&t(), TEXTURE).unwrap();
    core.stage(&t(), TEXTURE).unwrap();
    // Staged under that limit, provided in a session whose limit is smaller.
    assert_eq!(core.session(&limit[1], 0, 24), KIND_SESSION);
    core.begin_session();
    assert_eq!(core.staged_len(), 1);
    over(core.provide(&t(), TEXTURE));
}

/// A picture accepted and applied, then a patch that starts the wait for a full one.
fn recovering(limit: &[Vec<u8>]) -> Core {
    let mut core = native(&limit[1]);
    accept(&mut core, &limit[7]);
    apply(&mut core);
    assert_eq!(core.accept(&limit[8], 0), KIND_ERROR);
    let (error, _) = failure(&core);
    assert!(error.starts_with("predict-check"), "{error}");
    // As the receiver does when it asks for the resync: the full picture comes at a later seq.
    core.transport_skip();
    core
}

#[test]
fn recovery_refuses_an_entry_above_the_limit_and_holds_a_valid_patch() {
    let limit = messages(LIMIT);
    // A mesh entry, then a texture entry.
    for oversized in [9, 10] {
        let mut core = recovering(&limit);
        assert_eq!(core.accept(&limit[oversized], 0), KIND_ERROR, "{oversized}");
        let (error, kind) = failure(&core);
        assert!(
            error.starts_with("rigid3d-world: ") && error.contains("a named payload exceeds"),
            "{oversized}: {error}"
        );
        assert_eq!(kind, "transaction");
    }
    let mut core = recovering(&limit);
    assert_eq!(core.accept(&limit[11], 0), KIND_HELD, "{:?}", tree(&core));
    accept(&mut core, &limit[12]);
    apply(&mut core);
}

/// `session` with a permitted format list that has no RGBA8.
fn without_rgba8(session: &[u8]) -> Vec<u8> {
    let mut session = session.to_vec();
    let at = session.windows(7).position(|w| w == b"\"RGBA8\"").unwrap();
    session[at + 5] = b'9';
    session
}

#[test]
fn recovery_refuses_a_patch_whose_world_texture_the_session_does_not_permit() {
    let limit = messages(LIMIT);
    let mut without = limit.clone();
    without[0] = without_rgba8(&limit[0]);
    // A 2D texture is not the world's: the picture is accepted as before.
    let mut core = native(&without[0]);
    accept(&mut core, &without[4]);
    apply(&mut core);
    // A picture applied, a failed prediction, then the patch that names the world's texture.
    for (messages, permitted) in [(&limit, true), (&without, false)] {
        let mut core = native(&messages[0]);
        accept(&mut core, &messages[7]);
        apply(&mut core);
        assert_eq!(core.accept(&messages[8], 0), KIND_ERROR);
        core.transport_skip();
        let kind = core.accept(&messages[10], 0);
        if permitted {
            assert_eq!(kind, KIND_HELD, "{:?}", tree(&core));
            continue;
        }
        assert_eq!(kind, KIND_ERROR);
        let (error, kind) = failure(&core);
        assert!(
            error.starts_with("rigid3d-world: ")
                && error.contains("permitted_formats has no RGBA8"),
            "{error}"
        );
        assert_eq!(kind, "transaction");
        // A patch whose world names no texture is still held, and the full picture applies.
        assert_eq!(
            core.accept(&messages[11], 0),
            KIND_HELD,
            "{:?}",
            tree(&core)
        );
        accept(&mut core, &messages[12]);
        apply(&mut core);
    }
}

#[test]
fn a_refused_record_keeps_its_kind_and_changes_nothing() {
    let replay = messages(REPLAY);
    let mut core = native(&replay[0]);
    accept(&mut core, &replay[1]);
    let state = core.state().unwrap().clone();
    let names = needed(&mut core);
    // State 1, before the credit of state 0: its world block is version 2's.
    assert_eq!(core.accept(&replay[2], 0), KIND_ERROR);
    let (error, kind) = failure(&core);
    assert!(error.starts_with("rigid3d-credit-overrun: "), "{error}");
    assert_eq!(kind, "transaction");
    assert_eq!(core.state(), Some(&state));
    assert_eq!(needed(&mut core), names);
    // A record that does not decode has no kind.
    let mut broken = replay[2].clone();
    let seq = b"\"seq\":2";
    let at = broken.windows(seq.len()).position(|w| w == seq).unwrap();
    broken[at + seq.len() - 1] = b'x';
    assert_eq!(core.accept(&broken, 0), KIND_ERROR);
    assert_eq!(failure(&core).1, "");
}

#[test]
fn version_1_reports_a_credit_overrun_as_before() {
    let v1 = messages(VERSION_1);
    let mut core = other(&v1[0], true);
    accept(&mut core, &v1[1]);
    assert_eq!(core.accept(&v1[2], 0), KIND_ERROR);
    let entry = |key: &str, value| (key.to_string(), value);
    let text = |s: &str| Value::Str(s.to_string());
    let meta = Value::Dict(vec![entry("seq", Value::Int(2))]);
    let line = "rigid3d-credit-overrun: transaction arrived before submitted credit returned";
    assert_eq!(
        tree(&core),
        Value::Dict(vec![
            entry("record", Value::Dict(vec![entry("meta", meta)])),
            entry("errors", Value::Array(vec![text(line)])),
            entry("kind", text("transaction")),
        ])
    );
}
