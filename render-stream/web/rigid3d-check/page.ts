// The browser client with the rigid3d world, on the main thread or in its worker (`?worker`).
// The page's own server has the stream, the bodies and the core.
import {
  createRenderStreamClient,
  type RenderStreamStatus,
  ResourceMemory,
} from "../../../packages/render-stream-client/src/index";
import { createRenderStreamWorkerClient } from "../../../packages/render-stream-client/src/worker-client";
import { rigid3dOptions } from "../../../packages/render-stream-client/src/world3d";

const canvas = document.querySelector("canvas") as HTMLCanvasElement;
const base = {
  canvas,
  core: { glueUrl: "/rs_gsw_wasm_client.js", wasmUrl: "/rs_gsw_wasm_bg.wasm" },
  endpoint: {
    url: `${location.origin.replace("http", "ws")}/render-stream`,
    resourceBase: location.origin,
    token: "0".repeat(64),
    protocol: 24 as const,
    presentation: [640, 360] as [number, number],
  },
  onStatus: (status: RenderStreamStatus) =>
    status.kind === "failed" && console.error(JSON.stringify(status)),
};
const options = { ...base, ...rigid3dOptions(base) };
const worker =
  location.search === "?worker"
    ? createRenderStreamWorkerClient({
        ...options,
        worker: () => new Worker("/worker.js", { type: "module" }),
        setup: () => ({ extensions: [] }),
        init: null,
      })
    : undefined;
const memory = location.search.endsWith("&memory")
  ? { resourceMemory: new ResourceMemory({ maxBytes: 1 << 20 }) }
  : {};
const client = worker ?? createRenderStreamClient({ ...options, ...memory });
client.connect();
/** Another client, on a new canvas, with the bodies that the first one left in the memory. */
function replace() {
  client.dispose();
  const next = canvas.cloneNode() as HTMLCanvasElement;
  canvas.replaceWith(next);
  createRenderStreamClient({ ...options, ...memory, canvas: next }).connect();
}

/** Where the client really runs: a worker client can fall back to the main thread. */
const thread = () => worker?.receiverThread() ?? "main";
Object.assign(window, { thread, replace });
