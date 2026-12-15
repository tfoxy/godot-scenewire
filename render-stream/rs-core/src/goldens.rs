//! The golden-vector suite (`scripts/test/self-test-rs2.ts`'s `runSuite`), as a library function
//! over a file-reading callback so a native CLI and a wasm build in Node run the very same checks.
//!
//! Per golden directory (`protocol/golden-N/`, driven by its `index.json`):
//! * every valid recording decodes to its `*.decoded.json` (deep equality, key order free, numbers
//!   exact), every record's SHA-256 reproduces, and it validates clean;
//! * every valid recording resolves to `resolved.json` (`statesEqual`: key order significant,
//!   numbers compared after rounding to float32; `session_id`, `stream_id` and per-transaction
//!   `encoding` excepted, memory rs1-resolved-json-excepted-fields) and its resources list is
//!   `inline_resources` for `inline.*`, `[]` otherwise;
//! * `corrupt` and `invalid` vectors fail with exactly their code as the first error;
//! * `payload_invalid` vectors throw their code (GRP1 at /5, GRM1 at /4, GRT1 otherwise);
//! * `payloads`, `mesh_payloads`, `shader_payloads` hash to their names and decode to their shapes;
//! * the independent `*_leg` recordings decode, validate and resolve to their own files.
//!
//! [`run_all`] adds `self-test-rs2.ts`'s cross-version `bad-magic` checks.
//!
//! golden-11 (render-stream-11.md "Golden vectors") adds: `inline_resources` entries carry
//! `before_seq` (a hash may be carried more than once); after every transaction of every valid
//! recording the validator's names(S) is index.json's `names` for that seq (in table order) and
//! its carried set C is inline(S) (names(S) for `inline.*`, empty otherwise: L2); `dynamic_bodies`
//! hash to their listed digests; each `invalid` entry is decoded at its own `version`; and the
//! validator sabotage `early-prune` makes `inline.rs11` fail `resource-missing`.
//!
//! golden-13 (render-stream-13.md "As built (W13a)") adds, with golden-12's `names` and
//! `inline_resources` (its content is golden-12's): the `predict` lane (decoded, validated,
//! resolved to `predict-resolved.json`); every lane transcoded /13 → /12 equals its `rs12` twin
//! and /12 → /13 its file, byte for byte, the encoder's units equalling `predict_trace`; the
//! encoder sabotage `predict-stale` writes its vector; the decoder sabotage `no-predict-reset`
//! fails each listed file at its seq; each invalid vector fails at its listed seq and each corrupt
//! one at its record.
//!
//! golden-14 (render-stream-14.md, ID3) is golden-13 re-stamped /14 plus the item_meta v2 lanes,
//! and runs golden-13's checks: each /14 lane and sabotage vector goes through the /13 chain
//! re-stamped ([`item_meta::restamp`]; so it is its golden-13 twin re-stamped), and an item_meta
//! lane's `rs13` twin validates at /13 and transcodes to its `rs12`. (The transcode of a v2 lane
//! to its twin, [`item_meta::to13_from14`], is a native tool: rs-core's unit tests check it, so
//! the wasm golden runner does not link it.)
//!
//! golden-15 (render-stream-15.md) is golden-14 re-stamped /15 and runs golden-14's checks (each
//! lane reaches the /13 chain re-stamped, so through its golden-13 twin), plus the `hints` lane:
//! decoded, validated, resolved to its own file, the validator's hint set after the last record
//! equal to `hints_at_end`, and its `rs14` twin valid at /14. (Its transcode to that twin,
//! [`crate::v15::to14_from15`], is a native tool checked by rs-core's unit tests, as ID3's.) The
//! hint and size-override `invalid` vectors fail at their listed record and seq.
//!
//! golden-16 (render-stream-16.md) is golden-15 re-stamped /16 (`"viewports":"on"` in each
//! session) and runs golden-15's checks: each lane goes down the chain re-stamped
//! ([`item_meta::restamp`] drops the session key and fixes the end record's stats), and the hints
//! lane's `rs14` twin is golden-15's. Plus the `viewports` lane: decoded, its sha256, validated,
//! resolved to its own file, resources `[]`. The viewport and proxy `invalid` vectors fail with
//! their listed codes.

//! golden-24 compares associated metadata with the resolved companions and resolves external
//! references against the content-addressed replay store. It also exercises the indexed standalone
//! records, payloads, control metadata and codec vectors.

use crate::canon;
use crate::item_meta::{self, ItemMetaAsk, ItemMetaDump, ItemMetaRequest};
use crate::payload;
use crate::validate::{validate_recording, Accepted, DigestPolicy, Options, Validator};
use crate::wire::{self, Error};
use serde_json::{json, Value as J};
use std::collections::{BTreeMap, BTreeSet};

/// Reads a file by a path relative to the protocol directory (`golden-6/full.rs6`).
pub type ReadFn<'a> = &'a dyn Fn(&str) -> Option<Vec<u8>>;

#[derive(Clone, Debug)]
pub struct Check {
    pub name: String,
    pub ok: bool,
    pub detail: String,
}

#[derive(Clone, Copy, Debug)]
pub struct GoldenOptions {
    /// `false` is the `skip-payload-hash` sabotage: payload hashes go unverified, so golden-2's
    /// `invalid/resource-hash` vector must then fail its check (Q14d).
    pub verify_payload_hashes: bool,
    /// `true` is the /11 validator sabotage `early-prune` (render-stream-11.md decision 10): every
    /// golden-11 recording with a resource record must then fail its checks.
    pub early_prune: bool,
    /// `true` is the /13 decoder sabotage `no-predict-reset` (render-stream-13.md "Sabotages"):
    /// golden-13's `predict.rs13` and `patch.rs13` must then fail `predict-check`.
    pub no_predict_reset: bool,
}

impl Default for GoldenOptions {
    fn default() -> Self {
        GoldenOptions {
            verify_payload_hashes: true,
            early_prune: false,
            no_predict_reset: false,
        }
    }
}

struct Suite<'a> {
    label: String,
    dir: String,
    version: u8,
    read: ReadFn<'a>,
    opts: GoldenOptions,
    checks: Vec<Check>,
}

/// `statesEqual`: JSON.stringify(froundDeep(a)) === JSON.stringify(froundDeep(b)).
pub fn states_equal(a: &J, b: &J) -> bool {
    fn num_text_null(x: f64) -> bool {
        !(x as f32).is_finite()
    }
    match (a, b) {
        (J::Number(x), J::Number(y)) => {
            let (x, y) = (
                x.as_f64().unwrap_or(f64::NAN),
                y.as_f64().unwrap_or(f64::NAN),
            );
            let (p, q) = (x as f32, y as f32);
            p == q || (!p.is_finite() && !q.is_finite())
        }
        (J::Number(x), J::Null) | (J::Null, J::Number(x)) => {
            num_text_null(x.as_f64().unwrap_or(f64::NAN))
        }
        (J::Array(x), J::Array(y)) => {
            x.len() == y.len() && x.iter().zip(y).all(|(p, q)| states_equal(p, q))
        }
        (J::Object(x), J::Object(y)) => {
            x.len() == y.len()
                && x.iter()
                    .zip(y.iter())
                    .all(|((k1, v1), (k2, v2))| k1 == k2 && states_equal(v1, v2))
        }
        _ => a == b,
    }
}

/// `isDeepStrictEqual` over JSON: key order free, numbers exact.
pub fn deep_equal(a: &J, b: &J) -> bool {
    match (a, b) {
        (J::Number(x), J::Number(y)) => x.as_f64() == y.as_f64(),
        (J::Array(x), J::Array(y)) => {
            x.len() == y.len() && x.iter().zip(y).all(|(p, q)| deep_equal(p, q))
        }
        (J::Object(x), J::Object(y)) => {
            x.len() == y.len()
                && x.iter()
                    .all(|(k, v)| y.get(k).is_some_and(|w| deep_equal(v, w)))
        }
        _ => a == b,
    }
}

/// Resolves a whole recording through the validator: `{schema, transactions: [{seq, frame,
/// state}]}` (the excepted fields stripped) and the resource list.
pub fn resolve_recording(data: &[u8], version: u8, opts: GoldenOptions) -> Result<(J, J), Error> {
    resolve_with_options(
        data,
        Options {
            version,
            digest: DigestPolicy::Deferred,
            verify_payload_hashes: opts.verify_payload_hashes,
            early_prune: opts.early_prune,
            no_predict_reset: opts.no_predict_reset,
            item_meta: Default::default(),
        },
    )
}

fn resolve_with_options(data: &[u8], opts: Options) -> Result<(J, J), Error> {
    let version = opts.version;
    let records = wire::split_records(data, version)?;
    let first = records
        .first()
        .ok_or_else(|| Error::new("missing-session", "the recording has no records"))?;
    let mut v = Validator::new(first.bytes(data), first.offset, opts)?;
    let mut transactions = Vec::new();
    let mut resources: Vec<J> = Vec::new();
    // /11: the resources awaiting their transaction's seq (`before_seq`).
    let mut pending = 0usize;
    let mut pending_tween = None;
    let mut pending_flipbook = None;
    let mut buf = Vec::new();
    for (i, r) in records.iter().enumerate().skip(1) {
        match v.accept(r.bytes(data), r.offset)? {
            Accepted::Transaction => {
                let st = v.state();
                buf.clear();
                canon::write_state(&mut buf, st);
                let state: J =
                    serde_json::from_slice(&buf).map_err(|e| Error::new("canon", e.to_string()))?;
                let mut transaction = json!({"seq": st.seq, "frame": st.frame, "state": state});
                if version == 24 {
                    resolve_v24_metadata(
                        &v,
                        pending_tween.take(),
                        pending_flipbook.take(),
                        &mut transaction,
                    )?;
                }
                transactions.push(transaction);
                if version >= 11 {
                    for res in &mut resources[pending..] {
                        res["before_seq"] = json!(st.seq);
                    }
                    pending = resources.len();
                }
            }
            Accepted::Resource { hash } => {
                let bytes = v.inline_payload(&hash).map(|p| p.len()).unwrap_or(0);
                resources.push(json!({"hash": hash.to_hex(), "bytes": bytes, "record_index": i}));
            }
            Accepted::Tween if version == 24 => {
                pending_tween = Some(canon::decoded_record(r.bytes(data), r.offset, version)?);
            }
            Accepted::Flipbook if version == 24 => {
                pending_flipbook = Some(canon::decoded_record(r.bytes(data), r.offset, version)?);
            }
            Accepted::End
            | Accepted::Tween
            | Accepted::Flipbook
            | Accepted::ItemMeta
            | Accepted::ResourceHint { .. }
            | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
        }
    }
    if version == 24 {
        v.finish()?;
    }
    Ok((
        json!({"schema": format!("render-stream-{version}-resolved/1"), "transactions": transactions}),
        J::Array(resources),
    ))
}

