//! `rs-core-check`: the native front end of render-stream-core's decoder.
//!
//!   rs-core-check goldens [--dir render-stream/protocol] [--only 24]
//!                         [--sabotage skip-payload-hash|early-prune|no-predict-reset]
//!   rs-core-check transcode --to 12|13|14|16|18 [--stale] [--zr-sabotage overrun|short-run] <in> <out>
//!   rs-core-check transcode --roundtrip <recording.rs12>...
//!   rs-core-check diff --inputs <inputs.json> [--out <dir>] [--dump <input>:<seq>]
//!   rs-core-check bench (<recording> | --inputs <inputs.json>) [--repeats N] [--digest inline|deferred|none]
//!   rs-core-check validate <recording>... [--version 2..22] [--recover]
//!                          [--item-meta-asked <request json>|none] [--item-meta-dump <path>]
//!   rs-core-check apply-bench <recording> --store <dir> [--static-root <id>[,<id>]] [--ablate <selector>] [--missing fail|skip] [--repeats N] [--samples <jsonl>] [--from N --to N] [--cover off] [--noop off] [--tiles off] [--programs synthetic] [--max-texture-side N]
//!   rs-core-check pick-bench <recording> --store <dir> [--seq N] [--repeats N]
//!   rs-core-check profile <recording> --store <dir> [--repeats N] [--digest inline|deferred] [--clock time|allocs] [--apply-every N] [--programs synthetic]
//!   rs-core-check apply-digests <recording> --store <dir> [--static-root <id>[,<id>]] [--ablate <selector>] [--time-hz HZ (0=live; logs TIME/seq)] [--missing fail|skip] [--apply-every N] [--programs synthetic|unregistered] [--group-cells omit] [--overrides off|synthetic] [--digest full|loose|off] [--recheck-every N] [--tiles on|off] [--tile-memo-stats] [--tiles-schedule N] [--cover eager|deferred] [--sabotage settle_skips_refresh]
//!                              [--group-merge on|off|undo|verify] (undo hashes the unpermuted list)
//!   rs-core-check ablate-compare <recording> --store <dir> --spec <selector> [--missing fail|skip]
//!   rs-core-check walk-diff <recording>... [--store <dir>] [--missing fail|skip] [--digests <file>] [--cover 1 [--cover-every N]] [--cover-lists <file>] [--max-texture-side N]
//!   rs-core-check material-diff <recording>... [--store <dir>] [--sabotage mra-skip-changed|mra-skip-binding] [--baseline]
//!   rs-core-check scissors <recording> [--store <dir>]
//!   rs-core-check lowered <recording> --seqs 8,18,... [--store <dir>]
//!   rs-core-check state-dump <recording> --seqs 8,18,... --out <dir>
//!   rs-core-check calls <recording> [--store <dir>] [--seqs a,b] [--every N] [--slots 1|4]
//!   rs-core-check fill <recording> [--store <dir>] [--static-root <id>[,<id>]] [--seqs 8,18,...] [--every N] [--cell 8]
//!                      [--damage [<summary.json>]] [--damage-every N] [--pin-time | --time-hz N (0=live)] [--damage-compare-naive] [--draws <dir>] [--cover off] [--noop off] [--tiles off]
//!   rs-core-check census <recording> --store <dir> [--from S --to E --every N] [--cover] [--vertex-bounds conservative|quad]
//!   rs-core-check motion <recording> [--store <dir>] [--why]
//!
//! `goldens` runs golden-24 (exits non-zero on any failing check). `transcode` (W13a,
//! render-stream-13.md "Forms and transcode") converts a /12 recording to /13 or back, refusing an
//! invalid input with the decoder's error code. ID3 (render-stream-14.md "Tools"): `--to 13` of a
//! /14 recording drops its item_meta v2 columns and grant names (and the records and re-stamped
//! rows left with nothing to say), `--to 12` of a /14 recording goes through that /13 stream, and
//! `--to 14` re-stamps a /13 recording (magic and protocol). render-stream-15.md "Tools": `--to 14`
//! of a /15 recording drops both hint record types and every `size_override` key
//! ([`render_stream_core::v15::to14_from15`]); `--to 13` and `--to 12` go on through that /14 stream.
//! render-stream-16.md "Tools": there is no transcode to or from /16; a /16 input is refused.
//! `--stale` is the encoder sabotage
//! `predict-stale`, `--zr-sabotage` W13r's `zr-overrun` / `zr-short-run`; `--roundtrip` checks /12 → /13 → /12 byte for byte and reports the sizes and
//! the predicted units by order. `diff` feeds every
//! record of every input through the validator and writes one JSONL line per record (record sha256,
//! and per transaction its seq, the sha256 of its canonical resolved JSON and its unsupported list),
//! the native side of `scripts/test/self-test-rs-core.ts`. `bench` times `accept` per record.
//! `validate` prints each recording's verdict (`ok`, or its first error), one tab-separated line
//! per file; the version comes from `--version` or the file's magic. `--recover` instead skips every
//! rejected record and keeps going (the validator must leave its state untouched by a failed
//! accept), printing the rejected and accepted record counts and a digest chaining the canonical
//! JSON of every accepted transaction: a recording with a rejected record inserted must chain like
//! the recording without it. `--item-meta-asked` validates
//! as a live viewer whose hello asked for `{"fields":[..],"groups":[..],"meta_keys":[..]}` (each
//! grant must be within it), or (`none`) asked for nothing (any item_meta record is
//! `item-meta-unexpected`); absent, the recording's records are accepted and validated.
//! `--item-meta-dump <path>` (one recording) writes, after validation (also a failed one, as far as
//! it got), `{"grant", "strings", "rows": {"<id>": row}, "seen": {"<id>": row}, "full_records",
//! "delta_records"}`: rows the live table's, seen the last row each id ever had; a row is `null`
//! (no node) or `{<field>: string|null.., "groups": mask, "meta": {<key>: string|null}}`, the /14
//! fields `instance_id` a decimal string or null and `mouse_filter` an int or null.

use render_stream_core::canon;
use render_stream_core::coding::{self, LiveDecoder, Outcome};
use render_stream_core::goldens::{self, GoldenOptions};
use render_stream_core::item_meta::{ItemMetaAsk, ItemMetaDump, ItemMetaRequest};
use render_stream_core::validate::{Accepted, DigestPolicy, Options, Validator};
use render_stream_core::wire;
use serde_json::{json, Value as J};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::Instant;

#[path = "rs-core-check/calls.rs"]
mod calls;
#[path = "rs-core-check/fill.rs"]
mod fill_cmd;
use fill_cmd::cmd_fill;
#[path = "rs-core-check/census.rs"]
mod census;
#[path = "rs-core-check/apply_digests.rs"]
mod apply_digests;
#[path = "rs-core-check/static_roots.rs"]
mod static_roots;

/// G7o3: the system allocator, counting allocations (`profile` reports them per transaction).
struct Counting;
static ALLOCATIONS: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
unsafe impl std::alloc::GlobalAlloc for Counting {
    unsafe fn alloc(&self, l: std::alloc::Layout) -> *mut u8 {
        ALLOCATIONS.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        std::alloc::System.alloc(l)
    }
    unsafe fn dealloc(&self, p: *mut u8, l: std::alloc::Layout) {
        std::alloc::System.dealloc(p, l)
    }
    unsafe fn alloc_zeroed(&self, l: std::alloc::Layout) -> *mut u8 {
        ALLOCATIONS.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        std::alloc::System.alloc_zeroed(l)
    }
    unsafe fn realloc(&self, p: *mut u8, l: std::alloc::Layout, n: usize) -> *mut u8 {
        ALLOCATIONS.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        std::alloc::System.realloc(p, l, n)
    }
}
#[global_allocator]
static GLOBAL: Counting = Counting;

fn usage() -> ExitCode {
    eprintln!(
        "usage:\n  rs-core-check goldens [--dir <protocol dir>] [--only 24] [--sabotage skip-payload-hash|early-prune|no-predict-reset]\n  \
         rs-core-check transcode --to 12|13|14|16|18 [--stale] [--zr-sabotage overrun|short-run] <in> <out>\n  \
         rs-core-check transcode --roundtrip <recording.rs12>...\n  \
         rs-core-check diff --inputs <inputs.json> [--out <dir>] [--dump <input>:<seq>]\n  \
         rs-core-check bench (<recording> | --inputs <inputs.json>) [--repeats N] [--digest inline|deferred|none]\n  \
         rs-core-check apply-bench <recording> --store <dir> [--static-root <id>[,<id>]] [--ablate <selector>] [--missing fail|skip] [--repeats N] [--samples <jsonl>] [--from N --to N] [--programs synthetic]\n  \
         rs-core-check apply-digests <recording> --store <dir> [--static-root <id>[,<id>]] [--ablate <selector>] [--time-hz HZ (0=live; logs TIME/seq)] [--missing fail|skip] [--apply-every N] [--programs synthetic|unregistered] [--group-cells omit] [--overrides off|synthetic] [--digest full|loose|off] [--recheck-every N] [--tiles on|off] [--tile-memo-stats] [--tiles-schedule N] [--cover eager|deferred] [--sabotage settle_skips_refresh]\n  \
         rs-core-check ablate-compare <recording> --store <dir> --spec <selector> [--missing fail|skip]\n  \
         rs-core-check validate <recording>... [--version 2..22] [--item-meta-asked <json>|none] [--item-meta-dump <path>]\n  \
         rs-core-check material-diff <recording>... [--store <dir>] [--sabotage mra-skip-changed|mra-skip-binding] [--baseline]\n  \
         rs-core-check client-diff <recording>... [--store <dir>] [--sabotage ph2-skip-body-digest|ph2-skip-dep-texture|ph2-park-stale|ph2-skip-material-textures]\n  \
         rs-core-check draw-skip-diff <recording>... [--store <dir>] [--every N] [--sabotage ph3-drop-pending]\n  \
         rs-core-check calls <recording> [--store <dir>] [--seqs a,b] [--every N] [--slots 1|4]\n  \
         rs-core-check fill <recording> [--store <dir>] [--static-root <id>[,<id>]] [--seqs a,b] [--every N] [--cell 8] [--damage [<summary.json>]] [--damage-every N] [--pin-time | --time-hz N (0=live)] [--damage-compare-naive] [--draws <dir>] [--draw-classes on] [--passes on] [--cover off] [--noop off] [--tiles off] [--group-cells off]\n  \
         rs-core-check census <recording> --store <dir> [--from S --to E --every N] [--cover] [--vertex-bounds conservative|quad]\n  \
         rs-core-check motion <recording> [--store <dir>] [--why]\n  \
         rs-core-check live-decode <coded> [--expect <recording>] [--bases keep|none] [--repeats N] [--stats <jsonl>] [--sabotage drop-base|wrong-prefix]"
    );
    ExitCode::from(2)
}

struct Args {
    positional: Vec<String>,
    flags: Vec<(String, String)>,
}

impl Args {
    fn parse(raw: &[String]) -> Option<Args> {
        let mut positional = Vec::new();
        let mut flags = Vec::new();
        let mut i = 0;
        while i < raw.len() {
            let a = &raw[i];
            if let Some(name) = a.strip_prefix("--") {
                if let Some((k, v)) = name.split_once('=') {
                    flags.push((k.to_string(), v.to_string()));
                } else if name == "recover"
                    || name == "stale"
                    || name == "roundtrip"
                    || name == "baseline"
                    || name == "why"
                    || name == "tile-memo-stats"
                    || name == "pin-time"
                    || (name == "damage" && raw.get(i + 1).is_none_or(|v| v.starts_with("--")))
                    || name == "damage-compare-naive"
                    || (name == "cover"
                        && raw.get(i + 1).is_none_or(|v| {
                            !matches!(
                                v.as_str(),
                                "on" | "off" | "eager" | "deferred" | "1" | "0"
                            )
                        }))
                {
                    flags.push((name.to_string(), "1".to_string()));
                } else {
                    let v = raw.get(i + 1)?.clone();
                    flags.push((name.to_string(), v));
                    i += 1;
                }
            } else {
                positional.push(a.clone());
            }
            i += 1;
        }
        Some(Args { positional, flags })
    }
    fn get(&self, k: &str) -> Option<&str> {
        self.flags
            .iter()
            .rev()
            .find(|(n, _)| n == k)
            .map(|(_, v)| v.as_str())
    }
}

fn main() -> ExitCode {
    let raw: Vec<String> = std::env::args().skip(1).collect();
    let Some(cmd) = raw.first().cloned() else {
        return usage();
    };
    let Some(args) = Args::parse(&raw[1..]) else {
        return usage();
    };
    match cmd.as_str() {
        "goldens" => cmd_goldens(&args),
        "diff" => cmd_diff(&args),
        "bench" => cmd_bench(&args),
        "apply-bench" => cmd_apply_bench(&args),
        "pick-bench" => cmd_pick_bench(&args),
        "profile" => cmd_profile(&args),
        "apply-digests" => apply_digests::cmd(&args),
        "ablate-compare" => apply_digests::cmd_compare(&args),
        "walk-diff" => cmd_walk_diff(&args),
        "material-diff" => cmd_material_diff(&args),
        "client-diff" => cmd_client_diff(&args),
        "draw-skip-diff" => cmd_draw_skip_diff(&args),
        "scissors" => cmd_scissors(&args),
        "lowered" => cmd_lowered(&args),
        "state-dump" => cmd_state_dump(&args),
        "fill" => cmd_fill(&args),
        "census" => census::cmd(&args),
        "calls" => calls::cmd(&args),
        "motion" => cmd_motion(&args),
        "validate" => cmd_validate(&args),
        "live-decode" => cmd_live_decode(&args),
        "transcode" => cmd_transcode(&args),
        _ => usage(),
    }
}

fn cmd_goldens(args: &Args) -> ExitCode {
    let dir = PathBuf::from(
        args.get("dir")
            .unwrap_or("render-stream/protocol"),
    );
    let only = match args.get("only") {
        None => None,
        Some(version) if version.parse::<u8>() == Ok(24) => Some(24),
        Some(version) => {
            eprintln!("rs-core-check goldens: unknown suite {version} (use --only 24)");
            return usage();
        }
    };
    let opts = match args.get("sabotage") {
        None => GoldenOptions::default(),
        Some("skip-payload-hash") => GoldenOptions {
            verify_payload_hashes: false,
            ..GoldenOptions::default()
        },
        // Pruning retained bodies early makes the inline cases fail.
        Some("early-prune") => GoldenOptions {
            early_prune: true,
            ..GoldenOptions::default()
        },
        // Carrying history into a full transaction makes predictor checks fail.
        Some("no-predict-reset") => GoldenOptions {
            no_predict_reset: true,
            ..GoldenOptions::default()
        },
        Some(_) => return usage(),
    };
    let read = |rel: &str| std::fs::read(dir.join(rel)).ok();
    let checks = goldens::run_all(&read, only, opts);
    let mut failed = 0;
    for c in &checks {
        if c.ok {
            println!("[OK]   {}", c.name);
        } else {
            failed += 1;
            println!(
                "[FAIL] {}{}",
                c.name,
                if c.detail.is_empty() {
                    String::new()
                } else {
                    format!(" ({})", c.detail)
                }
            );
        }
    }
    println!();
    println!("golden-24: {}/{} checks passed", checks.len() - failed, checks.len());
    if opts.early_prune {
        println!("rs-core-check goldens (sabotage early-prune): {failed} check(s) FAILED");
    } else if opts.verify_payload_hashes {
        println!(
            "rs-core-check goldens: {}",
            if failed == 0 {
                "all checks passed".to_string()
            } else {
                format!("{failed} check(s) FAILED")
            }
        );
    } else {
        println!("rs-core-check goldens (sabotage skip-payload-hash): {failed} check(s) FAILED");
    }
    if failed == 0 {
        ExitCode::SUCCESS
    } else {
        ExitCode::FAILURE
    }
}

struct Input {
    name: String,
    recording: PathBuf,
}

fn read_inputs(path: &str) -> Result<Vec<Input>, String> {
    let text = std::fs::read(path).map_err(|e| format!("{path}: {e}"))?;
    let v: J = serde_json::from_slice(&text).map_err(|e| format!("{path}: {e}"))?;
    if v.get("schema").and_then(|s| s.as_str()) != Some("render-stream-gate7-bench-inputs/1") {
        return Err(format!(
            "{path}: schema is not render-stream-gate7-bench-inputs/1"
        ));
    }
    let base = Path::new(path).parent().unwrap_or(Path::new("."));
    let list = v
        .get("inputs")
        .and_then(|i| i.as_array())
        .ok_or_else(|| format!("{path}: no inputs[]"))?;
    list.iter()
        .map(|i| {
            let name = i
                .get("name")
                .and_then(|n| n.as_str())
                .ok_or("an input has no name")?
                .to_string();
            let rec = i
                .get("recording")
                .and_then(|n| n.as_str())
                .ok_or("an input has no recording")?;
            Ok(Input {
                name,
                recording: base.join(rec),
            })
        })
        .collect()
}

