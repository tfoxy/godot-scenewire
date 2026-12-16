// Simulate background scheduling in Chromium's headless page, which cannot hide a tab.
import { writeFile } from "node:fs/promises";
import { join } from "node:path";
import { errors, type Page } from "@playwright/test";
import type { LifecycleProbe } from "../../web/client-check/lifecycle";
import type { ClientCheckPage } from "../../web/client-check/page";
import {
  G6L_RECONNECT_STEP,
  G6L_SETTLE_OFFSET,
  G6L_START_FRAME,
  G6L_STEP_FRAMES,
} from "./gate6l-checks";

export const LIFECYCLE_CASES = [
  "hidden-2s",
  "hidden-30s",
  "frozen-30s",
  "reload",
  "close",
  "sabotage-no-reconnect",
] as const;
export type LifecycleCase = (typeof LIFECYCLE_CASES)[number];
type Mount = Parameters<ClientCheckPage["mount"]>[0];

declare global {
  interface Window {
    __rsc: ClientCheckPage;
    __lifecycle: LifecycleProbe;
  }
}

export async function runClientLifecycle(
  page: Page,
  url: string,
  scenario: LifecycleCase,
  options: Mount,
  dir: string,
): Promise<Record<string, unknown>> {
  const reloadAt =
    G6L_START_FRAME + G6L_RECONNECT_STEP * G6L_STEP_FRAMES + G6L_SETTLE_OFFSET;
  const mount = (reloaded = false) =>
    page.evaluate(
      ({ options, scenario, reloaded, reloadShotFrame }) => {
        const probe = window.__rsc.simulateLifecycle(
          scenario === "sabotage-no-reconnect",
        );
        window.__lifecycle = probe;
        if (
          reloaded ||
          scenario.startsWith("hidden-") ||
          scenario === "frozen-30s"
        ) {
          // Hidden tabs keep one in-flight transaction. The next draw is the host's recovery.
          let skip = scenario.startsWith("hidden-") ? 1 : 0;
          probe.onSubmitted = (seq, connection) => {
            if (!reloaded && probe.end === null) return;
            const frame = window.__rsc.lastTransactionFrame;
            // Use the next fixture settle window after navigation. The fresh
            // session's first submitted frame can precede shader linkage.
            if (reloaded && frame < reloadShotFrame) return;
            const applied = probe.applied.at(-1);
            if (applied?.seq !== seq || applied.connection !== connection)
              return;
            if (skip > 0) {
              skip--;
              return;
            }
            probe.onSubmitted = undefined;
            const canvas = document.querySelector("canvas");
            if (canvas)
              probe.shot = {
                seq,
                connection,
                frame,
                // Read the draw synchronously, before Chromium discards the drawing buffer.
                png: canvas.toDataURL("image/png"),
              };
          };
        }
        window.__rsc.mount({ ...options, observeTransactions: true });
      },
      {
        options,
        scenario,
        reloaded,
        reloadShotFrame: reloadAt + G6L_STEP_FRAMES,
      },
    );
  await page.goto(url);
  await mount();
  const suspend =
    scenario.startsWith("hidden-") ||
    scenario === "frozen-30s" ||
    scenario === "sabotage-no-reconnect";
  await page.waitForFunction(
    (frame) =>
      window.__rsc.lastTransactionFrame >= frame &&
      window.__lifecycle.applied.length > 0,
    suspend ? 427 : reloadAt,
    { timeout: 25_000, polling: 10 },
  );
  const probe = () =>
    page.evaluate(() => ({
      applied: window.__lifecycle.applied,
      connections: window.__lifecycle.connections,
      start: window.__lifecycle.start,
      end: window.__lifecycle.end,
      statuses: window.__rsc.statuses,
    }));
  const saveShot = async () => {
    const shot = await page.evaluate(() => window.__lifecycle.shot);
    if (!shot?.png.startsWith("data:image/png;base64,")) return undefined;
    const { png, ...metadata } = shot;
    await writeFile(
      join(dir, "lifecycle.png"),
      Buffer.from(png.slice("data:image/png;base64,".length), "base64"),
    );
    return metadata;
  };
  if (scenario === "close") {
    const before = await probe();
    await page.close();
    return { before, closed: page.isClosed() };
  }
  if (scenario === "reload") {
    const before = await probe();
    await page.reload();
    await mount(true);
    await page.waitForFunction(
      () => window.__lifecycle.shot !== undefined,
      undefined,
      { timeout: 7_000 },
    );
    return { before, after: await probe(), shot: await saveShot() };
  }
  const lost = !scenario.startsWith("hidden-");
  const ms =
    scenario === "hidden-2s" || scenario === "sabotage-no-reconnect"
      ? 2_000
      : 30_000;
  await page.evaluate(({ ms, lost }) => window.__lifecycle.suspend(ms, lost), {
    ms,
    lost,
  });
  if (scenario === "frozen-30s") {
    let completionTimedOut = false;
    try {
      // The fixture keeps streaming after reconnect, until its scheduled quit.
      await page.waitForFunction(
        () => {
          const status = window.__rsc.statuses.at(-1)?.kind;
          return status === "ended" || status === "failed";
        },
        undefined,
        { timeout: 30_000 },
      );
    } catch (error) {
      if (!(error instanceof errors.TimeoutError)) throw error;
      completionTimedOut = true;
    }
    const result = await probe();
    const resumed =
      result.applied.filter(
        (a) => a.at >= (result.end ?? Infinity) && a.connection === 2,
      ).length >= 2;
    return {
      ...result,
      resumed,
      completionTimedOut,
      shot: await saveShot(),
    };
  }
  const resumed = await page
    .waitForFunction(
      (lost) =>
        window.__lifecycle.applied.filter(
          (a) =>
            a.at >= (window.__lifecycle.end ?? Infinity) &&
            (!lost || a.connection === 2),
        ).length >= 2,
      lost,
      { timeout: 7_000, polling: 10 },
    )
    .then(
      () => true,
      () => false,
    );
  return { ...(await probe()), resumed, shot: await saveShot() };
}
