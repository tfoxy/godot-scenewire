use super::geom::{self, Xform};
use super::payloads::MeshGeometry;
use crate::state::Skeleton;

use crate::state::{Item, ParentKind, ResolvedState, TxDelta};

// Godot passes inverse(canvas) * final_transform to the mesh instance.
// Compose the chain from the canvas down, excluding the canvas itself.
pub(super) fn item_transform(state: &ResolvedState, item: &Item) -> Xform {
    if item.use_identity_transform {
        return geom::IDENTITY;
    }
    let mut chain = Vec::new();
    let mut parent = item.parent;
    while let Some(p) = parent.filter(|p| p.kind != ParentKind::Canvas) {
        let Some(node) = state.items.get(&p.id) else {
            break;
        };
        chain.push(&node.xform);
        if chain.len() > state.items.len() {
            break;
        }
        parent = node.parent;
    }
    let parent = chain
        .into_iter()
        .rev()
        .fold(geom::IDENTITY, |a, b| geom::mul(&a, b));
    geom::mul(&parent, &item.xform)
}

pub(super) fn binding<'a>(state: &'a ResolvedState, item: &Item) -> Option<(&'a Skeleton, Xform)> {
    Some((
        state.skeletons.get(&item.skeleton?)?,
        item_transform(state, item),
    ))
}

pub(super) fn changed(
    state: &ResolvedState,
    delta: &TxDelta,
    it: &Item,
    old: &super::Lowered,
) -> bool {
    let Some((id, xf)) = old.skin else {
        return old.skinnable && it.skeleton.is_some();
    };
    it.skeleton != Some(id)
        || delta.skeletons_removed.binary_search(&id).is_ok()
        || delta.skeletons_upserted.binary_search(&id).is_ok()
        || (!delta.items_upserted.is_empty() && item_transform(state, it) != xf)
}

const USE_2D_VERTICES: i64 = 1 << 25;
const USE_8_BONE_WEIGHTS: i64 = 1 << 27;

impl MeshGeometry {
    pub fn has_2d_skin(&self) -> bool {
        self.layout.format & USE_2D_VERTICES != 0 && !self.buffers[2].is_empty()
    }

    /// Positions in mesh space, before the draw transform and vertex shader.
    /// A failed inverse or non-finite result invalidates the whole mesh command.
    pub fn bent_positions(&self, pose: &Skeleton, item: &Xform) -> Option<Vec<[f32; 2]>> {
        let stride = if self.layout.format & USE_8_BONE_WEIGHTS != 0 {
            32
        } else {
            16
        };
        bend(pose, item, &self.positions, &self.buffers[2], stride)
    }
}

// renderer_rd/shaders/skeleton.glsl, 2D branch. The last row of the weighted
// matrix is (0,0,sum), so T's translation is weighted too, even for a zero
// pair of fetched rows. Eight-slot surfaces only change the byte offsets.
fn bend(
    pose: &Skeleton,
    item: &Xform,
    points: &[[f32; 2]],
    bytes: &[u8],
    stride: usize,
) -> Option<Vec<[f32; 2]>> {
    let base: &Xform = pose.floats.get(..6)?.try_into().ok()?;
    // Rounding in the product can give a singular base a nonzero determinant.
    for xf in [base, item] {
        let det = xf[0] * xf[3] - xf[1] * xf[2];
        if det == 0. || !det.is_finite() {
            return None;
        }
    }
    let t = geom::mul(&geom::affine_inverse(item), base);
    let inverse = geom::affine_inverse(&t);
    if !inverse.iter().all(|v| v.is_finite()) || bytes.len() != points.len() * stride {
        return None;
    }
    let mut bent = Vec::with_capacity(points.len());
    for (&point, skin) in points.iter().zip(bytes.chunks_exact(stride)) {
        let read = |i| u16::from_le_bytes([skin[i], skin[i + 1]]);
        let mut m = [0.; 6];
        let mut sum = 0.;
        for offset in [0, 2, 4, 6] {
            let w = f32::from(read(stride / 2 + offset)) / 65535.;
            sum += w;
            let start = (usize::from(read(offset)) + 1) * 6;
            if let Some(bone) = pose.floats.get(start..start + 6) {
                for (v, b) in m.iter_mut().zip(bone) {
                    *v += w * b;
                }
            }
        }
        let mut weighted = t;
        weighted[4] *= sum;
        weighted[5] *= sum;
        let matrix = geom::mul(&geom::mul(&weighted, &m), &inverse);
        let p = geom::xform_point(&matrix, point);
        if !p.iter().all(|v| v.is_finite()) {
            return None;
        }
        bent.push(p);
    }
    Some(bent)
}

