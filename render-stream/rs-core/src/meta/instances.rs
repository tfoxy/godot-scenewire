//! Viewport, multimesh and particle instance metadata checks.

use super::*;

/// /16: one `viewports[]` entry (render-stream.md "Non-root viewports"). The key set and order are
/// `meta-schema`; the first wrong value is kept in [`ViewportMeta::bad`] for `viewport-entry`.
pub(super) fn check_viewport(ck: &mut Ck, v: Value) -> Result<ViewportMeta, Error> {
    let Some(f) = ck.fields(v, VIEWPORT_ENTRY_KEYS) else {
        return Err(ck.schema("a viewports[] entry has the wrong keys or key order"));
    };
    let mut bad: Option<Box<str>> = None;
    let mut note = |ok: bool, d: &str| {
        if !ok && bad.is_none() {
            bad = Some(d.into());
        }
    };
    let id = ck.id1(f.at(0));
    note(id.is_some(), "\"id\" is not an integer >= 1");
    let origin = ck.one_of(f.at(1), &["created", "adopted"]);
    note(origin.is_some(), "\"origin\" must be \"created\" or \"adopted\"");
    let parent = if ck.null(f.at(2)) {
        Some(None)
    } else {
        ck.id(f.at(2)).map(Some)
    };
    note(parent.is_some(), "\"parent\" is neither null nor an integer >= 0");
    let active = ck.boolean(f.at(3));
    note(active.is_some(), "\"active\" is not a boolean");
    let active_seq = ck.int_ge(f.at(4), 0);
    note(active_seq.is_some(), "\"active_seq\" is not an integer >= 0");
    let size = ck.arr(f.at(5)).and_then(|a| match a {
        &[w, h] => Some([ck.int_ge(w, 0)?, ck.int_ge(h, 0)?]),
        _ => None,
    });
    note(size.is_some(), "\"size\" is not two integers >= 0");
    let transparent = ck.boolean(f.at(6));
    note(transparent.is_some(), "\"transparent\" is not a boolean");
    let update = enum_of(ck, f.at(7), ViewportUpdate::ALL, ViewportUpdate::as_str);
    note(update.is_some(), "\"update\" is not an update mode");
    let once_seq = ck.int_ge(f.at(8), 0);
    note(once_seq.is_some(), "\"once_seq\" is not an integer >= 0");
    let clear = enum_of(ck, f.at(9), ViewportClear::ALL, ViewportClear::as_str);
    note(clear.is_some(), "\"clear\" is not a clear mode");
    let clear_seq = ck.int_ge(f.at(10), 0);
    note(clear_seq.is_some(), "\"clear_seq\" is not an integer >= 0");
    let flags = [11, 12, 13].map(|i| ck.boolean(f.at(i)));
    note(
        flags.iter().all(|x| x.is_some()),
        "\"disable_2d\"/\"renders_3d\"/\"hdr_2d\" is not a boolean",
    );
    let msaa_2d = ck.int(f.at(14)).filter(|x| (0..=3).contains(x));
    note(msaa_2d.is_some(), "\"msaa_2d\" is not 0, 1, 2 or 3");
    let mask = ck.int(f.at(15)).and_then(|x| u32::try_from(x).ok());
    note(mask.is_some(), "\"canvas_cull_mask\" is not an integer in 0..4294967295");
    let dtf = filter(ck, f.at(16)).filter(|&x| x != Filter::Default);
    note(dtf.is_some(), "\"default_texture_filter\" is invalid or \"default\"");
    let dtr = repeat(ck, f.at(17)).filter(|&x| x != Repeat::Default);
    note(dtr.is_some(), "\"default_texture_repeat\" is invalid or \"default\"");
    let snap = ck.arr(f.at(18)).and_then(|a| match a {
        &[t, v] => Some([ck.boolean(t)?, ck.boolean(v)?]),
        _ => None,
    });
    note(snap.is_some(), "\"snap_2d\" is not two booleans");
    let canvases = ck.arr(f.at(19)).and_then(|rows| {
        rows.iter()
            .map(|&r| match ck.arr(r)? {
                &[c, l, sl] => Some(ViewportCanvas {
                    canvas: ck.id(c)?,
                    layer: ck.int(l)?,
                    sublayer: ck.int(sl)?,
                }),
                _ => None,
            })
            .collect::<Option<Vec<_>>>()
    });
    note(
        canvases.is_some(),
        "\"canvases\" is not an array of [canvas id, layer, sublayer] integer rows",
    );
    let fo = ck.uint(f.at(20));
    note(fo.is_some(), "\"f\" is not an integer >= 0");
    Ok(ViewportMeta {
        id: id.unwrap_or(0),
        origin: if origin == Some(1) {
            Origin::Adopted
        } else {
            Origin::Created
        },
        parent: parent.flatten(),
        active: active.unwrap_or(false),
        active_seq: active_seq.unwrap_or(0),
        size: size.unwrap_or([0, 0]),
        transparent: transparent.unwrap_or(false),
        update: update.unwrap_or(ViewportUpdate::Disabled),
        once_seq: once_seq.unwrap_or(0),
        clear: clear.unwrap_or(ViewportClear::Always),
        clear_seq: clear_seq.unwrap_or(0),
        disable_2d: flags[0].unwrap_or(false),
        renders_3d: flags[1].unwrap_or(false),
        hdr_2d: flags[2].unwrap_or(false),
        msaa_2d: msaa_2d.unwrap_or(0) as u8,
        canvas_cull_mask: mask.unwrap_or(0),
        default_texture_filter: dtf.unwrap_or(Filter::Nearest),
        default_texture_repeat: dtr.unwrap_or(Repeat::Disabled),
        snap_2d: snap.unwrap_or([false, false]),
        canvases: canvases.unwrap_or_default(),
        f: fo.unwrap_or(0),
        bad,
    })
}

