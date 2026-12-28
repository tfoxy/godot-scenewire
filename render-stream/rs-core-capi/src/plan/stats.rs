//! Geometry replay, parameter variants and statistics.

use super::*;

/// `_replay_geometry()`: one /4 immediate-geometry or command-list-state command.
pub(super) fn replay_geometry(
    ops: &mut OpBuf,
    rid: RidRef,
    cmd: &Command,
    cmds: &Commands,
    tex: RidRef,
    sab: Sabotage,
) {
    match cmd {
        Command::Line {
            aa,
            from,
            to,
            colour,
            width,
        } => {
            ops.op(Op::AddLine, 1);
            ops.rid(rid);
            ops.fs(from);
            ops.fs(to);
            ops.fs(colour);
            ops.f(*width);
            ops.b(*aa);
        }
        Command::Polyline {
            aa,
            width,
            points,
            colors,
        }
        | Command::Multiline {
            aa,
            width,
            points,
            colors,
        } => {
            let op = if matches!(cmd, Command::Polyline { .. }) {
                Op::AddPolyline
            } else {
                Op::AddMultiline
            };
            ops.op(op, 1);
            ops.rid(rid);
            ops.farray(cmds.pairs(*points), 2);
            ops.farray(cmds.quads(*colors), 4);
            ops.f(*width);
            ops.b(*aa);
        }
        Command::Circle {
            aa,
            position,
            radius,
            colour,
        } => {
            ops.op(Op::AddCircle, 1);
            ops.rid(rid);
            ops.fs(position);
            ops.f(*radius);
            ops.fs(colour);
            ops.b(*aa);
        }
        Command::Primitive {
            points,
            colors,
            uvs,
            ..
        }
        | Command::Polygon {
            points,
            colors,
            uvs,
            ..
        } => {
            let op = if matches!(cmd, Command::Primitive { .. }) {
                Op::AddPrimitive
            } else {
                Op::AddPolygon
            };
            ops.op(op, 1);
            ops.rid(rid);
            ops.farray(cmds.pairs(*points), 2);
            ops.farray(cmds.quads(*colors), 4);
            ops.farray(cmds.pairs(*uvs), 2);
            ops.rid(tex);
        }
        Command::TriangleArray {
            count,
            points,
            colors,
            uvs,
            indices,
            ..
        } => {
            ops.op(Op::AddTriangleArray, 1);
            ops.rid(rid);
            ops.iarray(cmds.ints(*indices));
            ops.farray(cmds.pairs(*points), 2);
            ops.farray(cmds.quads(*colors), 4);
            ops.farray(cmds.pairs(*uvs), 2);
            ops.rid(tex);
            ops.i64(*count);
        }
        Command::NinePatch {
            rect,
            source,
            margins,
            x_axis,
            y_axis,
            draw_center,
            modulate,
            ..
        } => {
            let (x, y) = if sab.ignore_nine_patch_axis {
                (Axis::Stretch, Axis::Stretch)
            } else {
                (*x_axis, *y_axis)
            };
            ops.op(Op::AddNinePatch, 1);
            ops.rid(rid);
            ops.fs(rect);
            ops.fs(source);
            ops.rid(tex);
            ops.fs(margins);
            ops.u(axis_index(x));
            ops.u(axis_index(y));
            ops.b(*draw_center);
            ops.fs(modulate);
        }
        Command::SetTransform { transform } => {
            ops.op(Op::AddSetTransform, 1);
            ops.rid(rid);
            ops.fs(transform);
        }
        Command::ClipIgnore { ignore } => {
            ops.op(Op::AddClipIgnore, 1);
            ops.rid(rid);
            ops.b(*ignore);
        }
        _ => unreachable!("not a geometry command"),
    }
}

