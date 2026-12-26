//! Web boundary regressions, run by test-static.ts after test-tweens.sh builds the wasm tests.
use super::{GswRs, JsValue};
use render_stream_core as fixture_core;
include!("../../../rs-core/src/apply/ablation_fixture.rs");
use fixture_core::apply::static_cache::{InvalidationReason, StaticState};
use gsw_canvas_draw_list::{Blend, Sampler, TextureOp};
use wasm_bindgen::prelude::wasm_bindgen;

const CACHED: [f32; 16] = [
    1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
];

fn receiver(format: Format, scale: f64) -> (GswRs, ResolvedState) {
    std::panic::set_hook(Box::new(|p| {
        web_sys::console::error_1(&p.to_string().into())
    }));
    let mut g = GswRs::new_without_canvas("{}").unwrap();
    let mut parent = item(
        1,
        ON_ROOT,
        rect_cmds([0., 0., 64., 32.], [0.2, 0.4, 0.8, 0.5]),
    );
    parent.children.push(2);
    let child = item(
        2,
        Parent {
            kind: ParentKind::Item,
            id: 1,
        },
        rect_cmds([2., 3., 12., 8.], [0.8, 0.2, 0.4, 0.5]),
    );
    let tail = item(3, ON_ROOT, rect_cmds([32., 8., 4., 4.], [1.; 4]));
    let mut state = state_with(vec![parent, child, tail]);
    state.shader_time = Some(3.25);
    let vp = Viewport {
        format,
        ..viewport()
    };
    g.presentation_viewport = Some(vp);
    let backing = super::backing_viewport(vp, scale);
    g.viewport = Some(backing);
    g.applier = Some(Applier::new(backing));
    g.applier.as_mut().unwrap().cover_walk = false;
    (g, state)
}

fn apply(g: &mut GswRs, s: &ResolvedState, full: bool) {
    let delta = if full {
        full_delta(s)
    } else {
        TxDelta::default()
    };
    g.applier.as_mut().unwrap().apply(s, &delta, &g.payloads);
}

fn consume(g: &mut GswRs) {
    let a = g.applier.as_mut().unwrap();
    a.settle_cover();
    super::finish_successful_draw(a, None);
}

#[test]
#[wasm_bindgen]
pub fn sc2_cached_prefix_two_frames() {
    for format in [Format::Rgb10A2, Format::Rgba8] {
        for scale in [0.5, 1., 1.25, 2.] {
            let (mut g, mut s) = receiver(format, scale);
            assert_eq!(g.set_overrides(&[1], &CACHED), 0);
            apply(&mut g, &s, true);
            let a = g.applier.as_ref().unwrap();
            let passes: Vec<_> = a.surfaces.as_ref().unwrap().passes().collect();
            assert_eq!(passes.len(), 1, "frame 1 bakes");
            let (side, clear) = passes[0];
            assert!(clear && side.dirty.all);
            assert_eq!(side.target.format, format);
            assert_eq!(
                [side.target.width, side.target.height],
                [a.list.target.width, a.list.target.height]
            );
            assert_eq!(side.shader_time, 3.25);
            assert_eq!(side.draws.len(), 2);
            assert_ne!(side.target.surface, 0);
            let copy = &a.list.draws[0];
            assert_eq!(copy.blend, Blend::Disabled as u32);
            assert_eq!(copy.sampler, Sampler::CLAMP);
            assert!(a.list.texture_ops.iter().any(|op| matches!(op, TextureOp::Surface { id, surface } if *id == copy.texture && *surface == side.target.surface)));
            assert_eq!(a.static_cache.stats(1).unwrap().state, StaticState::Baked);
            let report = g.static_cache_json();
            assert!(report.contains("\"bakes\":1"));
            assert!(report.contains("\"last_invalidation\":null"));
            consume(&mut g);
            s.seq += 1;
            s.shader_time = Some(4.5);
            apply(&mut g, &s, false);
            let a = g.applier.as_ref().unwrap();
            assert_eq!(
                a.surfaces.as_ref().unwrap().passes().count(),
                0,
                "frame 2 reuses"
            );
            assert_eq!(a.static_cache.stats(1).unwrap().bakes, 1);
            assert_eq!(a.list.draws.len(), 2);
        }
    }
}

