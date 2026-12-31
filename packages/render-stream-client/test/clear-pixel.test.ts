// @vitest-environment node
// Opt in with GSW_STREAM_CLEAR_PIXEL=1. Build the production wasm locally, offline, first:
// render-stream/scripts/build-rs-core.sh --wasm-only
// Like the test-harness Rust pixel tests, this opens headless Chromium and reads executor bytes.

import { createHash } from "node:crypto";
import { readFile } from "node:fs/promises";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { constants, zstdCompressSync } from "node:zlib";
import { chromium } from "@playwright/test";
import { build } from "esbuild";
import { expect, it } from "vitest";
import { glueFactory } from "../scripts/glue-factory.mjs";

const root = fileURLToPath(new URL("../../..", import.meta.url));
const enabled = process.env.GSW_STREAM_CLEAR_PIXEL === "1";

/** A resource-free rectangle over the unchanged golden session's host clear colour. */
async function recording(
  live = false,
  clip = false,
  movement?: { sequence: number; frame: number; reparent: boolean },
): Promise<string> {
  const dir = join(root, "render-stream/protocol/golden-24");
  const original = await readFile(join(dir, "draw-full.rs24"));
  const decoded = JSON.parse(
    await readFile(join(dir, "draw-full.decoded.json"), "utf8"),
  );
  const scene = JSON.parse(
    await readFile(join(dir, "scene-full.decoded.json"), "utf8"),
  );
  const tx = decoded.records[1].meta;
  const rect = scene.records[4].meta.items
    .flatMap((item: { commands?: { op: string }[] }) => item.commands ?? [])
    .find((command: { op: string }) => command.op === "add_rect");
  tx.unsupported = [];
  tx.canvases[0].items = [1];
  tx.items = [tx.items[0]];
  tx.items[0].commands = [{ ...rect, f: 0 }];
  tx.textures = [];
  tx.meshes = [];
  tx.shaders = [];
  tx.materials = [];
  const floats: Record<string, number[]> = {
    item_f32: [1, 0, 0, 1, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0],
    canvas_f32: [1, 0, 0, 1, 0, 0, 1, 1, 1, 1],
    cmd_f32: [0, 0, 4, 4, 1, 0.5, 0.25, 0.5],
  };
  if (clip) {
    const parent = tx.items[0];
    const child = structuredClone(parent);
    child.id = 2;
    child.draw_index = 1;
    child.parent = { kind: "item", id: 1 };
    parent.children = [2];
    parent.clip = true;
    parent.custom_rect = true;
    parent.commands = [];
    tx.items.push(child);
    floats.item_f32 = [
      1,
      0,
      0,
      1,
      0,
      0,
      1,
      1,
      1,
      1,
      1,
      1,
      1,
      1,
      0,
      0,
      2,
      2,
      ...floats.item_f32!,
    ];
  }
  if (movement) {
    tx.seq = movement.sequence;
    tx.frame = movement.frame;
    const parent = tx.items[0];
    const child = structuredClone(parent);
    parent.children = movement.reparent ? [] : [2];
    if (movement.reparent) tx.canvases[0].items.push(2);
    else child.parent = { kind: "item", id: 1 };
    child.id = 2;
    child.draw_index = 1;
    child.commands[0].f = 8;
    tx.items.push(child);
    const control = [1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 30, 40];
    parent.custom_rect = true;
    child.custom_rect = true;
    // The child's local transform composes with the parent's (20,30).
    floats.item_f32 = [
      1,
      0,
      0,
      1,
      20,
      30,
      ...control,
      0,
      1,
      -1,
      0,
      ...(movement.reparent ? [80, 20] : [60, -10]),
      ...control,
    ];
    floats.cmd_f32 = [0, 0, 30, 40, 1, 0, 0, 1, 0, 0, 30, 40, 0, 1, 0, 1];
  }
  const blocks = tx.blocks.map((b: { name: string; count: number }) => {
    const values = floats[b.name] ?? [];
    b.count = values.length;
    return Buffer.from(new Float32Array(values).buffer);
  });
  const u32 = (n: number) => {
    const out = Buffer.alloc(4);
    out.writeUInt32LE(n);
    return out;
  };
  const meta = Buffer.from(JSON.stringify(tx));
  const body = Buffer.concat([
    u32(meta.length),
    meta,
    u32(blocks.length),
    ...blocks.flatMap((b: Buffer) => [u32(b.length), b]),
  ]);
  const sessionEnd = 12 + original.readUInt32LE(8);
  let session = original.subarray(0, sessionEnd);
  if (live) {
    const meta = decoded.records[0].meta;
    meta.stream.transport = "websocket";
    meta.stream.connection = 1;
    meta.resources.fetch = "http";
    meta.resources.http_path = "/resources/{hash}";
    let payload = original.subarray(16 + original.readUInt32LE(12), sessionEnd);
    if (movement) {
      // The picture is wider than the host's window. Godot rounded its
      // content target to 1920 x 822 and centered it vertically.
      Object.assign(meta.viewport, {
        logical_size: [2520, 1080],
        presentation_size: [2520, 1080],
        host_window_size: [1920, 1080],
        host_size_status: "degenerate-window",
        stretch: {
          mode: "canvas_items",
          aspect: "keep",
          scale_mode: "fractional",
        },
      });
      const blocks: number[][] = decoded.records[0].blocks;
      blocks[2] = [0, 0, 2520, 1080];
      blocks[3] = [1920 / 2520, 0, 0, 822 / 1080, 0, 129];
      payload = Buffer.concat([
        u32(blocks.length),
        ...blocks.flatMap((values) => [
          u32(values.length * 4),
          Buffer.from(new Float32Array(values).buffer),
        ]),
      ]);
    }
    const json = Buffer.from(JSON.stringify(meta));
    const body = Buffer.concat([u32(json.length), json, payload]);
    session = Buffer.concat([original.subarray(0, 8), u32(body.length), body]);
  }
  return Buffer.concat([session, u32(body.length), body]).toString("base64");
}

