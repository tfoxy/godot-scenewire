#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Replays the recorded rigid3d pictures as version 3 through the native receiver, without a host,
// and scores every picture it shows against the picture model. run-materials-replay.sh starts it
// as its leg version-3, on a private display.
//
//   rigid3d-native.ts OUT COMMAND [ARGUMENT ...]    the command starts one receiver
import assert from "node:assert/strict";
import { type ChildProcess, spawn } from "node:child_process";
import { once } from "node:events";
import {
  closeSync,
  existsSync,
  mkdirSync,
  openSync,
  readFileSync,
  writeFileSync,
} from "node:fs";
import { join, resolve } from "node:path";
import { setTimeout as sleep } from "node:timers/promises";
import { decodePngRgba } from "./lib/gate-minus1-checks";
import * as model from "./lib/rigid3d-materials-model";
import {
  magic,
  omit,
  ReplayServer,
  records,
  solid,
} from "./lib/rigid3d-replay";

const out = resolve(process.argv[2]);
const command = process.argv.slice(3);
assert.ok(
  command.length,
  "usage: rigid3d-native.ts OUT COMMAND [ARGUMENT ...]",
);

/** One receiver, its server and the pictures it showed. */
class Player {
  readonly server = new ReplayServer();
  private process?: ChildProcess;
  private seen = 0;
  /** Whether what it shows before an expected picture is judged: after the first one. */
  started = false;
  constructor(
    readonly name: string,
    private readonly cache = name,
  ) {}
  frame = (n: number) => join(out, this.name, `${n}.png`);

  /** Starts the receiver. It connects at once. */
  async start(extra: Record<string, string> = {}) {
    const dir = join(out, this.name);
    mkdirSync(dir, { recursive: true });
    writeFileSync(join(dir, "token"), "a".repeat(64));
    await this.server.listen();
    const log = openSync(join(dir, "godot.log"), "w");
    const hello = this.server.wait("hello");
    this.process = spawn(command[0], command.slice(1), {
      stdio: ["ignore", log, log],
      env: {
        ...process.env,
        XDG_CONFIG_HOME: join(dir, "config"),
        XDG_DATA_HOME: join(dir, "data"),
        XDG_CACHE_HOME: join(dir, "cache"),
        RS_RECEIVER_MODE: "live",
        RS_RECEIVER_URL: `ws://127.0.0.1:${this.server.port}/replay`,
        RS_RECEIVER_OUT: join(dir, "applied.json"),
        RS_RECEIVER_TOKEN_FILE: join(dir, "token"),
        RS_RECEIVER_CACHE_DIR: join(out, this.cache, "resources"),
        RS_RECEIVER_CACHE_MODE: this.cache === this.name ? "fresh" : "warm",
        RS_RECEIVER_FRAMES: dir,
        ...extra,
      },
    });
    closeSync(log);
    return hello;
  }
  async exitCode(): Promise<number | null> {
    assert.ok(this.process);
    const signal = AbortSignal.timeout(30_000);
    return (await once(this.process, "exit", { signal }))[0];
  }
  async stop() {
    this.server.close();
    if (this.process?.exitCode === null) {
      this.process.kill();
      await once(this.process, "exit");
    }
  }

  /**
   * Waits until the receiver shows `state` with the HUD's image in `corner`. What it shows before
   * that has to be one of `between`, apart from the start, when it has no mesh.
   */
  async shows(state: View, corner = NONE, between: View[] = []) {
    const end = Date.now() + 20_000;
    for (;;) {
      const path = this.frame(this.seen + 1);
      if (!existsSync(path)) {
        assert.ok(Date.now() < end, `not shown after ${this.frame(this.seen)}`);
        await sleep(20);
        continue;
      }
      this.seen++;
      const [got, ...others] = [
        await judge(path, state, corner),
        ...(await Promise.all(
          between.map((view) => judge(path, view, corner)),
        )),
      ];
      if (got === "") {
        console.log("ok", path);
        this.started = true;
        return path;
      }
      if (this.started) assert.ok(others.includes(""), `${path}: ${got}`);
    }
  }
}

type View = model.MaterialsModel;
const view = (state: string, missing?: model.MissingMode) =>
  model.materialsModel(state as model.MaterialsState, undefined, missing);

