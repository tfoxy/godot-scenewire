import { startRenderStreamWorker } from "../../../packages/render-stream-client/src/worker-entry";
import type { Command } from "../../../packages/render-stream-client/src/worker-protocol";
import { paritySetup } from "./parity-extension";

export type ParityContextEvent = "lost" | "restored";

startRenderStreamWorker(paritySetup);

// Observe the real events on the transferred canvas so the driver can wait for
// the loss before requesting a restore.
globalThis.addEventListener("message", ({ data }: MessageEvent<Command>) => {
  if (data.k !== "canvas") return;
  const observe = (parityContext: ParityContextEvent) => () => {
    globalThis.postMessage({ parityContext });
  };
  data.canvas.addEventListener("webglcontextlost", observe("lost"), {
    once: true,
  });
  data.canvas.addEventListener("webglcontextrestored", observe("restored"), {
    once: true,
  });
});
