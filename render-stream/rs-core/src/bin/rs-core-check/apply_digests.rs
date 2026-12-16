//! Whole executor output, before consumption, at a selectable apply cadence.
//! `--group-merge undo` restores only the group permutation before hashing, so its output can be
//! compared with `--group-merge off` to detect changes beyond reordered copies, children and indices.
//! `--group-merge verify` also checks every merge against its exact pre-merge input, including all
//! list fields and the next apply's restored table. Independent processes replaying the same
//! recording at the same cadence must produce identical digests, including binding slots and
//! dirty-range order. The merge check also compares variants within each apply.

use super::{fill_cmd, list_digest, static_roots, usage, Args};
use gsw_canvas_draw_list::cover::tiles::{HOLD_ATTRIBUTE_REASONS, HOLD_FAILURE_REASONS};
use render_stream_core::apply::{
    geom, overrides::Refresh, payloads::PayloadStore, retention::Retention, Applier, Viewport,
};
use render_stream_core::validate::{Accepted, DigestPolicy, Options, Validator};
use render_stream_core::wire::{self, Error};
use std::io::Write;
use std::path::Path;
use std::process::ExitCode;

// The list's Debug digest includes ALL buffers, dirty ranges, bindings, upload bytes, screen
// operations, instances and depth tables. Also retain the pre-cover draws and cover decisions.
// Surface pass order, clears and frees are executor inputs too. No timings enter this digest.
fn output_digest(a: &Applier, undo_merge: bool) -> String {
    output_digest_mode(a, undo_merge, false, false)
}

fn output_digest_mode(a: &Applier, undo_merge: bool, legacy_groups: bool, loose: bool) -> String {
    use sha2::{Digest, Sha256};
    fn add(h: &mut Sha256, a: &Applier, undo_merge: bool, legacy_groups: bool, loose: bool) {
        let plain = undo_merge.then(|| a.unmerged_list());
        let list = plain.as_ref().unwrap_or(&a.list);
        let mut reduced;
        let list = if loose {
            reduced = list.clone();
            reduced.depth_tiles.clear();
            reduced.depth_draws.clear();
            reduced.dirty.draws = false;
            &reduced
        } else {
            list
        };
        if legacy_groups {
            // Compatibility oracle for output predating the optional group-cell field.
            let mut text = format!("{list:?}");
            let at = text.rfind(", group_cells: ").expect("last DrawList field");
            text.truncate(at);
            text.push_str(" }");
            h.update(Sha256::digest(text.as_bytes()));
        } else {
            h.update(list_digest(list).0);
        }
        let assembled = if undo_merge && a.assembled_draws() == a.list.draws {
            &list.draws
        } else {
            a.assembled_draws()
        };
        h.update(format!("{assembled:?}"));
        let s = &a.stats;
        if loose {
            h.update(format!("{} {} {} {}", s.covers, s.covered_draws, s.covered_ops, s.noop_draws));
        } else {
        h.update(format!(
            "{} {} {} {} {} {} {}",
            s.covers,
            s.covered_draws,
            s.covered_ops,
            s.noop_draws,
            s.tile_covers,
            s.tile_tested,
            s.tile_hidden_px
        ));
        }
    }
    let mut h = Sha256::new();
    if let Some(set) = &a.surfaces {
        h.update(format!("freed {:?}", set.freed()));
        for (list, clear) in set.passes() {
            h.update(format!("pass {} {clear}", list.target.surface));
            if let Some(pass) = set.applier(list.target.surface) {
                add(&mut h, pass, undo_merge, legacy_groups, loose);
            } else {
                // Static side lists share root bindings and rows, and have no separate applier.
                // Hash their complete executor input, including their independent cover output.
                h.update(list_digest(list).0);
            }
        }
    }
    h.update(b"root");
    add(&mut h, a, undo_merge, legacy_groups, loose);
    render_stream_core::wire::hex(&h.finalize())
}

