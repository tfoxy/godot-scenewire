//! Core option parsing and texture preferences.

use super::*;

/// G8kb: every `uastc` variant hash of the state's textures (the KTX2 payloads).
pub(super) fn uastc_hashes(st: &render_stream_core::state::ResolvedState) -> HashSet<Hash> {
    st.textures
        .values()
        .flat_map(|t| t.variants.iter())
        .filter(|v| v.encoding == VariantEncoding::Uastc)
        .map(|v| v.hash)
        .collect()
}

/// A flat string value `"key":"value"` of the caller-written options object (no escapes).
fn find_str(json: &str, key: &str) -> Option<String> {
    let needle = format!("\"{key}\":\"");
    let start = json.find(&needle)? + needle.len();
    let rest = &json[start..];
    let end = rest.find('"')?;
    Some(rest[..end].to_string())
}

/// `RS_RECEIVER_SABOTAGE` values the TypeScript shell, not this module, acts on, or that have no
/// effect on a file-mode GSW receiver (each is typed in the leg's evidence).
/// G7k: `no-evict` moved out of this list (parsed below, into `Opts.no_evict`); `leak-gl-textures`
/// stays here, since it leaks real GL objects by wrapping the canvas's WebGL2 context in
/// `live.ts`, not by changing anything this module uploads or deletes.
const SHELL_SABOTAGES: &[&str] = &[
    "css-opacity",
    "ack-on-receipt",
    // G7u: acks `submitted` from onmessage while the page is suspended (live.ts).
    "ack-while-hidden",
    "ack-while-hidden",
    "leak-gl-textures",
    "ignore-cache",
    "wrong-http-token",
    // G7o2: the page corrupts a fetched payload byte / provides in the frame (bench-rs.ts).
    "corrupt-payload",
    "verify-in-frame",
];

/// A bare `"key":123` (or `"key":123,`/`"key":123}`) numeric field, in the ad hoc scan
/// `parse_options` already uses for this flat, caller-written JSON object. `None` when the key is
/// absent or its value is not a non-negative integer.
fn find_number(json: &str, key: &str) -> Option<u64> {
    let needle = format!("\"{key}\":");
    let start = json.find(&needle)? + needle.len();
    let rest = &json[start..];
    let end = rest
        .find(|c: char| !c.is_ascii_digit())
        .unwrap_or(rest.len());
    if end == 0 {
        return None;
    }
    rest[..end].parse().ok()
}

/// Split a caller-written JSON object without matching keys inside nested objects or strings.
/// Policy strings contain no escapes; the surrounding legacy options may contain escaped strings.
fn object_fields(json: &str) -> Result<Vec<(&str, &str)>, String> {
    let json = json.trim();
    let body = json
        .strip_prefix('{')
        .and_then(|s| s.strip_suffix('}'))
        .ok_or("policy: expected object")?;
    if body.trim().is_empty() {
        return Ok(Vec::new());
    }
    let mut fields = Vec::new();
    let (mut start, mut depth, mut quoted, mut escaped) = (0, 0i32, false, false);
    for (i, ch) in body
        .char_indices()
        .chain(std::iter::once((body.len(), ',')))
    {
        if quoted {
            if escaped {
                escaped = false;
            } else if ch == '\\' {
                escaped = true;
            } else if ch == '"' {
                quoted = false;
            }
        } else {
            match ch {
                '"' => quoted = true,
                '{' | '[' => depth += 1,
                '}' | ']' => {
                    depth -= 1;
                    if depth < 0 {
                        return Err("policy: unbalanced object".into());
                    }
                }
                ',' if depth == 0 => {
                    let (key, value) = body[start..i]
                        .split_once(':')
                        .ok_or("policy: expected key:value")?;
                    let key = key
                        .trim()
                        .strip_prefix('"')
                        .and_then(|k| k.strip_suffix('"'))
                        .filter(|k| !k.contains(['"', '\\']))
                        .ok_or("policy: invalid key")?;
                    if fields.iter().any(|(k, _)| *k == key) {
                        return Err(format!("policy: duplicate key {key}"));
                    }
                    fields.push((key, value.trim()));
                    start = i + 1;
                }
                _ => {}
            }
        }
    }
    if quoted || depth != 0 {
        return Err("policy: unterminated value".into());
    }
    Ok(fields)
}

