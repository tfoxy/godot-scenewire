//! A live client keeps streaming through payloads it cannot get: deferred shader code (still
//! loading, or unavailable) omits what its materials draw (never shaderless) while independent
//! descendants keep drawing, and compiles before the apply that draws it once it arrives; a
//! deferred hash the newest state no longer names leaves the set; a resident texture a context
//! restore cannot fetch again leaves residency and what draws it is re-lowered.

use super::override_tests::{
    applier, base, full_delta, full_delta_tex, tex_scene, C1, C2, G, P, Q,
};
use super::programs::{ProgramEntry, ProgramInfo};
use super::*;
use crate::state::*;

const MAT: Id = 40;
const SHADER: Id = 41;
const CODE: Hash = Hash([0x51; 32]);

// Exercise the adapter's queue with the real applier in the native acceptance suite.
#[path = "../../../web/gsw-rs/src/program_hold.rs"]
mod program_hold;

#[test]
fn obsolete_held_shaders_are_never_defined_and_can_be_requested_again() {
    for replaced in [false, true] {
        let mut s = material_scene(Vec::new());
        let mut store = code_store();
        let mut a = applier();
        let mut held = program_hold::HeldPrograms::default();
        let d = material_delta(&s);
        a.prepare(&s, &d);
        held.hold((SHADER, CODE, ShaderSource::Payload));
        a.mark_linking(CODE);
        a.apply(&s, &d, &store);
        if replaced {
            s.shaders.get_mut(&SHADER).unwrap().hash = Some(Hash([0x52; 32]));
        } else {
            s.items.get_mut(&P).unwrap().material = None;
            s.materials.remove(&MAT);
            s.shaders.remove(&SHADER);
        }
        s.seq += 1;
        let d = material_delta(&s);
        a.prepare(&s, &d);
        // The accepted state no longer names the old code; retention releases its bytes.
        assert!(store.release(&CODE));
        let pending = program_hold::pending_shaders(&mut held, &mut a, &s, &store);
        assert!(pending.iter().all(|p| p.1 != CODE), "obsolete shader queued for definition");
        assert_eq!(held.iter().count(), 0);
        assert!(!a.is_linking(&CODE), "cancellation must not strand the linking hash");
        a.apply(&s, &d, &store);
        assert!(program_hold::pending_shaders(&mut held, &mut a, &s, &store)
            .iter().all(|p| p.1 != CODE));
        // The same hash can be needed again after cancellation, with newly supplied code.
        s = material_scene(Vec::new());
        let d = material_delta(&s);
        a.prepare(&s, &d);
        store = code_store();
        assert!(program_hold::pending_shaders(&mut held, &mut a, &s, &store)
            .iter().any(|p| p.1 == CODE));
    }
}

#[test]
fn needed_held_code_survives_retention_until_definition() {
    use super::retention::Retention;
    use crate::validate::{Options, Validator};

    let data = std::fs::read(
        std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../protocol/golden-24/scene-inline.rs24"),
    ).unwrap();
    let spans = crate::wire::split_records(&data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(&data), spans[0].offset, Options::new(24)).unwrap();
    for span in &spans[1..] {
        v.accept(span.bytes(&data), span.offset).unwrap();
        let Some(hash) = v.released().iter().copied()
            .find(|h| !v.names_contains(h) && !v.is_carried(h)) else { continue };
        // Use a genuinely released hash to exercise the retention queue, with a material
        // that still needs its held code (independently of the validator's newest names).
        let mut s = material_scene(Vec::new());
        s.shaders.get_mut(&SHADER).unwrap().hash = Some(hash);
        let d = material_delta(&s);
        let mut a = applier();
        a.prepare(&s, &d);
        let mut store = PayloadStore::default();
        store.shaders.insert(hash, "shader_type canvas_item; void fragment() {}".into());
        let mut held = program_hold::HeldPrograms::default();
        held.hold((SHADER, hash, ShaderSource::Payload));
        a.mark_linking(hash);
        let mut retention = Retention::default();
        retention.note(&v);
        // Both the accept-time and post-apply sweeps must keep held code, as must eviction.
        for _ in 0..2 {
            assert_eq!(program_hold::pending_shaders(&mut held, &mut a, &s, &store).len(), 1);
            retention.sweep(&v, &mut store, || {
                let mut referenced = a.referenced_payload_hashes();
                held.protect_payloads(&mut referenced);
                referenced
            });
            assert!(store.shaders.contains_key(&hash));
            let mut referenced = a.referenced_payload_hashes();
            held.protect_payloads(&mut referenced);
            store.evict_unreferenced(&referenced, 0);
            assert!(store.shaders.contains_key(&hash));
            a.apply(&s, &d, &store);
        }
        held.remove(hash);
        a.set_program(hash, ready());
        assert_eq!(retention.sweep(&v, &mut store, || a.referenced_payload_hashes()), 1);
        assert!(!store.shaders.contains_key(&hash));
        return;
    }
    panic!("fixture must release a hash");
}

