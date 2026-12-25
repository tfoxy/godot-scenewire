//! Convert decoded metadata into resolved-state entries and walk texture dependencies.

use super::*;

/// PH2: `*dst = src.iter().map(|p| lift_param(p, f64b)).collect()`, reusing `dst`'s parameter
/// list, each name that is already the same, and each packed value's floats.
pub(super) fn lift_params_into(dst: &mut Vec<Param>, src: &[meta::ParamMeta], f64b: F64s) {
    dst.truncate(src.len());
    for (d, p) in dst.iter_mut().zip(src) {
        if d.name != p.name {
            d.name = p.name.clone();
        }
        d.ty = p.ty;
        lift_value_into(&mut d.value, p, f64b);
    }
    for p in &src[dst.len()..] {
        dst.push(lift_param(p, f64b));
    }
}

/// [`lift_param`]'s value, into `dst` (reusing its floats when it holds a vector).
fn lift_value_into(dst: &mut ParamValue, p: &meta::ParamMeta, f64b: F64s) {
    let comps = p.ty.components() as usize;
    let f = p.f as usize;
    let fill = |v: &mut Vec<f64>, n: usize| {
        v.clear();
        v.extend((f..f + n).map(|i| f64b.get(i)));
    };
    match p.ty {
        VariantType::Nil => *dst = ParamValue::Nil,
        VariantType::Rid => *dst = ParamValue::Tex(p.tex.unwrap_or(0)),
        t if t.is_packed() => {
            let n = p.n as usize * comps;
            let mut flat = match std::mem::replace(dst, ParamValue::Nil) {
                ParamValue::Flat(v) | ParamValue::Nested { values: v, .. } => v,
                _ => Vec::new(),
            };
            fill(&mut flat, n);
            *dst = if comps == 1 {
                ParamValue::Flat(flat)
            } else {
                ParamValue::Nested {
                    components: comps as u32,
                    values: flat,
                }
            };
        }
        _ => {
            if comps == 1 {
                *dst = ParamValue::Scalar(f64b.get(f));
            } else {
                let mut flat = match std::mem::replace(dst, ParamValue::Nil) {
                    ParamValue::Flat(v) | ParamValue::Nested { values: v, .. } => v,
                    _ => Vec::new(),
                };
                fill(&mut flat, comps);
                *dst = ParamValue::Flat(flat);
            }
        }
    }
}

pub(super) fn lift_param(p: &meta::ParamMeta, f64b: F64s) -> Param {
    let comps = p.ty.components() as usize;
    let f = p.f as usize;
    let value = match p.ty {
        VariantType::Nil => ParamValue::Nil,
        VariantType::Rid => ParamValue::Tex(p.tex.unwrap_or(0)),
        t if t.is_packed() => {
            let n = p.n as usize * comps;
            let flat: Vec<f64> = (f..f + n).map(|i| f64b.get(i)).collect();
            if comps == 1 {
                ParamValue::Flat(flat)
            } else {
                ParamValue::Nested {
                    components: comps as u32,
                    values: flat,
                }
            }
        }
        _ => {
            if comps == 1 {
                ParamValue::Scalar(f64b.get(f))
            } else {
                ParamValue::Flat((f..f + comps).map(|i| f64b.get(i)).collect())
            }
        }
    };
    Param {
        name: p.name.clone(),
        ty: p.ty,
        value,
    }
}