/// Policy JSON: {"shader_time":"live"|"pinned"|{"quantised":20},"damage":"off"|"static"|"stepped"}.
/// Missing fields are off. Capabilities are read-only and cannot be supplied here. Zero Hz is Live.
pub(super) fn parse_policy(json: &str) -> Result<RenderPolicy, String> {
    let mut policy = RenderPolicy {
        caps: ExecOptions::POLICY_CAPS,
        ..RenderPolicy::default()
    };
    for (key, value) in object_fields(json)? {
        match key {
            "shader_time" => {
                policy.shader_time = match value {
                    "\"live\"" => ShaderTime::Live,
                    "\"pinned\"" => ShaderTime::Pinned,
                    _ => {
                        let fields = object_fields(value)?;
                        if fields.len() != 1 || fields[0].0 != "quantised" {
                            return Err(
                                "policy: expected shader_time live, pinned or {quantised:hz}"
                                    .into(),
                            );
                        }
                        let hz = fields[0].1;
                        if hz.is_empty()
                            || !hz.bytes().all(|c| c.is_ascii_digit())
                            || (hz.len() > 1 && hz.starts_with('0'))
                        {
                            return Err("policy: expected integer hz in 0..65535".into());
                        }
                        match hz.parse::<u16>().map_err(|_| "policy: hz exceeds u16")? {
                            0 => ShaderTime::Live,
                            hz => ShaderTime::Quantised { hz },
                        }
                    }
                }
            }
            "damage" => {
                policy.damage = match value {
                    "\"off\"" => DamagePreset::Off,
                    "\"static\"" => DamagePreset::Static,
                    "\"stepped\"" => DamagePreset::Stepped,
                    _ => return Err("policy: expected damage off, static or stepped".into()),
                }
            }
            _ => return Err(format!("policy: unknown key {key}")),
        }
    }
    Ok(policy)
}

pub(super) fn parse_policy_options(json: &str) -> Result<RenderPolicy, String> {
    let mut policy = RenderPolicy {
        caps: ExecOptions::POLICY_CAPS,
        ..RenderPolicy::default()
    };
    if json.contains("\"damage_redraw\":true") {
        policy.damage = DamagePreset::Static;
    }
    if json.contains("\"policy\"") {
        if let Some((_, policy_json)) = object_fields(json)?
            .into_iter()
            .find(|(key, _)| *key == "policy")
        {
            policy = parse_policy(policy_json)?;
        }
    }
    Ok(policy)
}

