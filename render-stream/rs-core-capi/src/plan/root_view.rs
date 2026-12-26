//! `canvas2d` root view (render-stream.md "Canvas 2D"): the clear colour, canvas cull mask and 2D
//! snap flags of the host's root viewport, applied to the receiver's viewport. The session states
//! the first values and every transaction the current ones; only a change becomes an operation.
//! Disposing puts back the cull mask and snap flags the receiver had, and a later session without
//! the grant puts back the snap flags. The clear colour belongs to the whole process and stays.

use super::Planner;
use crate::ops::{Op, OpBuf};
use render_stream_core::state::{ResolvedState, RootView};

/// The cull mask and snap flags of the receiver's viewport before any session.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct FoundRootView {
    pub canvas_cull_mask: u32,
    /// Transforms, then vertices.
    pub snap_2d: [bool; 2],
}

fn set_snap(ops: &mut OpBuf, snap: [bool; 2]) {
    // viewport_set_snap_2d_transforms_to_pixel and viewport_set_snap_2d_vertices_to_pixel
    ops.op(Op::ViewportSetSnap2d, 2);
    ops.i64(snap[0] as i64);
    ops.i64(snap[1] as i64);
}

fn set_cull_mask(ops: &mut OpBuf, cull_mask: u32) {
    ops.op(Op::ViewportSetCanvasCullMask, 1);
    ops.i64(cull_mask as i64);
}

impl Planner {
    pub(crate) fn set_found_root_view(&mut self, found: FoundRootView) {
        self.found_root_view = Some(found);
    }

    /// After `begin_session()`, which has set the clear colour and the cull mask. `granted` is the
    /// session's root view under `canvas2d`; a session without the grant passes `None` and gets no
    /// operation per transaction or at dispose. Here it gets one only after a session with the grant,
    /// whose snap flags nothing else would take back.
    pub(crate) fn begin_root_view(&mut self, ops: &mut OpBuf, granted: Option<RootView>) {
        let held = std::mem::replace(&mut self.root_view, granted);
        let snap = match (granted, held, self.found_root_view) {
            (Some(view), _, _) => view.snap_2d,
            (None, Some(_), Some(found)) => found.snap_2d,
            _ => return,
        };
        let ops_before = ops.rs_calls;
        set_snap(ops, snap);
        self.rs_calls += (ops.rs_calls - ops_before) as i64;
    }

    /// The operations for what the transaction's root view changes.
    pub(super) fn apply_root_view(&mut self, st: &ResolvedState, ops: &mut OpBuf) {
        let (Some(applied), Some(view)) = (self.root_view, st.root_view) else {
            return;
        };
        if view.clear_color.map(f32::to_bits) != applied.clear_color.map(f32::to_bits) {
            ops.op(Op::SetDefaultClearColor, 1);
            ops.fs(&view.clear_color);
        }
        if view.canvas_cull_mask != applied.canvas_cull_mask {
            set_cull_mask(ops, view.canvas_cull_mask);
            // The skip proofs hold for one mask.
            self.skip_cull_mask = view.canvas_cull_mask;
        }
        if view.snap_2d != applied.snap_2d {
            set_snap(ops, view.snap_2d);
        }
        self.root_view = Some(view);
    }

    /// Puts back what the receiver had.
    pub(super) fn restore_root_view(&mut self, ops: &mut OpBuf) {
        if self.root_view.take().is_none() {
            return;
        }
        if let Some(found) = self.found_root_view {
            set_cull_mask(ops, found.canvas_cull_mask);
            set_snap(ops, found.snap_2d);
        }
    }

    /// The ablation projection culls and clears for itself, so it follows the root view.
    pub(super) fn follow_root_view(
        &self,
        st: &ResolvedState,
        viewport: Option<&mut render_stream_core::apply::Viewport>,
    ) {
        if let (Some(_), Some(view), Some(viewport)) = (self.root_view, st.root_view, viewport) {
            viewport.clear = view.clear_color;
            viewport.cull_mask = view.canvas_cull_mask;
        }
    }
}
