// Replay one viewer's live messages and bodies unchanged, paced by submitted acknowledgements,
// and take a picture of each of the host's two scroll positions.

import assert from "node:assert/strict";
import { EventEmitter, once } from "node:events";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import type { Page, WebSocketRoute } from "@playwright/test";
import { decodeRecording } from "../lib/render-stream-2";

/** The canvas once two pictures 250 ms apart agree (an emitter's warm-up spans frames). */
async function settled(page: Page): Promise<Buffer> {
  const canvas = page.locator("canvas");
  let last = await canvas.screenshot();
  for (let i = 0; i < 20; i++) {
    await page.waitForTimeout(250);
    const next = await canvas.screenshot();
    if (next.equals(last)) return next;
    last = next;
  }
  throw new Error("the replayed picture did not settle");
}

export async function repeatedViewer(
  page: Page,
  url: string,
  host: string,
  viewer: string,
  out: string,
) {
  const source = join(host, viewer);
  const bytes = readFileSync(join(source, "recording.rs24"));
  const { records } = decodeRecording(bytes, 24);
  const log = readFileSync(join(host, "stdout.log"), "utf8");
  const match = log.match(/repeated-layers scroll frame=(\d+)/);
  assert.ok(match, "the host did not scroll");
  // Nothing changes for 30 frames on either side of the scroll, so the boundary has slack.
  const scroll = Number(match[1]) - 15;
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
  return async () => {
    if (!socket) await wait("hello");
    assert.ok(socket, "client did not send hello");
    let step = 1;
    const shot = async () =>
      writeFileSync(join(out, `step-0${step}.png`), await settled(page));
    for (const { meta, offset, byte_length } of records) {
      if (meta.type === "end") await shot();
      if (meta.type === "transaction" && step === 1 && meta.frame >= scroll) {
        await shot();
        step = 2;
      }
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
    assert.equal(step, 2, "no transaction at the second scroll position");
  };
}
