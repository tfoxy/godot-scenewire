//! Golden checks, diagnostic benchmarks and profiling.

use super::*;

/// Q14d "Goldens" under the wasm build: `rs-core-check goldens`'s very function, run in this module
/// (Node or a browser). `read(path)` returns a golden file's bytes (`golden-24/draw-full.rs24`) or
/// undefined; `only` accepts 0 or 24. Returns one JSON object
/// per check, one per line.
#[wasm_bindgen]
pub fn run_goldens(read: &js_sys::Function, only: u32, skip_payload_hash: bool) -> String {
    use render_stream_core::goldens::{run_all, GoldenOptions};
    let reader = |path: &str| -> Option<Vec<u8>> {
        let v = read.call1(&JsValue::NULL, &JsValue::from_str(path)).ok()?;
        if v.is_undefined() || v.is_null() {
            return None;
        }
        Some(js_sys::Uint8Array::new(&v).to_vec())
    };
    let opts = GoldenOptions {
        verify_payload_hashes: !skip_payload_hash,
        ..GoldenOptions::default()
    };
    let only = if only == 0 { None } else { Some(u8::try_from(only).unwrap_or(u8::MAX)) };
    let esc = |s: &str| {
        s.replace('\\', "\\\\")
            .replace('"', "\\\"")
            .replace('\n', "\\n")
    };
    run_all(&reader, only, opts)
        .iter()
        .map(|c| {
            format!(
                "{{\"name\":\"{}\",\"ok\":{},\"detail\":\"{}\"}}",
                esc(&c.name),
                c.ok,
                esc(&c.detail)
            )
        })
        .collect::<Vec<_>>()
        .join("\n")
}

#[wasm_bindgen]
extern "C" {
    #[wasm_bindgen(js_namespace = performance, js_name = now)]
    pub(super) fn performance_now() -> f64;
}

/// Diagnostics (never on the frame path): accept every record of `data` in this module, timing
/// each `Validator::accept` with `performance.now()` (µs per record, session excluded), with no GL,
/// so the wasm core can be timed in Node or a page without the renderer.
#[wasm_bindgen]
pub fn core_bench(data: &[u8], digest_inline: bool) -> Result<Vec<f64>, JsValue> {
    let err = |e: wire::Error| JsValue::from_str(&e.to_string());
    if !data.starts_with(&wire::MAGIC) {
        return Err(JsValue::from_str("bad-magic"));
    }
    let spans = wire::split_records(data, wire::LATEST).map_err(err)?;
    let opts = Options {
        version: wire::LATEST,
        digest: if digest_inline {
            DigestPolicy::Inline
        } else {
            DigestPolicy::Deferred
        },
        verify_payload_hashes: true,
        early_prune: false,
        no_predict_reset: false,
        item_meta: Default::default(),
        canvas2d: Some(0),
    };
    let mut v = Validator::new(spans[0].bytes(data), spans[0].offset, opts).map_err(err)?;
    let mut out = Vec::with_capacity(spans.len());
    for span in &spans[1..] {
        let t = performance_now();
        v.accept(span.bytes(data), span.offset).map_err(err)?;
        out.push((performance_now() - t) * 1000.0);
    }
    Ok(out)
}

fn performance_now_us() -> f64 {
    performance_now() * 1000.0
}

/// G7o2 diagnostics: turn the core's phase timers (`render_stream_core::prof`) on or off, on
/// `performance.now()`. Off (the default) they cost one thread-local read per mark.
#[wasm_bindgen]
pub fn prof_enable(on: bool) {
    prof::set_clock(on.then_some(performance_now_us as fn() -> f64));
}

/// G7o2: the phase times (µs, `prof_names()` order) accumulated since the last call, zeroed.
#[wasm_bindgen]
pub fn prof_take() -> Vec<f64> {
    prof::take().to_vec()
}

#[wasm_bindgen]
pub fn prof_names() -> String {
    prof::NAMES.join(",")
}

/// G7o2 diagnostics (never on the frame path): `rs-core-check profile` in this module, with no GL:
/// `repeats` replays of `data` (`read(hash_hex)` returns a payload's bytes, or undefined), one
/// JSON line per transaction with each timer's minimum over the replays.
#[wasm_bindgen]
pub fn core_profile(
    data: &[u8],
    read: &js_sys::Function,
    inline_digest: bool,
    repeats: u32,
) -> Result<String, JsValue> {
    let was = prof::enabled();
    prof_enable(true);
    let mut cache: std::collections::HashMap<Hash, Option<Vec<u8>>> = Default::default();
    let mut get = |h: &Hash| -> Option<Vec<u8>> {
        cache
            .entry(*h)
            .or_insert_with(|| {
                let v = read
                    .call1(&JsValue::NULL, &JsValue::from_str(&h.to_hex()))
                    .ok()?;
                if v.is_undefined() || v.is_null() {
                    return None;
                }
                Some(js_sys::Uint8Array::new(&v).to_vec())
            })
            .clone()
    };
    let mut runs = Vec::new();
    for _ in 0..repeats.max(1) {
        match prof::replay(data, inline_digest, &mut get) {
            Ok(r) => runs.push(r),
            Err(e) => {
                prof_enable(was);
                return Err(JsValue::from_str(&e.to_string()));
            }
        }
    }
    prof_enable(was);
    Ok(prof::min_over(runs)
        .iter()
        .map(|r| r.to_json().to_string())
        .collect::<Vec<_>>()
        .join("\n"))
}
