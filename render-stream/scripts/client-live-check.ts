// MIR-1 live check: drives
// web/client-check/ -- a minimal page that mounts @scenewire/render-stream-client and nothing
// else -- in the pinned headless Chromium against a live host, then disposes and mounts it again,
// measuring what each mount gives back.
//
//   tsx --conditions=development render-stream/scripts/client-live-check.ts \
//     --dir <out> --port <page port> --ws ws://127.0.0.1:<p>/render-stream --http http://127.0.0.1:<p> \
//     [--token-file <evidence>/live-token] [--protocol 24] [--viewports on|off] [--window 1..8] [--credit-stage submitted|applied] [--apply-on frame|message] [--canvas2d 1|2|3] [--core <build-web.sh out>] \
//     [--mounts 5] [--first-s 20] [--cycle-s 8] [--rss-tolerance 0.15]
//
// --once-late <rendered leg> supplies the live stream and bodies in place of --ws and --http.
// --repeated-layers <rendered leg> --viewer early|late does the same for run-repeated-layers.sh.
// --particle-programs <rendered leg> --viewer early|late|control, for run-particle-programs.sh.
// Keep the client's default resource hold so the first apply can omit delayed shaders.
//
// Run it as bench-live-scale.sh's host-only receiver (`--receiver host-only --rx-cmd ...`), which
// judges connection 1 from the host's own tap (update-rate, credit-rtt). Mount 1 streams for
// --first-s, with a WebGL context loss and restore halfway; mounts 2..N stream for --cycle-s each.
// After every dispose: two CDP `HeapProfiler.collectGarbage` passes and the renderer (and GPU)
// process RSS, then a CDP `Memory.simulatePressureNotification` critical and the RSS again. Writes
// <dir>/client-check.json with these checks, and exits 1 when a gating one fails:
//   mounts-streamed    every mount drew its first frame and never reported `failed`
//   context-restore    mount 1's context loss and restore recovered in place (applies resumed)
//   instance-released  each dispose dropped the renderer by >= 80% of that instance's wasm heap
//   remount-no-growth  the renderer RSS after each dispose + GC is within --rss-tolerance of the
//                      first dispose's
//   heap-baseline      every mount's wasm heap starts at the first mount's (a fresh instance)
//   page-is-package-only  the page bundle uses the client package and shared browser support
//   cold-rss (reported, not gating)  the renderer RSS after each dispose (and the purge) within
//                      --rss-tolerance of the level before the first mount. It fails by a one-time
//                      ~220 MiB of [anon:partition_alloc] that the first stream leaves in the
//                      renderer and that never grows
// --core: build-web.sh's output; built into <dir>/core when absent.
// --canvas2d 1|2|3: offer the `canvas2d` grant, which a host with the feature on requires.
// --measure-s N: one uninterrupted throughput mount (no context loss or memory probes).
// Requires a prebuilt --core; --cpu-throttle N uses CDP Emulation.setCPUThrottlingRate.
// --calibrate-raf-s N: opt-in idle rAF sample before mounting, and rAF while streaming.
// Records per-second client stats and a screenshot presence check in client-check.json.

import { execFileSync } from "node:child_process";
import {
  copyFileSync,
  existsSync,
  mkdirSync,
  readFileSync,
  writeFileSync,
} from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { build } from "esbuild";
import sharp from "../../packages/browser-harness/src/sharp";
import { STAT_FIELDS } from "../../packages/render-stream-client/src/abi";
import type { RenderStreamEndpoint } from "../../packages/render-stream-client/src/index";
import type { ClientCheckPage } from "../web/client-check/page";
import {
  BACKGROUND_THROTTLING_ARGS,
  BROWSER_LAUNCH_ARGS,
  checkBrowserProvenance,
  collectChromiumProcesses,
  HarnessServer,
  launchHarnessBrowser,
} from "./lib/browser-harness";
import {
  LIFECYCLE_CASES,
  type LifecycleCase,
  runClientLifecycle,
} from "./lib/client-lifecycle";
import { unexpectedClientPageInputs } from "./lib/client-page-inputs";
import { lateViewer } from "./once-late/browser";
import { programViewer } from "./particle-programs/browser";
import { repeatedViewer } from "./repeated-layers/browser";

const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(HERE, "..", "..");
const PAGE_DIR = join(HERE, "..", "web", "client-check");

function args(): Record<string, string> {
  const out: Record<string, string> = {};
  const a = process.argv.slice(2);
  for (let i = 0; i < a.length; i += 2) {
    if (!a[i].startsWith("--") || a[i + 1] === undefined)
      throw new Error(`client-live-check: bad argument ${a[i]}`);
    out[a[i].slice(2)] = a[i + 1];
  }
  for (const k of out["once-late"] ||
  out["repeated-layers"] ||
  out["particle-programs"]
    ? ["dir", "port"]
    : ["dir", "port", "ws", "http"])
    if (!out[k]) throw new Error(`client-live-check: --${k} is required`);
  return out;
}

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));

