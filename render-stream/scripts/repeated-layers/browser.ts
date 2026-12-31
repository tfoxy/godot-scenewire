// Replay one viewer's live messages and bodies unchanged, paced by submitted acknowledgements,
// and take a picture of each of the host's two scroll positions.

import assert from "node:assert/strict";
import { EventEmitter, once } from "node:events";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import type { Page, WebSocketRoute } from "@playwright/test";
import { decodeRecording } from "../lib/render-stream-2";

/** The canvas once `agreeing` pictures in a row, 250 ms apart, equal the one before them (an
 * emitter's warm-up spans frames). */
export async function settled(page: Page, agreeing = 1): Promise<Buffer> {
  const canvas = page.locator("canvas");
  let last = await canvas.screenshot();
  for (let i = 0, same = 0; i < 40; i++) {
    await page.waitForTimeout(250);
    const next = await canvas.screenshot();
    same = next.equals(last) ? same + 1 : 0;
    if (same === agreeing) return next;
    last = next;
  }
  throw new Error("the replayed picture did not settle");
}

/** Serve one viewer's recorded messages and bodies to the page. The returned function sends them
 * unchanged, paced by submitted acknowledgements, and calls `before` ahead of each. */
export async function replayViewer(page: Page, url: string, source: string) {
  const bytes = readFileSync(join(source, "recording.rs24"));
  const { records } = decodeRecording(bytes, 24);
  await page.route("**/resources/sha256/*", async (route) => {
    const hash = new URL(route.request().url()).pathname.split("/").pop()!;
    await route.fulfill({ path: join(source, "bodies", hash) });
  });

  const messages = new EventEmitter();
  let socket: WebSocketRoute | undefined;
  await page.routeWebSocket(url, (ws) => {
    ws.onMessage((data) => {
      const message = JSON.parse(String(data));
      if (message.type === "hello") {
        socket = ws;
        messages.emit("hello");
      }
      if (message.type === "ack" && message.stage === "submitted")
        messages.emit(String(message.seq));
    });
  });
  const wait = (event: string) =>
    once(messages, event, { signal: AbortSignal.timeout(10_000) });
  return async (
    before: (meta: (typeof records)[number]["meta"]) => unknown,
  ) => {
    if (!socket) await wait("hello");
    assert.ok(socket, "client did not send hello");
    for (const { meta, offset, byte_length } of records) {
      await before(meta);
      const submitted =
        meta.type === "transaction" ? wait(String(meta.seq)) : undefined;
      socket.send(
        bytes.subarray(
          meta.type === "session" ? 0 : offset,
          offset + byte_length,
        ),
      );
      await submitted;
    }
  };
}

export async function repeatedViewer(
  page: Page,
  url: string,
  host: string,
  viewer: string,
  out: string,
) {
  const log = readFileSync(join(host, "stdout.log"), "utf8");
  const match = log.match(/repeated-layers scroll frame=(\d+)/);
  assert.ok(match, "the host did not scroll");
  // Nothing changes for 30 frames on either side of the scroll, so the boundary has slack.
  const scroll = Number(match[1]) - 15;
  const send = await replayViewer(page, url, join(host, viewer));
  return async () => {
    let step = 1;
    const shot = async () =>
      writeFileSync(join(out, `step-0${step}.png`), await settled(page));
    await send(async (meta) => {
      if (meta.type === "end") await shot();
      if (meta.type === "transaction" && step === 1 && meta.frame >= scroll) {
        await shot();
        step = 2;
      }
    });
    assert.equal(step, 2, "no transaction at the second scroll position");
  };
}