/// render-stream.md "Canvas 2D": the clear colour and each map shading, lifted from `param_f64`
/// into the transaction's own entries. Their offsets are already checked.
pub(super) fn lift_canvas2d(tx: &mut TxMeta, f64b: F64s, offset: usize) -> Result<(), Error> {
    let four = |f: u64, what: &str| -> Result<[f32; 4], Error> {
        let mut out = [0.0; 4];
        for (k, out) in out.iter_mut().enumerate() {
            let wide = f64b.get(f as usize + k);
            *out = wide as f32;
            if !out.is_finite() || f64::from(*out) != wide {
                return Err(Error::new(
                    "meta-schema",
                    format!("record at offset {offset}: {what} is not a finite binary32 value"),
                ));
            }
        }
        Ok(out)
    };
    for &(i, f) in &tx.map_shading {
        let shading = four(f, "a map shading number")?;
        if let Some(maps) = tx.textures[i as usize]
            .canvas
            .as_mut()
            .and_then(|c| c.maps.as_mut())
        {
            maps.specular_shininess = shading;
        }
    }
    if let Some(view) = tx.root_view.as_mut() {
        view.clear_color = four(view.f, "the root clear colour")?;
    }
    Ok(())
}

/// `liftCommand` for one item's commands, into `out`.
pub(super) fn lift_commands(cmds: &[CmdMeta], fb: F32s, ib: I32s, out: &mut Commands) {
    out.list.clear();
    out.f32s.clear();
    out.i32s.clear();
    out.list.reserve(cmds.len());
    for c in cmds {
        let f = c.f as usize;
        let span = |out: &mut Commands, at: usize, elems: u64, width: usize| -> Span {
            let start = out.f32s.len() as u32;
            fb.extend_into(at, elems as usize * width, &mut out.f32s);
            Span {
                start,
                len: elems as u32,
            }
        };
        let cmd = match c.op {
            Op::Rect => Command::Rect {
                aa: c.b1,
                rect: fb.arr(f),
                color: fb.arr(f + 4),
            },
            Op::TextureRect => Command::TextureRect {
                tex: c.tex,
                tile: c.b1,
                transpose: c.b2,
                rect: fb.arr(f),
                modulate: fb.arr(f + 4),
            },
            Op::TextureRectRegion => Command::TextureRectRegion {
                tex: c.tex,
                transpose: c.b1,
                clip_uv: c.b2,
                rect: fb.arr(f),
                src: fb.arr(f + 4),
                modulate: fb.arr(f + 8),
            },
            Op::Msdf => Command::MsdfTextureRectRegion {
                tex: c.tex,
                outline: c.outline,
                rect: fb.arr(f),
                src: fb.arr(f + 4),
                modulate: fb.arr(f + 8),
                px_range: fb.get(f + 12),
                scale: fb.get(f + 13),
            },
            Op::Line => Command::Line {
                aa: c.b1,
                from: fb.arr(f),
                to: fb.arr(f + 2),
                colour: fb.arr(f + 4),
                width: fb.get(f + 8),
            },
            Op::Polyline | Op::Multiline => {
                let width = fb.get(f);
                let points = span(out, f + 1, c.n, 2);
                let colors = span(out, f + 1 + 2 * c.n as usize, c.colors, 4);
                if c.op == Op::Polyline {
                    Command::Polyline {
                        aa: c.b1,
                        width,
                        points,
                        colors,
                    }
                } else {
                    Command::Multiline {
                        aa: c.b1,
                        width,
                        points,
                        colors,
                    }
                }
            }
            Op::Circle => Command::Circle {
                aa: c.b1,
                position: fb.arr(f),
                radius: fb.get(f + 2),
                colour: fb.arr(f + 3),
            },
            Op::Primitive | Op::Polygon | Op::TriangleArray => {
                let points = span(out, f, c.n, 2);
                let at = f + 2 * c.n as usize;
                let colors = span(out, at, c.colors, 4);
                let uvs = span(out, at + 4 * c.colors as usize, c.uvs, 2);
                match c.op {
                    Op::Primitive => Command::Primitive {
                        tex: c.tex,
                        points,
                        colors,
                        uvs,
                    },
                    Op::Polygon => Command::Polygon {
                        tex: c.tex,
                        points,
                        colors,
                        uvs,
                    },
                    _ => {
                        let start = out.i32s.len() as u32;
                        ib.extend_into(c.i as usize, c.indices as usize, &mut out.i32s);
                        let indices = Span {
                            start,
                            len: c.indices as u32,
                        };
                        Command::TriangleArray {
                            tex: c.tex,
                            count: c.count,
                            points,
                            colors,
                            uvs,
                            indices,
                        }
                    }
                }
            }
            Op::NinePatch => Command::NinePatch {
                tex: c.tex,
                rect: fb.arr(f),
                source: fb.arr(f + 4),
                margins: fb.arr(f + 8),
                x_axis: c.x_axis,
                y_axis: c.y_axis,
                draw_center: c.b1,
                modulate: fb.arr(f + 12),
            },
            Op::Mesh => Command::Mesh {
                mesh: c.mesh,
                tex: c.tex,
                transform: fb.arr(f),
                modulate: fb.arr(f + 6),
            },
            Op::SetTransform => Command::SetTransform {
                transform: fb.arr(f),
            },
            Op::ClipIgnore => Command::ClipIgnore { ignore: c.b1 },
            Op::Multimesh => Command::Multimesh {
                multimesh: c.mesh,
                tex: c.tex,
            },
            Op::Particles => Command::Particles {
                particles: c.mesh,
                tex: c.tex,
            },
            Op::Unsupported => Command::Unsupported {
                name: c.name.clone().unwrap_or_default(),
                reason: c.reason,
            },
        };
        out.list.push(cmd);
    }
}