function rssMiB(pid: number): number | null {
  try {
    const s = readFileSync(`/proc/${pid}/status`, "utf8");
    const m = /VmRSS:\s+(\d+)/.exec(s);
    return m ? Math.round((Number(m[1]) / 1024) * 10) / 10 : null;
  } catch {
    return null;
  }
}

/** /proc/<pid>/smaps_rollup's Anonymous and file-backed (Rss - Anonymous) MiB. */
function smaps(pid: number): { anon_mib: number; file_mib: number } | null {
  try {
    const s = readFileSync(`/proc/${pid}/smaps_rollup`, "utf8");
    const kb = (k: string) =>
      Number(new RegExp(`^${k}:\\s+(\\d+)`, "m").exec(s)?.[1] ?? 0);
    return {
      anon_mib: Math.round(kb("Anonymous") / 1024),
      file_mib: Math.round((kb("Rss") - kb("Anonymous")) / 1024),
    };
  } catch {
    return null;
  }
}

/** The page renderer's largest mappings by RSS (/proc/<pid>/smaps), for the residue's anatomy. */
function topMappings(pid: number, n = 12): { name: string; rss_mib: number }[] {
  try {
    const by = new Map<string, number>();
    let name = "";
    for (const line of readFileSync(`/proc/${pid}/smaps`, "utf8").split("\n")) {
      const head = /^[0-9a-f]+-[0-9a-f]+ \S+ \S+ \S+ \S+\s*(.*)$/.exec(line);
      if (head) name = head[1] || "[anon]";
      const rss = /^Rss:\s+(\d+) kB/.exec(line);
      if (rss) by.set(name, (by.get(name) ?? 0) + Number(rss[1]));
    }
    return [...by.entries()]
      .sort((a, b) => b[1] - a[1])
      .slice(0, n)
      .map(([k, v]) => ({ name: k, rss_mib: Math.round(v / 102.4) / 10 }));
  } catch {
    return [];
  }
}

interface Stats {
  applied: number;
  appliesPerSec: number;
  creditRttMsP50: number | null;
  heapBytes: number;
  surfacesRendered?: number;
  surfacesSkipped?: number;
  surfacesAllocated?: number;
}

