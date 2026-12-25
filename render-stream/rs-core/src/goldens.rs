//! Checks the indexed golden-24 recordings, replay store, and standalone vectors.

use crate::canon;
use crate::item_meta::{ItemMetaAsk, ItemMetaDump, ItemMetaRequest};
use crate::payload;
use crate::validate::{validate_recording, Accepted, DigestPolicy, Options, Validator};
use crate::wire::{self, Error};
use serde_json::{json, Value as J};
use std::collections::{BTreeMap, BTreeSet};

/// Reads a file by a path relative to the protocol directory (`golden-24/draw-full.rs24`).
pub type ReadFn<'a> = &'a dyn Fn(&str) -> Option<Vec<u8>>;

#[derive(Clone, Debug)]
pub struct Check {
    pub name: String,
    pub ok: bool,
    pub detail: String,
}

#[derive(Clone, Copy, Debug)]
pub struct GoldenOptions {
    /// Disable resource hash verification to exercise the invalid resource fixture.
    pub verify_payload_hashes: bool,
    /// Prune carried resources early to exercise inline replay failures.
    pub early_prune: bool,
    /// Keep predictor history across full transactions to exercise reset failures.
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

/// Puts into `expected`, a parsed decoded companion, the block values of its `text` read with
/// correct rounding. The decoder takes them from binary, while serde_json's default parser reads
/// some decimals one bit off (7/30). Metadata is decimal text on both sides and stays as that
/// parser reads it. None: `text` has no records with blocks.
pub fn exact_blocks(expected: &mut J, text: &[u8]) -> Option<()> {
    use serde_json::value::RawValue;
    type Fields<'a> = BTreeMap<&'a str, &'a RawValue>;
    let top: Fields = serde_json::from_slice(text).ok()?;
    let records: Vec<Fields> = serde_json::from_str(top.get("records")?.get()).ok()?;
    for (i, record) in records.iter().enumerate() {
        let blocks: Vec<&RawValue> = serde_json::from_str(record.get("blocks")?.get()).ok()?;
        for (j, block) in blocks.iter().enumerate() {
            // A `u8` block is an object (its length and digest), not a list of numbers.
            let text = block.get();
            let Some(list) = text.strip_prefix('[').and_then(|t| t.strip_suffix(']')) else {
                continue;
            };
            let values = expected["records"][i]["blocks"][j].as_array_mut()?;
            for (value, number) in values.iter_mut().zip(list.split(',')) {
                if value.is_f64() {
                    *value = J::from(number.trim().parse::<f64>().ok()?);
                }
            }
        }
    }
    Some(())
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
            canvas2d: true,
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
                resolve_side_records(
                    &v,
                    pending_tween.take(),
                    pending_flipbook.take(),
                    &mut transaction,
                )?;
                transactions.push(transaction);
                for res in &mut resources[pending..] {
                    res["before_seq"] = json!(st.seq);
                }
                pending = resources.len();
            }
            Accepted::Resource { hash } => {
                let bytes = v.inline_payload(&hash).map(|p| p.len()).unwrap_or(0);
                resources.push(json!({"hash": hash.to_hex(), "bytes": bytes, "record_index": i}));
            }
            Accepted::Tween => {
                pending_tween = Some(canon::decoded_record(r.bytes(data), r.offset, version)?);
            }
            Accepted::Flipbook => {
                pending_flipbook = Some(canon::decoded_record(r.bytes(data), r.offset, version)?);
            }
            Accepted::End
            | Accepted::ItemMeta
            | Accepted::ResourceHint { .. }
            | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. }
            | Accepted::InputEchoReady { .. }
            | Accepted::InputEcho => {}
        }
    }
    v.finish()?;
    Ok((
        json!({"schema": "render-stream-24-resolved/1", "transactions": transactions}),
        J::Array(resources),
    ))
}

fn resolve_side_records(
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
            name: format!("golden-24: {}", name.into()),
            ok,
            detail: detail.into(),
        });
    }

    fn bytes(&self, rel: &str) -> Option<Vec<u8>> {
        (self.read)(&format!("golden-24/{rel}"))
    }

    fn json(&self, rel: &str) -> Option<J> {
        serde_json::from_slice(&self.bytes(rel)?).ok()
    }

    fn opts(&self) -> Options {
        Options {
            version: 24,
            digest: DigestPolicy::Deferred,
            verify_payload_hashes: self.opts.verify_payload_hashes,
            early_prune: self.opts.early_prune,
            no_predict_reset: self.opts.no_predict_reset,
            item_meta: Default::default(),
            canvas2d: true,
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
        let data = self.indexed_bytes(entry)?;
        self.parsed(entry, &data)
    }

    fn parsed(&mut self, entry: &J, data: &[u8]) -> Option<J> {
        match serde_json::from_slice(data) {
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

    fn run(&mut self, index: &J) {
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
            let result = payload_check(parser, &data, 24);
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
            let text = self.indexed_bytes(&entry["decoded"]);
            let expected = text.and_then(|text| {
                let mut expected = self.parsed(&entry["decoded"], &text)?;
                exact_blocks(&mut expected, &text);
                Some(expected)
            });
            match canon::decoded_recording(&data, 24) {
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
            let result = payload_check(entry["parser"].as_str().unwrap(), &data, 24);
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
            match canon::decoded_record(&data, 0, 24) {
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
                    coded_matches(&data, &bytes, entry["mode"].as_str().unwrap(), 24)
                });
            self.ok(
                result.is_ok(),
                format!("{file} decodes to {recording}"),
                result.err().map_or_else(String::new, |e| e.to_string()),
            );
        }
    }
}

/// Runs the indexed /24 fixture suite. The optional version selects the current index explicitly.
pub fn run_all(read: ReadFn, only: Option<u8>, opts: GoldenOptions) -> Vec<Check> {
    let mut suite = Suite {
        read,
        opts,
        checks: Vec::new(),
    };
    if only.is_some_and(|version| version != wire::LATEST) {
        suite.ok(false, "suite selection", "only golden-24 is supported");
    } else if let Some(index) = suite.json("index.json") {
        suite.run(&index);
    } else {
        suite.ok(false, "index.json is readable", "file missing or invalid JSON");
    }
    suite.checks
}
