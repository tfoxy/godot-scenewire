//! Damage contributions of the light pass. Keep these separate from ambient draw
//! identity so a light entering or leaving a large quad damages just its footprint.
use super::signature::{DrawSig, Hash};
use super::{DamageFacts, PxRect};
use crate::{DrawList, PointLight, BUILTIN_PROGRAM, DRAW_LIGHT_ONLY};

/// Only these blends preserve the destination outside a light-only pass's footprint.
pub(super) fn local_admission(draw: &crate::Draw) -> bool {
    use crate::Blend;
    draw.flags & DRAW_LIGHT_ONLY != 0
        && matches!(
            Blend::from_u32(draw.blend),
            Some(Blend::Mix | Blend::Add | Blend::Sub)
        )
}

fn footprint(light: &PointLight, bounds: PxRect) -> PxRect {
    let [a, b, c, d, x, y] = light.texture_matrix.map(f64::from);
    let det = a * d - b * c;
    if !det.is_finite() || det == 0.0 {
        return bounds;
    }
    let mut lo = [f64::INFINITY; 2];
    let mut hi = [f64::NEG_INFINITY; 2];
    for u in [-x, 1. - x] {
        for v in [-y, 1. - y] {
            let p = [(d * u - c * v) / det, (a * v - b * u) / det];
            for k in 0..2 {
                lo[k] = lo[k].min(p[k]);
                hi[k] = hi[k].max(p[k]);
            }
        }
    }
    bounds.intersect(&PxRect {
        x0: lo[0].floor() as i32,
        y0: lo[1].floor() as i32,
        x1: hi[0].ceil() as i32,
        y1: hi[1].ceil() as i32,
    })
}

pub(super) fn append(
    out: &mut Vec<DrawSig>,
    list: &DrawList,
    d: usize,
    bounds: PxRect,
    facts: &impl DamageFacts,
    mut h: Hash,
) {
    let Some(Some(draw)) = list.draw_lighting.get(d) else {
        return;
    };
    let command = &list.draws[d];
    if local_admission(command) {
        h.word(u64::from(facts.admitted(list, d)));
    }
    let program = if command.program != BUILTIN_PROGRAM {
        list.bindings
            .get((command.program - 1) as usize)
            .map_or(0, |b| b.lit_program)
    } else if command.flags & DRAW_LIGHT_ONLY != 0 {
        list.builtin_light_only_program
    } else {
        list.builtin_lit_program
    };
    h.word(u64::from(program));
    h.word(facts.lit_program_revision(program));
    for map in [draw.normal_map, draw.specular_map] {
        h.word(u64::from(map));
        h.word(u64::from(facts.texture_revision(map)));
    }
    h.bytes(bytemuck::cast_slice(&draw.specular_shininess));
    h.bytes(bytemuck::cast_slice(&draw.normal_sign));
    h.word(u64::from(draw.transpose));

    // The producer emits a draw for one command basis, before executor merging.
    let Some(row) = list
        .indices
        .get(command.first_index as usize)
        .and_then(|&v| list.vertices.get(v as usize))
        .and_then(|v| list.item_lighting.get(v.item as usize))
    else {
        return;
    };
    for values in [
        &row.modulate,
        &row.canvas_tint,
        &row.item_transform,
        &row.canvas_transform,
    ] {
        h.bytes(bytemuck::cast_slice(values));
    }
    for &index in &row.lights {
        let Some(light) = list.lights.get(index as usize) else {
            continue;
        };
        let mut hash = h;
        hash.word(u64::from(light.texture));
        hash.word(u64::from(facts.light_in_atlas(light.texture)));
        hash.word(u64::from(facts.texture_revision(light.texture)));
        hash.bytes(bytemuck::cast_slice(&light.texture_matrix));
        hash.bytes(bytemuck::cast_slice(&light.position));
        hash.bytes(bytemuck::cast_slice(&light.color));
        hash.word(u64::from(light.energy.to_bits()));
        hash.word(light.blend as u64);
        out.push(DrawSig {
            hash: hash.0,
            bounds: footprint(light, bounds),
            is_op: false,
        });
    }
}
