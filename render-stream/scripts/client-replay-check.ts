#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Replay capture fixtures through the production browser client. The delivery
// fixture varies format offers, the particle fixture varies process keys and
// the screen fixture varies automatic copy ordering.

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { EventEmitter, once } from "node:events";
import {
  copyFile,
  mkdir,
  readdir,
  readFile,
  writeFile,
} from "node:fs/promises";
import { basename, dirname, join, resolve } from "node:path";
import { parseArgs } from "node:util";
import type { Page, WebSocketRoute } from "@playwright/test";
import { build } from "esbuild";
import { GPU_EXTENSIONS } from "../../packages/render-stream-client/src/hello";
import type { ClientCheckPage } from "../web/client-check/page";
import {
  BACKGROUND_THROTTLING_ARGS,
  BROWSER_LAUNCH_ARGS,
  checkBrowserProvenance,
  HarnessServer,
  launchHarnessBrowser,
} from "./lib/browser-harness";
import { replayCanvasMips, websocketSession } from "./lib/canvas-mips-replay";
import { unexpectedClientPageInputs } from "./lib/client-page-inputs";
import {
  joinSettleSeqs,
  parseStepLog,
  summarizeRecording,
} from "./lib/gate0-checks";
import type { StatedDelivery } from "./lib/gate8-delivery-checks";
import { decodeRecording } from "./lib/render-stream-2";

declare global {
  interface Window {
    __deliveryCore: { applied_json_parts(): string };
  }
}

const resourcePath = "/resources/";
const repo = resolve(import.meta.dirname, "../..");
/** `--canvas2d` replays a golden that carries its own payloads and draws: it needs no capture. */
const canvas2dGolden = join(
  repo,
  "render-stream/protocol/golden-24/canvas2d/canvas2d-inline.rs24",
);

/** The distinct colours of a screenshot: one means nothing was drawn. */
async function colours(page: Page, png: Buffer): Promise<number> {
  return page.evaluate(async (data) => {
    const image = await createImageBitmap(
      await (await fetch(`data:image/png;base64,${data}`)).blob(),
    );
    const context = new OffscreenCanvas(image.width, image.height).getContext(
      "2d",
    ) as OffscreenCanvasRenderingContext2D;
    context.drawImage(image, 0, 0);
    const pixels = context.getImageData(0, 0, image.width, image.height).data;
    return new Set(new Uint32Array(pixels.buffer)).size;
  }, png.toString("base64"));
}

