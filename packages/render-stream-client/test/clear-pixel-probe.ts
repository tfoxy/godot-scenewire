import { createRenderStreamClient } from "../src/client";

declare global {
  interface Window {
    productionClearProbe: typeof replay;
  }
}

async function replay(input: {
  recording: string;
  transparentClear?: boolean;
  clipOutset?: readonly [number, number, number, number];
}) {
  const bytes = Uint8Array.from(atob(input.recording), (c) => c.charCodeAt(0));
  const sessionEnd = 12 + new DataView(bytes.buffer).getUint32(8, true);
  const canvas = document.createElement("canvas");
  document.body.append(canvas);
  let client: ReturnType<typeof createRenderStreamClient> | undefined;
  const presented = new Promise<{
    pixels: Uint8Array<ArrayBuffer>;
    glError: number;
    samples: number;
    attributes: WebGLContextAttributes | null;
  }>((resolve, reject) => {
    client = createRenderStreamClient({
      canvas,
      core: {
        glueUrl: "/rust/rs_gsw_wasm_client.js",
        wasmUrl: "/rust/rs_gsw_wasm_bg.wasm",
      },
      endpoint: {
        url: "ws://127.0.0.1:19762/stream",
        resourceBase: "",
        token: null,
        protocol: 24,
      },
      transparentClear: input.transparentClear,
      extensions: input.clipOutset
        ? [
            {
              id: "clip",
              beforeDraw: (f) =>
                f.overrides.set(1, { clipOutset: input.clipOutset! }),
            },
          ]
        : [],
      creditStage: "submitted",
      onStatus: (status) => {
        if (status.kind === "failed") reject(new Error(status.detail));
      },
      transport: (_endpoint, _protocol, events) => {
        queueMicrotask(() => {
          events.open();
          events.message(bytes.slice(0, sessionEnd).buffer);
          events.message(bytes.slice(sessionEnd).buffer);
        });
        return {
          send(text) {
            const ack = JSON.parse(text);
            if (ack.type !== "ack" || ack.stage !== "submitted") return;
            // The submitted ack follows the draw synchronously, before the browser can
            // discard this preserveDrawingBuffer:false canvas at the end of the frame.
            const gl = canvas.getContext("webgl2");
            if (!gl) return reject(new Error("No WebGL2 context"));
            gl.bindFramebuffer(gl.FRAMEBUFFER, null);
            const pixels = new Uint8Array(canvas.width * canvas.height * 4);
            gl.readPixels(
              0,
              0,
              canvas.width,
              canvas.height,
              gl.RGBA,
              gl.UNSIGNED_BYTE,
              pixels,
            );
            resolve({
              pixels,
              glError: gl.getError(),
              samples: gl.getParameter(gl.SAMPLES),
              attributes: gl.getContextAttributes(),
            });
          },
          close() {},
          async fetchResource() {
            throw new Error("The clear-pixel scene needs no resources");
          },
        };
      },
    });
    client.connect();
  });
  try {
    const { pixels, ...facts } = await presented;
    const pixel = (x: number, y: number) => {
      const start = 4 * ((canvas.height - 1 - y) * canvas.width + x);
      return Array.from(pixels.slice(start, start + 4));
    };
    const hash = await crypto.subtle.digest("SHA-256", pixels);
    return {
      ...facts,
      pixelsSha256: Array.from(new Uint8Array(hash), (v) =>
        v.toString(16).padStart(2, "0"),
      ).join(""),
      clear: pixel(8, 8),
      half: pixel(1, 1),
      horizontalBand: pixel(3, 1),
      verticalBand: pixel(1, 3),
    };
  } finally {
    client?.dispose();
    canvas.remove();
  }
}

window.productionClearProbe = replay;

import {
  type MovementHit,
  type MovementPicture,
  MovementReceiver,
  type MovementRow,
} from "../src/movement";

declare global {
  interface Window {
    productionMovementProbe: typeof replayMovement;
  }
}

type XY = readonly [number, number];