#[derive(Clone, Copy, Default)]
struct ReplayOptions<'a> {
    static_roots: &'a [u32],
    deferred_cover: bool,
    conservative_programs: bool,
    settle_skips_refresh: bool,
    overrides: bool,
    digest: &'a str,
    recheck_every: usize,
    /// `--missing skip`: a payload absent from the store stays unprovided (as a client whose fetch
    /// missed) instead of failing the replay. Both sides of a digest comparison must use the same mode.
    missing_skip: bool,
    tiles_off: bool,
    tile_memo_stats: bool,
    tiles_schedule: usize,
    ablate: &'a str,
    #[cfg(test)]
    ablate_schedule: &'a [(usize, &'a str)],
    compare_spec: &'a str,
    time_hz: Option<u16>,
}

/// Select game-visible drawn items so neither cover nor a previous override changes the driver.
fn synthetic_overrides(a: &mut Applier, state: &render_stream_core::state::ResolvedState, applies: usize) -> Result<(), Error> {
    let mut ids: Vec<_> = a.lowered_items().into_iter()
        .filter(|(id, lowered)| id % 17 == 0 && !lowered.draws.is_empty()
            && a.query_item(state, *id).is_some_and(|q| q.visible))
        .map(|(id, _)| id).collect();
    ids.sort_unstable();
    ids.dedup();
    ids.truncate(32);
    let mut vals = Vec::with_capacity(ids.len() * render_stream_core::apply::overrides::OVERRIDE_FLOATS);
    for (i, &id) in ids.iter().enumerate() {
        let d = ((state.seq * 7 + id as i64).rem_euclid(9) - 4) as f32;
        let alpha = if applies % 2 == 0 { 1.0 } else { 0.5 };
        let visible = if i == 0 && (applies / 50) % 2 != 0 { 0.0 } else { 1.0 };
        vals.extend_from_slice(&[1.0, 0.0, 0.0, 1.0, d, d, 1.0, 1.0, 1.0, alpha, visible, 0.0, 0.0, 0.0, 0.0, 0.0]);
    }
    a.set_overrides(&ids, &vals).map_err(|e| Error::new("override-table", e))
}

