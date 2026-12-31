use super::static_background::*;
use super::*;
use render_stream_core as fixture_core;
use render_stream_core::apply::static_cache::StaticReason;
include!("../../../rs-core/src/apply/ablation_fixture.rs");

fn scene() -> (Planner, ResolvedState) {
    let rect = rect_cmds([0., 0., 64., 32.], WHITE);
    let mut ancestor = item(5, ON_ROOT, Commands::default());
    ancestor.children = vec![10];
    let mut background = item(
        10,
        Parent {
            kind: ParentKind::Item,
            id: 5,
        },
        rect.clone(),
    );
    background.children = vec![11];
    let st = state_with(vec![
        ancestor,
        background,
        item(
            11,
            Parent {
                kind: ParentKind::Item,
                id: 10,
            },
            rect.clone(),
        ),
        item(20, ON_ROOT, rect),
    ]);
    let mut p = Planner::new();
    p.enable_test_background();
    (p, st)
}

impl Planner {
    pub(in crate::plan) fn enable_test_background(&mut self) {
        self.begin_session(&mut OpBuf::default(), WHITE, IDENTITY, 1);
        let mut bg = Box::<Background>::default();
        bg.enabled = true;
        bg.begin(
            [64, 32],
            IDENTITY,
            RootView {
                canvas_cull_mask: 1,
                snap_2d: [false, true],
                clear_color: WHITE,
            },
        );
        bg.marked = vec![10];
        self.background = Some(bg);
    }

    pub(in crate::plan) fn pending_ticket(&self) -> Option<u64> {
        self.background.as_ref()?.held.as_ref()?.pending
    }
}

fn plan(p: &mut Planner, st: &ResolvedState) -> Vec<u32> {
    let mut ops = OpBuf::default();
    let payloads = Payloads {
        provided: &HashMap::new(),
        library: &HashMap::new(),
        dynamic: &DynamicMeshes::default(),
        multimeshes: &MmStore::default(),
        particle_emits: &[],
    };
    p.full_scan = true;
    p.apply(st, &payloads, &mut ops, &mut Vt::default())
        .unwrap();
    p.plan_background(st, &mut ops);
    ops.words
}

fn ticket(words: &[u32]) -> u64 {
    let n = words.len();
    assert_eq!(words[n - 27], ops::BackgroundOp::Bake as u32);
    u64::from(words[n - 2]) | (u64::from(words[n - 1]) << 32)
}

fn apply(p: &mut Planner, st: &ResolvedState) -> Vec<u32> {
    let mut words = plan(p, st);
    if p.pending_ticket().is_some() {
        let mut ops = OpBuf::default();
        assert!(p.report_background(ticket(&words), true, &mut ops));
        words.extend(ops.words);
    }
    words
}

fn cache(p: &Planner) -> &StaticCache {
    &p.background.as_ref().unwrap().cache
}

fn show(words: &[u32]) -> bool {
    words.ends_with(&[ops::BackgroundOp::Show as u32])
}

#[test]
fn pending_bake_does_not_publish_before_draw_report() {
    let (mut p, mut st) = scene();
    let words = plan(&mut p, &st);
    assert!(!show(&words));
    assert_eq!(cache(&p).totals().bakes, 0);
    assert_eq!(cache(&p).stats(10).unwrap().state, StaticState::Pending);
    let mut ops = OpBuf::default();
    let first = ticket(&words);
    let current = ticket(&plan(&mut p, &st));
    assert_ne!(first, current);
    assert!(!p.report_background(first, true, &mut ops));
    assert!(ops.words.is_empty());
    assert!(p.report_background(current, true, &mut ops));
    assert_eq!(ops.words, [ops::BackgroundOp::Show as u32]);
    assert!(!p.report_background(current, false, &mut ops));
    assert_eq!(ops.words, [ops::BackgroundOp::Show as u32]);
    assert_eq!(cache(&p).totals().bakes, 1);
    assert_eq!(cache(&p).stats(10).unwrap().state, StaticState::Baked);

    st.items.get_mut(&5).unwrap().xform[4] = 1.;
    let refresh = plan(&mut p, &st);
    assert!(!show(&refresh));
    assert!(!refresh.contains(&(ops::BackgroundOp::Release as u32)));
    assert_eq!(cache(&p).totals().bakes, 1);
    assert!(p.report_background(ticket(&refresh), true, &mut ops));
    assert!(show(&ops.words));
    assert_eq!(cache(&p).totals().bakes, 2);
}

