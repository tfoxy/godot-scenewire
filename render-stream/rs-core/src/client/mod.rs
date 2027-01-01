//! Pure client protocol messages shared by native and browser adapters. No transport or clock.
//! Web descriptor resolution will inherit this strict URL subset when it adopts the shared resolver.
use crate::wire::LATEST;
use serde_json::{json, Value};
mod endpoint;
pub use endpoint::ResolveError;

// Godot's JSON parser uses doubles even for integer literals. Keep integer fields normalized
// at this shared boundary, while refusing fractional, negative and out-of-range values.
fn json_integer(value: &Value, max: u64) -> Option<u64> {
    if let Some(n) = value.as_u64() {
        return (n <= max).then_some(n);
    }
    value
        .as_f64()
        .filter(|n| n.is_finite() && *n >= 0. && *n <= max as f64 && n.fract() == 0.)
        .map(|n| n as u64)
}

// Keep the map insertion loop shared instead of expanding it for every message field.
#[inline(never)]
fn object(fields: Vec<(&str, Value)>) -> Value {
    Value::Object(
        fields
            .into_iter()
            .map(|(key, value)| (key.to_owned(), value))
            .collect(),
    )
}

pub struct HelloParams {
    pub facts: Value,
}

impl HelloParams {
    #[cold]
    pub fn encode(&self) -> Result<String, String> {
        let f = &self.facts;
        let version = json_integer(&f["protocol"], u64::from(LATEST)).unwrap_or(0);
        if version != u64::from(LATEST) {
            return Err("render-stream client: protocol must be 24".into());
        }
        let max = 8;
        let window = json_integer(&f["creditWindow"], max).unwrap_or(0);
        if window < 1 || window > max {
            return Err(format!(
                "render-stream client: creditWindow must be in 1..{max}"
            ));
        }
        let integer = |value: &Value, field: &str| -> Result<Value, String> {
            json_integer(value, (1u64 << 53) - 1)
                .map(Value::from)
                .ok_or_else(|| {
                    format!("render-stream client: {field} must be a non-negative safe integer")
                })
        };
        let gpu = f["gpuFormats"].as_str().unwrap_or("none");
        let encodings = f["textureEncodings"].as_str().unwrap_or_else(|| {
            if gpu != "" && gpu != "none" {
                "block,decoded"
            } else {
                "decoded"
            }
        });
        crate::delivery::stated_limit(encodings)
            .map_err(|e| format!("render-stream client: {e}"))?;
        let mut out = object(vec![
            ("type", "hello".into()),
            ("protocol", format!("render-stream/{version}").into()),
            (
                "receiver",
                f.get("receiver")
                    .cloned()
                    .unwrap_or("gsw-render-stream-client".into()),
            ),
            (
                "receiver_kind",
                f.get("receiverKind")
                    .cloned()
                    .unwrap_or("gsw-canvas".into()),
            ),
            (
                "credit_stage",
                f.get("creditStage").cloned().unwrap_or("submitted".into()),
            ),
            ("credit_window", window.into()),
            (
                "inbound_buffer_bytes",
                f.get("inboundBufferBytes")
                    .map(|v| integer(v, "inbound_buffer_bytes"))
                    .transpose()?
                    .unwrap_or(16777216.into()),
            ),
            ("token", f["token"].clone()),
            (
                "manifest_sha256",
                f.get("manifestSha256").cloned().unwrap_or(Value::Null),
            ),
            (
                "presentation_backing_w",
                integer(&f["backing"][0], "presentation_backing_w")?,
            ),
            (
                "presentation_backing_h",
                integer(&f["backing"][1], "presentation_backing_h")?,
            ),
            (
                "presentation_css_w",
                integer(&f["css"][0], "presentation_css_w")?,
            ),
            (
                "presentation_css_h",
                integer(&f["css"][1], "presentation_css_h")?,
            ),
            ("dpr_milli", integer(&f["dprMilli"], "dpr_milli")?),
            ("texture_encodings", encodings.into()),
            ("gpu_formats", gpu.into()),
        ]);
        let coding = f["liveCoding"].as_str().unwrap_or("zstd-base,zstd");
        if !coding.is_empty() {
            out["live_coding"] = coding.into();
        }
        if let Some(m) = f.get("itemMeta").filter(|v| !v.is_null()) {
            out["item_meta"] = object(vec![
                ("fields", m["fields"].clone()),
                ("groups", m["groups"].clone()),
                ("meta_keys", m["meta_keys"].clone()),
            ]);
        }
        if f["clientTweens"] == true {
            out["client_tweens"] = true.into();
        }
        if f["inputEcho"] == true {
            out["input_echo"] = true.into();
        }
        if let Some(version) = f.get("canvas2d") {
            out["canvas2d"] = json_integer(version, 3)
                .filter(|v| *v >= 1)
                .ok_or("render-stream client: canvas2d must be 1, 2 or 3")?
                .into();
        }
        if let Some(version) = f.get("rigid3d") {
            if !cfg!(feature = "rigid3d") {
                return Err("render-stream client: this core was built without rigid3d".into());
            }
            use crate::rigid3d::{BROWSER_VERSION, SIZE, VERSION};
            let version = json_integer(version, u64::from(BROWSER_VERSION))
                .filter(|v| *v >= u64::from(VERSION))
                .ok_or("render-stream client: rigid3d must be 1, 2 or 3")?;
            let browser =
                version == u64::from(BROWSER_VERSION) && out["receiver_kind"] == "gsw-canvas";
            if (out["receiver_kind"] != "native" && !browser)
                || out["credit_stage"] != "submitted"
                || window != 1
                || out["presentation_backing_w"] != SIZE[0]
                || out["presentation_backing_h"] != SIZE[1]
                || out["presentation_css_w"] != SIZE[0]
                || out["presentation_css_h"] != SIZE[1]
                || out["dpr_milli"] != 1000
                || encodings != "decoded"
                || gpu != "none"
                || !coding.is_empty()
                || out.get("item_meta").is_some()
                || out.get("client_tweens").is_some()
                || out.get("input_echo").is_some()
                || out.get("canvas2d").is_some()
                || f.get("loadingPreviews").is_some()
                || f["clientFlipbooks"] == true
            {
                return Err("render-stream client: incompatible rigid3d hello profile".into());
            }
            out["rigid3d"] = version.into();
        }
        if let Some(request) = f.get("loadingPreviews") {
            let keys: Vec<_> = request.as_object().map(|m| m.keys().map(String::as_str).collect()).unwrap_or_default();
            if keys != ["page", "region"]
                || ![Some(16), Some(32), Some(64)].contains(&request["page"].as_u64())
                || ![Some(0), Some(16), Some(32)].contains(&request["region"].as_u64()) {
                return Err("render-stream client: loadingPreviews needs page/region sizes".into());
            }
            out["loading_previews"] = request.clone();
        }
        if f["clientFlipbooks"] == true {
            out["client_flipbooks"] = true.into();
        }
        Ok(out.to_string())
    }
}