#[test]
#[wasm_bindgen]
pub fn sc2_invalidation_triggers_and_release() {
    for reason in [
        InvalidationReason::Explicit,
        InvalidationReason::Target,
        InvalidationReason::ContextRestored,
        InvalidationReason::ExecutorRebuilt,
    ]
    .into_iter()
    {
        let (mut g, mut s) = receiver(Format::Rgba8, 1.);
        assert!(!g.invalidate_static(1));
        assert_eq!(g.set_overrides(&[1], &CACHED), 0);
        apply(&mut g, &s, true);
        consume(&mut g);
        match reason {
            InvalidationReason::Explicit => assert!(g.invalidate_static(1)),
            InvalidationReason::Target => {
                // No canvas calls in Node: exercise the applier hook used by set_backing_scale.
                let a = g.applier.as_mut().unwrap();
                let vp = super::backing_viewport(*a.viewport(), 0.5);
                a.set_viewport(vp);
            }
            InvalidationReason::ContextRestored => assert_eq!(g.resync_executor(), 0),
            InvalidationReason::ExecutorRebuilt => {
                let mut old = g.applier.take().unwrap();
                let mut a = Applier::new(*old.viewport());
                a.cover_walk = false;
                a.inherit_overrides(&mut old);
                g.applier = Some(a);
            }
            _ => unreachable!(),
        }
        let stats = g.applier.as_ref().unwrap().static_cache.stats(1).unwrap();
        assert_eq!(stats.state, StaticState::Pending);
        assert_eq!(stats.last_invalidation.unwrap().reason, reason);
        assert!(g
            .static_cache_json()
            .contains(&format!("\"reason\":\"{reason:?}\"")));
        s.seq += 1;
        apply(&mut g, &s, false);
        assert_eq!(
            g.applier
                .as_ref()
                .unwrap()
                .static_cache
                .stats(1)
                .unwrap()
                .bakes,
            2
        );
        consume(&mut g);
        assert_eq!(g.set_overrides(&[], &[]), 0);
        s.seq += 1;
        apply(&mut g, &s, false);
        let a = g.applier.as_ref().unwrap();
        assert!(a.static_cache.is_empty());
        assert!(!g.invalidate_static(1));
        assert!(g.static_cache_json().contains("\"releases\":1"));
        assert!(g
            .applier
            .as_ref()
            .unwrap()
            .surfaces
            .as_ref()
            .is_none_or(|set| !set.freed().is_empty()));
    }
}

fn disabled_suffix(s: &mut ResolvedState) {
    s.shaders.insert(
        1,
        Shader {
            id: 1,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            mode: Some(ShaderMode::CanvasItem),
            source: None,
            hash: None,
            payload_bytes: 0,
            process: None,
            uses: vec![],
            default_textures: vec![],
            builtin: Some(Builtin {
                blend_mode: BlendMode::Disabled,
                light_mode: LightMode::Normal,
                particles_animation: false,
            }),
        },
    );
    s.materials.insert(
        1,
        Material {
            id: 1,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            shader: Some(1),
            params: vec![],
        },
    );
    let tail = s.items.get_mut(&3).unwrap();
    tail.material = Some(1);
    tail.commands = rect_cmds([32., 8., 4., 4.], [0.8, 0.4, 0.2, 0.25]);
}

#[test]
#[wasm_bindgen]
pub fn sc2_copy_is_batch_boundary() {
    let (mut g, mut s) = receiver(Format::Rgba8, 1.);
    disabled_suffix(&mut s);
    assert_eq!(g.set_overrides(&[1], &CACHED), 0);
    apply(&mut g, &s, true);
    let a = g.applier.as_ref().unwrap();
    assert_eq!(a.list.draws.len(), 2);
    assert!(a
        .list
        .draws
        .iter()
        .all(|d| d.blend == Blend::Disabled as u32));
    for texture_slots in [1, 4] {
        let mut calls = Vec::new();
        gsw_canvas_draw_list::plan::plan_calls_with_options(
            &a.list,
            gsw_canvas_draw_list::plan::PlanOptions { texture_slots },
            |_| true,
            |_| true,
            &mut calls,
        );
        if texture_slots == 1 {
            assert_eq!(calls.len(), 1, "the unsplit K=1 plan merges COPY and suffix");
        }
        let mut isolated = Vec::new();
        let aliases: std::collections::HashSet<_> = a.static_copy_textures().collect();
        scenewire_canvas::canvas_items::surface_copies::isolate_calls(
            &a.list,
            &calls,
            |d| aliases.contains(&d.texture),
            &mut isolated,
        );
        assert_eq!(
            isolated.len(),
            2,
            "a premultiplied COPY cannot absorb a straight Disabled suffix (K={texture_slots})"
        );
        assert_eq!(isolated[0].index_count, 6);
    }
}

