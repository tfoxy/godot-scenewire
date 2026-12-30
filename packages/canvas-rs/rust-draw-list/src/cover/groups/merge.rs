//! Dependency-checked permutations of disjoint groups sharing one back-buffer alias.
use super::{GroupWork, Patch};
use crate::cover::{draw_bounds, CoverFacts, PxRect};
use crate::{
    Draw, DrawList, InstancedDraw, ScreenOp, ScreenOpKind, BUILTIN_PROGRAM, DRAW_SCREEN_OPS,
    DRAW_TO_BACK_BUFFER,
};

#[derive(Default)]
pub(super) struct MergeWalk {
    order: Vec<usize>,
    draws: Vec<Patch<Draw>>,
    lighting: Vec<Patch<Option<crate::DrawLighting>>>,
    ops: Vec<Patch<ScreenOp>>,
    instances: Vec<Patch<InstancedDraw>>,
    cells: Vec<Patch<std::ops::Range<usize>>>,
    applied: bool,
    proofs: Vec<Vec<GroupWork>>,
    sinks: Vec<(std::ops::Range<usize>, std::ops::Range<usize>)>,
}

impl MergeWalk {
    pub fn check_dependencies(&self, before: &DrawList, facts: &impl CoverFacts) -> bool {
        self.proofs.iter().all(|groups| {
            let openings: Vec<_> = groups.iter().map(|g| opening(before, g)).collect();
            openings.iter().all(Option::is_some)
                && can_sink(before, groups, &openings, 0, groups.len() - 1, facts)
        })
    }

    pub fn check_permutation(&self, before: &DrawList, after: &DrawList) -> bool {
        if !self.applied {
            return before.draws == after.draws
                && before.draw_lighting == after.draw_lighting
                && before.screen_ops == after.screen_ops
                && before.instanced == after.instanced
                && before.group_cells == after.group_cells;
        }
        if self.order.len() != before.draws.len()
            || after.draws.len() != before.draws.len()
            || before.draw_lighting.len() != after.draw_lighting.len()
        {
            return false;
        }
        let mut inverse = vec![usize::MAX; self.order.len() + 1];
        inverse[self.order.len()] = self.order.len();
        let mut targets = Vec::new();
        for (new, &old) in self.order.iter().enumerate() {
            if old >= self.order.len() || inverse[old] != usize::MAX {
                return false;
            }
            inverse[old] = new;
            if before.draws[old].flags & DRAW_TO_BACK_BUFFER == 0 {
                for &prior in &targets {
                    if prior > old
                        && !self.sinks.iter().any(|(moved, crossed)| {
                            moved.contains(&old) && crossed.contains(&prior)
                        })
                    {
                        return false;
                    }
                }
                targets.push(old);
            }
            let mut expected = before.draws[old];
            expected.flags &= !DRAW_SCREEN_OPS;
            if after.screen_ops.iter().any(|op| op.before as usize == new) {
                expected.flags |= DRAW_SCREEN_OPS;
            }
            if after.draws[new] != expected
                || after.draw_lighting.get(new) != before.draw_lighting.get(old)
            {
                return false;
            }
        }
        // Sinking must not extend the original main depth-test membership. All indices in
        // the original window, including untested draws between listed ones, stay fixed.
        if (0..crate::cover::tiles::window_end(before)).any(|d| inverse[d] != d) {
            return false;
        }
        let mut ops = before.screen_ops.clone();
        for op in &mut ops {
            let Some(&at) = inverse.get(op.before as usize) else {
                return false;
            };
            op.before = at as u32;
        }
        ops.sort_by_key(|op| op.before);
        let mut instances = before.instanced.clone();
        for inst in &mut instances {
            let Some(&at) = inverse.get(inst.draw as usize) else {
                return false;
            };
            inst.draw = at as u32;
        }
        instances.sort_by_key(|inst| inst.draw);
        let mut cells = before.group_cells.clone();
        for cell in &mut cells {
            let range = cell.draws.clone();
            let Some(&start) = inverse.get(range.start) else {
                return false;
            };
            if range.is_empty()
                || range.end > self.order.len()
                || range
                    .clone()
                    .enumerate()
                    .any(|(offset, old)| inverse[old] != start + offset)
            {
                return false;
            }
            cell.draws = start..start + range.len();
        }
        ops == after.screen_ops
            && instances == after.instanced
            && cells == after.group_cells
            && before.depth_tiles == after.depth_tiles
            && before.depth_draws == after.depth_draws
    }

