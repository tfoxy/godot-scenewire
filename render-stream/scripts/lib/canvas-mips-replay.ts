// The production client replays what the canvas inputs runner recorded from mips.tscn and from
// early-globals/ (`client-replay-check.ts --canvas-mips`). Every pixel comes from GswRs through
// packages/render-stream-client. Each texture's level has its own plain colour, so a draw's colour
// says which level it was sampled from.
//
// Legs share a browser and nothing else: each has its own page, resource server and wasm instance.
// Every wait is for an event of the client: a transaction's `submitted` ack (its frame is drawn)
// or a drawn frame.
import assert from "node:assert/strict";
import { EventEmitter, once } from "node:events";
import { mkdir, readdir, readFile, writeFile } from "node:fs/promises";
import { join } from "node:path";
import type { Browser, Page, WebSocketRoute } from "@playwright/test";
import type { ClientCheckPage } from "../../web/client-check/page";
import {
  BACKGROUND_THROTTLING_ARGS,
  BROWSER_LAUNCH_ARGS,
  checkBrowserProvenance,
  HarnessServer,
  type LaunchedBrowser,
  launchHarnessBrowser,
  SABOTAGE_SWIFTSHADER_ARGS,
} from "./browser-harness";
import {
  type Delivery,
  levelColour,
  type MipEvidence,
  type MipLayout,
  mipEvidence,
  type Rgb,
} from "./canvas-mips-checks";
import { loadCapture } from "./gate2b-checks";
import { decodeRecording } from "./render-stream-2";

/** `swiftshader` has every compressed format the legs want; `gpu` is the desktop renderer. */
export type ReplayRenderer = "swiftshader" | "gpu";

const resourcePath = "/resources/";
/** A wait that ends here fails its check. */
const WAIT_MS = 15_000;

interface Spot {
  name: string;
  x: number;
  y: number;
  rgb: Rgb;
}

interface Problems {
  [check: string]: string[];
}

interface LegStats {
  heapBytes: number;
  glTextureBytes: number;
  decodedTextureBytes: number;
  blockTextureBytes: number;
  bytes: number;
  /** calls of the whole draw after the context was restored */
  drawCalls: number | null;
}

interface LegResult {
  leg: string;
  renderer: string;
  gpu_formats: string;
  /** what each fixture texture had to be uploaded as */
  expected_uploads?: Record<string, string>;
  /** formats the leg wants and the context lacks: their decoded fallback was checked instead */
  not_covered: string[];
  checks: Problems;
  stats?: LegStats;
}

interface GswPageState {
  draws: number;
  grabNext: boolean;
  grabbed: string | null;
}

declare global {
  interface Window {
    __gsw: GswPageState;
  }
}

interface Session {
  browser: Browser;
  launched: LaunchedBrowser;
  renderer: ReplayRenderer;
  root: string;
  out: string;
}

interface Mounted {
  page: Page;
  server: HarnessServer;
  renderer: string;
  gpuFormats: string;
  failures: string[];
  /** finished GETs of the resource with this hash */
  fetched(hash: string | null | undefined): number;
  /** Sends the next transaction and resolves when its frame is drawn. */
  send(): Promise<{ seq: number; frame: number } | null>;
}