fn shader(uses: Vec<ShaderUse>) -> Shader {
    Shader {
        id: SHADER,
        origin: Origin::Created,
        status: EntryStatus::Ok,
        reason: None,
        version: 1,
        mode: Some(ShaderMode::CanvasItem),
        source: Some(ShaderSource::Payload),
        hash: Some(CODE),
        payload_bytes: 64,
        builtin: None,
        process: None,
        uses,
        default_textures: Vec::new(),
    }
}

/// The base scene with P drawing a rect under a custom-shader material: C1 inherits it
/// (`use_parent_material`), C2 has none of its own and does not inherit, G and Q have none.
fn material_scene(uses: Vec<ShaderUse>) -> ResolvedState {
    let mut s = base();
    s.shaders.insert(SHADER, shader(uses));
    s.materials.insert(
        MAT,
        Material {
            id: MAT,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            shader: Some(SHADER),
            params: Vec::new(),
        },
    );
    let rect = s.items[&C1].commands.clone();
    let p = s.items.get_mut(&P).unwrap();
    p.material = Some(MAT);
    p.commands = rect;
    s.items.get_mut(&C1).unwrap().use_parent_material = true;
    s
}

fn material_delta(s: &ResolvedState) -> TxDelta {
    TxDelta {
        shaders_upserted: vec![SHADER],
        materials_upserted: vec![MAT],
        ..full_delta(s)
    }
}

fn ready() -> ProgramEntry {
    ProgramEntry::Ready(ProgramInfo {
        program: 1,
        blend: BlendMode::Mix,
        light: LightMode::Normal,
        uniforms: Vec::new(),
        samplers: Vec::new(),
        screen: None,
        vertex: false,
        time: false,
        maps: false,
        vertex_moves: true,
        alpha: None,
    })
}

/// Items the last walk emitted draws for.
fn drawn(a: &Applier) -> Vec<Id> {
    let mut ids: Vec<Id> = a
        .attach
        .iter()
        .filter(|x| x.would_emit)
        .map(|x| x.item)
        .collect();
    ids.sort_unstable();
    ids.dedup();
    ids
}

fn code_store() -> PayloadStore {
    let mut store = PayloadStore::default();
    store.shaders.insert(
        CODE,
        "shader_type canvas_item;\nvoid fragment() {}\n".into(),
    );
    store
}

#[test]
fn a_deferred_shader_omits_its_material_users_but_not_independent_descendants() {
    let s = material_scene(Vec::new());
    let d = material_delta(&s);
    let empty = PayloadStore::default();
    let mut a = applier();
    a.prepare(&s, &d);
    let mut needed = Vec::new();
    a.needed(&s, &d, &empty, &mut needed);
    assert_eq!(needed, vec![CODE], "the shader code is the needed set");
    assert_eq!(
        a.pending_shaders_held(&s, &empty).len(),
        1,
        "pending before the defer"
    );
    a.defer(CODE);
    assert!(
        a.pending_shaders_held(&s, &empty).is_empty(),
        "deferred code not held is not pending (no program can be defined)"
    );
    a.apply(&s, &d, &empty);
    let ids = drawn(&a);
    assert!(
        !ids.contains(&P),
        "the material's owner drew without its shader"
    );
    assert!(
        !ids.contains(&C1),
        "the inheriting child drew without its shader"
    );
    for keep in [G, C2, Q] {
        assert!(
            ids.contains(&keep),
            "independent item {keep} was not drawn: {ids:?}"
        );
    }
    assert!(
        a.shortcut_totals.contains_key("shader-unavailable-skipped"),
        "the omission is typed"
    );
    // A revisit with nothing arrived does nothing.
    assert!(!a.revisit(&s, &empty));
    // The code arrives (the client took it into the store): it is pending again, compiles before
    // the revisit, and one walk draws its users with the program.
    let store = code_store();
    let pending = a.pending_shaders_held(&s, &store);
    assert_eq!(pending.len(), 1, "arrived code is pending again");
    a.set_program(CODE, ready());
    assert!(a.revisit(&s, &store), "the arrival was not revisited");
    assert!(
        a.stats.why & Why::MATERIAL != 0,
        "the program did not re-walk the materials"
    );
    let ids = drawn(&a);
    for keep in [G, P, C1, C2, Q] {
        assert!(
            ids.contains(&keep),
            "item {keep} not drawn after the arrival: {ids:?}"
        );
    }
    assert_eq!(a.deferred_len(), 0);
    assert!(
        a.list.draws.iter().any(|d| d.program != BUILTIN_PROGRAM),
        "the owner draws with its program"
    );
}