/// /11: one `multimeshes[]` entry's schema. Key set,
/// order and value types are `meta-schema`; the shape rules are the validator's `multimesh-entry`.
pub(super) fn check_multimesh(ck: &mut Ck, m: Value) -> Result<MultimeshMeta, Error> {
    let err = |ck: &Ck, d: &str| ck.schema(format!("a multimeshes[] entry {d}"));
    let Some(f) = ck.fields(m, MULTIMESH_KEYS) else {
        return Err(err(ck, "has the wrong keys"));
    };
    let Some(id) = ck.id1(f.at(0)) else {
        return Err(err(ck, "\"id\" is not an integer >= 1"));
    };
    let Some(origin) = ck.one_of_str(f.at(1), MULTIMESH_ORIGINS).and_then(Origin::parse) else {
        return Err(err(ck, "\"origin\" must be \"created\" or \"adopted\""));
    };
    let Some(status) = enum_of(ck, f.at(2), EntryStatus::ALL, EntryStatus::as_str) else {
        return Err(err(ck, "has an invalid status"));
    };
    let reason = if ck.null(f.at(3)) {
        None
    } else if let Some(r) = ck.one_of_str(f.at(3), MULTIMESH_REASONS) {
        Some(r)
    } else {
        return Err(err(
            ck,
            "\"reason\" is neither null nor a valid multimesh reason",
        ));
    };
    let Some(version) = ck.int_ge(f.at(4), 1) else {
        return Err(err(ck, "\"version\" is not an integer >= 1"));
    };
    let Some(mesh) = ck.opt_id1(f.at(5)) else {
        return Err(err(ck, "\"mesh\" is neither null nor an integer >= 1"));
    };
    let Some(format) = enum_of(ck, f.at(6), MultimeshFormat::ALL, MultimeshFormat::as_str) else {
        return Err(err(ck, "\"format\" must be \"2d\" or \"3d\""));
    };
    let (Some(colors), Some(custom)) = (ck.boolean(f.at(7)), ck.boolean(f.at(8))) else {
        return Err(err(ck, "\"colors\"/\"custom\" is not a boolean"));
    };
    let Some(instances) = ck.int_ge(f.at(9), 0) else {
        return Err(err(ck, "\"instances\" is not an integer >= 0"));
    };
    let Some(visible) = ck.int_ge(f.at(10), -1) else {
        return Err(err(ck, "\"visible\" is not an integer >= -1"));
    };
    let offset = |i: usize, k: &str| -> Result<Option<u64>, Error> {
        if ck.null(f.at(i)) {
            Ok(None)
        } else if let Some(x) = ck.uint(f.at(i)) {
            Ok(Some(x))
        } else {
            Err(err(
                ck,
                &format!("\"{k}\" is neither null nor a non-negative integer"),
            ))
        }
    };
    let aabb_f = offset(11, "aabb_f")?;
    let buffer_f = offset(12, "buffer_f")?;
    Ok(MultimeshMeta {
        id,
        origin,
        status,
        reason,
        version,
        mesh,
        format,
        colors,
        custom,
        instances,
        visible,
        aabb_f,
        buffer_f,
    })
}

