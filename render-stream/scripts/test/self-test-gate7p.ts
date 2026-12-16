#!/usr/bin/env -S pnpm exec tsx --conditions=development

// Self-test of the rate matrix and render-stream-report/2.

import { covFindings, g7pScenarios, histDist } from "../lib/gate7p-checks";
import {
  aggregate,
  type DeviceRow,
  deviceRowSummary,
  type OmittedDeviceRow,
  type RenderStreamReport,
  type ReportDist,
  type ReportRepeat,
  validate,
} from "../lib/render-stream-report";

let failures = 0;
function expect(name: string, ok: boolean, detail = ""): void {
  if (ok) console.log(`ok   ${name}`);
  else {
    failures++;
    console.log(`FAIL ${name} ${detail}`);
  }
}

const distOf = (status = "measured", p50 = 10) => ({
  status,
  unit: "us",
  count: status === "measured" ? 100 : 0,
  min: status === "measured" ? p50 : 0,
  p50: status === "measured" ? p50 : 0,
  p95: status === "measured" ? p50 : 0,
  p99: status === "measured" ? p50 : 0,
  max: status === "measured" ? p50 : 0,
  mean: status === "measured" ? p50 : 0,
  source: status === "measured" ? "x" : null,
});

type Kind = "native" | "gsw-canvas";

function repeat(kind: Kind, jitter = 0): Record<string, unknown> {
  const rate = (v: number) => ({
    value: v + jitter,
    unit: "1/s",
    status: "measured",
    source: "x",
    reason: null,
  });
  const rates: Record<string, unknown> = {};
  for (const k of [
    "requested",
    "host_frame",
    "published",
    "received",
    "applied",
    "submitted",
    "receiver_frame",
  ])
    rates[k] = rate(60);
  rates.presented = {
    value: null,
    unit: "1/s",
    status: "unavailable",
    source: null,
    reason: "x",
  };
  const stages: Record<string, unknown> = {};
  for (const k of [
    "host_frame_interval_us",
    "host_callback_us",
    "snapshot_us",
    "diff_us",
    "encode_us",
    "enqueue_us",
    "texture_copy_us",
    "texture_hash_us",
    "mesh_copy_us",
    "mesh_hash_us",
    "shader_copy_us",
    "param_decode_us",
    "http_serve_us",
    "recv_decode_us",
    "recv_apply_us",
    "recv_upload_us",
    "recv_fetch_us",
    "recv_frame_interval_us",
  ])
    stages[k] = distOf("measured", 100 + jitter);
  stages.credit_rtt_us = {
    applied: distOf("not-applicable"),
    submitted: distOf("measured"),
  };
  stages.staleness_us = { submitted: distOf("measured") };
  stages.recv_gpu_render_ms = distOf("unavailable");
  stages.recv_raf_interval_us = distOf("measured", 16700);
  stages.recv_raf_after_submit_us = distOf("unavailable");
  stages.recv_gpu_complete_us =
    kind === "gsw-canvas" ? distOf("measured", 17000) : distOf("unavailable");
  stages.recv_hold_us = distOf("measured", 900);
  stages.recv_preflight_us = distOf("unavailable");
  const zeros = (keys: string[]) => Object.fromEntries(keys.map((k) => [k, 0]));
  return {
    run_dir: "/x",
    window_s: 20,
    rates,
    stages,
    startup: null,
    cpu: zeros([
      "host_main_thread_s",
      "host_io_thread_s",
      "host_process_s",
      "receiver_process_s",
    ]),
    queues: zeros([
      "max_in_flight",
      "max_pending",
      "pending_episodes",
      "max_pending_age_us",
      "coalesced",
      "ticks_credit_blocked",
      "max_queued_bytes",
    ]),
    bytes: {
      transaction: distOf("measured", 500),
      ...zeros(["wire_bytes_per_s", "resource_bytes", "http_bytes", "fetches"]),
    },
    resources: zeros([
      "host_retained_max",
      "host_retained_bytes_max",
      "host_pins_max",
      "recv_cache_entries_max",
      "recv_cache_bytes_max",
      "recv_evictions",
      "recv_rids_max",
      "recv_texture_mem_max",
      "recv_video_mem_max",
      "recv_pipeline_compilations",
    ]),
    memory: zeros([
      "host_rss_start",
      "host_rss_end",
      "host_rss_slope_bytes_per_min",
      "host_vmhwm",
      "recv_rss_start",
      "recv_rss_end",
      "recv_rss_slope_bytes_per_min",
      "recv_vmhwm",
    ]),
  };
}

