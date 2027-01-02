//! Session metadata and stretch sizing.

use super::*;

// ------------------------------------------------------------------------------------- session

/// the visible size a `canvas_items` root presents
/// `logical` in a `window`-sized window -- Godot 4.5.1's aspect rule
/// (`Window::_update_viewport_size`, scene/main/window.cpp:1190-1250) in its own float32
/// arithmetic, floored. Only `keep_width`, `keep_height` and `expand` widen or heighten the visible
/// rect past the logical size, and only when the window's aspect differs (`Math::is_equal_approx`);
/// every other case is the logical size itself (the capture's `stretch_visible_size`).
pub fn stretch_visible_size(stretch: &Stretch, logical: [i64; 2], window: [i64; 2]) -> [f64; 2] {
    let out = [logical[0] as f64, logical[1] as f64];
    let widens = matches!(stretch.aspect, "keep_width" | "keep_height" | "expand");
    if stretch.mode != "canvas_items"
        || !widens
        || logical[0] <= 0
        || logical[1] <= 0
        || window[0] <= 0
        || window[1] <= 0
    {
        return out;
    }
    let (dw, dh) = (logical[0] as f32, logical[1] as f32);
    let viewport_aspect = dw / dh;
    let video_aspect = window[0] as f32 / window[1] as f32;
    let tolerance = (0.00001_f32 * viewport_aspect.abs()).max(0.00001);
    if viewport_aspect == video_aspect || (viewport_aspect - video_aspect).abs() < tolerance {
        return out;
    }
    if viewport_aspect < video_aspect {
        if matches!(stretch.aspect, "keep_height" | "expand") {
            return [(dh * video_aspect).floor() as f64, out[1]];
        }
    } else if matches!(stretch.aspect, "keep_width" | "expand") {
        return [out[0], (dw / video_aspect).floor() as f64];
    }
    out
}

