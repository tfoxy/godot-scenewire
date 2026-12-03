//! Executor-only call boundaries for premultiplied target copies. The draw list and its cover
//! and depth tables stay unchanged. Slot assignments survive splitting: each subcall keeps
//! the original call's resident texture/sampler table and the original per-vertex slot stream.
use gsw_canvas_draw_list::{plan::Call, Draw, DrawList, DRAW_UNTEXTURED};

/// Split planned calls immediately before and after full-target COPY draws. `out` is reusable
/// scratch storage. Returns the number of merges undone; no draw, index or slot data changes.
pub fn isolate_calls(
    list: &DrawList,
    calls: &[Call],
    is_copy: impl Fn(&Draw) -> bool,
    out: &mut Vec<Call>,
) -> u32 {
    out.clear();
    for (k, call) in calls.iter().enumerate() {
        let first = call.draw as usize;
        let last = calls
            .get(k + 1)
            .map_or(list.draws.len(), |c| c.draw as usize);
        let end = call.first_index + call.index_count;
        let copy = |d: &Draw| {
            d.index_count > 0
                && d.first_index >= call.first_index
                && d.first_index + d.index_count <= end
                && is_copy(d)
        };
        if !list.draws[first..last].iter().any(copy) {
            out.push(*call);
            continue;
        }
        let mut at = call.first_index;
        let mut draw = first;
        for i in first..last {
            let d = &list.draws[i];
            if !copy(d) {
                continue;
            }
            append_segment(list, call, draw..i, at, d.first_index, out);
            let copy_end = d.first_index + d.index_count;
            append_segment(list, call, i..i + 1, d.first_index, copy_end, out);
            at = copy_end;
            draw = i + 1;
        }
        append_segment(list, call, draw..last, at, end, out);
    }
    (out.len() - calls.len()) as u32
}

fn append_segment(
    list: &DrawList,
    call: &Call,
    draws: std::ops::Range<usize>,
    first_index: u32,
    end: u32,
    out: &mut Vec<Call>,
) {
    if first_index == end {
        return;
    }
    let first = draws
        .clone()
        .find(|&i| list.draws[i].index_count > 0)
        .unwrap();
    let texture = draws
        .filter(|&i| list.draws[i].index_count > 0)
        .find(|&i| list.draws[i].flags & DRAW_UNTEXTURED == 0)
        .unwrap_or(first);
    out.push(Call {
        draw: first as u32,
        texture_draw: texture as u32,
        first_index,
        index_count: end - first_index,
        ..*call
    });
}

#[cfg(test)]
mod tests {
    use super::*;
    use gsw_canvas_draw_list::{
        plan::{plan_calls_with_options, PlanOptions},
        Blend, WHITE_TEXTURE,
    };

    #[test]
    fn copy_boundaries_preserve_slots_and_paint_order() {
        for slots in [1, 4] {
            for untextured in [false, true] {
                let mut list = DrawList::default();
                list.indices.resize(18, 0);
                for i in 0..3 {
                    list.draws.push(Draw {
                        first_index: i * 6,
                        index_count: 6,
                        texture: if i == 1 {
                            42
                        } else if untextured {
                            WHITE_TEXTURE
                        } else {
                            43
                        },
                        flags: if i != 1 && untextured {
                            DRAW_UNTEXTURED
                        } else {
                            0
                        },
                        blend: Blend::Disabled as u32,
                        ..Draw::default()
                    });
                }
                let mut calls = Vec::new();
                let counts = plan_calls_with_options(
                    &list,
                    PlanOptions {
                        texture_slots: slots,
                    },
                    |_| true,
                    |_| true,
                    &mut calls,
                );
                let mut split = Vec::new();
                let added = isolate_calls(&list, &calls, |d| d.texture == 42, &mut split);
                assert_eq!(split.len(), 3);
                assert_eq!(counts.merged - added, 0);
                for (i, c) in split.iter().enumerate() {
                    assert_eq!(c.draw as usize, i);
                    assert_eq!(c.texture_draw as usize, i);
                    assert_eq!(c.first_index, i as u32 * 6);
                    assert_eq!(c.index_count, 6);
                    assert_eq!(
                        c.slots,
                        calls
                            .iter()
                            .find(|original| original.first_index <= c.first_index
                                && original.first_index + original.index_count > c.first_index)
                            .unwrap()
                            .slots
                    );
                }
            }
        }
    }

    #[test]
    fn no_copies_preserves_calls_exactly() {
        let mut list = DrawList::default();
        list.indices.resize(6, 0);
        list.draws.push(Draw {
            index_count: 6,
            ..Draw::default()
        });
        let mut calls = Vec::new();
        plan_calls_with_options(
            &list,
            PlanOptions::default(),
            |_| true,
            |_| true,
            &mut calls,
        );
        let mut split = Vec::new();
        assert_eq!(isolate_calls(&list, &calls, |_| false, &mut split), 0);
        assert_eq!(split, calls);
    }
}