    pub fn restore_copy(&self, list: &mut DrawList) {
        if self.applied {
            for p in &self.draws {
                list.draws[p.at] = p.before;
            }
            for p in &self.lighting {
                list.draw_lighting[p.at] = p.before;
            }
            for p in &self.ops {
                list.screen_ops[p.at] = p.before;
            }
            for p in &self.instances {
                list.instanced[p.at] = p.before;
            }
            for p in &self.cells {
                list.group_cells[p.at].draws = p.before.clone();
            }
        }
    }

    pub fn restore(&mut self, list: &mut DrawList) {
        self.restore_copy(list);
        self.applied = false;
    }

    pub fn run(
        &mut self,
        list: &mut DrawList,
        groups: &mut [GroupWork],
        facts: &impl CoverFacts,
        on: bool,
        sink: bool,
    ) -> bool {
        assert!(!self.applied, "restore group permutation before merging");
        self.proofs.clear();
        self.sinks.clear();
        self.draws.clear();
        self.lighting.clear();
        self.ops.clear();
        self.instances.clear();
        self.cells.clear();
        let mut order = Vec::new();
        let mut cursor = 0;
        if on {
            let openings: Vec<_> = groups.iter().map(|g| opening(list, g)).collect();
            let mut i = 0;
            while i < groups.len() {
                if openings[i].is_none() {
                    i += 1;
                    continue;
                }
                let mut end = i + 1;
                let mut hoist = true;
                while end < groups.len() && openings[end].is_some() {
                    let next_hoist = hoist && can_extend(list, groups, &openings, i, end, facts);
                    if !(next_hoist || (sink && can_sink(list, groups, &openings, i, end, facts))) {
                        break;
                    }
                    hoist = next_hoist;
                    end += 1;
                }
                if end > i + 1 {
                    let span = groups[i].back_buffer.start..groups[end - 1].composite.end;
                    order.extend(cursor..span.start);
                    let sinking = !hoist;
                    if sinking {
                        self.proofs.push(groups[i..end].to_vec());
                        // Commute complete earlier blocks past the unrelated target writes,
                        // then collect their producers. No arithmetic or blend state changes.
                        order.extend(span.clone().filter(|d| {
                            !groups[i..end]
                                .iter()
                                .any(|g| (g.back_buffer.start..g.composite.end).contains(d))
                        }));
                        for g in &groups[i..end - 1] {
                            self.sinks
                                .push((g.composite.clone(), g.composite.end..span.end));
                        }
                    }
                    for g in &groups[i..end] {
                        order.extend(g.back_buffer.clone());
                    }
                    order.extend(span.clone().filter(|d| {
                        if sinking {
                            groups[i..end].iter().any(|g| g.composite.contains(d))
                        } else {
                            !groups[i..end].iter().any(|g| g.back_buffer.contains(d))
                        }
                    }));
                    cursor = span.end;
                }
                i = end;
            }
        }
        if cursor == 0 {
            let changed = !self.order.is_empty();
            self.order.clear();
            return changed;
        }
        debug_assert!(self.check_dependencies(list, facts), "invalid group sink");
        order.extend(cursor..list.draws.len());
        let changed = self.order != order;
        self.order = order;
        let mut inverse = vec![0; list.draws.len() + 1];
        inverse[list.draws.len()] = list.draws.len();
        for (new, &old) in self.order.iter().enumerate() {
            inverse[old] = new;
        }
        let mut ops = list.screen_ops.clone();
        for op in &mut ops {
            op.before = inverse[op.before as usize] as u32;
        }
        ops.sort_by_key(|op| op.before);
        let mut op_at = 0;
        for (at, &old) in self.order.iter().enumerate() {
            if let Some(&before) = list.draw_lighting.get(at) {
                let after = list.draw_lighting[old];
                if before != after {
                    self.lighting.push(Patch { at, before, after });
                }
            }
            let before = list.draws[at];
            let mut after = list.draws[old];
            after.flags &= !DRAW_SCREEN_OPS;
            if ops.get(op_at).is_some_and(|op| op.before as usize == at) {
                after.flags |= DRAW_SCREEN_OPS;
                while ops.get(op_at).is_some_and(|op| op.before as usize == at) {
                    op_at += 1;
                }
            }
            if before != after {
                self.draws.push(Patch { at, before, after });
            }
        }
        for (at, &after) in ops.iter().enumerate() {
            let before = list.screen_ops[at];
            if before != after {
                self.ops.push(Patch { at, before, after });
            }
        }
        let mut instances = list.instanced.clone();
        for inst in &mut instances {
            inst.draw = inverse[inst.draw as usize] as u32;
        }
        instances.sort_by_key(|inst| inst.draw);
        for (at, &after) in instances.iter().enumerate() {
            let before = list.instanced[at];
            if before != after {
                self.instances.push(Patch { at, before, after });
            }
        }
        // Each range names one group's contiguous children, which move as one block. Keep
        // only range patches: the rectangles and the classifier's verified memo stay intact.
        for (at, cell) in list.group_cells.iter_mut().enumerate() {
            let before = cell.draws.clone();
            let start = inverse[before.start];
            let after = start..start + before.len();
            if before != after {
                cell.draws = after.clone();
                self.cells.push(Patch { at, before, after });
            }
        }
        for g in groups {
            if !g.back_buffer.is_empty() {
                let start = inverse[g.back_buffer.start];
                g.back_buffer = start..start + g.back_buffer.len();
            }
            if !g.composite.is_empty() {
                let start = inverse[g.composite.start];
                g.composite = start..start + g.composite.len();
            }
        }
        for p in &self.draws {
            list.draws[p.at] = p.after;
        }
        for p in &self.lighting {
            list.draw_lighting[p.at] = p.after;
        }
        for p in &self.ops {
            list.screen_ops[p.at] = p.after;
        }
        for p in &self.instances {
            list.instanced[p.at] = p.after;
        }
        self.applied = true;
        changed
    }
}