fn record_type(r: &Accepted) -> &'static str {
    match r {
        Accepted::Resource { .. } => "resource",
        Accepted::Transaction => "transaction",
        Accepted::End => "end",
        Accepted::ItemMeta => "item_meta",
        Accepted::Tween => "tween",
        Accepted::Flipbook => "flipbook",
        Accepted::ResourceHint { .. } => "resource_hint",
        Accepted::ResourceUnhint { .. } => "resource_unhint",
        Accepted::LoadingPreview { .. } => "loading_preview",
    }
}

fn cmd_diff(args: &Args) -> ExitCode {
    let Some(inputs_path) = args.get("inputs") else {
        return usage();
    };
    let inputs = match read_inputs(inputs_path) {
        Ok(i) => i,
        Err(e) => {
            eprintln!("rs-core-check diff: {e}");
            return ExitCode::from(2);
        }
    };
    let dump = args
        .get("dump")
        .and_then(|d| d.rsplit_once(':'))
        .map(|(n, s)| (n.to_string(), s.parse::<i64>().unwrap_or(-1)));
    let out_dir = PathBuf::from(
        args.get("out")
            .unwrap_or("artifacts/render-stream/gate7/g7x/rs-core-diff"),
    );
    if dump.is_none() {
        if let Err(e) = std::fs::create_dir_all(&out_dir) {
            eprintln!("rs-core-check diff: {}: {e}", out_dir.display());
            return ExitCode::from(2);
        }
    }
    let mut failed = false;
    for input in &inputs {
        if let Some((name, _)) = &dump {
            if *name != input.name {
                continue;
            }
        }
        let data = match std::fs::read(&input.recording) {
            Ok(d) => d,
            Err(e) => {
                eprintln!("rs-core-check diff: {}: {e}", input.recording.display());
                failed = true;
                continue;
            }
        };
        let Some(version) = wire::version_of_magic(&data) else {
            eprintln!(
                "rs-core-check diff: {}: not a render-stream/2..17 recording",
                input.recording.display()
            );
            failed = true;
            continue;
        };
        let mut lines: Vec<u8> = Vec::new();
        let mut transactions = 0usize;
        let mut error: Option<String> = None;
        let mut canon_buf = Vec::new();
        let result = (|| -> Result<(), wire::Error> {
            let records = wire::split_records(&data, version)?;
            let first = records
                .first()
                .ok_or_else(|| wire::Error::new("missing-session", "no records"))?;
            let opts = Options {
                version,
                digest: DigestPolicy::Inline,
                verify_payload_hashes: true,
                early_prune: false,
                no_predict_reset: false,
                item_meta: Default::default(),
            };
            let session_bytes = first.bytes(&data);
            let mut v = Validator::new(session_bytes, first.offset, opts)?;
            let line = json!({"index": 0, "offset": first.offset, "type": "session", "sha256": wire::record_sha256(session_bytes).to_hex()});
            lines.extend_from_slice(line.to_string().as_bytes());
            lines.push(b'\n');
            for (i, r) in records.iter().enumerate().skip(1) {
                let bytes = r.bytes(&data);
                let accepted = v.accept(bytes, r.offset)?;
                let digest = v.record_digests()[i]
                    .map(|h| h.to_hex())
                    .unwrap_or_default();
                let mut line = json!({"index": i, "offset": r.offset, "type": record_type(&accepted), "sha256": digest});
                if accepted == Accepted::Transaction {
                    transactions += 1;
                    let st = v.state();
                    canon_buf.clear();
                    canon::write_transaction(&mut canon_buf, st);
                    if let Some((_, seq)) = &dump {
                        if *seq == st.seq {
                            println!("{}", String::from_utf8_lossy(&canon_buf));
                        }
                    }
                    let unsupported: Vec<J> = st
                        .unsupported
                        .iter()
                        .map(|u| json!({"op": &*u.op, "item": u.item, "reason": u.reason}))
                        .collect();
                    line["seq"] = json!(st.seq);
                    line["state_sha256"] = json!(wire::sha256(&canon_buf).to_hex());
                    line["unsupported"] = J::Array(unsupported);
                }
                lines.extend_from_slice(line.to_string().as_bytes());
                lines.push(b'\n');
            }
            v.finish()
        })();
        if let Err(e) = result {
            error = Some(e.to_string());
            let line = json!({"error": e.to_string()});
            lines.extend_from_slice(line.to_string().as_bytes());
            lines.push(b'\n');
            failed = true;
        }
        if dump.is_none() {
            let path = out_dir.join(format!("{}.jsonl", input.name));
            if let Err(e) = std::fs::write(&path, &lines) {
                eprintln!("rs-core-check diff: {}: {e}", path.display());
                failed = true;
            }
            println!(
                "{}: version {version}, {} records, {transactions} transactions{} -> {}",
                input.name,
                lines.iter().filter(|&&b| b == b'\n').count(),
                error.map(|e| format!(", ERROR {e}")).unwrap_or_default(),
                path.display()
            );
        }
    }
    if failed {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

fn percentile(sorted: &[f64], p: f64) -> f64 {
    if sorted.is_empty() {
        return f64::NAN;
    }
    let rank = (p / 100.0 * (sorted.len() - 1) as f64).round() as usize;
    sorted[rank.min(sorted.len() - 1)]
}

fn bench_one(
    name: &str,
    data: &[u8],
    repeats: usize,
    digest: DigestPolicy,
) -> Result<(), wire::Error> {
    let version = wire::version_of_magic(data)
        .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream/2..17 recording"))?;
    let records = wire::split_records(data, version)?;
    let first = records
        .first()
        .ok_or_else(|| wire::Error::new("missing-session", "no records"))?;
    let mut full: Vec<f64> = Vec::new();
    let mut patch: Vec<f64> = Vec::new();
    let mut other: Vec<f64> = Vec::new();
    let mut pass_ms: Vec<f64> = Vec::new();
    for _ in 0..repeats {
        let pass = Instant::now();
        let opts = Options {
            version,
            digest,
            verify_payload_hashes: true,
            early_prune: false,
            no_predict_reset: false,
            item_meta: Default::default(),
        };
        let mut v = Validator::new(first.bytes(data), first.offset, opts)?;
        for r in &records[1..] {
            let bytes = r.bytes(data);
            let t = Instant::now();
            let a = v.accept(bytes, r.offset)?;
            let us = t.elapsed().as_secs_f64() * 1e6;
            match a {
                Accepted::Transaction if v.delta().full => full.push(us),
                Accepted::Transaction => patch.push(us),
                _ => other.push(us),
            }
        }
        v.finish()?;
        pass_ms.push(pass.elapsed().as_secs_f64() * 1e3);
    }
    let summarize = |label: &str, v: &mut Vec<f64>| {
        if v.is_empty() {
            return;
        }
        v.sort_by(|a, b| a.partial_cmp(b).unwrap());
        println!(
            "  {label:<12} n={:<6} p50 {:>9.1} us  p95 {:>9.1} us  max {:>9.1} us",
            v.len() / repeats.max(1),
            percentile(v, 50.0),
            percentile(v, 95.0),
            v.last().unwrap()
        );
    };
    let mut all: Vec<f64> = full.iter().chain(patch.iter()).copied().collect();
    pass_ms.sort_by(|a, b| a.partial_cmp(b).unwrap());
    println!(
        "{name}: version {version}, {} bytes, {} records, digest {}, {repeats} repeat(s), pass median {:.2} ms",
        data.len(),
        records.len(),
        match digest {
            DigestPolicy::Inline => "inline",
            DigestPolicy::Deferred => "deferred",
            DigestPolicy::Never => "none",
        },
        percentile(&pass_ms, 50.0)
    );
    summarize("transactions", &mut all);
    summarize("full", &mut full);
    summarize("patch", &mut patch);
    summarize("other", &mut other);
    Ok(())
}

fn cmd_bench(args: &Args) -> ExitCode {
    let repeats = args
        .get("repeats")
        .map(|r| r.parse::<usize>().unwrap_or(5))
        .unwrap_or(5)
        .max(1);
    let digest = match args.get("digest").unwrap_or("deferred") {
        "inline" => DigestPolicy::Inline,
        "deferred" => DigestPolicy::Deferred,
        "none" => DigestPolicy::Never,
        _ => return usage(),
    };
    let mut targets: Vec<(String, PathBuf)> = Vec::new();
    if let Some(inputs) = args.get("inputs") {
        match read_inputs(inputs) {
            Ok(list) => targets.extend(list.into_iter().map(|i| (i.name, i.recording))),
            Err(e) => {
                eprintln!("rs-core-check bench: {e}");
                return ExitCode::from(2);
            }
        }
    }
    for p in &args.positional {
        targets.push((p.clone(), PathBuf::from(p)));
    }
    if targets.is_empty() {
        return usage();
    }
    let mut failed = false;
    for (name, path) in targets {
        let data = match std::fs::read(&path) {
            Ok(d) => d,
            Err(e) => {
                eprintln!("rs-core-check bench: {}: {e}", path.display());
                failed = true;
                continue;
            }
        };
        if let Err(e) = bench_one(&name, &data, repeats, digest) {
            eprintln!("rs-core-check bench: {name}: {e}");
            failed = true;
        }
        let _ = std::io::stdout().flush();
    }
    if failed {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

/// `transcode` (W13a): /12 <-> /13, or `--roundtrip` over /12 recordings; ID3: /14 -> /13 (and
/// through it /12), /13 -> /14; /15 -> /14 (and through it /13, /12).
fn cmd_transcode(args: &Args) -> ExitCode {
    use render_stream_core::predict;
    if args.get("roundtrip").is_some() {
        if args.positional.is_empty() {
            return usage();
        }
        let mut failed = false;
        println!("file\tbytes12\tbytes13\tratio\ttransactions\traw\tfirst\tsecond\troundtrip");
        for path in &args.positional {
            let run = || -> Result<(usize, usize, usize, [usize; 3], bool), wire::Error> {
                let d12 = std::fs::read(path)
                    .map_err(|e| wire::Error::new("io-error", e.to_string()))?;
                let mut trace = Vec::new();
                let d13 = predict::to13(&d12, false, Some(&mut trace))?;
                let back = predict::to12(&d13, false)?;
                Ok((d12.len(), d13.len(), trace.len(), predict::order_counts(&trace), back == d12))
            };
            match run() {
                Ok((b12, b13, txs, [o0, o1, o2], same)) => {
                    failed |= !same;
                    println!(
                        "{path}\t{b12}\t{b13}\t{:.4}\t{txs}\t{o0}\t{o1}\t{o2}\t{}",
                        b13 as f64 / b12.max(1) as f64,
                        if same { "identical" } else { "DIFFERS" }
                    );
                }
                Err(e) => {
                    failed = true;
                    println!("{path}\t{}\t{}", e.code, e.detail);
                }
            }
        }
        return if failed {
            ExitCode::FAILURE
        } else {
            ExitCode::SUCCESS
        };
    }
    let to = match args.get("to") {
        Some("12") => 12u8,
        Some("13") => 13u8,
        Some("14") => 14u8,
        Some("16") => 16u8,
        Some("18") => 18u8,
        _ => return usage(),
    };
    let [input, output] = args.positional.as_slice() else {
        return usage();
    };
    let data = match std::fs::read(input) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("rs-core-check transcode: {input}: {e}");
            return ExitCode::FAILURE;
        }
    };
    let zr = match args.get("zr-sabotage") {
        None => predict::ZrSabotage::None,
        Some("overrun") => predict::ZrSabotage::Overrun,
        Some("short-run") => predict::ZrSabotage::ShortRun,
        Some(_) => return usage(),
    };
    use render_stream_core::item_meta;
    // render-stream-16.md "Tools": /16 has one client, which speaks only /16.
    if wire::version_of_magic(&data) == Some(16) {
        eprintln!(
            "rs-core-check transcode: {input}: a render-stream/16 recording: there is no transcode to or from /16 (render-stream-16.md \"Tools\")"
        );
        return ExitCode::FAILURE;
    }
    // render-stream-15.md "Tools": a /15 input goes through its /14 stream (hint records and
    // size_override keys dropped), then on as a /14 input.
    let from15 = wire::version_of_magic(&data) == Some(15);
    let from14 = wire::version_of_magic(&data) == Some(14);
    let got = if wire::version_of_magic(&data) == Some(19) {
        if to == 18 {
            render_stream_core::tweens::to18_from19(&data)
        } else {
            Err(wire::Error::new(
                "bad-magic",
                "the /19 transcode target is /18",
            ))
        }
    } else if to == 18 {
        Err(wire::Error::new(
            "bad-magic",
            "the /18 transcode source is /19",
        ))
    } else if to == 16 && wire::version_of_magic(&data) == Some(17) {
        render_stream_core::tweens::to16(&data)
    } else if to == 16 || wire::version_of_magic(&data) == Some(17) {
        Err(wire::Error::new("bad-magic", "the /17 transcode target is /16"))
    } else if from15 {
        render_stream_core::v15::to14_from15(&data).and_then(|d14| match to {
            14 => Ok(d14),
            13 => item_meta::to13_from14(&d14),
            _ => item_meta::to13_from14(&d14).and_then(|d| predict::to12(&d, false)),
        })
    } else {
        match to {
            14 => render_stream_core::validate::validate_recording(&data, Options::new(13))
                .and_then(|()| item_meta::to14_from13(&data)),
            13 if from14 => item_meta::to13_from14(&data),
            13 => predict::to13_with(&data, args.get("stale").is_some(), zr, None),
            _ if from14 => item_meta::to13_from14(&data).and_then(|d| predict::to12(&d, false)),
            _ => predict::to12(&data, false),
        }
    };
    match got {
        Ok(out) => {
            if let Err(e) = std::fs::write(output, &out) {
                eprintln!("rs-core-check transcode: {output}: {e}");
                return ExitCode::FAILURE;
            }
            println!(
                "{input}\t{}\t{output}\t{}\t{:.4}",
                data.len(),
                out.len(),
                out.len() as f64 / data.len().max(1) as f64
            );
            ExitCode::SUCCESS
        }
        Err(e) => {
            println!("{input}\t{}\t{}", e.code, e.detail);
            ExitCode::FAILURE
        }
    }
}

fn cmd_validate(args: &Args) -> ExitCode {
    let forced = match args.get("version").map(|v| v.parse::<u8>()) {
        None => None,
        Some(Ok(v)) if (2..=wire::LATEST).contains(&v) => Some(v),
        Some(_) => return usage(),
    };
    if args.positional.is_empty() {
        return usage();
    }
    let ask = match args.get("item-meta-asked") {
        None => ItemMetaAsk::Unknown,
        Some("none") => ItemMetaAsk::NotAsked,
        Some(text) => match serde_json::from_str::<J>(text)
            .map_err(|e| e.to_string())
            .and_then(|j| ItemMetaRequest::from_json(&j))
        {
            Ok(r) => ItemMetaAsk::Asked(r),
            Err(e) => {
                eprintln!("rs-core-check validate: --item-meta-asked: {e}");
                return ExitCode::from(2);
            }
        },
    };
    let dump = args.get("item-meta-dump");
    if dump.is_some() && (args.positional.len() != 1 || args.get("recover").is_some()) {
        eprintln!("rs-core-check validate: --item-meta-dump takes exactly one recording (no --recover)");
        return ExitCode::from(2);
    }
    let mut any_error = false;
    for path in &args.positional {
        let data = match std::fs::read(path) {
            Ok(d) => d,
            Err(e) => {
                println!("{path}\tio-error\t{e}");
                any_error = true;
                continue;
            }
        };
        let version = forced
            .or_else(|| wire::version_of_magic(&data))
            .unwrap_or(6);
        if args.get("recover").is_some() {
            match recover_chain(&data, version) {
                Ok((rejected, accepted, chain)) => {
                    println!("{path}\trecover\t{rejected}\t{accepted}\t{chain}")
                }
                Err(e) => {
                    any_error = true;
                    println!("{path}\t{}\t{}", e.code, e.detail);
                }
            }
            continue;
        }
        let opts = Options {
            item_meta: ask.clone(),
            ..Options::new(version)
        };
        let verdict = match dump {
            None => render_stream_core::validate::validate_recording(&data, opts),
            Some(out) => {
                let (verdict, json) = validate_with_item_meta_dump(&data, opts);
                let text = serde_json::to_string_pretty(&json).unwrap_or_default() + "\n";
                if let Err(e) = std::fs::write(out, text) {
                    eprintln!("rs-core-check validate: {out}: {e}");
                    any_error = true;
                }
                verdict
            }
        };
        match verdict {
            Ok(()) => println!("{path}\tok\t"),
            Err(e) => {
                any_error = true;
                println!("{path}\t{}\t{}", e.code, e.detail);
            }
        }
    }
    if any_error {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

/// `validate --item-meta-dump`: the verdict, and the item_meta dump as far as validation got.
fn validate_with_item_meta_dump(data: &[u8], opts: Options) -> (Result<(), wire::Error>, J) {
    let mut dump = ItemMetaDump::default();
    let records = match wire::split_records(data, opts.version) {
        Ok(r) => r,
        Err(e) => return (Err(e), J::Null),
    };
    let Some(first) = records.first() else {
        return (
            Err(wire::Error::new("missing-session", "the recording has no records")),
            J::Null,
        );
    };
    let mut v = match Validator::new(first.bytes(data), first.offset, opts) {
        Ok(v) => v,
        Err(e) => return (Err(e), J::Null),
    };
    let mut verdict = Ok(());
    for r in &records[1..] {
        match v.accept(r.bytes(data), r.offset) {
            Ok(a) => dump.observe(&v, a),
            Err(e) => {
                verdict = Err(e);
                break;
            }
        }
    }
    if verdict.is_ok() {
        verdict = v.finish();
    }
    (verdict, dump.to_json(v.item_meta()))
}

/// `validate --recover`: (rejected records, accepted records, chained state digest).
fn recover_chain(data: &[u8], version: u8) -> Result<(usize, usize, String), wire::Error> {
    let records = wire::split_records(data, version)?;
    let first = records
        .first()
        .ok_or_else(|| wire::Error::new("missing-session", "no records"))?;
    let mut v = Validator::new(first.bytes(data), first.offset, Options::new(version))?;
    let (mut rejected, mut accepted) = (0usize, 0usize);
    let mut chain: Vec<u8> = Vec::new();
    let mut buf = Vec::new();
    for r in &records[1..] {
        match v.accept(r.bytes(data), r.offset) {
            Ok(Accepted::Transaction) => {
                accepted += 1;
                buf.clear();
                canon::write_transaction(&mut buf, v.state());
                chain.extend_from_slice(&wire::sha256(&buf).0);
                // The delta must name exactly what differs from the previous state (checked by
                // the full-state digest chain; the delta itself is the applier's contract).
            }
            Ok(_) => accepted += 1,
            Err(e) => {
                rejected += 1;
                if std::env::var_os("RS_CORE_RECOVER_VERBOSE").is_some() {
                    eprintln!("offset {}: {e}", r.offset);
                }
            }
        }
    }
    Ok((rejected, accepted, wire::sha256(&chain).to_hex()))
}

/// `apply-bench <recording> --store <dir>`: accept, provide (from the capture's store) and apply
/// every transaction natively (no GL), timing `Applier::apply` and counting why each structural
/// walk ran ([`render_stream_core::apply::Why`]). A diagnostic for the applier's paths. `--cover
/// off` turns the cover walk off (an A/B of its cost); `--programs synthetic` registers fill's
/// synthetic programs, so screen readers and shader overlays are what a client walks over.
/// ID2 : µs per pick, HIT1's draw order against the
/// tree order, on one transaction of a recording (`--seq`, default the one holding the most items):
/// replays the recording through the applier to it, then picks at the centres of a 24x16 grid,
/// `--repeats` times (default 20), under two filter tables: every item with a custom rect (a
/// Control) IGNORE (no answer anywhere: both orders read everything under the point, the tree
/// order every visible item) and every such item STOP.
fn cmd_pick_bench(args: &Args) -> ExitCode {
    use render_stream_core::apply::geom;
    use render_stream_core::apply::overrides::{PickOrder, HIT_IGNORE, HIT_INPUT};
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::apply::{Applier, Viewport};
    let Some(path) = args.positional.first() else {
        return usage();
    };
    let store = args.get("store").map(PathBuf::from);
    let repeats = args
        .get("repeats")
        .and_then(|r| r.parse::<usize>().ok())
        .unwrap_or(20)
        .max(1);
    let data = match std::fs::read(path) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("rs-core-check pick-bench: {path}: {e}");
            return ExitCode::FAILURE;
        }
    };
    let run = || -> Result<(), wire::Error> {
        let version = wire::version_of_magic(&data)
            .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
        let spans = wire::split_records(&data, version)?;
        let target = match args.get("seq").and_then(|s| s.parse::<i64>().ok()) {
            Some(seq) => seq,
            None => {
                let mut v = Validator::new(
                    spans[0].bytes(&data),
                    spans[0].offset,
                    Options::new(version),
                )?;
                let (mut best, mut at) = (0usize, 0i64);
                for span in &spans[1..] {
                    if let Accepted::Transaction = v.accept(span.bytes(&data), span.offset)? {
                        if v.state().items.len() > best {
                            best = v.state().items.len();
                            at = v.state().seq;
                        }
                    }
                }
                at
            }
        };
        let mut v = Validator::new(
            spans[0].bytes(&data),
            spans[0].offset,
            Options::new(version),
        )?;
        let s = v.session();
        let size = s
            .viewport
            .presentation_size
            .unwrap_or(s.viewport.logical_size);
        let (w, h) = (size[0].max(1) as f32, size[1].max(1) as f32);
        let mut a = Applier::new(Viewport {
            width: w as u32,
            height: h as u32,
            clear: s.clear_color,
            global_xform: geom::IDENTITY,
            cull_mask: s.viewport.canvas_cull_mask as u32,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        });
        let mut payloads = PayloadStore::default();
        let mut need = Vec::new();
        for span in &spans[1..] {
            match v.accept(span.bytes(&data), span.offset)? {
                Accepted::Resource { hash } => {
                    if let Some(b) = v.inline_payload(&hash) {
                        payloads.provide(b, &hash, version, true)?;
                    }
                }
                Accepted::End
                | Accepted::Tween
                | Accepted::Flipbook
                | Accepted::ItemMeta
                | Accepted::ResourceHint { .. }
                | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
                Accepted::Transaction => {
                    payloads.accept_transaction(&v, span.bytes(&data))?;
                    a.prepare(v.state(), v.delta());
                    a.needed(v.state(), v.delta(), &payloads, &mut need);
                    for hh in &need {
                        let dir = store.as_ref().ok_or_else(|| {
                            wire::Error::new("resource-unavailable", "no --store")
                        })?;
                        let mut bytes = None;
                        for ext in ["grt", "grm", "grp"] {
                            let p = dir.join("sha256").join(format!("{}.{ext}", hh.to_hex()));
                            if let Ok(b) = std::fs::read(&p) {
                                bytes = Some(b);
                                break;
                            }
                        }
                        let b = bytes
                            .ok_or_else(|| wire::Error::new("resource-unavailable", hh.to_hex()))?;
                        payloads.provide(&b, hh, version, true)?;
                    }
                    a.apply(v.state(), v.delta(), &payloads);
                    a.list.consumed();
                    if v.state().seq >= target {
                        break;
                    }
                }
            }
        }
        let st = v.state();
        let controls: Vec<u32> = st
            .items
            .values()
            .filter(|it| it.custom_rect)
            .map(|it| it.id)
            .collect();
        let visible = st.items.values().filter(|it| it.visible).count();
        println!(
            "{path}: seq {}, {} items ({visible} visible, {} with a custom rect), viewport {w}x{h}",
            st.seq,
            st.items.len(),
            controls.len()
        );
        let points: Vec<[f32; 2]> = (0..16)
            .flat_map(|j| {
                (0..24).map(move |i| {
                    [(i as f32 + 0.5) * w / 24.0, (j as f32 + 0.5) * h / 16.0]
                })
            })
            .collect();
        for (label, f) in [("controls IGNORE", HIT_IGNORE), ("controls STOP", HIT_INPUT)] {
            a.set_hit_filters(&controls, &vec![f; controls.len()])
                .map_err(|e| wire::Error::new("hit-filters", e))?;
            for order in [PickOrder::Drawn, PickOrder::Tree] {
                a.set_pick_order(order);
                let mut hits = 0usize;
                let t = Instant::now();
                for _ in 0..repeats {
                    for p in &points {
                        hits += usize::from(std::hint::black_box(a.pick(st, p[0], p[1])).is_some());
                    }
                }
                let pick_us = t.elapsed().as_secs_f64() * 1e6 / (repeats * points.len()) as f64;
                let t = Instant::now();
                for _ in 0..repeats {
                    for p in &points {
                        std::hint::black_box(a.to_game(st, p[0], p[1]));
                    }
                }
                let to_game_us =
                    t.elapsed().as_secs_f64() * 1e6 / (repeats * points.len()) as f64;
                println!(
                    "  {label:<16} {order:?}: pick {pick_us:.2} us, to_game {to_game_us:.2} us, {} of {} points hit",
                    hits / repeats,
                    points.len()
                );
            }
        }
        Ok(())
    };
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("rs-core-check pick-bench: {e}");
            ExitCode::FAILURE
        }
    }
}