/** The page of one leg: mounted on the recording's session, nothing sent after it yet. */
async function mount(
  session: Session,
  dir: string,
  recordingDir: string,
  sink: "recording" | "recording-patch",
  canvas2d: boolean,
): Promise<Mounted> {
  const server = new HarnessServer({
    role: "resource",
    staticRoot: session.root,
    evidenceRoot: dir,
    allowedLegNonces: [],
  });
  const store = join(recordingDir, "store", "sha256");
  for (const file of await readdir(store)) {
    const match = /^([0-9a-f]{64})\.[a-z0-9]+$/.exec(file);
    if (match)
      server.setResource(
        `${resourcePath}${match[1]}`,
        await readFile(join(store, file)),
      );
  }
  const recording = await readFile(join(recordingDir, `${sink}.rs2`));
  const { records } = decodeRecording(recording, 24);
  const first = records[0];
  assert.ok(first, "an empty recording");
  const meta = first.meta as unknown as {
    viewport: { presentation_size: [number, number] };
  };
  const [width, height] = meta.viewport.presentation_size;
  const { origin } = await server.start();
  const page = await session.browser.newPage({
    viewport: { width, height },
  });
  const failures: string[] = [];
  page.on("pageerror", (e) => failures.push(String(e)));
  // Counted in the page: a second fetch of a body can come from the HTTP cache.
  const gets = new Map<string, number>();
  page.on("requestfinished", (request) => {
    const { pathname } = new URL(request.url());
    gets.set(pathname, (gets.get(pathname) ?? 0) + 1);
  });
  await page.addInitScript(() => {
    const state = {
      draws: 0,
      grabNext: false,
      grabbed: null as string | null,
    };
    window.__gsw = state;
    addEventListener("gsw-draw", () => {
      state.draws++;
      if (!state.grabNext) return;
      // Still in the draw's task: the drawing buffer holds this frame.
      state.grabNext = false;
      state.grabbed = document.querySelector("canvas")?.toDataURL() ?? null;
    });
    // The first frame after a restored context is the one to read.
    addEventListener(
      "webglcontextrestored",
      () => {
        state.grabNext = true;
      },
      true,
    );
  });
  const messages = new EventEmitter();
  let socket: WebSocketRoute | undefined;
  let hello: { gpu_formats: string } | undefined;
  const url = `${origin.replace(/^http:/, "ws:")}/render-stream`;
  await page.routeWebSocket(url, (ws) => {
    socket = ws;
    ws.onMessage((data) => {
      const control = JSON.parse(String(data));
      if (control.type === "hello") {
        hello = control;
        messages.emit("hello");
      }
      if (control.type === "ack" && control.stage === "submitted")
        messages.emit(String(control.seq));
      if (control.type === "resync") failures.push("the client asked a resync");
    });
  });
  await page.goto(new URL(origin).href);
  let renderer: string;
  if (session.renderer === "gpu") {
    const provenance = await checkBrowserProvenance(
      page,
      session.launched,
      [...BROWSER_LAUNCH_ARGS, ...BACKGROUND_THROTTLING_ARGS],
      { DISPLAY: undefined, WAYLAND_DISPLAY: undefined },
    );
    assert.ok(provenance.ok, provenance.reasons.join("; "));
    renderer = provenance.renderer ?? "";
  } else {
    renderer = await page.evaluate(() => {
      const gl = document.createElement("canvas").getContext("webgl2");
      const info = gl?.getExtension("WEBGL_debug_renderer_info");
      return gl && info
        ? String(gl.getParameter(info.UNMASKED_RENDERER_WEBGL))
        : "";
    });
    assert.match(renderer, /SwiftShader/);
  }
  const connected = once(messages, "hello", {
    signal: AbortSignal.timeout(WAIT_MS),
  });
  await page.evaluate(
    ({ url, origin, size, canvas2d }) => {
      (window as unknown as { __rsc: ClientCheckPage }).__rsc.mount({
        endpoint: {
          url,
          resourceBase: origin,
          protocol: 24,
          token: null,
          presentation: size,
          ...(canvas2d ? { canvas2d: 1 as const } : {}),
        },
        core: {
          glueUrl: "/core/delivery-evidence.js",
          wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
        },
        textureTranscoder: { wasmUrl: "/core/basis_transcoder.wasm" },
        creditWindow: 1,
        resourceHoldMs: 5000,
      });
    },
    { url, origin, size: [width, height] as [number, number], canvas2d },
  );
  await connected;
  assert.ok(socket && hello, "client did not send hello");
  const ws = socket;
  ws.send(
    Buffer.concat([
      recording.subarray(0, first.offset),
      websocketSession(
        recording.subarray(first.offset, first.offset + first.byte_length),
      ),
    ]),
  );
  await page.addStyleTag({
    content: `canvas { width: ${width}px; height: ${height}px; }`,
  });
  // A full sink states the whole state in every transaction, so a receiver can join at one: here
  // the first that offers every encoded variant. The host finishes them some frames after it
  // first names a texture, and a receiver never uploads a texture again for a later variant.
  let at = sink === "recording" ? joinAt(records) : 1;
  // A connection numbers its transactions from 1.
  const skipped = records
    .slice(1, at)
    .filter((r) => r.meta.type === "transaction").length;
  return {
    page,
    server,
    renderer,
    gpuFormats: hello.gpu_formats,
    failures,
    fetched: (hash) => gets.get(`${resourcePath}${hash}`) ?? 0,
    async send() {
      for (;;) {
        const record = records[at++];
        if (!record || record.meta.type === "end") return null;
        const { meta, offset, byte_length } = record;
        let bytes: Buffer = recording.subarray(offset, offset + byte_length);
        if (meta.type !== "transaction") {
          ws.send(bytes);
          continue;
        }
        const seq = (meta.seq as number) - skipped;
        if (skipped > 0)
          bytes = rewriteMeta(bytes, (m) => Object.assign(m, { seq }));
        const ack = once(messages, String(seq), {
          signal: AbortSignal.timeout(WAIT_MS),
        });
        ws.send(bytes);
        await ack.catch(async () => {
          throw new Error(
            `no submitted ack of seq ${seq}: ${[...failures, ...(await failed(page))].join("; ")}`,
          );
        });
        return { seq, frame: meta.frame as number };
      }
    },
  };
}