#[test]
fn static_cache_waits_for_linking_shader() {
    static_shader_wait(false);
}

#[test]
fn static_cache_waits_for_deferred_shader() {
    static_shader_wait(true);
}

fn static_shader_wait(deferred: bool) {
    let mut s = material_scene(Vec::new());
    // The material owner lies outside the cache. Only C1 inherits it and C2 draws plain.
    s.items.get_mut(&G).unwrap().commands.list.clear();
    s.items.get_mut(&G).unwrap().material = Some(MAT);
    let p = s.items.get_mut(&P).unwrap();
    p.commands.list.clear();
    p.material = None;
    p.use_parent_material = true;
    let mut a = applier();
    a.cover_walk = false;
    super::static_cache_tests::cache(&mut a, &[P]);
    let mut store = code_store();
    if deferred {
        store.shaders.clear();
        a.defer(CODE);
    } else {
        a.mark_linking(CODE);
    }
    a.apply(&s, &material_delta(&s), &store);
    for _ in 0..=super::static_cache::STATIC_DEFER_FRAMES + 1 {
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 0);
        assert!(a.surfaces.is_none());
        assert_eq!(a.list.draws.len(), 2);
        a.list.consumed();
        a.apply(&s, &TxDelta::default(), &store);
    }
    a.list.consumed();
    a.set_program(CODE, ready());
    assert!(a.revisit(&s, &code_store()));
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_eq!(side.draws.len(), 2);
    assert_ne!(side.draws[0].program, 0);
    assert_eq!(side.draws[1].program, 0);
}

#[test]
fn static_cache_background_refresh_waits_for_link_or_releases_when_ineligible() {
    for stop in ["settle", "off", "order", "removed", "collision", "target"] {
        let mut s = material_scene(Vec::new());
        s.items.get_mut(&G).unwrap().commands.list.clear();
        let mut a = applier();
        a.cover_walk = false;
        super::static_cache_tests::background(&mut a);
        let store = code_store();
        // Add the material on refresh so the first picture needs no program.
        s.items.get_mut(&P).unwrap().material = None;
        a.apply(&s, &material_delta(&s), &store);
        let old = a.list.draws[0].texture;
        a.list.consumed();
        a.surfaces.as_mut().unwrap().consumed();
        s.items.get_mut(&P).unwrap().material = Some(MAT);
        a.mark_linking(CODE);
        assert!(a.invalidate_static(P));
        a.apply(&s, &material_delta(&s), &store);
        assert_eq!(a.static_copy_textures().next(), Some(old));
        assert_eq!(a.list.draws[0].texture, old);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        a.list.consumed();
        let mut d = TxDelta::default();
        match stop {
            "settle" => {
                a.set_program(CODE, ready());
                assert!(a.revisit(&s, &store));
                assert_eq!(a.static_cache.stats(P).unwrap().bakes, 2);
                let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
                assert_eq!(side.draws.len(), 3);
                assert_ne!(side.draws[0].program, 0);
                continue;
            }
            "off" => a.set_overrides(&[], &[]).unwrap(),
            "order" => {
                s.items.get_mut(&Q).unwrap().z_index = -1;
                d.items_upserted.push(Q);
            }
            "removed" => {
                s.items.get_mut(&G).unwrap().children.clear();
                d.items_upserted.push(G);
                d.items_removed = vec![P, C1, C2];
                for id in &d.items_removed {
                    s.items.remove(id);
                }
            }
            "collision" => {
                let mut it = s.items[&Q].clone();
                it.id = old;
                s.items.insert(old, it);
                d.items_upserted.push(old);
            }
            "target" => a.list.target.width += 1,
            _ => unreachable!(),
        }
        a.apply(&s, &d, &store);
        assert_eq!(a.static_copy_textures().next(), None, "{stop}");
        assert_eq!(a.surfaces.as_ref().unwrap().freed().len(), 1, "{stop}");
    }
}

