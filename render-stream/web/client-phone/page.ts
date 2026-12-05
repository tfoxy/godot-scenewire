// PHN's phone page (scripts/client-device-check.ts): mounts the render-stream
// client package as a full-screen phone viewer would -- the canvas fills the viewport at the
// presentation's aspect, its backing store at the device pixel ratio -- and exposes
// mount/dispose/stats plus the page-side probes (probe.ts) to the driver. Like web/client-check/,
// it loads the package and nothing of the harness receiver.

import type { HeldFrame } from "../../../packages/render-stream-client/src/held-frame";
import {
  createRenderStreamClient,
  type RenderStreamClient,
  type RenderStreamCore,
  type RenderStreamEndpoint,
  type RenderStreamStatus,
} from "../../../packages/render-stream-client/src/index";
import { carrierTransport } from "../../../packages/render-stream-client/src/transport";
import type { WorkerRenderStreamClient } from "../../../packages/render-stream-client/src/worker-client";
import { delayTransport } from "../../scripts/lib/delay-transport";
import { createGpuLoad } from "../pace-model/gpu-load";
import type { Calibration, Segment } from "../pace-model/probe";
import { type GpuLoadMode, gpuLoadLoop } from "./gpu-load-loop";
import {
  OVERRIDE_PROBE,
  type OverrideAnchor,
  paritySetup,
} from "./parity-extension";
import type { ParityContextEvent } from "./parity-worker";
import { presentationTrace } from "./presentation-trace";
import { probe } from "./probe";

interface Mounted {
  client: RenderStreamClient | null;
  workerClient?: WorkerRenderStreamClient;
  heldFrame?: HeldFrame;
  heldProbe?: ReturnType<typeof sampleHeldFrame>;
  canvas: HTMLCanvasElement;
  loadCanvas: HTMLCanvasElement | null;
  stopLoad: () => void;
  recorder: number;
  drawTimes: number[];
  firstFrameAt: number | null;
  fallbackAt: number | null;
  calibration: Calibration | null;
  presentation: ReturnType<typeof presentationTrace>;
  contextEvents: { event: ParityContextEvent; draws: number }[];
}

let mounted: Mounted | null = null;
const statuses: (RenderStreamStatus & { t: number; mount: number })[] = [];
let mounts = 0;
const heapAtStart: Record<number, number> = {};
const mountAt: Record<number, number> = {};

/** The canvas's CSS box (the viewport, letterboxed to `aspect`) and its backing store. */
function layout(aspect: number, backingScale: number) {
  const vw = window.innerWidth;
  const vh = window.innerHeight;
  const w = Math.min(vw, vh * aspect);
  const h = w / aspect;
  const dpr = window.devicePixelRatio * backingScale;
  return {
    css: [Math.round(w), Math.round(h)] as [number, number],
    backing: [Math.round(w * dpr), Math.round(h * dpr)] as [number, number],
  };
}

function sampleHeldFrame(session: Mounted, count: number) {
  const { client, canvas, workerClient } = session;
  if (!client) return null;
  const anchor =
    workerClient?.published<OverrideAnchor>(OVERRIDE_PROBE) ?? null;
  const rect = canvas.getBoundingClientRect();
  const columns = Math.max(1, Math.ceil(Math.sqrt(count)));
  const rows = Math.ceil(count / columns);
  const samples = Array.from({ length: count }, (_, i) => {
    let x: number;
    let y: number;
    if (i === 0 && anchor) {
      ({ x, y } = client.presentationToCss({
        x: anchor.x,
        y: anchor.y,
        w: 0,
        h: 0,
      }));
    } else if (i === 1) {
      x = rect.left - 1;
      y = rect.top - 1;
    } else {
      x = rect.left + ((i % columns) + 0.5) * (rect.width / columns);
      y = rect.top + (Math.floor(i / columns) + 0.5) * (rect.height / rows);
    }
    return { x, y, answer: client.clientToGame(x, y) };
  });
  return { anchor, samples };
}

