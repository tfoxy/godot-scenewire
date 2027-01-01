import assert from "node:assert/strict";
import { type ChildProcess, execFileSync, spawn } from "node:child_process";
import {
  closeSync,
  existsSync,
  openSync,
  readFileSync,
  readSync,
  statSync,
  watch,
  writeFileSync,
} from "node:fs";
import { createServer } from "node:http";
import type { AddressInfo } from "node:net";
import { basename } from "node:path";
import sharp from "../../packages/browser-harness/src/sharp";
import { decodePngRgba } from "./lib/gate-minus1-checks";
import { RawTrack, TRACK_SUBPROTOCOL } from "./lib/raw-track-client";

export const [dir, run] = process.argv.slice(2);
const stage = process.env.stage;
const evidence = `${stage}/evidence`;
const journal = (name: string) => `${dir}/${name}/observations.jsonl`;
export type Row = {
  event: string;
  objects: { mesh: string; texture: string }[];
  live_meshes: string[];
  live_textures: string[];
  version: number;
  frame: number;
  seq: number;
  next_seq: number;
  stream_id: string;
  session_id: string;
  encoding: string;
  png: string;
  path: string;
  cause: string;
  reason: string;
  kind: string;
  position: number[];
  pressed: boolean;
  recipient: string;
  transition: number;
  ok: boolean;
  drawn: number;
  process_frame: number;
  neutral: boolean;
  result: string;
};
export type Click = [string, number, number];
const plates: Click[] = [
  ["A", 290, 200],
  ["B", 350, 145],
  ["A", 405, 215],
  ["B", 350, 145],
];
const boxes: Click[] = [
  ["front", 320, 180],
  ["rear", 320, 180],
  ["front", 340, 180],
];
// One character per host version. Invalidation and restoration (!) must
// never appear. Registration (R) restores state 1 with a new version.
const refusal = {
  states: "01!!R23",
  expected: "01R23",
  clicks: boxes,
  late: "",
};
const browserPlan = { states: "01234", expected: "01234", late: "" };
const plans = {
  b: { ...browserPlan, clicks: plates },
  // The control: A is planned, and B is under the point.
  bx: {
    ...browserPlan,
    clicks: [["A", 440, 170], ...plates.slice(1)] as Click[],
  },
  "1": { states: "P0123", expected: "P0123", clicks: boxes, late: "3" },
  "2": { states: "01234", expected: "01234", clicks: plates, late: "234" },
  // Run 2 under version 3, where a picture is first drawn without its resources.
  "2m": { states: "01234", expected: "01234", clicks: plates, late: "234" },
  "3": refusal,
  // The last change happens while no player is connected.
  "3g": { ...refusal, late: "3" },
  "4": { states: "01234", expected: "01234", clicks: [], late: "" },
  "5": { states: "0", expected: "0", clicks: [], late: "" },
  // The host stops drawing after state 0, by the render loop switch (6) or
  // in low-processor mode (6l). The player joins then.
  "6": { states: "01", expected: "01", clicks: [], late: "" },
  "6l": { states: "01", expected: "01", clicks: [], late: "" },
};
const plan = plans[run as keyof typeof plans] ?? plans["1"];
const { states, expected, clicks } = plan;
const emptyHost = run === "3g";
const undrawn = run?.startsWith("6");
const turned = run === "4" || run === "5";
const browser = run?.startsWith("b");
const missing = run === "2m";
const materials = run === "2" || run === "4" || missing || browser;
// Another renderer than the host's draws the browser's picture.
const tolerance = browser ? 8 : 0;

function read(path: string) {
  return existsSync(path) ? readFileSync(path, "utf8") : "";
}
// Read only appended records so long joins cannot starve input keepalives.
const journals = new Map<
  string,
  { offset: number; events: Row[]; partial: boolean }