pub(super) fn parse_options(json: &str) -> Result<Opts, String> {
    // A flat, caller-written object: {"digest":"inline"|"deferred"|"none","sabotage":[...],
    // "format":...}.
    let mut o = Opts {
        digest_inline: json.contains("\"digest\":\"inline\""),
        digest_never: json.contains("\"digest\":\"none\""),
        ..Opts::default()
    };
    if let Some(selector) = find_str(json, "ablate").filter(|s| !s.is_empty()) {
        o.ablation = Some(render_stream_core::apply::ablation::Ablation::parse(&selector)?);
    }
    if let Some(scale) = find_str(json, "backing") {
        let scale: f64 = scale.parse().map_err(|_| "backing: expected scale in (0, 1]")?;
        check_backing_scale(scale)?;
        o.backing = Some(scale);
    }
    // G7t: draw the target in Godot's orientation and screen transform, so pixel-centre ties
    // break as the engine's (gate 4's hex box, gate 6's LineEdit).
    o.exec.godot_orientation = true;
    o.format_rgba8 = json.contains("\"format\":\"rgba8\"");
    // G7k (Q10 soak), live mode only; a file-mode caller never sends this key.
    o.memory_budget_bytes = find_number(json, "memory_budget_bytes");
    // G8kp: the delivery preference, checked against the texture-delivery keys in render-stream.md "Hello".
    o.texture_encodings = find_str(json, "texture_encodings").filter(|t| !t.is_empty());
    if let Some(enc) = &o.texture_encodings {
        render_stream_core::delivery::DeliveryPrefs::parse(enc, "none")
            .map_err(|e| format!("RS_RECEIVER_TEXTURE_ENCODINGS: {e}"))?;
    }
    if let Some(mask) = find_str(json, "gpu_format_mask").filter(|t| !t.is_empty()) {
        render_stream_core::delivery::DeliveryPrefs::parse("decoded", &mask)
            .map_err(|e| format!("RS_RECEIVER_GPU_FORMAT_MASK: {e}"))?;
        o.gpu_format_mask = mask.split(',').map(str::to_string).collect();
    }
    o.summary_log = json.contains("\"log\":\"summary\"");
    o.client_tweens = json.contains("\"client_tweens\":true");
    for (key, value) in object_fields(json)? {
        if key == "live_protocol" {
            if value != "24" {
                return Err("live-version: live_protocol must be 24".into());
            }
            o.live_configured = true;
        }
        if key == "shaderMode" {
            if value != r#""parametersOnly""# {
                return Err("shaderMode must be parametersOnly".into());
            }
            o.parameters_only = true;
            continue;
        }
        if key == "rigid3d" {
            #[cfg(not(feature = "world3d"))]
            return Err("rigid3d: this core was built without 3D".into());
            #[cfg(feature = "world3d")]
            {
                if value != "3" {
                    return Err("rigid3d must be 3".into());
                }
                o.rigid3d = true;
            }
        }
        if key == "client_flipbooks" {
            if value != "true" {
                return Err("meta-schema: client_flipbooks must be true".into());
            }
            o.client_flipbooks = true;
            continue;
        }
        if key == "loading_previews" {
            let sizes = object_fields(value).map_err(|_| "meta-schema: loading_previews requires sizes")?;
            if sizes.len() != 2 || sizes[0].0 != "page" || sizes[1].0 != "region" {
                return Err("meta-schema: loading_previews requires page, region in order".into());
            }
            let page = match sizes[0].1 { "16" => 16, "32" => 32, "64" => 64,
                _ => return Err("meta-schema: loading_previews invalid page".into()) };
            let region = match sizes[1].1 { "0" => 0, "16" => 16, "32" => 32,
                _ => return Err("meta-schema: loading_previews invalid region".into()) };
            o.loading_previews = Some(render_stream_core::meta::PreviewGrant { page, region });
        }
        if key == "loading_placeholder" {
            o.loading_placeholder = match value {
                "\"white\"" => render_stream_core::apply::LoadingPlaceholder::White,
                "\"none\"" => render_stream_core::apply::LoadingPlaceholder::None,
                "\"preview\"" => render_stream_core::apply::LoadingPlaceholder::Preview,
                _ => return Err("loading_placeholder: expected white, none or preview".into()),
            };
        }
    }
    o.no_cover_tiles = json.contains("\"coverTiles\":false");
    o.no_group_sink = json.contains("\"groupSink\":false");
    o.group_pass_inventory = json.contains("\"groupPassInventory\":true");
    if o.client_flipbooks && !o.live_configured {
        return Err("meta-schema: client_flipbooks requires live_protocol: 24".into());
    }
    if o.loading_placeholder == render_stream_core::apply::LoadingPlaceholder::Preview
        && (!o.live_configured || o.loading_previews.is_none())
    {
        return Err("loading_placeholder: preview requires live_protocol: 24 and loading_previews".into());
    }
    o.transcoder = json.contains("\"transcoder\":true");
    o.opacity_maps = o.transcoder || json.contains("\"opacity_maps\":true");
    o.no_viewports = json.contains("\"viewports\":false");
    o.policy = parse_policy_options(json)?;
    o.exec.damage = o.policy.damage != DamagePreset::Off;
    o.exec.damage_preset = o.policy.damage;
    #[cfg(feature = "world3d")]
    if o.rigid3d {
        world3d::check_options(&mut o)?;
    }
    o.transparent_clear = json.contains("\"transparent_clear\":true");
    o.variant_policy = match find_str(json, "variant_policy").as_deref() {
        None | Some("") => None,
        Some("keep") => Some(false),
        Some("upgrade") => Some(true),
        Some(other) => {
            return Err(format!(
                "RS_RECEIVER_VARIANT_POLICY: {other:?} (expected keep or upgrade)"
            ))
        }
    };
    if let Some(start) = json.find("\"sabotage\":[") {
        let rest = &json[start + 12..];
        let end = rest.find(']').unwrap_or(rest.len());
        for name in rest[..end]
            .split(',')
            .map(|s| s.trim().trim_matches('"'))
            .filter(|s| !s.is_empty())
        {
            match name {
                "skip-payload-hash" => o.skip_payload_hash = true,
                "digest-skip" => o.digest_skip = true,
                "no-execute" => o.no_execute = true,
                "tiny-viewport" => o.exec.tiny_viewport = true,
                "ignore-clip" => o.apply.ignore_clip = true,
                "clip-before-clear" => o.apply.clip_before_clear = true,
                "reupload" => o.apply.reupload = true,
                "stale-texture" => o.apply.stale_texture = true,
                "ignore-material" => o.apply.ignore_material = true,
                "ignore-canvas-modulate" => o.apply.ignore_canvas_modulate = true,
                "ignore-canvas-stacking" => o.apply.ignore_canvas_stacking = true,
                "ignore-z" => o.apply.ignore_z = true,
                // the override table's sabotages.
                "override-no-inherit" => o.ov.no_inherit = true,
                "override-no-damage" => o.ov.no_damage = true,
                "override-fast-path-miss" => o.ov.fast_path_miss = true,
                "inverse-skip" => o.ov.inverse_skip = true,
                // the tree pick's sabotages.
                "pick-draw-order" => o.ov.pick_draw_order = true,
                "pick-no-rect" => o.ov.pick_no_rect = true,
                "pick-no-clip" => o.ov.pick_no_clip = true,
                // The freeze-subtree hook's sabotages.
                "frozen-still-applies" => o.ov.frozen_still_applies = true,
                "frozen-sweeps" => o.ov.frozen_sweeps = true,
                "stale-param" => o.apply.stale_param = true,
                "blend-swap" => o.apply.blend_swap = true,
                "screen-copy-per-reader" => o.apply.screen_copy_per_reader = true,
                "shader-time-frozen" => o.apply.shader_time_frozen = true,
                "drop-canvas-group" => o.apply.drop_canvas_group = true,
                "full-backbuffer-copy" => o.apply.full_backbuffer_copy = true,
                "drop-msdf" => o.apply.lower.drop_msdf = true,
                "ignore-set-transform" => o.apply.lower.ignore_set_transform = true,
                "ignore-clip-ignore" => o.apply.lower.ignore_clip_ignore = true,
                "ignore-nine-patch-axis" => o.apply.lower.ignore_nine_patch_axis = true,
                "polygon-winding" => o.apply.lower.polygon_winding = true,
                "msdf-px-range" => o.apply.lower.msdf_px_range = true,
                // PM3: every add_multimesh skipped and counted, as GSW drew before PM3.
                "undrawn-multimesh" => o.apply.lower.undrawn_multimesh = true,
                // PM6b: PM6a's names. `undrawn-particles` is the pre-PM6 executor (every
                // add_particles counted particles-undrawn); `ignore-particle-emits` drops emits.
                "undrawn-particles" => o.apply.lower.undrawn_particles = true,
                "ignore-particle-emits" => o.ignore_particle_emits = true,
                // PFB: the emitters read the wire's colours whatever the host's rendering method.
                "gl-particle-colors" => o.gl_particle_colors = true,
                // PSE, GSW-only: every material on a process shader keyed by the shader's builtin.
                "shared-process-key" => o.shared_process_key = true,
                // PM3, GSW-only: a particles_animation CanvasItemMaterial drawn as its builtin.
                "no-flipbook" => o.apply.no_flipbook = true,
                // UIT: every /11 use_identity_transform ignored, as every receiver drew before UIT.
                "ignore-identity-transform" => o.apply.ignore_identity_transform = true,
                "no-evict" => o.no_evict = true,
                "drop-mesh-surface" => o.apply.mesh.drop_surface = true,
                "stale-mesh" => o.apply.mesh.stale = true,
                "ignore-presentation" => o.ignore_presentation = true,
                "ignore-format-mask" => o.ignore_format_mask = true,
                "vertex-flat-varyings" => o.vertex_flat_varyings = true,
                "ignore-released" => o.ignore_released = true,
                "evict-carried" => o.evict_carried = true,
                "stale-dynamic-rx" => o.stale_dynamic_rx = true,
                "no-prune" => o.no_prune = true,
                // W13c: a /13 full un-predicted against the history (no reset).
                "no-predict-reset" => o.no_predict_reset = true,
                // GRH: a coding resync's fresh applier does not inherit the resident textures, so
                // its full transaction uploads every texture again (the pre-GRH behaviour).
                "rebuild-reupload" => o.rebuild_reupload = true,
                // Not a sabotage: the cover walk off (the same pixels, more fill).
                "no-cover-walk" => o.no_cover_walk = true,
                // Not a sabotage either: the walk without its tile half.
                "no-cover-tiles" => o.no_cover_tiles = true,
                // GLJ: every texture upload copied into the draw list's byte arena (pre-GLJ), so
                // a viewer's first apply holds a second copy of the whole texture set at once.
                "arena-upload" => o.apply.arena_upload = true,
                shell if SHELL_SABOTAGES.contains(&shell) => {}
                other => {
                    if let Some(s) = Sabotage::parse(other)? {
                        o.exec.sabotage = Some(s);
                    }
                }
            }
        }
    }
    Ok(o)
}