fn check_resources(ck: &mut Ck, v: Value) -> Result<Resources, Error> {
    let err = |ck: &Ck, d: &str| ck.schema(format!("resources {d}"));

    let Some(f) = ck.fields(v, RESOURCES_KEYS) else {
        return Err(err(ck, "has the wrong keys"));
    };
    if ck.string(f.at(0)) != Some(b"sha256") {
        return Err(err(ck, "\"hash\" must be \"sha256\""));
    }
    if !ck.is_string_array(f.at(1)) {
        return Err(err(ck, "\"payloads\" is not an array of strings"));
    }
    if !ck.sorted_strings(ck.arr(f.at(1)).unwrap()) {
        return Err(err(ck, "\"payloads\" is not sorted ascending"));
    }
    let payloads = ck.string_vec(f.at(1));
    let Some(delivery) = ck.one_of_str(f.at(2), DELIVERIES) else {
        return Err(err(ck, "has an invalid delivery"));
    };
    let Some(inline_max_bytes) = ck.int_ge(f.at(3), 0) else {
        return Err(err(
            ck,
            "\"inline_max_bytes\" is not a non-negative integer",
        ));
    };
    let Some(max_payload_bytes) = ck.int_ge(f.at(4), 1) else {
        return Err(err(ck, "\"max_payload_bytes\" is not an integer >= 1"));
    };
    if !ck.is_string_array(f.at(5)) {
        return Err(err(ck, "\"permitted_formats\" is not an array of strings"));
    }
    let Some(fetch) = ck.one_of_str(f.at(6), FETCHES) else {
        return Err(err(ck, "has an invalid fetch"));
    };
    let http_path = if ck.null(f.at(7)) {
        None
    } else if let Some(s) = ck.string(f.at(7)) {
        Some(String::from_utf8_lossy(s).into_owned())
    } else {
        return Err(err(ck, "\"http_path\" is neither null nor a string"));
    };
    if (fetch == "http") != http_path.is_some() {
        return Err(err(
            ck,
            "\"http_path\" must be non-null exactly for fetch \"http\"",
        ));
    }
    let Some(auth) = ck.one_of_str(f.at(8), AUTHS) else {
        return Err(err(ck, "has an invalid auth"));
    };
    let decode = match ck.one_of_str(f.at(9), TEXTURE_DECODES) {
        Some(d) => Some(d),
        None => return Err(err(ck, "\"decode\" must be \"off\" or \"engine\"")),
    };
    let texture_delivery = {
        let Some(d) = ck.fields(f.at(10), TEXTURE_DELIVERY_KEYS) else {
            return Err(err(ck, "\"texture_delivery\" has the wrong keys"));
        };
        let Some(mode) = ck.one_of_str(d.at(0), DELIVERY_MODES) else {
            return Err(err(
                ck,
                "\"texture_delivery.mode\" must be \"rgba\", \"passthrough\", \"basis-uastc\" or \"basis-etc1s\", or \"astc\"",
            ));
        };
        let encoder = if ck.null(d.at(1)) {
            None
        } else if let Some(e) = ck
            .string(d.at(1))
            .filter(|e| is_params_prefix(e))
            .map(|e| String::from_utf8_lossy(e).into_owned())
        {
            Some(e)
        } else {
            return Err(err(
                ck,
                "\"texture_delivery.encoder\" is neither null nor a params_id prefix",
            ));
        };
        if mode == "astc" && encoder.as_deref() != Some("astcenc-5.3.0") {
            return Err(err(ck, "astc delivery requires encoder astcenc-5.3.0"));
        }
        Some(TextureDelivery { mode, encoder })
    };
    // render-stream.md "Session record" (self-coded `mesh-dynamic-policy`, decision 8).
    let mesh_dynamic = {
        let md = (|| {
            let d = ck.fields(f.at(11), MESH_DYNAMIC_KEYS)?;
            Some(MeshDynamic {
                mode: ck.one_of_str(d.at(0), MESH_DYNAMIC_MODES)?,
                frames: ck.int(d.at(1)).filter(|n| (1..=60).contains(n))?,
                max_bytes: ck.int_ge(d.at(2), 0)?,
            })
        })();
        let Some(md) = md else {
            return Err(ck.err(
                "mesh-dynamic-policy",
                "resources.mesh_dynamic must be exactly {mode: \"auto\"|\"off\"|\"all\", frames: an integer 1..60, max_bytes: an integer >= 0}",
            ));
        };
        Some(md)
    };
    let expected = if inline_max_bytes == 0 {
        "out-of-band"
    } else if inline_max_bytes >= max_payload_bytes {
        "inline"
    } else {
        "mixed"
    };
    if delivery != expected {
        return Err(err(
            ck,
            &format!("\"delivery\" is \"{delivery}\", expected \"{expected}\" from inline_max_bytes/max_payload_bytes"),
        ));
    }
    if (delivery == "inline") != (fetch == "none") {
        return Err(err(
            ck,
            "\"fetch\" must be \"none\" exactly when delivery is \"inline\"",
        ));
    }
    Ok(Resources {
        payload: None,
        payloads,
        delivery,
        inline_max_bytes,
        max_payload_bytes,
        permitted_formats: ck.string_vec(f.at(5)),
        fetch,
        http_path,
        auth,
        decode,
        texture_delivery,
        mesh_dynamic,
    })
}

/// `^[a-z0-9][a-z0-9._-]*$`: a params_id prefix such as `basisu-1.60`.
fn is_params_prefix(s: &[u8]) -> bool {
    !s.is_empty()
        && (s[0].is_ascii_lowercase() || s[0].is_ascii_digit())
        && s.iter().all(|&b| {
            b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'.' || b == b'_' || b == b'-'
        })
}

fn string_vec_checked(ck: &Ck, v: Value) -> Option<Vec<String>> {
    ck.is_string_array(v).then(|| ck.string_vec(v))
}

pub(super) fn lossy(ck: &Ck, v: Value) -> String {
    String::from_utf8_lossy(ck.string(v).unwrap_or(b"")).into_owned()
}