fn cmd_apply_bench(args: &Args) -> ExitCode {
    use render_stream_core::apply::geom;
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::apply::{Applier, Viewport, Why};
    let Some(path) = args.positional.first() else {
        return usage();
    };
    let roots = match static_roots::parse(args) {
        Ok(roots) => roots,
        Err(e) => {
            eprintln!("rs-core-check apply-bench: {e}");
            return ExitCode::FAILURE;
        }
    };
    let store = args.get("store").map(PathBuf::from);
    let missing_skip = match args.get("missing").unwrap_or("fail") {
        "fail" => false,
        "skip" => true,
        _ => return usage(),
    };
    let repeats = args
        .get("repeats")
        .and_then(|r| r.parse::<usize>().ok())
        .unwrap_or(3)
        .max(1);
    let data = match std::fs::read(path) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("rs-core-check apply-bench: {path}: {e}");
            return ExitCode::FAILURE;
        }
    };
    // Samples are buffered and written after replay, outside the timed apply region.
    let sampling = args.get("samples").is_some();
    fn sample_clock() -> f64 {
        static T0: std::sync::OnceLock<Instant> = std::sync::OnceLock::new();
        T0.get_or_init(Instant::now).elapsed().as_secs_f64() * 1e6
    }
    if sampling {
        render_stream_core::prof::set_clock(Some(sample_clock));
    }
    let from = args.get("from").and_then(|s| s.parse::<i64>().ok()).unwrap_or(i64::MIN);
    let to = args.get("to").and_then(|s| s.parse::<i64>().ok()).unwrap_or(i64::MAX);
    if from > to {
        eprintln!("rs-core-check apply-bench: --from exceeds --to");
        return ExitCode::FAILURE;
    }
    // Keep prefix work identifiable in sampled stacks; selectors start fresh at `from`.
    #[inline(never)]
    fn apply_prefix(
        a: &mut Applier,
        v: &Validator,
        payloads: &PayloadStore,
    ) {
        a.apply(v.state(), v.delta(), payloads);
        a.list.consumed();
    }
    let mut samples = Vec::new();
    let mut counts = Vec::new();
    let mut run = |repeat: usize| -> Result<(Vec<f64>, Vec<u32>, u64), wire::Error> {
        let version = wire::version_of_magic(&data)
            .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
        let spans = wire::split_records(&data, version)?;
        let mut v = Validator::new(
            spans[0].bytes(&data),
            spans[0].offset,
            Options::new(version),
        )?;
        let s = v.session();
        let size = s
            .viewport
            .presentation_size
            .unwrap_or(s.viewport.logical_size);
        let mut a = Applier::new(Viewport {
            width: size[0].max(1) as u32,
            height: size[1].max(1) as u32,
            clear: s.clear_color,
            global_xform: geom::IDENTITY,
            cull_mask: s.viewport.canvas_cull_mask as u32,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        });
        static_roots::register(&mut a, &roots)?;
        let (mut walk_count, mut assemble_count, mut bake_walks) = (0usize, 0usize, 0usize);
        a.cover_walk = args.get("cover") != Some("off");
        a.set_cover_noops(args.get("noop") != Some("off"));
        a.set_cover_tiles(args.get("tiles") != Some("off"));
        a.set_group_scissor(args.get("group-scissor") != Some("off"));
        a.set_group_merge(args.get("group-merge") != Some("off"));
        if let Some(side) = args.get("max-texture-side").and_then(|s| s.parse().ok()) {
            a.max_texture_side = side;
        }
        // `--programs synthetic`: every shader gets fill's synthetic program (screen readers read
        // the screen, as in a client); by default shaders wait and their items draw builtin.
        let synthetic = args.get("programs") == Some("synthetic");
        let mut ablation = args.get("ablate")
            .map(render_stream_core::apply::ablation::Ablation::parse)
            .transpose().map_err(|e| wire::Error::new("ablate", e))?;
        let mut relowerings = 0u64;
        let mut programs = 1u32;
        let mut payloads = PayloadStore::default();
        let mut need = Vec::new();
        let (mut times, mut whys) = (Vec::new(), Vec::new());
        for span in &spans[1..] {
            match v.accept(span.bytes(&data), span.offset)? {
                Accepted::Resource { hash } => {
                    if let Some(b) = v.inline_payload(&hash) {
                        payloads.provide(b, &hash, version, true)?;
                    }
                }
                Accepted::End
                | Accepted::Tween
                | Accepted::Flipbook
                | Accepted::ItemMeta
                | Accepted::ResourceHint { .. }
                | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
                Accepted::Transaction => {
                    payloads.accept_transaction(&v, span.bytes(&data))?;
                    a.prepare(v.state(), v.delta());
                    a.needed(v.state(), v.delta(), &payloads, &mut need);
                    for h in &need {
                        let dir = store.as_ref().ok_or_else(|| {
                            wire::Error::new("resource-unavailable", "no --store")
                        })?;
                        let mut bytes = None;
                        for ext in ["grt", "grm", "grp"] {
                            let p = dir.join("sha256").join(format!("{}.{ext}", h.to_hex()));
                            if let Ok(b) = std::fs::read(&p) {
                                bytes = Some(b);
                                break;
                            }
                        }
                        // `--missing skip`: an absent payload stays unprovided, as for a client
                        // whose fetch missed; base and candidate must use the same mode.
                        let Some(b) = bytes else {
                            if missing_skip {
                                continue;
                            }
                            return Err(wire::Error::new("resource-unavailable", h.to_hex()));
                        };
                        payloads.provide(&b, h, version, true)?;
                    }
                    if synthetic {
                        fill_cmd::register_synthetic_programs(
                            &mut a,
                            v.state(),
                            &payloads,
                            &mut programs,
                            None,
                        )?;
                    }
                    if v.state().seq > to {
                        break;
                    }
                    if v.state().seq < from {
                        apply_prefix(&mut a, &v, &payloads);
                        continue;
                    }
                    let allocations = if sampling {
                        render_stream_core::prof::take();
                        ALLOCATIONS.load(std::sync::atomic::Ordering::Relaxed)
                    } else { 0 };
                    let before_bakes = a.static_cache.totals().bakes;
                    let t = Instant::now();
                    if let Some(selector) = ablation.as_mut() {
                        render_stream_core::apply::ablation::apply_web(
                            selector, v.state(), v.delta(), &payloads, &mut a,
                        );
                    } else {
                        a.apply(v.state(), v.delta(), &payloads);
                    }
                    let elapsed_us = t.elapsed().as_secs_f64() * 1e6;
                    let allocations = if sampling {
                        ALLOCATIONS.load(std::sync::atomic::Ordering::Relaxed) - allocations
                    } else { 0 };
                    let st = &a.stats;
                    walk_count += usize::from(st.structural);
                    assemble_count += usize::from(st.structural || st.reassembled);
                    bake_walks +=
                        usize::from(st.structural && a.static_cache.totals().bakes > before_bakes);
                    relowerings += u64::from(st.relowered);
                    times.push(elapsed_us);
                    if sampling {
                        let phases: serde_json::Map<String, J> = render_stream_core::prof::NAMES
                            .iter().zip(render_stream_core::prof::take())
                            .map(|(name, us)| (name.to_string(), json!(us))).collect();
                        let (classified, lowered, web_refreshes) = ablation.as_ref()
                            .map_or((0, 0, 0), |s| s.cache_counts());
                        samples.push(json!({
                            "repeat": repeat, "seq": v.state().seq, "apply_us": elapsed_us,
                            "walk_us": st.walk_us, "assemble_us": st.assemble_us,
                            "structural": st.structural, "reassembled": st.reassembled,
                            "static_cache": static_roots::report(&a, &roots),
                            "bake_walk": st.structural && a.static_cache.totals().bakes > before_bakes,
                            "other_us": elapsed_us - st.walk_us - st.assemble_us,
                            "phases_us": phases,
                            "relowered": st.relowered, "why": st.why, "allocations": allocations,
                            "emitted_draws": st.emitted_draws,
                            "items": v.state().items.len(), "upserted": v.delta().items_upserted.len(),
                            "commands": v.delta().items_commands.len(),
                            "classified_cumulative": classified, "lowered_cumulative": lowered,
                            "web_refreshes_cumulative": web_refreshes,
                            "projected_cumulative": ablation.as_ref().map_or(0, |s| s.projected_items()),
                        }));
                    }
                    whys.push(st.why);
                    if st.why != 0 && std::env::var("RS_APPLY_BENCH_VERBOSE").is_ok() {
                        eprintln!(
                            "seq {} why {:#x} walk {:.1} us assemble {:.1} us total {:.1} us",
                            v.state().seq,
                            st.why,
                            st.walk_us,
                            st.assemble_us,
                            times.last().unwrap()
                        );
                    }
                    a.list.consumed();
                }
            }
        }
        if sampling {
            if let Some(selector) = &ablation {
                eprintln!("ablation repeat {repeat}: {}", selector.json());
            }
        }
        counts.push(
            json!({"repeat": repeat, "walks": walk_count, "assembles": assemble_count,
            "bake_walks": bake_walks, "static_cache": static_roots::report(&a, &roots)}),
        );
        Ok((times, whys, relowerings))
    };
    let mut all = Vec::new();
    let mut whys = Vec::new();
    let mut relowerings = Vec::new();
    for repeat in 0..repeats {
        match run(repeat) {
            Ok((t, w, n)) => {
                relowerings.push(n);
                all.extend(t);
                whys = w;
            }
            Err(e) => {
                eprintln!("rs-core-check apply-bench: {e}");
                return ExitCode::FAILURE;
            }
        }
    }
    if let Some(path) = args.get("samples") {
        let write = || -> std::io::Result<()> {
            let mut out = std::io::BufWriter::new(std::fs::File::create(path)?);
            for sample in &samples {
                writeln!(out, "{sample}")?;
            }
            out.flush()
        };
        if let Err(e) = write() {
            eprintln!("rs-core-check apply-bench: {path}: {e}");
            return ExitCode::FAILURE;
        }
    }
    println!("counts per repeat: {}", json!(counts));
    println!("re-lowerings per repeat: {relowerings:?}");
    if all.is_empty() {
        eprintln!("rs-core-check apply-bench: no transactions in selected range");
        return ExitCode::FAILURE;
    }
    all.sort_by(|a, b| a.partial_cmp(b).unwrap());
    let pct = |p: f64| all[((p * all.len() as f64).ceil() as usize).clamp(1, all.len()) - 1];
    let walks = counts.last().and_then(|c| c["walks"].as_u64()).unwrap_or(0);
    println!(
        "{path}: {} transactions, apply us p50 {:.1} p95 {:.1} max {:.1}; structural walks {walks}",
        whys.len(),
        pct(0.5),
        pct(0.95),
        all[all.len() - 1]
    );
    for (bit, name) in Why::NAMES.iter().enumerate() {
        let n = whys.iter().filter(|w| *w & (1 << bit) != 0).count();
        if n > 0 {
            println!("  why {name}: {n}");
        }
    }
    ExitCode::SUCCESS
}