pub(super) fn walk_eff(st: &ResolvedState, id: Id) -> Option<Id> {
    let mut cur = id;
    let limit = st.items.len() + 1;
    for _ in 0..limit {
        let it = st.items.get(&cur)?;
        if !it.use_parent_material {
            return it.material;
        }
        match it.parent {
            Some(Parent {
                kind: ParentKind::Item,
                id: p,
            }) if st.items.contains_key(&p) => cur = p,
            _ => return it.material,
        }
    }
    st.items.get(&cur).and_then(|i| i.material)
}

/// a reference to an `ok` proxy reads as a
/// reference to its `target`, once (no proxy exists below /16, so this is the entry itself there).
fn hop<'a>(st: &'a ResolvedState, t: &'a Texture) -> Option<&'a Texture> {
    match (t.kind, t.status, t.target) {
        (TextureKind::Proxy, EntryStatus::Ok, Some(x)) => st.textures.get(&x),
        (TextureKind::Proxy, EntryStatus::Ok, None) => None,
        _ => Some(t),
    }
}

pub(super) fn compute_u(st: &ResolvedState, id: Id) -> bool {
    let Some(t) = st.textures.get(&id).and_then(|t| hop(st, t)) else {
        return false;
    };
    if t.status == EntryStatus::Unsupported {
        return true;
    }
    t.kind == TextureKind::Canvas
        && t.canvas
            .as_ref()
            .and_then(|c| c.diffuse)
            .and_then(|d| st.textures.get(&d))
            .and_then(|d| hop(st, d))
            .is_some_and(|d| d.status == EntryStatus::Unsupported)
}

fn tex_unsupported(st: &ResolvedState, id: Id) -> bool {
    st.textures
        .get(&id)
        .is_some_and(|t| t.status == EntryStatus::Unsupported)
}

pub(super) fn compute_mat_unsup(st: &ResolvedState, id: Id) -> bool {
    let Some(m) = st.materials.get(&id) else {
        return false;
    };
    let mut unsup = m.status == EntryStatus::Unsupported;
    if !unsup {
        if let Some(s) = m.shader.and_then(|s| st.shaders.get(&s)) {
            if s.status == EntryStatus::Unsupported {
                unsup = true;
            }
            if s.default_textures
                .iter()
                .any(|d| tex_unsupported(st, d.tex))
            {
                unsup = true;
            }
        }
    }
    unsup
        || m.params.iter().any(|p| {
            p.ty == VariantType::Rid
                && matches!(p.value, ParamValue::Tex(t) if tex_unsupported(st, t))
        })
}