async function replayMovement(input: {
  session: string;
  missingBase: string;
  identity: string;
  initial: string;
  reparent: string;
  trace: {
    fixture: {
      frame: number;
      objects: Omit<
        MovementRow,
        "drawn" | "raised" | "itemGeneration" | "root"
      >[];
    };
    transforms: { offset: XY; drawn: XY }[];
  };
}) {
  const bytes = (data: string) =>
    Uint8Array.from(atob(data), (c) => c.charCodeAt(0));
  const canvas = document.createElement("canvas");
  canvas.style.cssText = "width:1260px;height:720px;object-fit:contain";
  document.body.append(canvas);
  const pictures: (MovementPicture | null)[] = [];
  const receiver = new MovementReceiver((picture) => pictures.push(picture));
  const { frame, objects } = input.trace.fixture;
  const ids = objects.map((o) => o.instanceId);
  let request: string[] = [];
  let submissions = 0;
  let next: () => void;
  let skip: () => void;
  let resyncs = 0;
  let done: () => void;
  let fail: (error: Error) => void;
  const submitted = () =>
    new Promise<void>((resolve, reject) => {
      done = resolve;
      fail = reject;
    });
  // A browser frame callback can run before the receiver's own draw. Read
  // inside the draw notification, while the non-preserved buffer is live.
  let onRedraw: (() => void) | undefined;
  const afterRedraw = <T>(read: () => T) =>
    new Promise<T>((resolve, reject) => {
      const timer = setTimeout(
        () => reject(new Error("missing local movement redraw")),
        5000,
      );
      onRedraw = () => {
        clearTimeout(timer);
        try {
          resolve(read());
        } catch (error) {
          reject(error);
        }
      };
    });
  const first = submitted();
  const client = createRenderStreamClient({
    canvas,
    core: {
      glueUrl: "/rust/rs_gsw_wasm_client.js",
      wasmUrl: "/rust/rs_gsw_wasm_bg.wasm",
    },
    endpoint: {
      url: "ws://127.0.0.1:19762/stream",
      resourceBase: "",
      token: null,
      protocol: 24,
    },
    transparentClear: true,
    extensions: [receiver],
    pacingObserver: {
      onPresent({ seqs }) {
        if (seqs.length !== 0) return;
        const read = onRedraw;
        onRedraw = undefined;
        read?.();
      },
    },
    creditStage: "submitted",
    onStatus(status) {
      if (status.kind === "failed") fail(new Error(status.detail));
    },
    transport: (_endpoint, _protocol, events) => {
      const send = (data: string, initial: boolean) => {
        if (initial) events.message(bytes(input.session).buffer);
        events.message(bytes(input.identity).buffer);
        events.message(bytes(data).buffer);
      };
      next = () => send(input.reparent, false);
      skip = () => events.message(bytes(input.missingBase).buffer);
      queueMicrotask(() => {
        events.open();
        send(input.initial, true);
      });
      return {
        send(text) {
          const message = JSON.parse(text);
          if (message.type === "resync" && message.reason === "coding")
            resyncs++;
          if (message.type === "hello") request = message.item_meta?.fields;
          if (message.type === "ack" && message.stage === "submitted") {
            submissions++;
            done();
          }
        },
        close() {},
        async fetchResource() {
          throw new Error("movement scene requires no resource");
        },
      };
    },
  });
  try {
    client.connect();
    await first;
    const gl = canvas.getContext("webgl2")!;
    const pixel = (y = 10, x = 65) => {
      const rgba = new Uint8Array(4);
      // The executor retains its GL bindings across redraws. Read the
      // presented canvas without disturbing its active draw target.
      const previous = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
      gl.readPixels(
        x,
        canvas.height - 1 - y,
        1,
        1,
        gl.RGBA,
        gl.UNSIGNED_BYTE,
        rgba,
      );
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, previous);
      const error = gl.getError();
      if (error !== gl.NO_ERROR)
        throw new Error(`movement pixels: GL error ${error}`);
      return Array.from(rgba);
    };
    const before = pixel();
    const original = pixel(45);
    const roots = receiver.movementRoots(ids);
    const hits: (MovementHit | null)[] = [];
    const rowsFor = ([x, y]: XY, bindings = roots): MovementRow[] =>
      objects.map((o) => {
        const root = bindings.find((r) => r.instanceId === o.instanceId);
        if (!root) throw new Error("missing movement identity");
        const [a, b, c, d, e, f] = o.pose;
        return {
          ...o,
          ...root,
          drawn: [a, b, c, d, e + x, f + y],
          raised: y !== 0,
        };
      });
    // A 2520 x 1080 picture fits this box at half scale with 90 px bars.
    // Read the painted pixel at the same position we send through the picker.
    const box = canvas.getBoundingClientRect();
    const bar = client.cssToPresentation(box.left + 15, box.top + 80);
    const sample = (y: number) => {
      const p = client.cssToPresentation(box.left + 15, box.top + y);
      if (!p) throw new Error("card point outside the picture");
      return { pixel: pixel(p.y, p.x), hit: receiver.movementPick([p.x, p.y]) };
    };
    if (!receiver.movementApply(frame, rowsFor([0, 0])))
      throw new Error("initial movement pose refused");
    const press = sample(108);
    for (const t of input.trace.transforms) {
      if (!receiver.movementApply(frame, rowsFor(t.offset)))
        throw new Error("movement pose refused");
      hits.push(receiver.movementPick(t.drawn));
    }
    const poses = receiver.movementPoses(ids);
    const bounds = receiver.movementBounds(ids);
    const stale = rowsFor([0, -12]);
    const rejected =
      !receiver.movementApply(frame, [stale[0], stale[0]]) &&
      !receiver.movementApply(frame + 1, stale);
    // The next host picture is withheld. This frame can only be a local redraw.
    const { lifted, vacated, drag } = await afterRedraw(() => ({
      lifted: pixel(),
      vacated: pixel(45),
      drag: sample(102),
    }));
    const redrawCounts = [submissions, pictures.length];
    const second = submitted();
    next!();
    await second;
    const after = receiver.movementRoots(ids);
    const reparented =
      after.find((r) => r.instanceId === ids[1])?.itemGeneration !==
        roots.find((r) => r.instanceId === ids[1])?.itemGeneration &&
      after.length === 2 &&
      !receiver.movementApply(frame + 1, stale);
    const cleared = receiver.movementPick([45, 18]) === null;
    const again = rowsFor([0, -12], after).map((row) => ({
      ...row,
      parent: null,
    }));
    if (!receiver.movementApply(frame + 1, again))
      throw new Error("rebound pose refused");
    const liftedAgain = await afterRedraw(() => pixel());
    skip!();
    const restored = await afterRedraw(() => [pixel(), pixel(45)]);
    const invalidated =
      receiver.movementPicture() === null &&
      receiver.movementPoses(ids).length === 0 &&
      receiver.movementBounds(ids).length === 0 &&
      receiver.movementPick([45, 18]) === null &&
      !receiver.movementApply(frame + 1, again);
    receiver.movementClear();
    return {
      bar,
      press,
      drag,
      resyncs,
      liftedAgain,
      restored,
      invalidated,
      request,
      hits,
      poses,
      bounds,
      original,
      vacated,
      before,
      lifted,
      redrawCounts,
      pictures,
      rejected,
      reparented,
      cleared,
      submissions,
    };
  } finally {
    client.dispose();
    canvas.remove();
  }
}

window.productionMovementProbe = replayMovement;
