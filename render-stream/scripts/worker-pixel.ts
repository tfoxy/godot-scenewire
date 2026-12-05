// Run under bench-live-scale.sh --receiver host-only --rx-cmd with --core DIR.
// Bound the fixture with --frames N. Set GRC_LIVE_MAX_CONNECTIONS=2,
// GRC_LIVE_AWAIT_HELLOS=2, and a nonzero GRC_LIVE_AWAIT_HELLO_MS.
// Set GRC_LIVE_HOLD_WINDOWS=N-N so both receivers apply the final frame before End.
import { copyFileSync, mkdirSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import type { Page } from "@playwright/test";
import {
  compareRgbaBuffers,
  describeChannelDelta,
} from "../../packages/browser-harness/src/image-diff";
import sharp from "../../packages/browser-harness/src/sharp";
import type { RenderStreamEndpoint } from "../../packages/render-stream-client/src/endpoint";
import { bundleClientPhone } from "../web/client-phone/bundle";
import type { ClientPhoneApi } from "../web/client-phone/page";
import {
  BACKGROUND_THROTTLING_ARGS,
  BROWSER_LAUNCH_ARGS,
  checkBrowserProvenance,
  HarnessServer,
  launchHarnessBrowser,
} from "./lib/browser-harness";

type PhoneWindow = Window & { __rsc: ClientPhoneApi };

function env(key: string): string {
  const value = process.env[key];
  if (!value) throw new Error(`worker-pixel: ${key} is required`);
  return value;
}

async function takeShot(page: Page) {
  await page.waitForFunction(
    () => {
      const api = (window as unknown as PhoneWindow).__rsc;
      return api.statuses.some(
        (status) => status.kind === "ended" || status.kind === "failed",
      );
    },
    undefined,
    { timeout: 60_000 },
  );
  const shot = await page.evaluate(async () => {
    const api = (window as unknown as PhoneWindow).__rsc;
    const failure = api.statuses.find((s) => s.kind === "failed");
    if (failure) throw new Error(`${failure.reason}: ${failure.detail}`);
    const draws = api.stats()?.draws ?? 0;
    await new Promise((resolve) => setTimeout(resolve, 2000));
    if (draws === 0 || draws !== api.stats()?.draws)
      throw new Error("draws did not stabilize after the stream ended");
    const frame = api.shot();
    if (!frame) throw new Error("stream ended without a shot");
    const { rgba, ...facts } = frame;
    const blocks: string[] = [];
    for (let i = 0; i < rgba.length; i += 0x6000)
      blocks.push(String.fromCharCode(...rgba.subarray(i, i + 0x6000)));
    return {
      ...facts,
      draws,
      applied: api.stats()?.applied,
      mode: api.mode,
      fallbackReason: api.fallbackReason,
      base64: btoa(blocks.join("")),
    };
  });
  const { base64, ...facts } = shot;
  return { ...facts, rgba: Buffer.from(base64, "base64") };
}

async function main() {
  const args = process.argv.slice(2);
  const coreDir = args[0] === "--core" && args[1];
  if (!coreDir || args.length !== 2)
    throw new Error("usage: worker-pixel.ts --core DIR");
  const rxDir = resolve(env("RS_BENCH_RX_DIR"));
  const dir = dirname(rxDir);
  const staticDir = join(rxDir, "static");
  const staticCore = join(staticDir, "core");
  mkdirSync(staticCore, { recursive: true });
  for (const file of [
    "build.json",
    "rs_gsw_wasm_client.js",
    "rs_gsw_wasm_bg.wasm",
  ])
    copyFileSync(join(coreDir, file), join(staticCore, file));
  await bundleClientPhone(staticDir);

  const server = new HarnessServer({
    staticRoot: staticDir,
    evidenceRoot: join(rxDir, "evidence"),
    allowedLegNonces: [],
  });
  const endpoint: RenderStreamEndpoint = {
    url: env("RS_BENCH_WS_URL"),
    resourceBase: env("RS_BENCH_HTTP_ORIGIN"),
    token: null,
    protocol: Number(
      env("RS_BENCH_PROTOCOL"),
    ) as RenderStreamEndpoint["protocol"],
    presentation: [1920, 1080],
  };
  const core = {
    glueUrl: "/core/rs_gsw_wasm_client.js",
    wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
  };

  let launched: Awaited<ReturnType<typeof launchHarnessBrowser>> | undefined;
  try {
    const { origin } = await server.start(Number(env("RS_BENCH_PAGE_PORT")));
    launched = await launchHarnessBrowser();
    const context = await launched.browser.newContext({
      viewport: { width: 1280, height: 720 },
    });
    const [mainPage, workerPage] = await Promise.all([
      context.newPage(),
      context.newPage(),
    ]);
    const pageErrors: string[] = [];
    await Promise.all(
      [mainPage, workerPage].map(async (page, i) => {
        const worker = i === 1;
        page.on("pageerror", (error) =>
          pageErrors.push(`${worker ? "worker" : "main"}: ${error.message}`),
        );
        await page.goto(
          `${origin}/index.html${worker ? "?thread=worker" : ""}`,
        );
        await page.waitForFunction(
          () => (window as unknown as PhoneWindow).__rsc?.ready,
        );
      }),
    );
    await Promise.all(
      [mainPage, workerPage].map((page) =>
        page.evaluate(
          (options) => (window as unknown as PhoneWindow).__rsc.mount(options),
          {
            endpoint,
            core,
            snapshotOnEnd: true,
          },
        ),
      ),
    );
    const [main, worker] = await Promise.all([
      takeShot(mainPage),
      takeShot(workerPage),
    ]);
    const provenance = await checkBrowserProvenance(
      mainPage,
      launched,
      [...BROWSER_LAUNCH_ARGS, ...BACKGROUND_THROTTLING_ARGS],
      { DISPLAY: undefined, WAYLAND_DISPLAY: undefined },
    );
    await Promise.all(
      [mainPage, workerPage].map((page) =>
        page.evaluate(() => (window as unknown as PhoneWindow).__rsc.dispose()),
      ),
    );

    if (main.width !== worker.width || main.height !== worker.height)
      throw new Error("worker-pixel: the shots have different dimensions");

    const images = {
      main: join(dir, "main.png"),
      worker: join(dir, "worker.png"),
      diff: join(dir, "diff.png"),
    };
    await Promise.all(
      (
        [
          [main, images.main],
          [worker, images.worker],
        ] as const
      ).map(([{ rgba, width, height }, path]) =>
        sharp(rgba, { raw: { width, height, channels: 4 } })
          .png()
          .toFile(path),
      ),
    );
    const cmp = await compareRgbaBuffers(main.rgba, worker.rgba, {
      width: main.width,
      height: main.height,
      threshold: 0,
      maxDiffRatio: 0,
      maxChannelDelta: 0,
      diffPath: images.diff,
    });
    let differingBytes = 0;
    for (let i = 0; i < main.rgba.length; i++)
      if (main.rgba[i] !== worker.rgba[i]) differingBytes++;

    function facts({
      mode,
      fallbackReason,
      seq,
      hostFrame,
      width,
      height,
      draws,
      applied,
    }: typeof main) {
      return {
        mode,
        fallback_reason: fallbackReason,
        seq,
        host_frame: hostFrame,
        width,
        height,
        draws,
        applied,
      };
    }
    const result = {
      main: facts(main),
      worker: facts(worker),
      differing_rgba_bytes: differingBytes,
      pixelmatch_mismatched_pixels: cmp.diffPixels ?? null,
      raw_mismatched_pixels: cmp.channelDelta?.differingPixels ?? null,
      max_channel_delta: cmp.channelDelta?.max ?? null,
      channel_detail: cmp.channelDelta
        ? describeChannelDelta(cmp.channelDelta)
        : null,
      page_errors: pageErrors,
      renderer: provenance.renderer,
      images,
    };
    writeFileSync(
      join(dir, "pixel.json"),
      `${JSON.stringify(result, null, 2)}\n`,
    );
    console.log(JSON.stringify(result, null, 2));
    if (!provenance.ok) throw new Error(provenance.reasons.join("; "));
    if (main.mode !== "main" || worker.mode !== "worker")
      throw new Error("worker-pixel: both receiver modes must run");
    if (main.hostFrame !== worker.hostFrame)
      throw new Error("worker-pixel: the shots held different host frames");
    if (pageErrors.length) throw new Error(pageErrors.join("; "));
    if (!cmp.ok || differingBytes !== 0)
      throw new Error(`worker-pixel: ${differingBytes} RGBA bytes differ`);
  } finally {
    await launched?.browser.close();
    await server.stop();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