fn resolve_v24_metadata(
    v: &Validator,
    tween: Option<J>,
    flipbook: Option<J>,
    transaction: &mut J,
) -> Result<(), Error> {
    if let Some(time) = v.tween_time() {
        transaction["t_us"] = json!(time);
    }
    match (v.tween_record(), tween) {
        (Some(associated), Some(record))
            if record["meta"]["seq"] == associated.seq
                && record["meta"]["frame"] == associated.frame
                && record["meta"]["t_us"] == associated.time =>
        {
            // The companion uses wire offsets and the original float arena. Read those
            // from the decoded side record once the validator has associated it.
            transaction["tween"] = json!({
                "events": record["meta"]["events"],
                "poses": record["meta"]["poses"],
                "values": record["blocks"].get(0).cloned().unwrap_or_else(|| json!([])),
            });
        }
        (None, None) => {}
        _ => {
            return Err(Error::new(
                "tween-association",
                "resolved tween differs from the accepted side record",
            ))
        }
    }
    match (v.flipbook_record(), flipbook) {
        (Some(associated), Some(record))
            if record["meta"]["seq"] == associated.seq
                && record["meta"]["frame"] == associated.frame
                && record["meta"]["t_us"] == associated.time =>
        {
            // Preserve the wire rectangle coordinates before conversion to f32.
            transaction["flipbook"] = record["meta"]["events"].clone();
        }
        (None, None) => {}
        _ => {
            return Err(Error::new(
                "flipbook-association",
                "resolved flipbook differs from the accepted side record",
            ))
        }
    }
    let table = v.item_meta();
    if let Some(grant) = &table.grant {
        let items: serde_json::Map<_, _> = table
            .rows
            .iter()
            .map(|(id, row)| (id.to_string(), table.row_json(row)))
            .collect();
        transaction["item_meta"] = json!({"grant": grant.to_json(), "items": items});
    }
    Ok(())
}

