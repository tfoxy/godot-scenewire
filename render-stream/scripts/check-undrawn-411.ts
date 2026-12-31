// A headless Godot 4.1.1 host, which never draws, serves a WebSocket viewer. Every state must be one
// finished iteration (fixtures/engine-411/undrawn.gd). Needs the cached template and a built capture.
//   scripts/heavy.sh undrawn-411 --cpu 2 -- mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/check-undrawn-411.ts <empty out dir>
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { homedir } from "node:os";
import { join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { resolveRecording } from "./lib/render-stream-2";

const out = resolve(process.argv[2]);
const stream = resolve(import.meta.dirname, "..");
const cases = [
  "moving",
  "still",
  "force-sync",
  "handler-draws",
  "handler-draws-alone",
];

/** Everything one viewer receives, in the framing of a recording. */
async function view(port: string, token: string): Promise<Buffer> {
  const parts: Buffer[] = [];
  let streamId = "";
  const ws = new WebSocket(`ws://${port}/render-stream`, "render-stream.24");
  ws.binaryType = "arraybuffer";
  ws.addEventListener("open", () =>
    ws.send(
      JSON.stringify({
        type: "hello",
        protocol: "render-stream/24",
        receiver: "undrawn-411",
        receiver_kind: "gsw-canvas",
        credit_stage: "submitted",
        credit_window: 1,
        inbound_buffer_bytes: 16777216,
        token,
        manifest_sha256: null,
        presentation_backing_w: 640,
        presentation_backing_h: 360,
        presentation_css_w: 640,
        presentation_css_h: 360,
        dpr_milli: 1000,
        texture_encodings: "decoded",
        gpu_formats: "rgba8",
      }),
    ),
  );
  ws.addEventListener("message", ({ data }) => {
    if (typeof data === "string") return;
    const bytes = Buffer.from(data);
    const start = parts.length ? 0 : 8; // the first record follows the magic
    parts.push(bytes);
    const record = JSON.parse(
      bytes.toString(
        "utf8",
        start + 8,
        start + 8 + bytes.readUInt32LE(start + 4),
      ),
    );
    if (record.type === "session") streamId = record.stream.stream_id;
    if (record.type !== "transaction") return;
    const { seq } = record;
    const t_us = Math.round(performance.now() * 1000);
    ws.send(
      JSON.stringify({
        type: "ack",
        stream_id: streamId,
        seq,
        stage: "submitted",
        t_us,
      }),
    );
  });
  await once(ws, "close");
  return Buffer.concat(parts);
}

async function run(name: string) {
  const dir = join(out, name);
  mkdirSync(join(dir, ".godot"), { recursive: true });
  writeFileSync(join(dir, ".godot/global_script_class_cache.cfg"), "list=[]\n");
  writeFileSync(
    join(dir, "project.godot"),
    "config_version=5\n[application]\nrun/max_fps=60\nrun/flush_stdout_on_print=true\n[display]\nwindow/size/viewport_width=640\nwindow/size/viewport_height=360\n",
  );
  writeFileSync(
    join(dir, "main.gd"),
    readFileSync(join(stream, "fixtures/engine-411/undrawn.gd")),
  );
  const env = Object.fromEntries(
    Object.entries(process.env).filter(
      ([key]) => !/^(GRC|RS)_|DISPLAY$/.test(key),
    ),
  );
  const host = spawn(
    join(
      homedir(),
      ".cache/godot-render-stream/templates/4.1.1-stable/linux_release.x86_64",
    ),
    [
      "--headless",
      "--audio-driver",
      "Dummy",
      "--path",
      dir,
      "--script",
      "res://main.gd",
    ],
    {
      env: {
        ...env,
        XDG_DATA_HOME: join(dir, "data"),
        RS_UNDRAWN_CASE: name,
        GRC_EXTENSION: join(
          stream,
          "capture/build/render_stream_capture_4_1.gdextension",
        ),
        GRC_CALIBRATION: join(
          stream,
          "calibration/godot-4.1.1-stable-linux-release.json",
        ),
        GRC_MODE: "standby",
        GRC_ADOPT: "arm",
        GRC_EVIDENCE_DIR: join(dir, "evidence"),
        GRC_LIVE_LISTEN: "127.0.0.1:0",
        GRC_LIVE_AUTH: "token",
        GRC_LIVE_CREDIT_WINDOW_MAX: "1",
        GRC_STREAM_VERSION: "24",
        GRC_ROOT_SIZE: "presentation:640x360",
      },
      timeout: 15000,
      killSignal: "SIGKILL",
    },
  );
  const lines: string[] = [];
  let viewer: Promise<Buffer> | undefined;
  for (const pipe of [host.stdout, host.stderr])
    createInterface({ input: pipe }).on("line", (line) => {
      lines.push(line);
      // The last case has no viewer: only the handler's own draws publish.
      if (!line.startsWith("listening ") || name === "handler-draws-alone")
        return;
      const token = readFileSync(
        join(dir, "evidence/live-token"),
        "utf8",
      ).trim();
      const wait = name === "still" ? 1000 : 0; // join long after the last change
      viewer = new Promise((done) => setTimeout(done, wait)).then(() =>
        view(line.slice(10), token),
      );
    });
  const [code] = await once(host, "close");
  const log = lines.join("\n");
  writeFileSync(join(dir, "host.log"), log);
  assert.equal(code, 0, `${name}: host exit, see ${dir}/host.log`);
  assert(!/ERROR:/.test(log), `${name}: error in ${dir}/host.log`);
  assert.match(log, /predraw pump: connected/);
  const [, drawn, handler, busy] =
    log.match(/^drawn (\d+) handler (\d+) busy (\d+)$/m) ?? [];
  assert.equal(drawn, "0", `${name}: the host drew`);
  assert(
    Number(handler) > 200 && busy === handler,
    `${name}: ${busy} of ${handler} detach busy`,
  );
  if (name === "handler-draws-alone") {
    const published = Number(log.match(/^published (\d+)$/m)?.[1]);
    console.log(
      `${name}: ${published} published, handler ran ${handler} times`,
    );
    assert(published > 200, `${name}: iterations left out`);
    return;
  }
  assert(viewer, `${name}: no listener`);
  const bytes = await viewer;
  writeFileSync(join(dir, "viewer.bin"), bytes);
  assert(bytes.length > 0, `${name}: nothing arrived`);

  const { transactions } = resolveRecording(bytes);
  const heights = transactions.map(({ state }) =>
    ["1,0,0,1", "0,1,0,1", "0,0,1,1"].map((color) => {
      const item = state.items.find((i) =>
        i.commands.some((c) => String(c.color) === color),
      );
      assert(item, `${name}: no item of color ${color}`);
      return item.xform[5];
    }),
  );
  const mixed = heights.filter(
    ([body, hud, marker]) => body !== hud || body !== marker,
  );
  const last = heights.at(-1) ?? [];
  console.log(
    `${name}: ${heights.length} states, ${mixed.length} mixed, last ${last}, handler ran ${handler} times`,
  );
  if (name === "still") {
    assert(heights.length > 0, "a late viewer gets the still picture");
    assert.deepEqual(heights[0], [77, 77, 77]);
  } else assert(heights.length > 60, `${name}: too few states`);
  // A script that calls force_sync() in the middle of every frame can have that moment sent.
  // The handler's own draw is sent too, to a viewer that joins with it.
  if (name === "handler-draws" && mixed[0] === heights[0]) mixed.shift();
  if (name !== "force-sync")
    assert.equal(mixed.length, 0, `${name}: mixed iterations`);
}

const results = await Promise.allSettled(cases.map(run));
for (const result of results)
  if (result.status === "rejected") console.error(result.reason);
if (results.some(({ status }) => status === "rejected")) process.exit(1);