/// `profile <recording> --store <dir> [--repeats N] [--digest inline|deferred] [--clock time|allocs]
/// [--apply-every N]` (G7o2; `--apply-every` applies once per N transactions, the rest folding in): the GSW
/// page's per-transaction pipeline natively (`render_stream_core::prof::replay`: accept, prepare +
/// needed, provide from the store, apply, then the deferred digest), one JSON line per
/// transaction with each timer's and each phase's minimum over the repeats (µs) and the
/// transaction's counts. Store files are read once, before the clock. PH2: `--clock allocs` counts
/// allocations instead of microseconds (every phase and `_us` field is then a count).
fn cmd_profile(args: &Args) -> ExitCode {
    use render_stream_core::prof;
    use render_stream_core::state::Hash;
    use std::collections::HashMap;
    let Some(path) = args.positional.first() else {
        return usage();
    };
    let store = args.get("store").map(PathBuf::from);
    let repeats = args
        .get("repeats")
        .and_then(|r| r.parse::<usize>().ok())
        .unwrap_or(5)
        .max(1);
    let inline = args.get("digest") == Some("inline");
    let apply_every = args
        .get("apply-every")
        .and_then(|r| r.parse::<usize>().ok())
        .unwrap_or(1)
        .max(1);
    let data = match std::fs::read(path) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("rs-core-check profile: {path}: {e}");
            return ExitCode::FAILURE;
        }
    };
    fn clock() -> f64 {
        static T0: std::sync::OnceLock<Instant> = std::sync::OnceLock::new();
        T0.get_or_init(Instant::now).elapsed().as_secs_f64() * 1e6
    }
    fn allocations() -> u64 {
        ALLOCATIONS.load(std::sync::atomic::Ordering::Relaxed)
    }
    // PH2: `--clock allocs` makes every phase (and every `_us` field) an allocation count.
    fn alloc_clock() -> f64 {
        allocations() as f64
    }
    match args.get("clock") {
        None | Some("time") => prof::set_clock(Some(clock)),
        Some("allocs") => prof::set_clock(Some(alloc_clock)),
        Some(_) => return usage(),
    }
    prof::set_alloc_counter(Some(allocations));
    let mut files: HashMap<Hash, Option<Vec<u8>>> = HashMap::new();
    let mut read = |h: &Hash| -> Option<Vec<u8>> {
        files
            .entry(*h)
            .or_insert_with(|| {
                let dir = store.as_ref()?;
                ["grt", "grm", "grp"].iter().find_map(|ext| {
                    std::fs::read(dir.join("sha256").join(format!("{}.{ext}", h.to_hex()))).ok()
                })
            })
            .clone()
    };
    let mut runs = Vec::new();
    for _ in 0..repeats {
        let mut next = 1;
        let mut programs = |a: &mut render_stream_core::apply::Applier, state: &_, payloads: &_| {
            a.set_group_scissor(args.get("group-scissor") != Some("off"));
            a.set_group_merge(args.get("group-merge") != Some("off"));
            if args.get("programs") == Some("synthetic") {
                fill_cmd::register_synthetic_programs(a, state, payloads, &mut next, None)?;
            }
            Ok(())
        };
        match prof::replay_every_with_programs(&data, inline, &mut read, apply_every, &mut programs) {
            Ok(rows) => runs.push(rows),
            Err(e) => {
                eprintln!("rs-core-check profile: {e}");
                return ExitCode::FAILURE;
            }
        }
    }
    let out = std::io::stdout();
    let mut w = out.lock();
    for row in prof::min_over(runs) {
        let _ = writeln!(w, "{}", row.to_json());
    }
    ExitCode::SUCCESS
}

/// `walk-diff <recording>... [--store <dir>] [--missing fail|skip]` (G7o2): replays each recording through two
/// appliers in lockstep, the incremental one and one that walks and re-assembles at every apply
/// (`Applier::always_walk`), and compares what their packed lists paint after every transaction
/// (`Applier::paint_digest`). Prints one line per recording (transactions, how many took the
/// walk, the rows-only and re-assembly paths, mismatching seqs); exits non-zero on any mismatch.
/// `--digests <file>` (G7o3) also writes, per transaction of the incremental applier, one line:
/// the recording, the seq, its paint digest, a digest of its whole packed list as it stands
/// (buffers, dirty ranges, texture operations) and its stats less the timings: two builds that
/// write the same file produce the same output.
/// `--cover` (with `--cover-every N`) also replays an applier with the cover walk off and compares,
/// per checked transaction, what every target pixel of the two lists depends on
/// (`gsw_canvas_draw_list::cover::oracle`): any pixel whose provenance differs fails the run, as
/// does a list that differs from what a walk remembering nothing makes of the same table.
/// `--cover-lists <file>` writes, per transaction of the incremental applier, one line: the
/// recording, the seq, the cover walk's stats (covers, draws and operations left out), a digest
/// of the draw table, operations and instanced ranges its list holds (each draw's binding slot
/// reduced to builtin or not, since slot numbers follow hash-set order) and how many of the draws
/// left out are no-ops: two builds that cull alike write the same file.
/// `--max-texture-side N` sets the executor limit the appliers' cover walks assume
/// (`Applier::max_texture_side`; 0: none).
/// `walk-diff --cover`: what the cover-walk comparison saw over one recording.
#[derive(Default)]
struct CoverDiff {
    /// Transactions whose list left something out, and the most draws and operations it did.
    culled_txs: u32,
    culled_draws: u32,
    culled_ops: u32,
    /// Transactions whose list left a no-op draw out, and the most it did.
    noop_txs: u32,
    noop_draws: u32,
    checked: u32,
    /// (seq, pixels whose provenance differs).
    bad: Vec<(i64, usize)>,
    /// Seqs whose list is not what a walk that remembers nothing makes of the assembled table
    /// (`Applier::cover_recheck`).
    stale: Vec<i64>,
    /// render-stream/16: surface lists compared with their uncut twins.
    surfaces_checked: u32,
}

