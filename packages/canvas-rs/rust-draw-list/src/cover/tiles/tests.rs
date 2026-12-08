use super::*;
use crate::cover::ProgramFacts;
use crate::{opacity::Opacity, Item, Target};

struct Facts(Opacity);

impl CoverFacts for Facts {
    fn opacity(&self, _: u32) -> Option<&Opacity> {
        Some(&self.0)
    }

    fn program(&self, _: u32) -> ProgramFacts {
        ProgramFacts::UNKNOWN
    }
}

fn list(positions: impl IntoIterator<Item = [f32; 2]>, indices: Vec<u32>) -> DrawList {
    let mut list = DrawList::new(Target::default());
    list.items.push(Item {
        xform: super::super::IDENTITY,
        modulate: [1.0; 4],
        ..Item::default()
    });
    list.vertices
        .extend(positions.into_iter().map(|pos| Vertex {
            pos,
            color: [1.0; 4],
            ..Vertex::default()
        }));
    list.draws.push(Draw {
        index_count: indices.len() as u32,
        blend: Blend::Mix as u32,
        ..Draw::default()
    });
    list.indices = indices;
    list
}

fn next(seed: &mut u32) -> u32 {
    *seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
    *seed >> 8
}

fn assert_same_memo(actual: &OwnerMemo, expected: &OwnerMemo) {
    assert_eq!(
        bytemuck::bytes_of(&actual.draw),
        bytemuck::bytes_of(&expected.draw)
    );
    assert_eq!(actual.rel, expected.rel);
    assert_eq!(actual.attrs, expected.attrs);
    assert_eq!(actual.placed.len(), expected.placed.len());
    for (a, b) in actual.placed.iter().zip(&expected.placed) {
        assert_eq!(a.map(f64::to_bits), b.map(f64::to_bits));
    }
    assert_eq!(actual.twin, expected.twin);
    assert_eq!(actual.signs, expected.signs);
    assert_eq!(actual.opacity, expected.opacity);
    assert_eq!(actual.cells, expected.cells);
    assert_eq!(actual.valid, expected.valid);
    assert_eq!(actual.misses, expected.misses);
    assert_eq!(actual.drift.to_bits(), expected.drift.to_bits());
    assert_eq!(actual.born, expected.born);
    assert_eq!(actual.still, expected.still);
}

#[test]
fn attribute_diagnostics_compare_with_the_original_row_bits() {
    let facts = Facts(Opacity::from_uniform_map(1, 1, true));
    let mut list = list([[0.0, 0.0], [1.0, 0.0], [0.0, 1.0]], vec![0, 1, 2]);
    let mut twins = Twins::default();
    let mut memo = OwnerMemo::of(&list, 0, &facts, vec![], 0, (DRIFT, 1), &mut twins).unwrap();
    memo.capture_diagnostic_rows(&list);

    list.items.push(list.items[0]);
    list.items[0].xform[4] = 1.0;
    list.vertices[0].item = 1;
    list.vertices[0].uv[1] = -0.0;
    list.vertices[0].color[3] = 0.5;
    let mut counts = [0; HOLD_ATTRIBUTE_REASONS.len()];
    assert_eq!(
        memo.holds(&list, 0, &facts, Some(&mut counts)),
        Err(HoldFailure::Attributes),
    );
    assert_eq!(counts, [1, 1, 1, 1]);

    list.items[1].modulate[0] = 0.0;
    assert_eq!(
        memo.holds(&list, 0, &facts, Some(&mut counts)),
        Err(HoldFailure::Attributes),
    );
    assert_eq!(counts, [2, 2, 2, 1]);
}

#[test]
fn positional_refresh_matches_full_refill() {
    let facts = Facts(Opacity::from_uniform_map(1, 1, true));
    let mut twins = Twins::default();
    let mut seed = 11;
    for _ in 0..128 {
        let x = (next(&mut seed) % 100) as f32 * 0.125;
        let y = (next(&mut seed) % 100) as f32 * 0.125;
        let base = list(
            [
                [x, y],
                [x + 4.0, y],
                [x, y + 0.25],
                [x, y + 0.25],
                [x + 4.0, y],
                [x + 4.0, y + 0.25],
            ],
            (0..6).collect(),
        );
        let memo = |twins: &mut Twins| {
            OwnerMemo::of(&base, 0, &facts, vec![2, 5], 1, (DRIFT, 7), twins).unwrap()
        };
        let near = (next(&mut seed) % 15 + 1) as f32 / 32.0;
        let beyond = (next(&mut seed) % 31 + 1) as f32 / 32.0 + DRIFT as f32;
        let alpha = (next(&mut seed) % 32) as f32 / 32.0;
        let cases = [
            (None, near, 0.0, 1.0),
            (Some(HoldFailure::Drift), beyond, 0.0, 1.0),
            (Some(HoldFailure::Sign), near, -0.5, 1.0),
            (Some(HoldFailure::Modulate), near, 0.0, alpha),
        ];
        for (reason, shift, flip, alpha) in cases {
            let mut moved = base.clone();
            moved.items[0].xform[4] += shift;
            moved.items[0].modulate[3] = alpha;
            moved.vertices[2].pos[1] += flip;
            moved.vertices[3].pos[1] += flip;
            let mut partial = memo(&mut twins);
            assert_eq!(partial.holds(&moved, 0, &facts, None).err(), reason);
            let mut full = memo(&mut twins);
            assert!(partial.reposition(&moved, 0, &mut twins));
            assert!(full.refill(&moved, 0, &facts, &mut twins));
            assert_same_memo(&partial, &full);

            let key = owner_key(&base, 0).unwrap();
            let mut walk = TileWalk::default();
            walk.memo.insert(key, (7, memo(&mut twins)));
            walk.serial = 8;
            let held = reason.is_none();
            assert_eq!(
                walk.owner_cells(&moved, 0, &facts, &PxRect::EMPTY, key),
                held
            );
            assert_eq!(walk.replaced, u32::from(!held));
            let (seen, actual) = walk.memo.remove(&key).unwrap();
            assert_eq!(seen, 8);
            if held {
                let mut anchored = memo(&mut twins);
                anchored.misses = 0;
                assert_same_memo(&actual, &anchored);
            } else {
                full.misses = 2;
                full.valid = false;
                full.cells.clear();
                assert_same_memo(&actual, &full);
            }
        }
    }
}