/// `_param_variant()` for every type but `rid`: the exact Variant the host's engine received.
pub(super) fn write_param_variant(v: &mut Vt, p: &Param) {
    use VariantType as T;
    let vals: Vec<f64> = match &p.value {
        ParamValue::Nil => {
            v.nil();
            return;
        }
        ParamValue::Tex(_) => {
            v.nil();
            return;
        }
        ParamValue::Scalar(x) => vec![*x],
        ParamValue::Flat(xs) => xs.clone(),
        ParamValue::Nested { values, .. } => values.clone(),
    };
    let ints = |n: usize| -> Vec<i64> { vals.iter().take(n).map(|x| *x as i64).collect() };
    let f = |n: usize| -> Vec<f64> { vals.iter().take(n).copied().collect() };
    match p.ty {
        T::Nil | T::Rid => v.nil(),
        T::Bool => v.bool(vals[0] != 0.0),
        T::Int => v.int(vals[0] as i64),
        T::Float => v.float(vals[0]),
        T::Vector2 => v.math_f(gd::VECTOR2, &f(2)),
        T::Vector2i => v.math_i(gd::VECTOR2I, &ints(2)),
        T::Rect2 => v.math_f(gd::RECT2, &f(4)),
        T::Rect2i => v.math_i(gd::RECT2I, &ints(4)),
        T::Vector3 => v.math_f(gd::VECTOR3, &f(3)),
        T::Vector3i => v.math_i(gd::VECTOR3I, &ints(3)),
        T::Transform2d => v.math_f(gd::TRANSFORM2D, &f(6)),
        T::Vector4 => v.math_f(gd::VECTOR4, &f(4)),
        T::Vector4i => v.math_i(gd::VECTOR4I, &ints(4)),
        T::Plane => v.math_f(gd::PLANE, &f(4)),
        T::Quaternion => v.math_f(gd::QUATERNION, &f(4)),
        T::Aabb => v.math_f(gd::AABB, &f(6)),
        T::Basis => v.math_f(gd::BASIS, &f(9)),
        T::Transform3d => v.math_f(gd::TRANSFORM3D, &f(12)),
        T::Projection => v.math_f(gd::PROJECTION, &f(16)),
        T::Color => v.math_f(gd::COLOR, &f(4)),
        T::PackedInt32Array => {
            let xs: Vec<i64> = vals.iter().map(|x| *x as i64).collect();
            v.packed_i(gd::PACKED_INT32_ARRAY, &xs)
        }
        T::PackedInt64Array => {
            let xs: Vec<i64> = vals.iter().map(|x| *x as i64).collect();
            v.packed_i(gd::PACKED_INT64_ARRAY, &xs)
        }
        T::PackedFloat32Array => v.packed_f(gd::PACKED_FLOAT32_ARRAY, vals.len(), &vals),
        T::PackedFloat64Array => v.packed_f(gd::PACKED_FLOAT64_ARRAY, vals.len(), &vals),
        T::PackedVector2Array => v.packed_f(gd::PACKED_VECTOR2_ARRAY, vals.len() / 2, &vals),
        T::PackedVector3Array => v.packed_f(gd::PACKED_VECTOR3_ARRAY, vals.len() / 3, &vals),
        T::PackedVector4Array => v.packed_f(gd::PACKED_VECTOR4_ARRAY, vals.len() / 4, &vals),
        T::PackedColorArray => v.packed_f(gd::PACKED_COLOR_ARRAY, vals.len() / 4, &vals),
    }
}

fn int_dict(v: &mut Vt, entries: &[(&str, i64)]) {
    v.dict(entries.len());
    for (k, x) in entries {
        v.key(k);
        v.int(*x);
    }
}

