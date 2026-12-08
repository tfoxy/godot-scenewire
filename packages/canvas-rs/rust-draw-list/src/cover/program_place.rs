//! Where an item-space program whose vertex stage keeps positions ([`ProgramFacts::vertex_moves`]
//! false) puts its vertices, against where the builtin program puts them.
//!
//! The builtin vertex stage computes `final · pos` in f32: the item row's 2x3 transform applied to
//! the item-local position (an executor's builtin shader; a non-instanced draw's identity instance
//! leaves that arithmetic exact). The bounds rule ([`super::draw_bounds`]) places that position in
//! f64 ([`super::place`]) and grows it by [`MARGIN`](super::MARGIN), which covers a rasterizer's vertex snapping
//! and the f32 error while every term stays within [`FAR`]: at that limit the builtin's own
//! three-term sum may be off by `γ₃·FAR`, about 3/128 px.
//!
//! A program with its own vertex stage applies the model and canvas matrices apart, as Godot's
//! GLES3 does: `canvas · ((canvas⁻¹ · final) · pos)`, with `canvas` and `canvas⁻¹` the binding's
//! [`CANVAS_MATRIX_UNIFORM`] and [`CANVAS_INVERSE_UNIFORM`] (f32, the inverse rounded once), and
//! the code's `vertex()` running between the two products (or before both, under
//! `world_vertex_coords`). When the code leaves `VERTEX` alone the result is `final · pos` in
//! exact arithmetic up to `canvas · canvas⁻¹ ≠ I` in f32, plus the roundings of three products
//! instead of one. Both are bounded here from the binding's actual values ([`error_bound`]), and
//! the draw takes the builtin's geometry bounds only when the bound is at most [`PROGRAM_SLACK`]:
//! less than the builtin's own error at its [`FAR`] limit, so [`MARGIN`](super::MARGIN) covers the program's
//! placement wherever it covers the builtin's. After this stage both run the same screen
//! transform on the same value up to that bound. Anything else (no such uniforms, a non-affine
//! matrix, an instanced draw, too many rows) keeps the draw's whole scissor, as before.
//!
//! Float model: GLSL ES 3.00 highp (and Vulkan's SPIR-V single precision) rounds `+`, `-` and
//! `*` correctly, so a dot product of `n` terms in any order, contracted to fused multiply-adds or
//! not, is within `γₙ·Σ|terms|` of the exact sum (`γₙ = n·u / (1 - n·u)`, `u = 2⁻²⁴`). That model
//! has no underflow: a product below 2⁻¹²⁶ may be flushed to zero, losing up to 2⁻¹²⁶ absolute,
//! and a loss inside `canvas⁻¹ · final` is later multiplied by `|p|` and by `|canvas|`. So every
//! canvas, inverse and row entry and both coordinate magnitudes must be at most 2³²
//! ([`MAX_INPUT`]); then the underflow loss of the three products is below
//! `3·2⁻¹²⁶·2⁶⁴·4 < 2⁻⁵⁸` px, which the bound adds as [`UNDERFLOW_PAD`] (far below the slack).

use super::FAR;
use crate::{Draw, DrawList, UniformValue, DRAW_INSTANCED};

/// The binding uniform the executor's program vertex stage reads its canvas transform from (a
/// column-major `mat4`).
pub const CANVAS_MATRIX_UNIFORM: &str = "gsw_canvas_matrix";
/// The binding uniform holding that transform's affine inverse.
pub const CANVAS_INVERSE_UNIFORM: &str = "gsw_canvas_inverse";

/// The largest proven distance, in pixels, between where a keeps-positions program places a vertex
/// and the exact `final · pos` for which a draw keeps its geometry bounds: 2/128 px, under the
/// builtin's 3/128 at [`FAR`] (see the module docs).
pub const PROGRAM_SLACK: f64 = 1.0 / 64.0;

/// The largest magnitude of a canvas, inverse or row entry, or of a vertex coordinate, for which
/// [`error_bound`] answers (2³²: see the module docs on underflow).
const MAX_INPUT: f64 = 4_294_967_296.0;

/// The underflow loss [`error_bound`] adds, in pixels: at least `3·2⁻¹²⁶·2⁶⁴·4` under
/// [`MAX_INPUT`].
const UNDERFLOW_PAD: f64 = 1.0e-15;