/** The HUD's image fills this square in the corner, where the model has only background. */
const SQUARE = 16;
/** The first pixel of that square: without an image, and with each. */
const [NONE, TEXTURE, SMALL] = ["000000", "ff8000", "ffffff"];
/** Why the picture at `path` is not `expected` with `corner` in its corner, or "". */
async function judge(path: string, expected: View, corner: string) {
  const picture = await decodePngRgba(path);
  assert.ok(picture, path);
  const { data, width } = picture;
  const first = Buffer.from(data.subarray(0, 3)).toString("hex");
  if (first !== corner) return `the corner is ${first}, not ${corner}`;
  for (let y = 0; y < SQUARE; y++)
    for (let x = 0; x < SQUARE; x++)
      data.set([0, 0, 0, 255], (y * width + x) * 4);
  const got = model.scoreMaterials({ ...picture, sha256: "" }, expected);
  return got.verdict === "pass" ? "" : `${got.verdict} ${got.reason}`;
}

const [, ...replay] = records("replay.rs24");
const textured = (state: string) =>
  model
    .materialsScene(state as model.MaterialsState)
    .objects.some((o) => o.textured);

/** Every state once, with the texture there or answering 404. */
async function states(
  name: string,
  mode: model.MissingMode,
  how: "ready" | "gone",
) {
  const player = new Player(name);
  const { server } = player;
  server.how = how;
  try {
    const socket = await player.start();
    socket.send(Buffer.concat([magic, mode === "omit" ? omit : solid]));
    for (const [i, picture] of replay.entries()) {
      const state = `${i}`;
      const drawn = server.wait(`drawn ${i + 1}`);
      socket.send(picture);
      await drawn;
      const without = textured(state) ? [view(state, mode)] : [];
      const path = await (how === "gone" && without.length
        ? player.shows(without[0])
        : player.shows(view(state), NONE, without));
      // The control: another state's picture has to fail.
      if (i === 1)
        assert.notEqual(await judge(path, view("2"), NONE), "", path);
    }
    assert.deepEqual(server.submitted, [1, 2, 3, 4, 5]);
    if (how === "gone") assert.ok(server.gone > 0, "the texture was asked for");
  } finally {
    await player.stop();
  }
}

/** Another receiver shows the texture from the cache directory of `before`. */
async function fromDisk(name: string, before: string) {
  const player = new Player(name, before);
  try {
    const socket = await player.start();
    socket.send(Buffer.concat([magic, omit]));
    for (const i of [0, 1]) {
      const drawn = player.server.wait(`drawn ${i + 1}`);
      socket.send(replay[i]);
      await drawn;
      await player.shows(view(`${i}`), NONE, [view(`${i}`, "omit")]);
    }
    assert.equal(player.server.bodies, 0, "a body on disk was asked for");
  } finally {
    await player.stop();
  }
}

/** A texture of the world and the HUD comes late, then an image of the HUD alone. */
async function late(name: string) {
  const player = new Player(name);
  const { server } = player;
  server.how = "held";
  try {
    const socket = await player.start();
    socket.send(Buffer.concat([magic, omit]));
    const [, ...pictures] = records("drawn.rs24");
    const next = async (i: number) => {
      const drawn = server.wait(`drawn ${i + 1}`);
      socket.send(pictures[i]);
      await drawn;
    };
    await next(0);
    await player.shows(view("1", "omit"));
    await server.release();
    await player.shows(view("1"), TEXTURE);
    // Their items keep the HUD of the first picture, which the model does not have.
    await next(1);
    await next(2);
    player.started = false;
    server.how = "held";
    await next(3);
    await player.shows(view("4"));
    await server.release();
    await player.shows(view("4"), SMALL);
    // One acknowledgement for each picture, also after a late body.
    assert.deepEqual(server.submitted, [1, 2, 3, 4]);
  } finally {
    await player.stop();
  }
}

