// What the version 3 replays of the browser and the native receiver share: the recorded pictures,
// the server that plays the host, and the verdict on a picture.
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { EventEmitter, once } from "node:events";
import { readFileSync } from "node:fs";
import { createServer } from "node:http";
import type { AddressInfo } from "node:net";
import { join } from "node:path";
import { acceptWebSocket, type ServerWebSocket } from "./browser-harness";
import { decodePngRgba } from "./gate-minus1-checks";
import * as model from "./rigid3d-materials-model";

export const vector = (file: string) =>
  readFileSync(
    join(import.meta.dirname, "../../rs-core/test/rigid3d/v3", file),
  );
const resource = (file: string) => {
  const hash = createHash("sha256").update(vector(file)).digest("hex");
  return `/resources/sha256/${hash}`;
};
const mesh = resource("plate.grg1");
export const texture = resource("texture.grt1");
/** An image that only the HUD draws. */
export const small = resource("small.grt1");

/** The messages of a recording without its magic. */
export function records(file: string): Buffer[] {
  const found: Buffer[] = [];
  for (let rest = vector(file).subarray(8); rest.length; ) {
    const end = 4 + rest.readUInt32LE();
    found.push(rest.subarray(0, end));
    rest = rest.subarray(end);
  }
  return found;
}
/** The version 3 grants that differ in the mode alone. */
export const [omit, solid] = records("v3-grants.rs24");
export const magic = vector("v3-grants.rs24").subarray(0, 8);

/** Serves a client its page's `files`, the resources and the WebSocket. */
export class ReplayServer {
  /** What it does with the texture and the HUD's image. */
  how: "ready" | "gone" | "held" = "ready";
  /** It clears the end of every image it sends, which is the lowest row of the texture's blocks. */
  spoils = false;
  /** The pictures that the client acknowledged. */
  submitted: number[] = [];
  /** The answered requests for a resource, and those with a 404. */
  bodies = 0;
  gone = 0;
  /** How many of the next connections it refuses. */
  refuse = 0;
  port = 0;
  readonly events = new EventEmitter();
  private readonly server = createServer((request, response) => {
    const path = request.url?.split("?")[0] ?? "";
    const image = path === texture || path === small;
    const missing = image && this.how === "gone";
    if (missing) this.gone++;
    if (path.startsWith("/resources/")) this.bodies++;
    const type = path === "/" ? "text/html" : "text/javascript";
    const answer = () => {
      let body = missing ? undefined : this.files.get(path);
      if (body && image && this.spoils) {
        const spoiled = Buffer.from(body);
        spoiled.subarray(-4096).fill(0);
        body = spoiled;
      }
      response
        .writeHead(missing ? 404 : 200, { "Content-Type": type })
        .end(body);
    };
    if (image && this.how === "held") {
      this.events.once("release", answer);
      this.events.emit("held");
    } else answer();
  }).on("upgrade", (request, stream) => {
    if (this.refuse-- > 0) return stream.destroy();
    const socket = acceptWebSocket(request, stream);
    socket?.onMessage((data) => {
      const { type, stage, seq } = JSON.parse(data.toString());
      if (stage === "submitted") this.submitted.push(seq);
      this.events.emit(stage === "submitted" ? `drawn ${seq}` : type, socket);
    });
  });

  constructor(private readonly files = new Map<string, Uint8Array | string>()) {
    files.set(mesh, vector("plate.grg1"));
    files.set(texture, vector("texture.grt1"));
    files.set(small, vector("small.grt1"));
  }
  async listen() {
    await once(this.server.listen(0, "127.0.0.1"), "listening");
    this.port = (this.server.address() as AddressInfo).port;
  }
  /** The client's next `hello`, or `drawn N`. */
  async wait(event: string): Promise<ServerWebSocket> {
    const signal = AbortSignal.timeout(30_000);
    return (await once(this.events, event, { signal }))[0];
  }
  /** Answers the held request, which may still be on its way, and every later one. */
  async release() {
    if (!this.events.listenerCount("release")) await this.wait("held");
    this.how = "ready";
    this.events.emit("release");
  }
  close() {
    this.server.close();
  }
}

export async function score(path: string, expected: model.MaterialsModel) {
  const picture = await decodePngRgba(path);
  assert.ok(picture, path);
  return model.scoreMaterials({ ...picture, sha256: "" }, expected);
}