/// Distinct item rows one draw is checked per before it keeps its scissor instead.
const MAX_ROWS: usize = 64;

/// The item rows a draw's vertices use, each with the largest `|x|` and `|y|` of its vertices'
/// item-local positions: the error bound grows with both, so checking each row at its largest
/// magnitudes checks every vertex. None: an instanced draw, or indices outside the list.
pub(crate) fn rows(list: &DrawList, draw: &Draw) -> Option<Vec<([f32; 6], [f64; 2])>> {
    if draw.flags & DRAW_INSTANCED != 0 {
        return None;
    }
    let range = super::index_range(list, draw);
    let mut rows: Vec<(u32, [f64; 2])> = Vec::new();
    for &i in &list.indices[range] {
        let v = list.vertices.get(i as usize)?;
        let p = [f64::from(v.pos[0]).abs(), f64::from(v.pos[1]).abs()];
        if let Some(r) = rows.iter_mut().rev().find(|r| r.0 == v.item) {
            r.1 = [r.1[0].max(p[0]), r.1[1].max(p[1])];
        } else if rows.len() < MAX_ROWS {
            rows.push((v.item, p));
        } else {
            return None;
        }
    }
    Some(
        rows.into_iter()
            .map(|(item, p)| {
                let x = list.items.get(item as usize).map_or(super::IDENTITY, |r| r.xform);
                (x, p)
            })
            .collect(),
    )
}

/// Whether binding `slot`'s program places every vertex of `rows` within [`PROGRAM_SLACK`] of
/// `final · pos` (the program's code is taken to keep positions: the caller checked
/// [`ProgramFacts::vertex_moves`](super::ProgramFacts::vertex_moves)).
pub(crate) fn places(list: &DrawList, slot: u32, rows: &[([f32; 6], [f64; 2])]) -> bool {
    let Some(canvas) = canvas_pair(list, slot) else {
        return false;
    };
    rows.iter()
        .all(|(x, p)| error_bound(&canvas, x, *p).is_some_and(|e| e <= PROGRAM_SLACK))
}

/// [`rows`] then [`places`]: draw `d` (binding `slot`) keeps positions within the slack.
pub(crate) fn draw_places(list: &DrawList, d: usize, slot: u32) -> bool {
    rows(list, &list.draws[d]).is_some_and(|r| places(list, slot, &r))
}

/// A binding's canvas transform and the inverse it carries, as 2x3 Godot columns
/// (`[a, b, c, d, tx, ty]`: `x' = a·x + c·y + tx`, `y' = b·x + d·y + ty`).
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct CanvasPair {
    pub canvas: [f32; 6],
    pub inverse: [f32; 6],
}

/// Binding `slot`'s canvas pair: both uniforms present once each, 16 finite floats, and each a 2D
/// affine transform embedded in a `mat4` (the third and fourth rows and columns the identity's).
/// An executor leaves a uniform a binding omits as GL last had it, so a missing one is unknown.
pub(crate) fn canvas_pair(list: &DrawList, slot: u32) -> Option<CanvasPair> {
    let b = list.bindings.get(slot as usize)?;
    let mat = |name: &str| -> Option<[f32; 6]> {
        let mut found = b.uniforms.iter().filter(|u| &*u.name == name);
        let u = found.next()?;
        if found.next().is_some() {
            return None;
        }
        let UniformValue::Float(m) = &u.value else {
            return None;
        };
        let m: &[f32; 16] = m.as_slice().try_into().ok()?;
        let embedded = m.iter().all(|v| v.is_finite())
            && [m[2], m[3], m[6], m[7], m[8], m[9], m[11], m[14]] == [0.0; 8]
            && m[10] == 1.0
            && m[15] == 1.0;
        embedded.then_some([m[0], m[1], m[4], m[5], m[12], m[13]])
    };
    Some(CanvasPair {
        canvas: mat(CANVAS_MATRIX_UNIFORM)?,
        inverse: mat(CANVAS_INVERSE_UNIFORM)?,
    })
}

/// `γₙ` for f32 (see the module docs).
fn gamma(n: f64) -> f64 {
    let u = f64::powi(2.0, -24);
    n * u / (1.0 - n * u)
}