#[cold]
pub fn subprotocol(version: u64) -> Result<String, String> {
    if version != u64::from(LATEST) {
        return Err("render-stream client: protocol must be 24".into());
    }
    Ok(format!("render-stream.{version}"))
}

/// Descriptor validation distinguishes schema failures from strict URL refusal codes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum EndpointError {
    Schema(String),
    Resolution {
        field: &'static str,
        code: ResolveError,
    },
}

impl std::fmt::Display for EndpointError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Schema(why) => write!(f, "render-stream endpoint: {why}"),
            Self::Resolution { field, code } => {
                write!(f, "render-stream endpoint: {field}: {}", code.code())
            }
        }
    }
}
impl std::error::Error for EndpointError {}

#[cold]
fn endpoint_error(why: &str) -> EndpointError {
    EndpointError::Schema(why.into())
}
#[cold]
fn resolution_error(field: &'static str) -> impl FnOnce(ResolveError) -> EndpointError {
    move |code| EndpointError::Resolution { field, code }
}
#[cold]
fn hex64(v: &Value) -> bool {
    v.as_str().is_some_and(|s| {
        s.len() == 64
            && s.bytes()
                .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
    })
}

/// Validate descriptor fields and resolve the strict, machine-generated URL subset.
#[cold]
pub fn resolve_descriptor(value: &Value, origin: &str) -> Result<Value, EndpointError> {
    let fail = endpoint_error;
    let e = value.as_object().ok_or_else(|| fail("not an object"))?;
    for k in e.keys() {
        if ![
            "url",
            "resourceBase",
            "token",
            "protocol",
            "presentation",
            "webTransport",
            "inputEcho",
            "canvas2d",
        ]
        .contains(&k.as_str())
        {
            return Err(fail(&format!("unknown key {}", json!(k))));
        }
    }
    let url = e
        .get("url")
        .and_then(Value::as_str)
        .filter(|s| !s.trim().is_empty())
        .ok_or_else(|| fail("url must be a non-empty string"))?;
    let resource = e
        .get("resourceBase")
        .and_then(Value::as_str)
        .ok_or_else(|| fail("resourceBase must be a string"))?;
    if resource.ends_with('/') {
        return Err(fail("resourceBase must not end with a slash"));
    }
    if !e.get("token").is_some_and(|v| v.is_null() || hex64(v)) {
        return Err(fail("token must be 64 lowercase hex or null"));
    }
    let version = json_integer(&value["protocol"], u64::from(LATEST)).unwrap_or(0);
    if version != u64::from(LATEST) {
        return Err(fail(&format!(
            "protocol must be 24 (got {})",
            e.get("protocol")
                .map_or("undefined".into(), Value::to_string)
        )));
    }
    if let Some(p) = e.get("presentation") {
        if !p.as_array().is_some_and(|a| {
            a.len() == 2
                && a.iter()
                    .all(|n| json_integer(n, 16384).is_some_and(|n| n > 0))
        }) {
            return Err(fail(
                "presentation must be [width, height], integers in 1..16384",
            ));
        }
    }
    if let Some(w) = e.get("webTransport") {
        let wo = w
            .as_object()
            .ok_or_else(|| fail("webTransport must be an object"))?;
        for k in wo.keys() {
            if !["url", "certificateHashes"].contains(&k.as_str()) {
                return Err(fail(&format!("unknown webTransport key {}", json!(k))));
            }
        }
        let u = wo
            .get("url")
            .and_then(Value::as_str)
            .ok_or_else(|| fail("webTransport.url must be a string"))?;
        if !u
            .get(..8)
            .is_some_and(|s| s.eq_ignore_ascii_case("https://"))
        {
            return Err(fail(
                "webTransport.url must be an absolute https URL with a host",
            ));
        }
        endpoint::web_transport(u).map_err(resolution_error("webTransport.url"))?;
        if let Some(h) = wo.get("certificateHashes") {
            if !h
                .as_array()
                .is_some_and(|h| (1..=4).contains(&h.len()) && h.iter().all(hex64))
            {
                return Err(fail("webTransport.certificateHashes must be 1..4 SHA-256 digests, 64 lowercase hex each"));
            }
        }
    }
    if e.get("inputEcho").is_some_and(|v| !v.is_boolean()) {
        return Err(fail("inputEcho must be a boolean"));
    }
    let canvas2d = e
        .get("canvas2d")
        .map(|v| {
            json_integer(v, 3).filter(|v| *v >= 1).ok_or_else(|| fail("canvas2d must be 1, 2 or 3"))
        })
        .transpose()?;
    let base = endpoint::origin(origin).map_err(resolution_error("origin"))?;
    let ws = endpoint::socket(url, &base).map_err(resolution_error("url"))?;
    let http = endpoint::resource(resource, &base).map_err(resolution_error("resourceBase"))?;
    let mut out = object(vec![
        ("url", ws.into()),
        ("resourceBase", http.into()),
        ("token", value["token"].clone()),
        ("protocol", version.into()),
    ]);
    if let Some(p) = e.get("presentation") {
        out["presentation"] = json!([
            json_integer(&p[0], 16384).unwrap(),
            json_integer(&p[1], 16384).unwrap()
        ]);
    }
    if let Some(w) = e.get("webTransport") {
        out["webTransport"] = w.clone();
    }
    if let Some(input_echo) = e.get("inputEcho") {
        out["inputEcho"] = input_echo.clone();
    }
    if let Some(version) = canvas2d {
        out["canvas2d"] = version.into();
    }
    Ok(out)
}