#[test]
fn a_linking_program_omits_its_users_until_it_settles() {
    // J1: the adapter linked the program without reading its status. Until the link settles
    // nothing waits for it (it is not pending), its material's users are omitted like deferred
    // code (never shaderless), and the settle alone (no transaction) is revisited and drawn.
    let s = material_scene(Vec::new());
    let d = material_delta(&s);
    let store = code_store();
    let mut a = applier();
    a.prepare(&s, &d);
    assert_eq!(a.pending_shaders_held(&s, &store).len(), 1);
    a.mark_linking(CODE);
    assert!(a.is_linking(&CODE));
    assert!(
        a.pending_shaders_held(&s, &store).is_empty(),
        "a linking program is not pending (it would be defined twice)"
    );
    a.apply(&s, &d, &store);
    let ids = drawn(&a);
    assert!(
        !ids.contains(&P) && !ids.contains(&C1),
        "a linking program's users drew: {ids:?}"
    );
    for keep in [G, C2, Q] {
        assert!(ids.contains(&keep), "independent item {keep} was not drawn");
    }
    assert!(a.shortcut_totals.contains_key("shader-linking-skipped"));
    assert!(!a.shortcut_totals.contains_key("shader-unavailable-skipped"));
    assert!(!a.revisit(&s, &store), "nothing settled: no revisit");
    // The link settles between frames: the revisit draws the users with the program.
    a.set_program(CODE, ready());
    assert!(!a.is_linking(&CODE));
    assert!(a.revisit(&s, &store), "the settled link was not revisited");
    assert!(a.stats.why & Why::MATERIAL != 0);
    let ids = drawn(&a);
    for keep in [G, P, C1, C2, Q] {
        assert!(
            ids.contains(&keep),
            "item {keep} not drawn after the link: {ids:?}"
        );
    }
    assert!(a.list.draws.iter().any(|d| d.program != BUILTIN_PROGRAM));
    assert!(!a.revisit(&s, &store), "a second revisit has nothing to do");
}

#[test]
fn a_held_burst_omits_each_material_until_its_program_is_defined() {
    let mut s = material_scene(Vec::new());
    let template = s.items[&Q].clone();
    s.items.clear();
    s.shaders.clear();
    s.materials.clear();
    let ids: Vec<Id> = (100..114).collect();
    let canvases: Vec<_> = s.canvases.keys().copied().collect();
    for canvas in canvases {
        s.canvases.get_mut(&canvas).unwrap().items = ids.clone();
    }
    let mut store = PayloadStore::default();
    let mut hashes = Vec::new();
    for (k, id) in ids.iter().enumerate() {
        let hash = Hash([k as u8; 32]);
        hashes.push(hash);
        let mut sh = shader(Vec::new());
        sh.id = 300 + k as Id;
        sh.hash = Some(hash);
        let mut it = template.clone();
        it.id = *id;
        it.draw_index = *id as i64;
        it.material = Some(200 + k as Id);
        s.materials.insert(it.material.unwrap(), Material {
            id: it.material.unwrap(), origin: Origin::Created, status: EntryStatus::Ok,
            reason: None, version: 1, shader: Some(sh.id), params: Vec::new(),
        });
        s.shaders.insert(sh.id, sh);
        s.items.insert(*id, it);
        store.shaders.insert(hash, "shader_type canvas_item; void fragment() {}".into());
    }
    let d = TxDelta {
        shaders_upserted: s.shaders.keys().copied().collect(),
        materials_upserted: s.materials.keys().copied().collect(),
        ..full_delta(&s)
    };
    for apply_due in [false, true] {
        let mut a = applier();
        a.prepare(&s, &d);
        assert_eq!(a.pending_shaders_held(&s, &store).len(), 14);
        // The held state reuses the in-flight omission, before any GL link is begun.
        for hash in &hashes {
            a.mark_linking(*hash);
        }
        a.apply(&s, &d, &store);
        assert!(drawn(&a).is_empty());
        let (mut defined, mut revisits, mut dirty_batches) = (0, 0, 0);
        let empty = TxDelta::default();
        for batch in hashes.chunks(3) {
            if apply_due {
                a.prepare(&s, &empty);
            }
            for hash in batch {
                a.set_program(*hash, ready());
            }
            assert!(a.programs_dirty);
            dirty_batches += 1;
            defined += batch.len();
            if apply_due {
                assert!(!a.revisit(&s, &store), "a prepared transaction absorbs the batch");
                a.apply(&s, &empty, &store);
            } else {
                assert!(a.revisit(&s, &store));
                revisits += 1;
            }
            assert!(!a.programs_dirty, "each batch consumes its dirty flag once");
            assert_eq!(drawn(&a), ids[..defined]);
            assert!(!a.revisit(&s, &store), "a batch must be consumed only once");
        }
        assert_eq!(dirty_batches, 5);
        assert_eq!(revisits, if apply_due { 0 } else { 5 });
    }
}