/// `|m|·(q, 1)` for a 2x3 affine `m` (Godot columns) and a non-negative `q`.
fn abs_apply(m: &[f64; 6], q: [f64; 2]) -> [f64; 2] {
    [
        m[0].abs() * q[0] + m[2].abs() * q[1] + m[4].abs(),
        m[1].abs() * q[0] + m[3].abs() * q[1] + m[5].abs(),
    ]
}

/// A bound, in pixels on either axis, on the distance between the executor's program vertex stage
/// placing an item-local point `p` with `|p| ≤ p_abs` (row transform `x`, the canvas pair `c`, a
/// `vertex()` that leaves `VERTEX` alone) and the exact `x · p`. None when an intermediate term
/// passes [`FAR`], an input passes [`MAX_INPUT`], or anything is not finite.
///
/// The executor computes, each step a `mat4` product of 4-term dot products (zero terms exact):
/// `M = fl(canvas⁻¹ · final)`, `v₁ = fl(M · p)`, `v₂ = fl(canvas · v₁)`. With `W = |canvas⁻¹|·|final|·p̄`
/// (`p̄ = (|p|, 1)`), `|M - canvas⁻¹·final|·p̄ ≤ γ₄·W` and `|v₁ - M·p| ≤ γ₄·|M|·p̄`, so
/// `|v₁ - canvas⁻¹·final·p| ≤ e₁ = γ₄·(2 + γ₄)·W`; then
/// `|v₂ - canvas·canvas⁻¹·final·p| ≤ |A|·e₁ + γ₄·|canvas|·(W + e₁, 1)`, `A` the canvas's linear part.
/// Last, `canvas·canvas⁻¹ - I = D` exactly in f64 from the f32 values (each product of two f32s is
/// exact; the few sums are padded by 2⁻⁵⁰ of their terms), adding `|D|·(|final|·p̄, 1)`.
pub(crate) fn error_bound(c: &CanvasPair, x: &[f32; 6], p_abs: [f64; 2]) -> Option<f64> {
    let f = x.map(f64::from);
    let cm = c.canvas.map(f64::from);
    let ci = c.inverse.map(f64::from);
    if !f
        .iter()
        .chain(&cm)
        .chain(&ci)
        .chain(&p_abs)
        .all(|v| v.abs() <= MAX_INPUT)
    {
        return None;
    }
    let g = gamma(4.0);
    // |final|·p̄: the builtin's own terms.
    let q = abs_apply(&f, p_abs);
    let w = abs_apply(&ci, q);
    let e1 = [g * (2.0 + g) * w[0], g * (2.0 + g) * w[1]];
    let v1 = [w[0] + e1[0], w[1] + e1[1]];
    let outer = abs_apply(&cm, v1);
    if ![q[0], q[1], w[0], w[1], outer[0], outer[1]]
        .iter()
        .all(|t| t.is_finite() && *t <= FAR)
    {
        return None;
    }
    let lin = [
        cm[0].abs() * e1[0] + cm[2].abs() * e1[1],
        cm[1].abs() * e1[0] + cm[3].abs() * e1[1],
    ];
    // D = canvas · canvas⁻¹ - I, as affine columns, with each entry's own f64 rounding padded.
    let pad = f64::powi(2.0, -50);
    let d = [
        (cm[0] * ci[0] + cm[2] * ci[1] - 1.0).abs()
            + pad * (cm[0] * ci[0]).abs().max((cm[2] * ci[1]).abs()).max(1.0),
        (cm[1] * ci[0] + cm[3] * ci[1]).abs()
            + pad * (cm[1] * ci[0]).abs().max((cm[3] * ci[1]).abs()),
        (cm[0] * ci[2] + cm[2] * ci[3]).abs()
            + pad * (cm[0] * ci[2]).abs().max((cm[2] * ci[3]).abs()),
        (cm[1] * ci[2] + cm[3] * ci[3] - 1.0).abs()
            + pad * (cm[1] * ci[2]).abs().max((cm[3] * ci[3]).abs()).max(1.0),
        (cm[0] * ci[4] + cm[2] * ci[5] + cm[4]).abs()
            + pad * (cm[0] * ci[4]).abs().max((cm[2] * ci[5]).abs()).max(cm[4].abs()),
        (cm[1] * ci[4] + cm[3] * ci[5] + cm[5]).abs()
            + pad * (cm[1] * ci[4]).abs().max((cm[3] * ci[5]).abs()).max(cm[5].abs()),
    ];
    let dq = abs_apply(&d, q);
    // `place` itself rounds in f64: pad by 2⁻⁴⁸ of the builtin's terms.
    let e = [
        lin[0] + g * outer[0] + dq[0] + q[0] * f64::powi(2.0, -48) + UNDERFLOW_PAD,
        lin[1] + g * outer[1] + dq[1] + q[1] * f64::powi(2.0, -48) + UNDERFLOW_PAD,
    ];
    let worst = e[0].max(e[1]);
    worst.is_finite().then_some(worst)
}