#[test]
fn failed_draw_restores_live_and_does_not_count_as_a_bake() {
    let (mut p, st) = scene();
    let failed = ticket(&plan(&mut p, &st));
    let mut ops = OpBuf::default();
    assert!(p.report_background(failed, false, &mut ops));
    assert!(!show(&ops.words));
    assert_eq!(
        &ops.words[..4],
        &[
            Op::ItemSetParent as u32,
            RidRef::Item(p.items[&10].handle).word(),
            RidRef::Item(p.items[&5].handle).word(),
            ops::BackgroundOp::Release as u32
        ]
    );
    assert_eq!(cache(&p).totals().bakes, 0);
    assert_eq!(cache(&p).totals().target_texels, 0);
    assert_eq!(p.owned_rids(), 4);
    assert_eq!(p.background.as_ref().unwrap().failed_draws, 1);
    assert!(show(&apply(&mut p, &st)));
    assert_eq!(cache(&p).totals().bakes, 1);
}

#[test]
fn removed_root_cannot_publish_a_late_draw_even_after_id_reuse() {
    let (mut p, mut st) = scene();
    let old = ticket(&plan(&mut p, &st));
    let mut ops = OpBuf::default();
    // The removal can be accepted before the next apply.
    p.background.as_mut().unwrap().removed(10);
    assert!(p.report_background(old, true, &mut ops));
    assert!(ops.words.contains(&(ops::BackgroundOp::Release as u32)));
    assert!(!show(&ops.words));
    assert_eq!(cache(&p).totals().bakes, 0);
    let retired = ticket(&plan(&mut p, &st));
    let prior = st.clone();
    st.items.remove(&11);
    st.items.remove(&10);
    st.items.get_mut(&5).unwrap().children.clear();
    assert!(plan(&mut p, &st).contains(&(ops::BackgroundOp::Release as u32)));
    assert!(!p.report_background(retired, true, &mut ops));
    p.background.as_mut().unwrap().marked = vec![10];
    let replacement = ticket(&plan(&mut p, &prior));
    assert!(!p.report_background(retired, true, &mut ops));
    assert!(p.report_background(replacement, true, &mut ops));
    assert_eq!(cache(&p).totals().bakes, 1);
}

#[test]
fn prefix_requires_proven_order_at_each_ancestor() {
    let (mut p, mut st) = scene();
    st.items.get_mut(&20).unwrap().draw_index = 5;
    assert!(!show(&apply(&mut p, &st)));
    assert_eq!(
        cache(&p).stats(10).unwrap().reason,
        Some(StaticReason::NotPrefix)
    );
    // A higher z proves order even with an ambiguous sibling tie.
    st.items.get_mut(&20).unwrap().z_index = 1;
    assert!(show(&apply(&mut p, &st)));
    st.items.get_mut(&5).unwrap().commands = rect_cmds([0., 0., 2., 2.], WHITE);
    assert!(apply(&mut p, &st).contains(&(ops::BackgroundOp::Release as u32)));
    st.items.get_mut(&10).unwrap().behind = true;
    assert!(show(&apply(&mut p, &st)));
}

