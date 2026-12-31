// Replay the late viewer's live messages and bodies unchanged. Pace by submitted
// acknowledgements so the two pictures never race a browser or host clock.
import assert from "node:assert/strict";
import { EventEmitter, once } from "node:events";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import type { Page, WebSocketRoute } from "@playwright/test";
import { decodeRecording } from "../lib/render-stream-2";

export async function lateViewer(
  page: Page,
  url: string,
  host: string,
  out: string,
) {
  const late = join(host, "late");
  const bytes = readFileSync(join(late, "recording.rs24"));
  const { records } = decodeRecording(bytes, 24);
  const log = readFileSync(join(host, "stdout.log"), "utf8");
  function frame(marker: string) {
    const match = log.match(new RegExp(`once-late ${marker} frame=(\\d+)`));
    assert.ok(match, marker);
    return Number(match[1]);
  }
  const second = frame("drawing 2");
  const freed = [frame("freed 1"), frame("freed 2")];
  const messages = new EventEmitter();
  // Release each shader response only after a submitted picture without the original inputs.
  const gates = freed.map((_, step) => once(messages, `freed-${step}`));
  const shaders = new Map<string, number>();
  await page.route("**/resources/sha256/*", async (route) => {
    const hash = new URL(route.request().url()).pathname.split("/").pop()!;
    const step = shaders.get(hash);
    if (step !== undefined) await gates[step];
    await route.fulfill({ path: join(late, "bodies", hash) });
  });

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
    let step = 0;
    const shot = () =>
      page.locator("canvas").screenshot({
        path: join(out, `step-0${step + 1}.png`),
      });
    for (const { meta, offset, byte_length } of records) {
      if (meta.type === "end") await shot();
      if (meta.type === "transaction") {
        if (step === 0 && meta.frame >= second) {
          await shot();
          step++;
        }
        for (const shader of meta.shaders ?? []) {
          if (shader.hash) shaders.set(shader.hash, step);
        }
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
      if (meta.type === "transaction" && meta.frame >= freed[step])
        messages.emit(`freed-${step}`);
    }
  };
}