/// Also callable against the base build to pin default-off output without the new ABI.
#[wasm_bindgen]
pub fn sc2_default_off_digest() -> String {
    let (mut g, mut s) = receiver(Format::Rgb10A2, 1.);
    apply(&mut g, &s, true);
    let first = g.output_digest();
    consume(&mut g);
    s.seq += 1;
    s.shader_time = Some(4.5);
    apply(&mut g, &s, false);
    format!("{first} {}", g.output_digest())
}

/// A new cache-off producer must not inherit COPY classification on a retained executor.
#[wasm_bindgen]
pub fn browser_static_reset_clears_copies(
    canvas: web_sys::HtmlCanvasElement,
    oracle_canvas: web_sys::HtmlCanvasElement,
) -> u32 {
    let (mut g, s) = receiver(Format::Rgba8, 1.);
    g.canvas = canvas.clone().into();
    canvas.set_width(g.viewport.unwrap().width);
    canvas.set_height(g.viewport.unwrap().height);
    oracle_canvas.set_width(canvas.width());
    oracle_canvas.set_height(canvas.height());
    g.enable_damage_oracle(oracle_canvas.into()).unwrap();
    g.damage_oracle_compare(false);
    assert_eq!(g.set_overrides(&[1], &CACHED), 0);
    apply(&mut g, &s, true);
    assert_eq!(g.prepare_executor(), 0, "{}", g.error());
    assert_eq!(g.draw(), 0, "{}", g.error());
    let copies: Vec<_> = g.executor.as_ref().unwrap().surface_copy_textures().collect();
    assert_eq!(copies.len(), 1);
    assert_eq!(g.oracle.as_ref().unwrap().executor.surface_copy_textures().count(), 1);

    assert_eq!(g.live_reset(true), 0);
    assert!(g.executor.is_some(), "reset retains the executor");
    let data = include_bytes!("../../../protocol/golden-24/viewports.rs24");
    let spans = super::wire::split_records(data, 24).unwrap();
    let session_end = spans[0].offset + spans[0].byte_length;
    g.rx = data[..session_end].to_vec();
    g.opts.live_configured = true;
    assert_eq!(g.live_session(g.rx.len(), 24.0), 0, "{}", g.error());
    assert_eq!(g.applier.as_ref().unwrap().static_cache.totals().registrations, 0);
    assert_eq!(g.executor.as_ref().unwrap().surface_copy_textures().count(), 0,
        "cache-off session must clear the primary executor's COPY classification");
    assert_eq!(g.oracle.as_ref().unwrap().executor.surface_copy_textures().count(), 0,
        "cache-off session must clear the oracle executor's COPY classification");
    apply(&mut g, &s, true);
    assert_eq!(g.draw(), 0, "{}", g.error());
    assert_eq!(g.executor.as_ref().unwrap().surface_copy_textures().count(), 0);
    1
}