>();
function rows(path: string) {
  let log = journals.get(path);
  if (!log) {
    log = { offset: 0, events: [], partial: false };
    journals.set(path, log);
  }
  if (!existsSync(path)) return log.events;
  const size = statSync(path).size - log.offset;
  if (!size) return log.events;
  const buf = Buffer.alloc(size);
  const fd = openSync(path, "r");
  const n = readSync(fd, buf, 0, size, log.offset);
  closeSync(fd);
  const end = buf.subarray(0, n).lastIndexOf(10) + 1;
  log.partial = end !== size;
  if (end) {
    for (const line of buf.toString("utf8", 0, end - 1).split("\n"))
      log.events.push(JSON.parse(line));
    log.offset += end;
  }
  return log.events;
}
export function of(rows: Row[], event: string) {
  return rows.filter((r) => r.event === event);
}
function checkPoint(actual: number[], x: number, y: number) {
  assert.deepEqual(actual, [x, y], "wrong click point");
}
function checkClicks(host: Row[], script: Click[]) {
  const ingress = of(host, "ingress"),
    picks = of(host, "pick"),
    closed = of(host, "closed");
  const changes = of(host, "state").filter((r) => r.cause === "pick");
  assert.equal(ingress.length, 3 * script.length, "input event count");
  assert.equal(picks.length, 2 * script.length, "pick count");
  assert.equal(closed.length, script.length, "release count");
  assert.equal(changes.length, script.length, "state changes");
  for (const [i, [target, x, y]] of script.entries()) {
    for (const [k, kind] of ["move", "down", "up"].entries()) {
      const event = ingress[3 * i + k];
      assert.equal(event.kind, kind);
      checkPoint(event.position, x, y);
    }
    const press = picks[2 * i],
      release = picks[2 * i + 1];
    assert(
      press.pressed &&
        release.pressed === false &&
        closed[i].ok &&
        closed[i].neutral,
      "button not released",
    );
    assert.deepEqual(
      [press.recipient, ...press.position],
      [target, x, y],
      "wrong pick",
    );
    assert.equal(
      press.transition,
      changes[i].version,
      "press did not change state",
    );
  }
}

type Image = NonNullable<Awaited<ReturnType<typeof decodePngRgba>>>;
async function checkPixels(a: Image, b: Image, host?: string, path?: string) {
  const diff = Buffer.alloc(a.data.length);
  let changed = false;
  for (let i = 0; i < diff.length; i++) {
    if (i % 4 === 3) diff[i] = 255;
    else if (Math.abs(a.data[i] - b.data[i]) > tolerance) {
      changed = true;
      diff[i] = 255;
    }
  }
  if (!changed) return;
  assert(host && path, "changed pixel");
  const out = `${path}.diff.png`;
  await sharp(diff, {
    raw: { width: a.width, height: a.height, channels: 4 },
  })
    .png()
    .toFile(out);
  assert.fail(`changed pixel: ${host} ${path} ${out}`);
}
const colors: Record<string, string[]> = turned
  ? {
      // Background, A and B (or front and rear in state 0 of run 5), HUD.
      0: ["000000", "ff0000", "0000ff", "00ff00"],
      1: ["000000", "4040ff", "0000ff", "ffff00"],
      2: ["000000", "4040ff", "00ff80", "00ffff"],
      3: ["000000", "000000", "00ff80", "ffffff"],
      4: ["000000", "000000", "0000ff", "ff00ff"],
    }
  : materials
    ? {
        // Background, A, hole over B, solid over B, B, just left of a block edge, HUD.
        0: "000000 ff0000 ff0000 ff0000 0000ff ff0000 00ff00".split(" "),
        1: "000000 ff00ff 0000ff c0c0c0 0000ff 80ff00 ffff00".split(" "),
        2: "000000 ff00ff 008000 c0c0c0 00ffff 80ff00 00ffff".split(" "),
        3: "000000 000000 008000 004040 00ffff 000000 ffffff".split(" "),
        4: "000000 000000 0000ff 0000ff 0000ff 000000 ff00ff".split(" "),
      }
    : {
        // Background, rear, both sides of center, displaced front, HUD.
        P: ["000000", "0000ff", "0000ff", "ff0000", "ff0000", "00ffff"],
        0: ["000000", "0000ff", "ff0000", "ff0000", "0000ff", "00ff00"],
        1: ["000000", "0000ff", "0000ff", "ff0000", "ff0000", "ffff00"],
        2: ["000000", "0000ff", "ff0000", "ff0000", "ff0000", "ffff00"],
        3: ["000000", "0000ff", "0000ff", "0000ff", "0000ff", "ffffff"],
      };