#[cfg(test)]
mod tests {
    use super::*;

    const I: [f32; 6] = [1.0, 0.0, 0.0, 1.0, 0.0, 0.0];

    /// The f32 affine inverse Godot computes (`Transform2D::affine_inverse`).
    fn inverse(m: [f32; 6]) -> [f32; 6] {
        let det = m[0] * m[3] - m[1] * m[2];
        let idet = 1.0 / det;
        let (a, b, c, d) = (m[3] * idet, -m[1] * idet, -m[2] * idet, m[0] * idet);
        [a, b, c, d, -(a * m[4] + c * m[5]), -(b * m[4] + d * m[5])]
    }

    /// The executor's vertex stage in f32 (non-instanced, VERTEX untouched), each dot product
    /// in the order the shader writes it.
    fn program_f32(c: &CanvasPair, x: &[f32; 6], p: [f32; 2]) -> [f32; 2] {
        let (cm, ci) = (c.canvas, c.inverse);
        let m = [
            ci[0] * x[0] + ci[2] * x[1],
            ci[1] * x[0] + ci[3] * x[1],
            ci[0] * x[2] + ci[2] * x[3],
            ci[1] * x[2] + ci[3] * x[3],
            ci[0] * x[4] + ci[2] * x[5] + ci[4],
            ci[1] * x[4] + ci[3] * x[5] + ci[5],
        ];
        let v1 = [m[0] * p[0] + m[2] * p[1] + m[4], m[1] * p[0] + m[3] * p[1] + m[5]];
        [
            cm[0] * v1[0] + cm[2] * v1[1] + cm[4],
            cm[1] * v1[0] + cm[3] * v1[1] + cm[5],
        ]
    }

    #[test]
    fn identity_canvas_is_within_the_slack_and_far_terms_are_refused() {
        let c = CanvasPair { canvas: I, inverse: I };
        let e = error_bound(&c, &[1.0, 0.0, 0.0, 1.0, 1800.0, 900.0], [200.0, 300.0]).unwrap();
        assert!(e <= PROGRAM_SLACK, "{e}");
        assert_eq!(error_bound(&c, &I, [FAR * 2.0, 0.0]), None);
    }

    /// The bound holds the f32 arithmetic the shader runs, for awkward canvas transforms.
    #[test]
    fn bound_covers_the_f32_program_stage() {
        let canvases: [[f32; 6]; 4] = [
            [0.6666667, 0.0, 0.0, 0.6666667, 13.25, -7.5],
            [1.37, 0.21, -0.18, 1.41, 211.3, 97.7],
            [0.333, 0.0, 0.0, 0.333, 0.1, 0.1],
            [2.5, 0.0, 0.0, 2.5, -1503.1, 801.9],
        ];
        let mut seed = 0x1234_5678u32;
        let mut rnd = || {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            f64::from(seed) / f64::from(u32::MAX)
        };
        for cm in canvases {
            let c = CanvasPair { canvas: cm, inverse: inverse(cm) };
            let mut checked = 0;
            for _ in 0..2000 {
                let model = [
                    (rnd() * 2.0 - 1.0) as f32,
                    (rnd() * 0.4 - 0.2) as f32,
                    (rnd() * 0.4 - 0.2) as f32,
                    (rnd() * 2.0 - 1.0) as f32,
                    (rnd() * 1600.0) as f32,
                    (rnd() * 900.0) as f32,
                ];
                // final = canvas · model, rounded to f32 as the row carries it.
                let x = [
                    cm[0] * model[0] + cm[2] * model[1],
                    cm[1] * model[0] + cm[3] * model[1],
                    cm[0] * model[2] + cm[2] * model[3],
                    cm[1] * model[2] + cm[3] * model[3],
                    cm[0] * model[4] + cm[2] * model[5] + cm[4],
                    cm[1] * model[4] + cm[3] * model[5] + cm[5],
                ];
                let p = [(rnd() * 400.0 - 200.0) as f32, (rnd() * 400.0 - 200.0) as f32];
                let Some(e) = error_bound(&c, &x, [f64::from(p[0]).abs(), f64::from(p[1]).abs()])
                else {
                    continue;
                };
                let got = program_f32(&c, &x, p);
                let exact = super::super::place(&x, None, p);
                for k in 0..2 {
                    let off = (f64::from(got[k]) - exact[k]).abs();
                    assert!(off <= e, "canvas {cm:?} row {x:?} p {p:?}: off {off} > bound {e}");
                }
                assert!(e <= PROGRAM_SLACK, "canvas {cm:?} row {x:?}: bound {e}");
                checked += 1;
            }
            assert_eq!(checked, 2000, "canvas {cm:?}");
        }
    }