#[test]
fn held_tree_reconciles_live_properties_but_only_rebakes_for_structure_and_environment() {
    let (mut p, mut st) = scene();
    let first = apply(&mut p, &st);
    let h = p.background.as_ref().unwrap().held.as_ref().unwrap();
    let canvas = h.canvas.word();
    assert!(first
        .windows(4)
        .any(|w| w == [ops::BackgroundOp::Bake as u32, canvas, 64, 32]));
    assert!(show(&first));
    assert_eq!(cache(&p).totals().target_texels, 64 * 32);
    assert_eq!(p.owned_rids(), 6);
    assert!(apply(&mut p, &st).is_empty());
    st.items.get_mut(&11).unwrap().xform[4] = 4.;
    st.items.get_mut(&20).unwrap().xform[4] = 5.;
    let changes = apply(&mut p, &st);
    assert_eq!(changes.len(), 16);
    assert!(!show(&changes));
    assert_eq!(cache(&p).totals().bakes, 1);
    st.items.get_mut(&11).unwrap().draw_index += 1;
    let refresh = apply(&mut p, &st);
    assert!(show(&refresh));
    assert!(refresh
        .windows(2)
        .any(|w| w == [ops::BackgroundOp::Bake as u32, canvas]));
    assert!(!refresh.contains(&(ops::BackgroundOp::Release as u32)));
    assert_eq!(
        cache(&p)
            .stats(10)
            .unwrap()
            .last_invalidation
            .unwrap()
            .reason,
        InvalidationReason::Structure
    );
    st.items.get_mut(&5).unwrap().xform[4] = 20.;
    assert!(show(&apply(&mut p, &st)));
    assert_eq!(
        cache(&p)
            .stats(10)
            .unwrap()
            .last_invalidation
            .unwrap()
            .reason,
        InvalidationReason::AncestorEnvironment
    );
    let root = RidRef::Item(p.items[&10].handle).word();
    let parent = RidRef::Item(p.items[&5].handle).word();
    let mut ops = OpBuf::default();
    p.release_background(&mut ops);
    assert_eq!(
        &ops.words[..4],
        &[
            Op::ItemSetParent as u32,
            root,
            parent,
            ops::BackgroundOp::Release as u32
        ]
    );
    assert_eq!(p.owned_rids(), 4);
    assert!(cache(&p).is_empty());
    assert_eq!(cache(&p).totals().target_texels, 0);
}

#[test]
fn movement_inside_releases_immediately_and_outermost_mark_owns_the_hold() {
    let (mut p, st) = scene();
    p.background.as_mut().unwrap().marked = vec![10, 11, 20];
    assert!(show(&apply(&mut p, &st)));
    assert!(cache(&p).stats(11).is_none());
    assert_eq!(
        cache(&p).stats(20).unwrap().reason,
        Some(StaticReason::NotPrefix)
    );
    let mut ops = OpBuf::default();
    p.redraw_movement_rows([(20, IDENTITY, None, true)].into_iter(), &mut ops);
    assert_eq!(p.private_root(), Some(10));
    p.redraw_movement_rows([(11, IDENTITY, None, true)].into_iter(), &mut ops);
    assert!(ops.words.contains(&(ops::BackgroundOp::Release as u32)));
    assert!(!show(&apply(&mut p, &st)));
    assert!(cache(&p).stats(10).is_none());
    p.redraw_movement_rows(std::iter::empty(), &mut ops);
    assert!(show(&apply(&mut p, &st)));
}

#[test]
fn changed_order_size_and_enclosing_copy_run_live_until_eligible() {
    let (mut p, mut st) = scene();
    p.delivery.max_texture_side = Some(63);
    assert!(!show(&apply(&mut p, &st)));
    assert_eq!(
        cache(&p).stats(10).unwrap().reason,
        Some(StaticReason::TooLarge)
    );
    p.delivery.max_texture_side = Some(64);
    assert!(show(&apply(&mut p, &st)));
    st.items.get_mut(&20).unwrap().z_index = -1;
    assert!(apply(&mut p, &st).contains(&(ops::BackgroundOp::Release as u32)));
    assert_eq!(
        cache(&p).stats(10).unwrap().reason,
        Some(StaticReason::NotPrefix)
    );
    st.items.get_mut(&20).unwrap().z_index = 0;
    st.items.get_mut(&5).unwrap().copy_to_backbuffer = Some([0.; 4]);
    assert!(!show(&apply(&mut p, &st)));
    assert_eq!(
        cache(&p).stats(10).unwrap().reason,
        Some(StaticReason::EnclosingGroup)
    );
    st.items.get_mut(&5).unwrap().copy_to_backbuffer = None;
    assert!(show(&apply(&mut p, &st)));
}