/// /12: one `particles[]` entry's schema (render-stream.md "Particles"). Key set, order
/// and value types are `meta-schema`; the shape rules are the validator's `particles-entry`.
pub(super) fn check_particles(ck: &mut Ck, p: Value) -> Result<ParticlesMeta, Error> {
    let err = |ck: &Ck, d: &str| ck.schema(format!("a particles[] entry {d}"));
    let Some(f) = ck.fields(p, PARTICLES_KEYS) else {
        return Err(err(ck, "has the wrong keys"));
    };
    let Some(id) = ck.id1(f.at(0)) else {
        return Err(err(ck, "\"id\" is not an integer >= 1"));
    };
    let Some(origin) = ck.one_of_str(f.at(1), PARTICLES_ORIGINS).and_then(Origin::parse) else {
        return Err(err(ck, "\"origin\" must be \"created\" or \"adopted\""));
    };
    let Some(status) = enum_of(ck, f.at(2), EntryStatus::ALL, EntryStatus::as_str) else {
        return Err(err(ck, "has an invalid status"));
    };
    let reason = if ck.null(f.at(3)) {
        None
    } else if let Some(r) = ck.one_of_str(f.at(3), PARTICLES_REASONS) {
        Some(r)
    } else {
        return Err(err(
            ck,
            "\"reason\" is neither null nor a valid particles reason",
        ));
    };
    let Some(version) = ck.int_ge(f.at(4), 1) else {
        return Err(err(ck, "\"version\" is not an integer >= 1"));
    };
    let Some(mode) = enum_of(ck, f.at(5), ParticlesMode::ALL, ParticlesMode::as_str) else {
        return Err(err(ck, "\"mode\" must be \"2d\" or \"3d\""));
    };
    let bools = [6usize, 8, 10, 11, 12, 15].map(|i| ck.boolean(f.at(i)));
    let [Some(emitting), Some(one_shot), Some(interpolate), Some(fractional_delta), Some(local), Some(trails)] =
        bools
    else {
        return Err(err(ck, "has a boolean field that is not a boolean"));
    };
    let ints = [7usize, 9, 16, 18, 19, 20].map(|i| ck.int_ge(f.at(i), 0));
    let [Some(amount), Some(fixed_fps), Some(trail_poses), Some(restarts), Some(emits), Some(process_requests)] =
        ints
    else {
        return Err(err(ck, "has a counter that is not an integer >= 0"));
    };
    let Some(draw_order) = enum_of(
        ck,
        f.at(13),
        ParticlesDrawOrder::ALL,
        ParticlesDrawOrder::as_str,
    ) else {
        return Err(err(ck, "\"draw_order\" is not a valid draw order"));
    };
    let Some(transform_align) = enum_of(
        ck,
        f.at(14),
        ParticlesTransformAlign::ALL,
        ParticlesTransformAlign::as_str,
    ) else {
        return Err(err(ck, "\"transform_align\" is not a valid transform alignment"));
    };
    let Some(seed) = ck.uint(f.at(17)).filter(|&x| x <= u32::MAX as u64) else {
        return Err(err(ck, "\"seed\" is not an integer in 0..4294967295"));
    };
    let Some(process_material) = ck.opt_id1(f.at(21)) else {
        return Err(err(ck, "\"process_material\" is neither null nor an integer >= 1"));
    };
    let passes = ck.arr(f.at(22)).and_then(|a| {
        a.iter()
            .map(|&x| ck.opt_id1(x))
            .collect::<Option<Vec<Option<Id>>>>()
    });
    let Some(draw_passes) = passes else {
        return Err(err(ck, "\"draw_passes\" is not an array of null or integers >= 1"));
    };
    let Some(subemitter) = ck.opt_id1(f.at(23)) else {
        return Err(err(ck, "\"subemitter\" is neither null nor an integer >= 1"));
    };
    let fv = if ck.null(f.at(24)) {
        None
    } else if let Some(x) = ck.uint(f.at(24)) {
        Some(x)
    } else {
        return Err(err(ck, "\"f\" is neither null nor a non-negative integer"));
    };
    Ok(ParticlesMeta {
        id,
        origin,
        status,
        reason,
        version,
        mode,
        emitting,
        amount,
        one_shot,
        fixed_fps,
        interpolate,
        fractional_delta,
        local,
        draw_order,
        transform_align,
        trails,
        trail_poses,
        seed: seed as u32,
        restarts,
        emits,
        process_requests,
        process_material,
        draw_passes,
        subemitter,
        f: fv,
    })
}

