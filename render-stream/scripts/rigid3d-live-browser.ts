// Run b of run-rigid3d-live.sh: the browser client on the main thread, with real mouse clicks in
// the page, while a texture is late, the picture's connection is cut, the graphics context is lost
// and after a reload. The driver has the host. Run bx plans A and clicks on B, so it has to fail.
import assert from "node:assert/strict";
import { mkdirSync } from "node:fs";
import type { Page } from "@playwright/test";
import {
  launchHarnessBrowser,
  SABOTAGE_SWIFTSHADER_ARGS,
} from "./lib/browser-harness";
import { decodePngRgba } from "./lib/gate-minus1-checks";
import * as model from "./lib/rigid3d-materials-model";
import * as live from "./rigid3d-live";

/** What the wire showed of one connection of the picture. */
interface View {
  stream_id: string;
  session_id: string;
  pictures: { seq: number; frame: number; encoding: string }[];
  submitted: number[];
}
type Press = { event: string; pressed: boolean; position: number[] };

export async function browse(
  port: number,
  origin: string,
  credentials: { token: string; input: string },
  clicks: live.Click[],
  until: (what: string, done: (host: live.Row[]) => boolean) => Promise<void>,
) {
  const out = `${live.dir}/browser`;
  mkdirSync(out);
  const { browser } = await launchHarnessBrowser({
    args: [...SABOTAGE_SWIFTSHADER_ARGS, "--force-color-profile=srgb"],
  });
  const page: Page = await browser.newPage({
    viewport: { width: 640, height: 360 },
  });
  page.on("pageerror", (error) => console.log(error));
  page.on("console", (m) => console.log(m.type(), m.text()));
  await page.addInitScript(
    `live = ${JSON.stringify({ host: `127.0.0.1:${port}`, ...credentials })}`,
  );

  const views: View[] = [];
  const sent: Press[] = [];
  page.on("websocket", (socket) => {
    let view: View | undefined;
    socket.on("framereceived", ({ payload }) => {
      const text = payload.toString("latin1");
      const grant = /"session_id":"(\w+)","stream":{"stream_id":"(\w+)"/.exec(
        text,
      );
      if (grant) {
        view = {
          session_id: grant[1],
          stream_id: grant[2],
          pictures: [],
          submitted: [],
        };
        views.push(view);
      }
      const picture =
        /"transaction","seq":(\d+),"frame":(\d+),"encoding":"(\w+)"/g;
      for (const [, seq, frame, encoding] of text.matchAll(picture))
        view?.pictures.push({ seq: +seq, frame: +frame, encoding });
      live.wake();
    });
    socket.on("framesent", ({ payload }) => {
      const message = JSON.parse(payload.toString() || "{}");
      if (message.stage === "submitted") view?.submitted.push(message.seq);
      if (message.type === "events")
        sent.push(
          ...message.events.filter((e: Press) => e.event === "mouse_button"),
        );
      live.wake();
    });
  });

  // The host's answer waits here until the texture is released.
  let held = 0;
  let release = () => {};
  const released = new Promise<void>((done) => {
    release = done;
  });
  await page.route("**/resources/sha256/*", async (route) => {
    // Playwright's own message would show the token.
    const response = await route.fetch().catch(() => {
      throw new live.Unknown("no answer to a resource request");
    });
    if ((await response.body()).toString("latin1", 0, 4) === "GRT1") {
      held++;
      await released;
    }
    await route.fulfill({ response });
  });

  /** Waits for the client to report a picture of `state` as drawn, then checks what the page shows. */
  async function look(
    name: string,
    state: model.MaterialsState,
    missing = false,
  ) {
    let png = "";
    await until(`${name}: a drawn picture of state ${state}`, (host) => {
      const view = views.at(-1);
      const seq = view?.submitted.at(-1);
      const picture = view?.pictures.find((p) => p.seq === seq);
      if (!view || !picture) return false;
      const version = live.version(host, { ...view, ...picture });
      png = live.of(host, "png").find((r) => r.version === version)?.path ?? "";
      return !!png && version === Number(state) + 1;
    });
    const path = `${out}/${name}.png`;
    const open = missing ? 1 : 0;
    await page.waitForFunction(`client.stats().deferredPayloads === ${open}`);
    // The screen may be a few frames behind the client.
    for (const end = Date.now() + 1000; ; ) {
      await page.locator("canvas").screenshot({ path });
      try {
        if (!missing)
          await live.compare(`${live.dir}/host/${png}`, path, state);
        else {
          const picture = await decodePngRgba(path);
          assert(picture, path);
          const view = model.materialsModel(state, [0, 0, 0, 0, 0, 0], "omit");
          const score = model.scoreMaterials({ ...picture, sha256: "" }, view);
          assert.equal(score.verdict, "pass", `${path}: ${score.reason}`);
        }
        console.log(`${name}: right, ${open} resources missing`);
        return;
      } catch (error) {
        if (Date.now() > end) throw error;
      }
    }
  }

  const script: live.Click[] = [];
  const near = (actual: number[], [, x, y]: live.Click) =>
    assert(
      Math.hypot(actual[0] - x, actual[1] - y) <= 0.5,
      `${actual} is not the click point ${x},${y}`,
    );
  /** Each click is one press and one release, at its point in the page, at the host and in its physics. */
  function check(host: live.Row[]) {
    const input = live.of(host, "ingress");
    for (const pressed of [true, false]) {
      const there = input.filter((r) => r.kind === (pressed ? "down" : "up"));
      const here = sent.filter((r) => r.pressed === pressed);
      if (there.length > here.length)
        throw new live.Unknown("the host lost its focus");
      assert.deepEqual(
        [here.length, there.length],
        [script.length, script.length],
        "input count",
      );
      for (const [i, click] of script.entries()) {
        near(here[i].position, click);
        near(there[i].position, click);
      }
    }
    const picks = live.of(host, "pick").filter((r) => r.pressed);
    const planned = script.filter(([target]) => target);
    const names = [picks.map((r) => r.recipient), planned.map((c) => c[0])];
    assert.deepEqual(
      names[0],
      names[1],
      `${names[0]} instead of ${names[1]}: wrong pick`,
    );
    for (const [i, pick] of picks.entries()) {
      near(pick.position, planned[i]);
      assert.equal(pick.transition, i + 2, "press did not change state");
    }
    assert(
      live.of(host, "closed").every((r) => r.ok && r.neutral),
      "button not released",
    );
    assert(
      live.of(host, "track_received").every((r) => r.result === ""),
      "input not taken at once",
    );
  }
  async function click(name: string, point: live.Click) {
    script.push(point);
    await page.mouse.move(point[1], point[2]);
    await page.mouse.down();
    await page.mouse.up();
    await until(`${name}: release`, (host) => {
      const closed = live.of(host, "closed").length;
      if (Math.min(closed, sent.length / 2) < script.length) return false;
      check(host);
      return true;
    });
    console.log(
      `${name}: the host picked ${point[0] || "nothing"} at ${point.slice(1)}`,
    );
  }
  const draws = () => page.evaluate("client.stats().draws") as Promise<number>;
  const input = () => page.waitForFunction("track.state === 'open'");
  function renewed() {
    const [before, after] = views.slice(-2);
    assert.notEqual(after.stream_id, before.stream_id, "no fresh grant");
    assert.equal(after.session_id, before.session_id, "another session");
    assert.deepEqual(
      [after.pictures[0].seq, after.pictures[0].encoding],
      [1, "full"],
    );
  }

  // A page that hangs would keep the driver waiting.
  setTimeout(() => {
    console.error(`the page hangs, see ${out}`);
    process.exit(2);
  }, 240_000).unref();
  try {
    await page.goto(origin);
    await input();
    assert.equal(await page.evaluate("thread()"), "main");
    await look("0", "0");
    await click("click 1, texture held", clicks[0]);
    await look("1-held", "1", true);
    await click("click 2, texture held", clicks[1]);
    await look("2-held", "2", true);
    assert(held, "the texture was not held");
    release();
    await look("2-late", "2");

    await page.evaluate("cut()");
    await click("background click, connection cut", ["", 10, 10]);
    await look("2-cut", "2");
    assert.equal(views.length, 1, "the connection was not cut");
    await page.evaluate("mend()");
    await until("a new connection", () => views.length === 2);
    await look("2-mended", "2");
    renewed();

    await page.evaluate("lose()");
    const lost = await draws();
    await click("click 3, graphics context lost", clicks[2]);
    assert.equal(await draws(), lost, "a draw without a graphics context");
    await page.evaluate("restore()");
    await look("3-restored", "3");

    // From here the browser itself asks the host, which has to allow the page's origin.
    await page.unroute("**/resources/sha256/*");
    await page.reload();
    await until(
      "the old input to close",
      (host) => live.of(host, "track_closed").length > 0,
    );
    await input();
    await until("the new page's connection", () => views.length === 3);
    await look("3-reloaded", "3");
    renewed();
    await click("click 4, page reloaded", clicks[3]);
    await look("4", "4");
    for (const { submitted } of views)
      assert.deepEqual(
        submitted,
        submitted.map((_, i) => i + 1),
        "one answer for each picture",
      );
    return check;
  } finally {
    await browser.close();
  }
}