impl Suite<'_> {
    fn ok(&mut self, ok: bool, name: impl Into<String>, detail: impl Into<String>) {
        self.checks.push(Check {
            name: format!("{}: {}", self.label, name.into()),
            ok,
            detail: detail.into(),
        });
    }

    fn bytes(&self, rel: &str) -> Option<Vec<u8>> {
        (self.read)(&format!("{}/{}", self.dir, rel))
    }

    fn json(&self, rel: &str) -> Option<J> {
        serde_json::from_slice(&self.bytes(rel)?).ok()
    }

    fn opts(&self) -> Options {
        Options {
            version: self.version,
            digest: DigestPolicy::Deferred,
            verify_payload_hashes: self.opts.verify_payload_hashes,
            early_prune: self.opts.early_prune,
            no_predict_reset: self.opts.no_predict_reset,
            item_meta: Default::default(),
        }
    }

    fn expect_code(&mut self, file: &str, code: &str, what: &str) {
        self.expect_code_at(file, code, what, self.version);
    }

    /// `expect_code` at a vector's own version (golden-11's `invalid` entries carry `version`).
    fn expect_code_at(&mut self, file: &str, code: &str, what: &str, version: u8) {
        let opts = Options {
            version,
            ..self.opts()
        };
        self.expect_code_opts(file, code, what, opts);
    }

    /// `expect_code` under explicit options.
    fn expect_code_opts(&mut self, file: &str, code: &str, what: &str, opts: Options) {
        let Some(data) = self.bytes(file) else {
            self.ok(
                false,
                format!("{what}({file}) is rejected with \"{code}\""),
                "file missing",
            );
            return;
        };
        let got = validate_recording(&data, opts);
        let ok = matches!(&got, Err(e) if e.code == code);
        let detail = match got {
            Ok(()) => "accepted".to_string(),
            Err(e) => e.to_string(),
        };
        self.ok(
            ok,
            format!("{what}({file}) is rejected with exactly one error starting with \"{code}: \""),
            detail,
        );
    }

    fn decoded_check(&mut self, file: &str, decoded: &str) -> Option<Vec<u8>> {
        let Some(data) = self.bytes(file) else {
            self.ok(false, format!("{file} is readable"), "file missing");
            return None;
        };
        match (
            canon::decoded_recording(&data, self.version),
            self.json(decoded),
        ) {
            (Ok(got), Some(expected)) => {
                self.ok(
                    deep_equal(&got, &expected),
                    format!("decodeRecording({file}) deep-equals {decoded}"),
                    "",
                );
                if let Some(records) = expected.get("records").and_then(|r| r.as_array()) {
                    for rec in records {
                        let offset =
                            rec.get("offset").and_then(|o| o.as_u64()).unwrap_or(0) as usize;
                        let want = rec.get("sha256").and_then(|s| s.as_str()).unwrap_or("");
                        let got = if offset + 4 <= data.len() {
                            let len = 4 + wire::le_u32(&data, offset) as usize;
                            data.get(offset..offset + len)
                                .map(|r| wire::record_sha256(r).to_hex())
                        } else {
                            None
                        };
                        self.ok(
                            got.as_deref() == Some(want),
                            format!("recordSha256() reproduces the sha256 of the {file} record at offset {offset}"),
                            "",
                        );
                    }
                }
            }
            (Err(e), _) => self.ok(
                false,
                format!("decodeRecording({file}) did not throw"),
                e.to_string(),
            ),
            (_, None) => self.ok(false, format!("{decoded} is readable JSON"), ""),
        }
        Some(data)
    }

    fn run(&mut self, index: &J) {
        let arr = |k: &str| {
            index
                .get(k)
                .and_then(|v| v.as_array())
                .cloned()
                .unwrap_or_default()
        };
        let s = |v: &J, k: &str| v.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();

        let valid = arr("valid");
        for entry in &valid {
            let (file, decoded) = (s(entry, "file"), s(entry, "decoded"));
            if let Some(data) = self.decoded_check(&file, &decoded) {
                let got = validate_recording(&data, self.opts());
                self.ok(
                    got.is_ok(),
                    format!("validateRecording({file}) is []"),
                    got.err().map(|e| e.to_string()).unwrap_or_default(),
                );
            }
        }
        let expected_resolved = self.json(&s(index, "resolved"));
        for entry in &valid {
            let file = s(entry, "file");
            let Some(data) = self.bytes(&file) else {
                continue;
            };
            match resolve_recording(&data, self.version, self.opts) {
                Ok((resolved, resources)) => {
                    let ok = expected_resolved
                        .as_ref()
                        .is_some_and(|e| states_equal(&resolved, e));
                    self.ok(
                        ok,
                        format!(
                            "resolveRecording({file}) deep-equals {} (excepted fields aside)",
                            s(index, "resolved")
                        ),
                        "",
                    );
                    let inline = file.starts_with("inline.");
                    let expected = if inline {
                        J::Array(arr("inline_resources"))
                    } else {
                        J::Array(vec![])
                    };
                    self.ok(
                        states_equal(&resources, &expected),
                        format!(
                            "resolveRecording({file}).resources is {}",
                            if inline {
                                "index.json's inline_resources"
                            } else {
                                "[]"
                            }
                        ),
                        "",
                    );
                }
                Err(e) => self.ok(
                    false,
                    format!("resolveRecording({file}) did not throw"),
                    e.to_string(),
                ),
            }
        }
        for entry in arr("corrupt") {
            self.expect_code(&s(&entry, "file"), &s(&entry, "code"), "validateRecording");
        }
        for entry in arr("invalid") {
            let version = entry
                .get("version")
                .and_then(|v| v.as_u64())
                .map_or(self.version, |v| v as u8);
            // TAG1: golden-13's item_meta vectors carry the validator's ask.
            let opts = Options {
                version,
                item_meta: ask_of(&entry),
                ..self.opts()
            };
            self.expect_code_opts(
                &s(&entry, "file"),
                &s(&entry, "code"),
                "validateRecording",
                opts,
            );
        }
        if self.version >= 11 {
            self.run_v11(index, &valid);
        }
        if self.version >= 13 {
            self.run_v13(index, &valid);
        }
        if self.version >= 15 {
            self.run_v15(index);
        }
        if self.version >= 16 {
            self.run_v16(index);
        }
        for entry in arr("payload_invalid") {
            let (file, code) = (s(&entry, "file"), s(&entry, "code"));
            let Some(bytes) = self.bytes(&file) else {
                self.ok(false, format!("{file} is readable"), "");
                continue;
            };
            let got = match self.version {
                5 => payload::decode_shader(&bytes).err(),
                4 => payload::decode_mesh(&bytes).err(),
                _ => payload::decode_texture_v(&bytes, self.version).err(),
            };
            self.ok(
                got.as_ref().is_some_and(|e| e.code == code),
                format!("decodePayload({file}) throws \"{code}: ...\""),
                got.map(|e| e.to_string())
                    .unwrap_or_else(|| "decoded".into()),
            );
        }
        for entry in arr("payloads") {
            let file = s(&entry, "file");
            let Some(bytes) = self.bytes(&file) else {
                self.ok(false, format!("{file} is readable"), "");
                continue;
            };
            self.ok(
                wire::sha256(&bytes).to_hex() == s(&entry, "hash"),
                format!("payloadSha256({file}) equals its listed hash"),
                "",
            );
            match payload::decode_texture_v(&bytes, self.version) {
                Ok(t) => {
                    let shape = t.format == s(&entry, "format")
                        && Some(t.width) == entry.get("width").and_then(|v| v.as_i64())
                        && Some(t.height) == entry.get("height").and_then(|v| v.as_i64())
                        && Some(t.mipmaps) == entry.get("mipmaps").and_then(|v| v.as_bool());
                    self.ok(
                        shape,
                        format!("decodeTexturePayload({file}) decodes to its listed shape"),
                        "",
                    );
                    let expected = payload::expected_data_bytes_v(
                        &s(&entry, "format"),
                        entry.get("width").and_then(|v| v.as_u64()).unwrap_or(0),
                        entry.get("height").and_then(|v| v.as_u64()).unwrap_or(0),
                        entry
                            .get("mipmaps")
                            .and_then(|v| v.as_bool())
                            .unwrap_or(false),
                        self.version,
                    );
                    self.ok(
                        expected == Some(t.data.len() as u128),
                        format!("expectedDataBytes() agrees with {file}'s actual data length"),
                        "",
                    );
                }
                Err(e) => self.ok(
                    false,
                    format!("decodeTexturePayload({file}) decodes to its listed shape"),
                    e.to_string(),
                ),
            }
            self.ok(
                Some(bytes.len() as u64) == entry.get("bytes").and_then(|v| v.as_u64()),
                format!("{file}'s total byte length equals index.json's listed \"bytes\""),
                "",
            );
        }
        for entry in arr("ktx2_payloads") {
            let file = s(&entry, "file");
            let Some(bytes) = self.bytes(&file) else {
                self.ok(false, format!("{file} is readable"), "");
                continue;
            };
            self.ok(
                wire::sha256(&bytes).to_hex() == s(&entry, "hash")
                    && Some(bytes.len() as u64) == entry.get("bytes").and_then(|v| v.as_u64()),
                format!("{file} hashes to its listed hash and has its listed length"),
                "",
            );
            match payload::decode_ktx2(&bytes) {
                Ok(k) => {
                    let shape = Some(k.width) == entry.get("width").and_then(|v| v.as_i64())
                        && Some(k.height) == entry.get("height").and_then(|v| v.as_i64())
                        && Some(k.levels) == entry.get("levels").and_then(|v| v.as_i64())
                        && (if k.uastc { "uastc" } else { "etc1s" }) == s(&entry, "encoding")
                        && (k.supercompression == 2) == (s(&entry, "supercompression") == "zstd");
                    self.ok(
                        shape,
                        format!("decodeKtx2Payload({file}) decodes to its listed shape"),
                        "",
                    );
                }
                Err(e) => self.ok(
                    false,
                    format!("decodeKtx2Payload({file}) decodes to its listed shape"),
                    e.to_string(),
                ),
            }
        }
        for entry in arr("mesh_payloads") {
            let file = s(&entry, "file");
            let Some(bytes) = self.bytes(&file) else {
                self.ok(false, format!("{file} is readable"), "");
                continue;
            };
            self.ok(
                wire::sha256(&bytes).to_hex() == s(&entry, "hash"),
                format!("meshPayloadSha256({file}) equals its listed hash"),
                "",
            );
            match payload::decode_mesh(&bytes) {
                Ok(m) => {
                    let shape = m.primitive.as_str() == s(&entry, "primitive")
                        && Some(m.format) == entry.get("format").and_then(|v| v.as_i64())
                        && Some(m.vertex_count)
                            == entry.get("vertex_count").and_then(|v| v.as_i64())
                        && Some(m.index_count) == entry.get("index_count").and_then(|v| v.as_i64());
                    self.ok(
                        shape,
                        format!("decodeMeshPayload({file}) decodes to its listed shape"),
                        "",
                    );
                }
                Err(e) => self.ok(
                    false,
                    format!("decodeMeshPayload({file}) decodes to its listed shape"),
                    e.to_string(),
                ),
            }
            self.ok(
                Some(bytes.len() as u64) == entry.get("bytes").and_then(|v| v.as_u64()),
                format!("{file}'s total byte length equals index.json's listed \"bytes\""),
                "",
            );
        }
        for entry in arr("shader_payloads") {
            let file = s(&entry, "file");
            let Some(bytes) = self.bytes(&file) else {
                self.ok(false, format!("{file} is readable"), "");
                continue;
            };
            self.ok(
                wire::sha256(&bytes).to_hex() == s(&entry, "hash"),
                format!("shaderPayloadSha256({file}) equals its listed hash"),
                "",
            );
            match payload::decode_shader(&bytes) {
                Ok(p) => self.ok(
                    p.code.len() as i64 == p.code_bytes,
                    format!("decodeShaderPayload({file}) decodes a code string whose UTF-8 length equals code_bytes"),
                    "",
                ),
                Err(e) => self.ok(false, format!("decodeShaderPayload({file}) decodes"), e.to_string()),
            }
            self.ok(
                Some(bytes.len() as u64) == entry.get("bytes").and_then(|v| v.as_u64()),
                format!("{file}'s total byte length equals index.json's listed \"bytes\""),
                "",
            );
        }
        // golden-7's window2 leg (render-stream-7.md "As built (G7w)"): three transactions of an
        // unchanging scene, each of whose resolved `state` equals resolved-rate.json's sole one.
        if let Some(leg) = index.get("window2_leg").cloned() {
            let (file, decoded, resolved_file) =
                (s(&leg, "file"), s(&leg, "decoded"), s(&leg, "resolved"));
            if let Some(data) = self.decoded_check(&file, &decoded) {
                let got = validate_recording(&data, self.opts());
                self.ok(
                    got.is_ok(),
                    format!("validateRecording({file}) is []"),
                    got.err().map(|e| e.to_string()).unwrap_or_default(),
                );
                let want = self
                    .json(&resolved_file)
                    .and_then(|e| e.pointer("/transactions/0/state").cloned());
                match resolve_recording(&data, self.version, self.opts) {
                    Ok((resolved, _)) => {
                        let txs = resolved
                            .get("transactions")
                            .and_then(|t| t.as_array())
                            .cloned()
                            .unwrap_or_default();
                        let ok = !txs.is_empty()
                            && want.as_ref().is_some_and(|w| {
                                txs.iter()
                                    .all(|t| t.get("state").is_some_and(|st| states_equal(st, w)))
                            });
                        self.ok(
                            ok,
                            format!("every transaction of resolveRecording({file}) has {resolved_file}'s state ({} transactions)", txs.len()),
                            "",
                        );
                    }
                    Err(e) => self.ok(
                        false,
                        format!("resolveRecording({file}) did not throw"),
                        e.to_string(),
                    ),
                }
            }
        }
        for key in [
            "params_leg",
            "presentation_leg",
            "snap_leg",
            "rate_leg",
            "off_leg",
        ] {
            let Some(leg) = index.get(key).cloned() else {
                continue;
            };
            let (file, decoded, resolved_file) =
                (s(&leg, "file"), s(&leg, "decoded"), s(&leg, "resolved"));
            let Some(data) = self.decoded_check(&file, &decoded) else {
                continue;
            };
            let got = validate_recording(&data, self.opts());
            self.ok(
                got.is_ok(),
                format!("validateRecording({file}) is []"),
                got.err().map(|e| e.to_string()).unwrap_or_default(),
            );
            let expected = self.json(&resolved_file);
            match resolve_recording(&data, self.version, self.opts) {
                Ok((resolved, _)) => self.ok(
                    expected.as_ref().is_some_and(|e| states_equal(&resolved, e)),
                    format!("resolveRecording({file}) deep-equals {resolved_file} (excepted fields aside)"),
                    "",
                ),
                Err(e) => self.ok(false, format!("resolveRecording({file}) did not throw"), e.to_string()),
            }
        }
    }
}

impl Suite<'_> {
    /// golden-11's own checks (the module docs).
    fn run_v11(&mut self, index: &J, valid: &[J]) {
        let s = |v: &J, k: &str| v.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
        let names: Vec<(i64, Vec<String>)> = index
            .get("names")
            .and_then(|n| n.as_array())
            .map(|a| {
                a.iter()
                    .map(|e| {
                        let seq = e.get("seq").and_then(|x| x.as_i64()).unwrap_or(0);
                        let hs = e
                            .get("names")
                            .and_then(|x| x.as_array())
                            .map(|h| {
                                h.iter()
                                    .filter_map(|x| x.as_str().map(str::to_string))
                                    .collect()
                            })
                            .unwrap_or_default();
                        (seq, hs)
                    })
                    .collect()
            })
            .unwrap_or_default();
        for entry in valid {
            let file = s(entry, "file");
            let Some(data) = self.bytes(&file) else {
                continue;
            };
            let inline = file.starts_with("inline.");
            match carried_trace(&data, self.opts()) {
                Ok(trace) => {
                    let mut names_ok = trace.len() == names.len();
                    let mut carried_ok = names_ok;
                    let mut first_bad = String::new();
                    for (t, (seq, want)) in trace.iter().zip(&names) {
                        if t.seq != *seq || &t.names != want {
                            names_ok = false;
                            first_bad = format!("seq {}: names {:?}", t.seq, t.names);
                        }
                        let mut c = t.carried.clone();
                        c.sort();
                        let mut expect: Vec<String> = if inline { want.clone() } else { vec![] };
                        expect.sort();
                        if c != expect {
                            carried_ok = false;
                            if first_bad.is_empty() {
                                first_bad = format!("seq {}: C {:?}", t.seq, c);
                            }
                        }
                    }
                    self.ok(
                        names_ok,
                        format!("after every transaction of {file}, names(S) in table order is index.json's names"),
                        first_bad.clone(),
                    );
                    self.ok(
                        carried_ok,
                        format!(
                            "after every transaction of {file}, the carried set C is inline(S) ({})",
                            if inline { "names(S)" } else { "empty: out-of-band" }
                        ),
                        first_bad,
                    );
                }
                Err(e) => self.ok(
                    false,
                    format!("{file} validates with its carried set traced"),
                    e.to_string(),
                ),
            }
        }
        let bodies = index
            .get("dynamic_bodies")
            .and_then(|b| b.as_array())
            .cloned()
            .unwrap_or_default();
        for entry in bodies {
            let file = s(&entry, "file");
            let Some(bytes) = self.bytes(&file) else {
                self.ok(false, format!("{file} is readable"), "");
                continue;
            };
            self.ok(
                wire::sha256(&bytes).to_hex() == s(&entry, "sha256")
                    && Some(bytes.len() as u64) == entry.get("bytes").and_then(|v| v.as_u64()),
                format!("{file} hashes to its listed sha256 and has its listed length"),
                "",
            );
        }
        // Decision 10: the validator sabotage early-prune drops the records a transaction brings,
        // so inline.rs11 fails resource-missing at its first transaction with records.
        if !self.opts.early_prune {
            let inline = format!("inline.rs{}", self.version);
            if let Some(data) = self.bytes(&inline) {
                let got = validate_recording(
                    &data,
                    Options {
                        early_prune: true,
                        ..self.opts()
                    },
                );
                self.ok(
                    matches!(&got, Err(e) if e.code == "resource-missing"),
                    format!("sabotage early-prune: validateRecording({inline}) is rejected with \"resource-missing\""),
                    match got {
                        Ok(()) => "accepted".to_string(),
                        Err(e) => e.to_string(),
                    },
                );
            }
        }
    }
}

