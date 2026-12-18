//! Rendering ablation and option regression tests.

use render_stream_core as fixture_core;
include!("../../../rs-core/src/apply/ablation_fixture.rs");

fn check_ablation_override_walk(clip: bool, tween: bool) {
    std::panic::set_hook(Box::new(|p| {
        web_sys::console::error_1(&p.to_string().into())
    }));
    use fixture_core::apply::{
        ablation::apply_web,
        programs::{ProgramEntry, ProgramInfo},
    };
    use fixture_core::{
        validate::{Options, Validator},
        wire,
    };
    let opts = if clip {
        r#"{"ablate":"drop:clipgroup","client_tweens":true}"#
    } else {
        r#"{"ablate":"plain:shader:*","client_tweens":true}"#
    };
    let mut g = super::GswRs::new_without_canvas(opts).unwrap();
    let data = include_bytes!("../../../protocol/golden-24/scene-full.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
    for span in &spans[1..4] {
        v.accept(span.bytes(data), span.offset).unwrap();
    }
    let record = spans[4].bytes(data);
    let frame = wire::frame(record, spans[4].offset).unwrap();
    let meta = std::str::from_utf8(frame.meta).unwrap();
    let start = meta.find(r#"{"id":7,"origin":"adopted","parent"#).unwrap();
    let end = meta[start..]
        .find(r#",{"id":8,"origin":"created","parent"#)
        .unwrap()
        + start;
    let tail = meta[end..].find(r#"],"textures":["#).unwrap() + end;
    let owner = meta[start..end]
        .replace(r#""children":[]"#, r#""children":[8]"#)
        .replace(r#""clip":false"#, &format!(r#""clip":{clip}"#));
    let child = meta[end + 1..tail]
        .replace(
            r#""parent":{"kind":"canvas","id":1}"#,
            r#""parent":{"kind":"item","id":7}"#,
        )
        .replace(
            r#"{"op":"add_texture_rect","tex":7,"tile":false,"transpose":false,"f":60}"#,
            r#"{"op":"add_rect","aa":false,"f":60}"#,
        );
    let meta = format!("{}{owner},{child}{}", &meta[..start], &meta[tail..])
        .replace(r#""items":[1,2,3,4,5,6,8]"#, r#""items":[1,2,3,4,5,6]"#);
    let mut body = record[frame.body..].to_vec();
    // The first block holds eight 18-float item rows. Keep the child inside its
    // parent's clip, so restoring that clip produces an observable scissor.
    assert_eq!(u32::from_le_bytes(body[4..8].try_into().unwrap()), 144 * 4);
    for (k, value) in geom::IDENTITY.iter().enumerate() {
        let offset = 8 + (7 * 18 + k) * 4;
        body[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
    }
    let mut tx = ((4 + meta.len() + body.len()) as u32)
        .to_le_bytes()
        .to_vec();
    tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    tx.extend_from_slice(meta.as_bytes());
    tx.extend_from_slice(&body);
    v.accept(&tx, spans[4].offset).unwrap();
    assert_eq!(v.state().items[&7].clip, clip);
    let hash = v.state().shaders[&1].hash.unwrap();
    let code = "shader_type canvas_item; void fragment(){COLOR=vec4(1.0);}";
    g.payloads.shaders.insert(hash, code.into());
    let mut a = Applier::new(super::Viewport {
        width: 640,
        height: 360,
        ..viewport()
    });
    a.cover_walk = false;
    a.set_program(
        hash,
        ProgramEntry::Ready(
            ProgramInfo::from_meta_json(
                1,
                r#"{"blend":"mix","lightMode":"normal","uniforms":[],"samplers":[]}"#,
            )
            .unwrap()
            .with_code(code),
        ),
    );
    a.apply(v.state(), v.delta(), &g.payloads);
    assert!(
        a.list.draws.iter().any(|d| d.program != 0),
        "base custom program must draw"
    );
    if clip {
        assert!(a
            .list
            .draws
            .iter()
            .any(|d| d.flags & gsw_canvas_draw_list::DRAW_SCISSOR != 0));
    }
    apply_web(
        g.opts.ablation.as_mut().unwrap(),
        v.state(),
        v.delta(),
        &g.payloads,
        &mut a,
    );
    if tween {
        use fixture_core::tweens::{Begin, Event, Kind, Pose, Record, Step};
        let record = Record {
            seq: v.state().seq,
            frame: v.state().frame,
            time: 0,
            poses: vec![Pose {
                item: 8,
                kind: Kind::Node2d,
                values: [
                    0., 0., 0., 1., 1., 0., 0., 0., 1., 1., 1., 1., 1., 1., 1., 1.,
                ],
            }],
            events: vec![Event::Begin(Begin {
                id: 1,
                item: 8,
                order: 1,
                begin: 0,
                end: 1_000_000,
                steps: vec![Step {
                    components: vec![0],
                    start: 0,
                    duration: 1_000_000,
                    trans: 0,
                    ease: 0,
                    from: Some(vec![0.]),
                    to: vec![1.],
                }],
            })],
        };
        a.tween_tick(v.state(), &g.payloads, 0., Some((0, &[record])));
        // Restore the projection after seeding playback; the adapter's tick is under test.
        apply_web(
            g.opts.ablation.as_mut().unwrap(),
            v.state(),
            v.delta(),
            &g.payloads,
            &mut a,
        );
    }
    g.validator = Some(v);
    g.applier = Some(a);
    assert_eq!(
        g.set_overrides(
            &[1],
            &[1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 0., 0., 0., 0., 0., 0.]
        ),
        0
    );
    if tween {
        assert_eq!(g.tween_tick(500_000., false), 1);
    } else {
        assert_eq!(g.refresh_overrides(), 3);
    }
    let a = g.applier.as_ref().unwrap();
    assert!(!a.list.draws.is_empty());
    if clip {
        assert!(
            a.list
                .draws
                .iter()
                .all(|d| d.flags & gsw_canvas_draw_list::DRAW_SCISSOR == 0),
            "drop:clipgroup must stay unclipped after an override walk"
        );
    } else {
        assert!(
            a.list.draws.iter().all(|d| d.program == 0),
            "plain:shader must stay builtin after an override walk"
        );
    }
}

#[test]
fn group_pass_inventory_retains_consumed_surface_passes() {
    use fixture_core::{
        validate::{Options, Validator},
        wire,
    };
    let data = include_bytes!("../../../protocol/golden-24/viewports.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
    v.accept(spans[1].bytes(data), spans[1].offset).unwrap();
    let mut a = Applier::new(viewport());
    a.apply(v.state(), v.delta(), &super::PayloadStore::default());
    a.settle_cover();
    let expected: Vec<_> = a
        .surfaces
        .as_ref()
        .unwrap()
        .passes()
        .map(|(list, _)| list.target.surface)
        .chain(std::iter::once(0))
        .collect();
    assert!(expected.len() > 1, "fixture must execute non-root surfaces");
    let mut saved = String::new();
    super::finish_successful_draw(&mut a, Some(&mut saved));
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    let evidence = format!("{{\"group_passes\":[{saved}]}}");
    assert_eq!(evidence.matches("\"surface\":").count(), expected.len());
    let mut position = 0;
    for surface in expected {
        let row = format!("{{\"surface\":{surface},");
        let offset = evidence[position..]
            .find(&row)
            .unwrap_or_else(|| panic!("missing executed surface {surface} in {evidence}"));
        position += offset + row.len();
    }
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn loading_preview_options_test() {
    use render_stream_core::apply::LoadingPlaceholder;
    assert_eq!(
        super::parse_options("{}").unwrap().loading_placeholder,
        LoadingPlaceholder::White,
    );
    for (value, expected) in [
        ("white", LoadingPlaceholder::White),
        ("none", LoadingPlaceholder::None),
    ] {
        let opts = super::parse_options(
            &format!(r#"{{"loading_placeholder":"{value}"}}"#),
        ).unwrap();
        assert_eq!(opts.loading_placeholder, expected);
    }
    for value in [r#""invalid""#, "null", "false", "1"] {
        assert!(super::parse_options(
            &format!(r#"{{"loading_placeholder":{value}}}"#),
        ).is_err());
    }
    let opts = super::parse_options(r#"{"loading_placeholder":"preview","live_protocol":24,"loading_previews":{"page":64,"region":32}}"#).unwrap();
    assert_eq!(opts.loading_placeholder, LoadingPlaceholder::Preview);
    assert_eq!(opts.loading_previews, Some(render_stream_core::meta::PreviewGrant { page:64, region:32 }));
    for input in [r#"{"loading_placeholder":"preview"}"#,
        r#"{"loading_placeholder":"preview","live_protocol":23,"loading_previews":{"page":64,"region":32}}"#,
        r#"{"loading_placeholder":"preview","live_protocol":24}"#] {
        assert!(super::parse_options(input).is_err());
    }
}

#[test]
fn group_sink_is_default_on_and_can_be_disabled_at_load() {
    assert!(!super::parse_options("{}").unwrap().no_group_sink);
    assert!(super::parse_options(r#"{"groupSink":false}"#).unwrap().no_group_sink);
    assert!(!super::parse_options(r#"{"groupSink":true}"#).unwrap().no_group_sink);
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_ablation_plain_override_walk() {
    check_ablation_override_walk(false, false);
}
#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_ablation_clip_override_walk() {
    check_ablation_override_walk(true, false);
}
#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_ablation_plain_tween_walk() {
    check_ablation_override_walk(false, true);
}
#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_ablation_clip_tween_walk() {
    check_ablation_override_walk(true, true);
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_resync_rejects_accumulating_surfaces() {
    use fixture_core::{validate::{Options, Validator}, wire};
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    for clear in ["never", "next_frame", "always"] {
        let mut g = super::GswRs::new_without_canvas("{}").unwrap();
        let data = include_bytes!("../../../protocol/golden-24/viewports.rs24");
        let spans = wire::split_records(data, 24).unwrap();
        let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
        let record = spans[1].bytes(data);
        let frame = wire::frame(record, spans[1].offset).unwrap();
        let meta = std::str::from_utf8(frame.meta).unwrap()
            .replace(r#""clear":"next_frame""#, r#""clear":"always""#)
            .replacen(r#""clear":"always""#, &format!(r#""clear":"{clear}""#), 1);
        let body = &record[frame.body..];
        let mut tx = ((4 + meta.len() + body.len()) as u32).to_le_bytes().to_vec();
        tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
        tx.extend_from_slice(meta.as_bytes());
        tx.extend_from_slice(body);
        v.accept(&tx, spans[1].offset).unwrap();
        let mut a = Applier::new(viewport());
        a.apply(v.state(), v.delta(), &g.payloads);
        assert!(a.surfaces.as_ref().unwrap().ids().contains(&1));
        g.validator = Some(v);
        g.applier = Some(a);
        let before = g.output_digest();
        if clear == "always" {
            assert_eq!(g.resync_executor(), 0);
        } else {
            assert_eq!(g.resync_executor(), -1);
            assert_eq!(g.error(), "resync_executor requires viewport clear=Always (surface 1)");
            assert_eq!(g.output_digest(), before, "rejection must not mutate executor inputs");
        }
    }
}

fn resync_scene() -> (ResolvedState, fixture_core::validate::Validator) {
    resync_scene_with_update("always")
}

fn resync_scene_with_update(update: &str) -> (ResolvedState, fixture_core::validate::Validator) {
    use fixture_core::{validate::{Options, Validator}, wire};
    let data = include_bytes!("../../../protocol/golden-24/viewports.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
    let record = spans[1].bytes(data);
    let frame = wire::frame(record, spans[1].offset).unwrap();
    let mut meta = std::str::from_utf8(frame.meta).unwrap()
        .replace(r#""clear":"next_frame""#, r#""clear":"always""#)
        // Match the synthetic passes' modes in the validator used by restore guards.
        .replace(r#""update":"when_parent_visible""#, r#""update":"always""#)
        .replace(r#""update":"disabled""#, r#""update":"always""#);
    if update != "always" {
        meta = meta.replacen(r#""update":"always""#, &format!(r#""update":"{update}""#), 1)
            .replacen(r#""once_seq":0"#, r#""once_seq":1"#, 1);
    }
    let body = &record[frame.body..];
    let mut tx = ((4 + meta.len() + body.len()) as u32).to_le_bytes().to_vec();
    tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    tx.extend_from_slice(meta.as_bytes());
    tx.extend_from_slice(body);
    v.accept(&tx, spans[1].offset).unwrap();
    let mut s = v.state().clone();
    let surface = s.viewports[&1].clone();
    let alias = s.textures[&3].clone();
    s.items.clear();
    s.canvases.clear();
    s.textures.clear();
    s.viewports.clear();
    let mut c = root();
    c.items = vec![10, 11, 12];
    s.canvases.insert(1, c);
    for id in 1..=3 {
        let tex = 99 + id;
        s.items.insert(9 + id, item(9 + id, ON_ROOT, resync_texture(tex)));
        let mut c = root();
        c.id = 1 + id;
        c.root = false;
        c.attached = false;
        c.items = vec![10 * (1 + id)];
        s.canvases.insert(c.id, c);
        let mut p = surface.clone();
        p.id = id;
        if id != 1 {
            p.update = fixture_core::state::ViewportUpdate::Always;
            p.once_seq = 0;
        }
        p.parent = Some(0);
        p.active_seq = id as i64;
        p.size = [32, 16];
        p.canvases = vec![ViewportCanvas { canvas: 1 + id, layer: 0, sublayer: 0 }];
        p.canvas_xforms = vec![geom::IDENTITY];
        s.viewports.insert(id, p);
        let mut t = alias.clone();
        t.id = tex;
        t.viewport = Some(id);
        s.textures.insert(tex, t);
        let parent = Parent { kind: ParentKind::Canvas, id: 1 + id };
        s.items.insert(10 * (1 + id), item(10 * (1 + id), parent,
            rect_cmds([0.0, 0.0, 32.0, 16.0], [0.0, 1.0, 0.0, 1.0])));
    }
    (s, v)
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_resync_rejects_retained_snapshots() {
    use fixture_core::state::ViewportUpdate;
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    for (update, expected) in [("once", ViewportUpdate::Once), ("disabled", ViewportUpdate::Disabled)] {
        let (s, v) = resync_scene_with_update(update);
        assert_eq!(v.state().viewports[&1].update, expected);
        let mut g = super::GswRs::new_without_canvas("{}").unwrap();
        let mut a = Applier::new(viewport());
        a.apply(&s, &full_delta(&s), &g.payloads);
        assert!(a.surfaces.as_ref().unwrap().ids().contains(&1));
        super::consume_without_execute(&mut a);
        g.applier = Some(a);
        g.validator = Some(v);
        let before = g.output_digest();
        assert_eq!(g.resync_executor(), -1);
        assert_eq!(g.error(), "resync_executor cannot restore surface 1: update=once/disabled snapshot");
        assert_eq!(g.output_digest(), before, "rejection must not mutate executor inputs");
    }
}

fn resync_texture(id: Id) -> Commands {
    Commands { list: vec![Command::TextureRect { tex: Some(id), tile: false,
        transpose: false, rect: [0.0, 0.0, 32.0, 16.0], modulate: [1.0; 4] }],
        ..Commands::default() }
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_resync_surface_dependency_order() {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    for forward in [false, true] {
        let (mut s, v) = resync_scene();
        if forward {
            s.items.get_mut(&20).unwrap().commands = resync_texture(101);
            s.items.get_mut(&30).unwrap().commands = resync_texture(102);
        } else {
            s.items.get_mut(&30).unwrap().commands = resync_texture(100);
            s.items.get_mut(&40).unwrap().commands = resync_texture(101);
        }
        let mut g = super::GswRs::new_without_canvas("{}").unwrap();
        let mut a = Applier::new(viewport());
        for seq in 1..=3 {
            s.seq = seq;
            s.items.get_mut(&40).unwrap().modulate[0] = seq as f32 / 3.0;
            a.apply(&s, &full_delta(&s), &g.payloads);
            let order: Vec<_> = a.surfaces.as_ref().unwrap().passes()
                .map(|(list, _)| list.target.surface).collect();
            if seq == 1 { assert_eq!(order, vec![1, 2, 3]); }
            super::consume_without_execute(&mut a);
        }
        g.applier = Some(a);
        g.validator = Some(v);
        if forward {
            assert_eq!(g.resync_executor(), -1);
            assert_eq!(g.error(), "resync_executor cannot restore surface 1: it samples a later surface");
        } else {
            assert_eq!(g.resync_executor(), 0);
        }
    }
}

/// Runs in a browser with a real executor, so stale parked targets and image allocations
/// are observed in addition to the applier's lists.
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_resync_delivers_frees(canvas: web_sys::HtmlCanvasElement) {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    for same_apply in [false, true] {
        let mut baseline = Vec::new();
        for ff in [false, true] {
            let (mut s, v) = resync_scene();
            // Only A is reached. Keep its alias in the root when A is deactivated.
            s.canvases.get_mut(&1).unwrap().items = vec![10, 13];
            s.items.insert(13, item(13, ON_ROOT, resync_texture(200)));
            s.items.get_mut(&13).unwrap().xform[4] = 40.0;
            let parent = Parent { kind: ParentKind::Canvas, id: 2 };
            s.items.insert(21, item(21, parent, resync_texture(201)));
            s.canvases.get_mut(&2).unwrap().items.push(21);
            let (image_state, _, store) = synthetic();
            for id in [200, 201] {
                let mut t = image_state.textures[&5].clone();
                t.id = id;
                s.textures.insert(id, t);
            }
            let mut g = super::GswRs::new(canvas.clone().into(), "{}").unwrap();
            g.payloads = store;
            let mut a = Applier::new(viewport());
            a.apply(&s, &full_delta(&s), &g.payloads);
            g.applier = Some(a);
            g.validator = Some(v);
            assert_eq!(g.prepare_executor(), 0, "{}", g.error());
            assert_eq!(g.draw(), 0, "{}", g.error());
            assert_eq!(g.executor.as_ref().unwrap().surfaces(), vec![1]);
            assert!(!g.shot().is_null());
            let initial = g.shot_buf.clone();
            g.set_no_execute(ff);
            s.seq += 1;
            s.items.remove(&13);
            s.items.remove(&21);
            s.canvases.get_mut(&1).unwrap().items = vec![10];
            s.canvases.get_mut(&2).unwrap().items = vec![20];
            s.textures.remove(&200);
            s.textures.remove(&201);
            let mut d = full_delta(&s);
            d.items_removed = vec![13, 21];
            d.textures_removed = vec![200, 201];
            if same_apply { s.viewports.get_mut(&1).unwrap().active = false; }
            g.applier.as_mut().unwrap().apply(&s, &d, &g.payloads);
            if !same_apply {
                assert_eq!(g.draw(), 0, "{}", g.error());
                if !ff { assert_eq!(g.last_exec.texture_frees, 2); }
                s.seq += 1;
                s.viewports.get_mut(&1).unwrap().active = false;
                g.applier.as_mut().unwrap().apply(&s, &full_delta(&s), &g.payloads);
            }
            assert_eq!(g.applier.as_ref().unwrap().surfaces.as_ref().unwrap().freed(), &[1]);
            // Also cover frees in the last unmeasured apply, before its restore draw.
            if !same_apply || !ff { assert_eq!(g.draw(), 0, "{}", g.error()); }
            if ff {
                g.set_no_execute(false);
                assert_eq!(g.resync_executor(), 0, "{}", g.error());
                assert_eq!(g.draw(), 0, "{}", g.error());
                assert_eq!(g.last_exec.texture_frees, 2, "image frees must reach the executor");
            }
            assert!(g.executor.as_ref().unwrap().surfaces().is_empty(), "surface free must reach the executor");
            assert!(g.deferred_frees.textures.is_empty());
            assert!(g.deferred_frees.surfaces.is_empty());
            assert!(!g.shot().is_null());
            assert_ne!(g.shot_buf, initial, "deactivated alias must lose its old pixels");
            if ff { assert_eq!(g.shot_buf, baseline, "restore must match executed replay"); }
            else { baseline = g.shot_buf.clone(); }
            // A second restore cannot replay the deferred image frees.
            assert_eq!(g.resync_executor(), 0, "{}", g.error());
            assert_eq!(g.draw(), 0, "{}", g.error());
            assert_eq!(g.last_exec.texture_frees, 0);
        }
    }
}

fn check_surface_revisit(always: bool) {
    std::panic::set_hook(Box::new(|p| {
        web_sys::console::error_1(&p.to_string().into())
    }));
    use fixture_core::apply::ablation::apply_web;
    use fixture_core::{
        validate::{Options, Validator},
        wire,
    };
    let mut g = super::GswRs::new_without_canvas(r#"{"ablate":"drop:clipgroup"}"#).unwrap();
    let data = include_bytes!("../../../protocol/golden-24/viewports.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
    let record = spans[1].bytes(data);
    let frame = wire::frame(record, spans[1].offset).unwrap();
    let meta = std::str::from_utf8(frame.meta).unwrap();
    // Keep the vector's viewport graph and float blocks; make its surface item a clipped rect.
    let start = meta
        .find(r#""id":3,"origin":"created","parent":{"kind":"canvas","id":2}"#)
        .unwrap();
    let (prefix, item) = meta.split_at(start);
    let meta = format!(
        "{}{}",
        prefix,
        item.replace(r#""clip":false"#, r#""clip":true"#)
    )
    .replace(
        r#"{"op":"add_texture_rect","tex":5,"tile":false,"transpose":false,"f":16}"#,
        r#"{"op":"add_rect","aa":false,"f":16}"#,
    );
    let body = &record[frame.body..];
    let mut tx = ((4 + meta.len() + body.len()) as u32)
        .to_le_bytes()
        .to_vec();
    tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    tx.extend_from_slice(meta.as_bytes());
    tx.extend_from_slice(body);
    v.accept(&tx, spans[1].offset).unwrap();
    let mut a = Applier::new(viewport());
    a.cover_walk = false;
    a.apply(v.state(), v.delta(), &g.payloads);
    assert!(!a
        .surfaces
        .as_ref()
        .unwrap()
        .applier(1)
        .unwrap()
        .list
        .draws
        .is_empty());
    apply_web(
        g.opts.ablation.as_mut().unwrap(),
        v.state(),
        v.delta(),
        &g.payloads,
        &mut a,
    );
    assert!(a
        .surfaces
        .as_ref()
        .unwrap()
        .applier(1)
        .unwrap()
        .list
        .draws
        .is_empty());
    a.list.consumed();
    a.surfaces.as_mut().unwrap().consumed();
    g.validator = Some(v);
    g.applier = Some(a);
    g.first_tx = false; // The fixture applied its first transaction directly above.
    assert_eq!(g.revisit(), 0, "no revisit reason");
    let hash = Hash([77; 32]);
    g.applier.as_mut().unwrap().defer(hash);
    g.payloads
        .shaders
        .insert(hash, "shader_type canvas_item;".into());
    assert_eq!(if always { g.reapply() } else { g.revisit() }, 1);
    assert!(g
        .applier
        .as_ref()
        .unwrap()
        .surfaces
        .as_ref()
        .unwrap()
        .applier(1)
        .unwrap()
        .list
        .draws
        .is_empty());
    // A pending transaction must keep ownership of prepare/apply.
    let state = g.validator.as_ref().unwrap().state();
    g.applier
        .as_mut()
        .unwrap()
        .prepare(state, &TxDelta::default());
    assert_eq!(g.revisit(), 0);
    assert_eq!(g.reapply(), 0);
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_ablation_surface_revisit() {
    check_surface_revisit(false);
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_ablation_surface_reapply() {
    check_surface_revisit(true);
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_backing_scale_validation_and_default_identity() {
    for scale in [0.0, -0.1, 1.01, f64::NAN, f64::INFINITY, f64::NEG_INFINITY] {
        assert!(super::check_backing_scale(scale).is_err());
    }
    for scale in [f64::MIN_POSITIVE, 0.5, 1.0] {
        assert!(super::check_backing_scale(scale).is_ok());
    }
    let mut vp = viewport();
    vp.global_xform = [1.25, -0.0, 0.25, 2.0, 15.0, -7.0];
    let full = super::backing_viewport(vp, 1.0);
    assert_eq!([full.width, full.height], [vp.width, vp.height]);
    assert_eq!(
        full.global_xform.map(f32::to_bits),
        vp.global_xform.map(f32::to_bits)
    );
    assert!(super::parse_options("{}").unwrap().backing.is_none());
}

#[test]
fn query_parent() {
    use fixture_core::validate::{Options, Validator};
    use fixture_core::wire;

    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    let mut g = super::GswRs::new_without_canvas("{}").unwrap();
    assert_eq!(g.query_parent(11), -1.0);

    let data = include_bytes!("../../../protocol/golden-24/scene-full.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 0, Options::new(24)).unwrap();
    // Sequence 9 has item 11 under item 10. The next transaction removes item 11.
    for span in &spans[1..=9] {
        v.accept(span.bytes(data), span.offset).unwrap();
    }
    g.validator = Some(v);
    g.applier = Some(Applier::new(viewport()));

    let epoch = g.query_epoch();
    assert_eq!(g.query_parent(11), 10.0);
    assert_eq!(g.query_parent(10), -1.0);
    assert_eq!(g.query_parent(u32::MAX), -1.0);
    assert_eq!(g.query_epoch(), epoch);
}

#[test]
fn query_ancestry() {
    use fixture_core::validate::{Options, Validator};
    use fixture_core::wire;

    let mut g = super::GswRs::new_without_canvas("{}").unwrap();
    let ids = [11, u32::MAX, 10];
    g.query_ids(ids.len());
    g.query.ids.copy_from_slice(&ids);
    assert_eq!(g.query_ancestry(ids.len()), 0);

    let data = include_bytes!("../../../protocol/golden-24/scene-full.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 0, Options::new(24)).unwrap();
    for span in &spans[1..=9] {
        v.accept(span.bytes(data), span.offset).unwrap();
    }
    g.validator = Some(v);
    g.applier = Some(Applier::new(viewport()));

    assert_eq!(g.query_ancestry(ids.len()), 3);
    assert_eq!(g.query_ancestry_ptr(), g.query.ancestry_pairs.as_ptr());
    assert_eq!(
        g.query.ancestry_pairs,
        [11.0, 10.0, 10.0, -1.0, f64::from(u32::MAX), -1.0]
    );
    assert_eq!(g.query_ancestry(1), 2);
    assert_eq!(g.query.ancestry_pairs, [11.0, 10.0, 10.0, -1.0]);
    g.validator = None;
    assert_eq!(g.query_ancestry(ids.len()), 0);
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_backing_picks_and_queries_stay_in_presentation_pixels() {
    // The Node WASM runner calls exported regressions directly.
    query_parent();
    query_ancestry();
    let mut it = item(1, ON_ROOT, rect_cmds([8.0, 4.0, 32.0, 16.0], [1.0; 4]));
    it.custom_rect = true;
    it.custom_rect_rect = [8.0, 4.0, 32.0, 16.0];
    let s = state_with(vec![it]);
    let store = PayloadStore::default();
    // Odd sizes exercise independent flooring, too; include a translated host transform.
    let mut vp = viewport();
    vp.width = 65;
    vp.height = 33;
    vp.global_xform[4] = 2.0;
    vp.global_xform[5] = 1.0;
    let mut full_row = [0.0; super::QUERY_ROW];
    for scale in [1.0, 0.5, 0.37] {
        let backing = super::backing_viewport(vp, scale);
        let ratio = super::backing_ratio(&backing, &vp);
        let mut a = Applier::new(backing);
        a.cover_walk = false;
        a.apply(&s, &full_delta(&s), &store);
        let [x, y] = super::backing_point(20.0, 12.0, ratio);
        assert_eq!(a.pick(&s, x, y), Some(1));
        a.set_pick_order(super::PickOrder::Tree);
        assert_eq!(a.pick(&s, x, y), Some(1));
        let (_, game) = a.to_game(&s, x, y).unwrap();
        assert!((f64::from(game[0]) / ratio[0] - 20.0).abs() < 0.001);
        assert!((f64::from(game[1]) / ratio[1] - 12.0).abs() < 0.001);
        let mut row = [0.0; super::QUERY_ROW];
        assert!(super::write_row(&a, &s, 1, &mut row, ratio));
        if scale == 1.0 {
            full_row = row;
        }
        for (actual, expected) in row.iter().zip(full_row) {
            assert!((actual - expected).abs() < 1.0, "scale={scale}: {row:?}");
        }
        let control = super::presentation_rect(a.query_control_rect(&s, 1).unwrap(), ratio);
        for (actual, expected) in control.iter().zip([10.0, 5.0, 32.0, 16.0]) {
            assert!((actual - expected).abs() < 1.0);
        }
        let mut values = [0.0; 16];
        values[..6].copy_from_slice(&[1.0, 0.0, 0.0, 1.0, 5.0, 3.0]);
        values[6..11].fill(1.0);
        let packed = super::backing_overrides(&values, ratio);
        a.set_overrides(&[1], &packed).unwrap();
        a.refresh_overrides(&s, &store);
        let [x, y] = super::backing_point(25.0, 15.0, ratio);
        let (hit, game) = a.to_game(&s, x, y).unwrap();
        assert_eq!(hit, Some(1));
        assert!((f64::from(game[0]) / ratio[0] - 20.0).abs() < 0.001);
        assert!((f64::from(game[1]) / ratio[1] - 12.0).abs() < 0.001);
    }
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_backing_clip_outsets_and_tree_picks_use_presentation_pixels() {
    let mut parent = item(1, ON_ROOT, rect_cmds([0.0, 0.0, 20.0, 12.0], [1.0; 4]));
    parent.clip = true;
    parent.children = vec![2];
    let child = item(
        2,
        Parent {
            kind: ParentKind::Item,
            id: 1,
        },
        rect_cmds([21.0, 3.0, 8.0, 2.0], [1.0; 4]),
    );
    let s = state_with(vec![parent, child]);
    let store = PayloadStore::default();
    let mut vp = viewport();
    vp.width = 65;
    vp.height = 33;
    let mut values = [0.0; 16];
    values[..6].copy_from_slice(&geom::IDENTITY);
    values[6..11].fill(1.0);
    values[12..16].copy_from_slice(&[2.0, 4.0, 3.0, 6.0]);
    for scale in [1.0, 0.5] {
        let backing = super::backing_viewport(vp, scale);
        let ratio = super::backing_ratio(&backing, &vp);
        if scale != 1.0 {
            assert_ne!(ratio[0], ratio[1]);
        }
        let packed = super::backing_overrides(&values, ratio);
        for i in 12..16 {
            assert_eq!(packed[i], (f64::from(values[i]) * ratio[i % 2]) as f32);
        }
        let mut a = Applier::new(backing);
        a.cover_walk = false;
        a.apply(&s, &full_delta(&s), &store);
        a.set_overrides(&[1], &packed).unwrap();
        a.refresh_overrides(&s, &store);
        a.set_hit_filters(&[2], &[1]).unwrap();
        for (x, expected) in [(22.0, Some(2)), (26.0, None)] {
            let [bx, by] = super::backing_point(x, 4.0, ratio);
            assert_eq!(a.pick_tree(&s, bx, by), expected, "scale={scale}, x={x}");
        }
    }
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_ff_preserves_no_execute_sabotage() {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    for sabotage in [false, true] {
        let options = if sabotage { r#"{"sabotage":["no-execute"]}"# } else { "{}" };
        let mut g = super::GswRs::new_without_canvas(options).unwrap();
        g.set_no_execute(true);
        assert!(g.opts.no_execute || g.ff_no_execute);
        g.reset();
        assert!(g.ff_no_execute, "reset keeps the caller's execution toggle");
        g.set_no_execute(false);
        assert_eq!(g.opts.no_execute || g.ff_no_execute, sabotage, "ending fast-forward must preserve no-execute sabotage");
        assert_eq!(g.opts.no_execute, sabotage);
    }
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_matrix_diagnostic_options() {
    let defaults = super::parse_options("{}").unwrap();
    assert!(!defaults.no_execute);
    assert!(defaults.backing.is_none());
    let tiny = super::parse_options(r#"{"sabotage":["tiny-viewport"]}"#).unwrap();
    assert_ne!(
        tiny.exec, defaults.exec,
        "tiny-viewport must reach the executor"
    );
    let opts = super::parse_options(r#"{"sabotage":["no-execute"],"backing":"0.5"}"#).unwrap();
    assert!(opts.no_execute);
    let scaled = super::backing_viewport(viewport(), opts.backing.unwrap());
    assert_eq!([scaled.width, scaled.height], [32, 16]);
    assert_eq!(scaled.global_xform, [0.5, 0.0, 0.0, 0.5, 0.0, 0.0]);
    let full = super::backing_viewport(viewport(), 1.0);
    assert_eq!([full.width, full.height], [64, 32]);
    assert_eq!(full.global_xform, viewport().global_xform);
    let zero = super::backing_viewport(viewport(), 0.0);
    assert_eq!([zero.width, zero.height], [1, 1]);
    for scale in ["0", "-0.1", "1.1", "NaN", "inf", "bad"] {
        assert!(super::parse_options(&format!(r#"{{"backing":"{scale}"}}"#)).is_err());
    }
    let (s, mut a, store) = synthetic();
    a.apply(&s, &full_delta(&s), &store);
    let draws = a.list.draws.clone();
    assert!(!a.list.dirty.is_clean());
    super::consume_without_execute(&mut a);
    assert!(a.list.dirty.is_clean());
    assert_eq!(a.list.draws, draws);
    assert!(a.list.texture_ops.is_empty());
}

#[test]
#[wasm_bindgen::prelude::wasm_bindgen]
pub fn regression_ablation_options_and_shared_matches() {
    use fixture_core::apply::ablation::{apply_web, classify, classify_shared};
    let (s, mut a, store) = synthetic();
    let mut opts = super::parse_options(r#"{"ablate":"drop:noop,plain:shader:02"}"#).unwrap();
    a.apply(&s, &full_delta(&s), &store);
    let mut classes = classify_shared(&s, *a.viewport(), &store);
    for (id,set) in classify(&s,&mut a).items { classes.items.entry(id).or_default().extend(set); }
    let expected = opts.ablation.as_ref().unwrap().matched(&classes);
    assert_eq!(expected, vec![vec![3,4,10], vec![8]]);
    let selector = opts.ablation.as_mut().unwrap();
    apply_web(selector, &s, &full_delta(&s), &store, &mut a);
    assert!(selector.json().contains("\"first_item_ids\":[3,4,10]"));
    assert!(super::parse_options(r#"{"ablate":"plain:noop"}"#).is_err());
    assert!(super::parse_options("{}").unwrap().ablation.is_none());
}