it.skipIf(!enabled)(
  "reads transparent clear and 50% coverage through the production executor",
  async () => {
    const wasmDir = join(root, "artifacts/render-stream/rs-core/latest/gsw-rs");
    const bundle = await build({
      entryPoints: [join(root, "render-stream/web/client-options-probe.ts")],
      bundle: true,
      format: "esm",
      platform: "browser",
      conditions: ["development"],
      write: false,
    });
    const productionBundle = await build({
      entryPoints: [
        join(root, "packages/render-stream-client/test/clear-pixel-probe.ts"),
      ],
      bundle: true,
      format: "esm",
      platform: "browser",
      conditions: ["development"],
      write: false,
    });
    const wasm = await readFile(join(wasmDir, "rs_gsw_wasm_bg.wasm"));
    const factory = glueFactory(
      await readFile(join(wasmDir, "rs_gsw_wasm.js"), "utf8"),
    );
    const env = { ...process.env };
    delete env.DISPLAY;
    delete env.WAYLAND_DISPLAY;
    const browser = await chromium.launch({
      headless: true,
      args: [
        "--enable-gpu",
        "--use-angle=swiftshader",
        "--enable-unsafe-swiftshader",
        "--force-color-profile=srgb",
      ],
      env,
      timeout: 20000,
    });
    try {
      const page = await browser.newPage();
      page.on("pageerror", (error) => console.error(error));
      await page.route("**/*", async (route) => {
        const name = new URL(route.request().url()).pathname;
        if (name === "/rust/rs_gsw_wasm_client.js")
          return route.fulfill({
            contentType: "text/javascript",
            body: factory,
          });
        if (name === "/rust/build.json")
          return route.fulfill({
            json: {
              schema: "render-stream-client-core/1",
              rs_core_build: "clear-pixel-test",
              rs_core_tree: "clear-pixel-test",
              wasm_sha256: createHash("sha256").update(wasm).digest("hex"),
              wasm_bytes: wasm.length,
              wasm_bindgen: "0.2.129",
              glue: "rs_gsw_wasm_client.js",
              wasm: "rs_gsw_wasm_bg.wasm",
            },
          });
        if (name.startsWith("/rust/"))
          return route.fulfill({
            contentType: name.endsWith(".wasm")
              ? "application/wasm"
              : "text/javascript",
            body: await readFile(join(wasmDir, name.slice(6))),
          });
        return route.fulfill({
          contentType: "text/html",
          body: "<!doctype html><html><body></body></html>",
        });
      });
      await page.goto("http://127.0.0.1:19762/", {
        waitUntil: "domcontentloaded",
        timeout: 60000,
      });
      await page.addScriptTag({
        content: bundle.outputFiles[0].text,
        type: "module",
      });
      await page.addScriptTag({
        content: productionBundle.outputFiles[0].text,
        type: "module",
      });
      await page.waitForFunction(() => !!window.clientOptionsProbe);
      const data = await recording();
      const run = (transparentClear?: boolean) =>
        page.evaluate((input) => window.clientOptionsProbe(input), {
          recording: data,
          transparentClear,
        });
      const off = await run();
      const explicitOff = await run(false);
      const on = await run(true);
      expect(explicitOff.pixelsSha256).toBe(off.pixelsSha256);
      for (const result of [off, explicitOff, on]) {
        expect(result.glError).toBe(0);
        expect(result.attributes).toMatchObject({
          alpha: true,
          premultipliedAlpha: true,
        });
      }
      expect(off.clear).toEqual([64, 64, 128, 255]);
      expect(on.clear).toEqual([0, 0, 0, 0]);
      const half = on.half;
      console.log(
        `executor RGBA8 bytes: off clear=${off.clear}, transparent clear=${on.clear}, half=${half}`,
      );
      expect(Math.abs(half[3] / 255 - 0.5)).toBeLessThanOrEqual(1 / 255);
      expect(half.slice(0, 3).every((v) => v <= half[3])).toBe(true);
      await page.waitForFunction(() => !!window.productionClearProbe);
      const liveData = await recording(true);
      const liveRun = (transparentClear?: boolean) =>
        page.evaluate((input) => window.productionClearProbe(input), {
          recording: liveData,
          transparentClear,
        });
      const liveOff = await liveRun();
      const liveExplicitOff = await liveRun(false);
      const liveOn = await liveRun(true);
      console.log(
        "production canvas:",
        JSON.stringify({ liveOff, liveExplicitOff, liveOn }),
      );
      expect(liveExplicitOff.pixelsSha256).toBe(liveOff.pixelsSha256);
      // Pin the full off-path image captured before the context-attribute fix.
      expect(liveOff.pixelsSha256).toBe(
        "ee124aaca20f41c54d6ba5172c43fccceaa153043f3699fd39fec38946203dfb",
      );
      expect(liveOff.clear).toEqual(off.clear);
      expect(liveOff.half).toEqual(off.half);
      for (const result of [liveOff, liveExplicitOff, liveOn]) {
        expect(result.glError).toBe(0);
        expect(result.samples).toBe(0);
        expect(result.attributes).toMatchObject({
          alpha: true,
          antialias: false,
          depth: false,
          stencil: false,
          premultipliedAlpha: true,
          preserveDrawingBuffer: false,
          desynchronized: false,
        });
      }
      expect(liveOn.clear).toEqual([0, 0, 0, 0]);
      expect(liveOn.half).toEqual(on.half);
      expect(Math.abs(liveOn.half[3] / 255 - 0.5)).toBeLessThanOrEqual(1 / 255);
      // A real wasm/executor draw through the extension host: widen only the child x band.
      const clippedData = await recording(true, true);
      const clipRun = (
        clipOutset?: readonly [number, number, number, number],
      ) =>
        page.evaluate((input) => window.productionClearProbe(input), {
          recording: clippedData,
          transparentClear: true,
          clipOutset,
        });
      const clipped = await clipRun();
      const zero = await clipRun([0, 0, 0, 0]);
      const widened = await clipRun([0, 0, 2, 0]);
      expect(zero.pixelsSha256).toBe(clipped.pixelsSha256);
      expect(clipped.horizontalBand).toEqual([0, 0, 0, 0]);
      expect(widened.horizontalBand).toEqual(widened.half);
      expect(widened.horizontalBand[3]).toBeGreaterThan(0);
      expect(widened.verticalBand).toEqual([0, 0, 0, 0]);
      expect(widened.glError).toBe(0);
      const trace = JSON.parse(
        await readFile(
          join(root, "render-stream/rs-core/tests/data/movement-replay.json"),
          "utf8",
        ),
      );
      const { frame, sequence, objects } = trace.fixture;
      const metadata = Buffer.from(
        JSON.stringify({
          type: "item_meta",
          form: "full",
          grant: {
            fields: ["instance_id", "mouse_filter"],
            groups: [],
            meta_keys: [],
          },
          strings_from: 0,
          strings: [],
          items: objects.map((o: { instanceId: string }, i: number) => [
            i + 1,
            o.instanceId,
            0,
          ]),
          blocks: [],
        }),
      );
      const record = Buffer.alloc(metadata.length + 12);
      record.writeUInt32LE(metadata.length + 8, 0);
      record.writeUInt32LE(metadata.length, 4);
      metadata.copy(record, 8);
      // A live coded connection lets the receiver exercise a real missing-base
      // resync while the host deliberately withholds its next full picture.
      const encode = (body: Buffer) =>
        zstdCompressSync(body, {
          params: { [constants.ZSTD_c_checksumFlag]: 1 },
        });
      const source = Buffer.from(
        await recording(true, false, { frame, sequence, reparent: false }),
        "base64",
      );
      const second = Buffer.from(
        await recording(true, false, {
          frame: frame + 1,
          sequence: sequence + 1,
          reparent: true,
        }),
        "base64",
      );
      const end = (buf: Buffer) => 12 + buf.readUInt32LE(8);
      const tx = (data: Buffer, seq: number, base = 0) => {
        const envelope = Buffer.alloc(24);
        envelope.writeUInt32LE(0x184d2a5b, 0);
        envelope.writeUInt32LE(16, 4);
        envelope.writeBigUInt64LE(BigInt(seq), 8);
        envelope.writeBigUInt64LE(BigInt(base), 16);
        return Buffer.concat([
          envelope,
          encode(data.subarray(end(data))),
        ]).toString("base64");
      };
      const result = await page.evaluate(
        (input) => window.productionMovementProbe(input),
        {
          session: encode(source.subarray(0, end(source))).toString("base64"),
          identity: encode(record).toString("base64"),
          trace,
          initial: tx(source, sequence),
          reparent: tx(second, sequence + 1),
          missingBase: tx(second, sequence + 3, sequence + 2),
        },
      );
      expect(result.request).toEqual(["instance_id", "mouse_filter"]);
      expect(result.bar).toBeNull();
      for (const [sample, y] of [
        [result.press, 36],
        [result.drag, 24],
      ] as const) {
        expect(sample.pixel).toEqual([255, 0, 0, 255]);
        expect(sample.hit).toMatchObject({
          handle: "a",
          drawn: [30, y],
          mapped: [30, 36],
        });
      }
      expect(result.hits).toHaveLength(4);
      expect(result.bounds).toMatchObject([
        { instanceId: objects[0].instanceId, bounds: [20, 20, 60, 50] },
        { instanceId: objects[1].instanceId, bounds: [40, 20, 40, 30] },
      ]);
      for (const [i, item] of objects.entries()) {
        expect(result.poses[i]).toMatchObject({
          instanceId: item.instanceId,
          pose: item.pose,
        });
      }
      for (const [i, t] of trace.transforms.entries()) {
        expect(result.hits[i], t.name).toMatchObject({
          handle: t.pick,
          drawn: t.drawn,
          local: t.local,
          mapped: t.mapped,
        });
      }
      console.log("movement pixels:", JSON.stringify(result));
      expect(result.original).toEqual([0, 255, 0, 255]);
      expect(result.before).toEqual([0, 0, 0, 0]);
      expect(result.vacated).toEqual([0, 0, 0, 0]);
      expect(result.lifted).toEqual([0, 255, 0, 255]);
      expect(result.redrawCounts).toEqual([1, 1]);
      expect(result.pictures).toEqual([
        { frame, sequence },
        { frame: frame + 1, sequence: sequence + 1 },
        null,
      ]);
      expect(result.resyncs).toBe(1);
      expect(result.invalidated).toBe(true);
      expect(result.liftedAgain).toEqual([0, 255, 0, 255]);
      expect(result.restored).toEqual([
        [0, 0, 0, 0],
        [0, 255, 0, 255],
      ]);
      expect(result.rejected).toBe(true);
      expect(result.reparented).toBe(true);
      expect(result.cleared).toBe(true);
      expect(result.submissions).toBe(2);
      console.log(
        "clipOutset pixels:",
        JSON.stringify({ clipped, zero, widened }),
      );
    } finally {
      await browser.close();
    }
  },
  120000,
);