impl Suite<'_> {
    /// ID3: a golden lane (no v2 grant) at the suite's version as its /13 stream (golden-14:
    /// re-stamped; golden-13: itself).
    fn down13(&self, data: &[u8]) -> Result<Vec<u8>, Error> {
        if self.version >= 14 {
            item_meta::restamp(data, self.version, 13)
        } else {
            Ok(data.to_vec())
        }
    }

    /// ID3: golden-14's `rs13` twin of an item_meta lane, which validates at /13.
    fn rs13_twin(&mut self, entry: &J) -> Option<Vec<u8>> {
        let twin = entry.get("rs13").and_then(|x| x.as_str())?;
        let want = self.bytes(twin);
        let got = want.as_ref().map(|w| validate_recording(w, Options::new(13)));
        self.ok(
            matches!(got, Some(Ok(()))),
            format!("validateRecording({twin}, 13) is []"),
            match got {
                None => "file missing".to_string(),
                Some(Ok(())) => String::new(),
                Some(Err(e)) => e.to_string(),
            },
        );
        want
    }

    /// golden-13's own checks (render-stream-13.md "Validators and golden vectors", "As built
    /// (W13a)"): transcodes both ways against the /12 twins, the predict lane, the encoder's unit
    /// trace, both sabotages, and the failing seq of each invalid and corrupt vector.
    fn run_v13(&mut self, index: &J, valid: &[J]) {
        let s = |v: &J, k: &str| v.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
        let predict = index.get("predict").cloned().unwrap_or(J::Null);
        // The predict lane: decodes, validates, resolves to predict-resolved.json.
        let pfile = s(&predict, "file");
        if let Some(data) = self.decoded_check(&pfile, &s(&predict, "decoded")) {
            let got = validate_recording(&data, self.opts());
            self.ok(
                got.is_ok(),
                format!("validateRecording({pfile}) is []"),
                got.err().map(|e| e.to_string()).unwrap_or_default(),
            );
            let want = self.json(&s(&predict, "resolved"));
            match resolve_recording(&data, self.version, self.opts) {
                Ok((resolved, _)) => self.ok(
                    want.as_ref().is_some_and(|w| states_equal(&resolved, w)),
                    format!(
                        "resolveRecording({pfile}) deep-equals {} (excepted fields aside)",
                        s(&predict, "resolved")
                    ),
                    "",
                ),
                Err(e) => self.ok(
                    false,
                    format!("resolveRecording({pfile}) did not throw"),
                    e.to_string(),
                ),
            }
        }
        // Transcode /13 -> /12 equals the twin and /12 -> /13 the file, byte for byte; the
        // encoder's units equal index.json's predict_trace.
        let traces = index.get("predict_trace").cloned().unwrap_or(J::Null);
        let mut lanes: Vec<(String, String)> =
            valid.iter().map(|e| (s(e, "file"), s(e, "rs12"))).collect();
        lanes.push((pfile.clone(), s(&predict, "rs12")));
        for (f13, f12) in &lanes {
            let (Some(d13), Some(d12)) = (self.bytes(f13), self.bytes(f12)) else {
                self.ok(false, format!("{f13} and {f12} are readable"), "file missing");
                continue;
            };
            // ID3: golden-14's lanes go through the /13 chain (golden-13: unchanged).
            let d13 = match self.down13(&d13) {
                Ok(d) => d,
                Err(e) => {
                    self.ok(false, format!("transcode {f13} to /13"), e.to_string());
                    continue;
                }
            };
            let d13 = d13.as_slice();
            match crate::predict::to12(d13, false) {
                Ok(got) => self.ok(
                    got == d12,
                    format!("transcode {f13} to /12 equals {f12} byte for byte"),
                    format!("{} vs {} bytes", got.len(), d12.len()),
                ),
                Err(e) => self.ok(false, format!("transcode {f13} to /12"), e.to_string()),
            }
            let mut trace = Vec::new();
            match crate::predict::to13(&d12, false, Some(&mut trace)) {
                Ok(got) => {
                    self.ok(
                        got == d13,
                        format!("transcode {f12} to /13 equals {f13} byte for byte"),
                        format!("{} vs {} bytes", got.len(), d13.len()),
                    );
                    if let Some(want) = traces.get(f13.as_str()) {
                        let got: J = trace
                            .iter()
                            .map(|t| {
                                json!({"seq": t.seq, "units": t.units.iter().map(|u| json!({
                                    "block": u.block, "id": u.id, "order": u.order
                                })).collect::<Vec<_>>()})
                            })
                            .collect();
                        self.ok(
                            deep_equal(&got, want),
                            format!("the encoder's predicted units over {f12} are index.json's predict_trace[{f13}]"),
                            "",
                        );
                    }
                }
                Err(e) => self.ok(false, format!("transcode {f12} to /13"), e.to_string()),
            }
        }
        // Sabotage predict-stale (encoder): its output is the listed vector.
        let sab = index.get("sabotage").cloned().unwrap_or(J::Null);
        if let Some(st) = sab.get("predict-stale") {
            let vector = s(st, "vector");
            let p12 = self.bytes(&s(&predict, "rs12"));
            let want = self.bytes(&vector).and_then(|w| self.down13(&w).ok());
            let got = p12.as_deref().map(|d| crate::predict::to13(d, true, None));
            self.ok(
                matches!((&got, &want), (Some(Ok(g)), Some(w)) if g == w),
                format!("sabotage predict-stale: the encoder over {} writes {vector} byte for byte", s(&predict, "rs12")),
                "",
            );
        }
        // W13r: the writer sabotages zr-overrun and zr-short-run write their vectors, which fail
        // their codes at their seqs.
        for (name, zr) in [
            ("zr-overrun", crate::predict::ZrSabotage::Overrun),
            ("zr-short-run", crate::predict::ZrSabotage::ShortRun),
        ] {
            let Some(st) = sab.get(name) else {
                self.ok(false, format!("index.json lists sabotage {name}"), "missing");
                continue;
            };
            let vector = s(st, "vector");
            let p12 = self.bytes(&s(&predict, "rs12"));
            let want = self.bytes(&vector);
            let want13 = want.as_deref().and_then(|w| self.down13(w).ok());
            let got = p12
                .as_deref()
                .map(|d| crate::predict::to13_with(d, false, zr, None));
            self.ok(
                matches!((&got, &want13), (Some(Ok(g)), Some(w)) if g == w),
                format!("sabotage {name}: the encoder over {} writes {vector} byte for byte", s(&predict, "rs12")),
                "",
            );
            let (code, seq) = (s(st, "code"), st.get("seq").and_then(|x| x.as_i64()));
            let failed = want.as_deref().and_then(|d| first_failure(d, self.opts()));
            self.ok(
                matches!(&failed, Some((e, _, at)) if e.code == code && *at == seq),
                format!("sabotage {name}: validateRecording({vector}) fails \"{code}\" at seq {seq:?}"),
                failed.map(|(e, _, at)| format!("{e} (seq {at:?})")).unwrap_or_else(|| "accepted".into()),
            );
        }
        // W13r: zero-runs.json through the token codec alone.
        let zr_file = index
            .get("zero_runs")
            .map(|z| s(z, "file"))
            .unwrap_or_default();
        match self.json(&zr_file) {
            Some(cases) => self.check_zero_runs(&zr_file, &cases),
            None => self.ok(false, "the suite has zero-runs.json", "missing"),
        }
        // Sabotage no-predict-reset (decoder): each listed file fails predict-check at its seq.
        if !self.opts.no_predict_reset {
            if let Some(nr) = sab.get("no-predict-reset") {
                let code = s(nr, "code");
                for f in nr.get("fails").and_then(|x| x.as_array()).cloned().unwrap_or_default() {
                    let file = s(&f, "file");
                    let seq = f.get("seq").and_then(|x| x.as_i64());
                    let opts = Options {
                        no_predict_reset: true,
                        ..self.opts()
                    };
                    let got = self.bytes(&file).and_then(|d| first_failure(&d, opts));
                    self.ok(
                        matches!(&got, Some((e, _, at)) if e.code == code && *at == seq),
                        format!("sabotage no-predict-reset: validateRecording({file}) fails \"{code}\" at seq {seq:?}"),
                        got.map(|(e, _, at)| format!("{e} (seq {at:?})")).unwrap_or_else(|| "accepted".into()),
                    );
                }
            }
        }
        // Each invalid vector with a seq fails at that seq; the corrupt vectors at their record.
        for entry in index.get("invalid").and_then(|x| x.as_array()).cloned().unwrap_or_default() {
            let Some(seq) = entry.get("seq").and_then(|x| x.as_i64()) else {
                continue;
            };
            let file = s(&entry, "file");
            let opts = Options {
                // ID3: golden-14's /13 vector is read at its own version.
                version: entry
                    .get("version")
                    .and_then(|v| v.as_u64())
                    .map_or(self.version, |v| v as u8),
                item_meta: ask_of(&entry),
                ..self.opts()
            };
            let got = self.bytes(&file).and_then(|d| first_failure(&d, opts));
            self.ok(
                matches!(&got, Some((_, _, at)) if *at == Some(seq)),
                format!("validateRecording({file}) fails at transaction seq {seq}"),
                got.map(|(e, _, at)| format!("{e} (seq {at:?})")).unwrap_or_else(|| "accepted".into()),
            );
        }
        // TAG1: each item_meta vector fails at its record.
        for entry in index.get("invalid").and_then(|x| x.as_array()).cloned().unwrap_or_default() {
            let Some(ri) = entry.get("record_index").and_then(|x| x.as_u64()) else {
                continue;
            };
            let file = s(&entry, "file");
            let opts = Options {
                // ID3: golden-14's /13 vector is read at its own version.
                version: entry
                    .get("version")
                    .and_then(|v| v.as_u64())
                    .map_or(self.version, |v| v as u8),
                item_meta: ask_of(&entry),
                ..self.opts()
            };
            let got = self.bytes(&file).and_then(|d| first_failure(&d, opts));
            self.ok(
                matches!(&got, Some((_, at, _)) if *at == Some(ri as usize)),
                format!("validateRecording({file}) fails at record {ri}"),
                got.map(|(e, at, _)| format!("{e} (record {at:?})")).unwrap_or_else(|| "accepted".into()),
            );
        }
        self.run_item_meta(index);
        for entry in index.get("corrupt").and_then(|x| x.as_array()).cloned().unwrap_or_default() {
            let Some(ri) = entry.get("record_index").and_then(|x| x.as_u64()) else {
                continue;
            };
            let file = s(&entry, "file");
            let got = self.bytes(&file).and_then(|d| first_failure(&d, self.opts()));
            self.ok(
                matches!(&got, Some((_, at, _)) if *at == Some(ri as usize)),
                format!("validateRecording({file}) fails at record {ri}"),
                got.map(|(e, at, _)| format!("{e} (record {at:?})")).unwrap_or_else(|| "accepted".into()),
            );
        }
    }
}