const BUNDLE = "a".repeat(64);
const devBlock = {
  model: "moto g31",
  androidRelease: "12",
  chrome: "Chrome/154",
};

function deviceRepeat(run: number, drawn = 55): Record<string, unknown> {
  return {
    run,
    stages: { drawn_hz: drawn },
    phase_class: null,
    device: { hidden_ms: 0, max_raf_gap_ms: 40 },
    startup: null,
  };
}

function row(
  workload: string,
  window: 1 | 2,
  kind: Kind = "gsw-canvas",
  extra: Partial<DeviceRow> = {},
): DeviceRow {
  const repeats = [1, 2, 3, 4, 5].map((r) =>
    deviceRepeat(r),
  ) as unknown as DeviceRow["repeats"];
  return {
    device_id: "g31",
    receiver_kind: kind as "gsw-canvas",
    credit_window: window,
    workload,
    env: { kind: "device", device_id: "g31", device: devBlock, panel: null },
    build: { bundle_sha256: BUNDLE, source: "x" },
    repeats,
    summary: deviceRowSummary(repeats),
    control:
      workload === "hd"
        ? null
        : {
            env: {
              kind: "desktop",
              device_id: null,
              device: null,
              panel: null,
            },
            repeats,
          },
    ...extra,
  };
}

function report(
  kind: Kind,
  rows: DeviceRow[] = [],
  omitted: unknown[] = [],
): RenderStreamReport {
  const reps = [0, 0, 0, 0, 0].map(
    () => repeat(kind) as unknown as ReportRepeat,
  );
  const browser = kind !== "native";
  return {
    schema: "render-stream-report/2",
    run: {
      id: "x",
      started_utc: "x",
      runner: "x",
      args: [],
      git: { commit: "c", dirty: false },
    },
    provenance: {
      engine: { version_string: "v", sha256: "e", template: "linux_release" },
      capture: { library_sha256: "l", calibrator_version: 1, hooks_planned: 1 },
      receiver: {
        project_sha256: "p",
        rendering_method: "gl_compatibility",
        adapter: { vendor: "v", name: "n", api_version: "a" },
        kind,
        browser: browser
          ? {
              product: "Chromium",
              version: "148",
              revision: "chromium-1223",
              sha256: "s",
              args: [],
              renderer: "ANGLE",
              extensions_hash: "h",
            }
          : null,
        bundle: browser ? { sha256: BUNDLE, bytes: 10 } : null,
      },
      protocol: "render-stream/24",
      host: {
        cpu_model: "c",
        logical_cpus: 12,
        ram_bytes: 1,
        kernel: "k",
        cpu_governor: null,
      },
      display: { compositor: "gamescope", version: "3", sizes: [[640, 360]] },
      timing: {
        host_clock: "steady_clock",
        receiver_clock: browser ? "performance.now" : "Time.get_ticks_usec",
        rates_clock: "host",
        screenshots: "outside-measured-window",
        hook_log: "off",
      },
      env: { kind: "desktop", device_id: null, device: null, panel: null },
    },
    scenarios: [
      {
        id: "scene-rate-60",
        fixture: "gate6-scene",
        variant: "animate",
        arm: "streaming",
        resolution: { logical: [640, 360], presentation: [640, 360] },
        profile: {
          rendering_method: "gl_compatibility",
          msaa_2d: 0,
          hdr_2d: false,
          stretch: {
            mode: "disabled",
            aspect: "ignore",
            scale_mode: "fractional",
          },
          font_oversampling: 1,
        },
        config: {
          target_fps: 60,
          host_max_fps: 60,
          receiver_max_fps: 0,
          credit_stage: "submitted",
          transport: "loopback",
          cache: browser ? "warm-http" : "warm",
          delivery: "http",
          connections: 1,
          time: "realtime",
          receiver_kind: kind,
          credit_window: 1,
          late_poll: false,
          fetch_concurrency: 1,
        },
        warmup: { run_dir: "/w", discarded: true },
        repeats: reps,
        aggregate: aggregate(reps),
      },
    ],
    optimizations: null,
    device_rows: rows,
    omitted_device_rows: omitted as OmittedDeviceRow[],
  };
}