fn replay(
    data: &[u8],
    every: usize,
    synthetic: bool,
    group_scissor: bool,
    group_merge: &str,
    legacy_groups: bool,
    options: ReplayOptions<'_>,
    read: &mut dyn FnMut(&render_stream_core::state::Hash) -> Option<Vec<u8>>,
) -> Result<Vec<(i64, Option<String>)>, Error> {
    let version = wire::version_of_magic(data)
        .ok_or_else(|| Error::new("bad-magic", "not a render-stream recording"))?;
    let spans = wire::split_records(data, version)?;
    let mut opts = Options::new(version);
    opts.digest = DigestPolicy::Deferred;
    let mut v = Validator::new(spans[0].bytes(data), spans[0].offset, opts)?;
    let s = v.session();
    let vp = &s.viewport;
    let size = vp.presentation_size.unwrap_or(vp.logical_size);
    let mut a = Applier::new(Viewport {
        width: size[0].max(1) as u32,
        height: size[1].max(1) as u32,
        clear: s.clear_color,
        global_xform: if vp.stretch.mode == "canvas_items" && size != vp.logical_size {
            s.host_final_xform
        } else {
            geom::IDENTITY
        },
        cull_mask: vp.canvas_cull_mask as u32,
        format: gsw_canvas_draw_list::Format::Rgb10A2,
    });
    static_roots::register(&mut a, options.static_roots)?;
    if let Some(hz) = options.time_hz {
        a.policy.shader_time = render_stream_core::apply::ShaderTime::Quantised { hz };
    }
    a.set_deferred_cover(options.deferred_cover);
    let mut tiles_on = !options.tiles_off;
    a.set_cover_tiles(tiles_on);
    if options.tile_memo_stats {
        a.diagnose_cover_tile_attributes();
    }
    a.ov_sabotage.settle_skips_refresh = options.settle_skips_refresh;
    a.set_group_scissor(group_scissor);
    a.set_group_merge(group_merge != "off");
    a.set_group_sink(group_merge != "sink-off");
    a.set_group_merge_check(group_merge == "verify");
    let mut payloads = PayloadStore::default();
    let mut retention = Retention::default();
    let mut need = Vec::new();
    let mut missing = std::collections::HashSet::new();
    let mut rows = Vec::new();
    let mut programs = 1;
    let mut held = None;
    let mut applies = 0usize;
    let mut texture_uploads = 0u64;
    let mut ablation = if options.ablate.is_empty() {
        None
    } else {
        Some(render_stream_core::apply::ablation::Ablation::parse(options.ablate)
            .map_err(|e| Error::new("ablate", e))?)
    };
    let comparison = if options.compare_spec.is_empty() { None } else {
        Some(render_stream_core::apply::ablation::Ablation::parse(options.compare_spec)
            .map_err(|e| Error::new("ablate", e))?)
    };
    let mut comparison_cache = comparison.clone().unwrap_or_default();
    let mut comparison_mismatches = vec![0u64; comparison.as_ref().map_or(0, |s| s.actions.len())];
    let mut comparison_seqs = vec![0u64; comparison_mismatches.len()];
    let mut geometry_mismatches = 0u64;
    let mut refreshes = [0usize; 4];
    let mut early_settles = 0usize;
    let (mut tile_runs, mut tile_owners, mut tile_replaced, mut tile_fresh, mut tile_kept) =
        (0u64, 0u64, 0u64, 0u64, 0u64);
    let mut tile_tested = 0u64;
    let mut tile_hidden_px = 0u64;
    let mut tile_hold_failures = [0u64; HOLD_FAILURE_REASONS.len()];
    let mut tile_attribute_failures = [0u64; HOLD_ATTRIBUTE_REASONS.len()];
    let mut apply = |a: &mut Applier,
                     v: &Validator,
                     payloads: &mut PayloadStore,
                     retention: &mut Retention,
                     delta: &render_stream_core::state::TxDelta|
     -> Result<String, Error> {
        #[cfg(test)]
        for &(after, selector) in options.ablate_schedule {
            if applies == after {
                render_stream_core::apply::ablation::set_ablate(&mut ablation, selector)
                    .map_err(|e| Error::new("ablate", e))?;
            }
        }
        if synthetic {
            if options.conservative_programs {
                fill_cmd::register_census_programs(a, v.state(), payloads, &mut programs, None)?;
            } else {
                fill_cmd::register_synthetic_programs(a, v.state(), payloads, &mut programs, None)?;
            }
        }
        // The first N applies use the initial setting; the next apply sees the first flip.
        if options.tiles_schedule > 0 && applies > 0 && applies % options.tiles_schedule == 0 {
            tiles_on = !tiles_on;
            a.set_cover_tiles(tiles_on);
        }
        if let Some(selector) = &comparison {
            let fresh = render_stream_core::apply::ablation::classify_fresh(v.state(), payloads, a);
            let cached = comparison_cache.classify_cached(v.state(), delta, payloads, a);
            if cached.draws.iter().any(|(id, n)| fresh.draws.get(id) != Some(n))
                || cached.rects.iter().any(|(id, r)| fresh.rects.get(id) != Some(r)) { geometry_mismatches += 1; }
            for (i, (fresh_ids, cached_ids)) in selector.matched(&fresh).iter().zip(selector.matched(cached)).enumerate() {
                if fresh_ids != &cached_ids {
                    comparison_seqs[i] += 1;
                    let fresh: std::collections::BTreeSet<_> = fresh_ids.iter().collect();
                    let cached: std::collections::BTreeSet<_> = cached_ids.iter().collect();
                    comparison_mismatches[i] += fresh.symmetric_difference(&cached).count() as u64;
                    if comparison_seqs[i] <= 3 {
                        eprintln!("ablate-compare mismatch: seq={} class={} fresh={fresh_ids:?} cached={cached_ids:?}", v.state().seq, selector.actions[i].class);
                    }
                }
            }
        }
        if let Some(selector) = ablation.as_mut() {
            render_stream_core::apply::ablation::apply_web(selector, v.state(), delta, payloads, a);
        } else {
            a.apply(v.state(), delta, payloads);
        }
        texture_uploads += u64::from(a.stats.texture_uploads);
        if options.time_hz.is_some() {
            eprintln!("shader_time seq={} seconds={:.9}", v.state().seq, a.list.shader_time);
        }
        applies += 1;
        early_settles += usize::from(options.deferred_cover && !a.cover_due());
        if options.overrides {
            synthetic_overrides(a, v.state(), applies)?;
            let r = a.refresh_overrides(v.state(), payloads);
            refreshes[match r { Refresh::Clean => 0, Refresh::Moved => 1, Refresh::Walked => 2, Refresh::Deferred => 3 }] += 1;
        }
        a.settle_cover();
        if options.tile_memo_stats {
            tile_runs += u64::from(a.stats.tile_runs);
            tile_owners += u64::from(a.stats.tile_considered);
            tile_replaced += u64::from(a.stats.tile_replaced);
            tile_fresh += u64::from(a.stats.tile_fresh);
            tile_kept += u64::from(a.stats.tile_kept);
            tile_tested += u64::from(a.stats.tile_tested);
            tile_hidden_px += u64::from(a.stats.tile_hidden_px);
            for (total, n) in tile_hold_failures.iter_mut().zip(a.stats.tile_hold_failures) {
                *total += u64::from(n);
            }
            for (total, n) in tile_attribute_failures
                .iter_mut()
                .zip(a.stats.tile_attribute_failures)
            {
                *total += u64::from(n);
            }
        }
        if options.recheck_every > 0 && applies % options.recheck_every == 0 && !a.cover_recheck() {
            return Err(Error::new("cover-recheck", format!("mismatch at seq {} (apply {applies})", v.state().seq)));
        }
        let digest = if options.digest == "off" {
            String::new()
        } else {
            output_digest_mode(a, matches!(group_merge, "undo" | "verify"), legacy_groups, options.digest == "loose")
        };
        retention.sweep(v, payloads, || a.referenced_payload_hashes());
        a.list.consumed();
        if let Some(set) = a.surfaces.as_mut() {
            set.consumed();
        }
        Ok(digest)
    };
    for span in &spans[1..] {
        let rec = span.bytes(data);
        match v.accept(rec, span.offset)? {
            Accepted::Resource { hash } => {
                if let Some(b) = v.inline_payload(&hash) {
                    payloads.provide(b, &hash, version, false)?;
                }
            }
            Accepted::Transaction => {
                payloads.accept_transaction(&v, rec)?;
                retention.note(&v);
                retention.sweep(&v, &mut payloads, || a.referenced_payload_hashes());
                a.prepare(v.state(), v.delta());
                a.needed(v.state(), v.delta(), &payloads, &mut need);
                for hash in &need {
                    let Some(bytes) = read(hash) else {
                        if options.missing_skip {
                            if missing.insert(*hash) {
                                eprintln!("missing payload skipped: {}", hash.to_hex());
                            }
                            continue;
                        }
                        return Err(Error::new("resource-unavailable", hash.to_hex()));
                    };
                    payloads.provide(&bytes, hash, version, true)?;
                }
                held = if (rows.len() + 1) % every != 0 {
                    Some(v.delta().clone())
                } else {
                    None
                };
                let digest = if held.is_some() {
                    None
                } else {
                    Some(apply(&mut a, &v, &mut payloads, &mut retention, v.delta())?)
                };
                rows.push((v.state().seq, digest));
            }
            _ => {}
        }
    }
    if let Some(delta) = held {
        rows.last_mut().expect("held transaction").1 =
            Some(apply(&mut a, &v, &mut payloads, &mut retention, &delta)?);
    }
    if let Some(selector) = comparison {
        let counts = comparison_cache.cache_counts();
        let classes: Vec<_> = selector.actions.iter().enumerate().map(|(i, action)| serde_json::json!({
            "action": format!("{}:{}", if action.plain { "plain" } else { "drop" }, action.class),
            "mismatches": comparison_mismatches[i], "mismatched_seqs": comparison_seqs[i]
        })).collect();
        println!("{}", serde_json::json!({"transactions": applies, "classes": classes,
            "geometry_mismatched_seqs": geometry_mismatches, "classified_items": counts.0,
            "lowered_items": counts.1, "web_refreshes": counts.2}));
        if geometry_mismatches > 0 || comparison_mismatches.iter().any(|&n| n > 0) {
            return Err(Error::new("ablate-compare", "incremental classification differs from fresh"));
        }
    }
    if options.deferred_cover {
        eprintln!("cover: early_settles={early_settles} applies={applies}");
    }
    if options.overrides {
        eprintln!("overrides: Clean={} Moved={} Walked={} Deferred={}", refreshes[0], refreshes[1], refreshes[2], refreshes[3]);
    }
    eprintln!("apply: applies={applies} texture_uploads={texture_uploads}");
    if options.tile_memo_stats {
        let per_run = |n| (tile_runs != 0).then(|| n as f64 / tile_runs as f64);
        let per_apply = |n| (applies != 0).then(|| n as f64 / applies as f64);
        let failures: serde_json::Map<String, serde_json::Value> = HOLD_FAILURE_REASONS
            .iter()
            .zip(tile_hold_failures)
            .map(|(reason, n)| (reason.to_string(), serde_json::json!(n)))
            .collect();
        let attribute_failures: serde_json::Map<String, serde_json::Value> = HOLD_ATTRIBUTE_REASONS
            .iter()
            .zip(tile_attribute_failures)
            .map(|(reason, n)| (reason.to_string(), serde_json::json!(n)))
            .collect();
        eprintln!(
            "cover tiles: {}",
            serde_json::json!({
                "runs": tile_runs,
                "owners_per_run": per_run(tile_owners),
                "replaced_per_run": per_run(tile_replaced),
                "fresh_per_run": per_run(tile_fresh),
                "kept_per_run": per_run(tile_kept),
                "tile_tested_per_apply": per_apply(tile_tested),
                "tile_hidden_px_per_apply": per_apply(tile_hidden_px),
                "hold_failures": failures,
                "attribute_failures": attribute_failures,
            }),
        );
    }
    if !options.static_roots.is_empty() {
        eprintln!("static_cache: {}", static_roots::report(&a, options.static_roots));
    }
    if let Some(selector) = ablation {
        eprintln!("ablation: {}", selector.json());
    }
    Ok(rows)
}