#[cold]
pub fn parse_host_error(text: &str) -> Value {
    if let Ok(Value::Object(m)) = serde_json::from_slice::<Value>(text.as_bytes()) {
        if m.len() == 3
            && m.get("type") == Some(&json!("error"))
            && m.get("reason").is_some_and(Value::is_string)
            && m.get("detail").is_some_and(Value::is_string)
        {
            return object(vec![
                ("ok", true.into()),
                ("reason", m["reason"].clone()),
                ("detail", m["detail"].clone()),
            ]);
        }
    }
    object(vec![
        ("ok", false.into()),
        ("reason", "".into()),
        ("detail", text.into()),
    ])
}

// JSON.stringify's number spelling (including -0 and positive scientific exponents).
fn js_number(v: &Value) -> String {
    let mut number = crate::json::NumBuf::new();
    number.js(v.as_f64().unwrap_or(f64::NAN));
    String::from_utf8(number.as_bytes().to_vec()).unwrap()
}

pub fn encode_ack(v: &Value) -> Result<String, String> {
    let stage = v["stage"].as_str().unwrap_or("");
    if !["received", "applied", "submitted"].contains(&stage) {
        return Err("render-stream client: invalid ack stage".into());
    }
    let id = v["stream_id"]
        .as_str()
        .ok_or("render-stream client: invalid stream_id")?;
    Ok(format!(
        "{{\"type\":\"ack\",\"stream_id\":{},\"seq\":{},\"stage\":{},\"t_us\":{}}}",
        json!(id),
        js_number(&v["seq"]),
        json!(stage),
        js_number(&v["t_us"])
    ))
}