const has = (errs: string[], re: RegExp) => errs.some((e) => re.test(e));
const clone = <T>(v: T): T => JSON.parse(JSON.stringify(v)) as T;

// 1. report-valid
const okRows = [row("pace", 1), row("scene", 1), row("hd", 1)];
expect(
  "report/2: gsw with device rows validates",
  validate(report("gsw-canvas", okRows), { repeats: 5 }).length === 0,
  validate(report("gsw-canvas", okRows), { repeats: 5 }).join("; "),
);
expect(
  "report/2: native validates",
  validate(report("native"), { repeats: 5 }).length === 0,
  validate(report("native"), { repeats: 5 }).join("; "),
);
{
  const r = clone(report("gsw-canvas"));
  delete r.provenance.env;
  expect(
    "report/2 sabotage: no provenance.env",
    has(validate(r, { repeats: 5 }), /env-entry: provenance\.env/),
  );
}
{
  const r = clone(report("native"));
  r.provenance.receiver.browser = {
    product: "x",
  } as unknown as NonNullable<
    RenderStreamReport["provenance"]["receiver"]["browser"]
  >;
  expect(
    "report/2 sabotage: native with a browser block",
    has(validate(r, { repeats: 5 }), /native receiver has browser: null/),
  );
}
{
  const r = clone(report("gsw-canvas"));
  r.provenance.timing.receiver_clock = "Time.get_ticks_usec";
  expect(
    "report/2 sabotage: browser with the engine clock",
    has(validate(r, { repeats: 5 }), /receiver_clock/),
  );
}
{
  const r = clone(report("native"));
  for (const s of r.scenarios[0].repeats)
    s.stages.recv_gpu_complete_us = distOf("measured", 5) as ReportDist;
  expect(
    "report/2 sabotage: gpu_complete measured on native",
    has(
      validate(r, { repeats: 5 }),
      /gpu_complete fence exists only for gsw-canvas/,
    ),
  );
}
{
  const r = clone(report("gsw-canvas"));
  r.scenarios[0].repeats[0].rates.presented = {
    value: 59,
    unit: "1/s",
    status: "measured",
    source: "x",
    reason: null,
  };
  expect(
    "report/2 sabotage: presented measured",
    validate(r, { repeats: 5 }).length > 0,
  );
}
{
  const r = clone(report("gsw-canvas"));
  delete r.scenarios[0].repeats[2].stages.recv_hold_us;
  expect(
    "report/2 sabotage: missing /2 stage",
    has(validate(r, { repeats: 5 }), /recv_hold_us is missing/),
  );
}
{
  const r = clone(
    report("gsw-canvas", [
      row("pace", 1, "gsw-canvas", {
        build: { bundle_sha256: "b".repeat(64), source: "x" },
      }),
    ]),
  );
  expect(
    "report/2 sabotage: device row from another bundle",
    has(validate(r, { repeats: 5 }), /stale-build/),
  );
}
{
  const bad = row("pace", 1);
  bad.env.device = null;
  expect(
    "report/2 sabotage: device row without env.device",
    has(
      validate(report("gsw-canvas", [bad]) as never, { repeats: 5 }),
      /device row|env.device is missing/,
    ),
  );
}
{
  const bad = row("pace", 1);
  bad.repeats[0].invalid = { reason: "rAF gap 289 ms" };
  // summary still counts it as valid: it was averaged in
  expect(
    "report/2 sabotage: invalid repeat averaged in",
    has(
      validate(report("gsw-canvas", [bad]) as never, { repeats: 5 }),
      /invalid-averaged/,
    ),
  );
  bad.summary = deviceRowSummary(bad.repeats);
  expect(
    "report/2: an invalid repeat is carried and excluded",
    validate(report("gsw-canvas", [bad]) as never, { repeats: 5 }).length ===
      0 &&
      bad.summary.invalid_repeats === 1 &&
      bad.summary.valid_repeats === 4,
  );
}
{
  const r = clone(report("gsw-canvas"));
  r.schema = "render-stream-report/3" as RenderStreamReport["schema"];
  expect(
    "report/2 sabotage: unknown schema",
    has(validate(r, { repeats: 5 }), /bad-schema/),
  );
}
{
  const r = clone(report("gsw-canvas"));
  r.schema = "render-stream-report/1";
  delete r.device_rows;
  delete r.omitted_device_rows;
  delete r.provenance.env;
  for (const s of r.scenarios[0].repeats)
    for (const k of [
      "recv_raf_interval_us",
      "recv_raf_after_submit_us",
      "recv_gpu_complete_us",
      "recv_hold_us",
      "recv_preflight_us",
    ])
      delete s.stages[k as keyof typeof s.stages];
  r.scenarios[0].aggregate = aggregate(r.scenarios[0].repeats);
  expect(
    "report/1 still validates (validate accepts both)",
    validate(r, { repeats: 5 }).length === 0,
    validate(r, { repeats: 5 }).join("; "),
  );
}

