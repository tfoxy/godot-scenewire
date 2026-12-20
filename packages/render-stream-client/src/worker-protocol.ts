import type {
  Layout,
  RenderStreamClient,
  RenderStreamClientOptions,
} from "./client";
import type { PickSnapshot, RenderStreamBackingInfo } from "./core";
import type { RenderStreamEndpoint } from "./endpoint";
import type { HeldFrame } from "./held-frame";
import type { HintEntry } from "./hints";
import type { LatRows } from "./lat-probe";
import type { RenderStreamCore } from "./loader";
import type {
  PacingObserver,
  RenderStreamStats,
  RenderStreamStatus,
} from "./loop";
import type { PointerTargetResolverOptions } from "./pointer-targets";
import type { SaverSlot } from "./saver";
import type {
  HitAnnotations,
  PublishedValues,
  SplitExtension,
} from "./split-extension";

export type RenderStreamWorkerSetup<I> = (init: I) => {
  extensions: readonly SplitExtension[];
  /** Enable synchronous pointer targets. The worker reserves `scenewire.pointerTarget` for them. */
  pointerTargets?: PointerTargetResolverOptions;
};

export type RenderStreamFallbackReason =
  | "no-offscreen"
  | "worker-start"
  | "worker-timeout"
  | "worker-core-load"
  | "worker-no-raf"
  | "no-offscreen-webgl2"
  | "transfer-failed";

export type PlainOptions = Omit<
  RenderStreamClientOptions,
  | "canvas"
  | "core"
  | "endpoint"
  | "transport"
  | "extensions"
  | "recorder"
  | "pacingObserver"
  | "onStatus"
  | "onPresentation"
  | "onHeldFrame"
  | "onInputPresented"
>;

export type SetterName = Extract<keyof RenderStreamClient, `set${string}`>;
type Setter = {
  [K in Exclude<SetterName, "setEndpoint">]: {
    k: "set";
    key: K;
    value: Parameters<NonNullable<RenderStreamClient[K]>>;
  };
}[Exclude<SetterName, "setEndpoint">];

export const WORKER_PROTOCOL_VERSION = 1;

/** @internal Drives WEBGL_lose_context on the worker's canvas in tests. */
export type TestContextOp = "lose-context" | "restore-context";

export type Command =
  | {
      k: "init";
      v: typeof WORKER_PROTOCOL_VERSION;
      core: RenderStreamCore;
      endpoint: RenderStreamEndpoint;
      options: PlainOptions;
      layout: Layout;
      latProbe: boolean;
      observe: {
        pacing: boolean;
        slots: boolean;
        hits: boolean;
        heldFrame?: boolean;
      };
      init: unknown;
    }
  | { k: "canvas"; canvas: OffscreenCanvas }
  | { k: "connect" }
  | { k: "endpoint"; endpoint: RenderStreamEndpoint }
  | Setter
  | ({ k: "layout" } & Layout)
  | { k: "visible"; visible: boolean }
  | { k: "wake" }
  | { k: "noteLocalInput" }
  /** Input echo: a tag the page minted, its times already on the worker's clock (ms). */
  | {
      k: "echo-tap";
      streamId: string;
      run: number;
      seq: number;
      tapMs: number;
      sendMs: number | null;
    }
  | { k: "control"; ext: string; msg: unknown }
  | { k: "test"; op: TestContextOp }
  | { k: "dispose" };

export type WorkerLatencyRows = LatRows & { gpu_timer: boolean };

export type Event =
  | { k: "ready"; v: typeof WORKER_PROTOCOL_VERSION; timeOrigin: number }
  | { k: "refused"; reason: RenderStreamFallbackReason; detail: string }
  | {
      k: "status";
      status: RenderStreamStatus;
      stats: RenderStreamStats;
      lat?: WorkerLatencyRows;
    }
  | { k: "pointer-targets" }
  | FrameSnapshot
  | { k: "hints"; conn: number; hints: readonly HintEntry[] }
  | { k: "held-frame"; frame: HeldFrame }
  /** Input echo: tags can be minted for `streamId` and `run`, or not any more (null). */
  | { k: "echo-ready"; streamId: string | null; run: number }
  /** Input echo: one tagged tap's first presentation, times on the worker's clock (µs). */
  | {
      k: "input-presented";
      run: number;
      seq: number;
      tapUs: number;
      presentUs: number;
      basis: "presented" | "estimate";
      sendUs: number | null;
    }
  | { k: "disposed"; stats: RenderStreamStats; lat?: WorkerLatencyRows };

export type TransactionArrival = Parameters<
  NonNullable<PacingObserver["onTransaction"]>
>[0];
export type Presentation = Parameters<
  NonNullable<PacingObserver["onPresent"]>
>[0];

export interface FrameSnapshot {
  k: "frame";
  conn: number;
  seq: number | null;
  /** The session that drew this presentation, when its size is known. Older workers omit it. */
  sessionId?: string | null;
  tMs: number;
  presentation: [number, number] | null;
  backing: [number, number];
  backingInfo?: RenderStreamBackingInfo | null;
  pick?: PickSnapshot;
  annotations?: HitAnnotations;
  published?: PublishedValues;
  arrivals?: TransactionArrival[];
  present?: Omit<Presentation, "tMs">;
  slots?: SaverSlot[];
  /** Present when arrivals, the draw and slots were observed out of their usual order. */
  observerOrder?: ("arrival" | "present" | "slot")[];
  stats?: RenderStreamStats;
  hints?: readonly HintEntry[];
  lat?: WorkerLatencyRows;
}