async function main(): Promise<void> {
  const { values } = parseArgs({
    options: {
      source: { type: "string" },
      core: { type: "string" },
      particles: { type: "boolean" },
      screen: { type: "boolean" },
      multimesh: { type: "boolean" },
      "canvas-group": { type: "boolean" },
      "float-textures": { type: "boolean" },
      viewports: { type: "boolean" },
      canvas2d: { type: "boolean" },
      // A canvas inputs runner's out directory: its mip level and early globals legs.
      "canvas-mips": { type: "boolean" },
      renderer: { type: "string", default: "swiftshader" },
      mask: { type: "string", default: "s3tc,bptc,rgtc" },
    },
  });
  assert.ok(values.source, "client-replay-check: --source is required");
  const { particles, screen, multimesh, viewports, canvas2d } = values;
  const canvasGroup = values["canvas-group"];
  const floatTextures = values["float-textures"];
  const canvasMips = values["canvas-mips"];
  const { renderer } = values;
  assert.ok(
    renderer === "swiftshader" ||
      renderer === "gpu" ||
      (renderer === "phone" && canvasMips),
    "--renderer",
  );
  const fixtures = (
    [
      {
        enabled: particles,
        name: "g8pt/ptc",
        capture: "capture",
        protocol: 24,
      },
      {
        enabled: screen,
        name: "screen",
        capture: "capture",
        protocol: 24,
      },
      { enabled: multimesh, name: "g8mm", capture: "capture", protocol: 24 },
      {
        enabled: canvasGroup,
        name: "g8cg",
        capture: "capture",
        protocol: 24,
      },
      {
        enabled: floatTextures,
        name: "g8f",
        capture: "capture",
        protocol: 24,
      },
      {
        enabled: viewports,
        name: "g8vp",
        capture: "born/capture",
        protocol: 24,
      },
      { enabled: canvas2d, name: "canvas2d", capture: "", protocol: 24 },
      { enabled: canvasMips, name: "", capture: "", protocol: 24 },
    ] as const
  ).filter(({ enabled }) => enabled);
  assert.ok(fixtures.length <= 1, "choose at most one replay fixture");
  const selected = fixtures[0] ?? {
    name: "g8kp",
    capture: "capture",
    protocol: 24 as const,
  };
  const { protocol } = selected;
  const fixture = join(resolve(values.source), selected.name);
  const capture = join(fixture, selected.capture);
  const out = join(fixture, "client-run");
  const perturbed = join(fixture, "sabotage-perturb-instance", "capture");

  const core = resolve(values.core ?? join(fixture, "client-core"));
  if (!values.core) {
    await mkdir(out, { recursive: true });
    execFileSync(
      "bash",
      [join(repo, "packages/render-stream-client/scripts/build-web.sh"), core],
      { stdio: "inherit" },
    );
  }
  const root = join(out, "static");
  await mkdir(join(root, "core"), { recursive: true });
  const pageDir = join(repo, "render-stream/web/client-check");
  await copyFile(join(pageDir, "index.html"), join(root, "index.html"));
  await writeFile(join(root, "favicon.ico"), "");
  for (const file of [
    "build.json",
    "rs_gsw_wasm_client.js",
    "rs_gsw_wasm_bg.wasm",
    ...(canvasMips ? ["basis_transcoder.wasm", "basis-worker.js"] : []),
  ])
    await copyFile(join(core, file), join(root, "core", file));
  // Ask the production core to retain its upload rows for the independent D3
  // judge. The client still constructs, drives and disposes the core.
  await writeFile(
    join(root, "core", "delivery-evidence.js"),
    `
export { RENDER_STREAM_CLIENT_GLUE } from "./rs_gsw_wasm_client.js";
import createGlue from "./rs_gsw_wasm_client.js";
export default function () {
  const glue = createGlue();
  glue.GswRs = class extends glue.GswRs {
    constructor(canvas, options) {
      const o = JSON.parse(options);
      delete o.log;
      const sabotage = new URL(location.href).searchParams.get("sabotage");
      if (sabotage) o.sabotage = [sabotage];
      super(canvas, JSON.stringify(o));
      window.__deliveryCore = this;
    }
    draw() {
      const result = super.draw();
      dispatchEvent(new Event("gsw-draw"));
      return result;
    }
  };
  return glue;
}
`,
  );
  const bundle = await build({
    entryPoints: [join(pageDir, "page.ts")],
    bundle: true,
    format: "esm",
    conditions: ["development"],
    outfile: join(root, "page.js"),
    metafile: true,
  });
  assert.deepEqual(
    unexpectedClientPageInputs(Object.keys(bundle.metafile.inputs), pageDir),
    [],
  );

  if (canvasMips) {
    // Its own browser and servers: the legs run side by side.
    if (!(await replayCanvasMips({ run: fixture, out, root, renderer })))
      process.exitCode = 1;
    return;
  }

  const server = new HarnessServer({
    role: "resource",
    staticRoot: root,
    evidenceRoot: out,
    allowedLegNonces: [],
  });
  const sabotageEnabled = process.env.RS_SABOTAGE_TIER !== "skip";
  const captures = [capture];
  if (multimesh && sabotageEnabled) captures.push(perturbed);
  if (canvasGroup) captures.push(join(fixture, "late/capture"));
  if (floatTextures) captures.push(join(fixture, "client-plain-capture"));
  if (viewports)
    for (const leg of ["born-rendered", "late", "late-rendered"])
      captures.push(join(fixture, leg, "capture"));
  if (canvas2d) captures.length = 0;
  for (const dir of captures) {
    const store = join(dir, "store", "sha256");
    for (const file of await readdir(store)) {
      const match = /^([0-9a-f]{64})\.[a-z0-9]+$/.exec(file);
      if (match)
        server.setResource(
          `${resourcePath}${match[1]}`,
          await readFile(join(store, file)),
        );
    }
  }
  const { origin } = await server.start();
  try {
    const launched = await launchHarnessBrowser();
    try {
      const defaultLegs = multimesh
        ? ([
            ["client", false, ""],
            ["client-patch", false, ""],
            ["sabotage-no-flipbook", false, "no-flipbook"],
            ["sabotage-undrawn-multimesh", false, "undrawn-multimesh"],
            [
              "sabotage-ignore-identity-transform",
              false,
              "ignore-identity-transform",
            ],
            ["sabotage-perturb-instance", false, "perturb-instance"],
          ] as const)
        : screen
          ? ([
              ["client", false, ""],
              ["client-patch", false, ""],
              [
                "sabotage-screen-copy-per-reader",
                false,
                "screen-copy-per-reader",
              ],
            ] as const)
          : particles
            ? ([
                ["client", false, ""],
                ["sabotage-shared-process-key", false, "shared-process-key"],
              ] as const)
            : ([
                ["client", false, ""],
                ["client-masked", true, ""],
                ["sabotage-ignore-format-mask", true, "ignore-format-mask"],
              ] as const);
      type Leg = readonly [
        name: string,
        masked: boolean,
        sabotage: string,
        recordingCapture?: string,
      ];
      const legs: readonly Leg[] = canvas2d
        ? [["client", false, ""]]
        : canvasGroup
          ? [
              ["client", false, ""],
              ["client-patch", false, ""],
              ["client-late", false, "", "late/capture"],
              ["sabotage-drop-canvas-group", false, "drop-canvas-group"],
              ["sabotage-full-backbuffer-copy", false, "full-backbuffer-copy"],
            ]
          : floatTextures
            ? [
                ["client", false, ""],
                ["client-patch", false, ""],
                ["client-plain", false, "", "client-plain-capture"],
              ]
            : viewports
              ? captures.map((dir) => {
                  const leg = basename(dirname(dir));
                  return [leg, false, "", `${leg}/capture`] as const;
                })
              : defaultLegs;
      for (const [leg, masked, sabotage, recordingCapture] of legs) {
        const dir = join(out, leg);
        await mkdir(join(dir, "shots"), { recursive: true });
        if (sabotage && !sabotageEnabled) {
          await writeFile(
            join(dir, "skipped-by-tier.txt"),
            "skipped-by-tier: RS_SABOTAGE_TIER=skip\n",
          );
          continue;
        }
        const page = await launched.browser.newPage({
          viewport: { width: 640, height: 360 },
        });
        try {
          page.on("pageerror", (e) => console.error(e));
          const extensions = masked
            ? GPU_EXTENSIONS.filter(([family]) =>
                values.mask?.split(",").includes(family),
              ).map(([, ext]) => ext)
            : [];
          const url = `${origin.replace(/^http:/, "ws:")}/render-stream`;
          const messages = new EventEmitter();
          let socket: WebSocketRoute | undefined;
          let hello: StatedDelivery | undefined;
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
              if (control.type === "resync")
                console.error("client requested resync", control);
            });
          });
          const pageUrl = new URL(origin);
          if (
            sabotage &&
            sabotage !== "ignore-format-mask" &&
            sabotage !== "perturb-instance"
          )
            pageUrl.searchParams.set("sabotage", sabotage);
          await page.goto(pageUrl.href);
          const provenance = await checkBrowserProvenance(
            page,
            launched,
            [...BROWSER_LAUNCH_ARGS, ...BACKGROUND_THROTTLING_ARGS],
            { DISPLAY: undefined, WAYLAND_DISPLAY: undefined },
          );
          await writeFile(
            join(dir, "provenance.json"),
            JSON.stringify(provenance, null, 2),
          );
          assert.ok(provenance.ok, provenance.reasons.join("; "));

          await page.evaluate(
            ({ extensions, mask, sabotage }) => {
              if (sabotage) {
                // Keep every GPU format available to selection and uploads, but
                // send the same format offer as the masked leg.
                const send = WebSocket.prototype.send;
                WebSocket.prototype.send = function (data) {
                  if (typeof data === "string") {
                    const control = JSON.parse(data);
                    if (control.type === "hello") {
                      const remaining = control.gpu_formats
                        .split(",")
                        .filter((family: string) => !mask.includes(family));
                      control.gpu_formats = remaining.join(",") || "none";
                      if (!remaining.length)
                        control.texture_encodings = "decoded";
                      data = JSON.stringify(control);
                    }
                  }
                  return send.call(this, data);
                };
                return;
              }
              const proto = WebGL2RenderingContext.prototype;
              const supported = proto.getSupportedExtensions;
              const getExtension = proto.getExtension;
              proto.getSupportedExtensions = function () {
                return (
                  supported
                    .call(this)
                    ?.filter((ext) => !extensions.includes(ext)) ?? null
                );
              };
              proto.getExtension = function (name: string) {
                return extensions.includes(name)
                  ? null
                  : Reflect.apply(getExtension, this, [name]);
              };
            },
            {
              extensions,
              mask: values.mask.split(","),
              sabotage: sabotage === "ignore-format-mask",
            },
          );

          const connected = once(messages, "hello", {
            signal: AbortSignal.timeout(15_000),
          });
          await page.evaluate(
            ({
              url,
              origin,
              protocol,
              canvas2d,
            }: {
              url: string;
              origin: string;
              protocol: 24;
              canvas2d: boolean;
            }) => {
              (window as unknown as { __rsc: ClientCheckPage }).__rsc.mount({
                endpoint: {
                  url,
                  resourceBase: origin,
                  protocol,
                  token: null,
                  presentation: [640, 360],
                  ...(canvas2d ? { canvas2d: 1 as const } : {}),
                },
                core: {
                  glueUrl: "/core/delivery-evidence.js",
                  wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
                },
                creditWindow: 1,
                resourceHoldMs: 5000,
              });
            },
            { url, origin, protocol, canvas2d: canvas2d === true },
          );
          await connected;
          assert.ok(socket && hello, "client did not send hello");
          const damaged = sabotage === "perturb-instance";
          const captureDir = recordingCapture
            ? join(fixture, recordingCapture)
            : damaged
              ? perturbed
              : capture;
          const sink =
            leg === "client-patch" || damaged ? "recording-patch" : "recording";
          const path = canvas2d
            ? canvas2dGolden
            : join(captureDir, `${sink}.rs${screen ? 2 : protocol}`);
          const recording = await readFile(path);
          const { records } = decodeRecording(recording, protocol);
          const frames = new Map<number | null, string>();
          if (canvas2d) {
            for (const { meta } of records)
              if (meta.type === "transaction" && meta.seq !== null)
                frames.set(meta.seq, `seq-${meta.seq}`);
          } else {
            const steps = parseStepLog(
              await readFile(join(captureDir, "steps.jsonl"), "utf8"),
            );
            const transactions = summarizeRecording(
              path,
              recording,
            ).transactions;
            const shots = joinSettleSeqs(steps, transactions);
            assert.ok(shots.ok, shots.problems.join("; "));
            for (const { seq, step } of shots.entries)
              frames.set(seq, `step-${step}`);
            if (multimesh) {
              for (const { step, settle_frame } of shots.entries) {
                const previous = transactions.find(
                  ({ meta }) => meta.frame === settle_frame - 1,
                );
                assert.ok(
                  previous,
                  `step ${step}: no transaction before frame ${settle_frame}`,
                );
                frames.set(previous.meta.seq, `step-${step}-prev`);
              }
            }
          }
          const session = records[0];
          socket.send(
            Buffer.concat([
              recording.subarray(0, session.offset),
              websocketSession(
                recording.subarray(
                  session.offset,
                  session.offset + session.byte_length,
                ),
              ),
            ]),
          );
          await page.addStyleTag({
            content: "canvas { width: 640px; height: 360px; }",
          });
          for (const { meta, offset, byte_length } of records.slice(1)) {
            if (meta.type === "end") break;
            const ack =
              meta.type === "transaction"
                ? once(messages, String(meta.seq), {
                    signal: AbortSignal.timeout(15_000),
                  })
                : undefined;
            socket.send(recording.subarray(offset, offset + byte_length));
            await ack;
            if (meta.type === "transaction" && frames.has(meta.seq))
              await page.locator("canvas").screenshot({
                path: join(dir, "shots", `${frames.get(meta.seq)}.png`),
              });
          }
          if (canvas2d) {
            const statuses = await page.evaluate(
              () =>
                (window as unknown as { __rsc: ClientCheckPage }).__rsc
                  .statuses,
            );
            assert.ok(
              !statuses.some((x) => x.kind === "failed"),
              JSON.stringify(statuses),
            );
            const shot = await page.locator("canvas").screenshot();
            assert.ok((await colours(page, shot)) > 1, "nothing was drawn");
          }
          const evidence = await page.evaluate(() =>
            JSON.parse(window.__deliveryCore.applied_json_parts()),
          );
          const { texture_encodings, gpu_formats } = hello as StatedDelivery;
          await writeFile(
            join(dir, "applied.json"),
            JSON.stringify(
              {
                ...evidence,
                receiver: {
                  texture_delivery: {
                    texture_encodings,
                    gpu_formats,
                    bc_aligned_only: true,
                  },
                },
              },
              null,
              2,
            ),
          );
          await writeFile(join(dir, "exit-code.txt"), "0\n");
          console.log(`client-replay-check: ${leg} exit 0 (${gpu_formats})`);
        } catch (error) {
          await writeFile(join(dir, "exit-code.txt"), "1\n");
          console.error(`client-replay-check: ${leg}`, error);
          console.error(
            await page
              .evaluate(
                () =>
                  (window as unknown as { __rsc?: ClientCheckPage }).__rsc
                    ?.statuses,
              )
              .catch(() => undefined),
          );
          process.exitCode = 1;
        } finally {
          await page.close();
        }
      }
    } finally {
      await launched.browser.close();
    }
  } finally {
    await server.stop();
  }
}

main().catch((error: unknown) => {
  console.error("client-replay-check:", error);
  process.exitCode = 1;
});
