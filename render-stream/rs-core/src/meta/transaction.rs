//! Transaction metadata and command checks.

use super::*;

// ------------------------------------------------------------------------------------- transaction

/// One command of an item (inside `checkTransactionSchema`'s items loop).
fn check_command(ck: &mut Ck, cmd: Value) -> Result<CmdMeta, Error> {
    if ck.doc.obj(cmd).is_none() {
        return Err(ck.schema("a commands[] entry is not an object"));
    }
    let op_v = ck.doc.get(cmd, "op");
    // `add_multimesh` is an op from /11 only.
    let op = op_v
        .and_then(|v| ck.string(v))
        .and_then(Op::parse)
        // render-stream.md "Particles": `add_particles` is an op from /12 only.
        ;
    let Some(op) = op else {
        let shown = op_v
            .map(|v| {
                format!(
                    "{:?}",
                    String::from_utf8_lossy(ck.string(v).unwrap_or(b"?"))
                )
            })
            .unwrap_or("undefined".into());
        return Err(ck.schema(format!("a commands[] entry has an unknown op {shown}")));
    };
    let malformed = |ck: &Ck| {
        ck.schema(format!(
            "a commands[] \"{}\" entry is malformed",
            op.as_str()
        ))
    };
    let mut c = CmdMeta::new(op);
    let ok = (|| -> Option<()> {
        match op {
            Op::Rect | Op::Line | Op::Circle => {
                let keys = match op {
                    Op::Rect => ADD_RECT_KEYS,
                    Op::Line => ADD_LINE_KEYS,
                    _ => ADD_CIRCLE_KEYS,
                };
                let f = ck.fields(cmd, keys)?;
                c.b1 = ck.boolean(f.at(1))?;
                c.f = ck.uint(f.at(2))?;
            }
            Op::TextureRect => {
                let f = ck.fields(cmd, ADD_TEXTURE_RECT_KEYS)?;
                c.tex = ck.opt_id1(f.at(1))?;
                c.b1 = ck.boolean(f.at(2))?;
                c.b2 = ck.boolean(f.at(3))?;
                c.f = ck.uint(f.at(4))?;
            }
            Op::TextureRectRegion => {
                let f = ck.fields(cmd, ADD_TEXTURE_RECT_REGION_KEYS)?;
                c.tex = ck.opt_id1(f.at(1))?;
                c.b1 = ck.boolean(f.at(2))?;
                c.b2 = ck.boolean(f.at(3))?;
                c.f = ck.uint(f.at(4))?;
            }
            Op::Msdf => {
                let f = ck.fields(cmd, ADD_MSDF_KEYS)?;
                c.tex = ck.opt_id1(f.at(1))?;
                c.outline = ck.int_ge(f.at(2), 0)?;
                c.f = ck.uint(f.at(3))?;
            }
            Op::Polyline | Op::Multiline => {
                let f = ck.fields(cmd, ADD_POLYLINE_KEYS)?;
                c.b1 = ck.boolean(f.at(1))?;
                c.n = ck.uint(f.at(2))?;
                c.colors = ck.uint(f.at(3))?;
                c.f = ck.uint(f.at(4))?;
            }
            Op::Primitive | Op::Polygon => {
                let f = ck.fields(cmd, ADD_PRIMITIVE_KEYS)?;
                c.tex = ck.opt_id1(f.at(1))?;
                c.n = ck.uint(f.at(2))?;
                c.colors = ck.uint(f.at(3))?;
                c.uvs = ck.uint(f.at(4))?;
                c.f = ck.uint(f.at(5))?;
            }
            Op::TriangleArray => {
                let f = ck.fields(cmd, ADD_TRIANGLE_ARRAY_KEYS)?;
                c.tex = ck.opt_id1(f.at(1))?;
                c.n = ck.uint(f.at(2))?;
                c.colors = ck.uint(f.at(3))?;
                c.uvs = ck.uint(f.at(4))?;
                c.indices = ck.uint(f.at(5))?;
                c.count = ck.int(f.at(6))?;
                c.i = ck.uint(f.at(7))?;
                c.f = ck.uint(f.at(8))?;
            }
            Op::NinePatch => {
                let f = ck.fields(cmd, ADD_NINE_PATCH_KEYS)?;
                c.tex = ck.opt_id1(f.at(1))?;
                c.x_axis = enum_of(ck, f.at(2), Axis::ALL, Axis::as_str)?;
                c.y_axis = enum_of(ck, f.at(3), Axis::ALL, Axis::as_str)?;
                c.b1 = ck.boolean(f.at(4))?;
                c.f = ck.uint(f.at(5))?;
            }
            Op::Mesh => {
                let f = ck.fields(cmd, ADD_MESH_KEYS)?;
                c.mesh = ck.id1(f.at(1))?;
                c.tex = ck.opt_id1(f.at(2))?;
                c.f = ck.uint(f.at(3))?;
            }
            Op::SetTransform => {
                let f = ck.fields(cmd, ADD_SET_TRANSFORM_KEYS)?;
                c.f = ck.uint(f.at(1))?;
            }
            Op::ClipIgnore => {
                let f = ck.fields(cmd, ADD_CLIP_IGNORE_KEYS)?;
                c.b1 = ck.boolean(f.at(1))?;
            }
            Op::Multimesh => {
                let f = ck.fields(cmd, ADD_MULTIMESH_KEYS)?;
                c.mesh = ck.id1(f.at(1))?;
                c.tex = ck.opt_id1(f.at(2))?;
            }
            Op::Particles => {
                let f = ck.fields(cmd, ADD_PARTICLES_KEYS)?;
                c.mesh = ck.id1(f.at(1))?;
                c.tex = ck.opt_id1(f.at(2))?;
            }
            Op::Unsupported => {
                let f = ck.fields(cmd, UNSUPPORTED_CMD_KEYS)?;
                ck.string(f.at(1))?;
                c.reason = enum_of(
                    ck,
                    f.at(2),
                    UnsupportedCmdReason::ALL,
                    UnsupportedCmdReason::as_str,
                )?;
                // Deviation: a name with a lone surrogate cannot live in state.rs (reported here).
                c.name = Some(ck.owned(f.at(1))?);
            }
        }
        Some(())
    })();
    match ok {
        Some(()) => Ok(c),
        None => Err(malformed(ck)),
    }
}