type Records = ReturnType<typeof decodeRecording>["records"];

/** The first transaction whose textures have every variant the last one's have. */
function joinAt(records: Records): number {
  const variants = (meta: unknown) =>
    new Map(
      (
        meta as { textures?: Array<{ id: number; variants: unknown[] }> }
      ).textures?.map((t) => [t.id, t.variants.length]),
    );
  const last = records.filter((r) => r.meta.type === "transaction").at(-1);
  const final = variants(last?.meta ?? {});
  const at = records.findIndex((r) => {
    if (r.meta.type !== "transaction") return false;
    const found = variants(r.meta);
    return [...final].every(([id, n]) => n === 0 || found.get(id) === n);
  });
  assert.ok(at > 0, "no transaction offers every variant");
  return at;
}

/** One record with its meta changed; its blocks are untouched. */
function rewriteMeta(
  raw: Buffer,
  change: (meta: Record<string, never>) => void,
): Buffer {
  const metaEnd = 8 + raw.readUInt32LE(4);
  const parsed = JSON.parse(raw.subarray(8, metaEnd).toString());
  change(parsed);
  const meta = Buffer.from(JSON.stringify(parsed));
  const prefix = Buffer.alloc(8);
  prefix.writeUInt32LE(4 + meta.length + raw.length - metaEnd);
  prefix.writeUInt32LE(meta.length, 4);
  return Buffer.concat([prefix, meta, raw.subarray(metaEnd)]);
}

// Change only the session's transport metadata. Transaction bytes and resource bodies are the
// capture's own.
export function websocketSession(raw: Buffer): Buffer {
  return rewriteMeta(raw, (meta) => {
    const session = meta as unknown as {
      stream: object;
      resources: { delivery: string };
    };
    Object.assign(session.stream, { transport: "websocket", connection: 1 });
    // Inline payloads travel in the records: their fetch stays `none`.
    if (session.resources.delivery !== "inline")
      Object.assign(session.resources, {
        fetch: "http",
        http_path: resourcePath,
      });
  });
}

/** The spots of a picture whose colour is not the expected one. */
async function wrongSpots(
  page: Page,
  dataUrl: string,
  spots: readonly Spot[],
  tolerance: number,
): Promise<string[]> {
  return page.evaluate(
    async ({ dataUrl, spots, tolerance }) => {
      const image = await createImageBitmap(
        await (await fetch(dataUrl)).blob(),
      );
      const context = new OffscreenCanvas(image.width, image.height).getContext(
        "2d",
      ) as OffscreenCanvasRenderingContext2D;
      context.drawImage(image, 0, 0);
      return spots.flatMap(({ name, x, y, rgb }) => {
        const seen = [...context.getImageData(x, y, 1, 1).data.slice(0, 3)];
        return rgb.every(
          (v, i) => Math.abs(v - (seen[i] as number)) <= tolerance,
        )
          ? []
          : [`${name}: ${JSON.stringify(seen)}, not ${JSON.stringify(rgb)}`];
      });
    },
    { dataUrl, spots: [...spots], tolerance },
  );
}

async function screenshot(page: Page, path: string): Promise<string> {
  const png = await page.locator("canvas").screenshot({ path });
  return `data:image/png;base64,${png.toString("base64")}`;
}

/** Waits for a picture with every spot right: the one on screen, or a later drawn frame's. What is
 * still wrong when no further frame comes. */