impl Suite<'_> {
    /// golden-15's `hints` lane (render-stream-15.md "Validators and golden vectors").
    fn run_v15(&mut self, index: &J) {
        let s = |v: &J, k: &str| v.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
        let Some(h) = index.get("hints") else {
            self.ok(false, "index.json has a hints lane", "missing");
            return;
        };
        let (file, decoded, resolved) = (s(h, "file"), s(h, "decoded"), s(h, "resolved"));
        let Some(data) = self.decoded_check(&file, &decoded) else {
            return;
        };
        self.ok(
            wire::sha256(&data).to_hex() == s(h, "sha256"),
            format!("{file} hashes to its listed sha256"),
            "",
        );
        let want: Vec<String> = h
            .get("hints_at_end")
            .and_then(|x| x.as_array())
            .map(|a| {
                a.iter()
                    .filter_map(|x| x.as_str().map(str::to_string))
                    .collect()
            })
            .unwrap_or_default();
        match hints_at_end(&data, self.opts()) {
            Ok(got) => self.ok(
                got == want,
                format!("validateRecording({file}) is [] and its hints after the last record are hints_at_end"),
                format!("{got:?}"),
            ),
            Err(e) => self.ok(false, format!("validateRecording({file}) is []"), e.to_string()),
        }
        match (
            resolve_recording(&data, self.version, self.opts),
            self.json(&resolved),
        ) {
            (Ok((got, resources)), Some(expected)) => {
                self.ok(
                    states_equal(&got, &expected),
                    format!(
                        "resolveRecording({file}) deep-equals {resolved} (excepted fields aside)"
                    ),
                    "",
                );
                self.ok(
                    states_equal(&resources, &J::Array(vec![])),
                    format!("resolveRecording({file}).resources is []"),
                    "",
                );
            }
            (Err(e), _) => self.ok(
                false,
                format!("resolveRecording({file}) did not throw"),
                e.to_string(),
            ),
            (_, None) => self.ok(false, format!("{resolved} is readable JSON"), ""),
        }
        let rs14 = s(h, "rs14");
        let got = self
            .bytes(&rs14)
            .map(|d| validate_recording(&d, Options::new(14)));
        self.ok(
            matches!(got, Some(Ok(()))),
            format!("validateRecording({rs14}, 14) is []"),
            match got {
                None => "file missing".to_string(),
                Some(Ok(())) => String::new(),
                Some(Err(e)) => e.to_string(),
            },
        );
    }
}

impl Suite<'_> {
    /// golden-16's `viewports` lane (render-stream-16.md "Validators and golden vectors").
    fn run_v16(&mut self, index: &J) {
        let s = |v: &J, k: &str| v.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
        let Some(h) = index.get("viewports") else {
            self.ok(false, "index.json has a viewports lane", "missing");
            return;
        };
        let (file, decoded, resolved) = (s(h, "file"), s(h, "decoded"), s(h, "resolved"));
        let Some(data) = self.decoded_check(&file, &decoded) else {
            return;
        };
        self.ok(
            wire::sha256(&data).to_hex() == s(h, "sha256"),
            format!("{file} hashes to its listed sha256"),
            "",
        );
        let got = validate_recording(&data, self.opts());
        self.ok(
            got.is_ok(),
            format!("validateRecording({file}) is []"),
            got.err().map(|e| e.to_string()).unwrap_or_default(),
        );
        match (
            resolve_recording(&data, self.version, self.opts),
            self.json(&resolved),
        ) {
            (Ok((got, resources)), Some(expected)) => {
                self.ok(
                    states_equal(&got, &expected),
                    format!(
                        "resolveRecording({file}) deep-equals {resolved} (excepted fields aside)"
                    ),
                    "",
                );
                self.ok(
                    states_equal(&resources, &J::Array(vec![])),
                    format!("resolveRecording({file}).resources is []"),
                    "",
                );
            }
            (Err(e), _) => self.ok(
                false,
                format!("resolveRecording({file}) did not throw"),
                e.to_string(),
            ),
            (_, None) => self.ok(false, format!("{resolved} is readable JSON"), ""),
        }
    }
}

/// /15: validates `data` and returns the hashes hinted after its last record, sorted.
pub fn hints_at_end(data: &[u8], opts: Options) -> Result<Vec<String>, Error> {
    let spans = wire::split_records(data, opts.version)?;
    let first = spans
        .first()
        .ok_or_else(|| Error::new("missing-session", "the recording has no records"))?;
    let mut v = Validator::new(first.bytes(data), first.offset, opts)?;
    for r in &spans[1..] {
        v.accept(r.bytes(data), r.offset)?;
    }
    v.finish()?;
    let mut out: Vec<String> = v.hints().map(|h| h.hash.to_hex()).collect();
    out.sort();
    Ok(out)
}

/// TAG1: an index entry's validator ask (`item_meta`: a request object, `"none"`, or absent).
fn ask_of(entry: &J) -> ItemMetaAsk {
    match entry.get("item_meta") {
        None | Some(J::Null) => ItemMetaAsk::Unknown,
        Some(J::String(s)) if s == "none" => ItemMetaAsk::NotAsked,
        Some(v) => ItemMetaRequest::from_json(v)
            .map(ItemMetaAsk::Asked)
            // A malformed request in the index fails every check that reads it.
            .unwrap_or(ItemMetaAsk::NotAsked),
    }
}

/// TAG1: the item_meta dump ([`ItemMetaDump`]) of a whole recording, or its first error.
pub fn item_meta_dump(data: &[u8], opts: Options) -> Result<J, Error> {
    let records = wire::split_records(data, opts.version)?;
    let first = records
        .first()
        .ok_or_else(|| Error::new("missing-session", "the recording has no records"))?;
    let mut v = Validator::new(first.bytes(data), first.offset, opts)?;
    let mut dump = ItemMetaDump::default();
    for r in &records[1..] {
        let a = v.accept(r.bytes(data), r.offset)?;
        dump.observe(&v, a);
    }
    v.finish()?;
    Ok(dump.to_json(v.item_meta()))
}

impl Suite<'_> {
    /// golden-13's `item_meta_valid` lanes validate
    /// clean under their ask and as a recording, dump to their `dump`, and transcode to their
    /// `rs12` (the item_meta records dropped).
    fn run_item_meta(&mut self, index: &J) {
        let s = |v: &J, k: &str| v.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
        for entry in index
            .get("item_meta_valid")
            .and_then(|x| x.as_array())
            .cloned()
            .unwrap_or_default()
        {
            let (name, file) = (s(&entry, "name"), s(&entry, "file"));
            let Some(data) = self.bytes(&file) else {
                self.ok(false, format!("{name}: {file} is readable"), "file missing");
                continue;
            };
            let ask = ask_of(&entry);
            let asked = Options {
                item_meta: ask,
                ..self.opts()
            };
            let got = validate_recording(&data, asked.clone());
            self.ok(
                got.is_ok(),
                format!("{name}: validateRecording({file}, item_meta asked) is []"),
                got.err().map(|e| e.to_string()).unwrap_or_default(),
            );
            let got = validate_recording(&data, self.opts());
            self.ok(
                got.is_ok(),
                format!("{name}: validateRecording({file}) (a recording) is []"),
                got.err().map(|e| e.to_string()).unwrap_or_default(),
            );
            if let Some(sha) = entry.get("sha256").and_then(|x| x.as_str()) {
                self.ok(
                    wire::sha256(&data).to_hex() == sha,
                    format!("{name}: {file} hashes to its sha256"),
                    "",
                );
            }
            if let Some(want) = entry.get("dump") {
                match item_meta_dump(&data, asked) {
                    Ok(got) => self.ok(
                        deep_equal(&got, want),
                        format!("{name}: the item_meta table of {file} is index.json's dump"),
                        got.to_string(),
                    ),
                    Err(e) => self.ok(false, format!("{name}: item_meta dump of {file}"), e.to_string()),
                }
            }
            // ID3: a golden-14 lane reaches /12 through its /13 twin (which may drop v2 columns).
            let twin = self.rs13_twin(&entry);
            let rs12 = s(&entry, "rs12");
            if !rs12.is_empty() {
                let want = self.bytes(&rs12);
                let d13 = if self.version >= 14 { twin.unwrap_or_default() } else { data };
                match crate::predict::to12(&d13, false) {
                    Ok(got) => self.ok(
                        want.as_deref() == Some(&got[..]),
                        format!("{name}: transcode {file} to /12 drops its item_meta records: {rs12} byte for byte"),
                        "",
                    ),
                    Err(e) => self.ok(false, format!("{name}: transcode {file} to /12"), e.to_string()),
                }
            }
        }
    }
}