#[cfg(test)]
mod tests {
    use super::*;
    use geom::IDENTITY;

    fn pose(base: Xform) -> Skeleton {
        Skeleton {
            id: 1,
            bones: 2,
            floats: [base, IDENTITY, [0., 1., -1., 0., 3., 4.]].concat(),
        }
    }

    fn skin(data: &[u16]) -> Vec<u8> {
        data.iter().flat_map(|v| v.to_le_bytes()).collect()
    }

    #[test]
    fn translated_base_weights_the_whole_matrix() {
        let pose = pose([1., 0., 0., 1., 10., 20.]);
        let item = [1., 0., 0., 1., 2., 5.];
        // T translates by (8,15). At (10,16), bone 1 maps (2,1) to (2,6).
        // One third of (10,16) + one third of (10,21), including T's origin.
        let bytes = skin(&[0, 1, 0, 0, 21845, 21845, 0, 0]);
        let p = bend(&pose, &item, &[[10., 16.]], &bytes, 16).unwrap()[0];
        assert!(
            (p[0] - 20. / 3.).abs() < 1e-5 && (p[1] - 37. / 3.).abs() < 1e-5,
            "{p:?}"
        );
    }

    #[test]
    fn eight_slots_use_the_first_four_at_each_vertex() {
        let bytes = skin(&[
            0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 65535, 65535, 0, 0, 0, 99, 0, 0, 0, 1, 1, 1, 1, 65535,
            0, 0, 0, 65535, 0, 0, 0,
        ]);
        let pts = bend(
            &pose(IDENTITY),
            &IDENTITY,
            &[[2., 1.], [7., 8.]],
            &bytes,
            32,
        );
        assert_eq!(pts.unwrap(), [[2., 6.], [0., 0.]]);
    }

    #[test]
    fn invalid_inverse_or_overflow_rejects_the_surface() {
        let bytes = skin(&[1, 0, 0, 0, 65535, 0, 0, 0]);
        let point = [[1., 2.]];
        assert!(bend(&pose([0.; 6]), &IDENTITY, &point, &bytes, 16).is_none());
        assert!(bend(&pose(IDENTITY), &[0.; 6], &point, &bytes, 16).is_none());
        let mut large = pose(IDENTITY);
        large.floats[14] = f32::MAX;
        assert!(bend(&large, &IDENTITY, &point, &bytes, 16).is_none());
    }
}

#[cfg(test)]
mod replay {
    use super::super::{geom, payloads::PayloadStore, Applier, Viewport};
    use crate::validate::{Accepted, Options, Validator};
    use crate::wire;

    fn receiver() -> Applier {
        Applier::new(Viewport {
            width: 256,
            height: 256,
            clear: [0.; 4],
            global_xform: geom::IDENTITY,
            cull_mask: u32::MAX,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        })
    }