// Once checked, byte-identical PNGs of the same version need no second decode.
const checked = new Map<string, Buffer>();
export async function compare(host: string, path: string, state: string) {
  const bytes = readFileSync(path);
  if (checked.get(host)?.equals(bytes)) return;
  const [a, b] = await Promise.all([decodePngRgba(host), decodePngRgba(path)]);
  assert(a && b, `unreadable picture ${host} or ${path}`);
  assert.deepEqual(
    [a.width, a.height, b.width, b.height],
    [640, 360, 640, 360],
    "picture size",
  );
  await checkPixels(a, b, host, path);
  const points = turned
    ? [
        [10, 10],
        materials ? [380, 265] : [337, 178],
        materials ? [440, 225] : [414, 199],
        [320, 153],
      ]
    : materials
      ? [
          [10, 10],
          [290, 200],
          [350, 145],
          [405, 215],
          [440, 170],
          [274, 200],
          [320, 153],
        ]
      : [
          [10, 10],
          [260, 180],
          [305, 180],
          [350, 180],
          [375, 180],
          [320, 153],
        ];
  const actual = points.map(([x, y]) => {
    const i = (y * b.width + x) * 4;
    return Buffer.from(b.data.subarray(i, i + 3)).toString("hex");
  });
  assert.deepEqual(
    actual,
    colors[state === "R" ? "1" : state],
    `state ${state} colors in ${path}: ${actual}`,
  );
  checked.set(host, bytes);
}

export function version(
  host: Row[],
  draw: Pick<Row, "stream_id" | "seq" | "frame">,
) {
  const selected = host.find(
    (r) =>
      r.event === "selected" &&
      r.stream_id === draw.stream_id &&
      r.seq === draw.seq,
  );
  if (!selected) return; // Host callbacks can follow the remote draw.
  assert(selected.frame === draw.frame, "wrong selected frame");
  const sample = host.find(
    (r) =>
      r.event === "sample" &&
      r.session_id === selected.session_id &&
      r.frame === draw.frame,
  );
  assert(sample && sample.version === selected.version, "swapped version");
  return sample.version;
}
function newer(frame: number, previous: number) {
  assert(frame > previous, "stale picture");
}
function advance(shown: string, state: string, expected: string) {
  assert(state !== "!", "refused version shown");
  if (!shown.endsWith(state)) shown += state;
  assert(
    expected.startsWith(shown),
    `wrong state order: ${shown}, expected ${expected}`,
  );
  return shown;
}
let mesh = "",
  texture = "";