/** The connection is cut, then broken by its host: the picture stays until the next one's first. */
async function lost(name: string) {
  const player = new Player(name);
  const { server } = player;
  try {
    let socket = await player.start();
    socket.send(Buffer.concat([magic, omit]));
    for (const i of [0, 1]) {
      const drawn = server.wait(`drawn ${i + 1}`);
      socket.send(replay[i]);
      await drawn;
      await player.shows(view(`${i}`), NONE, [view(`${i}`, "omit")]);
    }
    const [, state2] = records("late.rs24");
    for (const [how, picture, state] of [
      ["cut", state2, "2"],
      ["broken", replay[0], "0"],
    ] as const) {
      const again = server.wait("hello");
      const lostAt = Date.now();
      if (how === "cut") {
        // The host is not there at once.
        server.refuse = 1;
        socket.close();
      } else socket.send(replay[1].subarray(0, 99));
      socket = await again;
      // The third loss in a row waits 4 s. A picture between them does not start the waits again.
      if (how === "broken") assert.ok(Date.now() - lostAt > 3000, "the wait");
      socket.send(Buffer.concat([magic, omit]));
      await sleep(300);
      const drawn = server.wait("drawn 1");
      socket.send(picture);
      await drawn;
      // Its resources are in memory, so nothing may show in between.
      await player.shows(view(state));
    }
  } finally {
    await player.stop();
  }
}

/** A body that is not what its name says is never drawn and ends the connection. */
async function spoiled(name: string) {
  const player = new Player(name);
  const { server } = player;
  const [, state2] = records("late.rs24");
  server.how = "held";
  server.spoils = true;
  try {
    let socket = await player.start();
    socket.send(Buffer.concat([magic, omit]));
    socket.send(state2);
    await player.shows(view("2", "omit"));
    const again = server.wait("hello");
    await server.release();
    socket = await again;
    server.spoils = false;
    socket.send(Buffer.concat([magic, omit]));
    socket.send(state2);
    await player.shows(view("2"), NONE, [view("2", "omit")]);
  } finally {
    await player.stop();
  }
}

/** A test run that lost a picture with its connection, and never got another, has to fail. */
async function unsettled(name: string) {
  const player = new Player(name);
  const { server } = player;
  try {
    const socket = await player.start({
      RS_RECEIVER_RIGID3D_OBSERVATIONS: join(out, name, "journal"),
      RS_RECEIVER_RIGID3D_REPLAY: "disconnect-before-draw",
      RS_RECEIVER_RECONNECT_ON_LOSS: "1",
      // Long enough for the reconnect.
      RS_RECEIVER_QUIT_AFTER_S: "8",
    });
    socket.send(Buffer.concat([magic, omit]));
    const drawn = server.wait("drawn 1");
    socket.send(replay[0]);
    await drawn;
    const exit = player.exitCode();
    const accepted = server.wait("ack");
    socket.send(replay[1]);
    await accepted;
    const again = server.wait("hello");
    socket.close();
    (await again).send(Buffer.concat([magic, omit]));
    assert.equal(await exit, 3, "the exit code");
    assert.deepEqual(server.submitted, [1]);
  } finally {
    await player.stop();
  }
}

/**
 * A scaled viewport is recorded at the size it draws. At full scale it does not have the stream's
 * size, and never gets it by connecting again.
 */
async function wrongSize(name: string) {
  const player = new Player(name);
  const { server } = player;
  try {
    const socket = await player.start({
      RS_RECEIVER_SUBVIEWPORT_SCALE: "0.5",
      RS_RECEIVER_RIGID3D_OBSERVATIONS: join(out, name, "journal"),
      RS_RECEIVER_RECONNECT_ON_LOSS: "1",
    });
    socket.send(Buffer.concat([magic, omit]));
    const drawn = server.wait("drawn 1");
    socket.send(replay[0]);
    await drawn;
    const recorded = await decodePngRgba(
      join(out, name, "journal/draw-1-1.png"),
    );
    assert.deepEqual([recorded?.width, recorded?.height], [320, 180]);
    const exit = player.exitCode();
    const again = server.wait("hello");
    socket.close();
    (await again).send(Buffer.concat([magic, omit]));
    assert.equal(await exit, 3, "the exit code");
    const report = readFileSync(join(out, name, "applied.json"), "utf8");
    assert.equal(JSON.parse(report).failure.reason, "viewport-mismatch");
  } finally {
    await player.stop();
  }
}

// Two batches: a small machine starts all receivers at once too slowly.
const results = await Promise.allSettled([
  states("ready", "omit", "ready").then(() => fromDisk("disk", "ready")),
  states("omit-gone", "omit", "gone"),
  states("solid-gone", "solid", "gone"),
]);
results.push(
  ...(await Promise.allSettled([
    late("late"),
    lost("lost"),
    unsettled("unsettled"),
    spoiled("spoiled"),
    wrongSize("wrong-size"),
  ])),
);
for (const result of results)
  if (result.status === "rejected") {
    console.log(result.reason);
    process.exitCode = 1;
  }