// 1b. GSW's summary-form histograms: G6c's bucket reader would report p50 0
{
  const d = histDist(
    { count: 10, min: 1, max: 9, mean: 4, p50: 3, p95: 8 },
    "us",
    "perf.json",
  );
  expect(
    "histDist: a summary keeps its p50 and p95 (never 0)",
    d.status === "measured" && d.p50 === 3 && d.p95 === 8,
    JSON.stringify(d),
  );
  expect(
    "histDist: a summary's p99 is its p95, and the source says so",
    d.p99 === 8 && /p99 is reported as p95/.test(d.source ?? ""),
  );
  expect(
    "histDist: a summary dist validates as measured (finite fields, source)",
    d.count === 10 && typeof d.source === "string",
  );
  expect(
    "histDist: an empty histogram is unavailable",
    histDist({ count: 0 }, "us", "x").status === "unavailable",
  );
  expect(
    "histDist: a bucket histogram goes through G6c's reader",
    histDist(
      { count: 4, min: 100, max: 100, mean: 100, buckets: [[100, 4]] },
      "us",
      "x",
    ).p50 > 0,
  );
}

// 2. report-complete
{
  const ids = (k: "native", w: (1 | 2)[]) =>
    g7pScenarios(k, w).map((s) => s.id);
  expect(
    "matrix: native window 1 has no hd or constrained",
    ids("native", [1]).join() ===
      "scene-rate-15,scene-rate-30,scene-rate-60,scene-rate-uncapped-host60,scene-rate-60-cold",
  );
}

// 3. repeat-stability
{
  const reps = [0, 1, 2, 3, 4].map(
    (i) => repeat("gsw-canvas", i * 30) as unknown as ReportRepeat,
  );
  const steady = [0, 0, 0, 0, 0].map(
    () => repeat("gsw-canvas") as unknown as ReportRepeat,
  );
  const f = covFindings([
    { id: "noisy", aggregate: aggregate(reps) } as never,
    { id: "steady", aggregate: aggregate(steady) } as never,
    { id: "none", aggregate: null } as never,
  ]);
  expect(
    "stability: a noisy scenario's metrics are named with their CoV",
    f.named.some((n) => /^noisy rates\.published\.value: CoV \d+\.\d%/.test(n)),
    f.named.slice(0, 2).join("; "),
  );
  expect(
    "stability: a steady scenario names nothing",
    !f.named.some((n) => n.startsWith("steady ")),
  );
  expect(
    "stability: a scenario with no aggregate fails",
    f.broken.length === 1 && /none: no aggregate/.test(f.broken[0]),
  );
}

if (failures === 0) console.log("self-test-gate7p: all passed");
else process.exitCode = 1;