    #[test]
    fn pose_and_merged_patches_match_sequential_apply() {
        let data = include_bytes!("../../../protocol/golden-24/canvas2d/skeletons.rs24");
        let spans = wire::split_records(data, 24).unwrap();
        for skip in [&[][..], &[2], &[2, 3, 4], &[5], &[7], &[6, 7, 8]] {
            let mut v =
                Validator::new(spans[0].bytes(data), spans[0].offset, Options::new(24)).unwrap();
            let mut store = PayloadStore::default();
            let mut a = receiver();
            let mut merged = receiver();
            let mut count = 0;
            for span in &spans[1..] {
                let rec = span.bytes(data);
                if !matches!(v.accept(rec, span.offset).unwrap(), Accepted::Transaction) {
                    continue;
                }
                store.accept_transaction(&v, rec).unwrap();
                let st = v.state();
                a.list.consumed();
                a.apply(st, v.delta(), &store);
                let body = &a.items[&1].lowered;
                let expected = [40., 72., 80., 80., 84., 88., 32., 44., 48., 64.][count];
                assert_eq!(body.verts[1].pos[0], expected);
                assert_eq!(body.rect[2], expected);
                if count == 1 {
                    assert_eq!(a.stats.relowered_in_place, 1);
                    assert!(!a.list.dirty.vertices.is_empty());
                    assert!(a.list.dirty.indices.is_empty());
                    assert!(!a.list.dirty.draws);
                }
                if count == 3 {
                    assert_eq!(a.stats.relowered, 0);
                }
                count += 1;
                merged.prepare(st, v.delta());
                if !skip.contains(&count) {
                    merged.apply(st, v.delta(), &store);
                    let got = &merged.items[&1].lowered;
                    assert_eq!(got.rect, body.rect);
                    assert_eq!(got.verts, body.verts);
                    assert_eq!(merged.list.indices, a.list.indices);
                    assert_eq!(merged.list.draws, a.list.draws);
                }
            }
            assert_eq!(count, 10);
        }
    }

    use super::super::{lower, payloads::MeshGeometry};
    use crate::state::{Command, Id, Parent, ParentKind, ResolvedState, TxDelta};

    fn fixture() -> (Validator, PayloadStore) {
        let data = include_bytes!("../../../protocol/golden-24/canvas2d/skeletons.rs24");
        let spans = wire::split_records(data, 24).unwrap();
        let mut v =
            Validator::new(spans[0].bytes(data), spans[0].offset, Options::new(24)).unwrap();
        let mut store = PayloadStore::default();
        let rec = spans[1].bytes(data);
        v.accept(rec, spans[1].offset).unwrap();
        store.accept_transaction(&v, rec).unwrap();
        (v, store)
    }

    fn scene(root: Id) -> (ResolvedState, TxDelta, PayloadStore) {
        let (v, store) = fixture();
        let mut st = v.state().clone();
        let mut delta = v.delta().clone();
        st.canvases.get_mut(&1).unwrap().items = vec![root];
        st.items.get_mut(&1).unwrap().xform = geom::IDENTITY;
        if root == 1 {
            st.items.remove(&2);
            delta.items_upserted = vec![1];
            delta.items_commands = vec![1];
        } else {
            let parent = st.items.get_mut(&2).unwrap();
            parent.children = vec![1];
            parent.commands.list.clear();
            parent.skeleton = None;
            parent.use_identity_transform = false;
            parent.xform = geom::IDENTITY;
            st.items.get_mut(&1).unwrap().parent = Some(Parent {
                kind: ParentKind::Item,
                id: 2,
            });
        }
        (st, delta, store)
    }

    #[test]
    fn singular_base_before_item_composition() {
        let (mut st, delta, store) = scene(1);
        st.items.get_mut(&1).unwrap().xform = [3., 0., 0., 7., 0., 0.];
        let floats = &mut st.skeletons.get_mut(&7).unwrap().floats;
        floats[..6].copy_from_slice(&[1., 1., 3., 3., 0., 0.]);
        for bone in floats[6..].chunks_exact_mut(6) {
            bone.copy_from_slice(&geom::IDENTITY);
        }
        let mut a = receiver();
        a.apply(&st, &delta, &store);
        let body = &a.items[&1].lowered;
        assert!(body.draws.is_empty());
        assert_eq!(body.rect, [0.; 4]);
        assert_eq!(body.mesh_deps, [1]);
        st.skeletons.get_mut(&7).unwrap().floats[..6].copy_from_slice(&geom::IDENTITY);
        a.apply(
            &st,
            &TxDelta {
                skeletons_upserted: vec![7],
                ..Default::default()
            },
            &store,
        );
        assert_eq!(a.items[&1].lowered.draws.len(), 1);
    }

