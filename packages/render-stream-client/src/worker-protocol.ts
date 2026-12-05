import type {
  Layout,
  RenderStreamClient,
  RenderStreamClientOptions,
} from "./client";
import type { RenderStreamBackingInfo } from "./core";
import type { RenderStreamEndpoint } from "./endpoint";
import type { RenderStreamExtension } from "./extensions";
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

export type RenderStreamWorkerSetup<I> = (init: I) => {
  extensions: readonly RenderStreamExtension[];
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
  | "onHeldFrame"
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
        hits: false;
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
  | { k: "dispose" };

export type Event =
  | { k: "ready"; v: typeof WORKER_PROTOCOL_VERSION; timeOrigin: number }
  | { k: "refused"; reason: RenderStreamFallbackReason; detail: string }
  | { k: "status"; status: RenderStreamStatus; stats: RenderStreamStats }
  | FrameSnapshot
  | { k: "held-frame"; frame: HeldFrame }
  | { k: "disposed"; stats: RenderStreamStats };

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
  tMs: number;
  presentation: [number, number] | null;
  backing: [number, number];
  backingInfo?: RenderStreamBackingInfo | null;
  arrivals?: TransactionArrival[];
  present?: Omit<Presentation, "tMs">;
  slots?: SaverSlot[];
  /** Present when arrivals, the draw and slots were observed out of their usual order. */
  observerOrder?: ("arrival" | "present" | "slot")[];
  stats?: RenderStreamStats;
  hints?: readonly HintEntry[];
  lat?: LatRows & { gpu_timer: boolean };
}