async function untilColours(
  page: Page,
  path: string,
  spots: readonly Spot[],
  tolerance: number,
): Promise<string[]> {
  const deadline = Date.now() + WAIT_MS;
  for (;;) {
    const drawn = await page.evaluate(() => window.__gsw.draws);
    const wrong = await wrongSpots(
      page,
      await screenshot(page, path),
      spots,
      tolerance,
    );
    if (wrong.length === 0) return [];
    const more = await page.evaluate(
      ({ drawn, ms }) =>
        new Promise<boolean>((resolve) => {
          if (window.__gsw.draws > drawn) return resolve(true);
          addEventListener("gsw-draw", () => resolve(true), { once: true });
          setTimeout(() => resolve(false), ms);
        }),
      { drawn, ms: Math.max(0, deadline - Date.now()) },
    );
    if (!more) return wrong;
  }
}

/** Loses and restores the context, and returns the first frame drawn after it. */
async function restoredFrame(page: Page): Promise<string | null> {
  const lost = await page.evaluate(() =>
    (window as unknown as { __rsc: ClientCheckPage }).__rsc.loseAndRestore(100),
  );
  assert.ok(lost, "the context cannot be lost");
  await page
    .waitForFunction(() => window.__gsw.grabbed !== null, undefined, {
      timeout: WAIT_MS,
    })
    .catch(() => undefined);
  return page.evaluate(() => window.__gsw.grabbed);
}

async function stats(page: Page) {
  const found = await page.evaluate(() =>
    (window as unknown as { __rsc: ClientCheckPage }).__rsc.stats(),
  );
  assert.ok(found?.residency, "no client stats");
  return found;
}

async function failed(page: Page): Promise<string[]> {
  return page.evaluate(() =>
    (window as unknown as { __rsc: ClientCheckPage }).__rsc.statuses
      .filter((s) => s.kind === "failed")
      .map((s) => JSON.stringify(s)),
  );
}

/** What each fixture texture must be uploaded as, under the formats the context offers. */
function expectedUploads(
  layout: MipLayout,
  delivery: Delivery,
  gpuFormats: string,
): { uploads: Record<string, string>; notCovered: string[] } {
  const families = gpuFormats.split(",");
  const uploads: Record<string, string> = {};
  const notCovered: string[] = [];
  const want = (name: string, encoding: string, offered: boolean) => {
    uploads[name] = offered ? encoding : "decoded";
    if (!offered)
      notCovered.push(`${name}: no ${encoding} in "${gpuFormats}", decoded`);
  };
  for (const { name } of layout.textures) uploads[name] = "decoded";
  want("block", "block", families.includes("s3tc"));
  if (delivery === "astc") want("encoded", "astc", families.includes("astc"));
  else if (delivery === "basis-uastc")
    want(
      "encoded",
      "uastc",
      families.includes("astc") || families.includes("bptc"),
    );
  return { uploads, notCovered };
}

interface Applied {
  uploads: Array<{ id: number; hash: string | null; encoding?: string }>;
}

/** Every fixture texture was uploaded as expected, from the body its entry names for that. */
function uploadProblems(
  found: MipEvidence,
  expected: Record<string, string>,
  applied: Applied,
): string[] {
  const problems: string[] = [];
  for (const [name, encoding] of Object.entries(expected)) {
    const entry = found.textures[name];
    const rows = applied.uploads.filter((u) => u.id === found.ids[name]);
    const hash =
      encoding === "decoded"
        ? entry?.hash
        : entry?.variants.find((v) => v.encoding === encoding)?.hash;
    if (rows.length === 0) problems.push(`${name}: never uploaded`);
    for (const row of rows)
      if (row.encoding !== encoding || row.hash !== hash)
        problems.push(
          `${name}: uploaded ${row.encoding} ${row.hash?.slice(0, 12)}, expected ${encoding} ${hash?.slice(0, 12)}`,
        );
  }
  return problems;
}