/// The first error validating `data`, with the failing record's index and (for a transaction
/// whose meta parses) its seq; `None` when it validates.
pub fn first_failure(data: &[u8], opts: Options) -> Option<(Error, Option<usize>, Option<i64>)> {
    let records = match wire::split_records(data, opts.version) {
        Ok(r) => r,
        Err(e) => return Some((e, None, None)),
    };
    let first = records.first()?;
    let mut v = match Validator::new(first.bytes(data), first.offset, opts) {
        Ok(v) => v,
        Err(e) => return Some((e, Some(0), None)),
    };
    for (i, r) in records.iter().enumerate().skip(1) {
        if let Err(e) = v.accept(r.bytes(data), r.offset) {
            let rec = r.bytes(data);
            let seq = wire::frame(rec, r.offset)
                .ok()
                .and_then(|f| serde_json::from_slice::<J>(f.meta).ok())
                .filter(|m| m.get("type").and_then(|t| t.as_str()) == Some("transaction"))
                .and_then(|m| m.get("seq").and_then(|s| s.as_i64()));
            return Some((e, Some(i), seq));
        }
    }
    v.finish().err().map(|e| (e, None, None))
}

/// One accepted transaction's /11 resource view (`carried_trace`).
pub struct CarriedStep {
    pub seq: i64,
    /// names(S) in table order, hex.
    pub names: Vec<String>,
    /// The carried set C after the transaction's prune, hex (unordered).
    pub carried: Vec<String>,
}

/// Validates a /11 recording and records names(S) and C after every transaction.
pub fn carried_trace(data: &[u8], opts: Options) -> Result<Vec<CarriedStep>, Error> {
    let records = wire::split_records(data, opts.version)?;
    let first = records
        .first()
        .ok_or_else(|| Error::new("missing-session", "the recording has no records"))?;
    let mut v = Validator::new(first.bytes(data), first.offset, opts)?;
    let mut out = Vec::new();
    for r in &records[1..] {
        if v.accept(r.bytes(data), r.offset)? == Accepted::Transaction {
            let names = crate::validate::names_in_table_order(v.state());
            let hex = |h: &crate::state::Hash| h.to_hex();
            debug_assert_eq!(names.len(), v.names_len());
            out.push(CarriedStep {
                seq: v.state().seq,
                names: names.iter().map(hex).collect(),
                carried: v.carried().map(hex).collect(),
            });
        }
    }
    v.finish()?;
    Ok(out)
}

/// Payloads named in metadata but supplied by the replay store. Visit wire records in
/// order, including advisory records, so the list preserves first use.
fn replay_references(decoded: &J) -> Vec<(&str, u64)> {
    fn visit<'a>(value: &'a J, add: &mut impl FnMut(&'a str, u64)) {
        match value {
            J::Object(fields) => {
                if let (Some(hash), Some(bytes)) =
                    (value["hash"].as_str(), value["payload_bytes"].as_u64())
                {
                    add(hash, bytes);
                }
                for child in fields.values() {
                    visit(child, add);
                }
            }
            J::Array(values) => {
                for child in values {
                    visit(child, add);
                }
            }
            _ => {}
        }
    }

    let records = decoded["records"].as_array().unwrap();
    let carried: BTreeSet<_> = records
        .iter()
        .filter(|r| r["meta"]["type"] == "resource")
        .filter_map(|r| r["meta"]["hash"].as_str())
        .collect();
    let mut references = Vec::new();
    for record in records {
        visit(&record["meta"], &mut |hash, bytes| {
            if !carried.contains(hash) {
                references.push((hash, bytes));
            }
        });
    }
    references
}

fn golden_hex(value: &J) -> Vec<u8> {
    let text = value.as_str().unwrap();
    assert_eq!(text.len() % 2, 0, "odd-length golden hex");
    (0..text.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&text[i..i + 2], 16).unwrap())
        .collect()
}

fn payload_check(parser: &str, data: &[u8], version: u8) -> Result<(), Error> {
    match parser {
        "gom1" => payload::decode_opacity(data)
            .map(|_| ())
            .map_err(Into::into),
        "grm" => payload::decode_mesh(data).map(|_| ()),
        "grp" => payload::decode_shader(data).map(|_| ()),
        "grt" => payload::decode_texture_v(data, version).map(|_| ()),
        "ktx2" => payload::decode_ktx2(data).map(|_| ()),
        _ => Err(Error::new(
            "golden-index",
            format!("unknown payload parser {parser}"),
        )),
    }
}

fn coded_matches(data: &[u8], recording: &[u8], mode: &str, version: u8) -> Result<(), Error> {
    use crate::coding::{split_messages, LiveDecoder, Outcome};
    let messages = split_messages(data)?;
    let records = wire::split_records(recording, version)?;
    if messages.len() != records.len() {
        return Err(Error::new(
            "golden-coding",
            format!("{} messages for {} records", messages.len(), records.len()),
        ));
    }
    let mut decoder = LiveDecoder::new(true, 1 << 24);
    for (i, (message, span)) in messages.iter().zip(records.iter()).enumerate() {
        let expected = if i == 0 {
            &recording[..span.offset + span.byte_length]
        } else {
            span.bytes(recording)
        };
        if decoder.decode(message)? != Outcome::Decoded || decoder.output() != expected {
            return Err(Error::new("golden-coding", format!("message {i} differs")));
        }
    }
    if !matches!(mode, "zstd-base" | "zstd") || (mode == "zstd" && decoder.stats.prefixed != 0) {
        return Err(Error::new(
            "golden-coding",
            format!("unexpected coding for {mode}"),
        ));
    }
    Ok(())
}