    /// A canvas so large that `canvas⁻¹ · final` underflows in f32: the shader lands 12-15 px off
    /// while the rounding model alone would claim a tiny error, so the bound refuses to answer.
    #[test]
    fn inputs_past_the_underflow_guard_prove_nothing() {
        let cm: [f32; 6] = [f32::powi(2.0, 126), 0.0, 0.5, 1.0, 0.0, 0.0];
        let c = CanvasPair { canvas: cm, inverse: inverse(cm) };
        let x: [f32; 6] = [1.0, 0.0, 0.0, f32::powi(2.0, -24), 0.0, 0.0];
        let two24 = f32::powi(2.0, 24);
        for (p, exact) in [([20.0, 24.0 * two24], 20.0), ([28.0, 30.0 * two24], 28.0)] {
            // The shader's own arithmetic really is off by pixels here.
            let got = program_f32(&c, &x, p);
            assert!((f64::from(got[0]) - exact).abs() > 1.0, "{got:?}");
            assert_eq!(error_bound(&c, &x, [f64::from(p[0]), f64::from(p[1])]), None);
        }
        // Under the guard the same shape answers.
        let small = CanvasPair { canvas: I, inverse: I };
        assert!(error_bound(&small, &x, [28.0, 30.0]).is_some());
        assert_eq!(error_bound(&small, &x, [28.0, MAX_INPUT * 2.0]), None);
    }

    #[test]
    fn a_canvas_pair_needs_both_affine_uniforms() {
        use crate::{Binding, Uniform};
        let mat = |m: [f32; 6]| {
            vec![
                m[0], m[1], 0.0, 0.0, m[2], m[3], 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, m[4], m[5], 0.0,
                1.0,
            ]
        };
        let with = |uniforms: Vec<Uniform>| {
            let mut l = DrawList::default();
            l.bindings.push(Binding { program: 1, uniforms, ..Binding::default() });
            canvas_pair(&l, 0)
        };
        let u = |name: &str, v: Vec<f32>| Uniform { name: name.into(), value: UniformValue::Float(v) };
        let m = [2.0, 0.0, 0.0, 2.0, 10.0, 4.0];
        assert_eq!(
            with(vec![u(CANVAS_MATRIX_UNIFORM, mat(m)), u(CANVAS_INVERSE_UNIFORM, mat(inverse(m)))]),
            Some(CanvasPair { canvas: m, inverse: inverse(m) })
        );
        assert_eq!(with(vec![u(CANVAS_MATRIX_UNIFORM, mat(m))]), None);
        let mut skew = mat(m);
        skew[3] = 0.5;
        assert_eq!(
            with(vec![u(CANVAS_MATRIX_UNIFORM, skew), u(CANVAS_INVERSE_UNIFORM, mat(inverse(m)))]),
            None
        );
        assert_eq!(
            with(vec![
                u(CANVAS_MATRIX_UNIFORM, mat(m)),
                u(CANVAS_INVERSE_UNIFORM, mat(inverse(m))),
                u(CANVAS_INVERSE_UNIFORM, mat(m)),
            ]),
            None
        );
    }
}