/// Real-GL consumer check: bake and retained COPY must reproduce live target bytes.
#[wasm_bindgen]
pub fn browser_static_copy_pixels(canvas: web_sys::HtmlCanvasElement) -> u32 {
    let mut checked = 0;
    for transparent_clear in [false, true] {
        for format in [Format::Rgb10A2, Format::Rgba8] {
            for scale in [0.5, 1., 1.25, 2.] {
                for opaque in [true, false] {
                    for batching in [0, 1] {
                        let mut baseline = Vec::new();
                        for cached in [false, true] {
                            let (mut g, mut s) = receiver(format, scale);
                            disabled_suffix(&mut s);
                            g.applier.as_mut().unwrap().cover_walk = true;
                            g.canvas = canvas.clone().into();
                            canvas.set_width(g.viewport.unwrap().width);
                            canvas.set_height(g.viewport.unwrap().height);
                            g.opts.exec.batching = batching;
                            g.opts.transparent_clear = transparent_clear;
                            let a = g.applier.as_mut().unwrap();
                            a.list.target.opaque = opaque;
                            if !opaque {
                                a.list.target.clear = [0.; 4];
                            }
                            if cached {
                                assert_eq!(g.set_overrides(&[1], &CACHED), 0);
                            }
                            apply(&mut g, &s, true);
                            assert_eq!(g.prepare_executor(), 0, "{}", g.error());
                            assert_eq!(g.draw(), 0, "{}", g.error());
                            assert_eq!(g.stats.parity_violations, 0,
                                "bake parity: {format:?}, scale={scale}, opaque={opaque}, batching={batching}");
                            assert_eq!(g.stats.executed_calls, g.stats.expected_calls);
                            assert!(!g.shot().is_null(), "{}", g.error());
                            if cached {
                                assert_eq!(g.shot_buf, baseline, "bake: {format:?}, scale={scale}, opaque={opaque}, batching={batching}");
                                s.seq += 1;
                                apply(&mut g, &s, false);
                                assert_eq!(g.draw(), 0, "{}", g.error());
                                assert_eq!(g.stats.parity_violations, 0,
                                    "retained parity: {format:?}, scale={scale}, opaque={opaque}, batching={batching}");
                                assert_eq!(g.stats.executed_calls, g.stats.expected_calls);
                                assert!(!g.shot().is_null());
                                assert_eq!(g.shot_buf, baseline, "retained COPY: {format:?}, scale={scale}, opaque={opaque}, batching={batching}");
                                assert_eq!(
                                    g.applier
                                        .as_ref()
                                        .unwrap()
                                        .static_cache
                                        .stats(1)
                                        .unwrap()
                                        .bakes,
                                    1
                                );
                                assert_eq!(g.set_overrides(&[], &[]), 0);
                                s.seq += 1;
                                apply(&mut g, &s, false);
                                assert_eq!(g.draw(), 0, "{}", g.error());
                                assert!(g.executor.as_ref().unwrap().surfaces().is_empty());
                                checked += 1;
                            } else {
                                baseline = g.shot_buf.clone();
                            }
                        }
                    }
                }
            }
        }
    }
    checked
}