function resources(accepted: Row, live: Row, state: string) {
  mesh ||= accepted.objects[0].mesh;
  const textured = "123".includes(state);
  if (textured)
    texture ||= accepted.objects.find((o) => o.texture)?.texture ?? "";
  assert(mesh && (!textured || texture), "missing resource");
  assert.deepEqual(live.live_meshes, [mesh], "live meshes");
  assert.deepEqual(
    live.live_textures,
    textured ? [texture] : [],
    "live textures",
  );
}
async function probe(port: number) {
  for (const [hash, status] of [
    [texture, 404],
    [mesh, 200],
  ] as const) {
    const response = await fetch(
      `http://127.0.0.1:${port}/resources/sha256/${hash}`,
      {
        headers: {
          Authorization: `Bearer ${read(`${evidence}/live-token`).trim()}`,
        },
        signal: AbortSignal.timeout(10000),
      },
    );
    await response.arrayBuffer();
    assert.equal(response.status, status, `host resource ${hash}`);
  }
}
class Player {
  frame = -1;
  count = 0;
  shown = "";
  stream = "";
  constructor(
    readonly name: string,
    readonly expected: string,
    readonly engine: ChildProcess,
  ) {}
  async check(host: Row[], events: Row[]) {
    assert(!of(events, "error").length, `${this.name} error row`);
    const accepted = of(events, "accepted");
    for (const draw of of(events, "draw").slice(this.count)) {
      const v = version(host, draw);
      if (v === undefined) return;
      const shown = advance(this.shown, states[v - 1], this.expected);
      const png = host.find((r) => r.event === "png" && r.version === v);
      if (!png) return;
      if (!this.count) {
        this.stream = draw.stream_id;
        assert(
          accepted[0]?.encoding === "full" && accepted[0].seq === 1,
          "first picture not full",
        );
      }
      assert(
        draw.stream_id === this.stream && draw.seq === this.count + 1,
        "wrong stream or sequence",
      );
      newer(draw.frame, this.frame);
      let png_path = draw.png;
      let live = of(events, "live")[this.count];
      if (missing) {
        // The whole picture is the last one drawn of this sequence number. What is still
        // missing may come with a later one.
        const same = events.filter((r) => r.seq === draw.seq);
        live = of(same, "live").at(-1) ?? live;
        const textured = "123".includes(states[v - 1]);
        if (
          !live.live_meshes.length ||
          (textured && !live.live_textures.length)
        ) {
          if (!of(events, "draw")[this.count + 1]) return;
          this.frame = draw.frame;
          this.count++;
          continue;
        }
        const redraws = of(same, "redrawn");
        if (redraws.length !== of(same, "live").length - 1) return;
        png_path = redraws.at(-1)?.png ?? draw.png;
      }
      if (materials) {
        assert(
          live?.seq === draw.seq &&
            live.stream_id === this.stream &&
            live.frame === draw.frame,
          "missing live resources",
        );
        resources(accepted[this.count], live, states[v - 1]);
      }
      this.frame = draw.frame;
      this.shown = shown;
      await compare(
        `${dir}/host/${png.path}`,
        `${dir}/${this.name}/${basename(png_path)}`,
        states[v - 1],
      );
      this.count++;
    }
  }
  ready(state: string) {
    const path = journal(this.name);
    // A redraw leaves the ready picture ready.
    const later = ["fetched", "live", "redrawn"];
    const last = rows(path)
      .filter((r) => !missing || !later.includes(r.event))
      .at(-1);
    if (!last || journals.get(path)?.partial || !this.shown.endsWith(state))
      return false;
    return (
      last.event === "ready" &&
      last.stream_id === this.stream &&
      last.seq === this.count
    );
  }
}