#[test]
fn a_failed_link_draws_its_users_shaderless_and_a_prepared_transaction_takes_the_settle() {
    let s = material_scene(Vec::new());
    let d = material_delta(&s);
    let store = code_store();
    let mut a = applier();
    a.prepare(&s, &d);
    a.mark_linking(CODE);
    a.apply(&s, &d, &store);
    assert!(!drawn(&a).contains(&P));
    // A transaction is prepared when the link fails: the revisit declines, its apply draws the
    // users as a refused program does.
    let empty = TxDelta {
        seq: s.seq,
        ..TxDelta::default()
    };
    a.prepare(&s, &empty);
    a.set_program(
        CODE,
        ProgramEntry::Refused {
            reason: "gsw-shader-transpile",
            detail: "compile: link failed".into(),
        },
    );
    assert!(
        !a.revisit(&s, &store),
        "a prepared transaction absorbs the settle"
    );
    a.apply(&s, &empty, &store);
    let ids = drawn(&a);
    assert!(
        ids.contains(&P) && ids.contains(&C1),
        "a failed link omitted its users: {ids:?}"
    );
    assert!(a.list.draws.iter().all(|d| d.program == BUILTIN_PROGRAM));
}

#[test]
fn mark_linking_leaves_a_registered_program_alone() {
    let s = material_scene(Vec::new());
    let d = material_delta(&s);
    let store = code_store();
    let mut a = applier();
    a.prepare(&s, &d);
    a.set_program(CODE, ready());
    a.mark_linking(CODE);
    assert!(!a.is_linking(&CODE));
    a.apply(&s, &d, &store);
    assert!(drawn(&a).contains(&P));
}

#[test]
fn a_refused_program_still_draws_shaderless_unlike_an_unavailable_one() {
    // Compile refusal keeps its established semantics: the native receiver's shaderless material.
    let s = material_scene(Vec::new());
    let d = material_delta(&s);
    let store = code_store();
    let mut a = applier();
    a.prepare(&s, &d);
    a.set_program(
        CODE,
        ProgramEntry::Refused {
            reason: "gsw-shader-transpile",
            detail: "unsupported".into(),
        },
    );
    a.apply(&s, &d, &store);
    let ids = drawn(&a);
    assert!(
        ids.contains(&P) && ids.contains(&C1),
        "a refused program omitted its users"
    );
}

#[test]
fn a_deferred_screen_reading_shader_omits_its_own_draw() {
    let s = material_scene(vec![ShaderUse::ScreenTexture]);
    let d = material_delta(&s);
    let empty = PayloadStore::default();
    let mut a = applier();
    a.prepare(&s, &d);
    a.defer(CODE);
    a.apply(&s, &d, &empty);
    let ids = drawn(&a);
    assert!(!ids.contains(&P) && !ids.contains(&C1));
    assert!(ids.contains(&C2) && ids.contains(&Q));
}

#[test]
fn a_replacement_shader_draws_while_the_old_one_is_unavailable() {
    // The material moves to a shader whose code is held: the deferred one no longer decides.
    let mut s = material_scene(Vec::new());
    let d = material_delta(&s);
    let empty = PayloadStore::default();
    let mut a = applier();
    a.prepare(&s, &d);
    a.defer(CODE);
    a.apply(&s, &d, &empty);
    assert!(!drawn(&a).contains(&P));
    let other = Hash([0x52; 32]);
    let mut sh = shader(Vec::new());
    sh.id = SHADER + 1;
    sh.hash = Some(other);
    s.shaders.insert(SHADER + 1, sh);
    s.materials.get_mut(&MAT).unwrap().shader = Some(SHADER + 1);
    s.materials.get_mut(&MAT).unwrap().version = 2;
    s.seq += 1;
    let d2 = TxDelta {
        seq: s.seq,
        shaders_upserted: vec![SHADER + 1],
        materials_upserted: vec![MAT],
        ..TxDelta::default()
    };
    a.prepare(&s, &d2);
    a.set_program(other, ready());
    // The newest state names the old code no longer: it leaves the deferred set.
    assert_eq!(a.prune_deferred(|h| *h != CODE), 1);
    a.apply(&s, &d2, &empty);
    let ids = drawn(&a);
    assert!(
        ids.contains(&P) && ids.contains(&C1),
        "the replacement did not draw: {ids:?}"
    );
}

#[test]
fn prune_deferred_keeps_only_named_hashes() {
    let mut a = applier();
    a.defer(Hash([1; 32]));
    a.defer(Hash([2; 32]));
    assert_eq!(a.prune_deferred(|h| *h == Hash([2; 32])), 1);
    assert_eq!(
        a.deferred_hashes().copied().collect::<Vec<_>>(),
        vec![Hash([2; 32])]
    );
    assert_eq!(a.prune_deferred(|_| false), 1);
    assert_eq!(a.deferred_len(), 0);
}

/// `tex_scene` with C2 drawing texture 5 too (one payload, two users).
fn shared_tex_scene() -> (ResolvedState, PayloadStore, Hash) {
    let (mut s, store, h) = tex_scene();
    let cmds = s.items[&C1].commands.clone();
    s.items.get_mut(&C2).unwrap().commands = cmds;
    (s, store, h)
}