#[test]
fn removed_root_then_new_root_and_dispose_free_the_private_canvas() {
    let (mut p, mut st) = scene();
    assert!(show(&apply(&mut p, &st)));
    st.items.remove(&11);
    st.items.remove(&10);
    st.items.get_mut(&5).unwrap().children.clear();
    let removed = apply(&mut p, &st);
    assert!(removed.contains(&(ops::BackgroundOp::Release as u32)));
    assert!(cache(&p).is_empty());
    assert_eq!(p.owned_rids(), 2);
    p.background.as_mut().unwrap().marked = vec![20];
    assert!(show(&apply(&mut p, &st)));
    assert_eq!(p.private_root(), Some(20));
    let mut ops = OpBuf::default();
    let owned = p.owned_rids();
    assert_eq!(p.dispose(&mut ops), owned);
    assert_eq!(ops.words[0], ops::BackgroundOp::Release as u32);
    assert_eq!(p.owned_rids(), 0);
    assert!(cache(&p).is_empty());
}

#[test]
fn repeated_refreshes_use_the_shared_thrash_guard() {
    let (mut p, mut st) = scene();
    for frame in 0..4 {
        st.items.get_mut(&5).unwrap().xform[5] = frame as f32;
        assert!(show(&apply(&mut p, &st)));
    }
    st.items.get_mut(&5).unwrap().xform[5] = 5.;
    assert!(apply(&mut p, &st).contains(&(ops::BackgroundOp::Release as u32)));
    assert_eq!(
        cache(&p).stats(10).unwrap().reason,
        Some(StaticReason::Thrash)
    );
    assert_eq!(cache(&p).totals().target_texels, 0);
}

#[test]
fn frozen_visibility_and_z_keep_the_original_draw_boundary() {
    let (mut p, mut st) = scene();
    st.items.get_mut(&11).unwrap().z_index = 2;
    st.items.get_mut(&20).unwrap().z_index = 3;
    assert!(show(&apply(&mut p, &st)));
    st.items.get_mut(&10).unwrap().visible = false;
    st.items.get_mut(&11).unwrap().z_index = 0;
    assert!(!show(&apply(&mut p, &st)));
    assert_eq!(p.private_root(), Some(10));
    st.items.get_mut(&20).unwrap().z_index = 1;
    assert!(apply(&mut p, &st).contains(&(ops::BackgroundOp::Release as u32)));
    assert_eq!(
        cache(&p).stats(10).unwrap().reason,
        Some(StaticReason::NotPrefix)
    );
}

#[test]
fn backbuffer_dependency_cannot_span_the_private_canvas() {
    let (mut p, mut st) = scene();
    st.items.get_mut(&10).unwrap().copy_to_backbuffer = Some([0.; 4]);
    assert!(show(&apply(&mut p, &st)));
    add_reader(&mut st, 20);
    assert!(apply(&mut p, &st).contains(&(ops::BackgroundOp::Release as u32)));
    assert_eq!(
        cache(&p).stats(10).unwrap().reason,
        Some(StaticReason::BackbufferCrossing)
    );
}

fn add_reader(st: &mut ResolvedState, id: Id) {
    st.shaders.insert(
        1,
        Shader {
            id: 1,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            mode: Some(ShaderMode::CanvasItem),
            source: None,
            hash: None,
            payload_bytes: 0,
            builtin: None,
            process: None,
            uses: vec![ShaderUse::ScreenTexture],
            default_textures: vec![],
        },
    );
    st.materials.insert(
        1,
        Material {
            id: 1,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            shader: Some(1),
            params: vec![],
        },
    );
    st.items.get_mut(&id).unwrap().material = Some(1);
}