async function main(): Promise<number> {
  const a = args();
  const dir = resolve(a.dir);
  const lateHost = a["once-late"];
  const repeatHost = a["repeated-layers"];
  const programHost = a["particle-programs"];
  // A leg whose stream and bodies are replayed from its viewers' recordings.
  const replayHost = lateHost ?? repeatHost ?? programHost;
  const finalShot = replayHost ? "640x360" : a["final-shot"];
  const sabotages = a.sabotage?.split(",").filter(Boolean) ?? [];
  const residency = a.residency === "on";
  for (const name of sabotages)
    if (
      !["no-predict-reset", "arena-upload", "rebuild-reupload"].includes(name)
    )
      throw new Error(`client-live-check: unknown sabotage ${name}`);
  const lifecycle = a.lifecycle as LifecycleCase | undefined;
  if (lifecycle && !LIFECYCLE_CASES.includes(lifecycle))
    throw new Error(`client-live-check: unknown lifecycle case ${lifecycle}`);
  const soak = a.soak;
  if (soak && !["on", "no-evict"].includes(soak))
    throw new Error("client-live-check: --soak must be on or no-evict");
  const instrumented = residency || sabotages.length > 0;
  const shotSize = finalShot?.match(/^([1-9]\d*)x([1-9]\d*)$/);
  if (finalShot !== undefined && !shotSize)
    throw new Error("client-live-check: --final-shot must be WIDTHxHEIGHT");
  if (instrumented && !shotSize)
    throw new Error(
      "client-live-check: --residency and --sabotage require --final-shot",
    );
  const mountsN = Number(a.mounts ?? 5);
  const firstS = Number(a["first-s"] ?? 20);
  const cycleS = Number(a["cycle-s"] ?? 8);
  const tolerance = Number(a["rss-tolerance"] ?? 0.15);
  const protocol = Number(a.protocol ?? 24);
  if (protocol !== 24)
    throw new Error("client-live-check: --protocol must be 24");
  const measureS = Number(a["measure-s"] ?? 0);
  if (soak && measureS === 0)
    throw new Error("client-live-check: --soak requires --measure-s");
  const cpuThrottle = Number(a["cpu-throttle"] ?? 1);
  const calibrateRafS = Number(a["calibrate-raf-s"] ?? 0);
  if (
    !Number.isFinite(measureS) ||
    measureS < 0 ||
    !Number.isFinite(calibrateRafS) ||
    calibrateRafS < 0 ||
    (calibrateRafS > 0 && measureS === 0) ||
    !Number.isFinite(cpuThrottle) ||
    cpuThrottle < 1
  )
    throw new Error(
      "client-live-check: invalid measurement duration or CPU throttle",
    );
  // VS4: the client's `viewports` option (on is the package's default; only a /16 stream has surfaces).
  const viewports = a.viewports ?? "on";
  if (viewports !== "on" && viewports !== "off")
    throw new Error("client-live-check: --viewports must be on or off");
  const creditWindow = Number(a.window ?? 8) as 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8;
  if (!Number.isInteger(creditWindow) || creditWindow < 1 || creditWindow > 8)
    throw new Error("client-live-check: --window must be 1..8");
  // PH3: the client's pacing options (omitted: the package's defaults).
  const creditStage = a["credit-stage"] as "submitted" | "applied" | undefined;
  const applyOn = a["apply-on"] as "frame" | "message" | undefined;
  if (
    a.canvas2d !== undefined &&
    a.canvas2d !== "1" &&
    a.canvas2d !== "2" &&
    a.canvas2d !== "3"
  )
    throw new Error("client-live-check: --canvas2d must be 1, 2 or 3");
  const offers = a.canvas2d
    ? { canvas2d: Number(a.canvas2d) as 1 | 2 | 3 }
    : {};
  const staticDir = join(dir, "static");
  mkdirSync(join(staticDir, "core"), { recursive: true });

  // The core: build-web.sh's three files.
  let coreDir = a.core ? resolve(a.core) : join(dir, "core");
  if (measureS > 0 && (!a.core || !existsSync(join(coreDir, "build.json"))))
    throw new Error(
      "client-live-check: --measure-s requires a prebuilt --core",
    );
  if (!existsSync(join(coreDir, "build.json"))) {
    coreDir = join(dir, "core");
    execFileSync(
      "bash",
      [
        join(
          ROOT,
          "packages",
          "render-stream-client",
          "scripts",
          "build-web.sh",
        ),
        coreDir,
      ],
      { stdio: ["ignore", "inherit", "inherit"] },
    );
  }
  for (const f of [
    "build.json",
    "rs_gsw_wasm_bg.wasm",
    "rs_gsw_wasm_client.js",
  ])
    copyFileSync(join(coreDir, f), join(staticDir, "core", f));
  // A soak isolates budget eviction from the release of superseded and
  // uploaded payloads. Both arms hold the same bodies until eviction can run.
  const coreSabotages = soak
    ? ["ignore-released", ...(soak === "no-evict" ? ["no-evict"] : [])]
    : sabotages;
  if (instrumented || soak)
    writeFileSync(
      join(staticDir, "core", "live-evidence.js"),
      `
export { RENDER_STREAM_CLIENT_GLUE } from "./rs_gsw_wasm_client.js";
import createGlue from "./rs_gsw_wasm_client.js";
export default function () {
  const glue = createGlue();
  const init = glue.default;
  let memory;
  glue.default = async (options) => {
    const instance = await init(options);
    memory = instance.memory;
    return instance;
  };
  glue.GswRs = class extends glue.GswRs {
    constructor(canvas, options) {
      const o = JSON.parse(options);
      o.sabotage = ${JSON.stringify(coreSabotages)};
      if (${Boolean(soak)}) o.memory_budget_bytes = 1048576;
      super(canvas, JSON.stringify(o));
      this.uploaded = 0;
      this.pending = this.rebuild = null;
      this.evidence = { first: null, rebuilds: [] };
      if (${residency}) window.__residency = this.evidence;
      if (${Boolean(soak)}) {
        window.__soak = () => ({
          ...JSON.parse(this.residency_json()),
          wasm_heap_bytes: memory.buffer.byteLength,
        });
      }
    }
    set_release_uploaded(on) {
      super.set_release_uploaded(${Boolean(soak)} ? false : on);
    }
    live_rebuild() {
      const before = memory.buffer.byteLength;
      const result = super.live_rebuild();
      if (result >= 0) this.rebuild = before;
      return result;
    }
    apply() {
      const before = memory.buffer.byteLength;
      const result = super.apply();
      if (result >= 0) {
        const seq = new Uint32Array(memory.buffer, this.stats_ptr(), 2)[1];
        this.pending = { seq, before };
      }
      return result;
    }
    draw() {
      const result = super.draw();
      if (result < 0 || !this.pending) return result;
      const { seq, before } = this.pending;
      this.pending = null;
      const words = new Uint32Array(memory.buffer);
      const uploads = words[this.stats_ptr() / 4 + ${STAT_FIELDS.indexOf("texture_upload_bytes")}];
      const { arena, shared } = JSON.parse(this.last_upload_bytes_json());
      const heapAfter = memory.buffer.byteLength;
      this.evidence.first ??= { seq, uploads, arena, shared, heapBefore: before, heapAfter };
      if (this.rebuild !== null) {
        this.evidence.rebuilds.push({
          seq, uploads, uploadsBefore: this.uploaded, heapBefore: this.rebuild, heapAfter,
        });
        this.rebuild = null;
      }
      this.uploaded += uploads;
      return result;
    }
  };
  return glue;
}
`,
    );
  const coreBuild = JSON.parse(
    readFileSync(join(coreDir, "build.json"), "utf8"),
  );
  const expectedTree = execFileSync(
    "bash",
    [
      join(ROOT, "packages", "render-stream-client", "scripts", "core-tree.sh"),
      ROOT,
    ],
    { encoding: "utf8" },
  ).trim();

  // The page: the package and nothing else.
  copyFileSync(join(PAGE_DIR, "index.html"), join(staticDir, "index.html"));
  const bundle = await build({
    entryPoints: [join(PAGE_DIR, "page.ts")],
    bundle: true,
    platform: "browser",
    format: "esm",
    target: "es2022",
    conditions: ["development"],
    outfile: join(staticDir, "page.js"),
    metafile: true,
    logLevel: "warning",
  });
  const inputs = Object.keys(bundle.metafile?.inputs ?? {});
  const harnessInputs = unexpectedClientPageInputs(inputs, PAGE_DIR);

  const server = new HarnessServer({
    staticRoot: staticDir,
    evidenceRoot: join(dir, "evidence"),
    allowedLegNonces: [],
  });
  const { origin } = await server.start(Number(a.port));
  if (replayHost) {
    a.http = origin;
    a.ws = `${origin.replace(/^http:/, "ws:")}/render-stream`;
  }
  const launchArgs = [...BROWSER_LAUNCH_ARGS, ...BACKGROUND_THROTTLING_ARGS];
  const launched = await launchHarnessBrowser();
  const report: Record<string, unknown> = {
    schema: "render-stream-client-check/1",
    origin,
    ws: a.ws,
    protocol,
    viewports,
    credit_window: creditWindow,
    credit_stage: creditStage ?? "default",
    apply_on: applyOn ?? "default",
    core_build: coreBuild,
    expected_tree: expectedTree,
    page_inputs: inputs.length,
    page_harness_inputs: harnessInputs,
  };
  const mounts: Record<string, unknown>[] = [];
  report.mounts = mounts;
  let code = 1;
  try {
    const page = await launched.browser.newPage({
      viewport: { width: 1280, height: 720 },
    });
    page.on("console", (m) => {
      if (m.type() === "error") console.log(`[page] ${m.text()}`);
    });
    // Playwright installs the WebSocket route when the page loads.
    const replay = lateHost
      ? await lateViewer(page, a.ws, lateHost, dir)
      : repeatHost
        ? await repeatedViewer(page, a.ws, repeatHost, a.viewer, dir)
        : programHost
          ? await programViewer(page, a.ws, programHost, a.viewer, dir)
          : undefined;
    await page.goto(`${origin}/index.html`);
    await page.waitForFunction(
      () => (window as unknown as { __rsc?: unknown }).__rsc !== undefined,
    );
    const prov = await checkBrowserProvenance(page, launched, launchArgs, {
      DISPLAY: undefined,
      WAYLAND_DISPLAY: undefined,
    });
    report.provenance = {
      ok: prov.ok,
      reasons: prov.reasons,
      renderer: prov.renderer,
    };
    if (lifecycle) {
      const result = await runClientLifecycle(
        page,
        `${origin}/index.html`,
        lifecycle,
        {
          endpoint: {
            url: a.ws,
            resourceBase: a.http,
            token: null,
            protocol: protocol as RenderStreamEndpoint["protocol"],
            presentation: [640, 360],
            ...offers,
          },
          core: {
            glueUrl: "/core/rs_gsw_wasm_client.js",
            wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
            expectedTree,
          },
          creditWindow: 1,
          creditStage: "applied",
          applyOn: "frame",
          // Compare the transaction with its payloads, as in the blocking receiver check.
          resourceHoldMs: 5000,
        },
        dir,
      );
      report.lifecycle = result;
      return prov.ok && harnessInputs.length === 0 ? 0 : 1;
    }
    const cdp = await page.context().newCDPSession(page);
    if (shotSize) {
      const width = Number(shotSize[1]);
      const height = Number(shotSize[2]);
      await page.setViewportSize({ width, height });
      await page.addStyleTag({
        content: `canvas { width: ${width}px; height: ${height}px; }`,
      });
      const connections = new Set<string>();
      const socketErrors: string[] = [];
      let subprotocol: string | undefined;
      const resyncs: { seq: number; reason: string }[] = [];
      let appliedSeq: number | undefined;
      let submittedSeq: number | undefined;
      await cdp.send("Network.enable");
      cdp.on("Network.webSocketCreated", ({ requestId, url }) => {
        if (url === a.ws) connections.add(requestId);
      });
      cdp.on("Network.webSocketFrameError", ({ requestId, errorMessage }) => {
        if (connections.has(requestId)) socketErrors.push(errorMessage);
      });
      cdp.on(
        "Network.webSocketHandshakeResponseReceived",
        ({ requestId, response }) => {
          if (connections.has(requestId))
            subprotocol = Object.entries(response.headers).find(
              ([name]) => name.toLowerCase() === "sec-websocket-protocol",
            )?.[1];
        },
      );
      cdp.on("Network.webSocketFrameSent", ({ requestId, response }) => {
        if (!connections.has(requestId) || response.opcode !== 1) return;
        const message = JSON.parse(response.payloadData);
        if (message.type === "resync")
          resyncs.push({ seq: message.seq, reason: message.reason });
        if (message.type === "ack" && message.stage === "applied")
          appliedSeq = message.seq;
        if (message.type === "ack" && message.stage === "submitted")
          submittedSeq = message.seq;
      });
      await page.evaluate(
        (options) =>
          (window as unknown as { __rsc: ClientCheckPage }).__rsc.mount(
            options,
          ),
        {
          endpoint: {
            url: a.ws,
            resourceBase: a.http,
            token: null,
            protocol: protocol as RenderStreamEndpoint["protocol"],
            presentation: [width, height] as [number, number],
            ...offers,
          },
          core: {
            glueUrl: instrumented
              ? "/core/live-evidence.js"
              : "/core/rs_gsw_wasm_client.js",
            wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
            expectedTree,
          },
          creditWindow,
          creditStage,
          applyOn,
          ...(viewports === "off" ? { viewports: false } : {}),
          // Measure the apply that owns the textures, as in a blocking replay.
          ...((residency && !lateHost) || repeatHost || programHost
            ? { resourceHoldMs: 5000 }
            : {}),
        },
      );
      await replay?.();
      await page.waitForFunction(
        () =>
          (window as unknown as { __rsc: ClientCheckPage }).__rsc.statuses.some(
            ({ kind }) => kind === "ended" || kind === "failed",
          ),
        undefined,
        { timeout: 60_000 },
      );
      const { statuses, stats } = await page.evaluate(() => {
        const client = (window as unknown as { __rsc: ClientCheckPage }).__rsc;
        return { statuses: client.statuses, stats: client.stats() };
      });
      const ended = statuses.some(({ kind }) => kind === "ended");
      const firstFrame = statuses.some(
        (s) => s.kind === "streaming" && s.firstFrame,
      );
      if (firstFrame && !replay)
        await page
          .locator("canvas")
          .screenshot({ path: join(dir, "final.png") });
      Object.assign(report, {
        subprotocol,
        socket_errors: socketErrors,
        ended,
        first_frame: firstFrame,
        resyncs,
        applied_seq: appliedSeq,
        submitted_seq: submittedSeq,
        statuses,
        stats,
        residency: residency
          ? await page.evaluate(
              () => (window as Window & { __residency?: unknown }).__residency,
            )
          : undefined,
      });
      return prov.ok &&
        harnessInputs.length === 0 &&
        firstFrame &&
        ended &&
        !statuses.some(({ kind }) => kind === "failed") &&
        // A routed WebSocket has no network handshake for CDP to inspect.
        (replay !== undefined || subprotocol === `render-stream.${protocol}`)
        ? 0
        : 1;
    }
    if (measureS > 0) {
      await cdp.send("Emulation.setCPUThrottlingRate", { rate: cpuThrottle });
      const browserCdp = await launched.browser.newBrowserCDPSession();
      // Browser.getBrowserCommandLine requires --enable-automation; observing flags must not
      // change the launch. On Linux, read the browser PID supplied by browser-scoped CDP.
      const browserProcess = (
        await collectChromiumProcesses(launched.browser)
      ).find((p) => p.type.toLowerCase() === "browser");
      const commandLine =
        process.platform === "linux" && browserProcess
          ? readFileSync(`/proc/${browserProcess.pid}/cmdline`, "utf8")
              .split("\0")
              .filter(Boolean)
          : null;
      report.chromium = {
        executable: launched.executablePath,
        version: await browserCdp.send("Browser.getVersion"),
        command_line: {
          arguments: commandLine,
          source: commandLine ? "proc" : "unavailable",
        },
        configured_args: launchArgs,
      };
      await browserCdp.detach();
      const startRaf = () =>
        // Keep nested callbacks as browser JavaScript: tsx's function-name helper lives in Node.
        page.evaluate(`(() => {
          const sample = {
            times_ms: [],
            visibility: document.visibilityState,
            stopped: false,
          };
          window.__rafSample = sample;
          const tick = (t) => {
            if (sample.stopped) return;
            sample.times_ms.push(t);
            requestAnimationFrame(tick);
          };
          requestAnimationFrame(tick);
        })()`);
      const stopRaf = () =>
        page.evaluate(() => {
          const sample = (
            window as unknown as {
              __rafSample: {
                times_ms: number[];
                visibility: string;
                stopped: boolean;
              };
            }
          ).__rafSample;
          sample.stopped = true;
          const times = sample.times_ms;
          return {
            visibility: sample.visibility,
            callbacks: times.length,
            hz:
              times.length > 1
                ? ((times.length - 1) * 1000) /
                  (times[times.length - 1] - times[0])
                : null,
            times_ms: times,
          };
        });
      if (calibrateRafS > 0) {
        await startRaf();
        await sleep(calibrateRafS * 1000);
        report.idle_raf = await stopRaf();
      }
      const token = a["token-file"]
        ? readFileSync(a["token-file"], "utf8").trim()
        : null;
      await page.evaluate(
        (o) =>
          (
            window as unknown as { __rsc: { mount(o: unknown): void } }
          ).__rsc.mount(o),
        {
          endpoint: {
            url: a.ws,
            resourceBase: a.http,
            token,
            protocol,
            presentation: [1920, 1080],
            ...offers,
          },
          core: {
            glueUrl: soak
              ? "/core/live-evidence.js"
              : "/core/rs_gsw_wasm_client.js",
            wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
            expectedTree,
          },
          creditWindow,
          creditStage,
          applyOn,
          ...(viewports === "off" ? { viewports: false } : {}),
        },
      );
      await page.waitForFunction(
        () =>
          (
            window as unknown as {
              __rsc: { statuses: { kind: string; firstFrame?: boolean }[] };
            }
          ).__rsc.statuses.some((s) => s.kind === "streaming" && s.firstFrame),
        undefined,
        { timeout: 30_000 },
      );
      if (calibrateRafS > 0) await startRaf();
      const timeline: {
        t_ms: number;
        stats: Stats | null;
        residency?: unknown;
      }[] = [];
      const start = Date.now();
      const sample = async () => {
        const stats = await page.evaluate(() =>
          (
            window as unknown as { __rsc: { stats(): Stats | null } }
          ).__rsc.stats(),
        );
        const residency = soak
          ? await page.evaluate(() =>
              (window as unknown as { __soak(): unknown }).__soak(),
            )
          : undefined;
        timeline.push({ t_ms: Date.now() - start, stats, residency });
      };
      while (Date.now() - start < measureS * 1000) {
        await sample();
        await sleep(1000);
      }
      // The soak compares the final heap with its baseline. Sample after the
      // deadline so the one-second sampling interval cannot shorten the window.
      if (soak) await sample();
      if (calibrateRafS > 0) report.streaming_raf = await stopRaf();
      const shot = await page.screenshot({ path: join(dir, "presence.png") });
      const { data, info } = await sharp(shot)
        .removeAlpha()
        .raw()
        .toBuffer({ resolveWithObject: true });
      let nonBlack = 0;
      for (let i = 0; i < data.length; i += info.channels)
        if (data[i] > 16 || data[i + 1] > 16 || data[i + 2] > 16) nonBlack++;
      const statuses = await page.evaluate(
        () =>
          (window as unknown as { __rsc: { statuses: unknown[] } }).__rsc
            .statuses,
      );
      const checks = [
        { id: "browser-provenance", passed: prov.ok, detail: prov.reasons },
        { id: "page-is-package-only", passed: harnessInputs.length === 0 },
        {
          id: "streaming",
          passed: !statuses.some(
            (s) => (s as { kind: string }).kind === "failed",
          ),
        },
        { id: "presence", passed: nonBlack > 100, non_black_pixels: nonBlack },
      ];
      report.measurement = {
        seconds: measureS,
        cpu_throttle: cpuThrottle,
        timeline,
        statuses,
      };
      report.checks = checks;
      await page.evaluate(() =>
        (window as unknown as { __rsc: { dispose(): void } }).__rsc.dispose(),
      );
      console.log(`client-live-check: throughput ${JSON.stringify(checks)}`);
      return checks.every((c) => c.passed) ? 0 : 1;
    }
    const gc = async () => {
      await cdp.send("HeapProfiler.collectGarbage");
      await sleep(500);
      await cdp.send("HeapProfiler.collectGarbage");
      await sleep(500);
    };
    const procs = async () => {
      const ps = await collectChromiumProcesses(launched.browser);
      const sum = (match: RegExp) =>
        Math.round(
          ps
            .filter((p) => match.test(p.type))
            .reduce((s, p) => s + (rssMiB(p.pid) ?? 0), 0) * 10,
        ) / 10;
      const heap = (await cdp.send("Runtime.getHeapUsage")) as {
        usedSize: number;
        totalSize: number;
      };
      const renderers = ps.filter((p) => p.type === "renderer");
      return {
        js_heap_used_mib: Math.round(heap.usedSize / 2 ** 20),
        js_heap_total_mib: Math.round(heap.totalSize / 2 ** 20),
        renderers: renderers.map((p) => ({
          pid: p.pid,
          mib: rssMiB(p.pid),
          ...smaps(p.pid),
        })),
        renderer_mib: sum(/^renderer$/),
        gpu_mib: sum(/gpu/i),
        types: [...new Set(ps.map((p) => p.type))].sort().join(","),
      };
    };
    // What the browser does under memory pressure: PartitionAlloc decommits its free pages (it
    // keeps them committed otherwise, so a freed instance's ArrayBuffer pages stay in RSS).
    const purge = async () => {
      await cdp.send("Memory.simulatePressureNotification", {
        level: "critical",
      });
      await sleep(500);
    };
    await gc();
    const preHeld = await procs();
    await purge();
    const pre = await procs();
    report.pre_mount_before_purge = preHeld;
    report.pre_mount = pre;
    {
      const ps = await collectChromiumProcesses(launched.browser);
      const pr = ps
        .filter((p) => p.type === "renderer")
        .sort((a, b) => (rssMiB(b.pid) ?? 0) - (rssMiB(a.pid) ?? 0))[0];
      report.pre_mount_top_mappings = pr ? topMappings(pr.pid) : [];
    }
    console.log(`client-live-check: pre-mount ${JSON.stringify(pre)}`);

    let token: string | null = null;
    if (a["token-file"]) {
      for (let i = 0; i < 300 && !existsSync(a["token-file"]); i++)
        await sleep(100);
      token = readFileSync(a["token-file"], "utf8").trim();
    }
    const endpoint = {
      url: a.ws,
      resourceBase: a.http,
      token,
      protocol,
      presentation: [1920, 1080] as [number, number],
      ...offers,
    };
    const core = {
      glueUrl: "/core/rs_gsw_wasm_client.js",
      wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
      expectedTree,
    };
    for (let m = 1; m <= mountsN; m++) {
      const t0 = Date.now();
      await page.evaluate(
        (o) =>
          (
            window as unknown as { __rsc: { mount(o: unknown): void } }
          ).__rsc.mount(o),
        {
          endpoint,
          core,
          creditWindow,
          creditStage,
          applyOn,
          ...(viewports === "off" ? { viewports: false } : {}),
        },
      );
      const until = t0 + (m === 1 ? firstS : cycleS) * 1000;
      let heapStart: number | null = null;
      let heapMax = 0;
      let last: Stats | null = null;
      let firstFrameMs: number | null = null;
      let lossAt: number | null = null;
      let appliedAtLoss = 0;
      let appliedAfterRestore: number | null = null;
      while (Date.now() < until) {
        await sleep(100);
        // Mount 1, halfway: a context loss and restore through the package (G7u in place).
        if (
          m === 1 &&
          lossAt === null &&
          firstFrameMs !== null &&
          Date.now() > t0 + (firstS * 1000) / 2
        ) {
          lossAt = Date.now();
          appliedAtLoss = last?.applied ?? 0;
          await page.evaluate(() =>
            (
              window as unknown as {
                __rsc: { loseAndRestore(ms: number): boolean };
              }
            ).__rsc.loseAndRestore(300),
          );
        }
        const s = (await page.evaluate(() =>
          (
            window as unknown as { __rsc: { stats(): Stats | null } }
          ).__rsc.stats(),
        )) as Stats | null;
        if (s && s.heapBytes > 0) {
          heapMax = Math.max(heapMax, s.heapBytes);
          if (s.applied > 0) firstFrameMs ??= Date.now() - t0;
          last = s;
          if (
            lossAt !== null &&
            appliedAfterRestore === null &&
            Date.now() > lossAt + 1500
          )
            appliedAfterRestore = s.applied;
        }
      }
      heapStart =
        ((await page.evaluate(
          (mm) =>
            (
              window as unknown as {
                __rsc: { heapAtStart: Record<number, number> };
              }
            ).__rsc.heapAtStart[mm],
          m,
        )) as number | undefined) ?? null;
      const live = await procs();
      await page.evaluate(() =>
        (window as unknown as { __rsc: { dispose(): void } }).__rsc.dispose(),
      );
      await gc();
      const held = await procs();
      await purge();
      const after = await procs();
      const statuses = (
        (await page.evaluate(
          () =>
            (window as unknown as { __rsc: { statuses: unknown[] } }).__rsc
              .statuses,
        )) as {
          mount: number;
          kind: string;
          reason?: string;
          detail?: string;
          firstFrame?: boolean;
        }[]
      ).filter((s) => s.mount === m);
      const row = {
        mount: m,
        seconds: m === 1 ? firstS : cycleS,
        first_frame_ms: firstFrameMs,
        heap_start_bytes: heapStart,
        heap_max_bytes: heapMax,
        applied: last?.applied ?? 0,
        applies_per_s_last: last?.appliesPerSec ?? 0,
        credit_rtt_ms_p50: last?.creditRttMsP50 ?? null,
        surfaces: {
          rendered: last?.surfacesRendered ?? null,
          skipped: last?.surfacesSkipped ?? null,
          allocated: last?.surfacesAllocated ?? null,
        },
        context_loss:
          m === 1
            ? {
                applied_at_loss: appliedAtLoss,
                applied_1500ms_later: appliedAfterRestore,
                applied_end: last?.applied ?? 0,
              }
            : null,
        streaming_rss: live,
        after_dispose_gc_rss: held,
        after_dispose_rss: after,
        statuses: statuses.map(({ kind, reason, detail, firstFrame }) => ({
          kind,
          ...(reason ? { reason, detail } : {}),
          ...(firstFrame !== undefined ? { firstFrame } : {}),
        })),
      };
      mounts.push(row);
      console.log(
        `client-live-check: mount ${m} ${JSON.stringify({ ...row, statuses: row.statuses.length })}`,
      );
    }
    {
      const ps = await collectChromiumProcesses(launched.browser);
      const pr = ps
        .filter((p) => p.type === "renderer")
        .sort((a, b) => (rssMiB(b.pid) ?? 0) - (rssMiB(a.pid) ?? 0))[0];
      report.after_last_dispose_top_mappings = pr ? topMappings(pr.pid) : [];
    }
    const checks: {
      id: string;
      passed: boolean;
      detail: string;
      /** false: reported, never the exit code (cold-rss, see the header). */
      gating?: boolean;
    }[] = [];
    const rows = mounts as {
      mount: number;
      heap_start_bytes: number | null;
      after_dispose_rss: { renderer_mib: number };
      statuses: { kind: string; firstFrame?: boolean }[];
    }[];
    const failed = rows.filter(
      (r) =>
        r.statuses.some((s) => s.kind === "failed") ||
        !r.statuses.some(
          (s) => s.kind === "streaming" && s.firstFrame === true,
        ),
    );
    checks.push({
      id: "mounts-streamed",
      passed: failed.length === 0 && rows.length === mountsN,
      detail: `${rows.length - failed.length}/${mountsN} mounts drew a first frame with no failure`,
    });
    const loss = (
      mounts[0] as {
        context_loss?: { applied_at_loss: number; applied_end: number };
      }
    )?.context_loss;
    checks.push({
      id: "context-restore",
      passed: !!loss && loss.applied_end > loss.applied_at_loss + 30,
      detail: loss
        ? `mount 1 applied ${loss.applied_at_loss} at the loss, ${loss.applied_end} at its end`
        : "no loss injected",
    });
    const limit = pre.renderer_mib * (1 + tolerance);
    const over = rows.filter((r) => r.after_dispose_rss.renderer_mib > limit);
    checks.push({
      id: "cold-rss",
      gating: false,
      passed: over.length === 0,
      detail: `renderer RSS after each dispose + GC + a memory-pressure purge ${rows.map((r) => r.after_dispose_rss.renderer_mib).join(", ")} MiB vs before the first mount ${pre.renderer_mib} MiB (limit ${Math.round(limit * 10) / 10})`,
    });
    const releaseRows = mounts as {
      mount: number;
      heap_max_bytes: number;
      streaming_rss: { renderer_mib: number };
      after_dispose_gc_rss: { renderer_mib: number };
    }[];
    const kept = releaseRows.filter(
      (r) =>
        r.streaming_rss.renderer_mib - r.after_dispose_gc_rss.renderer_mib <
        (0.8 * r.heap_max_bytes) / 2 ** 20,
    );
    checks.push({
      id: "instance-released",
      passed: releaseRows.length > 0 && kept.length === 0,
      detail: `renderer RSS drop at each dispose ${releaseRows.map((r) => Math.round(r.streaming_rss.renderer_mib - r.after_dispose_gc_rss.renderer_mib)).join(", ")} MiB vs 80% of each instance's heap ${releaseRows.map((r) => Math.round((0.8 * r.heap_max_bytes) / 2 ** 20)).join(", ")} MiB`,
    });
    const heldRows = mounts as {
      after_dispose_gc_rss: { renderer_mib: number };
    }[];
    const held0 = heldRows[0]?.after_dispose_gc_rss.renderer_mib ?? 0;
    const grew = heldRows.filter(
      (r) => r.after_dispose_gc_rss.renderer_mib > held0 * (1 + tolerance),
    );
    checks.push({
      id: "remount-no-growth",
      passed: heldRows.length > 0 && grew.length === 0,
      detail: `renderer RSS after each dispose + GC (no purge) ${heldRows.map((r) => r.after_dispose_gc_rss.renderer_mib).join(", ")} MiB, each within ${tolerance * 100}% of the first`,
    });
    const base = rows[0]?.heap_start_bytes ?? null;
    checks.push({
      id: "heap-baseline",
      passed: base !== null && rows.every((r) => r.heap_start_bytes === base),
      detail: `wasm heap at each mount's start: ${rows.map((r) => r.heap_start_bytes).join(", ")}`,
    });
    checks.push({
      id: "page-is-package-only",
      passed: harnessInputs.length === 0,
      detail: `${inputs.length} bundle inputs, ${harnessInputs.length} from unrelated browser pages`,
    });
    report.checks = checks;
    for (const c of checks)
      console.log(
        `client-live-check: ${c.passed ? "pass" : c.gating === false ? "fail (reported)" : "FAIL"} ${c.id}: ${c.detail}`,
      );
    code = checks.every((c) => c.passed || c.gating === false) ? 0 : 1;
  } finally {
    writeFileSync(
      join(dir, "client-check.json"),
      `${JSON.stringify(report, null, 1)}\n`,
    );
    await launched.browser.close().catch(() => {});
    await server.stop().catch(() => {});
  }
  return code;
}

main().then(
  (code) => process.exit(code),
  (e: unknown) => {
    console.error(
      `client-live-check: ${e instanceof Error ? e.stack : String(e)}`,
    );
    process.exit(2);
  },
);