#[test]
fn a_restore_that_cannot_refetch_a_shared_texture_takes_it_out_of_residency() {
    let (s, full, h) = shared_tex_scene();
    let d = full_delta_tex(&s);
    let mut a = applier();
    a.prepare(&s, &d);
    a.apply(&s, &d, &full);
    let all = drawn(&a);
    assert!(all.contains(&C1) && all.contains(&C2));
    // The context was lost and the store evicted the payload meanwhile.
    let lost = PayloadStore::default();
    assert_eq!(a.restore_missing(&lost), vec![h]);
    assert_eq!(a.restore_unavailable(h), 1, "texture 5 leaves residency");
    assert!(
        !a.referenced_payload_hashes().contains(&h),
        "still resident"
    );
    assert!(
        a.restore_missing(&lost).is_empty(),
        "nothing left to refetch"
    );
    // No transaction prepared: a revisit re-lowers both users through the dependency path.
    assert!(a.revisit(&s, &lost), "the restore did not revisit");
    let ids = drawn(&a);
    assert!(
        !ids.contains(&C1) && !ids.contains(&C2),
        "a user drew stale contents: {ids:?}"
    );
    assert!(
        ids.contains(&G) && ids.contains(&Q),
        "the rest stopped drawing"
    );
    assert!(
        !a.revisit(&s, &lost),
        "a second revisit had something to do"
    );
    // The payload comes back (the entry is named again and fetched): both draw again.
    assert!(a.revisit(&s, &full));
    let ids = drawn(&a);
    assert!(ids.contains(&C1) && ids.contains(&C2));
    assert_eq!(a.deferred_len(), 0);
}

#[test]
fn a_restore_mark_with_a_transaction_prepared_waits_for_its_apply() {
    let (mut s, full, h) = shared_tex_scene();
    let d = full_delta_tex(&s);
    let mut a = applier();
    a.prepare(&s, &d);
    a.apply(&s, &d, &full);
    let lost = PayloadStore::default();
    // A transaction arrived while the context was lost (a move of Q).
    s.seq += 1;
    s.items.get_mut(&Q).unwrap().xform[4] += 5.0;
    let d2 = TxDelta {
        seq: s.seq,
        items_upserted: vec![Q],
        ..TxDelta::default()
    };
    a.prepare(&s, &d2);
    assert_eq!(a.restore_unavailable(h), 1);
    assert!(
        !a.revisit(&s, &lost),
        "an empty apply ran over the prepared transaction"
    );
    a.apply(&s, &d2, &lost);
    let ids = drawn(&a);
    assert!(
        !ids.contains(&C1) && !ids.contains(&C2),
        "a user drew stale contents: {ids:?}"
    );
    assert!(ids.contains(&Q));
}

/// The STS2 overlay's shape: `COLOR.a = threshold`.
const THRESHOLD_CODE: &str =
    "shader_type canvas_item;\nuniform float threshold : hint_range(0,1);\nvoid fragment() {\n COLOR.a = threshold;\n}\n";

/// A program for [`THRESHOLD_CODE`] (reading the screen, without mipmaps, when `screen`), its
/// facts derived from the code as an adapter derives them.
fn threshold_program(screen: bool) -> ProgramEntry {
    let meta = format!(
        r#"{{"blend":"mix","lightMode":"normal","uniforms":[{{"name":"threshold","type":"float","components":1,"instance":false,"integer":false,"unset":[0]}}],"samplers":[],"screenTexture":{}}}"#,
        if screen {
            r#"{"names":["s"],"mipmaps":false}"#
        } else {
            "null"
        }
    );
    let info = ProgramInfo::from_meta_json(1, &meta)
        .unwrap()
        .with_code(THRESHOLD_CODE);
    assert!(info.alpha.is_some(), "the fact is derived");
    ProgramEntry::Ready(info)
}

fn set_threshold(s: &mut ResolvedState, v: Option<f64>) {
    s.materials.get_mut(&MAT).unwrap().params = v
        .map(|v| Param {
            name: "threshold".into(),
            ty: VariantType::Float,
            value: ParamValue::Scalar(v),
        })
        .into_iter()
        .collect();
}

