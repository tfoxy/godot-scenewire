import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { createRequire } from "node:module";
import { join, resolve } from "node:path";

const out = resolve(process.argv[2]);
const glue = readFileSync(join(out, "tween_tests.js"), "utf8");
// The libtest entry point cannot report through WASM stdio, so a failure there names no test. This
// named run initializes bindgen's externrefs and invokes the exported Rust assertions individually
// for reporting; test-tweens.sh also runs the libtest entry point for completeness.
const start = "wasm.__wbindgen_start();";
assert.equal(glue.split(start).length, 2, "expected one bindgen startup call");
const callable = glue.replace(
  start,
  '__wbg_get_imports()["./tween_tests_bg.js"].__wbindgen_init_externref_table();',
);
const path = join(out, "tween_tests.cjs");
writeFileSync(path, callable);
const require = createRequire(import.meta.url);
const tests = require(path);
const names = [
  "regression_canvas2d_a_refetched_body_is_released_after_its_levels_upload",
  "regression_canvas2d_a_transcoded_texture_keeps_the_levels_the_worker_sent",
  "regression_canvas2d_an_inline_body_keeps_its_levels_in_memory",
  "regression_canvas2d_the_reported_memory_counts_the_levels_in_memory_and_on_the_gpu",
  "regression_a_resync_keeps_the_smallest_texture_limit",
  "regression_ablation_clip_override_walk",
  "regression_ablation_clip_tween_walk",
  "regression_ablation_options_and_shared_matches",
  "regression_ablation_plain_override_walk",
  "regression_ablation_plain_tween_walk",
  "regression_ablation_surface_reapply",
  "regression_ablation_surface_revisit",
  "regression_backing_clip_outsets_and_tree_picks_use_presentation_pixels",
  "regression_backing_movement_rows_and_queries_survive_resize",
  "regression_movement_deferred_payload_bounds_survive_revisit",
  "regression_backing_picks_and_queries_stay_in_presentation_pixels",
  "regression_backing_scale_validation_and_default_identity",
  "regression_ff_preserves_no_execute_sabotage",
  "regression_flipbook_payload_redraw_requires_a_selected_or_captured_texture",
  "regression_flipbook_samples_only_the_applied_picture_and_honors_cancel",
  "regression_flipbook_ungranted_picture_never_schedules_a_tick",
  "regression_frozen_tween_survives_supersession_rebuild",
  "regression_loading_preview_after_predict_failure",
  "regression_loading_preview_after_transport_skip",
  "regression_loading_previews_survive_rebuild_and_prune",
  "regression_material_decode_tick_diagnostics_and_resync",
  "regression_material_rebuild_and_completion",
  "regression_matrix_diagnostic_options",
  "regression_opacity_maps_fetch_kind_is_opt_in",
  "regression_opacity_maps_staging_and_streams_obey_switch",
  "regression_opacity_maps_toggle_does_not_fetch_carried_body",
  "regression_parameters_only",
  "regression_policy_json",
  "regression_policy_options",
  "regression_policy_shims_and_atomic_setter",
  "regression_prefix_memo_payload_repeats",
  "regression_prefix_memo_prefix_only_and_verified",
  "regression_prefix_memo_record_digests",
  "regression_release_changed_revision_eviction_disabled_and_sabotage_discard_pending",
  "regression_release_completed_or_absent_opacity_releases_immediately",
  "regression_release_hash_that_becomes_surface_resident_keeps_pixels",
  "regression_release_hint_metadata_does_not_hold_base_or_selected_variant",
  "regression_release_restore_mid_drain_requeues_same_paint",
  "regression_release_restore_transcode_applied_before_loss",
  "regression_release_restore_transcode_arrived_before_accept",
  "regression_release_restore_transcode_if_the_pending_upload_is_superseded",
  "regression_release_restore_transcode_needed_by_prepared_flipbook",
  "regression_release_rgba_transcode_drains_after_the_prepared_upload",
  "regression_release_uploaded_new_revision_replaces_stale_cursor",
  "regression_release_uploaded_pixels_wait_for_slices_and_queue_deduplicates",
  "regression_restore_limit_synchronizes_backing_and_presentation",
  "regression_scale_change_after_restore_respects_device_limit",
  "regression_reconnect_uses_requested_backing_scale",
  "regression_resync_delivers_frees",
  "regression_resync_full_keeps_new_begin_and_drops_old_playback",
  "regression_resync_recaptures_frozen_tween_from_host",
  "regression_resync_rejects_accumulating_surfaces",
  "regression_resync_rejects_retained_snapshots",
  "regression_resync_surface_dependency_order",
  "regression_live_options_keep_tweens",
  "regression_window_one_rebuild_keeps_playback_and_folded_begins",
  "loading_preview_options_test",
  "protocol20_options_session_and_apply",
  "protocol21_preview_grant_checks_run_before_gl",
  "protocol21_preview_request_requires_grant_and_retains_record",
  "cover_tiles_option_defaults_on_and_either_disable_wins",
  "background_structure_and_override_lifecycle",
  "sc2_cached_prefix_two_frames",
  "sc2_copy_is_batch_boundary",
  "sc2_invalidation_triggers_and_release",
  "canvas2d_grant_needs_the_offer_on_a_live_session",
  "canvas2d_goldens_pass_the_browser_core",
  "a_grant_change_drops_links_in_progress",
  "omissions_once_per_light_across_passes",
  "lit_refusals_name_the_variant_and_keep_the_ordinary_program",
];
if (process.env.GSW_WORLD3D)
  names.push(
    "world3d_credit_limit_and_applied_world",
    "world3d_a_texture_lost_with_the_context_returns_to_hud_and_world",
  );
assert.deepEqual(
  Object.keys(tests)
    .filter((name) => name.startsWith("regression_"))
    .sort(),
  names.filter((name) => name.startsWith("regression_")).sort(),
  "update the expected regression exports when adding or removing a test",
);
for (const name of names) assert.equal(typeof tests[name], "function", name);
const selected = process.argv.slice(3);
for (const name of selected)
  assert.ok(names.includes(name), `unknown test ${name}`);
const browserOnly = new Map([
  [
    "regression_resync_delivers_frees",
    "requires a real canvas and GL executor",
  ],
]);
let passed = 0;
let failed = 0;
let skipped = 0;
for (const name of selected.length === 0 ? names : selected) {
  const reason = browserOnly.get(name);
  if (reason) {
    skipped++;
    console.log(`SKIP ${name}: ${reason}`);
    continue;
  }
  try {
    // A WASM panic aborts its instance; isolate each regression for useful failures.
    delete require.cache[path];
    require(path)[name]();
    passed++;
    console.log(`PASS ${name}`);
  } catch (error) {
    failed++;
    console.error(`FAIL ${name}: ${error}`);
  }
}
console.log(JSON.stringify({ passed, failed, skipped }));
process.exitCode = failed ? 1 : 0;