const children = new Map<string, ChildProcess>();
let step = "startup";
/** What the run could not learn. It is no failure of the product, and never a pass. */
export class Unknown extends Error {}
async function exited(child: ChildProcess) {
  if (child.exitCode !== null || child.signalCode) return;
  await new Promise<void>((resolve, reject) => {
    const timer = setTimeout(
      () => reject(Error("timeout awaiting engine exit")),
      10000,
    );
    child.once("exit", () => {
      clearTimeout(timer);
      resolve();
    });
  });
}
export let wake = () => {};
function launch(name: string, port = 0) {
  const fd = openSync(`${dir}/${name}/godot.log`, "w");
  const proc = spawn(
    "bash",
    [
      "render-stream/scripts/run-rigid3d-live.sh",
      "--engine",
      name,
      String(port),
    ],
    { detached: true, stdio: ["ignore", fd, fd] },
  );
  closeSync(fd);
  children.set(name, proc);
  proc.on("exit", () => wake());
  return proc;
}
function stop() {
  for (const proc of children.values()) {
    if (proc.pid && proc.exitCode === null && !proc.signalCode) {
      try {
        process.kill(-proc.pid, "SIGKILL");
      } catch {}
    }
  }
}
function checkLog(name: string) {
  const path = `${dir}/${name}/godot.log`;
  assert(!/SCRIPT ERROR|leaked/i.test(read(path)), `engine error in ${path}`);
}
/** Ends the host and checks its log and its states. */
async function finish(host: ChildProcess) {
  step = "finish";
  writeFileSync(`${stage}/control/finish`, "");
  await exited(host);
  assert.equal(host.exitCode, 0, "host exit");
  checkLog("host");
  const final = rows(`${dir}/host/host.jsonl`);
  assert(
    !of(final, "error").length && of(final, "end").length === 1,
    "host failed",
  );
  assert.deepEqual(
    of(final, "state").map((r) => r.version),
    Array.from(states, (_, i) => i + 1),
    "host versions",
  );
  return final;
}
/** Serves the page. The host answers only pages of the origins it was started with. */
async function servePage() {
  const { pageFiles } = await import("./lib/rigid3d-page");
  const files = await pageFiles(process.env.core ?? "");
  const server = createServer((request, response) => {
    const body = files.get(request.url ?? "");
    response.writeHead(body ? 200 : 404, {
      "Content-Type": request.url === "/" ? "text/html" : "text/javascript",
    });
    response.end(body);
  }).unref();
  await new Promise<void>((done) => server.listen(0, "127.0.0.1", done));
  const origin = `http://127.0.0.1:${(server.address() as AddressInfo).port}`;
  process.env.page_origin = origin;
  return origin;
}