/// `checkTransactionSchema`, filling `tx`.
pub(super) fn check_transaction(ck: &mut Ck, meta: Value, tx: &mut TxMeta) -> Result<(), Error> {
    tx.clear();

    let base = TRANSACTION_KEYS;
    let has_unknown = ck.has_key(meta, "unknown_items");
    // P3-TM (render-stream.md "Transaction record"): /10's optional `shader_time`, right before
    // `blocks`.
    let has_time = ck.has_key(meta, "shader_time");
    // PM1: /11's optional `multimeshes` and
    // `removed_multimeshes`, right after `materials` and before `shader_time`. Below /11 either key
    // is `meta-schema` (the key list does not admit it).
    let has_mm = ck.has_key(meta, "multimeshes");
    let has_rm = ck.has_key(meta, "removed_multimeshes");
    // /12's optional `particles`,
    // `removed_particles` and `particle_emits`, right after `removed_multimeshes`.
    let has_pt = ck.has_key(meta, "particles");
    let has_rp = ck.has_key(meta, "removed_particles");
    let has_pe = ck.has_key(meta, "particle_emits");
    // `canvas2d` (render-stream.md "Canvas 2D"), after `particle_emits` and before `shader_time`.
    // The keys are read whatever the session says; the validator checks them against its grant.
    let has_gl = ck.has_key(meta, "globals");
    let has_rg = ck.has_key(meta, "removed_globals");
    let has_root = ck.has_key(meta, "root_view");
    let has_skeletons = ck.has_key(meta, "skeletons");
    let removes_skeletons = ck.has_key(meta, "removed_skeletons");
    let has_lights = ck.has_key(meta, "lights");
    let removes_lights = ck.has_key(meta, "removed_lights");
    // /13's `predict_check`, on every transaction, right
    // before `blocks` (after `shader_time` when present).
    // render-stream.md "Non-root viewports": /16's optional `removed_viewports` and
    // `viewports`, after `shader_time` (when present) and before `predict_check`.
    let has_rv = ck.has_key(meta, "removed_viewports");
    let has_vp = ck.has_key(meta, "viewports");
    let mut keys = base.to_vec();
    if has_unknown {
        let at = keys.iter().position(|&k| k == "unsupported").unwrap() + 1;
        keys.insert(at, "unknown_items");
    }
    let mut at = keys.iter().position(|&k| k == "blocks").unwrap();
    for (on, k) in [
        (has_mm, "multimeshes"),
        (has_rm, "removed_multimeshes"),
        (has_pt, "particles"),
        (has_rp, "removed_particles"),
        (has_pe, "particle_emits"),
        (has_gl, "globals"),
        (has_rg, "removed_globals"),
        (has_root, "root_view"),
        (has_skeletons, "skeletons"),
        (removes_skeletons, "removed_skeletons"),
        (has_lights, "lights"),
        (removes_lights, "removed_lights"),
        (has_time, "shader_time"),
        (has_rv, "removed_viewports"),
        (has_vp, "viewports"),
        (true, "predict_check"),
    ] {
        if on {
            keys.insert(at, k);
            at += 1;
        }
    }
    if ck.has_key(meta, "t_us") {
        let i = keys.iter().position(|&k| k == "frame").unwrap() + 1;
        keys.insert(i, "t_us");
    }
    let Some(f) = ck.fields(meta, &keys) else {
        return Err(ck.schema("transaction has the wrong top-level keys or order"));
    };
    // Field positions (the optional unknown_items shifts every later key by one; the optional keys
    // before `blocks` shift it).
    let stamp = usize::from(ck.has_key(meta, "t_us"));
    let shift = has_unknown as usize;
    let before_blocks = has_time as usize
        + has_mm as usize
        + has_rm as usize
        + has_pt as usize
        + has_rp as usize
        + has_pe as usize
        + has_gl as usize
        + has_rg as usize
        + has_root as usize
        + has_skeletons as usize
        + removes_skeletons as usize
        + has_lights as usize
        + removes_lights as usize
        + has_rv as usize
        + has_vp as usize
        + 1;
    let pos = |name: &str| -> usize {
        let i = base.iter().position(|&k| k == name).unwrap();
        let i = if i >= 8 { i + shift } else { i };
        i + if name == "blocks" { before_blocks } else { 0 } + if i >= 3 { stamp } else { 0 }
    };
    if has_unknown {
        let u = (|| {
            let u = ck.fields(f.at(8 + stamp), UNKNOWN_ITEMS_KEYS)?;
            Some(UnknownItems {
                unknown_rids: ck.int_ge(u.at(0), 0)?,
                withheld_items: ck.int_ge(u.at(1), 0)?,
                withheld_commands: ck.int_ge(u.at(2), 0)?,
                unknown_calls: ck.int_ge(u.at(3), 0)?,
            })
        })();
        let Some(u) = u else {
            return Err(ck.schema(
                "\"unknown_items\" must be {unknown_rids, withheld_items, withheld_commands, unknown_calls}, each an integer >= 0",
            ));
        };
        tx.unknown_items = Some(u);
    }
    let Some(seq) = ck.int_ge(f.at(1), 1) else {
        return Err(ck.schema("\"seq\" is not an integer >= 1"));
    };
    tx.seq = seq;
    let Some(frame) = ck.int_ge(f.at(2), 1) else {
        return Err(ck.schema("\"frame\" is not an integer >= 1"));
    };
    tx.frame = frame;
    if ck.has_key(meta, "t_us") {
        tx.t_us = Some(
            ck.int_ge(f.at(keys.iter().position(|&k| k == "t_us").unwrap()), 0)
                .filter(|&n| n <= crate::tweens::MAX_INT)
                .ok_or_else(|| ck.schema("invalid t_us"))?,
        );
    }
    let Some(enc) = ck.one_of(f.at(3 + stamp), &["full", "patch"]) else {
        return Err(ck.schema(format!("unknown encoding {}", lossy(ck, f.at(3 + stamp)))));
    };
    tx.encoding = Some(if enc == 0 {
        Encoding::Full
    } else {
        Encoding::Patch
    });
    tx.base_seq = if ck.null(f.at(4 + stamp)) {
        None
    } else if let Some(b) = ck.int_ge(f.at(4 + stamp), 1) {
        Some(b)
    } else {
        return Err(ck.schema("\"base_seq\" is neither null nor an integer >= 1"));
    };
    let Some(st) = ck.one_of(f.at(5 + stamp), &["ok", "capture-failure"]) else {
        return Err(ck.schema(format!("unknown status {}", lossy(ck, f.at(5 + stamp)))));
    };
    tx.status = Some(if st == 0 {
        TxStatus::Ok
    } else {
        TxStatus::CaptureFailure
    });

    let Some(failures) = ck.arr(f.at(6 + stamp)) else {
        return Err(ck.schema("\"failures\" is not an array"));
    };
    for &fv in failures {
        let e = (|| {
            let ff = ck.fields(fv, FAILURE_KEYS)?;
            let reason = ck.one_of_str(ff.at(0), FAILURE_REASONS)?;
            ck.string(ff.at(1))?;
            Some(Failure {
                reason,
                detail: ck.owned(ff.at(1))?,
            })
        })();
        let Some(e) = e else {
            return Err(ck.schema("a failures[] entry is malformed"));
        };
        tx.failures.push(e);
    }

    // WB: null is legal in a /11 patch only.
    let unsupported_null = ck.null(f.at(7 + stamp));
    if unsupported_null && tx.encoding == Some(Encoding::Full) {
        return Err(
            ck.schema("a full transaction's \"unsupported\" is null (legal in a patch only)")
        );
    }
    tx.unsupported_null = unsupported_null;
    let empty: &[Value] = &[];
    let unsupported = if unsupported_null {
        Some(empty)
    } else {
        ck.arr(f.at(7 + stamp))
    };
    let Some(unsupported) = unsupported else {
        return Err(ck.schema("\"unsupported\" is not an array"));
    };
    for &uv in unsupported {
        let e = (|| {
            let uf = ck.fields(uv, UNSUPPORTED_KEYS)?;
            ck.string(uf.at(0))?;
            let item = if ck.null(uf.at(1)) {
                None
            } else {
                Some(ck.int(uf.at(1))?)
            };
            Some((uf.at(0), item, uf.at(2)))
        })();
        let Some((op_v, item, reason_v)) = e else {
            return Err(ck.schema("an unsupported[] entry is malformed"));
        };
        let allowed = if item.is_none() {
            SESSION_UNSUPPORTED_REASONS
        } else {
            ITEM_UNSUPPORTED_REASONS
        };
        let Some(reason) = ck.one_of_str(reason_v, allowed) else {
            return Err(ck.schema("an unsupported[] entry is malformed"));
        };
        let Some(op) = ck.owned(op_v) else {
            return Err(
                ck.schema("an unsupported[] entry's op holds a lone surrogate (unsupported)")
            );
        };
        tx.unsupported.push(UnsupportedMeta { op, item, reason });
    }

    let dtf = filter(ck, f.at(pos("default_texture_filter"))).filter(|&x| x != Filter::Default);
    let Some(dtf) = dtf else {
        return Err(ck.schema("\"default_texture_filter\" is invalid or \"default\""));
    };
    tx.default_texture_filter = Some(dtf);
    let dtr = repeat(ck, f.at(pos("default_texture_repeat"))).filter(|&x| x != Repeat::Default);
    let Some(dtr) = dtr else {
        return Err(ck.schema("\"default_texture_repeat\" is invalid or \"default\""));
    };
    tx.default_texture_repeat = Some(dtr);

    if !ck.int_array(f.at(pos("removed_canvases")), &mut tx.removed_canvases) {
        return Err(ck.schema("\"removed_canvases\" is not an array of integers"));
    }
    if !ck.int_array(f.at(pos("removed_items")), &mut tx.removed_items) {
        return Err(ck.schema("\"removed_items\" is not an array of integers"));
    }
    if !ck.int_array(f.at(pos("removed_textures")), &mut tx.removed_textures) {
        return Err(ck.schema("\"removed_textures\" is not an array of integers"));
    }
    if !ck.int_array(f.at(pos("removed_meshes")), &mut tx.removed_meshes) {
        return Err(ck.schema("\"removed_meshes\" is not an array of integers"));
    }
    if !ck.int_array(f.at(pos("removed_shaders")), &mut tx.removed_shaders)
        || !ck.int_array(f.at(pos("removed_materials")), &mut tx.removed_materials)
    {
        return Err(
            ck.schema("\"removed_shaders\"/\"removed_materials\" is not an array of integers")
        );
    }

    let Some(canvases) = ck.arr(f.at(pos("canvases"))) else {
        return Err(ck.schema("\"canvases\" is not an array"));
    };
    let ckeys = CANVAS_KEYS;
    for &cv in canvases {
        let c = (|| {
            let cf = ck.fields(cv, ckeys)?;
            let id = ck.id(cf.at(0))?;
            let origin = origin(ck, cf.at(1))?;
            let root = if ck.null(cf.at(2)) {
                false
            } else if ck.string(cf.at(2)) == Some(b"root") {
                true
            } else {
                return None;
            };
            let attached = ck.boolean(cf.at(3))?;
            let items_at = 6;
            let items = ck.id_array(cf.at(items_at), &mut tx.ids)?;
            Some((
                CanvasMeta {
                    id,
                    origin,
                    root,
                    attached,
                    layer: None,
                    items,
                },
                cf,
            ))
        })();
        let Some((mut c, cf)) = c else {
            return Err(ck.schema("a canvases[] entry is malformed"));
        };
        match (ck.int(cf.at(4)), ck.int(cf.at(5))) {
            (Some(l), Some(s)) => c.layer = Some((l, s)),
            _ => {
                return Err(ck.err(
                    "canvas-entry",
                    format!(
                        "canvas {}'s \"layer\"/\"sublayer\" must both be integers",
                        c.id
                    ),
                ))
            }
        }
        tx.canvases.push(c);
    }

    let Some(items) = ck.arr(f.at(pos("items"))) else {
        return Err(ck.schema("\"items\" is not an array"));
    };

    for &iv in items {
        // UIT: one spelling per state, so a present key
        // must be `true`.
        let identity = ck.has_key(iv, "use_identity_transform");
        if identity {
            let v = ck.doc.get(iv, "use_identity_transform");
            if v.and_then(|v| ck.boolean(v)) != Some(true) {
                return Err(ck.schema(
                    "an items[] entry has an invalid \"use_identity_transform\" (only true is written)",
                ));
            }
        }
        let ikeys = if identity {
            ITEM_KEYS_IDENTITY
        } else {
            ITEM_KEYS
        };
        // One key more than usual, else the search of every item for it is spared.
        let extra = ck.doc.obj(iv).map_or(0, |e| e.len().saturating_sub(2 * ikeys.len()) / 2);
        let skeleton = extra > 0 && ck.has_key(iv, "skeleton");
        let light_mask = extra > usize::from(skeleton) && ck.has_key(iv, "light_mask");
        let mut with_extra;
        let ikeys = if skeleton || light_mask {
            with_extra = [""; ITEM_KEYS_IDENTITY.len() + 2];
            let mut at = ikeys.len() - 2;
            with_extra[..at].copy_from_slice(&ikeys[..at]);
            if skeleton {
                with_extra[at] = "skeleton";
                at += 1;
            }
            if light_mask {
                with_extra[at] = "light_mask";
                at += 1;
            }
            with_extra[at..at + 2].copy_from_slice(&["content_version", "commands"]);
            &with_extra[..at + 2]
        } else {
            ikeys
        };
        let cv_at = ikeys.len() - 2;
        let it = (|| {
            let itf = ck.fields(iv, ikeys)?;
            let id = ck.id(itf.at(0))?;
            let origin = origin(ck, itf.at(1))?;
            let visible = ck.boolean(itf.at(4))?;
            let draw_index = ck.int(itf.at(5))?;
            let z_index = ck.int(itf.at(6))?;
            let z_relative = ck.boolean(itf.at(7))?;
            let behind = ck.boolean(itf.at(8))?;
            let clip = ck.boolean(itf.at(9))?;
            let custom_rect = ck.boolean(itf.at(10))?;
            let visibility_layer = u32::try_from(ck.int(itf.at(11))?).ok()?;
            let texture_filter = filter(ck, itf.at(12))?;
            let texture_repeat = repeat(ck, itf.at(13))?;
            let content_version = ck.int(itf.at(cv_at))?;
            let children = ck.id_array(itf.at(3), &mut tx.ids)?;
            let cmds_v = itf.at(cv_at + 1);
            if !ck.null(cmds_v) {
                ck.arr(cmds_v)?;
            }
            Some((
                ItemMeta {
                    id,
                    origin,
                    parent: None,
                    children,
                    visible,
                    draw_index,
                    z_index,
                    z_relative,
                    behind,
                    clip,
                    custom_rect,
                    visibility_layer,
                    texture_filter,
                    texture_repeat,
                    material: None,
                    use_parent_material: false,
                    instance_params: Rng::default(),
                    canvas_group: None,
                    copy_to_backbuffer: None,
                    use_identity_transform: identity,
                    skeleton: if skeleton { Some(ck.id1(itf.at(cv_at - 1 - usize::from(light_mask)))?) } else { None },
                    light_mask: if light_mask { ck.id(itf.at(cv_at - 1)).filter(|&mask| mask != 1)? } else { 1 },
                    content_version,
                    commands: None,
                },
                itf,
            ))
        })();
        let Some((mut it, itf)) = it else {
            return Err(ck.schema("an items[] entry is malformed"));
        };
        {
            let mv = (|| {
                Some((
                    ck.opt_id1(itf.at(14))?,
                    ck.boolean(itf.at(15))?,
                    ck.arr(itf.at(16))?,
                ))
            })();
            let Some((material, upm, ips)) = mv else {
                return Err(ck.schema(
                    "an items[] entry has an invalid \"material\"/\"use_parent_material\"/\"instance_params\"",
                ));
            };
            it.material = material;
            it.use_parent_material = upm;
            let start = tx.params.len() as u32;
            for (k, &p) in ips.iter().enumerate() {
                let pm = check_param(ck, p, "items[].instance_params")?;
                if k > 0
                    && js_cmp(
                        tx.params.last().unwrap().name.as_bytes(),
                        pm.name.as_bytes(),
                    ) != Ordering::Less
                {
                    return Err(ck.schema("an items[] entry's \"instance_params\" is not sorted strictly ascending by name"));
                }
                tx.params.push(pm);
            }
            it.instance_params = Rng {
                start,
                end: tx.params.len() as u32,
            };
        }
        {
            let gv = itf.at(17);
            if !ck.null(gv) {
                let g = (|| {
                    let gf = ck.fields(gv, CANVAS_GROUP_KEYS)?;
                    Some(CanvasGroupMeta {
                        mode: enum_of(ck, gf.at(0), CanvasGroupMode::ALL, CanvasGroupMode::as_str)?,
                        fit_empty: ck.boolean(gf.at(1))?,
                        blur_mipmaps: ck.boolean(gf.at(2))?,
                        f: ck.uint(gf.at(3))?,
                    })
                })();
                let Some(g) = g else {
                    return Err(ck.schema("an items[] entry has an invalid \"canvas_group\""));
                };
                it.canvas_group = Some(g);
            }
            let bv = itf.at(18);
            if !ck.null(bv) {
                let b = (|| {
                    let bf = ck.fields(bv, COPY_TO_BACKBUFFER_KEYS)?;
                    ck.uint(bf.at(0))
                })();
                let Some(b) = b else {
                    return Err(ck.schema("an items[] entry has an invalid \"copy_to_backbuffer\""));
                };
                it.copy_to_backbuffer = Some(b);
            }
        }
        let pv = itf.at(2);
        if !ck.null(pv) {
            let p = (|| {
                let pf = ck.fields(pv, PARENT_KEYS)?;
                let kind = enum_of(ck, pf.at(0), ParentKind::ALL, ParentKind::as_str)?;
                Some(Parent {
                    kind,
                    id: ck.id(pf.at(1))?,
                })
            })();
            let Some(p) = p else {
                return Err(ck.schema("an items[] entry has an invalid \"parent\""));
            };
            it.parent = Some(p);
        }
        let cmds_v = itf.at(cv_at + 1);
        if let Some(cmds) = ck.arr(cmds_v) {
            let start = tx.cmds.len() as u32;
            for &cmd in cmds {
                let c = check_command(ck, cmd)?;
                tx.cmds.push(c);
            }
            it.commands = Some(Rng {
                start,
                end: tx.cmds.len() as u32,
            });
        }
        tx.items.push(it);
    }

    let Some(textures) = ck.arr(f.at(pos("textures"))) else {
        return Err(ck.schema("\"textures\" is not an array"));
    };
    for &t in textures {
        let (t, shading) = check_texture(ck, t)?;
        if let Some(f) = shading {
            tx.map_shading.push((tx.textures.len() as u32, f));
        }
        tx.textures.push(t);
    }
    {
        let Some(meshes) = ck.arr(f.at(pos("meshes"))) else {
            return Err(ck.schema("\"meshes\" is not an array"));
        };
        for &m in meshes {
            let m = check_mesh(ck, m)?;
            tx.meshes.push(m);
        }
    }
    {
        let Some(shaders) = ck.arr(f.at(pos("shaders"))) else {
            return Err(ck.schema("\"shaders\" is not an array"));
        };
        for &s in shaders {
            let s = check_shader(ck, s)?;
            tx.shaders.push(s);
        }
        let Some(materials) = ck.arr(f.at(pos("materials"))) else {
            return Err(ck.schema("\"materials\" is not an array"));
        };
        for &m in materials {
            let m = check_material(ck, m, &mut tx.params)?;
            tx.materials.push(m);
        }
    }
    if has_mm {
        let at = keys.iter().position(|&k| k == "multimeshes").unwrap();
        let Some(mms) = ck.arr(f.at(at)) else {
            return Err(ck.schema("\"multimeshes\" is not an array"));
        };
        if mms.is_empty() {
            return Err(ck.schema(
                "\"multimeshes\" is empty (an empty table is the absent key)",
            ));
        }
        for &m in mms {
            let m = check_multimesh(ck, m)?;
            tx.multimeshes.push(m);
        }
    }
    if has_rm {
        let at = keys.iter().position(|&k| k == "removed_multimeshes").unwrap();
        if !ck.int_array(f.at(at), &mut tx.removed_multimeshes) {
            return Err(ck.schema("\"removed_multimeshes\" is not an array of integers"));
        }
        if tx.removed_multimeshes.is_empty() {
            return Err(ck.schema(
                "\"removed_multimeshes\" is empty (an empty list is the absent key)",
            ));
        }
    }
    if has_pt {
        let at = keys.iter().position(|&k| k == "particles").unwrap();
        let Some(pts) = ck.arr(f.at(at)) else {
            return Err(ck.schema("\"particles\" is not an array"));
        };
        if pts.is_empty() {
            return Err(ck.schema(
                "\"particles\" is empty (an empty table is the absent key)",
            ));
        }
        for &p in pts {
            let p = check_particles(ck, p)?;
            tx.particles.push(p);
        }
    }
    if has_rp {
        let at = keys.iter().position(|&k| k == "removed_particles").unwrap();
        if !ck.int_array(f.at(at), &mut tx.removed_particles) {
            return Err(ck.schema("\"removed_particles\" is not an array of integers"));
        }
        if tx.removed_particles.is_empty() {
            return Err(ck.schema(
                "\"removed_particles\" is empty (an empty list is the absent key)",
            ));
        }
    }
    if has_pe {
        let at = keys.iter().position(|&k| k == "particle_emits").unwrap();
        let Some(es) = ck.arr(f.at(at)) else {
            return Err(ck.schema("\"particle_emits\" is not an array"));
        };
        if es.is_empty() {
            return Err(ck.schema(
                "\"particle_emits\" is empty (an empty list is the absent key)",
            ));
        }
        for &e in es {
            let e = (|| {
                let ef = ck.fields(e, PARTICLE_EMIT_KEYS)?;
                let particles = ck.id1(ef.at(0))?;
                let restarts = ck.int_ge(ef.at(1), 0)?;
                let flags = ck.int_ge(ef.at(2), 0).filter(|&x| x <= 31)? as u32;
                let f = ck.uint(ef.at(3))?;
                Some(EmitMeta {
                    particles,
                    restarts,
                    flags,
                    f,
                })
            })();
            let Some(e) = e else {
                return Err(ck.schema(
                    "a particle_emits[] element has the wrong keys or an invalid field",
                ));
            };
            tx.particle_emits.push(e);
        }
    }
    if has_gl {
        let at = keys.iter().position(|&k| k == "globals").unwrap();
        let Some(globals) = ck.arr(f.at(at)) else {
            return Err(ck.schema("\"globals\" is not an array"));
        };
        if globals.is_empty() {
            return Err(ck.schema("\"globals\" is empty (an empty table is the absent key)"));
        }
        for &g in globals {
            let g = check_global(ck, g)?;
            if tx.globals.last().is_some_and(|last: &ParamMeta| {
                js_cmp(last.name.as_bytes(), g.name.as_bytes()) != Ordering::Less
            }) {
                return Err(ck.schema("\"globals\" is not sorted strictly ascending by name"));
            }
            tx.globals.push(g);
        }
    }
    if has_rg {
        let at = keys.iter().position(|&k| k == "removed_globals").unwrap();
        let Some(names) = ck.arr(f.at(at)) else {
            return Err(ck.schema("\"removed_globals\" is not an array"));
        };
        if names.is_empty() {
            return Err(ck.schema("\"removed_globals\" is empty (an empty list is the absent key)"));
        }
        for &n in names {
            let Some(name) = ck.owned(n) else {
                return Err(ck.schema("a removed_globals[] element is not a string"));
            };
            if tx.removed_globals.last().is_some_and(|last: &Box<str>| {
                js_cmp(last.as_bytes(), name.as_bytes()) != Ordering::Less
            }) {
                return Err(ck.schema("\"removed_globals\" is not strictly ascending"));
            }
            tx.removed_globals.push(name);
        }
    }
    if has_root {
        let at = keys.iter().position(|&k| k == "root_view").unwrap();
        let view = (|| {
            let v = ck.fields(f.at(at), ROOT_VIEW_KEYS)?;
            let canvas_cull_mask = u32::try_from(ck.int(v.at(0))?).ok()?;
            let &[transforms, vertices] = ck.arr(v.at(1))? else {
                return None;
            };
            Some(RootViewMeta {
                canvas_cull_mask,
                snap_2d: [ck.boolean(transforms)?, ck.boolean(vertices)?],
                f: ck.uint(v.at(2))?,
                clear_color: [0.0; 4],
            })
        })();
        let Some(view) = view else {
            return Err(ck.schema(
                "\"root_view\" must be {canvas_cull_mask, snap_2d, f}: a u32, two booleans and an offset",
            ));
        };
        tx.root_view = Some(view);
    }
    if has_skeletons {
        let Some(entries) = ck.arr(f.at(keys.iter().position(|&k| k == "skeletons").unwrap())).filter(|s| !s.is_empty()) else {
            return Err(ck.schema("skeletons must be a nonempty array"));
        };
        for &entry in entries {
            let pose = (|| {
                let fields = ck.fields(entry, &["id", "bones", "f"])?;
                Some(SkeletonMeta {
                    id: ck.id1(fields.at(0))?,
                    bones: ck.uint(fields.at(1))?,
                    f: ck.uint(fields.at(2))?,
                })
            })();
            tx.skeletons.push(pose.ok_or_else(|| ck.schema("invalid skeleton entry"))?);
        }
    }
    if removes_skeletons && (!ck.int_array(f.at(keys.iter().position(|&k| k == "removed_skeletons").unwrap()), &mut tx.removed_skeletons)
        || tx.removed_skeletons.is_empty())
    {
        return Err(ck.schema("removed_skeletons must be a nonempty array of integers"));
    }
    if has_lights {
        let Some(entries) = ck.arr(f.at(keys.iter().position(|&k| k == "lights").unwrap())).filter(|s| !s.is_empty()) else {
            return Err(ck.schema("lights must be a nonempty array"));
        };
        for &entry in entries {
            let light = (|| {
                let fields = ck.fields(entry, &["id", "canvas", "order", "blend", "item_mask", "z", "layers", "texture", "f"])?;
                let range = |v| {
                    let a = ck.arr(v)?;
                    if a.len() != 2 { return None; }
                    Some([i32::try_from(ck.int(a[0])?).ok()?, i32::try_from(ck.int(a[1])?).ok()?])
                };
                Some(LightMeta {
                    id: ck.id1(fields.at(0))?,
                    canvas: ck.id1(fields.at(1))?,
                    order: ck.uint(fields.at(2))?,
                    blend: enum_of(ck, fields.at(3), LightBlend::ALL, LightBlend::as_str)?,
                    item_mask: ck.id(fields.at(4))?,
                    z: range(fields.at(5))?,
                    layers: range(fields.at(6))?,
                    texture: ck.id1(fields.at(7))?,
                    f: ck.uint(fields.at(8))?,
                })
            })();
            tx.lights.push(light.ok_or_else(|| ck.schema("invalid light entry"))?);
        }
    }
    if removes_lights && (!ck.int_array(f.at(keys.iter().position(|&k| k == "removed_lights").unwrap()), &mut tx.removed_lights)
        || tx.removed_lights.is_empty())
    {
        return Err(ck.schema("removed_lights must be a nonempty array of integers"));
    }
    if has_time {
        let at = keys.iter().position(|&k| k == "shader_time").unwrap();
        let t = (|| {
            let t = ck.fields(f.at(at), &["f"])?;
            ck.int_ge(t.at(0), 0)
        })();
        let Some(t) = t else {
            return Err(ck.schema("\"shader_time\" must be {f}, an integer >= 0"));
        };
        tx.shader_time_f = Some(t as u64);
    }
    if has_rv {
        let at = keys.iter().position(|&k| k == "removed_viewports").unwrap();
        if !ck.int_array(f.at(at), &mut tx.removed_viewports) {
            return Err(ck.schema("\"removed_viewports\" is not an array of integers"));
        }
        if tx.removed_viewports.is_empty() {
            return Err(ck.schema(
                "\"removed_viewports\" is empty (an empty list is the absent key)",
            ));
        }
    }
    if has_vp {
        let at = keys.iter().position(|&k| k == "viewports").unwrap();
        let Some(vps) = ck.arr(f.at(at)) else {
            return Err(ck.schema("\"viewports\" is not an array"));
        };
        if vps.is_empty() {
            return Err(ck.schema(
                "\"viewports\" is empty (an empty table is the absent key)",
            ));
        }
        for &v in vps {
            let v = check_viewport(ck, v)?;
            tx.viewports.push(v);
        }
    }
    {
        let at = keys.iter().position(|&k| k == "predict_check").unwrap();
        let v = ck
            .string(f.at(at))
            .filter(|s| s.len() == 16 && s.iter().all(|c| matches!(c, b'0'..=b'9' | b'a'..=b'f')))
            .and_then(|s| u64::from_str_radix(std::str::from_utf8(s).ok()?, 16).ok());
        let Some(v) = v else {
            return Err(ck.schema(
                "\"predict_check\" must be 16 lowercase hex digits (render-stream/13)",
            ));
        };
        tx.predict_check = Some(v);
    }
    let mut n = PT_F32_BLOCK;
    let blocks = f.at(pos("blocks"));
    let entries = ck.arr(blocks).unwrap_or_default();
    tx.has_rigid3d = entries.len() > n
        && entries.last().and_then(|&entry| ck.doc.get(entry, "name"))
            .and_then(|v| ck.string(v)) == Some(b"rigid3d");
    let listed = entries.len() - usize::from(tx.has_rigid3d);
    let light = listed > n && entries.get(listed - 1)
        .and_then(|&entry| ck.doc.get(entry, "name"))
        .and_then(|v| ck.string(v)) == Some(b"light_f32");
    let listed = listed - usize::from(light);
    let skeleton = listed > n && entries.get(listed - 1)
        .and_then(|&entry| ck.doc.get(entry, "name"))
        .and_then(|v| ck.string(v)) == Some(b"skeleton_f32");
    let listed = listed - usize::from(skeleton);
    if listed > n {
        // after every /15 block (after `pt_f32` when
        // present); one extra block is `pt_f32` only when it is so named.
        let first_extra = ck
            .arr(f.at(pos("blocks")))
            .and_then(|a| ck.doc.get(a[n], "name"))
            .and_then(|v| ck.string(v));
        let pt = listed == n + 2 || first_extra == Some(b"pt_f32".as_slice());
        tx.has_pt_f32 = pt;
        tx.has_viewport_f32 = listed == n + 2 || !pt;
    }
    let mut names = [""; 14];
    let mut types_buf = [BlockType::F32; 14];
    names[..n].copy_from_slice(&TRANSACTION_BLOCK_NAMES[..n]);
    types_buf[..n].copy_from_slice(&TRANSACTION_BLOCK_TYPES[..n]);
    if tx.has_pt_f32 {
        names[n] = TRANSACTION_BLOCK_NAMES[PT_F32_BLOCK];
        types_buf[n] = TRANSACTION_BLOCK_TYPES[PT_F32_BLOCK];
        n += 1;
    }
    if tx.has_viewport_f32 {
        names[n] = VIEWPORT_F32_NAME;
        types_buf[n] = BlockType::F32;
        n += 1;
    }
    if skeleton {
        tx.skeleton_f32 = Some(n);
        names[n] = "skeleton_f32";
        n += 1;
    }
    if light {
        tx.light_f32 = Some(n);
        names[n] = "light_f32";
        n += 1;
    }
    if tx.has_rigid3d {
        names[n] = "rigid3d";
        types_buf[n] = BlockType::U8;
        n += 1;
    }
    ck.blocks(blocks, &names[..n], Some(&types_buf[..n]), &mut tx.blocks)?;
    if tx.has_rigid3d && !tx.valid_rigid3d_count(tx.blocks[n - 1].count) {
        return Err(ck.err("rigid3d-count", "invalid rigid3d descriptor count"));
    }
    Ok(())
}