impl Suite<'_> {
    fn indexed_bytes(&mut self, entry: &J) -> Option<Vec<u8>> {
        let file = entry["file"].as_str().unwrap();
        let data = self.bytes(file);
        let digest = data.as_ref().map(|bytes| wire::sha256(bytes).to_hex());
        let detail = match &digest {
            Some(digest) => format!("expected {}, got {digest}", entry["sha256"]),
            None => "file missing".to_string(),
        };
        self.ok(
            digest.as_deref() == entry["sha256"].as_str() && digest.is_some(),
            format!("{file} SHA-256"),
            detail,
        );
        data
    }

    fn indexed_json(&mut self, entry: &J) -> Option<J> {
        let result = serde_json::from_slice(&self.indexed_bytes(entry)?);
        match result {
            Ok(value) => Some(value),
            Err(e) => {
                self.ok(
                    false,
                    format!("{} is readable JSON", entry["file"]),
                    e.to_string(),
                );
                None
            }
        }
    }

    fn run_v24(&mut self, index: &J) {
        let mut store = BTreeMap::new();
        for entry in index["store"].as_array().unwrap() {
            let file = entry["file"].as_str().unwrap();
            let Some(data) = self.indexed_bytes(entry) else {
                continue;
            };
            let digest = wire::sha256(&data).to_hex();
            let (name, parser) = file.rsplit_once('.').unwrap_or((file, ""));
            if name.strip_prefix("sha256/") != Some(digest.as_str()) {
                self.ok(false, format!("{file} is stored under its digest"), digest);
                continue;
            }
            let result = payload_check(parser, &data, self.version);
            if result.is_ok() {
                store.insert(digest, data.len() as u64);
            }
            self.ok(
                result.is_ok(),
                format!("{file} decodes as {parser}"),
                result.err().map_or_else(String::new, |e| e.to_string()),
            );
        }
        for entry in index["valid"].as_array().unwrap() {
            let file = entry["file"].as_str().unwrap();
            let Some(data) = self.indexed_bytes(entry) else {
                continue;
            };
            let mut opts = self.opts();
            if let Some(request) = entry.get("item_meta_asked") {
                let asked = ItemMetaRequest::from_json(request);
                match asked {
                    Ok(asked) => opts.item_meta = ItemMetaAsk::Asked(asked),
                    Err(e) => self.ok(false, format!("{file} item metadata request"), e),
                }
            }
            let result = validate_recording(&data, opts.clone());
            self.ok(
                result.is_ok(),
                format!("{file} validates"),
                result.err().map_or_else(String::new, |e| e.to_string()),
            );
            let expected = self.indexed_json(&entry["decoded"]);
            match canon::decoded_recording(&data, self.version) {
                Ok(decoded) => {
                    if let Some(expected) = expected {
                        self.ok(
                            deep_equal(&decoded, &expected),
                            format!("{file} matches its decoded companion"),
                            "",
                        );
                    }
                    self.check_replay_store(file, &decoded, &entry["store"], &store);
                }
                Err(e) => self.ok(false, format!("{file} decodes"), e.to_string()),
            }
            let expected = self.indexed_json(&entry["resolved"]);
            match resolve_with_options(&data, opts) {
                Ok((resolved, _)) => {
                    if let Some(expected) = expected {
                        self.ok(
                            deep_equal(&resolved, &expected),
                            format!("{file} matches its resolved companion"),
                            "",
                        );
                    }
                }
                Err(e) => self.ok(false, format!("{file} resolves"), e.to_string()),
            }
        }
        for group in ["invalid", "contextual_invalid"] {
            for entry in index[group].as_array().unwrap() {
                let file = entry["file"].as_str().unwrap();
                let Some(data) = self.indexed_bytes(entry) else {
                    continue;
                };
                let mut opts = self.opts();
                if group == "contextual_invalid" {
                    self.ok(
                        entry["item_meta_asked"] == "none",
                        format!("{file} item metadata request"),
                        "",
                    );
                    opts.item_meta = ItemMetaAsk::NotAsked;
                }
                let code = entry["error"].as_str().unwrap();
                // Decode every vector at /24, including the recording stamped with /23 magic.
                let result = validate_recording(&data, opts);
                self.ok(
                    result.as_ref().is_err_and(|e| e.code == code),
                    format!("{file} rejects with {code}"),
                    result
                        .err()
                        .map_or_else(|| "accepted".into(), |e| e.to_string()),
                );
            }
        }
        self.run_v24_standalone(index);
    }

    fn check_replay_store(
        &mut self,
        file: &str,
        decoded: &J,
        expected: &J,
        store: &BTreeMap<String, u64>,
    ) {
        let references = replay_references(decoded);
        let mut seen = BTreeSet::new();
        let ordered: Vec<_> = references
            .iter()
            .map(|&(hash, _)| hash)
            .filter(|&hash| seen.insert(hash))
            .collect();
        self.ok(
            json!(ordered) == *expected,
            format!("{file} matches its indexed store references"),
            "",
        );
        let missing: BTreeSet<_> = references
            .into_iter()
            .filter(|(hash, bytes)| store.get(*hash) != Some(bytes))
            .collect();
        self.ok(
            missing.is_empty(),
            format!("{file} resolves its store references"),
            format!("missing payload or wrong length: {missing:?}"),
        );
    }

    fn check_zero_runs(&mut self, file: &str, cases: &J) {
        use crate::predict::{zr_decode, zr_encode, ZrSabotage};
        for case in cases["valid"].as_array().unwrap() {
            let (plain, coded) = (golden_hex(&case["plain"]), golden_hex(&case["coded"]));
            let (mut encoded, mut decoded) = (Vec::new(), Vec::new());
            zr_encode(&plain, ZrSabotage::None, &mut encoded);
            let result = zr_decode(&coded, plain.len() as u64, &mut decoded, &|| "case".into());
            self.ok(
                encoded == coded && result.is_ok() && decoded == plain,
                format!("{file} {} round-trips", case["coded"]),
                result.err().map_or_else(String::new, |e| e.to_string()),
            );
        }
        for case in cases["invalid"].as_array().unwrap() {
            let code = case["code"].as_str().unwrap();
            let result = zr_decode(
                &golden_hex(&case["coded"]),
                case["length"].as_u64().unwrap(),
                &mut Vec::new(),
                &|| "case".into(),
            );
            self.ok(
                result.as_ref().is_err_and(|e| e.code == code),
                format!("{file} {} rejects with {code}", case["coded"]),
                result
                    .err()
                    .map_or_else(|| "accepted".into(), |e| e.to_string()),
            );
        }
    }

    fn run_v24_standalone(&mut self, index: &J) {
        for entry in index["payload_invalid"].as_array().unwrap() {
            let file = entry["file"].as_str().unwrap();
            let Some(data) = self.indexed_bytes(entry) else {
                continue;
            };
            let code = entry["error"].as_str().unwrap();
            let result = payload_check(entry["parser"].as_str().unwrap(), &data, self.version);
            self.ok(
                result.as_ref().is_err_and(|e| e.code == code),
                format!("{file} rejects with {code}"),
                result
                    .err()
                    .map_or_else(|| "accepted".into(), |e| e.to_string()),
            );
        }
        for entry in index["records"].as_array().unwrap() {
            let file = entry["file"].as_str().unwrap();
            let Some(data) = self.indexed_bytes(entry) else {
                continue;
            };
            match canon::decoded_record(&data, 0, self.version) {
                Ok(record) => {
                    let meta = &record["meta"];
                    let decoded = json!({"meta": meta, "blocks": record["blocks"]});
                    self.ok(
                        meta["type"] == entry["type"]
                            && ["seq", "frame", "t_us"]
                                .iter()
                                .all(|key| meta[key] == entry["association"][key])
                            && deep_equal(&decoded, &entry["decoded"]),
                        format!("{file} matches its decoded record and association"),
                        "",
                    );
                }
                Err(e) => self.ok(false, format!("{file} decodes"), e.to_string()),
            }
        }
        for group in ["valid", "invalid"] {
            for entry in index["control"][group].as_array().unwrap() {
                // Capture owns hello and transport control acceptance. Check the indexed
                // metadata here without implementing a second transport parser.
                let Some(control) = self.indexed_json(entry) else {
                    continue;
                };
                let parser = if control["type"] == "hello" {
                    "hello"
                } else {
                    "control"
                };
                let accepted = group == "valid";
                self.ok(
                    control["type"].is_string()
                        && entry["parser"] == parser
                        && entry["accepted"] == accepted
                        && (!accepted
                            || parser != "hello"
                            || control["protocol"] == index["protocol"]),
                    format!("{} matches its control metadata", entry["file"]),
                    "",
                );
            }
        }
        for entry in index["dynamic"].as_array().unwrap() {
            self.indexed_bytes(entry);
        }
        if let Some(cases) = self.indexed_json(&index["predictor"]) {
            self.check_zero_runs(index["predictor"]["file"].as_str().unwrap(), &cases);
        }
        if let Some(cases) = self.indexed_json(&index["quantization"]) {
            for case in cases["vectors"].as_array().unwrap() {
                let format = case["format"].as_str().unwrap();
                let width = case["width"].as_u64().unwrap() as u32;
                let height = case["height"].as_u64().unwrap() as u32;
                let bytes = golden_hex(&case["data_hex"]);
                let result = crate::apply::payloads::texture_rgba8(format, width, height, &bytes);
                self.ok(
                    result
                        .as_ref()
                        .is_ok_and(|pixels| wire::hex(&pixels.rgba) == case["rgba_hex"]),
                    format!(
                        "float-quantize.json {} matches its RGBA8 bytes",
                        case["name"]
                    ),
                    result.err().unwrap_or_default(),
                );
            }
        }
        for entry in index["coding"].as_array().unwrap() {
            let file = entry["file"].as_str().unwrap();
            let Some(data) = self.indexed_bytes(entry) else {
                continue;
            };
            let recording = entry["recording"].as_str().unwrap();
            let result = self
                .bytes(recording)
                .ok_or_else(|| Error::new("golden-coding", format!("{recording} missing")))
                .and_then(|bytes| {
                    coded_matches(&data, &bytes, entry["mode"].as_str().unwrap(), self.version)
                });
            self.ok(
                result.is_ok(),
                format!("{file} decodes to {recording}"),
                result.err().map_or_else(String::new, |e| e.to_string()),
            );
        }
    }
}