fn check_later_reader(own: bool, late: bool) {
    let (mut p, mut st) = scene();
    st.items.get_mut(&10).unwrap().copy_to_backbuffer = Some([0.; 4]);
    let mut canvas = root();
    canvas.id = 2;
    canvas.layer = 1;
    let parent = Parent {
        kind: ParentKind::Canvas,
        id: 2,
    };
    let rect = Some([0., 0., 8., 4.]);
    if !own {
        let mut copy = item(21, parent, Commands::default());
        copy.copy_to_backbuffer = rect;
        canvas.items.push(copy.id);
        st.items.insert(copy.id, copy);
    }
    st.canvases.insert(2, canvas);
    if late {
        assert!(show(&apply(&mut p, &st)));
    }
    let mut reader = item(22, parent, rect_cmds([8., 4., 16., 8.], WHITE));
    if own {
        reader.copy_to_backbuffer = rect;
    }
    st.canvases.get_mut(&2).unwrap().items.push(reader.id);
    st.items.insert(reader.id, reader);
    add_reader(&mut st, 22);
    let words = apply(&mut p, &st);
    assert_eq!(
        cache(&p).stats(10).unwrap().reason,
        Some(StaticReason::BackbufferCrossing)
    );
    assert_eq!(p.private_root(), None);
    if late {
        assert!(words.contains(&(ops::BackgroundOp::Release as u32)));
    }
}

#[test]
fn later_canvas_partial_copy_before_reader() {
    check_later_reader(false, false);
}

#[test]
fn later_canvas_partial_copy_on_reader() {
    check_later_reader(true, false);
}

#[test]
fn later_canvas_partial_copy_before_late_reader() {
    check_later_reader(false, true);
}

#[test]
fn later_canvas_partial_copy_on_late_reader() {
    check_later_reader(true, true);
}

#[test]
fn covered_reader_is_live_until_it_can_be_baked_visible() {
    let (mut p, mut st) = scene();
    add_reader(&mut st, 11);
    p.skip_readers = Some(Box::default());
    p.skip_viewport = [0, 0, 64, 32];
    p.skip_cull_mask = 1;
    let covered = plan(&mut p, &st);
    assert!(p.skip_readers.as_ref().unwrap().hidden.contains_key(&11));
    assert!(!p.items[&11].visible);
    assert!(
        p.pending_ticket().is_none(),
        "hidden reader included in bake"
    );
    assert!(!show(&covered));

    st.items.get_mut(&20).unwrap().xform[4] = 64.;
    let revealed = apply(&mut p, &st);
    assert!(p.skip_readers.as_ref().unwrap().hidden.is_empty());
    assert!(p.items[&11].visible);
    assert!(show(&revealed));
    assert_eq!(cache(&p).stats(10).unwrap().bakes, 1);

    st.items.get_mut(&20).unwrap().xform[4] = 0.;
    assert!(plan(&mut p, &st).contains(&(ops::BackgroundOp::Release as u32)));
    assert!(p.pending_ticket().is_none());
}

#[test]
fn background_snap_follows_the_granted_root_view_or_inherits_the_owner() {
    for granted in [true, false] {
        let (mut p, mut st) = scene();
        let view = p.background.as_ref().unwrap().view.unwrap();
        p.begin_root_view(&mut OpBuf::default(), granted.then_some(view));
        if granted {
            st.root_view = Some(RootView {
                snap_2d: [true, false],
                ..view
            });
        }
        let words = plan(&mut p, &st);
        ticket(&words);
        let snap = &words[words.len() - 6..words.len() - 4];
        assert_eq!(snap, if granted { [1, 0] } else { [2, 2] });
    }
}
