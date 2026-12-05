// Run under bench-live-scale.sh --receiver host-only --rx-cmd with --core DIR.
// Bound the fixture with --frames N. Set GRC_LIVE_MAX_CONNECTIONS=2,
// GRC_LIVE_AWAIT_HELLOS=2, and a nonzero GRC_LIVE_AWAIT_HELLO_MS.
// Set GRC_LIVE_HOLD_WINDOWS=N-N so both receivers apply the final frame before End.
// For --extension, set RS_SCALE_NODES and GRC_ITEM_META=groups on the host.
import { copyFileSync, mkdirSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { isDeepStrictEqual, parseArgs } from "node:util";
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
      probe: api.heldProbe(),
      mode: api.mode,
      fallbackReason: api.fallbackReason,
      base64: btoa(blocks.join("")),
    };
  });
  const { base64, ...facts } = shot;
  return { ...facts, rgba: Buffer.from(base64, "base64") };
}

async function checkContext(page: Page) {
  let error: string | null = null;
  try {
    await page.waitForFunction(
      () => (window as unknown as PhoneWindow).__rsc.contextProbe().draws > 0,
      undefined,
      { timeout: 20_000 },
    );
    await page.evaluate(() => {
      const api = (window as unknown as PhoneWindow).__rsc;
      api.testContext("lose-context");
    });
    await page.waitForFunction(
      () =>
        (window as unknown as PhoneWindow).__rsc
          .contextProbe()
          .events.some(({ event }) => event === "lost"),
      undefined,
      { timeout: 10_000 },
    );
    await page.evaluate(async () => {
      const api = (window as unknown as PhoneWindow).__rsc;
      // Hold the loss across several presentation callbacks before restoring.
      await new Promise((resolve) => setTimeout(resolve, 250));
      api.testContext("restore-context");
    });
    await page.waitForFunction(
      () => {
        const { draws, events } = (
          window as unknown as PhoneWindow
        ).__rsc.contextProbe();
        const restore = events.find(({ event }) => event === "restored");
        return restore !== undefined && draws > restore.draws;
      },
      undefined,
      { timeout: 15_000 },
    );
  } catch (failure) {
    error = String(failure);
  }
  const { draws, events } = await page.evaluate(() =>
    (window as unknown as PhoneWindow).__rsc.contextProbe(),
  );
  const [loss, restore] = events;
  const ok =
    error === null &&
    loss?.event === "lost" &&
    restore?.event === "restored" &&
    loss.draws === restore.draws &&
    draws > restore.draws;
  return { ok, events, draws_after: draws, error };
}

function comparePoints(
  count: number,
  main: Awaited<ReturnType<typeof takeShot>>,
  worker: Awaited<ReturnType<typeof takeShot>>,
) {
  const a = main.probe?.samples ?? [];
  const b = worker.probe?.samples ?? [];
  const mismatches = Array.from({ length: count }, (_, i) => i)
    .filter((i) => !a[i] || !b[i] || !isDeepStrictEqual(a[i], b[i]))
    .map((index) => ({ index, main: a[index], worker: b[index] }));
  return {
    count,
    main_count: a.length,
    worker_count: b.length,
    item_hits: a.filter((sample) => sample.answer?.item != null).length,
    mismatches: mismatches.length,
    details: mismatches,
  };
}

async function main() {
  const { values } = parseArgs({
    options: {
      core: { type: "string" },
      extension: { type: "boolean" },
      points: { type: "string" },
      "context-loss": { type: "boolean" },
    },
  });
  const coreDir = values.core;
  const points = Number(values.points ?? 0);
  if (
    !coreDir ||
    (values.points !== undefined &&
      (!Number.isSafeInteger(points) || points < 1))
  )
    throw new Error(
      "usage: worker-pixel.ts --core DIR [--extension] [--points N] [--context-loss]",
    );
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
            overrideExtension: values.extension,
            samplePoints: points,
            observeContext: values["context-loss"],
          },
        ),
      ),
    );
    const [main, worker, contextLoss] = await Promise.all([
      takeShot(mainPage),
      takeShot(workerPage),
      values["context-loss"]
        ? checkContext(workerPage).then((result) => {
            writeFileSync(
              join(dir, "context.json"),
              `${JSON.stringify(result, null, 2)}\n`,
            );
            return result;
          })
        : null,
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
      override_anchors: values.extension
        ? {
            main: main.probe?.anchor ?? null,
            worker: worker.probe?.anchor ?? null,
          }
        : null,
      client_to_game: points ? comparePoints(points, main, worker) : null,
      context_loss: contextLoss,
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
    if (values.extension) {
      for (const shot of [main, worker]) {
        const anchor = shot.probe?.anchor;
        if (!anchor || anchor.seq !== shot.seq)
          throw new Error(
            `worker-pixel: no overridden item on the ${shot.mode} held frame`,
          );
        if (points && shot.probe?.samples[0]?.answer?.item !== anchor.item)
          throw new Error(
            `worker-pixel: ${shot.mode} did not pick the overridden item`,
          );
      }
    }
    if (result.client_to_game?.mismatches)
      throw new Error(
        `worker-pixel: ${result.client_to_game.mismatches} clientToGame samples differ`,
      );
    if (contextLoss && !contextLoss.ok)
      throw new Error(
        "worker-pixel: worker context loss and restore check failed",
      );
  } finally {
    await launched?.browser.close();
    await server.stop();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