#[test]
fn positional_miss_checks_the_rest_of_the_memo_before_reusing_it() {
    let facts = Facts(Opacity::from_uniform_map(1, 1, true));
    let mut twins = Twins::default();
    let mut base = list(
        [
            [0.0, 0.0],
            [4.0, 0.0],
            [0.0, 4.0],
            [0.0, 4.0],
            [4.0, 0.0],
            [4.0, 4.0],
        ],
        (0..6).collect(),
    );
    base.items.push(base.items[0]);
    base.vertices[5].item = 1;
    let memo =
        |twins: &mut Twins| OwnerMemo::of(&base, 0, &facts, vec![], 1, (DRIFT, 7), twins).unwrap();
    let mut check = |change: fn(&mut DrawList), refills| {
        let mut moved = base.clone();
        moved.items[0].xform[4] = 2.0;
        change(&mut moved);
        let mut actual = memo(&mut twins);
        assert_eq!(
            actual.holds(&moved, 0, &facts, None),
            Err(HoldFailure::Drift)
        );
        assert!(!actual.reposition(&moved, 0, &mut twins));

        let key = owner_key(&base, 0).unwrap();
        let mut walk = TileWalk::default();
        walk.memo.insert(key, (7, memo(&mut twins)));
        walk.serial = 8;
        assert!(!walk.owner_cells(&moved, 0, &facts, &PxRect::EMPTY, key));
        assert_eq!(walk.replaced, 1);
        let mut expected = memo(&mut twins);
        expected.misses = 2;
        expected.valid = false;
        assert_eq!(expected.refill(&moved, 0, &facts, &mut twins), refills);
        if refills {
            assert_same_memo(&walk.memo[&key].1, &expected);
        } else {
            assert!(!walk.memo.contains_key(&key));
        }
    };
    check(|l| l.draws[0].msdf[0] = -0.0, true);
    check(|l| l.vertices[5].pos = l.vertices[0].pos, true); // New twins.
    check(|l| l.vertices[3].pos[0] += 1.0, true); // A seam opened.
    check(|l| l.vertices[5].color[3] = 0.5, true);
    check(|l| l.indices[5] = 4, true);
    check(|l| l.items.truncate(1), true); // A full refill uses the identity for a missing row.
    check(|l| l.vertices.truncate(5), false);
    check(
        |l| l.vertices[5].pos[0] = super::super::FAR as f32 * 2.0,
        false,
    );
}

#[test]
fn reused_twin_scratch_matches_first_bit_identical_index() {
    let facts = Facts(Opacity::from_uniform_map(1, 1, true));
    let mut twins = Twins::default();
    let mut seed = 3;
    for _ in 0..128 {
        let positions = [[0.0, 0.0], [-0.0, 0.0], [0.0, -0.0]]
            .into_iter()
            .chain((0..60).map(|_| [(next(&mut seed) % 7) as f32, (next(&mut seed) % 7) as f32]))
            .collect::<Vec<_>>();
        let mut indices = vec![0, 1, 2];
        for _ in 0..(next(&mut seed) % 64 + 1) {
            indices.extend((0..3).map(|_| next(&mut seed) % positions.len() as u32));
        }
        // Move one index to the front so later calls need different first indices.
        let last = indices.len() - 1;
        indices.swap(0, last);
        let list = list(positions, indices);
        let memo = OwnerMemo::of(&list, 0, &facts, vec![], 0, (DRIFT, 0), &mut twins).unwrap();

        let pos_bits = |i: u32| list.vertices[i as usize].pos.map(f32::to_bits);
        let expected: Vec<u32> = list
            .indices
            .iter()
            .map(|&i| {
                list.indices
                    .iter()
                    .position(|&j| pos_bits(i) == pos_bits(j))
                    .unwrap() as u32
            })
            .collect();
        assert_eq!(memo.twin, expected);
    }
}