    fn frozen_scene(root: Id) -> (Applier, ResolvedState, TxDelta, PayloadStore) {
        let (st, delta, store) = scene(root);
        let mut a = receiver();
        a.apply(&st, &delta, &store);
        a.set_overrides(
            &[root],
            &[
                1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 1., 0., 0., 0., 0.,
            ],
        )
        .unwrap();
        a.refresh_overrides(&st, &store);
        assert_eq!(a.items[&1].lowered.verts[1].pos[0], 40.);
        (a, st, delta, store)
    }

    fn check_frozen_scale(root: Id) {
        let (mut a, mut st, _, store) = frozen_scene(root);
        let held = a.paint_digest();
        st.items.get_mut(&root).unwrap().xform[0] = 2.;
        a.apply(
            &st,
            &TxDelta {
                items_upserted: vec![root],
                ..Default::default()
            },
            &store,
        );
        assert_eq!(a.paint_digest(), held);
    }

    #[test]
    fn frozen_item_scale_holds_pose() {
        check_frozen_scale(1);
    }

    #[test]
    fn frozen_ancestor_scale_holds_pose() {
        check_frozen_scale(2);
    }

    fn change_pose(a: &mut Applier, st: &mut ResolvedState, store: &PayloadStore) {
        st.skeletons.get_mut(&7).unwrap().floats[10] += 20.;
        a.apply(
            st,
            &TxDelta {
                skeletons_upserted: vec![7],
                ..Default::default()
            },
            store,
        );
    }

    #[test]
    fn a_bent_mesh_first_requests_lighting_when_its_drawn_bounds_reach_the_light() {
        let (mut st, mut delta, mut store) = scene(1);
        let (lights, _) = super::super::lighting_tests::scene();
        let mut light = lights.lights.values().next().unwrap().clone();
        light.canvas = 1;
        light.floats[4] = 50.;
        light.floats[5] = 8.;
        super::super::maps_tests::image(&mut st, &mut store, light.texture);
        delta.textures_upserted.push(light.texture);
        delta.lights_upserted.push(light.id);
        st.lights.insert(light.id, light);
        let mut a = super::super::lighting_tests::receiver(3);
        a.apply(&st, &delta, &store);
        assert_eq!(a.items[&1].lowered.rect[2], 40.);
        assert!(!a.wants_builtin(false));
        assert!(a.list.draw_lighting[0].is_none());
        a.list.consumed();
        change_pose(&mut a, &mut st, &store);
        assert!(a.items[&1].lowered.rect[2] > 50.);
        assert!(a.wants_builtin(false));
        assert!(a.list.draw_lighting[0].is_some());
    }

    #[test]
    fn frozen_pose_patch_holds_pose() {
        let (mut a, mut st, _, store) = frozen_scene(1);
        let held = a.paint_digest();
        change_pose(&mut a, &mut st, &store);
        assert_eq!(a.paint_digest(), held);
    }

    #[test]
    fn mesh_refresh_preserves_frozen_pose() {
        let (mut a, mut st, _, store) = frozen_scene(1);
        change_pose(&mut a, &mut st, &store);
        st.meshes.get_mut(&1).unwrap().version += 1;
        a.apply(
            &st,
            &TxDelta {
                meshes_upserted: vec![1],
                ..Default::default()
            },
            &store,
        );
        assert_eq!(a.items[&1].lowered.verts[1].pos[0], 40.);
    }

    #[test]
    fn unfreeze_catches_up_to_pose_on_empty_delta() {
        let (mut a, mut st, delta, store) = frozen_scene(1);
        change_pose(&mut a, &mut st, &store);
        a.set_overrides(&[], &[]).unwrap();
        a.apply(&st, &TxDelta::default(), &store);
        let mut fresh = receiver();
        fresh.apply(&st, &delta, &store);
        assert_eq!(a.paint_digest(), fresh.paint_digest());
    }