async function play() {
  const players: Player[] = [];
  const hostPath = `${dir}/host/host.jsonl`;
  const watchers = [
    evidence,
    ...["host", "receiver", "late"].map((name) => `${dir}/${name}`),
  ].map((path) => watch(path, () => wake()));
  let input: RawTrack | undefined;
  let port = 0;
  async function until(what: string, done: (host: Row[]) => boolean) {
    const deadline = Date.now() + 60000;
    for (;;) {
      const change = new Promise<void>((resolve) => {
        wake = resolve;
      });
      const snapshots = players.map((p) => rows(journal(p.name)));
      const host = rows(hostPath);
      const error = host.find((r) => r.event === "error");
      const idle = host.find(
        (r) => r.event === "track_closed" && r.reason === "track-idle",
      );
      assert(!idle, "input track idle");
      if (error && !port) throw new Unknown(JSON.stringify(error));
      assert(!error, JSON.stringify(error));
      for (const [i, p] of players.entries()) await p.check(host, snapshots[i]);
      for (const [name, child] of children) {
        if (child.exitCode !== null || child.signalCode) {
          // A receiver writes its policies before it connects.
          const started =
            name === "host" ? port : of(rows(journal(name)), "policies").length;
          const Failure = started ? Error : Unknown;
          throw new Failure(
            `${name} exited ${child.signalCode ?? child.exitCode} awaiting ${what}, see ${dir}/${name}/godot.log`,
          );
        }
      }
      if (done(host)) return;
      if (Date.now() >= deadline) {
        const ErrorType = !port || browser ? Unknown : Error;
        throw new ErrorType(`timeout awaiting ${what}`);
      }
      const timer = setTimeout(wake, deadline - Date.now());
      await change;
      clearTimeout(timer);
    }
  }
  try {
    const origin = browser ? await servePage() : "";
    const host = launch("host");
    await until("listening host and tokens", () => {
      const live = read(`${evidence}/live.json`);
      if (!live.trim().endsWith("}")) return false;
      port = JSON.parse(live).port;
      return (
        !!port &&
        !!read(`${evidence}/live-token`) &&
        !!read(`${evidence}/live-track-input-token`)
      );
    });
    if (browser) {
      step = "browser";
      const { browse } = await import("./rigid3d-live-browser");
      const credentials = {
        token: read(`${evidence}/live-token`).trim(),
        input: read(`${evidence}/live-track-input-token`).trim(),
      };
      const check = await browse(port, origin, credentials, clicks, until);
      check(await finish(host));
      console.log(`run ${run} passed`);
      return;
    }
    function join(name: string, expected: string) {
      const p = new Player(name, expected, launch(name, port));
      players.push(p);
      return p;
    }
    if (undrawn)
      await until(
        "host without draws",
        (host) => of(host, "undrawn").length > 0,
      );
    const first = join(
      "receiver",
      emptyHost ? expected.slice(0, -1) : expected,
    );
    await until("first ready picture of state 0", () => first.ready("0"));
    async function connectInput() {
      step = "input";
      const handshake = setTimeout(() => {
        console.error(`run ${run} input timeout awaiting track upgrade`);
        process.exit(1);
      }, 10000);
      const { status, track } = await RawTrack.open(port, TRACK_SUBPROTOCOL);
      clearTimeout(handshake);
      input = track;
      assert(status.includes(" 101 "), "input upgrade refused");
      track.send(
        JSON.stringify({
          type: "track-hello",
          protocol: "render-stream-track/1",
          kind: "input",
          formats: ["gsw-input/1"],
          down_formats: [],
          credential: read(`${evidence}/live-track-input-token`).trim(),
          client: "rigid3d-fixture",
          view: null,
        }),
      );
      assert(
        await track.until(() => track.controls().length > 0, 10000),
        "timeout awaiting track hello",
      );
      const ready = track.controls()[0];
      assert(
        ready?.type === "track-ready" && typeof ready.keepalive_ms === "number",
        "input not ready",
      );
      track.startKeepalive(Math.max(50, Math.floor(ready.keepalive_ms / 3)));
      let seq = 0;
      const send = (data: object) =>
        track.send(JSON.stringify({ ...data, epoch: 1, seq: seq++ }));
      send({ type: "hello", format: "gsw-input/1", source: "rigid3d-fixture" });
      return send;
    }
    async function leave(p: Player) {
      step = `stop ${p.name}`;
      execFileSync("/usr/bin/python3", [
        "-B",
        "render-stream/scripts/lib/rigid3d-wait.py",
        journal(p.name),
        "--pid",
        String(p.engine.pid),
      ]);
      await exited(p.engine);
      assert(
        p.engine.signalCode === "SIGTERM" || p.engine.exitCode === 143,
        "player did not exit 143",
      );
      checkLog(p.name);
      const events = rows(journal(p.name));
      if (run.startsWith("3")) {
        // A later valid picture may replace a ready one even during refusal.
        // Every revocation must lead to that replacement on the same stream.
        const ready = of(events, "ready");
        for (const r of of(events, "invalidated")) {
          const next = ready[r.seq];
          assert(
            r.reason === "replacement" &&
              r.stream_id === p.stream &&
              r.next_seq === r.seq + 1 &&
              next?.seq === r.next_seq &&
              next.stream_id === p.stream,
            "ready picture revoked",
          );
        }
      }
      if (materials && !missing)
        assert.equal(
          of(events, "live").length,
          of(events, "draw").length,
          "live resource count",
        );
      children.delete(p.name);
      await until(
        "last selected frame and PNG",
        () => p.count === of(events, "draw").length,
      );
      assert.equal(p.shown, p.expected);
    }
    const send = clicks.length ? await connectInput() : undefined;
    function control(command: string) {
      step = command;
      writeFileSync(`${stage}/control/${command}`, "");
    }
    async function refuse(command: string, version: number, count: number) {
      control(command);
      await until(`${count} refused frames at version ${version}`, (host) => {
        // Refusals carry a frame but no version. The preceding state row
        // identifies which control the host has already applied.
        const start = host.findIndex(
          (r) => r.event === "state" && r.version === version,
        );
        if (start < 0) return false;
        assert.equal(host[start].cause, command);
        const refused = of(host.slice(start + 1), "refused");
        return new Set(refused.map((r) => r.frame)).size >= count;
      });
    }
    let previous = "0";
    let i = 0;
    for (const state of expected.slice(expected.indexOf("0") + 1)) {
      step = `before state ${state}`;
      await until(`ready state ${previous}`, () => first.ready(previous));
      if (emptyHost && state === plan.late) {
        await leave(first);
        step = `state ${state} without a player`;
      }
      if (state === "R") {
        await refuse(
          run === "3g" ? "invalidate-geometry" : "invalidate-camera",
          3,
          30,
        );
        await refuse("restore", 4, 1);
        await until("retained ready picture", () => first.ready("1"));
        control("register");
        await until("registered version 5", (host) =>
          host.some(
            (r) =>
              r.event === "state" && r.version === 5 && r.cause === "register",
          ),
        );
      } else if (!send) {
        control("advance");
        if (run === "6") {
          // The changed picture arrives first. The host draws its own later.
          await until("changed state without a draw", (host) =>
            of(rows(journal(first.name)), "draw").some(
              (r) => version(host, r) === 2,
            ),
          );
          control("draw");
        }
      } else {
        step = `click ${i + 1}`;
        const [, x, y] = clicks[i];
        for (const kind of ["move", "down", "up"]) {
          send({
            type: "events",
            events: [
              {
                position: [x, y],
                button_mask: kind === "down" ? 1 : 0,
                ...(kind === "move"
                  ? { event: "mouse_motion" }
                  : {
                      event: "mouse_button",
                      button_index: 1,
                      pressed: kind === "down",
                    }),
              },
            ],
          });
        }
        await until("release", (host) => {
          if (of(host, "closed").length <= i) return false;
          checkClicks(host, clicks.slice(0, i + 1));
          return true;
        });
        i++;
      }
      previous = state;
      await until(`draw state ${state}`, () =>
        players.every((p) => !children.has(p.name) || p.shown.endsWith(state)),
      );
      if (state === plan.late[0]) {
        step = "late join";
        const late = join("late", plan.late);
        await until(`late ready state ${state}`, () => late.ready(state));
        assert.notEqual(first.stream, late.stream);
      }
    }
    send?.({ type: "bye" });
    if (materials) {
      step = "resource retirement";
      await probe(port);
    }
    for (const p of players) if (children.has(p.name)) await leave(p);
    const final = await finish(host);
    checkClicks(final, clicks);
    if (undrawn) {
      const drawn = new Set(of(final, "undrawn").map((r) => r.drawn));
      assert.equal(drawn.size, 1, "the host drew");
      // One frame publishes twice: the first drawn one, once before its draw.
      const frames = of(final, "sample").map((r) => r.process_frame);
      const again = frames.filter((f, i) => f === frames[i - 1]);
      assert.equal(again.length, 1, "frames published twice");
    }
    console.log(`run ${run} passed`);
  } finally {
    input?.stopKeepalive();
    input?.socket.destroy();
    for (const watcher of watchers) watcher.close();
  }
}
async function selfTest() {
  assert.throws(() => checkPoint([321, 180], 320, 180), /wrong click point/);
  assert.throws(() => advance("0", "2", "012"), /wrong state order/);
  assert.throws(() => advance("01", "!", "01R23"), /refused version/);
  const pixel = { width: 1, height: 1, data: new Uint8Array([0, 0, 0, 255]) };
  await assert.rejects(
    checkPixels(pixel, { ...pixel, data: new Uint8Array([0, 1, 0, 255]) }),
    /changed pixel/,
  );
  assert.throws(() => newer(8, 8), /stale picture/);
  const draw = { stream_id: "a", seq: 1, frame: 7, session_id: "b" } as Row;
  assert.throws(
    () =>
      version(
        [
          { ...draw, event: "selected", version: 2 },
          { ...draw, event: "sample", version: 1 },
        ],
        draw,
      ),
    /swapped version/,
  );
  console.log("6 live checks passed");
}
process.on("exit", stop);
for (const signal of ["SIGTERM", "SIGINT", "SIGHUP"])
  process.on(signal, () => process.exit(2));
(dir === "--self-test" ? selfTest() : play()).catch((error) => {
  console.error(`run ${run} ${step}`, error);
  process.exit(error instanceof Unknown ? 2 : 1);
});
