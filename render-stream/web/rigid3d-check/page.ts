// The browser client with the rigid3d world, on the main thread or in its worker (`?worker`).
// The page's own server has the core, and without a live host also the stream and the bodies.
import { createInputSession } from "../../../packages/input/src/index";
import { createPointerCapture } from "../../../packages/input/src/pointer-capture";
import {
  createRenderStreamClient,
  type RenderStreamStatus,
  ResourceMemory,
} from "../../../packages/render-stream-client/src/index";
import {
  openTrack,
  TRACK_SUBPROTOCOL,
} from "../../../packages/render-stream-client/src/tracks";
import { createRenderStreamWorkerClient } from "../../../packages/render-stream-client/src/worker-client";
import { rigid3dOptions } from "../../../packages/render-stream-client/src/world3d";

/** A live host with the credentials of the picture and of the input, set before the page loads. */
interface Live {
  host: string;
  token: string;
  input: string;
}
const { live } = window as Window & { live?: Live };
const host = live?.host ?? location.host;
const canvas = document.querySelector("canvas") as HTMLCanvasElement;
const base = {
  canvas,
  core: { glueUrl: "/rs_gsw_wasm_client.js", wasmUrl: "/rs_gsw_wasm_bg.wasm" },
  endpoint: {
    url: `ws://${host}/render-stream`,
    resourceBase: `http://${host}`,
    token: live?.token ?? "0".repeat(64),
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

/** The connection of the picture. While `refused`, a new one goes to the page's server, which has none. */
let view: WebSocket | undefined;
let refused = false;
window.WebSocket = class extends WebSocket {
  constructor(url: string | URL, protocols: string[]) {
    const track = protocols.includes(TRACK_SUBPROTOCOL);
    super(refused && !track ? `ws://${location.host}` : url, protocols);
    if (!track) view = this;
  }
} as typeof WebSocket;

const memory = location.search.endsWith("&memory")
  ? { resourceMemory: new ResourceMemory({ maxBytes: 1 << 20 }) }
  : {};
const client = worker ?? createRenderStreamClient({ ...options, ...memory });
client.connect();
/** Another client, on a new canvas, with the bodies that the earlier ones left in the memory. */
let shown = { client, canvas };
function replace() {
  shown.client.dispose();
  const next = canvas.cloneNode() as HTMLCanvasElement;
  shown.canvas.replaceWith(next);
  const again = createRenderStreamClient({
    ...options,
    ...memory,
    canvas: next,
  });
  shown = { client: again, canvas: next };
  again.connect();
}

/** Where the client really runs: a worker client can fall back to the main thread. */
const thread = () => worker?.receiverThread() ?? "main";
const until = (target: EventTarget, event: string) =>
  new Promise((done) => target.addEventListener(event, done, { once: true }));
/** Cuts the picture's connection from outside the client. */
async function cut() {
  refused = true;
  const closed = until(view as WebSocket, "close");
  view?.close();
  await closed;
}
const mend = () => {
  refused = false;
};
let context: WEBGL_lose_context | null | undefined;
async function lose() {
  context = canvas.getContext("webgl2")?.getExtension("WEBGL_lose_context");
  const lost = until(canvas, "webglcontextlost");
  context?.loseContext();
  await lost;
}
const restore = () => context?.restoreContext();
Object.assign(window, { thread, client, cut, mend, lose, restore, replace });

// Input has a connection of its own to the host and never asks what is on screen.
if (live) {
  const session = createInputSession({ send: (text) => track.send(text) });
  const map = (x: number, y: number) => client.cssToPresentation(x, y);
  session.attach(createPointerCapture({ stage: canvas, map, sink: session }));
  const track = openTrack(base.endpoint, {
    kind: "input",
    formats: ["gsw-input/1"],
    credential: live.input,
    carrier: "websocket",
    onOpen: () => session.open(),
    onClose: () => session.close(),
  });
  Object.assign(window, { track });
}