    #[test]
    fn alpha_drop_updates_skinned_clip_after_ancestor_scale() {
        use crate::apply::ablation::{apply_web, Ablation};
        let (mut st, mut delta, store) = scene(2);
        let mut child = st.items[&1].clone();
        child.id = 3;
        child.parent = Some(Parent {
            kind: ParentKind::Item,
            id: 1,
        });
        child.skeleton = None;
        child.xform[4] = 37.;
        st.items.insert(3, child);
        delta.items_upserted.push(3);
        delta.items_commands.push(3);
        let clip = st.items.get_mut(&1).unwrap();
        clip.children = vec![3];
        clip.self_modulate[3] = 0.;
        clip.clip = true;
        clip.custom_rect = false;
        let mut a = receiver();
        let mut selector = Ablation::parse("drop:alpha0").unwrap();
        apply_web(&mut selector, &st, &delta, &store, &mut a);
        for _ in 0..2 {
            apply_web(&mut selector, &st, &TxDelta::default(), &store, &mut a);
        }
        st.items.get_mut(&2).unwrap().xform[0] = 2.;
        apply_web(
            &mut selector,
            &st,
            &TxDelta {
                items_upserted: vec![2],
                ..Default::default()
            },
            &store,
            &mut a,
        );
        let mut fresh = receiver();
        apply_web(
            &mut Ablation::parse("drop:alpha0").unwrap(),
            &st,
            &delta,
            &store,
            &mut fresh,
        );
        assert_eq!(fresh.list.draws[0].scissor, [0, 0, 72, 32]);
        assert_eq!(a.list.draws[0].scissor, fresh.list.draws[0].scissor);
    }

