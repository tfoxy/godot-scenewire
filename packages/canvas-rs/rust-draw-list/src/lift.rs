//! Offline text-lift eligibility, after cover walking and before batching.
//! A backward pass lifts eligible text only when every later draw intersecting its bounds is
//! also lifted, and no later Copy or Mipmaps operation intersects those bounds. At any pixel,
//! every draw after a lifted draw is therefore lifted: all non-lifted draws precede all lifted
//! draws there. Reordering to the base followed by lifted draws in their original relative
//! order preserves compositing exactly. Intrinsic exclusions keep groups, viewport passes,
//! back-buffer draws, screen-reading text and mul/sub blends in the base. Screen-reading text
//! cannot move past changes to the back buffer it samples.
//!
//! No list or executor state is changed. Bounds use the cover walk's scissor/target clipping;
//! unknown custom vertex programs conservatively cover their whole scissor.

use crate::cover::{self, CoverFacts, ProgramFacts, PxRect};
use crate::{
    Blend, DrawList, ScreenOpKind, BUILTIN_PROGRAM, DRAW_GROUP_CLIP, DRAW_GROUP_COMPOSITE,
    DRAW_MSDF, DRAW_TEXT_GLYPH, DRAW_TO_BACK_BUFFER, ROOT_SURFACE,
};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Rule {
    ToBackBuffer,
    GroupClip,
    GroupComposite,
    Viewport,
    SubBlend,
    MulBlend,
    ReadsScreen,
    LaterDraw,
    Copy,
    Mipmaps,
}