/// A real executor must sample advisory pixels before replacing them with the full image.
#[wasm_bindgen]
pub fn browser_loading_preview_pixels(
    canvas: web_sys::HtmlCanvasElement,
    reference_canvas: web_sys::HtmlCanvasElement,
) -> u32 {
    use fixture_core::validate::{Options, Validator};
    let preview_color = [200, 40, 80, 255];
    let full_color = [10, 230, 50, 255];
    let mut checked = 0;
    for kind in 0..6 {
        let data: &[u8] = if kind >= 4 {
            include_bytes!("../../../protocol/golden-24/preview-p64-r32.rs24")
        } else {
            include_bytes!("../../../protocol/golden-24/preview-p16-r16.rs24")
        };
        let spans = super::wire::split_records(data, 24).unwrap();
        let mut validator = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
        validator
            .accept(spans[1].bytes(data), spans[1].offset)
            .unwrap();
        let mut record = spans[2].bytes(data).to_vec();
        let end = record.len();
        record[end - 4..].copy_from_slice(&preview_color);
        let accepted = validator.accept(&record, spans[2].offset).unwrap();
        let preview = validator.loading_preview().unwrap();
        let hash = preview.hash;
        let mut image = validator
            .state()
            .textures
            .values()
            .find(|t| t.hash == Some(hash))
            .unwrap()
            .clone();
        image.id = 5;
        image.width = 16;
        image.height = 16;
        image.size_override = None;
        image.format = Some("RGBA8".into());
        image.variants.clear();
        let tex = Some(if kind == 1 { 6 } else { 5 });
        let command = match kind {
            0 | 1 => Command::TextureRect {
                tex,
                tile: false,
                transpose: false,
                rect: [0., 0., 64., 32.],
                modulate: [1.; 4],
            },
            2 | 4 => Command::TextureRectRegion {
                tex,
                transpose: false,
                clip_uv: true,
                rect: [0., 0., 64., 32.],
                src: if kind == 4 {
                    [0.1, 0.2, -0.8, 0.7]
                } else {
                    [2.25, 3.5, -5.5, 6.25]
                },
                modulate: [1.; 4],
            },
            _ => Command::NinePatch {
                tex,
                rect: [0., 0., 64., 32.],
                source: if kind == 5 {
                    [0., 0., 1., 1.]
                } else {
                    [2., 2., 12., 12.]
                },
                margins: if kind == 5 { [0.25; 4] } else { [2.; 4] },
                x_axis: Axis::Stretch,
                y_axis: Axis::Stretch,
                draw_center: true,
                modulate: [1.; 4],
            },
        };
        let mut state = state_with(vec![item(
            1,
            ON_ROOT,
            Commands {
                list: vec![command],
                ..Commands::default()
            },
        )]);
        state.textures.insert(5, image.clone());
        if kind == 1 {
            state.textures.insert(
                7,
                Texture {
                    id: 7,
                    kind: TextureKind::Proxy,
                    hash: None,
                    target: Some(5),
                    ..image.clone()
                },
            );
            state.textures.insert(
                6,
                Texture {
                    id: 6,
                    kind: TextureKind::Canvas,
                    hash: None,
                    canvas: Some(CanvasTexture {
                        diffuse: Some(7),
                        filter: Filter::Nearest,
                        repeat: Repeat::Disabled,
                        maps: None,
                    }),
                    ..image
                },
            );
        }
        let (mut g, _) = receiver(Format::Rgba8, 1.);
        g.canvas = canvas.clone().into();
        canvas.set_width(64);
        canvas.set_height(32);
        g.applier.as_mut().unwrap().loading_placeholder = LoadingPlaceholder::Preview;
        g.applier.as_mut().unwrap().defer(hash);
        apply(&mut g, &state, true);
        assert_eq!(g.prepare_executor(), 0, "{}", g.error());
        assert_eq!(g.draw(), 0, "{}", g.error());
        assert!(!g.shot().is_null());
        let empty = g.shot_buf.clone();
        g.applier
            .as_mut()
            .unwrap()
            .accept_loading_previews(&validator, accepted);
        assert!(g.applier.as_mut().unwrap().revisit(&state, &g.payloads));
        assert_eq!(g.draw(), 0, "{}", g.error());
        assert!(!g.shot().is_null());
        let advisory = g.shot_buf.clone();
        assert_ne!(advisory, empty, "kind {kind}: preview is visible");
        for color in [preview_color, full_color] {
            if color == full_color {
                g.payloads.textures.insert(
                    hash,
                    payloads::texture_rgba8("RGBA8", 16, 16, &color.repeat(256)).unwrap(),
                );
                assert!(g.applier.as_mut().unwrap().revisit(&state, &g.payloads));
                assert_eq!(g.draw(), 0, "{}", g.error());
                assert!(!g.shot().is_null());
                assert_ne!(
                    g.shot_buf, advisory,
                    "kind {kind}: full pixels replace preview"
                );
            }
            let (mut reference, _) = receiver(Format::Rgba8, 1.);
            reference.canvas = reference_canvas.clone().into();
            reference_canvas.set_width(64);
            reference_canvas.set_height(32);
            reference.payloads.textures.insert(
                hash,
                payloads::texture_rgba8("RGBA8", 16, 16, &color.repeat(256)).unwrap(),
            );
            // The full-image oracle follows the same diffuse/proxy names as preview mode.
            reference.applier.as_mut().unwrap().loading_placeholder = LoadingPlaceholder::Preview;
            apply(&mut reference, &state, true);
            assert_eq!(reference.prepare_executor(), 0, "{}", reference.error());
            assert_eq!(reference.draw(), 0, "{}", reference.error());
            assert!(!reference.shot().is_null());
            assert_eq!(
                g.shot_buf, reference.shot_buf,
                "kind {kind}, color {color:?}"
            );
            checked += 1;
        }
    }
    checked
}