    struct Mixed<'a>(&'a MeshGeometry);
    impl lower::Tables for Mixed<'_> {
        fn texture_draw(&self, _: Id) -> lower::TexDraw {
            lower::TexDraw::White
        }
        fn mesh(&self, _: Id) -> Option<(Vec<&MeshGeometry>, geom::Rect)> {
            Some((vec![self.0], [0., 0., 32., 32.]))
        }
        fn multimesh(&self, _: Id) -> Option<lower::MultimeshDraw> {
            Some(lower::MultimeshDraw {
                mesh: Some(1),
                count: 1,
                rect: [0., 0., 32., 32.],
                key: 1,
            })
        }
        fn particles(&self, id: Id) -> Option<lower::MultimeshDraw> {
            self.multimesh(id)
        }
    }

    #[test]
    fn only_mesh_bends_and_invalid_poses_recover() {
        let (v, store) = fixture();
        let mut st = v.state().clone();
        let mut a = receiver();
        a.apply(&st, v.delta(), &store);
        let mut cached = receiver();
        cached
            .set_overrides(
                &[1],
                &[
                    1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
                ],
            )
            .unwrap();
        cached.apply(&st, v.delta(), &store);
        assert_eq!(cached.static_cache.stats(1).unwrap().bakes, 1);
        st.skeletons.get_mut(&7).unwrap().floats[10] = 44.;
        cached.apply(
            &st,
            &TxDelta {
                skeletons_upserted: vec![7],
                ..Default::default()
            },
            &store,
        );
        assert_eq!(cached.items[&1].lowered.verts[1].pos[0], 76.);
        st.skeletons.get_mut(&7).unwrap().floats[10] = 8.;
        let mut surface = a.meshes.drawn(1, &store).unwrap().0[0].clone();
        let it = &st.items[&1];
        let mut commands = it.commands.clone();
        commands.list.extend([
            Command::Multimesh {
                multimesh: 1,
                tex: None,
            },
            Command::Particles {
                particles: 1,
                tex: None,
            },
        ]);
        let lower = |s: &MeshGeometry| {
            lower::lower_commands(
                &commands,
                &Mixed(s),
                Default::default(),
                Default::default(),
                super::binding(&st, it),
                |_| None,
            )
        };
        let mixed = lower(&surface);
        assert_eq!(mixed.draws.len(), 3);
        assert_eq!(
            mixed
                .verts
                .iter()
                .skip(1)
                .step_by(3)
                .map(|v| v.pos[0])
                .collect::<Vec<_>>(),
            [40., 32., 32.]
        );
        surface.layout.format &= !super::USE_2D_VERTICES;
        assert_eq!(lower(&surface).verts[1].pos[0], 32.);

        let pose = TxDelta {
            skeletons_upserted: vec![7],
            ..Default::default()
        };
        let item = TxDelta {
            items_upserted: vec![1],
            ..Default::default()
        };
        for (i, t) in [[0.; 6], geom::IDENTITY].into_iter().enumerate() {
            st.items.get_mut(&1).unwrap().xform = t;
            a.apply(&st, &item, &store);
            assert_eq!(a.items[&1].lowered.draws.len(), i);
        }
        for (scale, n) in [(0., 0), (1., 1), (f32::MAX, 0), (1., 1)] {
            let p = &mut st.skeletons.get_mut(&7).unwrap().floats;
            p[0] = if scale == 0. { 0. } else { 1. };
            p[6] = scale;
            a.apply(&st, &pose, &store);
            let l = &a.items[&1].lowered;
            assert_eq!(l.draws.len(), n);
            assert_eq!(l.mesh_deps, [1]);
            if n == 0 {
                assert_eq!(l.rect, [0.; 4]);
            }
        }
        // The rest box is offscreen. The pose reaches back into the viewport.
        st.items.get_mut(&1).unwrap().xform[4] = -100.;
        a.apply(&st, &item, &store);
        let hidden = a.list.draws.len();
        st.skeletons.get_mut(&7).unwrap().floats[10] = 120.;
        a.apply(&st, &pose, &store);
        assert_eq!(a.list.draws.len(), hidden + 1);
        st.skeletons.get_mut(&7).unwrap().floats[10] = 8.;
        a.apply(&st, &pose, &store);
        assert_eq!(a.list.draws.len(), hidden);
    }

    #[test]
    fn ancestor_motion_and_reused_skeleton_id() {
        let (v, store) = fixture();
        let mut st = v.state().clone();
        st.canvases.get_mut(&1).unwrap().items = vec![2];
        let parent = st.items.get_mut(&2).unwrap();
        parent.children = vec![1];
        parent.xform = geom::IDENTITY;
        st.items.get_mut(&1).unwrap().parent = Some(crate::state::Parent {
            kind: crate::state::ParentKind::Item,
            id: 2,
        });
        let mut a = receiver();
        let mut b = receiver();
        for r in [&mut a, &mut b] {
            r.apply(&st, v.delta(), &store);
            assert_eq!(r.items[&1].lowered.verts[1].pos[0], 40.);
        }
        st.items.get_mut(&2).unwrap().xform[0] = 2.;
        let moved = TxDelta {
            items_upserted: vec![2],
            ..Default::default()
        };
        for r in [&mut a, &mut b] {
            r.apply(&st, &moved, &store);
            assert_eq!(r.items[&1].lowered.verts[1].pos[0], 36.);
        }
        let mut pose = st.skeletons.remove(&7).unwrap();
        for id in [1, 2] {
            let it = st.items.get_mut(&id).unwrap();
            it.skeleton = None;
        }
        let removed = TxDelta {
            items_upserted: vec![1, 2],
            skeletons_removed: vec![7],
            ..Default::default()
        };
        a.apply(&st, &removed, &store);
        assert_eq!(a.items[&1].lowered.verts[1].pos[0], 32.);
        b.prepare(&st, &removed);
        pose.bones += 1;
        pose.floats.extend(geom::IDENTITY);
        pose.floats[10] = 64.;
        st.skeletons.insert(7, pose);
        st.items.get_mut(&1).unwrap().skeleton = Some(7);
        let added = TxDelta {
            items_upserted: vec![1],
            skeletons_upserted: vec![7],
            ..Default::default()
        };
        for r in [&mut a, &mut b] {
            r.prepare(&st, &added);
            r.apply(&st, &added, &store);
            assert_eq!(r.items[&1].lowered.verts[1].pos[0], 64.);
        }
        assert_eq!(a.list.vertices, b.list.vertices);
        assert_eq!(a.list.indices, b.list.indices);
        assert_eq!(a.list.draws, b.list.draws);
    }
}