/// F-B: a material whose shader's final alpha is its `threshold` uniform draws nothing while the
/// uniform is 0 (unset: the default 0, or set): its draws leave the list (and, for a screen
/// reader, the copy before it), and a material change that raises it brings them back at the next
/// apply.
#[test]
fn a_zero_alpha_uniform_material_leaves_the_list_until_its_uniform_rises() {
    for screen in [false, true] {
        let uses = if screen {
            vec![ShaderUse::ScreenTexture]
        } else {
            Vec::new()
        };
        let mut s = material_scene(uses);
        let d = material_delta(&s);
        let mut store = PayloadStore::default();
        store.shaders.insert(CODE, THRESHOLD_CODE.into());
        let mut a = applier();
        a.prepare(&s, &d);
        a.set_program(CODE, threshold_program(screen));
        let programs = |a: &Applier| {
            a.list
                .draws
                .iter()
                .filter(|d| d.program != BUILTIN_PROGRAM)
                .count()
        };
        let st = a.apply(&s, &d, &store).clone();
        // P and C1 (which inherits the material) draw with the program; both are no-ops.
        let assembled = a
            .assembled_draws()
            .iter()
            .filter(|d| d.program != BUILTIN_PROGRAM)
            .count();
        assert_eq!(assembled, 2, "screen {screen}");
        assert_eq!((programs(&a), st.noop_draws), (0, 2), "screen {screen}");
        assert!(a.list.screen_ops.is_empty(), "no reader left, no copy");
        a.list.consumed();
        let mut off = applier();
        off.cover_walk = false;
        off.prepare(&s, &d);
        off.set_program(CODE, threshold_program(screen));
        off.apply(&s, &d, &store);
        assert_eq!(programs(&off), 2);
        assert_eq!(off.list.screen_ops.is_empty(), !screen);
        let mut no_noops = applier();
        no_noops.set_cover_noops(false);
        no_noops.prepare(&s, &d);
        no_noops.set_program(CODE, threshold_program(screen));
        assert_eq!(no_noops.apply(&s, &d, &store).noop_draws, 0);
        assert_eq!(programs(&no_noops), 2);
        // The material raises the uniform: drawn again, the table marked for the executor.
        for (v, shown) in [(Some(0.01), 2), (Some(0.0), 0), (Some(0.5), 2), (None, 0)] {
            set_threshold(&mut s, v);
            let delta = TxDelta {
                materials_upserted: vec![MAT],
                ..TxDelta::default()
            };
            a.prepare(&s, &delta);
            let st = a.apply(&s, &delta, &store).clone();
            assert_eq!(programs(&a), shown, "threshold {v:?} screen {screen}");
            assert_eq!(st.noop_draws, 2 - shown as u32);
            assert!(a.list.dirty.draws, "the executor sees the change");
            assert_eq!(a.list.screen_ops.is_empty(), !(screen && shown > 0));
            assert_eq!(st.expected_calls, a.list.merged_draw_count() as u32);
            a.list.consumed();
        }
    }
}

/// F-B: a builtin draw at self-modulate alpha 0 (which, unlike an inherited modulate under
/// 0.007, Godot still draws) leaves the list, and comes back with its alpha.
#[test]
fn a_zero_modulate_item_leaves_the_list_until_its_alpha_rises() {
    let mut s = base();
    let store = PayloadStore::default();
    let mut a = applier();
    let d = full_delta(&s);
    a.prepare(&s, &d);
    let n = a.apply(&s, &d, &store).emitted_draws;
    a.list.consumed();
    for (alpha, dropped) in [(0.0, 1), (0.3, 0), (0.0, 1)] {
        s.items.get_mut(&Q).unwrap().self_modulate[3] = alpha;
        let delta = TxDelta {
            items_upserted: vec![Q],
            ..TxDelta::default()
        };
        a.prepare(&s, &delta);
        let st = a.apply(&s, &delta, &store).clone();
        assert_eq!(
            (st.noop_draws, st.emitted_draws),
            (dropped, n - dropped),
            "alpha {alpha}"
        );
        a.list.consumed();
    }
}

