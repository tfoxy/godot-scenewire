//! `canvas2d` root view, through the planner's operations. The sessions here have no items, so the
//! root view's operations are the whole stream.

use super::globals::tests::Receiver;
use super::*;
use render_stream_core::state::RootView;

const START: RootView = RootView {
    canvas_cull_mask: u32::MAX,
    snap_2d: [false, false],
    clear_color: [0.0, 0.0, 0.0, 1.0],
};

const FOUND: FoundRootView = FoundRootView {
    canvas_cull_mask: 5,
    snap_2d: [false, true],
};

fn clear(ops: &mut OpBuf, color: [f32; 4]) {
    ops.op(Op::SetDefaultClearColor, 1);
    ops.fs(&color);
}

fn mask(ops: &mut OpBuf, cull_mask: u32) {
    ops.op(Op::ViewportSetCanvasCullMask, 1);
    ops.i64(cull_mask as i64);
}

fn snap(ops: &mut OpBuf, snap: [bool; 2]) {
    ops.op(Op::ViewportSetSnap2d, 2);
    ops.i64(snap[0] as i64);
    ops.i64(snap[1] as i64);
}

fn words(build: impl FnOnce(&mut OpBuf)) -> Vec<u32> {
    let mut ops = OpBuf::default();
    build(&mut ops);
    ops.words
}

/// A receiver at the start of a session with the grant, past its first transaction.
fn started() -> Receiver {
    let mut r = Receiver::new();
    r.p.set_found_root_view(FOUND);
    r.p.begin_root_view(&mut OpBuf::default(), Some(START));
    r.st.root_view = Some(START);
    r.apply_ops();
    r
}

/// The operations of a transaction that states `view`.
fn apply(r: &mut Receiver, view: RootView) -> (Vec<u32>, u64) {
    r.st.root_view = Some(view);
    let ops = r.apply_ops().0;
    (ops.words, ops.rs_calls)
}

fn disposed(r: &mut Receiver) -> Vec<u32> {
    let mut ops = OpBuf::default();
    r.p.dispose(&mut ops);
    ops.words
}

#[test]
fn the_session_start_sets_the_snap_flags() {
    let mut r = Receiver::new();
    let mut ops = OpBuf::default();
    r.p.begin_root_view(
        &mut ops,
        Some(RootView {
            snap_2d: [true, false],
            ..START
        }),
    );
    assert_eq!(ops.words, words(|o| snap(o, [true, false])));
    assert_eq!(ops.rs_calls, 2);
}

#[test]
fn an_unchanged_root_view_is_no_operation() {
    let mut r = started();
    assert_eq!(apply(&mut r, START), (vec![], 0));
}

#[test]
fn a_changed_clear_colour_alone_sets_the_clear_colour() {
    let mut r = started();
    let color = [0.25, 0.5, 0.75, 1.0];
    let view = RootView {
        clear_color: color,
        ..START
    };
    assert_eq!(apply(&mut r, view), (words(|o| clear(o, color)), 1));
    assert_eq!(apply(&mut r, view), (vec![], 0));
}

#[test]
fn a_changed_cull_mask_alone_sets_the_mask_and_moves_the_skip_proofs() {
    let mut r = started();
    let view = RootView {
        canvas_cull_mask: 3,
        ..START
    };
    assert_eq!(apply(&mut r, view), (words(|o| mask(o, 3)), 1));
    assert_eq!(r.p.skip_cull_mask, 3);
    assert_eq!(apply(&mut r, view), (vec![], 0));
}

#[test]
fn a_changed_snap_flag_alone_sets_both_flags_in_one_operation() {
    let mut r = started();
    let view = RootView {
        snap_2d: [false, true],
        ..START
    };
    assert_eq!(apply(&mut r, view), (words(|o| snap(o, [false, true])), 2));
    let view = RootView {
        snap_2d: [true, true],
        ..START
    };
    assert_eq!(apply(&mut r, view), (words(|o| snap(o, [true, true])), 2));
}

#[test]
fn dispose_puts_back_the_found_mask_and_snap_flags_once() {
    let mut r = started();
    let view = RootView {
        canvas_cull_mask: 3,
        snap_2d: [true, false],
        clear_color: [1.0; 4],
    };
    apply(&mut r, view);
    // The clear colour is the process's and stays.
    assert_eq!(
        disposed(&mut r),
        words(|o| {
            mask(o, FOUND.canvas_cull_mask);
            snap(o, FOUND.snap_2d);
        })
    );
    assert_eq!(disposed(&mut r), Vec::<u32>::new());
}

#[test]
fn a_session_without_the_grant_has_no_root_view_operations() {
    let mut r = Receiver::with_grant(false);
    r.p.set_found_root_view(FOUND);
    let mut ops = OpBuf::default();
    r.p.begin_root_view(&mut ops, None);
    assert!(ops.words.is_empty());
    r.apply_ops();
    assert_eq!(
        apply(
            &mut r,
            RootView {
                canvas_cull_mask: 3,
                ..START
            }
        ),
        (vec![], 0)
    );
    assert_eq!(disposed(&mut r), Vec::<u32>::new());
}

#[test]
fn the_ablation_viewport_follows_the_root_view() {
    let mut r = started();
    let mut viewport = render_stream_core::apply::Viewport {
        width: 4,
        height: 4,
        clear: START.clear_color,
        global_xform: render_stream_core::apply::geom::IDENTITY,
        cull_mask: START.canvas_cull_mask,
        format: gsw_canvas_draw_list::Format::Rgb10A2,
    };
    r.st.root_view = Some(RootView {
        canvas_cull_mask: 3,
        clear_color: [1.0; 4],
        ..START
    });
    r.p.follow_root_view(&r.st, Some(&mut viewport));
    assert_eq!((viewport.cull_mask, viewport.clear), (3, [1.0; 4]));
}

#[test]
fn a_session_without_the_grant_after_one_with_it_puts_the_snap_flags_back() {
    let mut r = started();
    let mut ops = OpBuf::default();
    r.p.begin_root_view(&mut ops, None);
    // The cull mask is the new session's, which its start has set.
    assert_eq!(ops.words, words(|o| snap(o, FOUND.snap_2d)));
    let mut again = OpBuf::default();
    r.p.begin_root_view(&mut again, None);
    assert_eq!(again.words, Vec::<u32>::new());
    assert_eq!(disposed(&mut r), Vec::<u32>::new());
}
