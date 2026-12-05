import { CONTEXT_ATTRIBUTES, EMPTY_STATS, pageClock } from "./client";
import type { RenderStreamBackingInfo } from "./core";
import type { HintEntry } from "./hints";
import { CORE_LOAD_TIMEOUT_MS, loadCore } from "./loader";
import type { PacingObserver, RenderStreamStatus } from "./loop";
import { createOffscreenClient } from "./offscreen-client";
import {
  type Command,
  type Event,
  type FrameSnapshot,
  type Presentation,
  type RenderStreamFallbackReason,
  type RenderStreamWorkerSetup,
  WORKER_PROTOCOL_VERSION,
} from "./worker-protocol";

export type { RenderStreamWorkerSetup } from "./worker-protocol";

interface WorkerScope {
  onmessage: ((event: MessageEvent<Command>) => void) | null;
  postMessage(event: Event, transfer?: Transferable[]): void;
  close(): void;
}

type Client = ReturnType<typeof createOffscreenClient>;
type Observations = Pick<FrameSnapshot, "arrivals" | "slots"> & {
  order: NonNullable<FrameSnapshot["observerOrder"]>;
  draw?: Presentation;
};

function sameBacking(
  a: RenderStreamBackingInfo | null,
  b: RenderStreamBackingInfo | null,
): boolean {
  return (
    a === b ||
    (a !== null &&
      b !== null &&
      a.scale === b.scale &&
      a.backingWidth === b.backingWidth &&
      a.backingHeight === b.backingHeight &&
      a.presentationWidth === b.presentationWidth &&
      a.presentationHeight === b.presentationHeight)
  );
}

const OBSERVATION_FLUSH_MS = 100;
const STATS_INTERVAL_MS = 250;