async function mipsLeg(
  session: Session,
  run: string,
  layout: MipLayout,
  leg: string,
  delivery: Delivery,
  granted: boolean,
): Promise<LegResult> {
  const dir = join(session.out, leg);
  await mkdir(join(dir, "shots"), { recursive: true });
  const found = await mipEvidence(await loadCapture(run, leg, leg, 0), layout);
  const spots = (late: boolean | null): Spot[] =>
    layout.draws
      .filter((d) => late === null || !!d.late === late)
      .map((d) => ({
        name: d.name,
        x: Math.floor(d.rect[0] + d.rect[2] / 2),
        y: Math.floor(d.rect[1] + d.rect[2] / 2),
        // Without the grant a sampler with a mipmap hint is refused, so its sprite draws its
        // own white texture: what the client drew before the grant existed.
        rgb:
          !granted && d.via === "sampler"
            ? ([255, 255, 255] as Rgb)
            : levelColour(layout, d.texture, granted ? d.level : 0),
      }));
  const client = await mount(
    session,
    dir,
    join(run, leg),
    "recording",
    granted,
  );
  try {
    const { page } = client;
    const { uploads, notCovered } = expectedUploads(
      layout,
      delivery,
      client.gpuFormats,
    );
    while ((await client.send()) !== null);
    const checks: Problems = {};
    const applied: Applied = await page.evaluate(() =>
      JSON.parse(window.__deliveryCore.applied_json_parts()),
    );
    await writeFile(join(dir, "applied.json"), JSON.stringify(applied));
    checks["uploaded-format"] = uploadProblems(found, uploads, applied);
    checks.colours = await untilColours(
      page,
      join(dir, "shots", "final.png"),
      spots(false),
      layout.tolerance,
    );
    // A late texture was drawn plain first: its pixels are gone by the time it wants levels, so it
    // is fetched again and drawn from level 0 until they are there.
    checks.refetch = await untilColours(
      page,
      join(dir, "shots", "late.png"),
      spots(true),
      layout.tolerance,
    );
    const late = new Set(
      layout.draws.filter((d) => d.late).map((d) => d.texture),
    );
    for (const { name } of layout.textures) {
      const encoding = uploads[name];
      const entry = found.textures[name];
      const hash =
        encoding === "decoded"
          ? entry?.hash
          : entry?.variants.find((v) => v.encoding === encoding)?.hash;
      const gets = client.fetched(hash);
      const want = granted && late.has(name) ? 2 : 1;
      if (gets !== want)
        checks.refetch.push(`${name}: ${gets} GETs of its body, not ${want}`);
    }
    const before = await stats(page);
    const restored = await restoredFrame(page);
    checks["context-restore"] = restored
      ? await wrongSpots(page, restored, spots(null), layout.tolerance)
      : ["no frame after the context was restored"];
    if (restored)
      await writeFile(
        join(dir, "shots", "restored.png"),
        Buffer.from(restored.slice(restored.indexOf(",") + 1), "base64"),
      );
    const after = await stats(page);
    // Damage redraw is off, so the newest draw is a whole one: the restored context's.
    const redraw = after.damageFrames?.at(-1);
    const fresh = (redraw?.t ?? 0) > (before.damageFrames?.at(-1)?.t ?? 0);
    checks.client = [...client.failures, ...(await failed(page))];
    if (!fresh) checks.client.push("no draw counted for the restored context");
    const residency = before.residency as NonNullable<typeof before.residency>;
    return {
      leg,
      renderer: client.renderer,
      gpu_formats: client.gpuFormats,
      expected_uploads: uploads,
      not_covered: notCovered,
      checks,
      stats: {
        heapBytes: before.heapBytes,
        glTextureBytes: residency.glTextureBytes,
        decodedTextureBytes: residency.decodedTextureBytes ?? 0,
        blockTextureBytes: residency.blockTextureBytes ?? 0,
        bytes: residency.bytes,
        drawCalls: fresh ? (redraw?.drawCalls ?? null) : null,
      },
    };
  } finally {
    await client.page.close();
    await client.server.stop();
  }
}

interface GlobalsExpected {
  tolerance: number;
  areas: Array<{
    name: string;
    rect: [number, number, number, number];
    rgb: Rgb;
  }>;
}

/** The frame at which early-globals/globals.gd changes only `rs_color`. */
const PATCH_FRAME = 39;
const BEFORE_PATCH: Rgb = [64, 128, 191];

/** The early-load scene's patch sink: its final colours, and one global's before and after the
 * patch that changes only it. */