fn opening(list: &DrawList, g: &GroupWork) -> Option<usize> {
    g.rect?;
    if g.back_buffer.is_empty()
        || g.composite.is_empty()
        || g.back_buffer.end != g.composite.start
        || g.composite.end > list.draws.len()
        || list.draws[g.back_buffer.clone()]
            .iter()
            .any(|d| d.flags & DRAW_TO_BACK_BUFFER == 0)
    {
        return None;
    }
    let mut ops =
        list.screen_ops.iter().enumerate().filter(|(_, op)| {
            (g.back_buffer.start..g.composite.end).contains(&(op.before as usize))
        });
    let (at, op) = ops.next()?;
    (ops.next().is_none()
        && op.before as usize == g.back_buffer.start
        && op.kind == ScreenOpKind::Copy
        && !op.mipmaps
        && PxRect::xywh(op.region) == g.rect?)
        .then_some(at)
}

fn can_extend(
    list: &DrawList,
    groups: &[GroupWork],
    openings: &[Option<usize>],
    first: usize,
    next: usize,
    facts: &impl CoverFacts,
) -> bool {
    let g = &groups[next];
    let rect = g.rect.unwrap();
    if groups[next - 1].composite.end > g.back_buffer.start
        || groups[first..next]
            .iter()
            .any(|prior| prior.rect.unwrap().intersects(&rect))
    {
        return false;
    }
    let span = groups[first].back_buffer.start..g.composite.end;
    // No unrelated copy, clear or mip generation can cross the hoisted work.
    if list.screen_ops.iter().enumerate().any(|(at, op)| {
        span.contains(&(op.before as usize)) && !openings[first..=next].contains(&Some(at))
    }) {
        return false;
    }
    for at in span {
        let draw = &list.draws[at];
        if draw.program != BUILTIN_PROGRAM && facts.program(draw.program - 1).reads_screen {
            return false;
        }
        if at < g.back_buffer.start
            && draw.flags & DRAW_TO_BACK_BUFFER == 0
            && draw_bounds(list, at, facts).intersects(&rect)
        {
            return false;
        }
    }
    true
}