/// `checkSessionSchema`, lifting the meta into a [`Session`] (blocks zeroed; the caller fills them).
pub(super) fn check_session(ck: &mut Ck, meta: Value, blocks: &mut Vec<BlockDesc>) -> Result<Session, Error> {
    let skip_declared = ck.has_key(meta, "unknown_item_policy");
    let base = SESSION_KEYS;
    let mut keys: Vec<&str> = base.to_vec();
    if skip_declared {
        let at = keys.iter().position(|&k| k == "sabotage").unwrap() + 1;
        keys.insert(at, "unknown_item_policy");
    }
    {
        // render-stream.md "Session record": "adoption" is always present, right after
        // "unknown_item_policy" (or after "sabotage" when that key is absent).
        let after = if skip_declared {
            "unknown_item_policy"
        } else {
            "sabotage"
        };
        let at = keys.iter().position(|&k| k == after).unwrap() + 1;
        keys.insert(at, "adoption");
    }
    {
        // render-stream.md "Session record": the last key before "blocks", after
        // "adoption"; always present.
        let at = keys.iter().position(|&k| k == "blocks").unwrap();
        keys.insert(at, "viewports");
    }
    let client_tweens = ck.has_key(meta, "client_tweens");
    if client_tweens {
        let i = keys.iter().position(|&k| k == "blocks").unwrap();
        keys.insert(i, "client_tweens");
    }
    let input_echo = ck.has_key(meta, "input_echo");
    if input_echo {
        let i = keys.iter().position(|&k| k == "blocks").unwrap();
        keys.insert(i, "input_echo");
    }
    let canvas2d = ck.has_key(meta, "canvas2d");
    if canvas2d {
        let i = keys.iter().position(|&k| k == "blocks").unwrap();
        keys.insert(i, "canvas2d");
    }
    let rigid3d = ck.has_key(meta, "rigid3d");
    if rigid3d {
        let i = keys.iter().position(|&k| k == "blocks").unwrap();
        keys.insert(i, "rigid3d");
    }
    // Without `rigid3d` it is an unknown key.
    let missing_resources = rigid3d && ck.has_key(meta, "missing_resources");
    if missing_resources {
        let i = keys.iter().position(|&k| k == "blocks").unwrap();
        keys.insert(i, "missing_resources");
    }
    let loading_previews = ck.has_key(meta, "loading_previews");
    if loading_previews {
        let i = keys.iter().position(|&k| k == "blocks").unwrap();
        keys.insert(i, "loading_previews");
    }
    let client_flipbooks = ck.has_key(meta, "client_flipbooks");
    if client_flipbooks {
        let i = keys.iter().position(|&k| k == "blocks").unwrap();
        keys.insert(i, "client_flipbooks");
    }
    let Some(f) = ck.fields(meta, &keys) else {
        return Err(ck.schema("session has the wrong top-level keys or order"));
    };
    let at = |name: &str| f.at(keys.iter().position(|&k| k == name).unwrap());
    if skip_declared && ck.string(at("unknown_item_policy")) != Some(b"skip") {
        return Err(ck.schema("\"unknown_item_policy\" must be \"skip\" when present"));
    }
    if client_tweens && ck.boolean(at("client_tweens")) != Some(true) {
        return Err(ck.schema("client_tweens must be true"));
    }
    if input_echo && ck.boolean(at("input_echo")) != Some(true) {
        return Err(ck.schema("input_echo must be true"));
    }
    let rigid3d_version = if rigid3d { ck.int(at("rigid3d")) } else { None };
    let rigid3d_version = rigid3d_version.and_then(|v| u32::try_from(v).ok()).unwrap_or(0);
    let rigid3d_scene = rigid3d_version == crate::rigid3d::SCENE_VERSION;
    // Versions 3 and 4 name meshes and textures.
    let rigid3d_browser = rigid3d_scene || rigid3d_version == crate::rigid3d::BROWSER_VERSION;
    let rigid3d_missing = if missing_resources {
        ck.string(at("missing_resources"))
            .and_then(crate::rigid3d::MissingResources::parse)
    } else {
        None
    };
    if rigid3d
        && ((rigid3d_version != crate::rigid3d::VERSION && !rigid3d_browser)
            || missing_resources != rigid3d_browser
            || rigid3d_missing.is_some() != rigid3d_browser
            || client_tweens
            || input_echo
            || canvas2d
            || loading_previews
            || client_flipbooks)
    {
        return Err(ck.err("rigid3d-grant", "invalid or incompatible rigid3d grant"));
    }
    let canvas2d = if canvas2d {
        let grant = (|| {
            let g = ck.fields(at("canvas2d"), CANVAS2D_KEYS)?;
            let version = ck.int(g.at(0)).filter(|n| matches!(n, 1 | 2 | 3))? as u8;
            let mipmap_blend = enum_of(ck, g.at(1), MipmapBlend::ALL, MipmapBlend::as_str)?;
            let anisotropy = ck.int(g.at(2)).filter(|n| [1, 2, 4, 8, 16].contains(n))? as u8;
            let bias = ck.doc.as_num(g.at(3))?;
            let mipmap_bias = bias as f32;
            (mipmap_bias.is_finite() && f64::from(mipmap_bias) == bias).then_some(Canvas2dGrant {
                version,
                mipmap_blend,
                anisotropy,
                mipmap_bias,
            })
        })();
        Some(grant.ok_or_else(|| ck.schema("invalid canvas2d grant"))?)
    } else {
        None
    };
    let loading_previews = if loading_previews {
        let f = ck.fields(at("loading_previews"), &["page", "region"])
            .ok_or_else(|| ck.schema("loading_previews requires page, region in order"))?;
        let page = ck.int(f.at(0)).filter(|n| [16,32,64].contains(n))
            .ok_or_else(|| ck.schema("invalid loading_previews page"))? as u32;
        let region = ck.int(f.at(1)).filter(|n| [0,16,32].contains(n))
            .ok_or_else(|| ck.schema("invalid loading_previews region"))? as u32;
        Some(PreviewGrant { page, region })
    } else { None };
    if client_flipbooks && ck.boolean(at("client_flipbooks")) != Some(true) {
        return Err(ck.schema("client_flipbooks must be true"));
    }
    if ck.string(at("protocol")) != Some(wire::PROTOCOL.as_bytes()) {
        return Err(ck.schema(format!("unknown protocol {}", lossy(ck, at("protocol")))));
    }
    let Some(session_id) = ck.string(at("session_id")) else {
        return Err(ck.schema("\"session_id\" is not a string"));
    };
    let session_id = String::from_utf8_lossy(session_id).into_owned();

    let stream = (|| {
        let s = ck.fields(at("stream"), STREAM_KEYS)?;
        let stream_id = ck.string(s.at(0))?;
        let connection = if ck.null(s.at(1)) {
            None
        } else {
            Some(ck.int_ge(s.at(1), 1)?)
        };
        let transport = ck.one_of_str(s.at(2), &["file", "websocket"])?;
        let encoding = Encoding::parse(std::str::from_utf8(ck.string(s.at(3))?).ok()?)?;
        Some(StreamInfo {
            stream_id: String::from_utf8_lossy(stream_id).into_owned(),
            connection,
            transport,
            encoding,
        })
    })();
    let Some(stream) = stream else {
        return Err(ck.schema("\"stream\" has the wrong keys or an invalid field"));
    };

    let engine = (|| {
        let e = ck.fields(at("engine"), ENGINE_KEYS)?;
        let s = |i: usize| {
            ck.string(e.at(i))
                .map(|b| String::from_utf8_lossy(b).into_owned())
        };
        Some(Engine {
            version_string: s(0)?,
            sha256: s(1)?,
            display_server: s(2)?,
            rendering_driver: s(3)?,
            rendering_method: s(4)?,
        })
    })();
    let Some(engine) = engine else {
        return Err(ck.schema("\"engine\" has the wrong keys or a non-string field"));
    };

    let capture = (|| {
        let c = ck.fields(at("capture"), CAPTURE_KEYS)?;
        let calibrator_version = ck.int(c.at(0))?;
        if !ck.is_string_array(c.at(1)) || !ck.is_string_array(c.at(2)) {
            return None;
        }
        Some(Capture {
            calibrator_version,
            hooks_planned: ck.string_vec(c.at(1)),
            hooks_omitted: ck.string_vec(c.at(2)),
        })
    })();
    let Some(capture) = capture else {
        return Err(ck.schema("\"capture\" has the wrong keys or an invalid field"));
    };

    let vkeys = VIEWPORT_KEYS;
    let Some(vp) = ck.fields(at("viewport"), vkeys) else {
        return Err(ck.schema("\"viewport\" has the wrong keys"));
    };
    let vat = |name: &str| vp.at(vkeys.iter().position(|&k| k == name).unwrap());
    let policies: &[&'static str] = &["observe", "enforce-min-size", "presentation"];
    let fields = (|| {
        Some((
            ck.int(vat("canvas_cull_mask"))?,
            ck.int(vat("root_canvas"))?,
            ck.int_pair(vat("logical_size"))?,
            ck.int_pair(vat("host_window_size"))?,
            ck.one_of_str(vat("stretch_applied_by"), &["receiver"])?,
            ck.one_of_str(vat("root_size_policy"), policies)?,
            ck.one_of_str(
                vat("host_size_status"),
                &["match", "degenerate-visible", "degenerate-window"],
            )?,
        ))
    })();
    let Some((
        canvas_cull_mask,
        root_canvas,
        logical_size,
        host_window_size,
        _,
        root_size_policy,
        host_size_status,
    )) = fields
    else {
        return Err(ck.schema("\"viewport\" has an invalid field"));
    };
    let Some(presentation_size) = ck.int_pair(vat("presentation_size")) else {
        return Err(ck.schema("\"viewport.presentation_size\" is not a pair of integers"));
    };
    let font_oversampling = match ck.doc.as_num(vat("font_oversampling")) {
        Some(x) if x > 0.0 => x,
        _ => {
            return Err(ck.err(
                "viewport-entry",
                "\"font_oversampling\" is not a positive number",
            ));
        }
    };
    let snap = (|| {
        let s = ck.fields(vat("snap_2d"), SNAP_2D_KEYS)?;
        Some((ck.boolean(s.at(0))?, ck.boolean(s.at(1))?))
    })();
    let Some(snap_2d) = snap else {
        return Err(ck.schema("\"viewport.snap_2d\" has the wrong keys or an invalid field"));
    };
    let stretch = (|| {
        let s = ck.fields(vat("stretch"), STRETCH_KEYS)?;
        Some(Stretch {
            mode: ck.one_of_str(s.at(0), &["disabled", "canvas_items", "viewport"])?,
            aspect: ck.one_of_str(
                s.at(1),
                &["ignore", "keep", "keep_width", "keep_height", "expand"],
            )?,
            scale_mode: ck.one_of_str(s.at(2), &["fractional", "integer"])?,
        })
    })();
    let Some(stretch) = stretch else {
        return Err(ck.schema("\"viewport.stretch\" has the wrong keys or an invalid field"));
    };
    // Before the general size rule, which would answer a rigid3d size with `viewport-entry`.
    // Version 4 takes any window.
    if rigid3d && !rigid3d_scene {
        for (name, value) in [
            ("presentation_size", presentation_size),
            ("logical_size", logical_size),
            ("host_window_size", host_window_size),
        ] {
            if value != crate::rigid3d::SIZE {
                return Err(ck.err(
                    "rigid3d-grant",
                    format!("rigid3d requires viewport.{name} of 640 × 360"),
                ));
            }
        }
        if stretch.mode != "disabled" {
            return Err(ck.err(
                "rigid3d-grant",
                "rigid3d requires viewport.stretch.mode \"disabled\"",
            ));
        }
    }
    if root_size_policy != "presentation" {
        if presentation_size != logical_size {
            return Err(ck.err(
                "viewport-entry",
                "\"presentation_size\" differs from \"logical_size\" without root_size_policy \"presentation\"",
            ));
        }
    } else if stretch.mode == "disabled" && presentation_size != logical_size {
        return Err(ck.err(
            "viewport-entry",
            "\"presentation_size\" differs from \"logical_size\" under stretch \"disabled\"",
        ));
    }

    let resources = check_resources(ck, at("resources"))?;

    let shader_policy = {
        let m = (|| {
            let m = ck.fields(at("materials"), MATERIALS_KEYS)?;
            ck.one_of_str(m.at(0), SHADER_POLICIES)
        })();
        let Some(m) = m else {
            return Err(ck.schema("\"materials\" has the wrong keys or an invalid field"));
        };
        Some(m)
    };

    let fkeys = FEATURES_KEYS;
    let features = (|| {
        let f = ck.fields(at("features"), fkeys)?;
        let fat = |name: &str| f.at(fkeys.iter().position(|&k| k == name).unwrap());
        let ops = string_vec_checked(ck, fat("ops"))?;
        let item_state = string_vec_checked(ck, fat("item_state"))?;
        let canvas_state = Some(string_vec_checked(ck, fat("canvas_state"))?);
        let resources = string_vec_checked(ck, fat("resources"))?;
        let ur = ck.arr(fat("unsupported_resources"))?;
        let mut unsupported_resources = Vec::new();
        let mut last: Option<&[u8]> = None;
        for &e in ur {
            let ef = ck.fields(e, &["resource", "reason"])?;
            let resource = ck.string(ef.at(0))?;
            let reason = ck.one_of_str(ef.at(1), UNSUPPORTED_RESOURCE_REASONS)?;
            if let Some(l) = last {
                if js_cmp(l, resource) != Ordering::Less {
                    return None;
                }
            }
            last = Some(resource);
            unsupported_resources.push((String::from_utf8_lossy(resource).into_owned(), reason));
        }
        let observed_unsupported_ops = string_vec_checked(ck, fat("observed_unsupported_ops"))?;
        let unobserved = string_vec_checked(ck, fat("unobserved"))?;
        let publication = String::from_utf8_lossy(ck.string(fat("publication"))?).into_owned();
        Some(Features {
            ops,
            item_state,
            canvas_state,
            resources,
            unsupported_resources,
            observed_unsupported_ops,
            unobserved,
            publication,
        })
    })();
    let Some(features) = features else {
        return Err(ck.schema("\"features\" has the wrong keys or an invalid field"));
    };

    let publication = {
        let p = (|| {
            let keys = PUBLICATION_KEYS;
            let p = ck.fields(at("publication"), keys)?;
            let mode = ck.one_of_str(p.at(0), &["every-frame", "rate"])?;
            let target_fps = if ck.null(p.at(1)) {
                None
            } else {
                Some(ck.int_ge(p.at(1), 1)?)
            };
            // The wide shape check (an integer at all) is meta-schema; the 1..2 rule below is
            // publication-entry.
            let credit_window = Some(ck.int_ge(p.at(2), 0)?);
            Some(Publication {
                mode,
                target_fps,
                credit_window,
            })
        })();
        let Some(p) = p else {
            return Err(ck.schema("\"publication\" has the wrong keys or an invalid field"));
        };
        if (p.mode == "every-frame") != p.target_fps.is_none() {
            return Err(ck.err(
                "publication-entry",
                "\"every-frame\" must carry target_fps null, and \"rate\" must carry a non-null target_fps",
            ));
        }
        if p.mode == "rate" && p.target_fps.unwrap() > 240 {
            return Err(ck.err(
                "publication-entry",
                "\"rate\"'s target_fps must be in 1..240",
            ));
        }
        if let Some(w) = p.credit_window {
            let max_window = 8;
            if !(1..=max_window).contains(&w) {
                return Err(ck.err(
                    "publication-entry",
                    format!("publication.credit_window must be in 1..{max_window}"),
                ));
            }
            if w != 1 && stream.transport == "file" {
                return Err(ck.err(
                    "publication-entry",
                    "a \"file\" stream must declare publication.credit_window 1",
                ));
            }
        }
        if p.mode == "rate" && stream.transport == "file" {
            return Err(ck.err(
                "publication-entry",
                "a \"file\" stream must not declare publication \"rate\"",
            ));
        }
        Some(p)
    };

    if rigid3d
        && (stream.transport != "websocket"
            || stream.connection.is_none()
            || publication.as_ref().and_then(|p| p.credit_window) != Some(1))
    {
        return Err(ck.err("rigid3d-grant", "rigid3d requires a live stream with credit window 1"));
    }
    // Named meshes and textures must be fetched over HTTP.
    if rigid3d_browser {
        if resources.inline_max_bytes != 0
            || resources.fetch != "http"
            || resources.auth != "bearer"
        {
            return Err(ck.err(
                "rigid3d-grant",
                format!("rigid3d {rigid3d_version} requires HTTP resources with inline_max_bytes 0 and bearer auth"),
            ));
        }
        let payloads = if rigid3d_scene {
            crate::rigid3d::scene::PAYLOADS
        } else {
            crate::rigid3d::materials::PAYLOADS
        };
        if resources.payloads != payloads {
            return Err(ck.err(
                "rigid3d-grant",
                format!("rigid3d {rigid3d_version} requires exactly its four resources.payloads"),
            ));
        }
    }

    let sab_v = at("sabotage");
    let mut sabotage = None;
    if !ck.null(sab_v) {
        let s = (|| {
            let s = ck.fields(sab_v, SABOTAGE_KEYS)?;
            let kind = ck.one_of_str(s.at(0), SABOTAGE_KINDS)?;
            let frame = ck.int_ge(s.at(1), 1)?;
            let op = if ck.null(s.at(2)) {
                None
            } else {
                Some(String::from_utf8_lossy(ck.string(s.at(2))?).into_owned())
            };
            Some(Sabotage { kind, frame, op })
        })();
        let Some(s) = s else {
            return Err(ck.schema("\"sabotage\" is neither null nor a valid sabotage object"));
        };
        if (s.kind == "omit-op") != s.op.is_some() {
            return Err(ck.schema("\"sabotage.op\" must be non-null exactly for kind \"omit-op\""));
        }

        sabotage = Some(s);
    }

    let mut adoption = None;
    {
        // render-stream.md "Session record": null, or {"mode":"arm","frame":<int >= 1>}.
        let av = at("adoption");
        if !ck.null(av) {
            let a = (|| {
                let a = ck.fields(av, ADOPTION_KEYS)?;
                if ck.string(a.at(0)) != Some(b"arm") {
                    return None;
                }
                ck.int(a.at(1))
            })();
            let Some(frame) = a else {
                return Err(ck.err(
                    "adoption-entry",
                    "\"adoption\" is neither null nor {\"mode\":\"arm\",\"frame\":<integer>}",
                ));
            };
            if frame < 1 {
                return Err(ck.err(
                    "adoption-entry",
                    format!("adoption.frame is {frame}, not >= 1"),
                ));
            }
            adoption = Some(Adoption { frame });
        }
    }

    let viewports = {
        let Some(m) = enum_of(
            ck,
            at("viewports"),
            ViewportsMode::ALL,
            ViewportsMode::as_str,
        ) else {
            return Err(ck.schema(format!(
                "\"viewports\" must be \"on\", \"off\" or \"unavailable\", got {}",
                lossy(ck, at("viewports"))
            )));
        };
        Some(m)
    };

    ck.blocks(at("blocks"), SESSION_BLOCK_NAMES, None, blocks)?;
    for (i, &expected) in SESSION_BLOCK_COUNTS.iter().enumerate() {
        if blocks[i].count != expected {
            return Err(ck.schema(format!(
                "session block \"{}\" has count {}, expected {expected}",
                SESSION_BLOCK_NAMES[i], blocks[i].count
            )));
        }
    }

    Ok(Session {
        version: wire::LATEST,
        protocol: wire::PROTOCOL.to_owned(),
        session_id,
        stream,
        engine,
        capture,
        viewport: Viewport {
            canvas_cull_mask,
            root_canvas,
            logical_size,
            stretch,
            root_size_policy,
            presentation_size: Some(presentation_size),
            host_size_status,
            host_window_size,
            font_oversampling: Some(font_oversampling),
            snap_2d: Some(snap_2d),
        },
        resources,
        shader_policy,
        features,
        publication,
        sabotage,
        adoption,
        unknown_item_skip: skip_declared,
        client_tweens,
        input_echo,
        canvas2d,
        rigid3d,
        rigid3d_version,
        rigid3d_missing,
        loading_previews,
        client_flipbooks,
        viewports,
        clear_color: [0.0; 4],
        root_canvas_xform: [0.0; 6],
        host_visible_rect: [0.0; 4],
        host_final_xform: [0.0; 6],
        content_scale_factor: 0.0,
    })
}
