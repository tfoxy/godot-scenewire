import {
  createScopedClient,
  type Layout,
  pageClock,
  type RenderStreamClient,
  type RenderStreamClientOptions,
} from "./client";
import type { RenderStreamExtension } from "./extensions";
import { LatProbe, type LatRows } from "./lat-probe";
import type { loadCore } from "./loader";
import type { POINTER_TARGET_SOURCE } from "./pointer-targets";
import type { TestContextOp } from "./worker-protocol";

export type { Layout } from "./client";

const PAGE_OPTIONS = ["transport", "extensions", "recorder", "audio"] as const;
type PageOption = (typeof PAGE_OPTIONS)[number];

export type OffscreenClientOptions = Omit<
  RenderStreamClientOptions,
  "canvas" | PageOption
> &
  Partial<Record<PageOption, never>> & {
    canvas: OffscreenCanvas;
    layout(): Layout;
    latProbe?: boolean;
    onHintsChanged?(): void;
    onSession?(keepStreaming: boolean): void;
    onInputEchoReady?(streamId: string | null, run: number): void;
  };

/** A worker receives page layout from its owner and owns the canvas backing. */
export function createOffscreenClient(
  options: OffscreenClientOptions,
  loadedCore?: Awaited<ReturnType<typeof loadCore>>,
  setupExtensions?: readonly RenderStreamExtension[],
): Omit<
  RenderStreamClient,
  "cssToPresentation" | "clientToGame" | "presentationToCss"
> &
  Pick<
    ReturnType<typeof createScopedClient>,
    | typeof POINTER_TARGET_SOURCE
    | "pickSnapshot"
    | "readDrawState"
    | "setVisible"
    | "registerTapEcho"
  > & {
    takeLatencyRows(final?: boolean): (LatRows & { gpu_timer: boolean }) | null;
    testContext(op: TestContextOp): void;
  } {
  for (const name of PAGE_OPTIONS) {
    if (options[name] !== undefined)
      throw new TypeError(
        `render-stream client: OffscreenCanvas does not support ${name}`,
      );
  }
  const latProbe = options.latProbe === true ? new LatProbe() : null;
  // Extension objects come from the receiver's local setup, outside the posted options.
  const client = createScopedClient(
    { ...options, extensions: setupExtensions },
    {
      canvas: options.canvas,
      layout: () => options.layout(),
      clock: pageClock,
      document: null,
      latProbe,
      onHintsChanged: options.onHintsChanged,
      onSession: options.onSession,
      onInputEchoReady: options.onInputEchoReady,
      takeLoadedCore: () => {
        const core = loadedCore;
        loadedCore = undefined;
        return core;
      },
    },
  );
  let loseContext: WEBGL_lose_context | null | undefined;
  return Object.assign(client, {
    testContext(op: TestContextOp) {
      if (op === "lose-context") {
        loseContext = options.canvas
          .getContext("webgl2", client.contextAttributes)
          ?.getExtension("WEBGL_lose_context");
        loseContext?.loseContext();
      } else {
        loseContext?.restoreContext();
      }
    },
    takeLatencyRows: (final?: boolean) =>
      latProbe === null
        ? null
        : { ...latProbe.drain(final), gpu_timer: latProbe.hasGpuTimer },
  });
}