/// The host-fed HIT1 table; null/non-Control/IGNORE rows never stop GUI picking.
pub fn hit_filter(table: &crate::item_meta::ItemMetaTable, id: u32) -> Option<u8> {
    if !table
        .grant
        .as_ref()?
        .fields
        .iter()
        .any(|f| f == "mouse_filter")
        || !table.rows.contains_key(&id)
    {
        return None;
    }
    Some(match table.mouse_filter(id).map(|v| v & 3) {
        Some(0 | 1) => crate::apply::overrides::HIT_INPUT,
        _ => crate::apply::overrides::HIT_IGNORE,
    })
}

/// JSON boundary common to the C ABI and wasm exports. Errors contain no descriptor/token values.
pub fn call(operation: &str, input: &str) -> Result<String, String> {
    if operation == "parse_host_error" {
        return Ok(parse_host_error(input).to_string());
    }
    let v: Value = serde_json::from_slice(input.as_bytes())
        .map_err(|_| "render-stream client: invalid JSON".to_owned())?;
    match operation {
        "client_hello" => HelloParams { facts: v }.encode(),
        "subprotocol" => subprotocol(v.as_u64().unwrap_or(0)),
        "resolve_descriptor" => {
            resolve_descriptor(&v["descriptor"], v["origin"].as_str().unwrap_or(""))
                .map(|v| v.to_string())
                .map_err(|e| e.to_string())
        }
        "encode_ack" => encode_ack(&v),
        _ => Err("render-stream client: unknown operation".into()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn session_applies_before_opacity_delivery() {
        use crate::{
            apply::{geom, payloads::PayloadStore, Applier, Viewport},
            validate::{Accepted, Options, Validator},
            wire,
        };
        use gsw_canvas_draw_list::Format;
        let data = include_bytes!("../../../protocol/golden-24/block-opacity.rs24");
        let spans = wire::split_records(data, 24).unwrap();
        let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
        let mut a = Applier::new(Viewport {
            width: 640, height: 360, clear: [0.; 4], global_xform: geom::IDENTITY,
            cull_mask: u32::MAX, format: Format::Rgba8,
        });
        let mut transactions = 0;
        for span in &spans[1..] {
            if v.accept(span.bytes(data), span.offset).unwrap() == Accepted::Transaction {
                a.apply(v.state(), v.delta(), &PayloadStore::default());
                assert!(v.state().textures.values().all(|texture| texture.variants.is_empty()));
                transactions += 1;
                break;
            }
        }
        assert_eq!(transactions, 1);
    }

    #[test]
    fn hello_integral_floats_encode_as_integers() {
        let facts = json!({
            "protocol": f64::from(LATEST),
            "creditWindow": 2.0,
            "inboundBufferBytes": 8388608.0,
            "token": null,
            "backing": [640.0, 360.0],
            "css": [320.0, 180.0],
            "dprMilli": 2000.0,
        });
        let out: Value =
            serde_json::from_str(&HelloParams { facts }.encode().unwrap()).unwrap();
        for (key, expected) in [
            ("credit_window", 2),
            ("inbound_buffer_bytes", 8388608),
            ("presentation_backing_w", 640),
            ("presentation_backing_h", 360),
            ("presentation_css_w", 320),
            ("presentation_css_h", 180),
            ("dpr_milli", 2000),
        ] {
            assert_eq!(out[key].as_u64(), Some(expected), "{key}");
        }
    }

    #[test]
    fn hello_24_carries_native_texture_capabilities() {
        for (gpu_formats, texture_encodings) in [
            ("s3tc,bptc,rgtc,etc2,astc", "block,uastc,decoded"),
            ("etc2,astc", "block,uastc,decoded"),
            ("etc2,astc", "block,astc,uastc,decoded"),
            ("etc2,astc", "block,astc,astcmax4096,uastc,decoded"),
            ("none", "decoded"),
            ("none", "uastc,decoded"),
            ("s3tc,bptc,rgtc,etc2,astc", "uastc,block,decoded"),
        ] {
            let facts = json!({
                "protocol": 24,
                "creditWindow": 2,
                "token": null,
                "backing": [640, 360],
                "css": [640, 360],
                "dprMilli": 1000,
                "receiverKind": "native",
                "gpuFormats": gpu_formats,
                "textureEncodings": texture_encodings,
            });
            let out: Value =
                serde_json::from_str(&HelloParams { facts }.encode().unwrap()).unwrap();
            assert_eq!(out["protocol"], "render-stream/24");
            assert_eq!(out["gpu_formats"], gpu_formats);
            assert_eq!(out["texture_encodings"], texture_encodings, "{gpu_formats}");
        }
        for limit in ["-5", "0", "0.5", "1000000000", "", "04096"] {
            let facts = json!({
                "protocol": 24, "creditWindow": 2, "token": null, "backing": [640, 360],
                "css": [640, 360], "dprMilli": 1000, "receiverKind": "native",
                "gpuFormats": "etc2,astc",
                "textureEncodings": format!("block,astc,astcmax{limit},decoded"),
            });
            let error = HelloParams { facts }.encode().unwrap_err();
            assert!(error.contains("limit"), "{limit}: {error}");
        }
    }

    #[test]
    fn hello_flipbooks_is_last_when_enabled() {
        let mut params = HelloParams {
            facts: json!({
                "protocol": 24,
                "creditWindow": 2,
                "token": null,
                "backing": [640, 360],
                "css": [320, 180],
                "dprMilli": 2000,
                "loadingPreviews": {"page": 32, "region": 16},
                "clientFlipbooks": true,
            }),
        };
        let requested = params.encode().unwrap();
        assert!(requested.ends_with(
            r#","loading_previews":{"page":32,"region":16},"client_flipbooks":true}"#
        ));
        params.facts["clientFlipbooks"] = false.into();
        let without_flipbooks = params.encode().unwrap();
        assert!(without_flipbooks.ends_with(r#","loading_previews":{"page":32,"region":16}}"#));
    }

    #[test]
    fn hello_integer_fields_reject_fractional_and_non_numeric_values() {
        for path in [
            "/protocol",
            "/creditWindow",
            "/inboundBufferBytes",
            "/backing/0",
            "/backing/1",
            "/css/0",
            "/css/1",
            "/dprMilli",
        ] {
            for invalid in [json!(640.5), json!("640"), Value::Null, json!(true)] {
                let mut facts = json!({
                    "protocol": 24, "creditWindow": 2, "inboundBufferBytes": 16777216,
                    "backing": [640, 360], "css": [320, 180], "dprMilli": 2000,
                });
                *facts.pointer_mut(path).unwrap() = invalid;
                assert!(HelloParams { facts }.encode().is_err(), "{path}");
            }
        }
    }

    #[test]
    fn strict_descriptor_errors_are_typed() {
        for (url, code) in [
            ("/rs?q=1", ResolveError::Query),
            ("/rs#x", ResolveError::Fragment),
            ("/a/../rs", ResolveError::DotSegment),
            ("/a%20b", ResolveError::PercentEscape),
            ("ws://user:secret@h/rs", ResolveError::Userinfo),
            ("ws://hé/rs", ResolveError::NonAsciiHost),
            ("http://h/rs", ResolveError::UnsupportedScheme),
            ("//h/rs", ResolveError::ProtocolRelative),
        ] {
            let value = json!({"url":url,"resourceBase":"","token":null,"protocol":24});
            assert_eq!(
                resolve_descriptor(&value, "https://h"),
                Err(EndpointError::Resolution { field: "url", code })
            );
        }
    }

    #[test]
    fn input_echo_vectors() {
        let vectors: Value = serde_json::from_str(include_str!(
            "../../../protocol/input-echo-vectors.json"
        )).unwrap();
        for v in vectors["hello"].as_array().unwrap() {
            let wire = HelloParams { facts: v["facts"].clone() }.encode().unwrap();
            assert_eq!(wire, v["wire"].as_str().unwrap(), "{}", v["name"]);
            let hello: Value = serde_json::from_str(&wire).unwrap();
            assert_eq!(hello.get("input_echo"), v["sessionGrant"].get("input_echo"));
        }
        for v in vectors["descriptors"].as_array().unwrap() {
            assert_eq!(
                resolve_descriptor(&v["descriptor"], v["origin"].as_str().unwrap()).unwrap(),
                v["resolved"],
                "{}", v["name"]
            );
        }
    }

    /// The hello vectors of golden-24/canvas2d/control: the builder writes each valid one, and no
    /// facts make it write an invalid one.
    #[test]
    fn hello_canvas2d_vectors() {
        let facts = json!({
            "protocol": 24, "creditWindow": 1, "token": null, "receiver": "golden-24",
            "receiverKind": "native", "creditStage": "applied", "inboundBufferBytes": 16777216,
            "manifestSha256": null, "backing": [640, 480], "css": [640, 480], "dprMilli": 1000,
            "textureEncodings": "block,uastc,etc1s,decoded",
            "gpuFormats": "s3tc,bptc,rgtc,etc2,astc", "liveCoding": "",
            "canvas2d": 1,
        });
        let encode = |facts: &Value| HelloParams { facts: facts.clone() }.encode();
        assert_eq!(
            encode(&facts).unwrap(),
            include_str!("../../../protocol/golden-24/canvas2d/control/valid/hello-canvas2d.json")
                .trim_end()
        );
        let mut suffix = facts.clone();
        suffix["inputEcho"] = true.into();
        suffix["clientFlipbooks"] = true.into();
        suffix["loadingPreviews"] = json!({"page": 16, "region": 16});
        assert_eq!(
            encode(&suffix).unwrap(),
            include_str!(
                "../../../protocol/golden-24/canvas2d/control/valid/hello-canvas2d-suffix.json"
            )
            .trim_end()
        );
        let mut v2 = facts.clone();
        v2["canvas2d"] = 2.into();
        assert_eq!(
            encode(&v2).unwrap(),
            include_str!(
                "../../../protocol/golden-24/canvas2d/control/valid/hello-canvas2d-v2.json"
            )
            .trim_end()
        );
        let mut v3 = facts.clone();
        v3["canvas2d"] = 3.into();
        assert_eq!(
            encode(&v3).unwrap(),
            include_str!("../../../protocol/golden-24/canvas2d/control/valid/hello-canvas2d-v3.json").trim_end()
        );
        for bad in [json!(4), json!(true), json!(0), json!("1"), json!(null)] {
            let mut facts = facts.clone();
            facts["canvas2d"] = bad.clone();
            assert_eq!(
                encode(&facts).unwrap_err(),
                "render-stream client: canvas2d must be 1, 2 or 3",
                "{bad}"
            );
        }
        let mut without = facts.clone();
        without.as_object_mut().unwrap().remove("canvas2d");
        assert!(!encode(&without).unwrap().contains("canvas2d"));
    }

    #[test]
    fn hello_canvas2d_excludes_rigid3d() {
        use crate::rigid3d::{BROWSER_VERSION, MATERIALS_VERSION, SIZE, VERSION};
        let encode = |facts: &Value| HelloParams { facts: facts.clone() }.encode();
        for version in [BROWSER_VERSION, MATERIALS_VERSION, VERSION] {
            let mut facts = json!({
                "protocol": 24, "creditWindow": 1, "token": null, "receiverKind": "native",
                "creditStage": "submitted", "backing": SIZE, "css": SIZE, "dprMilli": 1000,
                "liveCoding": "", "rigid3d": version,
            });
            encode(&facts).unwrap();
            facts["canvas2d"] = 1.into();
            assert_eq!(
                encode(&facts),
                Err("render-stream client: incompatible rigid3d hello profile".into()),
                "version {version}"
            );
        }
    }

    #[test]
    fn shared_client_vectors() {
        let vectors: Value = serde_json::from_str(include_str!("vectors.json")).unwrap();
        for v in vectors.as_array().unwrap() {
            let input = v["input"].as_str().unwrap();
            let result = call(v["op"].as_str().unwrap(), input);
            if let Some(error) = v.get("error") {
                assert_eq!(
                    result.unwrap_err(),
                    error.as_str().unwrap(),
                    "{}",
                    v["name"]
                );
            } else {
                assert_eq!(
                    result.unwrap(),
                    v["output"].as_str().unwrap(),
                    "{}",
                    v["name"]
                );
            }
        }
    }
}

#[cfg(test)]
mod preview_hello_tests {
    use super::*;
    #[test]
    fn preview_hello_request_has_exact_sizes_and_is_last() {
        let mut facts = serde_json::json!({"protocol":24,"creditWindow":2,"token":null,"backing":[640,360],"css":[640,360],"dprMilli":1000,"clientTweens":true,"loadingPreviews":{"page":64,"region":32}});
        let text = HelloParams { facts: facts.clone() }.encode().unwrap();
        assert!(text.ends_with("\"client_tweens\":true,\"loading_previews\":{\"page\":64,\"region\":32}}"));
        for bad in [Value::Bool(true), Value::Bool(false), Value::Null, Value::from(1), serde_json::json!({"page":32,"region":8}), serde_json::json!({"region":16,"page":32})] {
            facts["loadingPreviews"] = bad;
            assert!(HelloParams { facts: facts.clone() }.encode().is_err());
        }
    }
}