async function globalsLeg(session: Session, run: string): Promise<LegResult> {
  const leg = "globals-rendered";
  const dir = join(session.out, leg);
  await mkdir(join(dir, "shots"), { recursive: true });
  const expected = JSON.parse(
    await readFile(
      join(run, "projects", "early-globals", "expected.json"),
      "utf8",
    ),
  ) as GlobalsExpected;
  const spots: Spot[] = expected.areas.map(({ name, rect, rgb }) => ({
    name,
    x: rect[0] + Math.floor(rect[2] / 2),
    y: rect[1] + Math.floor(rect[3] / 2),
    rgb,
  }));
  const color = spots.find((s) => s.name === "color");
  assert.ok(color, "expected.json has no color area");
  const client = await mount(
    session,
    dir,
    join(run, leg),
    "recording-patch",
    true,
  );
  try {
    const { page } = client;
    const checks: Problems = { "before-patch": [], "after-patch": [] };
    let patched = false;
    for (;;) {
      const sent = await client.send();
      if (sent === null) break;
      // Every frame is its own transaction: the one before the patch shows the old value.
      if (sent.frame === PATCH_FRAME - 1)
        checks["before-patch"] = await untilColours(
          page,
          join(dir, "shots", "before-patch.png"),
          [{ ...color, rgb: BEFORE_PATCH }],
          expected.tolerance,
        );
      if (sent.frame === PATCH_FRAME) {
        patched = true;
        checks["after-patch"] = await untilColours(
          page,
          join(dir, "shots", "after-patch.png"),
          [color],
          expected.tolerance,
        );
      }
    }
    if (!patched)
      checks["after-patch"] = [`no transaction of frame ${PATCH_FRAME}`];
    checks.colours = await untilColours(
      page,
      join(dir, "shots", "final.png"),
      spots,
      expected.tolerance,
    );
    checks.client = [...client.failures, ...(await failed(page))];
    return {
      leg,
      renderer: client.renderer,
      gpu_formats: client.gpuFormats,
      not_covered: [],
      checks,
    };
  } finally {
    await client.page.close();
    await client.server.stop();
  }
}

/** Replays every leg of `run`, side by side. False when a check failed, or, on SwiftShader, when a
 * wanted format was not covered. */
export async function replayCanvasMips(options: {
  run: string;
  out: string;
  /** the static page with the core beside it */
  root: string;
  renderer: ReplayRenderer;
}): Promise<boolean> {
  const { run, out, root, renderer } = options;
  const layout = JSON.parse(
    await readFile(join(run, "projects", "mips", "mips.json"), "utf8"),
  ) as MipLayout;
  const launched = await launchHarnessBrowser(
    renderer === "swiftshader"
      ? {
          args: [...SABOTAGE_SWIFTSHADER_ARGS, ...BACKGROUND_THROTTLING_ARGS],
        }
      : {},
  );
  const session: Session = {
    browser: launched.browser,
    launched,
    renderer,
    root,
    out,
  };
  const legs: Array<[string, () => Promise<LegResult>]> = [
    ...(
      [
        ["mips-passthrough", "passthrough", true],
        ["mips-astc", "astc", true],
        ["mips-basis-uastc", "basis-uastc", true],
        ["mips-off", "passthrough", false],
      ] as const
    ).map(([leg, delivery, granted]): [string, () => Promise<LegResult>] => [
      leg,
      () => mipsLeg(session, run, layout, leg, delivery, granted),
    ]),
    ["globals-rendered", () => globalsLeg(session, run)],
  ];
  let ok = true;
  const results: LegResult[] = [];
  try {
    const settled = await Promise.allSettled(legs.map(([, start]) => start()));
    for (const [i, outcome] of settled.entries()) {
      const name = (legs[i] as (typeof legs)[number])[0];
      if (outcome.status === "rejected") {
        ok = false;
        console.error(`canvas-mips-replay: ${name} FAIL`, outcome.reason);
        continue;
      }
      const result = outcome.value;
      results.push(result);
      await writeFile(
        join(out, name, "result.json"),
        `${JSON.stringify(result, null, 2)}\n`,
      );
      for (const [check, problems] of Object.entries(result.checks)) {
        if (problems.length > 0) ok = false;
        console.log(
          `canvas-mips-replay: ${name}/${check} ${problems.length > 0 ? `FAIL ${problems.slice(0, 4).join("; ")} (${problems.length})` : "ok"}`,
        );
      }
      for (const missing of result.not_covered)
        console.log(`canvas-mips-replay: ${name} NOT COVERED ${missing}`);
      if (result.not_covered.length > 0 && renderer === "swiftshader")
        ok = false;
    }
  } finally {
    await launched.browser.close();
  }
  await writeFile(
    join(out, "result.json"),
    `${JSON.stringify({ success: ok, renderer, legs: results }, null, 2)}\n`,
  );
  for (const { leg, stats: s } of results)
    if (s) console.log(`canvas-mips-replay: ${leg} ${JSON.stringify(s)}`);
  return ok;
}