/// /12: a `particle_process_material` builtin, self-coded `builtin-entry`:
/// exactly [`PROCESS_BUILTIN_KEYS`] in order, these spellings, and each list strictly increasing
/// in enum order.
pub(super) fn check_process_builtin(ck: &mut Ck, b: Value) -> Result<ProcessBuiltin, Error> {
    let r = (|| {
        let f = ck.fields(b, PROCESS_BUILTIN_KEYS)?;
        if ck.string(f.at(0)) != Some(b"particle_process_material") {
            return None;
        }
        fn list<T: Copy + PartialEq>(
            ck: &Ck,
            v: Value,
            all: &[T],
            name: fn(T) -> &'static str,
        ) -> Option<Vec<T>> {
            let mut out = Vec::new();
            let mut last: Option<usize> = None;
            for &x in ck.arr(v)? {
                let s = ck.string(x)?;
                let i = all.iter().position(|&t| name(t).as_bytes() == s)?;
                if last.is_some_and(|l| l >= i) {
                    return None;
                }
                last = Some(i);
                out.push(all[i]);
            }
            Some(out)
        }
        let bo = |i: usize| ck.boolean(f.at(i));
        Some(ProcessBuiltin {
            emission_shape: enum_of(ck, f.at(1), EmissionShape::ALL, EmissionShape::as_str)?,
            particle_flags: list(ck, f.at(2), ParticleFlag::ALL, ParticleFlag::as_str)?,
            textures: list(ck, f.at(3), ProcessParam::ALL, ProcessParam::as_str)?,
            color_ramp: bo(4)?,
            color_initial_ramp: bo(5)?,
            alpha_curve: bo(6)?,
            emission_curve: bo(7)?,
            velocity_limit_curve: bo(8)?,
            orbit_velocity_curve_xyz: bo(9)?,
            emission_color_texture: bo(10)?,
            sub_emitter: enum_of(ck, f.at(11), SubEmitterMode::ALL, SubEmitterMode::as_str)?,
            attractor: bo(12)?,
            collision: enum_of(ck, f.at(13), CollisionMode::ALL, CollisionMode::as_str)?,
            collision_scale: bo(14)?,
            turbulence: bo(15)?,
        })
    })();
    r.ok_or_else(|| {
        ck.err(
            "builtin-entry",
            "a shaders[] entry's \"particle_process_material\" builtin has the wrong keys, order or spellings",
        )
    })
}