/// Runs one golden directory (`golden-<version>`), reading `golden-<version>/...` through `read`.
pub fn run_golden(version: u8, read: ReadFn, opts: GoldenOptions) -> Vec<Check> {
    let dir = format!("golden-{version}");
    let mut suite = Suite {
        label: dir.clone(),
        dir: dir.clone(),
        version,
        read,
        opts,
        checks: Vec::new(),
    };
    match suite.json("index.json") {
        Some(index) if version == 24 => suite.run_v24(&index),
        Some(index) if version >= 21 => {
            for kind in ["valid", "invalid"] {
                for entry in index[kind].as_array().into_iter().flatten() {
                    let file = entry["file"].as_str().unwrap();
                    let Some(data) = suite.bytes(file) else { suite.ok(false, file, "missing"); continue; };
                    suite.ok(wire::sha256(&data).to_hex() == entry["sha256"], format!("{file} hash"), "SHA-256");
                    let error = entry["error"].as_str();
                    // A bad-magic vector names the version stamped on the file. Decode it as
                    // the suite's version to check that the foreign magic is refused.
                    let v = if error == Some("bad-magic") {
                        version
                    } else {
                        entry["version"].as_u64().unwrap_or(u64::from(version)) as u8
                    };
                    let result = validate_recording(&data, Options::new(v));
                    suite.ok(if kind == "valid" { result.is_ok() } else {
                        result.as_ref().is_err_and(|e| Some(e.code) == error)
                    }, file, format!("{result:?}"));
                }
            }
            for entry in index["store"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap();
                let ok = suite.bytes(file).is_some_and(|data| {
                    wire::sha256(&data).to_hex() == entry["sha256"]
                });
                suite.ok(ok, format!("{file} hash"), "SHA-256");
            }
        }
        Some(index) if version == 20 => {
            for entry in index["opacity_payloads"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap();
                let Some(bytes) = suite.bytes(file) else {
                    suite.ok(false, file, "missing");
                    continue;
                };
                suite.ok(wire::sha256(&bytes).to_hex() == entry["sha256"],
                    format!("{file} hash"), "SHA-256");
                let map = payload::decode_opacity(&bytes);
                suite.ok(map.as_ref().is_ok_and(|m|
                    json!(m.width) == entry["width"] && json!(m.height) == entry["height"]
                        && json!(m.cell_log2) == entry["cell_log2"] && json!(m.flags) == entry["flags"]),
                    file, format!("{map:?}"));
            }
            for entry in index["payload_invalid"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap();
                let Some(bytes) = suite.bytes(file) else {
                    suite.ok(false, file, "missing");
                    continue;
                };
                let result = payload::decode_opacity(&bytes);
                suite.ok(result.as_ref().is_err_and(|e| e.code() == entry["error"].as_str().unwrap()),
                    file, format!("{result:?}"));
            }
            for entry in index["valid"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap();
                let Some(bytes) = suite.bytes(file) else {
                    suite.ok(false, file, "missing");
                    continue;
                };
                suite.ok(wire::sha256(&bytes).to_hex() == entry["sha256"],
                    format!("{file} hash"), "SHA-256");
                let result = validate_recording(&bytes, suite.opts());
                suite.ok(result.is_ok(), file, format!("{result:?}"));
                let result = canon::decoded_recording(&bytes, 20);
                suite.ok(result.is_ok(), format!("{file} decoded"), format!("{:?}", result.err()));
                let result = resolve_recording(&bytes, 20, suite.opts);
                suite.ok(result.as_ref().is_ok_and(|(j, _)| {
                    let variant = &j["transactions"][0]["state"]["textures"][0]["variants"][0];
                    variant.get("opacity").is_some() == (file != "without-opacity.rs20")
                }), format!("{file} resolved opacity"), format!("{:?}", result.as_ref().err()));
                if file == "release-opacity.rs20" {
                    let trace = carried_trace(&bytes, suite.opts()).unwrap();
                    let map = wire::sha256(&suite.bytes("payloads/opaque.gom1").unwrap()).to_hex();
                    suite.ok(trace.len() == 2 && trace[0].names.contains(&map)
                        && trace[0].carried.contains(&map) && !trace[1].names.contains(&map)
                        && !trace[1].carried.contains(&map), "opacity lifetime", "names and carried pruning");
                }
            }
            for entry in index["invalid"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap();
                let Some(bytes) = suite.bytes(file) else {
                    suite.ok(false, file, "missing");
                    continue;
                };
                let result = validate_recording(&bytes, Options::new(entry["version"].as_u64().unwrap() as u8));
                suite.ok(result.as_ref().is_err_and(|e| e.code == entry["error"].as_str().unwrap()),
                    file, format!("{result:?}"));
            }
        }
        Some(index) if version == 19 => {
            for entry in index["valid"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap();
                let Some(data) = suite.bytes(file) else {
                    suite.ok(false, file, "missing");
                    continue;
                };
                suite.ok(
                    wire::sha256(&data).to_hex() == entry["sha256"].as_str().unwrap(),
                    format!("{file} sha256"),
                    "digest",
                );
                if entry["record_only"] == true {
                    let result = canon::decoded_record(&data, 0, 19);
                    suite.ok(
                        result.is_ok(),
                        file,
                        result
                            .as_ref()
                            .err()
                            .map(ToString::to_string)
                            .unwrap_or_default(),
                    );
                    if let Some(want) = entry["decoded"].as_str().and_then(|name| suite.json(name))
                    {
                        if let Ok(got) = result {
                            suite.ok(
                                got["meta"] == want["meta"]
                                    && got["blocks"][0].as_array().map_or(
                                        want["tween_f32"] == json!([]),
                                        |v| {
                                            want["tween_f32"].as_array().is_some_and(|w| {
                                                v.len() == w.len()
                                                    && v.iter()
                                                        .zip(w)
                                                        .all(|(a, b)| a.as_f64() == b.as_f64())
                                            })
                                        },
                                    ),
                                format!("{file} decoded"),
                                "decoded companion",
                            );
                        }
                    }
                } else {
                    let result = validate_recording(&data, suite.opts());
                    suite.ok(
                        result.is_ok(),
                        file,
                        result.err().map(|e| e.to_string()).unwrap_or_default(),
                    );
                    let decoded = canon::decoded_recording(&data, 19);
                    suite.ok(
                        decoded
                            .as_ref()
                            .is_ok_and(|j| j["schema"] == "render-stream-19-decoded/1"),
                        format!("{file} decoded form"),
                        "schema and reconstructed blocks",
                    );
                    let resolved = resolve_recording(&data, 19, suite.opts);
                    suite.ok(
                        resolved
                            .as_ref()
                            .is_ok_and(|(j, _)| j["schema"] == "render-stream-19-resolved/1"),
                        format!("{file} resolved form"),
                        "host state only",
                    );
                    if let Some(name) = entry["to18"].as_str() {
                        let expected = suite.bytes(name).unwrap();
                        let down = crate::tweens::to18_from19(&data);
                        suite.ok(
                            down.as_ref().is_ok_and(|d| *d == expected),
                            format!("{file} to18 bytes"),
                            down.as_ref()
                                .err()
                                .map(ToString::to_string)
                                .unwrap_or_default(),
                        );
                        suite.ok(
                            down.as_ref()
                                .is_ok_and(|d| validate_recording(d, Options::new(18)).is_ok()),
                            format!("{file} to18 validation"),
                            "/18 validation",
                        );
                    }
                }
            }
            for entry in index["invalid"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap();
                let Some(data) = suite.bytes(file) else {
                    suite.ok(false, file, "missing");
                    continue;
                };
                let version = entry["version"].as_u64().unwrap_or(19) as u8;
                let result = if entry["record_only"] == true {
                    crate::tweens::decode_version(&data, 0, version, &mut Default::default())
                        .and_then(|r| {
                            let a = &entry["association"];
                            if a.is_object()
                                && (a["seq"] != r.seq
                                    || a["frame"] != r.frame
                                    || a["t_us"] != r.time)
                            {
                                Err(Error::new(
                                    "tween-association",
                                    "golden associated picture mismatch",
                                ))
                            } else {
                                Ok(())
                            }
                        })
                } else {
                    validate_recording(&data, Options::new(version))
                };
                suite.ok(
                    result
                        .as_ref()
                        .is_err_and(|e| e.code == entry["error"].as_str().unwrap()),
                    file,
                    result
                        .err()
                        .map(|e| e.to_string())
                        .unwrap_or_else(|| "accepted invalid vector".into()),
                );
            }
        }
        Some(index) if version == 17 => {
            for entry in index["valid"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap_or_default().to_string();
                let Some(bytes) = suite.bytes(&file) else {
                    suite.ok(false, file, "missing");
                    continue;
                };
                if entry["record_only"] == true {
                    suite.ok(
                        crate::meta::decode_record(
                            &bytes,
                            0,
                            17,
                            &mut Default::default(),
                            &mut Default::default(),
                        )
                        .is_ok(),
                        file,
                        "record decode",
                    );
                } else {
                    suite.ok(
                        validate_recording(&bytes, suite.opts()).is_ok(),
                        &file,
                        "recording validation",
                    );
                    if let Some(old) = entry["rs16"].as_str().and_then(|name| suite.bytes(name)) {
                        let down = crate::item_meta::restamp(&bytes, 17, 16);
                        suite.ok(
                            down.as_ref().is_ok_and(|d| *d == old),
                            file,
                            "/16 byte identity",
                        );
                    }
                }
            }
            for entry in index["invalid"].as_array().into_iter().flatten() {
                let file = entry["file"].as_str().unwrap();
                let Some(data) = suite.bytes(file) else {
                    suite.ok(false, file, "missing");
                    continue;
                };
                let version = entry["version"].as_u64().unwrap_or(17) as u8;
                let result = if entry["record_only"] == true {
                    crate::tweens::decode_version(&data, 0, version, &mut Default::default())
                        .and_then(|r| {
                            let a = &entry["association"];
                            if a.is_object()
                                && (a["seq"] != r.seq
                                    || a["frame"] != r.frame
                                    || a["t_us"] != r.time)
                            {
                                Err(Error::new(
                                    "tween-association",
                                    "golden associated picture mismatch",
                                ))
                            } else {
                                Ok(())
                            }
                        })
                } else {
                    validate_recording(&data, Options::new(version))
                };
                suite.ok(
                    result
                        .as_ref()
                        .is_err_and(|e| e.code == entry["error"].as_str().unwrap()),
                    file,
                    result
                        .err()
                        .map(|e| e.to_string())
                        .unwrap_or_else(|| "accepted invalid vector".into()),
                );
            }
        }
        Some(mut index) => {
            // golden-13 is golden-12's content: its names(S) and inline resources are
            // golden-12's (render-stream-13.md "Forms and transcode").
            if version >= 13 {
                if let Some(J::Object(i12)) = suite.json("../golden-12/index.json") {
                    for k in ["names", "inline_resources"] {
                        if index.get(k).is_none() {
                            if let (Some(v), J::Object(m)) = (i12.get(k), &mut index) {
                                m.insert(k.to_string(), v.clone());
                            }
                        }
                    }
                }
            }
            if version == 18 {
                for entry in index["valid"].as_array().into_iter().flatten() {
                    let file = entry["file"].as_str().unwrap();
                    if let Some(data) = suite.bytes(file) {
                        let result = validate_recording(&data, suite.opts());
                        suite.ok(
                            result.is_ok(),
                            format!("validateRecording({file}) is []"),
                            result.err().map(|e| e.to_string()).unwrap_or_default(),
                        );
                    }
                }
                for entry in index["invalid"].as_array().into_iter().flatten() {
                    let options = Options {
                        version: entry["version"].as_u64().unwrap() as u8,
                        ..suite.opts()
                    };
                    suite.expect_code_opts(
                        entry["file"].as_str().unwrap(),
                        entry["code"].as_str().unwrap(),
                        "validateRecording",
                        options,
                    );
                }
            } else {
                suite.run(&index)
            }
        }
        None => suite.ok(false, "index.json is readable", ""),
    }
    suite.checks
}

/// Every supported golden version (or one), plus the cross-version `bad-magic` checks.
pub fn run_all(read: ReadFn, only: Option<u8>, opts: GoldenOptions) -> Vec<Check> {
    let mut checks = Vec::new();
    for v in 2..=wire::LATEST {
        if only.is_none_or(|o| o == v) {
            checks.extend(run_golden(v, read, opts));
        }
    }
    // A /N decode refuses the neighbouring versions' magic.
    for (file_v, as_v) in [
        (3u8, 2u8),
        (2, 3),
        (4, 3),
        (3, 4),
        (5, 4),
        (4, 5),
        (6, 5),
        (5, 6),
        (6, 7),
        (8, 7),
        (8, 9),
        (9, 8),
        (9, 10),
        (10, 9),
        (10, 11),
        (11, 10),
        (11, 12),
        (12, 11),
        (12, 13),
        (13, 12),
        (13, 14),
        (14, 13),
        (14, 15),
        (15, 14),
        (15, 16),
        (16, 15),
    ] {
        if only.is_some_and(|o| o != file_v && o != as_v) {
            continue;
        }
        let path = format!("golden-{file_v}/full.rs{file_v}");
        let got = read(&path).map(|d| validate_recording(&d, Options::new(as_v)));
        let ok = matches!(&got, Some(Err(e)) if e.code == "bad-magic");
        checks.push(Check {
            name: format!("cross-version: golden-{file_v}/full.rs{file_v} decoded as version {as_v} is rejected with bad-magic"),
            ok,
            detail: match got {
                None => "file missing".into(),
                Some(Ok(())) => "accepted".into(),
                Some(Err(e)) => e.to_string(),
            },
        });
    }
    checks
}