pub(super) fn cmd_compare(args: &Args) -> ExitCode {
    if args.get("spec").is_none_or(str::is_empty) || args.get("apply-every").is_some_and(|s| s != "1") {
        return usage();
    }
    cmd_impl(args, true)
}

pub(super) fn cmd(args: &Args) -> ExitCode { cmd_impl(args, false) }

fn cmd_impl(args: &Args, compare: bool) -> ExitCode {
    let Some(path) = args.positional.first() else {
        return usage();
    };
    let roots = match static_roots::parse(args) {
        Ok(roots) if !compare || roots.is_empty() => roots,
        Ok(_) => return usage(),
        Err(e) => {
            eprintln!("rs-core-check apply-digests: {e}");
            return ExitCode::FAILURE;
        }
    };
    let every = match args.get("apply-every").unwrap_or("1").parse::<usize>() {
        Ok(n) if n > 0 => n,
        _ => return usage(),
    };
    let group_merge = match args.get("group-merge").unwrap_or("on") {
        mode @ ("on" | "off" | "undo" | "verify" | "sink-off") => mode,
        _ => return usage(),
    };
    let synthetic = match args.get("programs").unwrap_or("synthetic") {
        "synthetic" | "conservative" => true,
        "unregistered" => false,
        _ => return usage(),
    };
    let deferred_cover = match args.get("cover").unwrap_or("eager") {
        "eager" => false,
        "deferred" => true,
        _ => return usage(),
    };
    let settle_skips_refresh = match args.get("sabotage") {
        None => false,
        Some("settle_skips_refresh") => true,
        _ => return usage(),
    };
    let overrides = match args.get("overrides").unwrap_or("off") {
        "off" => false,
        "synthetic" => true,
        _ => return usage(),
    };
    let digest = match if compare { "off" } else { args.get("digest").unwrap_or("full") } {
        mode @ ("full" | "loose" | "off") => mode,
        _ => return usage(),
    };
    let recheck_every = match args.get("recheck-every").unwrap_or("0").parse::<usize>() {
        Ok(n) => n,
        _ => return usage(),
    };
    let missing_skip = match args.get("missing").unwrap_or("fail") {
        "fail" => false,
        "skip" => true,
        _ => return usage(),
    };
    let tiles_off = match args.get("tiles").unwrap_or("on") {
        "on" => false,
        "off" => true,
        _ => return usage(),
    };
    let tiles_schedule = match args.get("tiles-schedule").unwrap_or("0").parse::<usize>() {
        Ok(n) => n,
        _ => return usage(),
    };
    let time_hz = match args.get("time-hz") {
        None => None,
        Some(hz) => match hz.parse::<u16>() {
            Ok(hz) => Some(hz),
            Err(_) => return usage(),
        },
    };
    let run = || -> Result<(), Error> {
        let data = std::fs::read(path).map_err(|e| Error::new("io", e.to_string()))?;
        let mut read = |h: &render_stream_core::state::Hash| {
            let dir = Path::new(args.get("store")?).join("sha256");
            ["grt", "grm", "grp"]
                .iter()
                .find_map(|ext| std::fs::read(dir.join(format!("{}.{ext}", h.to_hex()))).ok())
        };
        let mut out = std::io::BufWriter::new(std::io::stdout().lock());
        let rows = replay(
            &data, every, synthetic, args.get("group-scissor") != Some("off"), group_merge, args.get("group-cells") == Some("omit"), ReplayOptions { static_roots: &roots, conservative_programs: args.get("programs") == Some("conservative"), deferred_cover, settle_skips_refresh, overrides, digest, recheck_every, missing_skip, tiles_off, tile_memo_stats: args.get("tile-memo-stats").is_some(), tiles_schedule, time_hz, ablate: args.get("ablate").unwrap_or(""), compare_spec: if compare { args.get("spec").unwrap_or("") } else { "" }, ..ReplayOptions::default() }, &mut read,
        )?;
        if group_merge == "verify" {
            eprintln!(
                "verified {} applies / {} transactions: whole list, permutation, restore",
                rows.iter().filter(|(_, digest)| digest.is_some()).count(), rows.len()
            );
        }
        for (seq, digest) in rows.into_iter().filter(|_| digest != "off") {
            writeln!(out, "{seq} {}", digest.as_deref().unwrap_or("pending"))
                .map_err(|e| Error::new("io", e.to_string()))?;
        }
        out.flush().map_err(|e| Error::new("io", e.to_string()))
    };
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("rs-core-check apply-digests: {e}");
            ExitCode::FAILURE
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn static_root_digests_include_bake_and_steady_frames() {
        let data = include_bytes!("../../../../protocol/golden-24/rate-window2.rs24");
        let run = |roots| {
            replay(
                data,
                1,
                true,
                true,
                "on",
                false,
                ReplayOptions {
                    static_roots: roots,
                    digest: "full",
                    missing_skip: true,
                    ..ReplayOptions::default()
                },
                &mut |_| None,
            )
            .unwrap()
        };
        let plain = run(&[]);
        let cached = run(&[1]);
        assert_eq!(cached.len(), 3);
        assert_ne!(plain, cached);
        assert_eq!(
            cached,
            run(&[1]),
            "bake and reuse must both digest deterministically"
        );
        assert_eq!(plain, run(&[]), "default-off remains unchanged");
        // Applying fewer transactions still registers through the same production path.
        assert!(replay(
            data,
            2,
            true,
            true,
            "on",
            false,
            ReplayOptions {
                static_roots: &[1],
                missing_skip: true,
                ..ReplayOptions::default()
            },
            &mut |_| None
        )
        .unwrap()[1]
            .1
            .is_some());
    }

    #[test]
    fn runtime_ablation_recording_digests() {
        let data = include_bytes!("../../../../protocol/golden-24/draw-full.rs24");
        use sha2::{Digest, Sha256};
        let mut bodies = std::collections::BTreeMap::new();
        for entry in std::fs::read_dir(Path::new(env!("CARGO_MANIFEST_DIR")).join("../protocol/golden-24/sha256")).unwrap() {
            let body = std::fs::read(entry.unwrap().path()).unwrap();
            bodies.insert(render_stream_core::state::Hash(Sha256::digest(&body).into()), body);
        }
        let run = |options: ReplayOptions<'_>| replay(data, 1, true, true, "on", false, options, &mut |h| bodies.get(h).cloned()).unwrap();
        let plain = run(ReplayOptions { missing_skip: true, ..ReplayOptions::default() });
        let empty = run(ReplayOptions { missing_skip: true, ablate_schedule: &[(0, "")], ..ReplayOptions::default() });
        assert_eq!(plain, empty, "unused empty selector changed the plain path");
        for selector in ["drop:text", "drop:alpha0", "plain:shader:*"] {
            let selected = run(ReplayOptions { missing_skip: true, ablate: selector, ..ReplayOptions::default() });
            let swapped = run(ReplayOptions { missing_skip: true, ablate_schedule: &[(1, selector)], ..ReplayOptions::default() });
            assert_eq!(plain[0], swapped[0]);
            if selector != "drop:alpha0" {
                assert_ne!(plain, selected, "fixture must exercise {selector}");
            }
            assert_eq!(selected[1..], swapped[1..], "first apply after enabling {selector}");
            let disabled = run(ReplayOptions { missing_skip: true, ablate_schedule: &[(1, selector), (2, "")], ..ReplayOptions::default() });
            assert_eq!(plain[2..], disabled[2..], "first apply after disabling {selector}");
        }
    }

    #[test]
    fn merged_digest_includes_the_final_short_group() {
        let data = include_bytes!("../../../../protocol/golden-24/rate-window2.rs24");
        let rows = replay(data, 2, true, true, "on", false, ReplayOptions::default(), &mut |_| None).unwrap();
        assert_eq!(rows.len(), 3);
        assert!(rows[0].1.is_none());
        assert!(rows[1].1.is_some());
        assert!(rows[2].1.is_some());
        assert_eq!(rows, replay(data, 2, true, true, "on", false, ReplayOptions::default(), &mut |_| None).unwrap());
    }

    #[test]
    fn loose_digest_omits_only_depth_and_tile_outputs() {
        let mut a = Applier::new(Viewport {
            width: 1, height: 1, clear: [0.0; 4], global_xform: geom::IDENTITY,
            cull_mask: 1, format: gsw_canvas_draw_list::Format::Rgb10A2,
        });
        let loose = output_digest_mode(&a, false, false, true);
        let full = output_digest(&a, false);
        a.list.depth_tiles.push(gsw_canvas_draw_list::DepthTile::default());
        a.list.dirty.draws = !a.list.dirty.draws;
        a.stats.tile_tested += 1;
        assert_eq!(loose, output_digest_mode(&a, false, false, true));
        assert_ne!(full, output_digest(&a, false));
        a.list.instances.push(gsw_canvas_draw_list::Instance::default());
        assert_ne!(loose, output_digest_mode(&a, false, false, true));
    }

    #[test]
    fn digest_covers_executor_and_cover_inputs() {
        let mut a = Applier::new(Viewport {
            width: 1,
            height: 1,
            clear: [0.0; 4],
            global_xform: geom::IDENTITY,
            cull_mask: 1,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        });
        let original = output_digest(&a, false);
        a.list
            .depth_tiles
            .push(gsw_canvas_draw_list::DepthTile::default());
        assert_ne!(original, output_digest(&a, false));
        a.list.depth_tiles.clear();
        a.list.group_cells.push(gsw_canvas_draw_list::GroupCells::default());
        assert_ne!(original, output_digest(&a, false));
        a.list.group_cells.clear();
        a.stats.covered_draws += 1;
        assert_ne!(original, output_digest(&a, false));
        a.stats.covered_draws = 0;
        a.list
            .instances
            .push(gsw_canvas_draw_list::Instance::default());
        assert_ne!(original, output_digest(&a, false));
    }
}