const api = {
  ready: true,
  probe,
  get mode() {
    return mounted?.workerClient?.receiverThread() ?? "main";
  },
  get fallbackReason() {
    return mounted?.workerClient?.fallbackReason() ?? null;
  },
  shot() {
    return mounted?.heldFrame ?? null;
  },
  heldProbe() {
    return mounted?.heldProbe ?? null;
  },
  contextProbe() {
    return {
      events: mounted?.contextEvents ?? [],
      draws: mounted?.drawTimes.length ?? 0,
    };
  },
  testContext(op: "lose-context" | "restore-context") {
    mounted?.workerClient?.testContext(op);
  },
  statuses,
  heapAtStart,
  mountAt,
  async mount(o: {
    endpoint: RenderStreamEndpoint;
    core: RenderStreamCore;
    creditWindow?: 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8;
    pacing?: "fidelity" | "balanced" | "saver";
    oneWayMs?: number;
    gpuLoadHz?: number;
    gpuLoadMode?: GpuLoadMode;
    /** PH3: the client's pacing options (undefined: the package's defaults). */
    creditStage?: "submitted" | "applied";
    applyOn?: "frame" | "message";
    holdAtSeq?: number;
    snapshotOnEnd?: boolean;
    overrideExtension?: boolean;
    samplePoints?: number;
    observeContext?: boolean;
    /** 1 = the device pixel ratio (native resolution); < 1 renders smaller and lets CSS scale. */
    backingScale?: number;
  }) {
    if (mounted) throw new Error("already mounted");
    const useWorker =
      new URLSearchParams(location.search).get("thread") === "worker";
    if (useWorker && o.oneWayMs && o.oneWayMs > 0)
      throw new Error(
        "client-phone: oneWayMs is unavailable with the receiver worker",
      );
    const mount = ++mounts;
    const p = o.endpoint.presentation ?? [1920, 1080];
    const box = layout(p[0] / p[1], o.backingScale ?? 1);
    const canvas = document.createElement("canvas");
    canvas.style.width = `${box.css[0]}px`;
    canvas.style.height = `${box.css[1]}px`;
    canvas.width = box.backing[0];
    canvas.height = box.backing[1];
    canvas.style.position = "relative";
    canvas.style.zIndex = "1";
    const session: Mounted = {
      client: null,
      canvas,
      loadCanvas: null,
      stopLoad: () => {},
      recorder: 0,
      drawTimes: [],
      firstFrameAt: null,
      fallbackAt: null,
      calibration: null,
      presentation: presentationTrace(),
      contextEvents: [],
    };
    mounted = session;
    try {
      let loadStreaming = () => {};
      if (o.gpuLoadHz !== undefined) {
        const loadCanvas = document.createElement("canvas");
        session.loadCanvas = loadCanvas;
        loadCanvas.style.cssText =
          "position:fixed;inset:0;width:100%;height:100%;z-index:0";
        loadCanvas.width = Math.round(innerWidth * devicePixelRatio);
        loadCanvas.height = Math.round(innerHeight * devicePixelRatio);
        document.body.append(loadCanvas);
        const gl = loadCanvas.getContext("webgl2", { antialias: false });
        if (!gl)
          throw new Error("client-phone: WebGL2 unavailable for GPU load");
        const load = createGpuLoad(gl);
        session.stopLoad = () =>
          gl.getExtension("WEBGL_lose_context")?.loseContext();
        session.calibration = await load.calibrate(o.gpuLoadHz, {
          sample: (iterations) =>
            new Promise<Segment>((resolve, reject) => {
              if (mounted !== session) {
                reject(new Error("client-phone: mount disposed"));
                return;
              }
              const startMs = performance.now();
              const ts: number[] = [];
              const durationMs: number[] = [];
              let raf = 0;
              const frame = (t: number) => {
                const begin = performance.now();
                load.draw(iterations, t);
                ts.push(t);
                durationMs.push(performance.now() - begin);
                raf = requestAnimationFrame(frame);
              };
              const timer = setTimeout(() => {
                cancelAnimationFrame(raf);
                resolve({
                  startMs,
                  endMs: performance.now(),
                  options: { seconds: 2, draw: "every" },
                  iterations,
                  ts,
                  drew: ts.map(() => 1),
                  durationMs,
                  ping: { postMs: [], delayMs: [] },
                });
              }, 2000);
              session.stopLoad = () => {
                cancelAnimationFrame(raf);
                clearTimeout(timer);
                gl.getExtension("WEBGL_lose_context")?.loseContext();
                reject(new Error("client-phone: calibration disposed"));
              };
              raf = requestAnimationFrame(frame);
            }),
        });
        if (mounted !== session)
          throw new Error("client-phone: mount disposed");
        const iterations = session.calibration.iterations;
        const loop = gpuLoadLoop(
          o.gpuLoadMode ?? "coupled",
          (t) => load.draw(iterations, t),
          () => session.client?.stats().draws ?? 0,
        );
        loadStreaming = () => loop.streaming();
        session.stopLoad = () => {
          loop.stop();
          gl.getExtension("WEBGL_lose_context")?.loseContext();
        };
      }
      // Calibration runs with the load alone. The stream canvas is added afterward.
      document.body.append(canvas);
      mountAt[mount] = performance.now();
      let client: RenderStreamClient | null = null;
      const options: Parameters<typeof createRenderStreamClient>[0] = {
        canvas,
        core: o.core,
        endpoint: o.endpoint,
        ...(o.pacing
          ? { pacing: o.pacing }
          : {
              creditWindow: o.creditWindow,
              creditStage: o.creditStage,
            }),
        ...(o.oneWayMs && o.oneWayMs > 0
          ? {
              transport: delayTransport(
                carrierTransport("websocket"),
                o.oneWayMs,
              ),
            }
          : {}),
        pacingObserver: session.presentation.observer,
        applyOn: o.applyOn,
        holdAtSeq: o.holdAtSeq,
        snapshotOnEnd: o.snapshotOnEnd,
        onHeldFrame:
          o.holdAtSeq !== undefined || o.snapshotOnEnd
            ? (frame) => {
                session.heldFrame = frame;
                if (o.overrideExtension || o.samplePoints) {
                  // Query this draw before the receiver clears its state at stream end.
                  session.heldProbe = sampleHeldFrame(
                    session,
                    o.samplePoints ?? 0,
                  );
                }
              }
            : undefined,
        onStatus: (s) => {
          statuses.push({ ...s, t: performance.now(), mount });
          if (s.kind === "streaming" && !s.firstFrame) {
            session.presentation.connection();
            loadStreaming();
          }
          if (s.kind === "connecting" && heapAtStart[mount] === undefined) {
            const heap = client?.stats().heapBytes ?? 0;
            if (heap > 0) heapAtStart[mount] = heap;
          }
        },
      };
      if (useWorker || o.overrideExtension) {
        // This entry is served separately so the default phone page has no worker imports.
        const {
          createRenderStreamWorkerClient,
        }: typeof import("../../../packages/render-stream-client/src/worker-client") =
          await import(new URL("./worker-client.js", import.meta.url).href);
        if (mounted !== session)
          throw new Error("client-phone: mount disposed");
        session.workerClient = createRenderStreamWorkerClient({
          ...options,
          receiverThread: useWorker ? "worker" : "main",
          pacingObserver: {
            ...session.presentation.observer,
            onPresent(info) {
              session.presentation.observer.onPresent?.(info);
              if (!useWorker) return;
              session.drawTimes.push(info.tMs);
              session.firstFrameAt ??= info.tMs;
              if (session.workerClient?.stats().pacingFallback)
                session.fallbackAt ??= info.tMs;
            },
          },
          worker: () => {
            const entry =
              o.overrideExtension || o.observeContext
                ? "./parity-worker.js"
                : "./receiver-worker.js";
            const worker = new Worker(new URL(entry, import.meta.url), {
              type: "module",
            });
            if (o.observeContext) {
              worker.addEventListener(
                "message",
                (
                  message: MessageEvent<{ parityContext?: ParityContextEvent }>,
                ) => {
                  const { parityContext } = message.data;
                  if (!parityContext) return;
                  message.stopImmediatePropagation();
                  session.contextEvents.push({
                    event: parityContext,
                    draws: session.drawTimes.length,
                  });
                },
              );
            }
            return worker;
          },
          setup: paritySetup,
          init: o.overrideExtension ?? false,
        });
        client = session.workerClient;
      } else {
        client = createRenderStreamClient(options);
      }
      client.connect();
      session.client = client;
      let draws = 0;
      const record = () => {
        const s = client.stats();
        const currentDraws = s.draws ?? 0;
        const t = performance.now();
        if (currentDraws > draws) {
          session.drawTimes.push(t);
          session.firstFrameAt ??= t;
        }
        draws = currentDraws;
        if (s.pacingFallback && session.fallbackAt === null)
          session.fallbackAt = t;
        session.recorder = requestAnimationFrame(record);
      };
      if (!useWorker) session.recorder = requestAnimationFrame(record);
      return box;
    } catch (error) {
      if (mounted === session) api.dispose();
      throw error;
    }
  },
  dispose() {
    if (!mounted) return;
    mounted.client?.dispose();
    cancelAnimationFrame(mounted.recorder);
    mounted.stopLoad();
    mounted.loadCanvas?.remove();
    mounted.canvas.remove();
    mounted = null;
  },
  recording() {
    return mounted
      ? {
          t: performance.now(),
          mountAt: mountAt[mounts],
          drawTimes: [...mounted.drawTimes],
          firstFrameAt: mounted.firstFrameAt,
          fallbackAt: mounted.fallbackAt,
          calibration: mounted.calibration,
          presentation: mounted.presentation.rows(),
        }
      : null;
  },
  stats() {
    return mounted?.client
      ? { ...mounted.client.stats(), t: performance.now() }
      : null;
  },
};

export type ClientPhoneApi = typeof api;
(window as unknown as { __rsc: ClientPhoneApi }).__rsc = api;
