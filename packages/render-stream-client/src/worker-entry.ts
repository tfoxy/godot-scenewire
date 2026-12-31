import { EMPTY_STATS, pageClock, webglContextAttributes } from "./client";
import type { RenderStreamBackingInfo } from "./core";
import {
  type Affine2D,
  BATCH_QUERY,
  type BatchItemQuery,
  type EffectiveTransformMemo,
  IDENTITY,
  ITEM_ROW_STRIDE,
  ITEM_WALK_LIMIT,
  type ItemAncestryQuery,
  type ItemQuery,
  mulAffine,
  mulAffineInto,
  QUERY_ANCESTRY,
  queryEpoch,
  queryItemRows,
  type RenderStreamExtension,
} from "./extensions";
import type { HintEntry } from "./hints";
import { CORE_LOAD_TIMEOUT_MS, loadCore } from "./loader";
import type { PacingObserver, RenderStreamStatus } from "./loop";
import { createOffscreenClient } from "./offscreen-client";
import { ParentEdges, type ParentEdgesView } from "./parent-edges";
import { pickCandidates } from "./pick-walk";
import {
  describePointerTarget,
  POINTER_TARGET_ANNOTATION,
  POINTER_TARGET_SOURCE,
  pointerTargetKey,
  type WorkerPointerTargetSource,
} from "./pointer-targets";
import {
  type PublishFrame,
  publishFrame,
  SplitExtensionHost,
} from "./split-extension";
import {
  type Command,
  type Event,
  type FrameSnapshot,
  type Presentation,
  type RenderStreamFallbackReason,
  type RenderStreamWorkerSetup,
  WORKER_PROTOCOL_VERSION,
} from "./worker-protocol";

export type { PublishFrame, SplitExtension } from "./split-extension";
export type { RenderStreamWorkerSetup } from "./worker-protocol";

interface WorkerScope {
  onmessage: ((event: MessageEvent<Command>) => void) | null;
  postMessage(event: Event, transfer?: Transferable[]): void;
  close(): void;
}

type Client = ReturnType<typeof createOffscreenClient>;
type DrawState = ReturnType<Client["readDrawState"]>;
type Observations = Pick<
  FrameSnapshot,
  "arrivals" | "slots" | "pick" | "annotations" | "published"