fn cmd_walk_diff(args: &Args) -> ExitCode {
    use render_stream_core::apply::geom;
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::apply::{Applier, Viewport};
    if args.positional.is_empty() {
        return usage();
    }
    let store = args.get("store").map(PathBuf::from);
    // `--missing skip`: a payload absent from the store (or with no store) stays unprovided.
    let missing_skip = args.get("missing") == Some("skip");
    // `--cover [N]`: also compare, every Nth transaction (`--cover-every`, default 1), the culled
    // list's per-pixel provenance with an uncut applier's.
    let cover_every: Option<usize> = args.get("cover").map(|_| {
        args.get("cover-every")
            .and_then(|s| s.parse().ok())
            .unwrap_or(1usize)
            .max(1)
    });
    let mut digests: Option<std::io::BufWriter<std::fs::File>> = match args.get("digests") {
        Some(f) => match std::fs::File::create(f) {
            Ok(file) => Some(std::io::BufWriter::new(file)),
            Err(e) => {
                eprintln!("rs-core-check walk-diff: {f}: {e}");
                return ExitCode::FAILURE;
            }
        },
        None => None,
    };
    // `--max-texture-side N`: the executor limit the appliers' cover walks assume (0: none).
    let max_side: Option<u32> = args.get("max-texture-side").and_then(|s| s.parse().ok());
    let mut cover_lists: Option<std::io::BufWriter<std::fs::File>> = match args.get("cover-lists")
    {
        Some(f) => match std::fs::File::create(f) {
            Ok(file) => Some(std::io::BufWriter::new(file)),
            Err(e) => {
                eprintln!("rs-core-check walk-diff: {f}: {e}");
                return ExitCode::FAILURE;
            }
        },
        None => None,
    };
    let mut failed = false;
    for path in &args.positional {
        let mut run = || -> Result<(usize, usize, usize, Vec<i64>, CoverDiff, u64), wire::Error> {
            let data =
                std::fs::read(path).map_err(|e| wire::Error::new("io", format!("{path}: {e}")))?;
            let version = wire::version_of_magic(&data)
                .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
            let spans = wire::split_records(&data, version)?;
            let mut v = Validator::new(
                spans[0].bytes(&data),
                spans[0].offset,
                Options::new(version),
            )?;
            let s = v.session();
            let size = s
                .viewport
                .presentation_size
                .unwrap_or(s.viewport.logical_size);
            let vp = Viewport {
                width: size[0].max(1) as u32,
                height: size[1].max(1) as u32,
                clear: s.clear_color,
                global_xform: geom::IDENTITY,
                cull_mask: s.viewport.canvas_cull_mask as u32,
                format: gsw_canvas_draw_list::Format::Rgb10A2,
            };
            let mut inc = Applier::new(vp);
            let mut oracle = Applier::new(vp);
            oracle.always_walk = true;
            if let Some(side) = max_side {
                inc.max_texture_side = side;
                oracle.max_texture_side = side;
            }
            // `--cover`: a third applier with the cover walk off, whose list paints every pixel the
            // culled one must.
            let mut uncut = cover_every.map(|_| {
                let mut a = Applier::new(vp);
                a.cover_walk = false;
                if let Some(side) = max_side {
                    a.max_texture_side = side;
                }
                a
            });
            let mut payloads = PayloadStore::default();
            let mut need = Vec::new();
            let mut skipped = std::collections::HashSet::new();
            let (mut n, mut walks, mut rows_only) = (0, 0, 0);
            let mut surfaces_compared = 0u64;
            let mut bad = Vec::new();
            let mut cover = CoverDiff::default();
            let (mut programs, mut programs_after) = (1u32, 1u32);
            for span in &spans[1..] {
                match v.accept(span.bytes(&data), span.offset)? {
                    Accepted::Resource { hash } => {
                        if let Some(b) = v.inline_payload(&hash) {
                            payloads.provide(b, &hash, version, true)?;
                        }
                    }
                    Accepted::End
                    | Accepted::Tween
                    | Accepted::Flipbook
                    | Accepted::ItemMeta
                    | Accepted::ResourceHint { .. }
                    | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
                    Accepted::Transaction => {
                        payloads.accept_transaction(&v, span.bytes(&data))?;
                        inc.prepare(v.state(), v.delta());
                        oracle.prepare(v.state(), v.delta());
                        inc.needed(v.state(), v.delta(), &payloads, &mut need);
                        let mut more = Vec::new();
                        oracle.needed(v.state(), v.delta(), &payloads, &mut more);
                        if let Some(u) = uncut.as_mut() {
                            u.prepare(v.state(), v.delta());
                            u.needed(v.state(), v.delta(), &payloads, &mut more);
                        }
                        for h in more {
                            if !need.contains(&h) {
                                need.push(h);
                            }
                        }
                        for h in &need {
                            let found = store.as_ref().and_then(|dir| {
                                ["grt", "grm", "grp"].iter().find_map(|ext| {
                                    std::fs::read(
                                        dir.join("sha256").join(format!("{}.{ext}", h.to_hex())),
                                    )
                                    .ok()
                                })
                            });
                            match found {
                                Some(b) => payloads.provide(&b, h, version, true)?,
                                // `--missing skip`: the payload stays unprovided in every applier
                                // alike (as a client whose fetch failed).
                                None if missing_skip => {
                                    if skipped.insert(*h) {
                                        eprintln!("missing payload skipped: {}", h.to_hex());
                                    }
                                }
                                None => {
                                    let why = if store.is_some() { h.to_hex() } else { "no --store".into() };
                                    return Err(wire::Error::new("resource-unavailable", why));
                                }
                            }
                        }
                        if uncut.is_some() {
                            // `--cover`: screen readers and their copies must be what the walk
                            // sees, so every shader gets fill's synthetic program in all three.
                            for a in [&mut inc, &mut oracle].into_iter().chain(uncut.as_mut()) {
                                let mut next = programs;
                                fill_cmd::register_synthetic_programs(
                                    a,
                                    v.state(),
                                    &payloads,
                                    &mut next,
                                    None,
                                )?;
                                programs_after = next;
                            }
                            programs = programs_after;
                        }
                        let st = inc.apply(v.state(), v.delta(), &payloads).clone();
                        oracle.apply(v.state(), v.delta(), &payloads);
                        if let Some(u) = uncut.as_mut() {
                            u.apply(v.state(), v.delta(), &payloads);
                            cover.culled_draws = cover.culled_draws.max(st.covered_draws);
                            cover.culled_ops = cover.culled_ops.max(st.covered_ops);
                            if st.covered_draws + st.covered_ops > 0 {
                                cover.culled_txs += 1;
                            }
                            cover.noop_draws = cover.noop_draws.max(st.noop_draws);
                            if st.noop_draws > 0 {
                                cover.noop_txs += 1;
                            }
                            if n % cover_every.unwrap_or(1) == 0 {
                                cover.checked += 1;
                                let m = inc.cover_provenance().mismatches(&u.cover_provenance());
                                if m > 0 {
                                    cover.bad.push((v.state().seq, m));
                                }
                                if !inc.cover_recheck() {
                                    cover.stale.push(v.state().seq);
                                }
                                // render-stream/16: every surface pass's list, the same way.
                                if let (Some(si), Some(su)) =
                                    (inc.surfaces.as_ref(), u.surfaces.as_ref())
                                {
                                    for id in si.ids() {
                                        let (Some(a), Some(b)) = (si.applier(id), su.applier(id))
                                        else {
                                            continue;
                                        };
                                        cover.surfaces_checked += 1;
                                        let m = a.cover_provenance().mismatches(&b.cover_provenance());
                                        if m > 0 {
                                            cover.bad.push((v.state().seq, m));
                                        }
                                        if !a.cover_recheck() {
                                            cover.stale.push(v.state().seq);
                                        }
                                    }
                                }
                            }
                            u.list.consumed();
                            if let Some(set) = u.surfaces.as_mut() {
                                set.consumed();
                            }
                        }
                        n += 1;
                        if st.structural {
                            walks += 1;
                        } else if !st.reassembled && st.why == 0 {
                            rows_only += 1;
                        }
                        let paint = inc.paint_digest();
                        if paint != oracle.paint_digest() {
                            bad.push(v.state().seq);
                        }
                        // render-stream/16: each surface pass paints what its oracle's does (the
                        // oracle's surface appliers walk every apply too).
                        if let (Some(si), Some(so)) = (inc.surfaces.as_ref(), oracle.surfaces.as_ref()) {
                            if si.ids() != so.ids() {
                                bad.push(v.state().seq);
                            }
                            for id in si.ids() {
                                surfaces_compared += 1;
                                let (a, b) = (si.applier(id), so.applier(id));
                                if a.map(Applier::paint_digest) != b.map(Applier::paint_digest) {
                                    bad.push(v.state().seq);
                                }
                            }
                        }
                        for a in [&mut inc, &mut oracle] {
                            if let Some(set) = a.surfaces.as_mut() {
                                set.consumed();
                            }
                        }
                        if let Some(w) = cover_lists.as_mut() {
                            let mut b = String::new();
                            for d in &inc.list.draws {
                                let mut d = *d;
                                d.program = u32::from(d.program != 0);
                                b.push_str(&format!("{d:?}\n"));
                            }
                            for o in &inc.list.screen_ops {
                                b.push_str(&format!("{o:?}\n"));
                            }
                            for r in &inc.list.instanced {
                                b.push_str(&format!("{r:?}\n"));
                            }
                            let _ = writeln!(
                                w,
                                "{path} {} {} {} {} {} {}",
                                v.state().seq,
                                st.covers,
                                st.covered_draws,
                                st.covered_ops,
                                sha_hex(b.as_bytes()),
                                st.noop_draws
                            );
                        }
                        if let Some(w) = digests.as_mut() {
                            let mut st = st.clone();
                            st.walk_us = 0.0;
                            st.assemble_us = 0.0;
                            let _ = writeln!(
                                w,
                                "{path} {} {} {} {}",
                                v.state().seq,
                                paint.to_hex(),
                                list_digest(&inc.list).to_hex(),
                                sha_hex(format!("{st:?}").as_bytes())
                            );
                        }
                        inc.list.consumed();
                        oracle.list.consumed();
                    }
                }
            }
            Ok((n, walks, rows_only, bad, cover, surfaces_compared))
        };
        match run() {
            Ok((n, walks, rows_only, bad, cover, surfaces_compared)) => {
                println!(
                    "{path}: {n} transactions, {walks} walked, {rows_only} rows-only, {} re-assembled; {} mismatching{}{}{}",
                    n - walks - rows_only,
                    bad.len(),
                    if bad.is_empty() {
                        String::new()
                    } else {
                        format!(" (seqs {:?})", &bad[..bad.len().min(20)])
                    },
                    if cover_every.is_some() {
                        format!(
                            "; cover: {} culled (up to {} draws, {} operations), {} with no-op draws (up to {}), {} checked, {} with pixels differing{}, {} unlike a fresh walk{}",
                            cover.culled_txs,
                            cover.culled_draws,
                            cover.culled_ops,
                            cover.noop_txs,
                            cover.noop_draws,
                            cover.checked,
                            cover.bad.len(),
                            if cover.bad.is_empty() {
                                String::new()
                            } else {
                                format!(" (seq, pixels) {:?}", &cover.bad[..cover.bad.len().min(20)])
                            },
                            cover.stale.len(),
                            if cover.stale.is_empty() {
                                String::new()
                            } else {
                                format!(" (seqs {:?})", &cover.stale[..cover.stale.len().min(20)])
                            }
                        )
                    } else {
                        String::new()
                    },
                    if surfaces_compared > 0 {
                        format!(
                            "; surfaces: {surfaces_compared} passes compared, {} cover-checked",
                            cover.surfaces_checked
                        )
                    } else {
                        String::new()
                    }
                );
                failed |= !bad.is_empty() || !cover.bad.is_empty() || !cover.stale.is_empty();
            }
            Err(e) => {
                println!("{path}: error {e}");
                failed = true;
            }
        }
    }
    if failed {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

/// `material-diff <recording>... [--store <dir>] [--sabotage mra-skip-changed|mra-skip-binding] [--baseline]`
/// (MRA): replays each recording through two appliers in lockstep, the incremental material
/// residency and binding refresh and their oracle, the full walk and full refresh before MRA
/// (`MaterialResidency::full_walk`, `Applier::always_refresh_bindings`), and compares after every
/// transaction: the needed (fetch) list in order, the material counters, the residency itself
/// (shader codes, material bindings and parameters, instance parameters), the paint digest and
/// the stats less their timings. Prints one line per recording (transactions, materials upserted,
/// parameter sets, the mismatching seqs); exits non-zero on any mismatch.
/// `--sabotage mra-skip-changed` drops one changed material per transaction from the incremental
/// visit set, `mra-skip-binding` leaves a binding whose material changed unrefreshed: the run
/// must then mismatch. Newly named shaders get a synthetic program (`synthetic_program`), so the
/// binding refresh runs natively. The whole packed list's digest is reported, not judged: two
/// appliers number their binding slots differently (a released slot goes back in `HashMap`
/// order), which `--baseline` (the oracle on both sides) shows; the paint digest compares the
/// draws with their bindings' values, whatever their slots.
fn cmd_material_diff(args: &Args) -> ExitCode {
    /// (seq, what differed) per mismatching transaction.
    type Mismatches = Vec<(i64, &'static str)>;
    use render_stream_core::apply::geom;
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::apply::programs::ProgramEntry;
    use render_stream_core::apply::{Applier, Viewport};
    if args.positional.is_empty() {
        return usage();
    }
    let store = args.get("store").map(PathBuf::from);
    let baseline = args.get("baseline").is_some();
    let (skip_changed, skip_binding) = match args.get("sabotage") {
        None => (false, false),
        Some("mra-skip-changed") => (true, false),
        Some("mra-skip-binding") => (false, true),
        Some(other) => {
            eprintln!("rs-core-check material-diff: unknown sabotage {other}");
            return ExitCode::from(2);
        }
    };
    let mut failed = false;
    for path in &args.positional {
        let run = || -> Result<(usize, usize, usize, usize, Mismatches), wire::Error> {
            let data =
                std::fs::read(path).map_err(|e| wire::Error::new("io", format!("{path}: {e}")))?;
            let version = wire::version_of_magic(&data)
                .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
            let spans = wire::split_records(&data, version)?;
            let mut v = Validator::new(
                spans[0].bytes(&data),
                spans[0].offset,
                Options::new(version),
            )?;
            let s = v.session();
            let size = s
                .viewport
                .presentation_size
                .unwrap_or(s.viewport.logical_size);
            let vp = Viewport {
                width: size[0].max(1) as u32,
                height: size[1].max(1) as u32,
                clear: s.clear_color,
                global_xform: geom::IDENTITY,
                cull_mask: s.viewport.canvas_cull_mask as u32,
                format: gsw_canvas_draw_list::Format::Rgb10A2,
            };
            let mut inc = Applier::new(vp);
            inc.material_residency_mut().skip_changed = skip_changed;
            inc.skip_binding_refresh = skip_binding;
            if baseline {
                inc.material_residency_mut().full_walk = true;
                inc.always_refresh_bindings = true;
            }
            let mut oracle = Applier::new(vp);
            oracle.material_residency_mut().full_walk = true;
            oracle.always_refresh_bindings = true;
            let mut payloads = PayloadStore::default();
            let (mut need, mut more) = (Vec::new(), Vec::new());
            let (mut n, mut param_sets, mut materials_upserted) = (0, 0, 0);
            let mut programs = 1u32;
            let mut slots_differ = 0usize;
            let mut bad: Vec<(i64, &'static str)> = Vec::new();
            for span in &spans[1..] {
                match v.accept(span.bytes(&data), span.offset)? {
                    Accepted::Resource { hash } => {
                        if let Some(b) = v.inline_payload(&hash) {
                            payloads.provide(b, &hash, version, true)?;
                        }
                    }
                    Accepted::End
                    | Accepted::Tween
                    | Accepted::Flipbook
                    | Accepted::ItemMeta
                    | Accepted::ResourceHint { .. }
                    | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
                    Accepted::Transaction => {
                        payloads.accept_transaction(&v, span.bytes(&data))?;
                        inc.prepare(v.state(), v.delta());
                        oracle.prepare(v.state(), v.delta());
                        // The adapter's part: every newly named shader gets a program. Natively
                        // there is no transpiler: numeric uniforms come from declarations,
                        // and samplers from material and instance parameters.
                        for (sid, hash, _) in inc.pending_shaders(v.state()) {
                            let info = synthetic_program(
                                v.state(),
                                sid,
                                &hash,
                                programs,
                                payloads.shaders.get(&hash).map(String::as_str).unwrap_or(""),
                            );
                            programs += 1;
                            inc.set_program(hash, ProgramEntry::Ready(info.clone()));
                            oracle.set_program(hash, ProgramEntry::Ready(info));
                        }
                        inc.needed(v.state(), v.delta(), &payloads, &mut need);
                        oracle.needed(v.state(), v.delta(), &payloads, &mut more);
                        let seq = v.state().seq;
                        if need != more {
                            bad.push((seq, "needed"));
                        }
                        for h in &need {
                            let dir = store.as_ref().ok_or_else(|| {
                                wire::Error::new("resource-unavailable", "no --store")
                            })?;
                            let b = ["grt", "grm", "grp"]
                                .iter()
                                .find_map(|ext| {
                                    std::fs::read(
                                        dir.join("sha256").join(format!("{}.{ext}", h.to_hex())),
                                    )
                                    .ok()
                                })
                                .ok_or_else(|| {
                                    wire::Error::new("resource-unavailable", h.to_hex())
                                })?;
                            payloads.provide(&b, h, version, true)?;
                        }
                        let mut a = inc.apply(v.state(), v.delta(), &payloads).clone();
                        let mut b = oracle.apply(v.state(), v.delta(), &payloads).clone();
                        n += 1;
                        materials_upserted += v.delta().materials_upserted.len();
                        param_sets += inc.material_counts.param_sets as usize;
                        if inc.material_counts != oracle.material_counts {
                            bad.push((seq, "material-counts"));
                        }
                        if !inc
                            .material_residency()
                            .same_residency(oracle.material_residency())
                        {
                            bad.push((seq, "residency"));
                        }
                        if inc.paint_digest() != oracle.paint_digest() {
                            bad.push((seq, "paint"));
                        }
                        if list_digest(&inc.list) != list_digest(&oracle.list) {
                            slots_differ += 1;
                        }
                        a.walk_us = 0.0;
                        a.assemble_us = 0.0;
                        b.walk_us = 0.0;
                        b.assemble_us = 0.0;
                        if format!("{a:?}") != format!("{b:?}") {
                            bad.push((seq, "stats"));
                        }
                        inc.list.consumed();
                        oracle.list.consumed();
                    }
                }
            }
            Ok((n, materials_upserted, param_sets, slots_differ, bad))
        };
        match run() {
            Ok((n, upserted, param_sets, slots_differ, bad)) => {
                let seqs: std::collections::BTreeSet<i64> = bad.iter().map(|b| b.0).collect();
                let mut kinds: Vec<&str> = bad.iter().map(|b| b.1).collect();
                kinds.sort_unstable();
                kinds.dedup();
                println!(
                    "{path}: {n} transactions, {upserted} materials upserted, {param_sets} param sets, binding slot numbering differs in {slots_differ}; {} mismatching{}",
                    seqs.len(),
                    if bad.is_empty() {
                        String::new()
                    } else {
                        format!(
                            " (kinds {kinds:?}; seqs {:?})",
                            seqs.iter().take(20).collect::<Vec<_>>()
                        )
                    }
                );
                failed |= !bad.is_empty();
            }
            Err(e) => {
                println!("{path}: error {e}");
                failed = true;
            }
        }
    }
    if failed {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

/// `client-diff <recording>... [--store <dir>] [--sabotage ph2-skip-body-digest|ph2-skip-dep-texture|ph2-park-stale|ph2-skip-material-textures]`
/// (PH2): replays each recording through two whole pipelines in lockstep, each its own validator,
/// payload store and applier: the harness receiver's (`DigestPolicy::Inline`, every record
/// digested) with the oracles of PH2's applier paths (`always_scan_dependencies`, `move_walks`,
/// `Names::always_rebuild_materials`), and the client package's (`DigestPolicy::Never`, the
/// `DepIndex` pass, parked moves, the named materials' texture fast path). The stats
/// are compared less `why`, `structural` and `reassembled` (a parked move re-assembles where the
/// oracle re-walks, or does neither where a move flips an item that draws nothing), and the
/// assembly's own counters only when both sides assembled. After every transaction it compares the validator's
/// delta, `pruned` and `released` lists, the needed (fetch) list in order, the material counters,
/// the material residency, the paint digest and the stats less their timings, the upserted meshes'
/// and multimeshes' body identities (the client's cheaper digest must change exactly when the
/// harness's SHA-256 does), and that the harness side digested every record and the client side
/// none. A refusal must carry the same code on both sides. Newly named shaders get a
/// synthetic program on both sides (`synthetic_program`), so the binding refresh runs. Prints one
/// line per recording; exits non-zero on any mismatch. `--sabotage ph2-skip-body-digest` also
/// drops the client side's dynamic mesh body digests (state identity, which `Never` keeps): the
/// run must then mismatch (`body-digests`) on a recording with dynamic meshes;
/// `ph2-skip-dep-texture` makes the client side's dependency pass ignore changed textures'
/// dependents; `ph2-park-stale` leaves a parked entry unflipped when its item moves on or off
/// screen; `ph2-skip-material-textures` never re-builds the named materials' textures on the
/// fast path.
fn cmd_client_diff(args: &Args) -> ExitCode {
    use render_stream_core::apply::geom;
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::apply::programs::ProgramEntry;
    use render_stream_core::apply::{Applier, Viewport};
    if args.positional.is_empty() {
        return usage();
    }
    let store = args.get("store").map(PathBuf::from);
    let sabotage = args.get("sabotage");
    let skip_material_textures = sabotage == Some("ph2-skip-material-textures");
    let (skip_bodies, skip_dep_textures, park_stale) = match sabotage {
        None | Some("ph2-skip-material-textures") => (false, false, false),
        Some("ph2-skip-body-digest") => (true, false, false),
        Some("ph2-skip-dep-texture") => (false, true, false),
        Some("ph2-park-stale") => (false, false, true),
        Some(other) => {
            eprintln!("rs-core-check client-diff: unknown sabotage {other}");
            return ExitCode::from(2);
        }
    };
    struct Side {
        v: Validator,
        payloads: PayloadStore,
        applier: Applier,
        need: Vec<render_stream_core::state::Hash>,
    }
    let mut failed = false;
    for path in &args.positional {
        type Run = (
            usize,
            usize,
            Option<&'static str>,
            (usize, usize),
            Vec<(i64, &'static str)>,
        );
        let run = || -> Result<Run, wire::Error> {
            let data =
                std::fs::read(path).map_err(|e| wire::Error::new("io", format!("{path}: {e}")))?;
            let version = wire::version_of_magic(&data)
                .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
            let spans = wire::split_records(&data, version)?;
            let side = |digest: DigestPolicy| -> Result<Side, wire::Error> {
                let mut opts = Options::new(version);
                opts.digest = digest;
                let v = Validator::new(spans[0].bytes(&data), spans[0].offset, opts)?;
                let s = v.session();
                let size = s
                    .viewport
                    .presentation_size
                    .unwrap_or(s.viewport.logical_size);
                let vp = Viewport {
                    width: size[0].max(1) as u32,
                    height: size[1].max(1) as u32,
                    clear: s.clear_color,
                    global_xform: geom::IDENTITY,
                    cull_mask: s.viewport.canvas_cull_mask as u32,
                    format: gsw_canvas_draw_list::Format::Rgb10A2,
                };
                Ok(Side {
                    v,
                    payloads: PayloadStore::default(),
                    applier: Applier::new(vp),
                    need: Vec::new(),
                })
            };
            let mut h = side(DigestPolicy::Inline)?;
            let mut c = side(DigestPolicy::Never)?;
            c.v.set_skip_body_digests(skip_bodies);
            // The harness side runs the oracles of PH2's applier paths.
            h.applier.always_scan_dependencies = true;
            h.applier.move_walks = true;
            h.applier.names_mut().always_rebuild_materials = true;
            c.applier.skip_dep_textures = skip_dep_textures;
            c.applier.park_stale = park_stale;
            c.applier.names_mut().skip_material_rebuild = skip_material_textures;
            let (mut parked_moves, mut fallback_walks) = (0usize, 0usize);
            use std::collections::HashMap;
            let (mut last_body_h, mut last_body_c) = (HashMap::new(), HashMap::new());
            let (mut last_mm_h, mut last_mm_c) = (HashMap::new(), HashMap::new());
            let mut programs = 1u32;
            let (mut n, mut bodies) = (0usize, 0usize);
            let mut bad: Vec<(i64, &'static str)> = Vec::new();
            let mut refused: Option<&'static str> = None;
            let fetch = |hash: &render_stream_core::state::Hash| -> Result<Vec<u8>, wire::Error> {
                let dir = store
                    .as_ref()
                    .ok_or_else(|| wire::Error::new("resource-unavailable", "no --store"))?;
                ["grt", "grm", "grp"]
                    .iter()
                    .find_map(|ext| {
                        std::fs::read(dir.join("sha256").join(format!("{}.{ext}", hash.to_hex())))
                            .ok()
                    })
                    .ok_or_else(|| wire::Error::new("resource-unavailable", hash.to_hex()))
            };
            for span in &spans[1..] {
                let rec = span.bytes(&data);
                // A refusal must be the same on both sides (the client keeps every check that
                // reads no record digest); then the recording ends there.
                let (ah, ac) = match (h.v.accept(rec, span.offset), c.v.accept(rec, span.offset)) {
                    (Ok(a), Ok(b)) => (a, b),
                    (Err(a), Err(b)) if a.code == b.code => {
                        refused = Some(a.code);
                        break;
                    }
                    _ => {
                        bad.push((h.v.state().seq, "refusal"));
                        break;
                    }
                };
                let seq = h.v.state().seq;
                if ah != ac {
                    bad.push((seq, "accepted"));
                    continue;
                }
                match ah {
                    Accepted::Resource { hash } => {
                        for s in [&mut h, &mut c] {
                            if let Some(b) = s.v.inline_payload(&hash) {
                                s.payloads.provide(b, &hash, version, true)?;
                            }
                        }
                    }
                    Accepted::End
                    | Accepted::Tween
                    | Accepted::Flipbook
                    | Accepted::ItemMeta
                    | Accepted::ResourceHint { .. }
                    | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
                    Accepted::Transaction => {
                        n += 1;
                        bodies += h.v.dynamic_bodies().len();
                        if h.v.delta() != c.v.delta() {
                            bad.push((seq, "delta"));
                        }
                        if h.v.pruned() != c.v.pruned() || h.v.released() != c.v.released() {
                            bad.push((seq, "pruned-released"));
                        }
                        // The body digests are state identity (no-op detection, `mesh-version`,
                        // `multimesh-version`): `Never` keeps them as a cheaper identity, so each
                        // upserted entry's digests must change exactly when the harness's do (and
                        // be present exactly where they are), its other surface fields equal.
                        let (hs, cs) = (h.v.state(), c.v.state());
                        for &id in &h.v.delta().meshes_upserted {
                            let (Some(a), Some(b)) = (hs.meshes.get(&id), cs.meshes.get(&id)) else {
                                bad.push((seq, "body-digests"));
                                continue;
                            };
                            let da: Vec<_> = a.surfaces.iter().map(|x| x.body_sha256).collect();
                            let db: Vec<_> = b.surfaces.iter().map(|x| x.body_sha256).collect();
                            let mask = |m: &render_stream_core::state::Mesh| {
                                let mut m = m.clone();
                                m.surfaces.iter_mut().for_each(|x| x.body_sha256 = None);
                                m
                            };
                            let changed_a = last_body_h.get(&id) != Some(&da);
                            let changed_b = last_body_c.get(&id) != Some(&db);
                            if mask(a) != mask(b)
                                || changed_a != changed_b
                                || da.iter().zip(&db).any(|(x, y)| x.is_some() != y.is_some())
                            {
                                bad.push((seq, "body-digests"));
                            }
                            last_body_h.insert(id, da);
                            last_body_c.insert(id, db);
                        }
                        for &id in &h.v.delta().multimeshes_upserted {
                            let da = hs.multimeshes.get(&id).map(|m| m.buffer_sha256);
                            let db = cs.multimeshes.get(&id).map(|m| m.buffer_sha256);
                            let changed_a = last_mm_h.get(&id) != Some(&da);
                            let changed_b = last_mm_c.get(&id) != Some(&db);
                            if changed_a != changed_b
                                || da.map(|d| d.is_some()) != db.map(|d| d.is_some())
                            {
                                bad.push((seq, "body-digests"));
                            }
                            last_mm_h.insert(id, da);
                            last_mm_c.insert(id, db);
                        }
                        for s in [&mut h, &mut c] {
                            s.payloads.accept_transaction(&s.v, rec)?;
                            s.applier.prepare(s.v.state(), s.v.delta());
                        }
                        for (sid, hash, _) in h.applier.pending_shaders(h.v.state()) {
                            let info = synthetic_program(
                                h.v.state(),
                                sid,
                                &hash,
                                programs,
                                h.payloads.shaders.get(&hash).map(String::as_str).unwrap_or(""),
                            );
                            programs += 1;
                            h.applier.set_program(hash, ProgramEntry::Ready(info.clone()));
                            c.applier.set_program(hash, ProgramEntry::Ready(info));
                        }
                        for s in [&mut h, &mut c] {
                            s.applier
                                .needed(s.v.state(), s.v.delta(), &s.payloads, &mut s.need);
                        }
                        if h.need != c.need {
                            bad.push((seq, "needed"));
                        }
                        for s in [&mut h, &mut c] {
                            for hash in s.need.clone() {
                                let b = fetch(&hash)?;
                                s.payloads.provide(&b, &hash, version, true)?;
                            }
                        }
                        let mut a = h.applier.apply(h.v.state(), h.v.delta(), &h.payloads).clone();
                        let mut b = c.applier.apply(c.v.state(), c.v.delta(), &c.payloads).clone();
                        if h.applier.material_counts != c.applier.material_counts {
                            bad.push((seq, "material-counts"));
                        }
                        if !h
                            .applier
                            .material_residency()
                            .same_residency(c.applier.material_residency())
                        {
                            bad.push((seq, "residency"));
                        }
                        if h.applier.paint_digest() != c.applier.paint_digest() {
                            bad.push((seq, "paint"));
                        }
                        // How the two got there may differ (a parked move re-assembles where the
                        // oracle re-walks); what they drew may not.
                        use render_stream_core::apply::Why;
                        parked_moves += usize::from(b.why & Why::MOVE_ATTACH != 0);
                        fallback_walks += usize::from(a.why & Why::MOVE_FALLBACK != 0);
                        // The assembly's own counters exist only where it ran.
                        let both = (a.structural || a.reassembled) && (b.structural || b.reassembled);
                        for st in [&mut a, &mut b] {
                            st.walk_us = 0.0;
                            st.assemble_us = 0.0;
                            st.why = 0;
                            st.structural = false;
                            st.reassembled = false;
                            if !both {
                                st.attached_items = 0;
                                st.lowered_draws = 0;
                                st.assembly_skips = 0;
                            }
                        }
                        if format!("{a:?}") != format!("{b:?}") {
                            if !bad.iter().any(|x| x.1 == "stats") {
                                eprintln!("seq {seq} stats differ:\n  harness {a:?}\n  client  {b:?}");
                            }
                            bad.push((seq, "stats"));
                        }
                        h.applier.list.consumed();
                        c.applier.list.consumed();
                    }
                }
            }
            let digests = |v: &Validator| v.record_digests().iter().filter(|d| d.is_some()).count();
            let records = h.v.record_digests().len();
            if digests(&h.v) != records || (refused.is_none() && records != spans.len()) {
                bad.push((-1, "harness-digests"));
            }
            if digests(&c.v) != 0 {
                bad.push((-1, "client-digests"));
            }
            Ok((n, bodies, refused, (parked_moves, fallback_walks), bad))
        };
        match run() {
            Ok((n, bodies, refused, (parked, walks), bad)) => {
                let seqs: std::collections::BTreeSet<i64> = bad.iter().map(|b| b.0).collect();
                let mut kinds: Vec<&str> = bad.iter().map(|b| b.1).collect();
                kinds.sort_unstable();
                kinds.dedup();
                println!(
                    "{path}: {n} transactions, {bodies} dynamic bodies, {parked} parked moves (oracle: {walks} move walks){}; {} mismatching{}",
                    refused.map_or(String::new(), |c| format!(", both refused {c}")),
                    seqs.len(),
                    if bad.is_empty() {
                        String::new()
                    } else {
                        format!(
                            " (kinds {kinds:?}; seqs {:?})",
                            seqs.iter().take(20).collect::<Vec<_>>()
                        )
                    }
                );
                failed |= !bad.is_empty();
            }
            Err(e) => {
                println!("{path}: error {e}");
                failed = true;
            }
        }
    }
    if failed {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

/// MRA (`material-diff`): a stand-in for the transpiler's program of shader `sid`: a uniform per
/// numeric declaration in the shader code, a sampler per texture parameter of its `ok`
/// materials (including item instance parameters), and its own
/// vertex stage for odd hashes (so its binding reads its canvas transform).
fn synthetic_program(
    state: &render_stream_core::state::ResolvedState,
    sid: render_stream_core::state::Id,
    hash: &render_stream_core::state::Hash,
    program: u32,
    code: &str,
) -> render_stream_core::apply::programs::ProgramInfo {
    let meta = synthetic_meta(state, sid, hash, code);
    render_stream_core::apply::programs::ProgramInfo::from_meta_json(program, &meta.to_string())
        .expect("a synthetic program's metadata parses")
}

/// [`synthetic_program`]'s transpiler metadata.
fn synthetic_meta(
    state: &render_stream_core::state::ResolvedState,
    sid: render_stream_core::state::Id,
    hash: &render_stream_core::state::Hash,
    code: &str,
) -> J {
    use render_stream_core::state::{EntryStatus, Param, ParamValue};
    let mut seen = std::collections::BTreeSet::new();
    let (mut uniforms, mut samplers) = (Vec::new(), Vec::new());
    let mut add = |p: &Param| {
        if !seen.insert(p.name.to_string()) {
            return;
        }
        if matches!(p.value, ParamValue::Tex(_)) {
            samplers.push(json!({"name": &*p.name, "filter": "linear", "repeat": false}));
        }
    };
    let mats: Vec<_> = state
        .materials
        .values()
        .filter(|m| m.status == EntryStatus::Ok && m.shader == Some(sid))
        .collect();
    for m in &mats {
        for p in &m.params {
            add(p);
        }
    }
    for it in state.items.values() {
        if it.material.is_some_and(|m| mats.iter().any(|x| x.id == m)) {
            for p in &it.instance_params {
                add(p);
            }
        }
    }
    for u in render_stream_core::apply::programs::synthetic_uniforms(code) {
        let ty = match u.kind {
            render_stream_core::apply::programs::UniformKind::Bool => "bool",
            render_stream_core::apply::programs::UniformKind::Int => {
                ["int", "ivec2", "ivec3", "ivec4"][u.components as usize - 1]
            }
            render_stream_core::apply::programs::UniformKind::Float => {
                ["float", "vec2", "vec3", "vec4"][u.components as usize - 1]
            }
        };
        uniforms.push(json!({"name": &*u.name, "type": ty, "components": u.components,
            "instance": u.instance, "integer": u.kind != render_stream_core::apply::programs::UniformKind::Float,
            "unset": u.unset}));
    }
    json!({"blend": "mix", "lightMode": "normal", "uniforms": uniforms,
        "samplers": samplers, "screenTexture": null, "vertexStage": hash.0[0] & 1 == 1,
        "time": false})
}

/// A digest of a packed list's whole contents as they stand (its `Debug` form, streamed).
fn list_digest(l: &gsw_canvas_draw_list::DrawList) -> render_stream_core::state::Hash {
    use sha2::{Digest, Sha256};
    struct W(Sha256);
    impl std::fmt::Write for W {
        fn write_str(&mut self, s: &str) -> std::fmt::Result {
            self.0.update(s.as_bytes());
            Ok(())
        }
    }
    let mut w = W(Sha256::new());
    let _ = std::fmt::Write::write_fmt(&mut w, format_args!("{l:?}"));
    let mut out = [0u8; 32];
    out.copy_from_slice(&w.0.finalize());
    render_stream_core::state::Hash(out)
}

fn sha_hex(b: &[u8]) -> String {
    use sha2::{Digest, Sha256};
    Sha256::digest(b)
        .iter()
        .map(|x| format!("{x:02x}"))
        .collect()
}

/// `scissors <recording> [--store <dir>]` (`clip-parity`):
/// replays every transaction through the applier (natively, no GL) and prints one JSON line per
/// transaction, `{"seq":n,"items":[[id,[x0,y0,x1,y1]|null],...]}`: every item the walk visited,
/// with the integer scissor it draws under (its own or its clip owner's, half-open) or null.
/// `scripts/lib/gate7-gsw-checks.ts` compares it with `clip-derive.ts` item by item.
fn cmd_scissors(args: &Args) -> ExitCode {
    use render_stream_core::apply::geom;
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::apply::{Applier, Viewport};
    let Some(path) = args.positional.first() else {
        return usage();
    };
    let store = args.get("store").map(PathBuf::from);
    let run = || -> Result<(), wire::Error> {
        let data = std::fs::read(path)
            .map_err(|e| wire::Error::new("recording-unreadable", e.to_string()))?;
        let version = wire::version_of_magic(&data)
            .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
        let spans = wire::split_records(&data, version)?;
        let mut v = Validator::new(
            spans[0].bytes(&data),
            spans[0].offset,
            Options::new(version),
        )?;
        let s = v.session();
        let mut a = Applier::new(Viewport {
            width: s.viewport.logical_size[0].max(1) as u32,
            height: s.viewport.logical_size[1].max(1) as u32,
            clear: s.clear_color,
            global_xform: geom::IDENTITY,
            cull_mask: s.viewport.canvas_cull_mask as u32,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        });
        let mut payloads = PayloadStore::default();
        let mut need = Vec::new();
        let mut out = std::io::stdout().lock();
        for span in &spans[1..] {
            match v.accept(span.bytes(&data), span.offset)? {
                Accepted::Resource { hash } => {
                    if let Some(b) = v.inline_payload(&hash) {
                        payloads.provide(b, &hash, version, true)?;
                    }
                }
                Accepted::End
                | Accepted::Tween
                | Accepted::Flipbook
                | Accepted::ItemMeta
                | Accepted::ResourceHint { .. }
                | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
                Accepted::Transaction => {
                    payloads.accept_transaction(&v, span.bytes(&data))?;
                    a.prepare(v.state(), v.delta());
                    a.needed(v.state(), v.delta(), &payloads, &mut need);
                    for h in &need {
                        let Some(dir) = store.as_ref() else { break };
                        for ext in ["grt", "grm", "grp"] {
                            let p = dir.join("sha256").join(format!("{}.{ext}", h.to_hex()));
                            if let Ok(b) = std::fs::read(&p) {
                                payloads.provide(&b, h, version, true)?;
                                break;
                            }
                        }
                    }
                    a.apply(v.state(), v.delta(), &payloads);
                    a.list.consumed();
                    let items: Vec<J> = a
                        .scissors()
                        .into_iter()
                        .map(|(id, r)| json!([id, r.map(|r| json!(r)).unwrap_or(J::Null)]))
                        .collect();
                    let line = json!({"seq": v.state().seq, "items": items});
                    let _ = writeln!(out, "{line}");
                }
            }
        }
        Ok(())
    };
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("rs-core-check scissors: {e}");
            ExitCode::FAILURE
        }
    }
}

/// `lowered <recording> --seqs a,b,... [--store <dir>]`:
/// replays every transaction through the applier (natively, no GL) and, after each listed seq,
/// prints one JSON line `{"seq":n,"items":[{"id":i,"pos":[x,y,...],"col":[r,g,b,a,...],
/// "idx":[...]},...]}`: every item's lowered vertices (item-local, its draw transforms applied, f32
/// values), straight vertex colours and indices. `scripts/lib/gate7-gsw-g45.ts`'s
/// `lowering-parity` finds every hand-lowered shape of gate 5's expected.json in them bit for bit.
fn cmd_lowered(args: &Args) -> ExitCode {
    use render_stream_core::apply::geom;
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::apply::{Applier, Viewport};
    let (Some(path), Some(seqs)) = (args.positional.first(), args.get("seqs")) else {
        return usage();
    };
    let seqs: Vec<i64> = seqs
        .split(',')
        .filter_map(|s| s.trim().parse().ok())
        .collect();
    let store = args.get("store").map(PathBuf::from);
    let run = || -> Result<(), wire::Error> {
        let data = std::fs::read(path)
            .map_err(|e| wire::Error::new("recording-unreadable", e.to_string()))?;
        let version = wire::version_of_magic(&data)
            .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
        let spans = wire::split_records(&data, version)?;
        let mut v = Validator::new(
            spans[0].bytes(&data),
            spans[0].offset,
            Options::new(version),
        )?;
        let s = v.session();
        let mut a = Applier::new(Viewport {
            width: s.viewport.logical_size[0].max(1) as u32,
            height: s.viewport.logical_size[1].max(1) as u32,
            clear: s.clear_color,
            global_xform: geom::IDENTITY,
            cull_mask: s.viewport.canvas_cull_mask as u32,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        });
        let mut payloads = PayloadStore::default();
        let mut need = Vec::new();
        let mut out = std::io::stdout().lock();
        for span in &spans[1..] {
            match v.accept(span.bytes(&data), span.offset)? {
                Accepted::Resource { hash } => {
                    if let Some(b) = v.inline_payload(&hash) {
                        payloads.provide(b, &hash, version, true)?;
                    }
                }
                Accepted::End
                | Accepted::Tween
                | Accepted::Flipbook
                | Accepted::ItemMeta
                | Accepted::ResourceHint { .. }
                | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
                Accepted::Transaction => {
                    payloads.accept_transaction(&v, span.bytes(&data))?;
                    a.prepare(v.state(), v.delta());
                    a.needed(v.state(), v.delta(), &payloads, &mut need);
                    for h in &need {
                        let Some(dir) = store.as_ref() else { break };
                        for ext in ["grt", "grm", "grp"] {
                            let p = dir.join("sha256").join(format!("{}.{ext}", h.to_hex()));
                            if let Ok(b) = std::fs::read(&p) {
                                payloads.provide(&b, h, version, true)?;
                                break;
                            }
                        }
                    }
                    a.apply(v.state(), v.delta(), &payloads);
                    a.list.consumed();
                    if !seqs.contains(&v.state().seq) {
                        continue;
                    }
                    let items: Vec<J> = a
                        .lowered_items()
                        .into_iter()
                        .map(|(id, l)| {
                            let pos: Vec<f32> = l.verts.iter().flat_map(|x| x.pos).collect();
                            let col: Vec<f32> = l.verts.iter().flat_map(|x| x.color).collect();
                            json!({"id": id, "pos": pos, "col": col, "idx": l.idx})
                        })
                        .collect();
                    let line = json!({"seq": v.state().seq, "items": items});
                    let _ = writeln!(out, "{line}");
                }
            }
        }
        Ok(())
    };
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("rs-core-check lowered: {e}");
            ExitCode::FAILURE
        }
    }
}

/// `state-dump <recording> --seqs a,b,... --out <dir>`: writes `<dir>/seq-<n>.json`, the resolved
/// state after transaction n exactly as the native receiver's `RS_RECEIVER_STATE_SEQS` dump spells
/// it (`canon::write_state_godot`); the GSW receiver's `state_dump()` is the same function.
fn cmd_state_dump(args: &Args) -> ExitCode {
    let (Some(path), Some(seqs), Some(out)) =
        (args.positional.first(), args.get("seqs"), args.get("out"))
    else {
        return usage();
    };
    let seqs: Vec<i64> = seqs
        .split(',')
        .filter_map(|s| s.trim().parse().ok())
        .collect();
    let run = || -> Result<usize, wire::Error> {
        let data = std::fs::read(path)
            .map_err(|e| wire::Error::new("recording-unreadable", e.to_string()))?;
        let version = wire::version_of_magic(&data)
            .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
        let spans = wire::split_records(&data, version)?;
        let mut v = Validator::new(
            spans[0].bytes(&data),
            spans[0].offset,
            Options::new(version),
        )?;
        std::fs::create_dir_all(out).map_err(|e| wire::Error::new("out", e.to_string()))?;
        let mut n = 0;
        for span in &spans[1..] {
            if let Accepted::Transaction = v.accept(span.bytes(&data), span.offset)? {
                let seq = v.state().seq;
                if seqs.contains(&seq) {
                    let mut buf = Vec::new();
                    canon::write_state_godot(&mut buf, v.state());
                    buf.push(b'\n');
                    std::fs::write(Path::new(out).join(format!("seq-{seq}.json")), buf)
                        .map_err(|e| wire::Error::new("out", e.to_string()))?;
                    n += 1;
                }
            }
        }
        Ok(n)
    };
    match run() {
        Ok(n) => {
            println!("state-dump: {n} states");
            ExitCode::SUCCESS
        }
        Err(e) => {
            eprintln!("rs-core-check state-dump: {e}");
            ExitCode::FAILURE
        }
    }
}

/// W11t: decodes a coded-message file (`rs_live_coding_tool encode`, or a live client's capture of
/// what it received) through rs-core's `LiveDecoder`, the receivers' decoder, and compares the
/// result with `--expect` (a recording: its magic + session, then each record, as messages).
/// Prints one JSON object: messages, prefixed, equal, the first mismatch, and the decode time per
/// transaction (min over --repeats passes; --stats writes one JSON line per transaction). A
/// sabotage drops the first based message's base (`drop-base`) or flips its prefix's first byte
/// (`wrong-prefix`); the object then reports the `coding` error and how many based messages
/// were skipped after it.
fn cmd_live_decode(args: &Args) -> ExitCode {
    let Some(path) = args.positional.first() else {
        return usage();
    };
    let data = match std::fs::read(path) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("{path}: {e}");
            return ExitCode::from(1);
        }
    };
    let messages = match coding::split_messages(&data) {
        Ok(m) => m,
        Err(e) => {
            println!("{}", json!({"error": e.to_string()}));
            return ExitCode::from(1);
        }
    };
    let keep = args.get("bases").unwrap_or("keep") == "keep";
    let repeats: usize = args
        .get("repeats")
        .and_then(|r| r.parse().ok())
        .unwrap_or(1)
        .max(1);
    let sabotage = args.get("sabotage");
    let expected: Option<Vec<Vec<u8>>> = match args.get("expect") {
        None => None,
        Some(p) => {
            let rec = match std::fs::read(p) {
                Ok(d) => d,
                Err(e) => {
                    eprintln!("{p}: {e}");
                    return ExitCode::from(1);
                }
            };
            let Some(version) = wire::version_of_magic(&rec) else {
                eprintln!("{p}: no render-stream magic");
                return ExitCode::from(1);
            };
            let spans = match wire::split_records(&rec, version) {
                Ok(s) => s,
                Err(e) => {
                    eprintln!("{p}: {e}");
                    return ExitCode::from(1);
                }
            };
            let mut out = Vec::new();
            for (i, span) in spans.iter().enumerate() {
                if i == 0 {
                    out.push(rec[..span.offset + span.byte_length].to_vec());
                } else {
                    out.push(span.bytes(&rec).to_vec());
                }
            }
            Some(out)
        }
    };
    let mut best = vec![f64::INFINITY; messages.len()];
    let mut summary = json!({});
    for pass in 0..repeats {
        let mut d = LiveDecoder::new(keep, 1 << 30);
        let mut equal = 0usize;
        let mut first_mismatch: Option<usize> = None;
        let mut error: Option<J> = None;
        let mut skipped = 0usize;
        let mut sabotaged = false;
        let mut prefixed = 0usize;
        let mut max_retained = 0usize;
        let mut max_retained_bytes = 0usize;
        for (i, m) in messages.iter().enumerate() {
            let based = m.len() >= coding::ENVELOPE_LEN
                && u32::from_le_bytes([m[0], m[1], m[2], m[3]]) == coding::ENVELOPE_MAGIC
                && m[16..24] != [0u8; 8];
            if based {
                prefixed += 1;
            }
            if !sabotaged && based && i + 1 < messages.len() {
                match sabotage {
                    Some("drop-base") => {
                        // Message i never arrives: the next transaction is coded against it.
                        sabotaged = true;
                        continue;
                    }
                    Some("wrong-prefix") => {
                        sabotaged = true;
                        d.sabotage_wrong_prefix = true;
                    }
                    _ => {}
                }
            }
            let t0 = Instant::now();
            let r = d.decode(m);
            let us = t0.elapsed().as_secs_f64() * 1e6;
            best[i] = best[i].min(us);
            max_retained = max_retained.max(d.retained().len());
            max_retained_bytes = max_retained_bytes.max(d.retained_bytes());
            match r {
                Ok(Outcome::Skipped) => skipped += 1,
                Ok(Outcome::Plain) => {
                    if expected
                        .as_ref()
                        .map(|e| e.get(i).map(|x| &x[..]) == Some(&m[..]))
                        == Some(true)
                    {
                        equal += 1;
                    } else if first_mismatch.is_none() {
                        first_mismatch = Some(i);
                    }
                }
                Ok(Outcome::Decoded) => {
                    let ok = match &expected {
                        Some(e) => e.get(i).map(|x| &x[..]) == Some(d.output()),
                        None => true,
                    };
                    if ok {
                        equal += 1;
                    } else if first_mismatch.is_none() {
                        first_mismatch = Some(i);
                    }
                }
                Err(e) => {
                    if error.is_none() {
                        error = Some(
                            json!({"index": i, "seq": d.seq(), "code": e.code, "detail": e.detail}),
                        );
                    }
                }
            }
        }
        if pass + 1 == repeats {
            summary = json!({
                "messages": messages.len(),
                "prefixed": prefixed,
                "expected": expected.as_ref().map(|e| e.len()),
                "equal": equal,
                "first_mismatch": first_mismatch,
                "error": error,
                "skipped": skipped,
                "coded_bytes": d.stats.coded_bytes,
                "decoded_bytes": d.stats.decoded_bytes,
                "max_retained": max_retained,
                "max_retained_bytes": max_retained_bytes,
                "sabotage": sabotage,
            });
        }
    }
    if let Some(p) = args.get("stats") {
        let mut f = match std::fs::File::create(p) {
            Ok(f) => std::io::BufWriter::new(f),
            Err(e) => {
                eprintln!("{p}: {e}");
                return ExitCode::from(1);
            }
        };
        for (i, m) in messages.iter().enumerate() {
            if m.len() >= coding::ENVELOPE_LEN
                && u32::from_le_bytes([m[0], m[1], m[2], m[3]]) == coding::ENVELOPE_MAGIC
            {
                let seq = u64::from_le_bytes(m[8..16].try_into().unwrap());
                let base = u64::from_le_bytes(m[16..24].try_into().unwrap());
                let _ = writeln!(
                    f,
                    "{}",
                    json!({"index": i, "seq": seq, "base_seq": base, "coded_bytes": m.len(), "decode_us": (best[i] * 10.0).round() / 10.0})
                );
            }
        }
    }
    let total: f64 = best.iter().filter(|x| x.is_finite()).sum();
    summary["decode_us_total"] = json!((total * 10.0).round() / 10.0);
    println!("{summary}");
    let ok = summary["error"].is_null()
        && summary["first_mismatch"].is_null()
        && (expected.is_none() || summary["equal"] == summary["expected"]);
    if ok || sabotage.is_some() {
        ExitCode::SUCCESS
    } else {
        ExitCode::from(1)
    }
}

/// What an executor holds after consuming draw lists (PH3 `draw-skip-diff`): the GL executor's
/// upload contract (`canvas_items/gl.rs` `upload`, `version_bindings`, `texture_ops`) on plain
/// arrays. An array takes everything on `dirty.all`, on the first upload or when it outgrows its
/// capacity (grown to the next power of two), else only the dirty ranges (clamped to the list's
/// length); bindings take every slot on `dirty.all` or a slot-count change; texture operations run
/// in order. After an upload, the array prefixes the list holds must equal the list's.
#[derive(Default)]
struct GpuMirror {
    started: bool,
    items: Vec<gsw_canvas_draw_list::Item>,
    vertices: Vec<gsw_canvas_draw_list::Vertex>,
    indices: Vec<u32>,
    instances: Vec<gsw_canvas_draw_list::Instance>,
    bindings: Vec<gsw_canvas_draw_list::Binding>,
    /// Texture id -> (kind, width, height, SHA-256 of the uploaded bytes).
    textures: std::collections::BTreeMap<u32, (u8, u32, u32, [u8; 32])>,
}

impl GpuMirror {
    fn upload<T: Copy + Default>(
        gpu: &mut Vec<T>,
        list: &[T],
        dirty: &gsw_canvas_draw_list::Ranges,
        all: bool,
    ) {
        let mut all = all;
        if list.len() > gpu.len() {
            gpu.resize(list.len().next_power_of_two(), T::default());
            all = true;
        }
        let ranges = if all {
            vec![(0, list.len() as u32)]
        } else {
            dirty.as_slice().to_vec()
        };
        for (start, end) in ranges {
            let end = (end as usize).min(list.len());
            let start = start as usize;
            if start < end {
                gpu[start..end].copy_from_slice(&list[start..end]);
            }
        }
    }

    /// Consumes `list` as the executor does (the caller then calls `list.consumed()`).
    fn execute(&mut self, list: &gsw_canvas_draw_list::DrawList) -> Result<(), String> {
        use gsw_canvas_draw_list::TextureOp;
        use sha2::{Digest, Sha256};
        for op in &list.texture_ops {
            let (kind, id, w, h) = match *op {
                TextureOp::Size { .. } => continue,
                TextureOp::Free { id } => {
                    self.textures.remove(&id);
                    continue;
                }
                TextureOp::Upload {
                    id, width, height, ..
                } => (0u8, id, width, height),
                TextureOp::UploadHalf {
                    id, width, height, ..
                } => (1, id, width, height),
                TextureOp::UploadCompressed {
                    id, width, height, ..
                } => (2, id, width, height),
                // A surface alias holds no bytes: the mirror keeps it as a sizeless entry.
                TextureOp::Surface { id, surface } => {
                    let mut d = [0u8; 32];
                    d[..4].copy_from_slice(&surface.to_le_bytes());
                    self.textures.insert(id, (3, 0, 0, d));
                    continue;
                }
            };
            let (bytes, len) = op.byte_len().expect("an upload");
            let data = list
                .texture_data(bytes, len)
                .ok_or_else(|| format!("texture {id}: {len} bytes not in the list"))?;
            let mut d = [0u8; 32];
            d.copy_from_slice(&Sha256::digest(data));
            self.textures.insert(id, (kind, w, h, d));
        }
        let all = list.dirty.all || !self.started;
        self.started = true;
        Self::upload(&mut self.items, &list.items, &list.dirty.items, all);
        Self::upload(
            &mut self.vertices,
            &list.vertices,
            &list.dirty.vertices,
            all,
        );
        Self::upload(&mut self.indices, &list.indices, &list.dirty.indices, all);
        Self::upload(
            &mut self.instances,
            &list.instances,
            &list.dirty.instances,
            all,
        );
        let n = list.bindings.len();
        if all || self.bindings.len() != n {
            self.bindings = list.bindings.clone();
        } else {
            for &(start, end) in list.dirty.bindings.as_slice() {
                for slot in start as usize..(end as usize).min(n) {
                    self.bindings[slot] = list.bindings[slot].clone();
                }
            }
        }
        Ok(())
    }

    /// The arrays the executor would draw from differ from the list's (named), or None.
    fn differs(&self, list: &gsw_canvas_draw_list::DrawList) -> Option<&'static str> {
        if self.items[..list.items.len()] != list.items[..] {
            return Some("items");
        }
        if self.vertices[..list.vertices.len()] != list.vertices[..] {
            return Some("vertices");
        }
        if self.indices[..list.indices.len()] != list.indices[..] {
            return Some("indices");
        }
        if self.instances[..list.instances.len()] != list.instances[..] {
            return Some("instances");
        }
        if self.bindings != list.bindings {
            return Some("bindings");
        }
        None
    }
}

/// `draw-skip-diff <recording>... [--store <dir>] [--every N] [--sabotage ph3-drop-pending]`
/// (PH3): the client's `applyOn: "message"` applies each transaction as it arrives and draws only
/// at the next frame callback, so one executor consumption can follow several applies. This
/// replays each recording through two appliers in the client's configuration
/// (`DigestPolicy::Never`), each with a [`GpuMirror`] executor: the oracle draws after every
/// apply; the other draws after a pseudo-random run of 1..=N applies (default 3; and after the
/// last). At every draw of the skipping side it compares that side's mirror with its own list (the
/// arrays the executor would draw from), its list's arrays, draw table (each draw with the binding
/// it names: slots are numbered in a per-applier hash order), screen operations and instanced
/// draws with the oracle's list, and its texture set with the oracle's. Prints one line per
/// recording; exits non-zero on any mismatch. `--sabotage ph3-drop-pending` drops the pending
/// dirty ranges and texture operations of an apply that is not drawn (what a list cleared at every
/// apply would do): the run must then mismatch.
fn cmd_draw_skip_diff(args: &Args) -> ExitCode {
    use render_stream_core::apply::geom;
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::apply::programs::ProgramEntry;
    use render_stream_core::apply::{Applier, Viewport};
    if args.positional.is_empty() {
        return usage();
    }
    let store = args.get("store").map(PathBuf::from);
    let every: u64 = match args.get("every").map(str::parse) {
        None => 3,
        Some(Ok(n)) if n >= 1 => n,
        _ => return usage(),
    };
    let drop_pending = match args.get("sabotage") {
        None => false,
        Some("ph3-drop-pending") => true,
        Some(other) => {
            eprintln!("rs-core-check draw-skip-diff: unknown sabotage {other}");
            return ExitCode::from(2);
        }
    };
    struct Side {
        v: Validator,
        payloads: PayloadStore,
        applier: Applier,
        need: Vec<render_stream_core::state::Hash>,
        gpu: GpuMirror,
    }
    /// The skipping side's draw: execute on its mirror, then compare (see above).
    fn draw_k(o: &Side, k: &mut Side, seq: i64, bad: &mut Vec<(i64, String)>) {
        if let Err(e) = k.gpu.execute(&k.applier.list) {
            bad.push((seq, format!("execute: {e}")));
        }
        let (lo, lk) = (&o.applier.list, &k.applier.list);
        if let Some(what) = k.gpu.differs(lk) {
            bad.push((seq, what.into()));
        }
        fn first_diff<T: PartialEq + std::fmt::Debug>(a: &[T], b: &[T]) -> Option<String> {
            if a == b {
                return None;
            }
            let i = a
                .iter()
                .zip(b)
                .position(|(x, y)| x != y)
                .unwrap_or(a.len().min(b.len()));
            Some(format!(
                "len {} vs {}, first at {i}: {:?} vs {:?}",
                a.len(),
                b.len(),
                a.get(i),
                b.get(i)
            ))
        }
        // Binding slots are assigned in a per-applier hash order, so two appliers' draw tables
        // agree only with each draw's slot replaced by the binding it names.
        let canon = |l: &gsw_canvas_draw_list::DrawList| -> Vec<String> {
            l.draws
                .iter()
                .map(|d| {
                    let b = (d.program as usize)
                        .checked_sub(1)
                        .and_then(|i| l.bindings.get(i));
                    let mut d = *d;
                    d.program = 0;
                    format!("{d:?} {b:?}")
                })
                .collect()
        };
        for (what, d) in [
            ("list-draws", first_diff(&canon(lo), &canon(lk))),
            ("list-items", first_diff(&lo.items, &lk.items)),
            ("list-vertices", first_diff(&lo.vertices, &lk.vertices)),
            ("list-indices", first_diff(&lo.indices, &lk.indices)),
            ("list-instances", first_diff(&lo.instances, &lk.instances)),
            (
                "list-screen-ops",
                first_diff(
                    &[format!("{:?}", lo.screen_ops)],
                    &[format!("{:?}", lk.screen_ops)],
                ),
            ),
            (
                "list-instanced",
                first_diff(
                    &[format!("{:?}", lo.instanced)],
                    &[format!("{:?}", lk.instanced)],
                ),
            ),
        ] {
            if let Some(d) = d {
                if std::env::var_os("RS_DSD_VERBOSE").is_some() && !bad.iter().any(|b| b.1 == what)
                {
                    eprintln!("seq {seq} {what}: {d}");
                }
                bad.push((seq, what.into()));
            }
        }
        if o.gpu.textures != k.gpu.textures {
            bad.push((seq, "textures".into()));
        }
        k.applier.list.consumed();
    }
    let mut failed = false;
    for path in &args.positional {
        let run = || -> Result<(usize, usize, usize, Vec<(i64, String)>), wire::Error> {
            let data =
                std::fs::read(path).map_err(|e| wire::Error::new("io", format!("{path}: {e}")))?;
            let version = wire::version_of_magic(&data)
                .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
            let spans = wire::split_records(&data, version)?;
            let side = || -> Result<Side, wire::Error> {
                let mut opts = Options::new(version);
                opts.digest = DigestPolicy::Never;
                let v = Validator::new(spans[0].bytes(&data), spans[0].offset, opts)?;
                let s = v.session();
                let size = s
                    .viewport
                    .presentation_size
                    .unwrap_or(s.viewport.logical_size);
                let vp = Viewport {
                    width: size[0].max(1) as u32,
                    height: size[1].max(1) as u32,
                    clear: s.clear_color,
                    global_xform: geom::IDENTITY,
                    cull_mask: s.viewport.canvas_cull_mask as u32,
                    format: gsw_canvas_draw_list::Format::Rgb10A2,
                };
                Ok(Side {
                    v,
                    payloads: PayloadStore::default(),
                    applier: Applier::new(vp),
                    need: Vec::new(),
                    gpu: GpuMirror::default(),
                })
            };
            let mut o = side()?;
            let mut k = side()?;
            let fetch = |hash: &render_stream_core::state::Hash| -> Result<Vec<u8>, wire::Error> {
                let dir = store
                    .as_ref()
                    .ok_or_else(|| wire::Error::new("resource-unavailable", "no --store"))?;
                ["grt", "grm", "grp"]
                    .iter()
                    .find_map(|ext| {
                        std::fs::read(dir.join("sha256").join(format!("{}.{ext}", hash.to_hex())))
                            .ok()
                    })
                    .ok_or_else(|| wire::Error::new("resource-unavailable", hash.to_hex()))
            };
            // xorshift64: the run length before each draw of the skipping side.
            let mut rng = 0x9e37_79b9_7f4a_7c15u64;
            let next_run = |rng: &mut u64| {
                *rng ^= *rng << 13;
                *rng ^= *rng >> 7;
                *rng ^= *rng << 17;
                1 + *rng % every
            };
            let mut run_left = next_run(&mut rng);
            let (mut n, mut draws, mut multi) = (0usize, 0usize, 0usize);
            let mut since_draw = 0usize;
            let mut programs = 1u32;
            let mut bad: Vec<(i64, String)> = Vec::new();
            for span in &spans[1..] {
                let rec = span.bytes(&data);
                let (ao, ak) = (o.v.accept(rec, span.offset), k.v.accept(rec, span.offset));
                let (ao, ak) = match (ao, ak) {
                    (Ok(a), Ok(b)) => (a, b),
                    (Err(a), Err(b)) if a.code == b.code => break,
                    _ => {
                        bad.push((o.v.state().seq, "refusal".into()));
                        break;
                    }
                };
                let seq = o.v.state().seq;
                if ao != ak {
                    bad.push((seq, "accepted".into()));
                    continue;
                }
                match ao {
                    Accepted::Resource { hash } => {
                        for s in [&mut o, &mut k] {
                            if let Some(b) = s.v.inline_payload(&hash) {
                                s.payloads.provide(b, &hash, version, true)?;
                            }
                        }
                    }
                    Accepted::End
                    | Accepted::Tween
                    | Accepted::Flipbook
                    | Accepted::ItemMeta
                    | Accepted::ResourceHint { .. }
                    | Accepted::ResourceUnhint { .. }
            | Accepted::LoadingPreview { .. } => {}
                    Accepted::Transaction => {
                        n += 1;
                        for s in [&mut o, &mut k] {
                            s.payloads.accept_transaction(&s.v, rec)?;
                            s.applier.prepare(s.v.state(), s.v.delta());
                        }
                        for (sid, hash, _) in o.applier.pending_shaders(o.v.state()) {
                            let info = synthetic_program(
                                o.v.state(),
                                sid,
                                &hash,
                                programs,
                                o.payloads.shaders.get(&hash).map(String::as_str).unwrap_or(""),
                            );
                            programs += 1;
                            o.applier
                                .set_program(hash, ProgramEntry::Ready(info.clone()));
                            k.applier.set_program(hash, ProgramEntry::Ready(info));
                        }
                        for s in [&mut o, &mut k] {
                            s.applier
                                .needed(s.v.state(), s.v.delta(), &s.payloads, &mut s.need);
                            for hash in s.need.clone() {
                                let b = fetch(&hash)?;
                                s.payloads.provide(&b, &hash, version, true)?;
                            }
                        }
                        o.applier.apply(o.v.state(), o.v.delta(), &o.payloads);
                        k.applier.apply(k.v.state(), k.v.delta(), &k.payloads);
                        // The oracle draws every apply.
                        o.gpu
                            .execute(&o.applier.list)
                            .map_err(|e| wire::Error::new("oracle", e))?;
                        o.applier.list.consumed();
                        since_draw += 1;
                        run_left -= 1;
                        if run_left > 0 {
                            if drop_pending {
                                let l = &mut k.applier.list;
                                l.dirty.clear();
                                l.texture_ops.clear();
                                l.texture_bytes.clear();
                                l.texture_shared.clear();
                            }
                            continue;
                        }
                        run_left = next_run(&mut rng);
                        draws += 1;
                        multi += usize::from(since_draw > 1);
                        since_draw = 0;
                        draw_k(&o, &mut k, seq, &mut bad);
                    }
                }
            }
            if since_draw > 0 {
                draws += 1;
                multi += usize::from(since_draw > 1);
                let seq = o.v.state().seq;
                draw_k(&o, &mut k, seq, &mut bad);
            }
            Ok((n, draws, multi, bad))
        };
        match run() {
            Ok((n, draws, multi, bad)) => {
                let seqs: std::collections::BTreeSet<i64> = bad.iter().map(|b| b.0).collect();
                let mut kinds: Vec<&str> = bad.iter().map(|b| b.1.as_str()).collect();
                kinds.sort_unstable();
                kinds.dedup();
                println!(
                    "{path}: {n} transactions, {draws} draws ({multi} after several applies, runs of 1..={every}); {} mismatching{}",
                    seqs.len(),
                    if bad.is_empty() {
                        String::new()
                    } else {
                        format!(
                            " (kinds {kinds:?}; seqs {:?})",
                            seqs.iter().take(20).collect::<Vec<_>>()
                        )
                    }
                );
                failed |= !bad.is_empty();
            }
            Err(e) => {
                println!("{path}: error {e}");
                failed = true;
            }
        }
    }
    if failed {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

/// `motion <recording> [--store <dir>] [--why]`: replays a recording through the motion measure
/// as the GSW page does with `set_motion(true)` (the validator's facts at commit, then
/// `motion::ingested` over the dynamic bodies, multimesh buffers and static geometry the payload
/// store took in), one JSON line per transaction: seq, frame, change bits, the scene's largest
/// displacement and colour step, and the animation content's. Static mesh payloads come from the
/// recording's inline records or the capture's `--store`. `--why` adds the resource entries that
/// changed and how, for a scene whose transactions keep waking the frame cap.
fn cmd_motion(args: &Args) -> ExitCode {
    use render_stream_core::apply::geom;
    use render_stream_core::apply::payloads::PayloadStore;
    use render_stream_core::motion::{self, MotionParams};
    use render_stream_core::state::ResolvedState;
    let Some(path) = args.positional.first() else {
        return usage();
    };
    let why = args.get("why").is_some();
    let store = args.get("store").map(PathBuf::from);
    let data = match std::fs::read(path) {
        Ok(d) => d,
        Err(e) => {
            eprintln!("rs-core-check motion: {path}: {e}");
            return ExitCode::FAILURE;
        }
    };
    let num = |x: f32| if x.is_finite() { json!(x) } else { json!("inf") };
    let run = || -> Result<(), wire::Error> {
        let version = wire::version_of_magic(&data)
            .ok_or_else(|| wire::Error::new("bad-magic", "not a render-stream recording"))?;
        let spans = wire::split_records(&data, version)?;
        let mut opts = Options::new(version);
        opts.digest = DigestPolicy::Never;
        let mut v = Validator::new(spans[0].bytes(&data), spans[0].offset, opts)?;
        let s = v.session();
        // The GSW page's presentation when its window is the declared one (lib.rs `start`).
        let size = s.viewport.presentation_size.unwrap_or(s.viewport.logical_size);
        let global = if size == s.viewport.logical_size {
            geom::IDENTITY
        } else {
            s.host_final_xform
        };
        let p = MotionParams {
            global,
            size: [size[0] as f32, size[1] as f32],
        };
        v.set_motion(Some(p));
        let mut payloads = PayloadStore::default();
        payloads.dynamic.measure = true;
        payloads.multimeshes.measure = true;
        let mut prev: Option<ResolvedState> = None;
        let out = std::io::stdout();
        let mut w = out.lock();
        for span in &spans[1..] {
            let rec = span.bytes(&data);
            match v.accept(rec, span.offset)? {
                Accepted::Transaction => {}
                Accepted::Resource { hash } => {
                    if let Some(b) = v.inline_payload(&hash) {
                        payloads.provide(b, &hash, version, false)?;
                    }
                    continue;
                }
                _ => continue,
            }
            payloads.accept_transaction(&v, rec)?;
            let st = v.state();
            // The static geometry the measure reads: what a multimesh draws, and the payloads a
            // static mesh swapped, unless already held.
            let mut want: Vec<render_stream_core::state::Hash> = Vec::new();
            for (mm, _) in &payloads.multimeshes.moved {
                let mesh = st.multimeshes.get(mm).and_then(|e| e.mesh);
                if let Some(me) = mesh.and_then(|m| st.meshes.get(&m)) {
                    want.extend(me.surfaces.iter().filter_map(|s| s.hash));
                }
            }
            for (mesh, olds, _) in v.motion_geometry() {
                want.extend(olds);
                if let Some(me) = st.meshes.get(mesh) {
                    want.extend(me.surfaces.iter().filter_map(|s| s.hash));
                }
            }
            for h in want {
                if payloads.meshes.contains_key(&h) {
                    continue;
                }
                let file = |d: &PathBuf| d.join("sha256").join(format!("{}.grm", h.to_hex()));
                if let Some(b) = store.as_ref().and_then(|d| std::fs::read(file(d)).ok()) {
                    payloads.provide(&b, &h, version, true)?;
                }
            }
            let mut m = *v.motion().expect("measuring");
            motion::ingested(&mut m, &p, &v, &payloads);
            let mut row = json!({
                "seq": st.seq,
                "frame": st.frame,
                "changes": m.changes,
                "max_px": num(m.max_px),
                "color": m.color_step,
                "anim_px": num(m.anim_px),
                "anim_color": m.anim_color,
            });
            if why {
                if let Some(o) = &prev {
                    row["why"] = motion_why(o, st);
                }
                prev = Some(st.clone());
            }
            let _ = writeln!(w, "{row}");
        }
        Ok(())
    };
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("rs-core-check motion: {e}");
            ExitCode::FAILURE
        }
    }
}

/// `motion --why`: the resource entries that differ between two states (added, removed, or the
/// fields that changed).
fn motion_why(
    o: &render_stream_core::state::ResolvedState,
    n: &render_stream_core::state::ResolvedState,
) -> J {
    use render_stream_core::state::{Material, Mesh, Multimesh, Particles, Shader, Texture};
    let mut out = serde_json::Map::new();
    macro_rules! table {
        ($name:literal, $f:ident, $diff:expr) => {{
            let mut v = Vec::new();
            for (id, e) in n.$f.iter() {
                match o.$f.get(id) {
                    None => v.push(json!({"id": id, "added": true})),
                    Some(p) if p != e => v.push(json!({"id": id, "changed": $diff(p, e)})),
                    _ => {}
                }
            }
            for (id, _) in o.$f.iter() {
                if !n.$f.contains_key(id) {
                    v.push(json!({"id": id, "removed": true}));
                }
            }
            if !v.is_empty() {
                out.insert($name.into(), J::Array(v));
            }
        }};
    }
    // Every field but the version, as Debug text, where it differs.
    fn fields<T: std::fmt::Debug>(a: &T, b: &T) -> J {
        let (a, b) = (format!("{a:?}"), format!("{b:?}"));
        let strip = |s: &str| -> String {
            s.split(", ").filter(|f| !f.starts_with("version: ")).collect::<Vec<_>>().join(", ")
        };
        if strip(&a) == strip(&b) {
            json!("version")
        } else {
            json!({"old": a, "new": b})
        }
    }
    table!("textures", textures, fields::<Texture>);
    table!("meshes", meshes, fields::<Mesh>);
    table!("shaders", shaders, fields::<Shader>);
    table!("materials", materials, fields::<Material>);
    table!("multimeshes", multimeshes, |a: &Multimesh, b: &Multimesh| {
        if a.buffer_sha256 != b.buffer_sha256
            && (Multimesh { version: a.version, buffer_sha256: a.buffer_sha256, ..b.clone() }) == *a
        {
            json!("buffer")
        } else {
            fields(a, b)
        }
    });
    table!("particles", particles, fields::<Particles>);
    if o.default_texture_filter != n.default_texture_filter
        || o.default_texture_repeat != n.default_texture_repeat
    {
        out.insert("defaults".into(), json!(true));
    }
    J::Object(out)
}