/// apply_state()'s return Dictionary, in its key order. `item_calls` and `param_calls` (test
/// instrumentation of rs_applier.gd) are empty here.
// The stats Dictionary's inputs, one per counter group, written in its key order.
#[allow(clippy::too_many_arguments)]
pub(super) fn write_stats(
    v: &mut Vt,
    c: &Counters,
    rs_calls: i64,
    unsupported: &[UnsupportedCommand],
    uploads: &[Upload],
    mesh_uploads: &MeshUploadRows,
    skipped: &[SkippedShader],
    default_maps: &[DefaultMap],
    summary_uploads: bool,
) {
    // PM1: `multimesh_commands_undrawn` is a key only when non-zero; PM2: so is
    // `multimesh_resources` (only when one of its counters is).
    let mm_resources = [
        ("multimeshes_created", c.mm_created),
        ("multimeshes_freed", c.mm_freed),
        ("allocations", c.mm_allocations),
        ("mesh_sets", c.mm_mesh_sets),
        ("custom_aabb_sets", c.mm_aabb_sets),
        ("visible_sets", c.mm_visible_sets),
        ("buffer_sets", c.mm_buffer_sets),
        ("buffer_bytes", c.mm_buffer_bytes),
        ("multimesh_commands", c.multimesh_commands),
        ("skipped_multimesh_commands", c.skipped_multimesh_commands),
    ];
    let mm_any = mm_resources.iter().any(|(_, n)| *n != 0);
    // PM6a: `particles_resources`, only when one of its counters is non-zero.
    let mut pt_resources = vec![
        ("particles_created", c.pt_created),
        ("particles_freed", c.pt_freed),
        ("setters", c.pt_setters),
        ("seed_sets", c.pt_seed_sets),
        ("material_sets", c.pt_material_sets),
        ("draw_pass_sets", c.pt_draw_pass_sets),
        ("subemitter_sets", c.pt_subemitter_sets),
        ("restarts", c.pt_restarts),
        ("process_requests", c.pt_process_requests),
        ("emits", c.pt_emits),
        ("emits_dropped", c.pt_emits_dropped),
        ("particles_commands", c.particles_commands),
        ("skipped_particles_commands", c.skipped_particles_commands),
    ];
    if c.pt_trails_skipped > 0 {
        pt_resources.push(("trails_skipped", c.pt_trails_skipped));
    }
    // FOG-T: only when an emitter was skipped, so every other stream's stats are unchanged.
    if c.pt_synthetic_skipped > 0 {
        pt_resources.push(("synthetic_skipped", c.pt_synthetic_skipped));
    }
    // PFB: only when a colour was linearized, so every other stream's stats are unchanged.
    if c.particle_colors_linearized > 0 {
        pt_resources.push(("colors_linearized", c.particle_colors_linearized));
    }
    // PSE: likewise only when a shader's emit_subparticle calls were stubbed.
    if c.shaders_subparticles_stubbed > 0 {
        pt_resources.push(("shaders_subparticles_stubbed", c.shaders_subparticles_stubbed));
    }
    if c.process_variants_created != 0 || c.process_variants_freed != 0 {
        pt_resources.push(("process_variants_created", c.process_variants_created));
        pt_resources.push(("process_variants_freed", c.process_variants_freed));
        pt_resources.push(("process_variants_resident", c.process_variants_resident));
    }
    let pt_any = pt_resources.iter().any(|(_, n)| *n != 0);
    v.dict(
        18 + (c.multimesh_commands_undrawn > 0) as usize
            + mm_any as usize
            + (c.particles_commands_undrawn > 0) as usize
            + pt_any as usize
            + summary_uploads as usize
            + !default_maps.is_empty() as usize,
    );
    v.key("created");
    v.int(c.created);
    v.key("freed");
    v.int(c.freed);
    v.key("reparented");
    v.int(c.reparented);
    v.key("commands_replayed");
    v.int(c.replayed);
    v.key("rs_calls");
    v.int(rs_calls);
    // Only when a map fell back to the engine's default.
    if !default_maps.is_empty() {
        v.key("default_maps");
        v.array(default_maps.len());
        for m in default_maps {
            v.dict(2);
            v.key("texture");
            v.int(m.texture as i64);
            v.key("map");
            v.str(m.map);
        }
    }
    v.key("unsupported_commands");
    v.array(unsupported.len());
    for u in unsupported {
        v.dict(3);
        v.key("item");
        v.int(u.item as i64);
        v.key("name");
        v.str(&u.name);
        v.key("reason");
        v.str(u.reason);
    }
    v.key("resources");
    int_dict(
        v,
        &[
            ("created", c.tex_created),
            ("updated", c.tex_updated),
            ("replaced", c.tex_replaced),
            ("freed", c.tex_freed),
            ("upload_bytes", c.upload_bytes),
            ("skipped_commands", c.skipped),
        ],
    );
    v.key("uploads");
    if summary_uploads {
        v.int(uploads.len() as i64);
        v.key("upload_count");
        v.int(uploads.iter().filter(|u| u.op != "placeholder").count() as i64);
    } else {
        v.array(uploads.len());
        for u in uploads {
            v.dict(if u.encoding.is_some() { 5 } else { 4 });
            v.key("id");
            v.int(u.id as i64);
            v.key("hash");
            v.opt_str(u.hash.map(|h| h.to_hex()).as_deref());
            v.key("op");
            v.str(u.op);
            v.key("data_bytes");
            v.int(u.data_bytes);
            if let Some(e) = u.encoding {
                v.key("encoding");
                v.str(e);
            }
        }
    }
    v.key("item_calls");
    v.array(0);
    v.key("msdf_commands");
    v.int(c.msdf);
    v.key("geometry_commands");
    v.int(c.geometry);
    v.key("mesh_commands");
    v.int(c.mesh_commands);
    // /11 (PM1) only in practice: below /11 there is no add_multimesh, and the stats stay
    // byte-identical.
    if c.multimesh_commands_undrawn > 0 {
        v.key("multimesh_commands_undrawn");
        v.int(c.multimesh_commands_undrawn);
    }
    // /12 (PM5) only in practice: below /12 there is no add_particles, and the stats stay
    // byte-identical.
    if c.particles_commands_undrawn > 0 {
        v.key("particles_commands_undrawn");
        v.int(c.particles_commands_undrawn);
    }
    if mm_any {
        v.key("multimesh_resources");
        int_dict(v, &mm_resources);
    }
    if pt_any {
        v.key("particles_resources");
        int_dict(v, &pt_resources);
    }
    v.key("mesh_resources");
    let mut mesh_resources = vec![
        ("meshes_created", c.meshes_created),
        ("meshes_rebuilt", c.meshes_rebuilt),
        ("meshes_freed", c.meshes_freed),
        ("surface_updates", c.surface_updates),
        ("mesh_upload_bytes", c.mesh_upload_bytes),
        ("skipped_mesh_commands", c.skipped_mesh),
    ];
    // /11 only in practice: below /11 no mesh is dynamic, and the stats stay byte-identical.
    if c.meshes_dynamic_undrawn > 0 {
        mesh_resources.push(("meshes_dynamic_undrawn", c.meshes_dynamic_undrawn));
    }
    int_dict(v, &mesh_resources);
    v.key("mesh_uploads");
    if summary_uploads {
        v.int(mesh_uploads.count as i64);
    } else {
        let mesh_uploads = mesh_uploads.rows.as_deref().unwrap_or(&[]);
        v.array(mesh_uploads.len());
        for u in mesh_uploads {
            v.dict(5);
            v.key("id");
            v.int(u.id as i64);
            v.key("op");
            v.str(u.op);
            v.key("surfaces");
            v.array(u.surfaces.len());
            for s in &u.surfaces {
                v.int(*s);
            }
            v.key("buffers");
            v.array(u.buffers.len());
            for b in &u.buffers {
                v.str(b);
            }
            v.key("bytes");
            v.int(u.bytes);
        }
    }
    v.key("material_resources");
    int_dict(
        v,
        &[
            ("shaders_created", c.shaders_created),
            ("shader_code_sets", c.shader_code_sets),
            ("shaders_freed", c.shaders_freed),
            ("default_texture_sets", c.default_texture_sets),
            ("materials_created", c.materials_created),
            ("materials_freed", c.materials_freed),
            ("material_shader_sets", c.material_shader_sets),
            ("param_sets", c.param_sets),
            ("instance_param_sets", c.instance_param_sets),
            ("material_sets", c.material_sets),
            ("use_parent_material_sets", c.use_parent_material_sets),
            ("modulate_sets", c.modulate_sets),
        ],
    );
    v.key("skipped_shaders");
    v.array(skipped.len());
    for s in skipped {
        v.dict(4);
        v.key("id");
        v.int(s.id as i64);
        v.key("hash");
        v.str(&s.hash);
        v.key("reason");
        v.str(s.reason);
        v.key("detail");
        v.str(&s.detail);
    }
    v.key("param_calls");
    v.array(0);
    v.key("canvas_resources");
    int_dict(
        v,
        &[
            ("canvases_created", c.canvases_created),
            ("canvas_attach", c.canvas_attach),
            ("canvas_stacking_sets", c.canvas_stacking_sets),
            ("canvas_group_sets", c.canvas_group_sets),
            ("backbuffer_copy_sets", c.backbuffer_copy_sets),
        ],
    );
}

/// PM6a: `RS::ParticlesMode`, `RS::ParticlesDrawOrder` and `RS::ParticlesTransformAlign` as ints.
pub(super) fn pt_mode(e: &Particles) -> i64 {
    match e.mode {
        ParticlesMode::D2 => 0,
        ParticlesMode::D3 => 1,
    }
}

pub(super) fn pt_order(e: &Particles) -> i64 {
    match e.draw_order {
        ParticlesDrawOrder::Index => 0,
        ParticlesDrawOrder::Lifetime => 1,
        ParticlesDrawOrder::ReverseLifetime => 2,
        ParticlesDrawOrder::ViewDepth => 3,
    }
}

pub(super) fn pt_align(e: &Particles) -> i64 {
    match e.transform_align {
        ParticlesTransformAlign::Disabled => 0,
        ParticlesTransformAlign::ZBillboard => 1,
        ParticlesTransformAlign::YToVelocity => 2,
        ParticlesTransformAlign::ZBillboardYToVelocity => 3,
    }
}