// A sufficient proof for sinking every complete earlier block to the last opening.
// Unknown shader geometry uses draw_bounds' full-scissor fallback, never a raw AABB.
fn can_sink(
    list: &DrawList,
    groups: &[GroupWork],
    openings: &[Option<usize>],
    first: usize,
    next: usize,
    facts: &impl CoverFacts,
) -> bool {
    let selected = &groups[first..=next];
    let span = selected[0].back_buffer.start..selected.last().unwrap().composite.end;
    for (i, g) in selected.iter().enumerate() {
        let Some(rect) = g.rect else {
            return false;
        };
        let guard = PxRect {
            x0: rect.x0.saturating_sub(1),
            y0: rect.y0.saturating_sub(1),
            x1: rect.x1.saturating_add(1),
            y1: rect.y1.saturating_add(1),
        };
        if i > 0 && selected[i - 1].composite.end > g.back_buffer.start {
            return false;
        }
        if selected
            .iter()
            .enumerate()
            .any(|(j, other)| i != j && other.rect.is_none_or(|r| guard.intersects(&r)))
        {
            return false;
        }
        if !(g.back_buffer.start..g.composite.end)
            .all(|d| rect.contains(&draw_bounds(list, d, facts)))
        {
            return false;
        }
        // A moved composite and its Copy see exactly the same target texels.
        if (g.composite.end..span.end).any(|d| {
            list.draws[d].flags & DRAW_TO_BACK_BUFFER == 0
                && draw_bounds(list, d, facts).intersects(&rect)
        }) {
            return false;
        }
    }
    // sample_mips only changes the sampling state, not mip contents. Keep that
    // state equal across openings. Builtin group composites sample explicit LOD 0;
    // custom screen readers below and mip generation here are barriers, so stale
    // higher levels cannot be observed or changed by this permutation.
    if list.screen_ops.iter().enumerate().any(|(at, op)| {
        span.contains(&(op.before as usize))
            && (!openings[first..=next].contains(&Some(at))
                || op.mipmaps
                || op.sample_mips != list.screen_ops[openings[first].unwrap()].sample_mips)
    }) {
        return false;
    }
    for d in span {
        let draw = &list.draws[d];
        if draw.program != BUILTIN_PROGRAM && facts.program(draw.program - 1).reads_screen {
            return false;
        }
        if draw.flags & DRAW_TO_BACK_BUFFER != 0
            && !selected.iter().any(|g| g.back_buffer.contains(&d))
        {
            return false;
        }
    }
    true
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{cover::ProgramFacts, opacity::Opacity, GroupCells, Target, DRAW_SCISSOR};
    struct Facts;
    impl CoverFacts for Facts {
        fn opacity(&self, _: u32) -> Option<&Opacity> {
            None
        }
        fn program(&self, slot: u32) -> ProgramFacts {
            ProgramFacts {
                reads_screen: slot == 1,
                vertex_stage: true,
                vertex_moves: true,
                alpha: None,
            }
        }
    }
    fn fixture(n: usize, stride: i32) -> (DrawList, Vec<GroupWork>) {
        let mut list = DrawList::new(Target {
            width: 1000,
            height: 100,
            ..Target::default()
        });
        list.vertices = [[0., 0.], [1000., 0.], [0., 100.]]
            .map(|pos| crate::Vertex {
                pos,
                ..Default::default()
            })
            .to_vec();
        list.indices = vec![0, 1, 2];
        let mut groups = Vec::new();
        for i in 0..n {
            let r = [10 + i as i32 * stride, 10, 20, 20];
            // A later slot's background blocks hoisting its producer, but is disjoint
            // from every earlier slot. Custom vertex bounds must use this full scissor.
            list.draws.push(Draw {
                program: 1,
                index_count: 3,
                flags: DRAW_SCISSOR,
                scissor: r,
                ..Draw::default()
            });
            let first = list.draws.len();
            list.screen_ops.push(ScreenOp {
                before: first as u32,
                kind: ScreenOpKind::Copy,
                region: r,
                mipmaps: false,
                sample_mips: true,
            });
            list.draws.push(Draw {
                program: 1,
                index_count: 3,
                flags: DRAW_SCISSOR | DRAW_TO_BACK_BUFFER | DRAW_SCREEN_OPS,
                scissor: r,
                ..Draw::default()
            });
            list.draws.push(Draw {
                program: 1,
                index_count: 3,
                flags: DRAW_SCISSOR,
                scissor: r,
                ..Draw::default()
            });
            groups.push(GroupWork {
                back_buffer: first..first + 1,
                composite: first + 1..first + 2,
                rect: Some(PxRect::xywh(r)),
            });
            list.group_cells.push(GroupCells {
                draws: first..first + 1,
                rects: vec![[r[0], r[1], 1, 1]],
            });
            list.instanced.push(InstancedDraw {
                draw: first as u32,
                ..InstancedDraw::default()
            });
        }
        (list, groups)
    }
    #[test]
    fn lighting_follows_hoist_and_sink_and_restores() {
        for sink in [false, true] {
            let (mut list, mut groups) = fixture(2, 40);
            if !sink {
                list.draws[3].scissor[0] = 200;
            }
            list.draw_lighting = (0..6)
                .map(|i| {
                    Some(crate::DrawLighting {
                        normal_map: i + 1,
                        ..Default::default()
                    })
                })
                .collect();
            let before = list.clone();
            let mut walk = MergeWalk::default();
            assert!(walk.run(&mut list, &mut groups, &Facts, true, sink));
            assert_eq!(!walk.sinks.is_empty(), sink);
            for (at, &old) in walk.order.iter().enumerate() {
                assert_eq!(list.draw_lighting[at], before.draw_lighting[old]);
            }
            assert!(walk.check_permutation(&before, &list));
            list.draw_lighting.swap(0, 1);
            assert!(!walk.check_permutation(&before, &list));
            list.draw_lighting.swap(0, 1);
            walk.restore(&mut list);
            assert_eq!(list.draw_lighting, before.draw_lighting);
        }
    }

    #[test]
    fn lobby_blocks_sink_to_one_back_pass_and_restore() {
        let (mut list, mut groups) = fixture(6, 40);
        list.depth_tiles.push(crate::DepthTile {
            rect: [0, 0, 1, 1],
            level: 1,
        });
        list.depth_draws
            .push(crate::DepthDraw { draw: 0, level: 0 });
        let initial = crate::fill::account(&list, &Default::default());
        assert_eq!((initial.back_buffer_passes, initial.target_passes), (6, 7));
        let before = list.clone();
        let mut walk = MergeWalk::default();
        assert!(walk.run(&mut list, &mut groups, &Facts, true, true));
        assert_eq!(
            list.draws
                .iter()
                .filter(|d| d.flags & DRAW_TO_BACK_BUFFER != 0)
                .count(),
            6
        );
        assert!(list.draws[6..12]
            .iter()
            .all(|d| d.flags & DRAW_TO_BACK_BUFFER != 0));
        assert!(walk.check_permutation(&before, &list));
        let after = crate::fill::account(&list, &Default::default());
        assert_eq!((after.back_buffer_passes, after.target_passes), (1, 2));
        assert_eq!(groups[0].back_buffer, 6..7);
        assert_eq!(list.depth_draws, before.depth_draws);
        assert!((1..6).all(|d| crate::depth_level(&list, d).is_none()));
        assert!(walk.check_dependencies(&before, &Facts));
        assert_eq!(groups[5].composite, 17..18);
        walk.restore(&mut list);
        assert_eq!(before.draws, list.draws);
        assert_eq!(before.screen_ops, list.screen_ops);
        assert_eq!(before.instanced, list.instanced);
        assert_eq!(before.group_cells, list.group_cells);
    }
    #[test]
    fn sink_fails_closed_for_every_dependency() {
        for case in 0..8 {
            let (mut list, mut groups) = fixture(
                2,
                if case == 1 {
                    20
                } else if case == 4 {
                    10
                } else {
                    40
                },
            );
            match case {
                0 => list.draws[3].scissor = [0, 0, 1000, 100], // overlapping target shader
                1 | 4 => {}                     // bilinear guard / overlapping producers
                2 => list.draws[3].program = 2, // screen reader
                3 => list.screen_ops[1].mipmaps = true,
                5 => list.draws[1].scissor = [0, 0, 1000, 100], // unknown child geometry
                6 => list.screen_ops[1].sample_mips = false,
                7 => {
                    list.screen_ops.insert(
                        1,
                        ScreenOp {
                            before: 3,
                            kind: ScreenOpKind::Mipmaps,
                            region: [0, 0, 1000, 100],
                            mipmaps: false,
                            sample_mips: true,
                        },
                    );
                    list.draws[3].flags |= DRAW_SCREEN_OPS;
                }
                _ => unreachable!(),
            }
            let before = list.clone();
            let mut walk = MergeWalk::default();
            assert!(
                !walk.run(&mut list, &mut groups, &Facts, true, true),
                "case {case}"
            );
            assert!(walk.check_permutation(&before, &list), "case {case}");
        }
    }
    #[test]
    fn sink_switch_retains_old_schedule() {
        let (mut list, mut groups) = fixture(6, 40);
        let before = list.clone();
        let mut walk = MergeWalk::default();
        assert!(!walk.run(&mut list, &mut groups, &Facts, true, false));
        assert!(walk.check_permutation(&before, &list));
    }
}