> & {
  order: NonNullable<FrameSnapshot["observerOrder"]>;
  draw?: Presentation;
  state?: DrawState;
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
const ANNOTATION_OBSERVER_ID = "scenewire.annotationObserver";

function candidateParents(
  candidates: readonly number[],
  query: ItemQuery,
  out: ParentEdges,
): void {
  if ((query as ItemAncestryQuery)[QUERY_ANCESTRY]?.(candidates, out)) return;
  out.begin();
  for (let i = 0; i < candidates.length; i++) {
    let id: number | null = candidates[i];
    for (
      let depth = 0;
      id !== null && depth < ITEM_WALK_LIMIT && !out.has(id);
      depth++
    ) {
      const parent = query.parent(id);
      out.set(id, parent);
      id = parent;
    }
  }
}

function sameParents(
  previous: ParentEdgesView,
  current: ParentEdgesView,
): boolean {
  const size = current.size;
  if (previous.size !== size) return false;
  for (let i = 0; i < size; i++) {
    const id = current.keyAt(i);
    if (previous.get(id) !== current.get(id)) return false;
  }
  return true;
}

function sameTransform(a: Affine2D, b: Affine2D): boolean {
  for (let i = 0; i < 6; i++) if (a[i] !== b[i]) return false;
  return true;
}

/** Serve one receiver and one transferred canvas in this dedicated worker. */
export function startRenderStreamWorker<I>(
  setup: RenderStreamWorkerSetup<I>,
): void {
  const scope = globalThis as unknown as WorkerScope;
  let init: Extract<Command, { k: "init" }> | undefined;
  let load: AbortController | undefined;
  let loaded: Awaited<ReturnType<typeof loadCore>> | undefined;
  let client: Client | undefined;
  let echoStreamId: string | null = null;
  let lastDrawState: DrawState | undefined;
  let split: SplitExtensionHost | undefined;
  let extensionSource: WorkerPointerTargetSource | undefined;
  let candidates: number[] = [];
  let annotationsDirty = false;
  let checkedEpoch: number | null = null;
  let checkedCandidates = candidates;
  let checkedParents = new ParentEdges();
  let spareParents = new ParentEdges();
  let checkedParentsHandedOut = false;
  let comparedRevision: number | null = null;
  // A target's query transform T is valid while both the epoch and pick snapshot hold.
  // The snapshot carries the backing ratio, which can change T at a held epoch.
  const targetQueryTransforms = new Map<number, [...Affine2D]>();
  let targetQueryRows: Float64Array | undefined;
  // Keep the recorded targets in insertion order for both the batch and the compare.
  const targetIds: number[] = [];
  const targetProduct: [...Affine2D] = [0, 0, 0, 0, 0, 0];
  let pointerTargetTransforms: Map<number, Affine2D> | undefined;
  let recordedTargetHasNaN = false;
  let compareQuery: ItemQuery | undefined;
  let compareParents = checkedParents;
  let effectiveMemo: EffectiveTransformMemo | undefined;
  const compareParent = (id: number) => {
    const parent = compareParents.get(id);
    return parent === undefined ? (compareQuery?.parent(id) ?? null) : parent;
  };
  let closed = false;
  let conn = 0;
  let drawnConn = 0;
  let tMs = 0;
  let statsAt = -Infinity;
  let backingInfo: RenderStreamBackingInfo | null = null;
  let hints: readonly HintEntry[] | undefined;
  let hintsQueued = false;
  let gpuTimer = false;
  let warnedPickSize = false;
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

  function takeHints() {
    if (!init?.options.resourceHints || !client) return;
    const table = client.hints();
    if (table === hints) return;
    hints = table;
    return table;
  }

  function hintsChanged() {
    if (hintsQueued) return;
    hintsQueued = true;
    queueMicrotask(() => {
      hintsQueued = false;
      if (closed || batch.draw) return; // A pending draw carries the new table.
      const table = takeHints();
      if (table) scope.postMessage({ k: "hints", conn, hints: table });
    });
  }

  function takeLatency(final = false) {
    const lat = client?.takeLatencyRows(final);
    if (
      !lat ||
      (!lat.messages.length && !lat.frames.length && lat.gpu_timer === gpuTimer)
    )
      return;
    gpuTimer = lat.gpu_timer;
    return lat;
  }

  function snapshot(observed: Observations) {
    if (closed || !client) return;
    const { draw, arrivals, slots, order, pick, annotations, published } =
      observed;
    if (draw) {
      tMs = draw.tMs;
      lastDrawState = observed.state;
      drawnConn = conn;
    }
    const state = lastDrawState ?? client.readDrawState();
    const next: FrameSnapshot = {
      k: "frame",
      conn: lastDrawState ? drawnConn : conn,
      tMs,
      ...state,
    };
    if (draw && init?.observe.pacing)
      next.present = { seqs: draw.seqs, newestSeq: draw.newestSeq };
    if (arrivals) next.arrivals = arrivals;
    if (slots) next.slots = slots;
    if (annotations) next.annotations = annotations;
    if (published) next.published = published;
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
    const table = takeHints();
    if (table) next.hints = table;
    if (pageClock.now() - statsAt >= STATS_INTERVAL_MS) {
      next.stats = client.stats();
      statsAt = pageClock.now();
    }
    const lat = takeLatency();
    if (lat) next.lat = lat;
    if (pick) {
      const bytes = pick.u32.byteLength + pick.f32.byteLength;
      if (!warnedPickSize && bytes > 256 * 1024) {
        warnedPickSize = true;
        console.warn(
          "render-stream worker pick snapshot exceeds 256 KiB",
          bytes,
        );
      }
      next.pick = pick;
      scope.postMessage(next, [pick.u32.buffer, pick.f32.buffer]);
    } else scope.postMessage(next);
  }

  function scheduleFlush() {
    flushTimer ??= pageClock.setTimeout(
      () => snapshot(takeBatch()),
      OBSERVATION_FLUSH_MS,
    );
  }

  function targetQueryTransform(query: ItemQuery, id: number): Affine2D {
    let xf = targetQueryTransforms.get(id);
    if (xf === undefined) {
      xf = [...(query.transform(id) ?? IDENTITY)];
      targetQueryTransforms.set(id, xf);
    }
    return xf;
  }

  function annotateChanged(
    host: SplitExtensionHost,
    frame: PublishFrame,
    source: WorkerPointerTargetSource,
  ) {
    // The epoch includes item changes outside the candidate ancestry.
    const epoch = queryEpoch(frame.query);
    // A changed pick snapshot replaces the candidate array even if its ids match.
    const pickChanged = candidates !== checkedCandidates;
    const refreshQuery =
      pickChanged || epoch === null || epoch !== checkedEpoch;
    const parents = refreshQuery ? spareParents : checkedParents;
    if (refreshQuery) candidateParents(candidates, frame.query, parents);
    const parentsChanged =
      refreshQuery &&
      !annotationsDirty &&
      !sameParents(checkedParents, parents);

    // A NaN in the recorded transform always compares unequal, even on a held epoch.
    let targetsMoved = recordedTargetHasNaN;
    if (pointerTargetTransforms) {
      const revision = source.overridesRevision();
      if (
        targetIds.length !== 0 &&
        (refreshQuery || revision !== comparedRevision)
      ) {
        if (refreshQuery || targetQueryTransforms.size === 0) {
          const rows = queryItemRows(frame.query, targetIds, targetQueryRows);
          targetQueryRows = rows;
          for (let k = 0; k < targetIds.length; k++) {
            const id = targetIds[k];
            const b = k * ITEM_ROW_STRIDE;
            let xf = targetQueryTransforms.get(id);
            if (xf === undefined) {
              xf = [0, 0, 0, 0, 0, 0];
              targetQueryTransforms.set(id, xf);
            }
            const hasTransform = rows[b + 2] !== 0;
            for (let i = 0; i < 6; i++)
              xf[i] = hasTransform ? rows[b + 3 + i] : IDENTITY[i];
          }
        }
        if (compareQuery !== frame.query) {
          effectiveMemo = (frame.query as BatchItemQuery)[
            BATCH_QUERY
          ]?.createEffectiveMemo?.(compareParent);
          compareQuery = frame.query;
        }
        compareParents = parents;
        effectiveMemo?.reset();
        const effective =
          effectiveMemo?.effective ?? source.memoizedEffective(compareParent);
        targetsMoved = false;
        for (let k = 0; k < targetIds.length; k++) {
          const id = targetIds[k];
          // Each id was recorded alongside its product.
          const previous = pointerTargetTransforms.get(id) as Affine2D;
          mulAffineInto(
            targetProduct,
            effective(id),
            targetQueryTransform(frame.query, id),
          );
          if (!sameTransform(targetProduct, previous)) {
            targetsMoved = true;
            if (!pickChanged) break;
          }
        }
      }
      comparedRevision = revision;
    }

    // Keep the previous inputs until comparison succeeds so a failed batch is retried.
    if (refreshQuery) {
      checkedEpoch = epoch;
      checkedCandidates = candidates;
      spareParents = checkedParentsHandedOut
        ? new ParentEdges()
        : checkedParents;
      checkedParents = parents;
      checkedParentsHandedOut = false;
    }
    if (!annotationsDirty && !targetsMoved && !parentsChanged) return;
    annotationsDirty = false;
    recordedTargetHasNaN = false;
    targetIds.length = 0;
    pointerTargetTransforms?.clear();
    // An annotator can retain its query, so these edges must stay stable.
    checkedParentsHandedOut = true;
    const annotations = host.annotate(candidates, frame, checkedParents);
    for (const id of targetQueryTransforms.keys())
      if (!pointerTargetTransforms?.has(id)) targetQueryTransforms.delete(id);
    return annotations;
  }

  const observer: PacingObserver = {
    onPresent(draw) {
      if (batch.draw) {
        const previous = takeBatch();
        // The previous draw's accounting has finished before this present.
        if (client && previous.state)
          previous.state.seq = client.readDrawState().seq;
        queueMicrotask(() => snapshot(previous));
      }
      batch.draw = draw;
      batch.state = client?.readDrawState();
      const hits = init?.observe.hits === true;
      if (hits) batch.pick = client?.pickSnapshot() ?? undefined;
      if (split && extensionSource) {
        const annotate = hits && split.hasAnnotators;
        if (annotate && batch.pick) {
          candidates = pickCandidates(batch.pick);
          annotationsDirty = true;
        }
        if (annotate || split.hasPublishers) {
          const frame = publishFrame(extensionSource, draw.newestSeq, draw.tMs);
          if (frame) {
            if (split.hasPublishers) batch.published = split.publish(frame);
            if (annotate)
              batch.annotations = annotateChanged(
                split,
                frame,
                extensionSource,
              );
          }
        }
      }
      if (init?.observe.pacing) batch.order.push("present");
      const drawing = batch;
      cancelFlush();
      // Draw accounting, the first-frame status and the saver slot finish in this task.
      queueMicrotask(() => {
        if (batch === drawing) {
          if (client && drawing.state)
            drawing.state.seq = client.readDrawState().seq;
          snapshot(takeBatch());
        }
      });
    },
  };

  function beginSession(keepStreaming: boolean) {
    if (batch.draw || batch.order.length) snapshot(takeBatch());
    conn++;
    if (!keepStreaming) {
      tMs = 0;
      lastDrawState = undefined;
    }
    backingInfo = null;
    hints = undefined;
    candidates = [];
    annotationsDirty = true;
    checkedEpoch = null;
    checkedCandidates = candidates;
    if (checkedParentsHandedOut) checkedParents = new ParentEdges();
    else checkedParents.begin();
    checkedParentsHandedOut = false;
    spareParents.begin();
    compareParents = checkedParents;
    comparedRevision = null;
    targetQueryTransforms.clear();
    targetIds.length = 0;
    pointerTargetTransforms?.clear();
    recordedTargetHasNaN = false;
    effectiveMemo?.reset();
  }

  function status(status: RenderStreamStatus) {
    const final = status.kind === "ended" || status.kind === "failed";
    const send = () => {
      if (closed || !client) return;
      statsAt = pageClock.now();
      const lat = final ? takeLatency(true) : undefined;
      scope.postMessage({
        k: "status",
        status,
        stats: client.stats(),
        ...(lat && { lat }),
      });
    };
    if (batch.draw || final) queueMicrotask(send);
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
        webglContextAttributes(command.options.lowLatencyCanvas),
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
      const { extensions, pointerTargets } = setup(command.init as I);
      if (extensions.some(({ id }) => id === ANNOTATION_OBSERVER_ID))
        throw new TypeError(
          `render-stream worker extension id "${ANNOTATION_OBSERVER_ID}" is reserved`,
        );
      const invalidateAnnotations = () => {
        annotationsDirty = true;
      };
      const annotationObserver: RenderStreamExtension = {
        id: ANNOTATION_OBSERVER_ID,
        onItemMeta: invalidateAnnotations,
        onItemsRemoved: invalidateAnnotations,
      };
      if (pointerTargets) {
        if (extensions.some(({ id }) => id === POINTER_TARGET_ANNOTATION))
          throw new TypeError(
            `render-stream worker extension id "${POINTER_TARGET_ANNOTATION}" is reserved`,
          );
        const transforms = new Map<number, Affine2D>();
        pointerTargetTransforms = transforms;
        split = new SplitExtensionHost([
          ...extensions,
          {
            id: POINTER_TARGET_ANNOTATION,
            annotateHit(hit, query, frame) {
              const key = pointerTargetKey(hit, query, pointerTargets.climb);
              if (key === null) return null;
              const transform = mulAffine(
                frame.effective(key),
                targetQueryTransform(query, key),
              );
              const target = describePointerTarget(key, query, transform);
              if (!transforms.has(key)) {
                transforms.set(key, transform);
                targetIds.push(key);
                recordedTargetHasNaN ||= transform.some(Number.isNaN);
              }
              return target;
            },
          },
        ]);
      } else if (extensions.length > 0) {
        split = new SplitExtensionHost(extensions);
      }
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
          onSession: beginSession,
          onInputEchoReady: (streamId, run) => {
            echoStreamId = streamId;
            if (!closed) scope.postMessage({ k: "echo-ready", streamId, run });
          },
          onInputPresented: (run, seq, tapUs, presentUs, basis, sendUs) => {
            if (!closed)
              scope.postMessage({
                k: "input-presented",
                run,
                seq,
                tapUs,
                presentUs,
                basis,
                sendUs,
              });
          },
          onHintsChanged: command.options.resourceHints
            ? hintsChanged
            : undefined,
          onHeldFrame: command.observe.heldFrame
            ? (frame) => {
                const send = () => {
                  if (!closed)
                    scope.postMessage({ k: "held-frame", frame }, [
                      frame.rgba.buffer,
                    ]);
                };
                // The draw's geometry must be visible to the held-frame callback.
                if (batch.draw) queueMicrotask(send);
                else send();
              }
            : undefined,
        },
        loaded,
        [...extensions, annotationObserver],
      );
      if (split?.hasPublishers || split?.hasAnnotators)
        extensionSource = client[POINTER_TARGET_SOURCE]();
      if (pointerTargets) scope.postMessage({ k: "pointer-targets" });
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
          case "setStaticBackground":
            client.setStaticBackground?.(...data.value);
            break;
          case "setDrawBatching":
            client.setDrawBatching?.(...data.value);
            break;
          case "setDamageRedraw":
            client.setDamageRedraw?.(...data.value);
            break;
          case "setDamageLimits":
            client.setDamageLimits?.(...data.value);
            break;
          case "setCoverTiles":
            client.setCoverTiles?.(...data.value);
            break;
          case "setLowLatencyGate":
            client.setLowLatencyGate?.(...data.value);
            break;
          case "setBackingScale":
            client.setBackingScale?.(...data.value);
            break;
          case "setInputEcho":
            client.setInputEcho?.(...data.value);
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
      case "noteLocalInput":
        client?.noteLocalInput?.();
        break;
      case "echo-tap":
        if (echoStreamId === null || data.streamId !== echoStreamId) break;
        client?.registerTapEcho(
          data.run,
          data.seq,
          data.tapMs,
          data.sendMs ?? undefined,
        );
        break;
      case "control":
        if (split?.control(data.ext, data.msg)) annotationsDirty = true;
        break;
      case "test":
        client?.testContext(data.op);
        break;
      case "dispose": {
        const stats = client?.stats() ?? EMPTY_STATS;
        const lat = takeLatency(true);
        closed = true;
        load?.abort();
        loaded = undefined;
        cancelFlush();
        client?.dispose();
        client = undefined;
        scope.postMessage({ k: "disposed", stats, ...(lat && { lat }) });
        scope.close();
        break;
      }
    }
  };
}