/// Index into the unchanged input list. Intrinsic exclusions name the text draw itself.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Blocker {
    Draw(u32),
    ScreenOp(u32),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Blocked {
    pub draw: u32,
    pub blocker: Blocker,
    pub rule: Rule,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Lift {
    /// Ascending indices, preserving the original relative order.
    pub lifted: Vec<u32>,
    /// Exactly one first blocker per non-lifted text draw, ascending by text index.
    pub blocked: Vec<Blocked>,
}

struct UnknownPrograms;
impl CoverFacts for UnknownPrograms {
    fn opacity(&self, _: u32) -> Option<&crate::opacity::Opacity> {
        None
    }
    fn program(&self, _: u32) -> ProgramFacts {
        ProgramFacts::UNKNOWN
    }
}

/// Find text that can move above the base without crossing a non-lifted draw or screen reader
/// touching its bounds. Screen ops execute before the draw at `before`, so an overlapping op
/// wins a tie with that draw. Clear only clears the back buffer and never samples target pixels.
/// Offscreen viewport lists are wholly ineligible.
pub fn lift(list: &DrawList) -> Lift {
    lift_with_facts(list, &UnknownPrograms)
}

/// The same decision with the producer's program facts, using the identical bounds calculation
/// as its cover walk. Known fragment-only programs keep their geometry bounds; unknown vertex
/// stages keep their conservative scissor bounds. Opacity facts do not affect eligibility.
pub fn lift_with_facts(list: &DrawList, facts: &impl CoverFacts) -> Lift {
    // Bucket ops by execution boundary without requiring the input side table to be sorted.
    let mut ops = vec![Vec::new(); list.draws.len() + 1];
    for (k, op) in list.screen_ops.iter().enumerate() {
        if (op.before as usize) < ops.len()
            && matches!(op.kind, ScreenOpKind::Copy | ScreenOpKind::Mipmaps)
        {
            ops[op.before as usize].push(k);
        }
    }
    // Reverse execution order: the last intersecting entry is the first later blocker.
    let mut remaining: Vec<(PxRect, Blocker, Rule)> = Vec::new();
    let mut result = Lift::default();
    for (i, d) in list.draws.iter().enumerate().rev() {
        for &k in ops[i + 1].iter().rev() {
            let op = &list.screen_ops[k];
            let region = PxRect::xywh(op.region);
            if !region.is_empty() {
                remaining.push((
                    region,
                    Blocker::ScreenOp(k as u32),
                    match op.kind {
                        ScreenOpKind::Copy => Rule::Copy,
                        ScreenOpKind::Mipmaps => Rule::Mipmaps,
                        ScreenOpKind::Clear => unreachable!(),
                    },
                ));
            }
        }
        let bounds = cover::draw_bounds(list, i, facts);
        if d.flags & (DRAW_MSDF | DRAW_TEXT_GLYPH) == 0 {
            if !bounds.is_empty() {
                remaining.push((bounds, Blocker::Draw(i as u32), Rule::LaterDraw));
            }
            continue;
        }
        let own_rule = if d.flags & DRAW_TO_BACK_BUFFER != 0 {
            Some(Rule::ToBackBuffer)
        } else if d.flags & DRAW_GROUP_CLIP != 0 {
            Some(Rule::GroupClip)
        } else if d.flags & DRAW_GROUP_COMPOSITE != 0 {
            Some(Rule::GroupComposite)
        } else if list.target.surface != ROOT_SURFACE {
            Some(Rule::Viewport)
        } else if d.program != BUILTIN_PROGRAM && facts.program(d.program - 1).reads_screen {
            Some(Rule::ReadsScreen)
        } else if d.blend == Blend::Sub as u32 {
            Some(Rule::SubBlend)
        } else if d.blend == Blend::Mul as u32 {
            Some(Rule::MulBlend)
        } else {
            None
        };
        let blocked = own_rule
            .map(|rule| (Blocker::Draw(i as u32), rule))
            .or_else(|| {
                remaining
                    .iter()
                    .rev()
                    .find(|(r, _, _)| bounds.intersects(r))
                    .map(|(_, blocker, rule)| (*blocker, *rule))
            });
        if let Some((blocker, rule)) = blocked {
            result.blocked.push(Blocked {
                draw: i as u32,
                blocker,
                rule,
            });
            if !bounds.is_empty() {
                remaining.push((bounds, Blocker::Draw(i as u32), Rule::LaterDraw));
            }
        } else {
            result.lifted.push(i as u32);
        }
    }
    result.lifted.reverse();
    result.blocked.reverse();
    result
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{Draw, Item, ScreenOp, Target, Vertex, DRAW_SCISSOR};

    fn list() -> DrawList {
        let mut list = DrawList::new(Target {
            width: 100,
            height: 100,
            ..Default::default()
        });
        list.items.push(Item {
            xform: [1., 0., 0., 1., 0., 0.],
            modulate: [1.; 4],
            ..Default::default()
        });
        list
    }
    fn rect(l: &mut DrawList, r: [f32; 4], flags: u32) {
        let first_index = l.indices.len() as u32;
        let base = l.vertices.len() as u32;
        for [x, y] in [
            [r[0], r[1]],
            [r[0] + r[2], r[1]],
            [r[0] + r[2], r[1] + r[3]],
            [r[0], r[1] + r[3]],
        ] {
            l.vertices.push(Vertex {
                pos: [x, y],
                color: [1.; 4],
                ..Default::default()
            });
        }
        l.indices.extend([0, 1, 2, 0, 2, 3].map(|v| v + base));
        l.draws.push(Draw {
            first_index,
            index_count: 6,
            flags,
            ..Default::default()
        });
    }
    fn op(l: &mut DrawList, before: u32, kind: ScreenOpKind, region: [i32; 4]) {
        l.screen_ops.push(ScreenOp {
            before,
            kind,
            region,
            mipmaps: false,
            sample_mips: false,
        });
    }
    fn blocked(draw: u32, blocker: Blocker, rule: Rule) -> Blocked {
        Blocked {
            draw,
            blocker,
            rule,
        }
    }

    #[test]
    fn lift_text_followed_by_disjoint_draw() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [30., 30., 10., 10.], 0);
        let before = format!("{l:?}");
        assert_eq!(
            lift(&l),
            Lift {
                lifted: vec![0],
                blocked: vec![]
            }
        );
        assert_eq!(format!("{l:?}"), before);
    }
    #[test]
    fn lift_sprite_overlap_blocks_text() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_TEXT_GLYPH);
        rect(&mut l, [5., 5., 10., 10.], 0);
        assert_eq!(
            lift(&l).blocked,
            vec![blocked(0, Blocker::Draw(1), Rule::LaterDraw)]
        );
    }
    #[test]
    fn lift_group_and_backbuffer_text_stays() {
        for (flag, rule) in [
            (DRAW_GROUP_CLIP, Rule::GroupClip),
            (DRAW_GROUP_COMPOSITE, Rule::GroupComposite),
            (DRAW_TO_BACK_BUFFER, Rule::ToBackBuffer),
        ] {
            let mut l = list();
            rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF | flag);
            assert_eq!(lift(&l).blocked, vec![blocked(0, Blocker::Draw(0), rule)]);
        }
    }
    #[test]
    fn lift_copy_and_mipmaps_block_and_name_the_op() {
        for (kind, rule) in [
            (ScreenOpKind::Copy, Rule::Copy),
            (ScreenOpKind::Mipmaps, Rule::Mipmaps),
        ] {
            let mut l = list();
            rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
            op(&mut l, 1, kind, [5, 5, 10, 10]);
            assert_eq!(
                lift(&l).blocked,
                vec![blocked(0, Blocker::ScreenOp(0), rule)]
            );
        }
    }
    #[test]
    fn lift_scissor_clips_text_bounds() {
        let mut l = list();
        rect(&mut l, [0., 0., 20., 20.], DRAW_MSDF | DRAW_SCISSOR);
        l.draws[0].scissor = [0, 0, 5, 5];
        rect(&mut l, [10., 10., 5., 5.], 0);
        op(&mut l, 2, ScreenOpKind::Copy, [10, 10, 5, 5]);
        assert_eq!(lift(&l).lifted, vec![0]);
    }
    #[test]
    fn lift_scissor_clips_later_draw_bounds() {
        let mut l = list();
        rect(&mut l, [0., 0., 5., 5.], DRAW_MSDF);
        rect(&mut l, [0., 0., 20., 20.], DRAW_SCISSOR);
        l.draws[1].scissor = [10, 10, 5, 5];
        assert_eq!(lift(&l).lifted, vec![0]);
    }
    #[test]
    fn lift_texts_keep_ascending_order() {
        let mut l = list();
        rect(&mut l, [0., 0., 5., 5.], DRAW_MSDF);
        rect(&mut l, [20., 20., 5., 5.], 0);
        rect(&mut l, [40., 40., 5., 5.], DRAW_TEXT_GLYPH);
        assert_eq!(lift(&l).lifted, vec![0, 2]);
    }
    #[test]
    fn lift_overlapping_text_preserves_paint_dependency() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [5., 5., 10., 10.], DRAW_TEXT_GLYPH);
        assert_eq!(
            lift(&l),
            Lift {
                lifted: vec![0, 1],
                blocked: vec![]
            }
        );
    }
    #[test]
    fn lift_later_text_can_lift_above_a_sprite_blocking_earlier_text() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [0., 0., 5., 5.], 0);
        rect(&mut l, [5., 5., 10., 10.], DRAW_TEXT_GLYPH);
        assert_eq!(
            lift(&l),
            Lift {
                lifted: vec![2],
                blocked: vec![blocked(0, Blocker::Draw(1), Rule::LaterDraw)]
            }
        );
    }
    #[test]
    fn lift_non_lifted_text_propagates_a_later_sprite_blocker() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [5., 5., 10., 10.], DRAW_TEXT_GLYPH);
        rect(&mut l, [10., 10., 5., 5.], 0);
        assert_eq!(
            lift(&l),
            Lift {
                lifted: vec![],
                blocked: vec![
                    blocked(0, Blocker::Draw(1), Rule::LaterDraw),
                    blocked(1, Blocker::Draw(2), Rule::LaterDraw),
                ]
            }
        );
    }
    #[test]
    fn lift_first_blocker_skips_lifted_text_before_a_screen_op() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        op(&mut l, 1, ScreenOpKind::Copy, [0, 0, 10, 10]);
        rect(&mut l, [5., 5., 10., 10.], DRAW_TEXT_GLYPH);
        assert_eq!(
            lift(&l),
            Lift {
                lifted: vec![1],
                blocked: vec![blocked(0, Blocker::ScreenOp(0), Rule::Copy)]
            }
        );
    }
    #[test]
    fn lift_first_blocker_skips_lifted_text_before_a_sprite() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [5., 5., 10., 10.], DRAW_TEXT_GLYPH);
        rect(&mut l, [0., 0., 5., 5.], 0);
        assert_eq!(
            lift(&l),
            Lift {
                lifted: vec![1],
                blocked: vec![blocked(0, Blocker::Draw(2), Rule::LaterDraw)]
            }
        );
    }
    #[test]
    fn lift_sub_and_mul_blends_stay() {
        for (blend, rule) in [(Blend::Sub, Rule::SubBlend), (Blend::Mul, Rule::MulBlend)] {
            let mut l = list();
            rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
            l.draws[0].blend = blend as u32;
            assert_eq!(lift(&l).blocked, vec![blocked(0, Blocker::Draw(0), rule)]);
        }
    }
    #[test]
    fn lift_viewport_pass_text_stays() {
        let mut l = list();
        l.target.surface = 7;
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        assert_eq!(
            lift(&l).blocked,
            vec![blocked(0, Blocker::Draw(0), Rule::Viewport)]
        );
    }
    #[test]
    fn lift_ops_use_execution_order_and_ignore_earlier_reads_and_clears() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        op(&mut l, 0, ScreenOpKind::Copy, [0, 0, 10, 10]);
        op(&mut l, 1, ScreenOpKind::Clear, [0, 0, 10, 10]);
        op(&mut l, 1, ScreenOpKind::Copy, [50, 50, 10, 10]);
        assert_eq!(lift(&l).lifted, vec![0]);
        rect(&mut l, [5., 5., 10., 10.], 0);
        op(&mut l, 1, ScreenOpKind::Copy, [0, 0, 10, 10]);
        assert_eq!(
            lift(&l).blocked,
            vec![blocked(0, Blocker::ScreenOp(3), Rule::Copy)]
        );
        l.screen_ops[3].before = 2;
        assert_eq!(
            lift(&l).blocked,
            vec![blocked(0, Blocker::Draw(1), Rule::LaterDraw)]
        );
    }
    #[test]
    fn lift_unknown_vertex_program_has_scissor_bounds() {
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [50., 50., 10., 10.], 0);
        l.draws[1].program = 1;
        assert_eq!(
            lift(&l).blocked,
            vec![blocked(0, Blocker::Draw(1), Rule::LaterDraw)]
        );
    }
    #[test]
    fn lift_screen_reading_text_stays_across_backbuffer_changes() {
        struct Facts(bool);
        impl CoverFacts for Facts {
            fn opacity(&self, _: u32) -> Option<&crate::opacity::Opacity> {
                None
            }
            fn program(&self, _: u32) -> ProgramFacts {
                ProgramFacts {
                    reads_screen: self.0,
                    vertex_stage: false,
                    vertex_moves: true,
                    ..ProgramFacts::UNKNOWN
                }
            }
        }
        for flags in [DRAW_MSDF, DRAW_TEXT_GLYPH] {
            let mut l = list();
            rect(&mut l, [0., 0., 10., 10.], flags);
            l.draws[0].program = 1;
            op(&mut l, 0, ScreenOpKind::Copy, [0, 0, 10, 10]);
            op(&mut l, 1, ScreenOpKind::Clear, [50, 50, 10, 10]);
            rect(&mut l, [50., 50., 10., 10.], 0);
            assert_eq!(
                lift_with_facts(&l, &Facts(true)).blocked,
                vec![blocked(0, Blocker::Draw(0), Rule::ReadsScreen)]
            );
            assert_eq!(lift_with_facts(&l, &Facts(false)).lifted, vec![0]);
            assert_eq!(
                lift(&l).blocked,
                vec![blocked(0, Blocker::Draw(0), Rule::ReadsScreen)]
            );
        }
    }
    #[test]
    fn lift_known_fragment_only_program_keeps_geometry_bounds() {
        struct FragmentOnly;
        impl CoverFacts for FragmentOnly {
            fn opacity(&self, _: u32) -> Option<&crate::opacity::Opacity> {
                None
            }
            fn program(&self, _: u32) -> ProgramFacts {
                ProgramFacts {
                    vertex_stage: false,
                    vertex_moves: true,
                    ..ProgramFacts::UNKNOWN
                }
            }
        }
        let mut l = list();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [50., 50., 10., 10.], 0);
        l.draws[1].program = 1;
        assert_eq!(lift_with_facts(&l, &FragmentOnly).lifted, vec![0]);
    }
}