/// A binding's interval proof follows material uniforms, sampler formats and code identity.
#[test]
fn range_zero_binding_becomes_live_after_each_input_changes() {
    let code = include_str!("fixtures/transition.gdshader");
    let mut s = material_scene(Vec::new());
    let (tex_state, mut store, texture_hash) = tex_scene();
    s.textures = tex_state.textures;
    store.shaders.insert(CODE, code.into());
    let info = ProgramInfo::from_meta_json(1, r#"{"blend":"mix","lightMode":"normal","uniforms":[{"name":"threshold","type":"float","components":1,"instance":false,"integer":false,"unset":[0]}],"samplers":[{"name":"transitionTex","filter":"linear","repeat":false}]}"#).unwrap().with_code(code);
    assert!(
        info.alpha.is_none(),
        "the product recognizer cannot prove this shader"
    );
    let threshold = |s: &mut ResolvedState, v| {
        set_threshold(s, v);
        s.materials.get_mut(&MAT).unwrap().params.push(Param {
            name: "transitionTex".into(),
            ty: VariantType::Rid,
            value: ParamValue::Tex(5),
        });
    };
    threshold(&mut s, None);
    let mut d = material_delta(&s);
    d.textures_upserted = vec![5];
    let mut a = applier();
    a.set_program(CODE, ProgramEntry::Ready(info.clone()));
    let check =
        |a: &mut Applier, s: &ResolvedState, d: &TxDelta, store: &PayloadStore, live: usize| {
            a.prepare(s, d);
            a.apply(s, d, store);
            assert_eq!(
                a.assembled_draws()
                    .iter()
                    .filter(|d| d.program != BUILTIN_PROGRAM)
                    .count(),
                2
            );
            assert_eq!(
                a.list
                    .draws
                    .iter()
                    .filter(|d| d.program != BUILTIN_PROGRAM)
                    .count(),
                live
            );
            assert_eq!(a.stats.noop_draws, (2 - live) as u32);
            assert!(a.cover_recheck(), "incremental and fresh walks agree");
            a.list.consumed();
        };
    check(&mut a, &s, &d, &store, 0);
    check(&mut a, &s, &TxDelta::default(), &store, 0);
    for (v, live) in [(0.5, 2), (0.0, 0), (0.08, 0), (0.09, 2), (0.0, 0)] {
        threshold(&mut s, Some(v));
        check(
            &mut a,
            &s,
            &TxDelta {
                materials_upserted: vec![MAT],
                ..TxDelta::default()
            },
            &store,
            live,
        );
    }
    // The id and dimensions stay the same: the format alone invalidates the proof.
    let float_hash = Hash([8; 32]);
    store.textures.insert(
        float_hash,
        payloads::texture_rgba16f("RGBAH", 8, 8, &vec![0; 8 * 8 * 8])
            .unwrap()
            .unwrap(),
    );
    for (hash, format, live) in [(float_hash, "RGBAH", 2), (texture_hash, "RGBA8", 0)] {
        let t = s.textures.get_mut(&5).unwrap();
        t.hash = Some(hash);
        t.format = Some(format.into());
        t.version += 1;
        check(
            &mut a,
            &s,
            &TxDelta {
                textures_upserted: vec![5],
                ..TxDelta::default()
            },
            &store,
            live,
        );
    }
    // New program code with identical binding values must not inherit a cached zero.
    let hash = Hash([9; 32]);
    store
        .shaders
        .insert(hash, "void fragment() { COLOR.a = 1.0; }".into());
    s.shaders.get_mut(&SHADER).unwrap().hash = Some(hash);
    a.set_program(
        hash,
        ProgramEntry::Ready(info.with_code("void fragment() { COLOR.a = 1.0; }")),
    );
    check(
        &mut a,
        &s,
        &TxDelta {
            shaders_upserted: vec![SHADER],
            ..TxDelta::default()
        },
        &store,
        2,
    );
}

#[test]
fn binding_release_and_reuse_ignore_hash_seed() {
    let mut s = material_scene(Vec::new());
    let commands = s.items[&P].commands.clone();
    let material = s.materials[&MAT].clone();
    let ids: Vec<_> = s.items.keys().copied().collect();
    for &id in &ids {
        let mid = MAT + id;
        s.materials.insert(mid, Material { id: mid, ..material.clone() });
        let item = s.items.get_mut(&id).unwrap();
        item.material = Some(mid);
        item.use_parent_material = false;
        item.commands = commands.clone();
    }
    let store = code_store();
    let mut a = applier();
    let mut b = applier();
    for applier in [&mut a, &mut b] {
        applier.set_program(CODE, ready());
        applier.apply(&s, &material_delta(&s), &store);
    }
    assert_eq!(a.binding_slots.len(), ids.len());
    assert_eq!(format!("{:?}", a.list), format!("{:?}", b.list));

    // RandomState seeds each map independently. Explicitly find a different iteration order
    // so the regression exercises the bug rather than occasionally choosing the same order.
    let order = |a: &Applier| a.binding_slots.keys().copied().collect::<Vec<_>>();
    for _ in 0..128 {
        if order(&a) != order(&b) {
            break;
        }
        b.binding_slots = a.binding_slots.iter().map(|(&k, &v)| (k, v)).collect();
    }
    assert_ne!(order(&a), order(&b), "need differently seeded binding maps");

    // Release all keys in one transaction, then reuse every freed slot in another walk.
    // Both the release report/dirty ranges and the later draw-slot assignment must agree.
    for material in [None, Some(())] {
        for &id in &ids {
            s.items.get_mut(&id).unwrap().material = material.map(|_| MAT + id);
        }
        s.seq += 1;
        let delta = TxDelta { items_upserted: ids.clone(), ..TxDelta::default() };
        for applier in [&mut a, &mut b] {
            applier.list.consumed();
            applier.apply(&s, &delta, &store);
        }
        assert_eq!(a.bindings_changed, b.bindings_changed);
        assert_eq!(a.free_slots, b.free_slots);
        assert_eq!(a.binding_keys, b.binding_keys);
        assert_eq!(format!("{:?}", a.list), format!("{:?}", b.list));
    }
}
