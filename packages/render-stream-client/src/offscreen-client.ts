import {
  createScopedClient,
  type Layout,
  pageClock,
  type RenderStreamClient,
  type RenderStreamClientOptions,
} from "./client";
import { LatProbe, type LatRows } from "./lat-probe";
import type { loadCore } from "./loader";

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
  };

/** A worker receives page layout from its owner and owns the canvas backing. */
export function createOffscreenClient(
  options: OffscreenClientOptions,
  loadedCore?: Awaited<ReturnType<typeof loadCore>>,
): Omit<
  RenderStreamClient,
  "cssToPresentation" | "clientToGame" | "presentationToCss"
> &
  Pick<
    ReturnType<typeof createScopedClient>,
    "readDrawState" | "setVisible"
  > & {
    takeLatencyRows(): (LatRows & { gpu_timer: boolean }) | null;
  } {
  for (const name of PAGE_OPTIONS) {
    if (options[name] !== undefined)
      throw new TypeError(
        `render-stream client: OffscreenCanvas does not support ${name}`,
      );
  }
  const latProbe = options.latProbe === true ? new LatProbe() : null;
  const client = createScopedClient(options, {
    canvas: options.canvas,
    layout: () => options.layout(),
    clock: pageClock,
    document: null,
    latProbe,
    takeLoadedCore: () => {
      const core = loadedCore;
      loadedCore = undefined;
      return core;
    },
  });
  return Object.assign(client, {
    takeLatencyRows: () =>
      latProbe === null
        ? null
        : { ...latProbe.drain(), gpu_timer: latProbe.hasGpuTimer },
  });
}