/** Serve one receiver and one transferred canvas in this dedicated worker. */
export function startRenderStreamWorker<I>(
  setup: RenderStreamWorkerSetup<I>,
): void {
  const scope = globalThis as unknown as WorkerScope;
  let init: Extract<Command, { k: "init" }> | undefined;
  let load: AbortController | undefined;
  let loaded: Awaited<ReturnType<typeof loadCore>> | undefined;
  let client: Client | undefined;
  let lastDrawState: ReturnType<Client["readDrawState"]> | undefined;
  let closed = false;
  let conn = 0;
  let tMs = 0;
  let statsAt = -Infinity;
  let backingInfo: RenderStreamBackingInfo | null = null;
  let hints: readonly HintEntry[] | undefined;
  let gpuTimer = false;
  let batch: Observations = { order: [] };
  let flushTimer: number | undefined;

  function cancelFlush() {
    if (flushTimer !== undefined) pageClock.clearTimeout(flushTimer);
    flushTimer = undefined;
  }

  function takeBatch(): Observations {
    cancelFlush();
    const next = batch;
    batch = { order: [] };
    return next;
  }

  function snapshot(observed: Observations) {
    if (closed || !client) return;
    const { draw, arrivals, slots, order } = observed;
    if (draw) {
      tMs = draw.tMs;
      lastDrawState = { ...client.readDrawState(), seq: draw.newestSeq };
    }
    const state = lastDrawState ?? client.readDrawState();
    const next: FrameSnapshot = { k: "frame", conn, tMs, ...state };
    if (draw && init?.observe.pacing)
      next.present = { seqs: draw.seqs, newestSeq: draw.newestSeq };
    if (arrivals) next.arrivals = arrivals;
    if (slots) next.slots = slots;
    // The common order needs no tags. Missed saver slots can also precede
    // a draw, or interleave with arrivals while a draw is waiting.
    const usualOrder = [
      ...(arrivals?.map(() => "arrival") ?? []),
      ...(next.present ? ["present"] : []),
      ...(slots?.map(() => "slot") ?? []),
    ];
    if (order.some((kind, i) => kind !== usualOrder[i]))
      next.observerOrder = order;

    if (draw) {
      const backing = client.getBackingScale?.() ?? null;
      if (!sameBacking(backingInfo, backing)) {
        backingInfo = backing;
        next.backingInfo = backing;
      }
    }
    if (init?.options.resourceHints) {
      const table = client.hints();
      if (table !== hints) {
        hints = table;
        next.hints = table;
      }
    }
    if (pageClock.now() - statsAt >= STATS_INTERVAL_MS) {
      next.stats = client.stats();
      statsAt = pageClock.now();
    }
    const lat = client.takeLatencyRows();
    if (
      lat &&
      (lat.messages.length || lat.frames.length || lat.gpu_timer !== gpuTimer)
    ) {
      gpuTimer = lat.gpu_timer;
      next.lat = lat;
    }
    scope.postMessage(next);
  }

  function scheduleFlush() {
    flushTimer ??= pageClock.setTimeout(
      () => snapshot(takeBatch()),
      OBSERVATION_FLUSH_MS,
    );
  }

  const observer: PacingObserver = {
    onPresent(draw) {
      if (batch.draw) {
        const previous = takeBatch();
        queueMicrotask(() => snapshot(previous));
      }
      batch.draw = draw;
      if (init?.observe.pacing) batch.order.push("present");
      const drawing = batch;
      cancelFlush();
      // Draw accounting, the first-frame status and the saver slot finish in this task.
      queueMicrotask(() => {
        if (batch === drawing) snapshot(takeBatch());
      });
    },
  };

  function status(status: RenderStreamStatus) {
    if (status.kind === "streaming" && !status.firstFrame) {
      if (batch.order.length) snapshot(takeBatch());
      conn++;
      tMs = 0;
      lastDrawState = undefined;
      backingInfo = null;
      hints = undefined;
    }
    const send = () => {
      if (closed || !client) return;
      statsAt = pageClock.now();
      scope.postMessage({ k: "status", status, stats: client.stats() });
    };
    if (batch.draw) queueMicrotask(send);
    else send();
  }

  function refuse(reason: RenderStreamFallbackReason, detail: string) {
    if (closed) return;
    closed = true;
    loaded = undefined;
    scope.postMessage({ k: "refused", reason, detail });
    scope.close();
  }

  async function prepare(command: Extract<Command, { k: "init" }>) {
    if (init) return;
    init = command;
    if (command.v !== WORKER_PROTOCOL_VERSION) {
      refuse("worker-start", "unsupported receiver worker protocol");
      return;
    }
    load = new AbortController();
    try {
      loaded = await loadCore(command.core, {
        signal: load.signal,
        timeoutMs: command.options.coreLoadTimeoutMs ?? CORE_LOAD_TIMEOUT_MS,
      });
    } catch (error) {
      refuse("worker-core-load", String(error));
      return;
    } finally {
      load = undefined;
    }
    if (closed) {
      loaded = undefined;
      return;
    }
    if (typeof globalThis.requestAnimationFrame !== "function") {
      refuse(
        "worker-no-raf",
        "requestAnimationFrame is unavailable in the receiver worker",
      );
      return;
    }
    try {
      const gl = new OffscreenCanvas(1, 1).getContext(
        "webgl2",
        CONTEXT_ATTRIBUTES,
      );
      if (gl === null) {
        refuse(
          "no-offscreen-webgl2",
          "this browser gives no OffscreenCanvas WebGL2 context",
        );
        return;
      }
      gl.getExtension("WEBGL_lose_context")?.loseContext();
    } catch (error) {
      refuse("no-offscreen-webgl2", String(error));
      return;
    }
    scope.postMessage({
      k: "ready",
      v: WORKER_PROTOCOL_VERSION,
      timeOrigin: performance.timeOrigin,
    });
  }

  function adopt(canvas: OffscreenCanvas) {
    if (!init || !loaded || client) return;
    const command = init;
    if (command.observe.pacing) {
      observer.onTransaction = (arrival) => {
        batch.arrivals ??= [];
        batch.arrivals.push(arrival);
        batch.order.push("arrival");
        scheduleFlush();
      };
    }
    if (command.observe.slots) {
      observer.onSlot = (slot) => {
        batch.slots ??= [];
        batch.slots.push(slot);
        batch.order.push("slot");
        if (!batch.draw) scheduleFlush();
      };
    }
    try {
      setup(command.init as I);
      client = createOffscreenClient(
        {
          ...command.options,
          canvas,
          core: command.core,
          endpoint: command.endpoint,
          layout: () => command.layout,
          latProbe: command.latProbe,
          pacingObserver: observer,
          onStatus: status,
          onHeldFrame: command.observe.heldFrame
            ? (frame) =>
                scope.postMessage({ k: "held-frame", frame }, [
                  frame.rgba.buffer,
                ])
            : undefined,
        },
        loaded,
      );
    } catch (error) {
      closed = true;
      scope.postMessage({
        k: "status",
        status: {
          kind: "failed",
          reason: "receiver-worker",
          detail: String(error),
        },
        stats: EMPTY_STATS,
      });
      scope.close();
    } finally {
      loaded = undefined;
    }
  }

  scope.onmessage = ({ data }) => {
    if (closed) return;
    switch (data.k) {
      case "init":
        void prepare(data);
        break;
      case "canvas":
        adopt(data.canvas);
        break;
      case "layout":
        if (init) init.layout = { css: data.css, dprMilli: data.dprMilli };
        break;
      case "connect":
        client?.connect();
        break;
      case "endpoint":
        client?.setEndpoint(data.endpoint);
        break;
      case "set": {
        if (!client) break;
        switch (data.key) {
          case "setPacing":
            client.setPacing?.(...data.value);
            break;
          case "setFrameCap":
            client.setFrameCap?.(...data.value);
            break;
          case "setStaticParticles":
            client.setStaticParticles?.(...data.value);
            break;
          case "setStaticShaders":
            client.setStaticShaders?.(...data.value);
            break;
          case "setDrawBatching":
            client.setDrawBatching?.(...data.value);
            break;
          case "setDamageRedraw":
            client.setDamageRedraw?.(...data.value);
            break;
          case "setCoverTiles":
            client.setCoverTiles?.(...data.value);
            break;
          case "setBackingScale":
            client.setBackingScale?.(...data.value);
            break;
        }
        break;
      }
      case "visible":
        client?.setVisible(data.visible);
        break;
      case "wake":
        client?.wake?.();
        break;
      case "dispose": {
        const stats = client?.stats() ?? EMPTY_STATS;
        closed = true;
        load?.abort();
        loaded = undefined;
        cancelFlush();
        client?.dispose();
        client = undefined;
        scope.postMessage({ k: "disposed", stats });
        scope.close();
        break;
      }
    }
  };
}
