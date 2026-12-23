// Pixel leg for an image over the context's texture limit, in the product client on SwiftShader.
// The context answers MAX_TEXTURE_SIZE 4096 or 8192, as a phone or a desktop does. The image's
// decoded, full ASTC and reduced ASTC bodies hold the same cells of plain colour, so whole, region
// and nine-patch draws of each must look the same, apart from filtering at the cell borders.
// Run from the repo root with the output of the client's build-web.sh:
//   pnpm exec tsx --conditions=development \
//     render-stream/web/client-check/astc-limit.ts <core directory> <evidence directory>
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import {
  copyFile,
  mkdir,
  readdir,
  readFile,
  writeFile,
} from "node:fs/promises";
import { join, resolve } from "node:path";
import { build } from "esbuild";
import {
  BROWSER_LAUNCH_ARGS,
  HarnessServer,
  launchHarnessBrowser,
} from "../../scripts/lib/browser-harness";
import { decodePngRgba } from "../../scripts/lib/gate-minus1-checks";
import {
  astc4096Size,
  splitRecords,
  validateRecording,
} from "../../scripts/lib/render-stream-2";

const [WIDTH, HEIGHT] = [5120, 320];
/** A cell's side in the image. It is whole ASTC blocks both there and in the reduced body. */
const CELL = 20;

const CASES = {
  decoded: { limit: 8192, directAstc: false, upload: [WIDTH, HEIGHT] },
  full: { limit: 8192, directAstc: true, upload: [WIDTH, HEIGHT] },
  reduced: { limit: 4096, directAstc: true, upload: [4096, 256] },
  halved: { limit: 4096, directAstc: false, upload: [2560, 160] },
} as const;
type Case = keyof typeof CASES;

/** The canvas areas the item draws, and where each samples the image. */
const DRAWS = {
  whole: { rect: [10, 10, 620, 40], src: null },
  region: { rect: [10, 60, 200, 200], src: [2530, 110, 50, 50] },
  "far edge": { rect: [220, 60, 200, 200], src: [5080, 280, 40, 40] },
  "nine-patch": { rect: [430, 60, 200, 200], src: [1300, 40, 100, 100] },
} as const;

const length = (n: number) => {
  const out = Buffer.alloc(4);
  out.writeUInt32LE(n);
  return out;
};
const sha256 = (bytes: Uint8Array) =>
  createHash("sha256").update(bytes).digest("hex");

function color(cellX: number, cellY: number): [number, number, number] {
  const n = Math.imul(cellX * 31 + cellY * 17 + 1, 0x9e3779b1) >>> 0;
  return [n & 255, (n >>> 8) & 255, (n >>> 16) & 255];
}

/** The image as a GRT1 body of `w` x `h`, decoded or in constant-colour ASTC blocks. */
function body(magic: Uint8Array, w: number, h: number, astc: boolean): Buffer {
  const step = astc ? 4 : 1;
  const [cols, rows] = [w / step, h / step];
  const cell = (CELL * w) / WIDTH / step;
  assert.ok(Number.isInteger(cell) && Number.isInteger(cols * rows));
  const data = Buffer.alloc(cols * rows * (astc ? 16 : 4));
  for (let y = 0; y < rows; y++)
    for (let x = 0; x < cols; x++) {
      const rgb = color(Math.floor(x / cell), Math.floor(y / cell));
      const at = y * cols + x;
      if (astc) {
        data.set([0xfc, 0xfd, 255, 255, 255, 255, 255, 255], 16 * at);
        for (const [i, c] of [...rgb, 255].entries())
          data.writeUInt16LE(c * 257, 16 * at + 8 + 2 * i);
      } else data.set([...rgb, 255], 4 * at);
    }
  const meta = Buffer.from(
    JSON.stringify({
      type: "texture-2d",
      format: astc ? "ASTC_4x4" : "RGBA8",
      width: w,
      height: h,
      mipmaps: false,
      data_bytes: data.length,
    }),
  );
  return Buffer.concat([
    magic,
    length(meta.length),
    meta,
    length(data.length),
    data,
  ]);
}

function record(meta: object, tail: Uint8Array): Buffer {
  const bytes = Buffer.from(JSON.stringify(meta));
  return Buffer.concat([
    length(4 + bytes.length + tail.length),
    length(bytes.length),
    bytes,
    tail,
  ]);
}

const tailOf = (bytes: Uint8Array) => {
  const source = Buffer.from(bytes);
  return source.subarray(8 + source.readUInt32LE(4));
};

type Picture = NonNullable<Awaited<ReturnType<typeof decodePngRgba>>>;

/** The mean and largest channel difference inside `rect`, with `b` read `shift` pixels right. */
function difference(
  a: Picture,
  b: Picture,
  rect: readonly number[],
  shift = 0,
) {
  let [sum, max, n] = [0, 0, 0];
  const [x0, y0, w, h] = rect;
  // Two pixels in, so a shifted read stays inside the draw.
  for (let y = y0 + 2; y < y0 + h - 2; y++)
    for (let x = x0 + 2; x < x0 + w - 2; x++)
      for (let c = 0; c < 3; c++) {
        const p = a.data[4 * (y * a.width + x) + c];
        const q = b.data[4 * (y * b.width + x + shift) + c];
        sum += Math.abs(p - q);
        max = Math.max(max, Math.abs(p - q));
        n++;
      }
  return { mean: sum / n, max };
}

async function main(coreDir: string, dir: string) {
  const out = resolve(dir);
  const staticRoot = join(out, "static");
  await mkdir(join(staticRoot, "core"), { recursive: true });
  await writeFile(join(staticRoot, "favicon.ico"), "");
  for (const file of [
    "build.json",
    "rs_gsw_wasm_client.js",
    "rs_gsw_wasm_bg.wasm",
  ])
    await copyFile(join(coreDir, file), join(staticRoot, "core", file));
  await copyFile(
    join(import.meta.dirname, "index.html"),
    join(staticRoot, "index.html"),
  );
  await build({
    entryPoints: [join(import.meta.dirname, "page.ts")],
    bundle: true,
    platform: "browser",
    format: "esm",
    target: "es2022",
    conditions: ["development"],
    outfile: join(staticRoot, "page.js"),
  });

  const fixture = join(import.meta.dirname, "../../protocol/golden-24");
  const wire = await readFile(join(fixture, "scene-full.rs24"));
  const { records, errors } = splitRecords(wire, 24);
  assert.deepEqual(errors, []);
  const [sessionMeta, sceneMeta] = JSON.parse(
    await readFile(join(fixture, "scene-full.decoded.json"), "utf8"),
  ).records.map((r: { meta: object }) => r.meta);
  const bodies = new Map<string, Buffer>();
  for (const name of await readdir(join(fixture, "sha256"))) {
    const bytes = await readFile(join(fixture, "sha256", name));
    bodies.set(sha256(bytes), bytes);
  }
  const image = sceneMeta.textures[0];
  const magic = bodies.get(image.hash)?.subarray(0, 8);
  assert.ok(magic);
  const add = (w: number, h: number, astc: boolean) => {
    const bytes = body(magic, w, h, astc);
    bodies.set(sha256(bytes), bytes);
    return { hash: sha256(bytes), payload_bytes: bytes.length };
  };
  const limited = astc4096Size(WIDTH, HEIGHT);
  assert.deepEqual(limited, CASES.reduced.upload);
  const hashes = {
    decoded: add(WIDTH, HEIGHT, false),
    full: add(WIDTH, HEIGHT, true),
    reduced: add(4096, 256, true),
  };
  const variant = (encoding: string, of: object, limit: string) => ({
    encoding,
    ...of,
    format: "ASTC_4x4",
    params: `astcenc-5.3.0/4x4/ldr-linear/fastest${limit}`,
  });
  const { canvas, ...head } = image;
  const texture = (granted: boolean) => ({
    ...head,
    ...hashes.decoded,
    width: WIDTH,
    height: HEIGHT,
    variants: granted
      ? [
          variant("astc", hashes.full, ""),
          variant("astc4096", hashes.reduced, "/max4096"),
        ]
      : [],
    canvas,
  });

  const floats: number[] = [];
  const at = (...values: number[]) => {
    const f = floats.length;
    floats.push(...values);
    return f;
  };
  const white = [1, 1, 1, 1];
  const commands: object[] = [];
  for (const [name, { rect, src }] of Object.entries(DRAWS))
    commands.push(
      src === null
        ? {
            op: "add_texture_rect",
            tex: image.id,
            tile: false,
            transpose: false,
            f: at(...rect, ...white),
          }
        : name === "nine-patch"
          ? {
              op: "add_nine_patch",
              tex: image.id,
              x_axis: "stretch",
              y_axis: "stretch",
              draw_center: true,
              f: at(...rect, ...src, 20, 20, 20, 20, ...white),
            }
          : {
              op: "add_texture_rect_region",
              tex: image.id,
              transpose: false,
              clip_uv: true,
              f: at(...rect, ...src, ...white),
            },
    );
  // Item 1 draws everything. The block after `item_f32` and `canvas_f32` is `cmd_f32`.
  const source = tailOf(records[1].bytes);
  const blocks = sceneMeta.blocks as { name: string; count: number }[];
  let from = 4;
  const parts: Buffer[] = [source.subarray(0, 4)];
  for (const block of blocks) {
    const size = source.readUInt32LE(from);
    const data =
      block.name === "cmd_f32"
        ? Buffer.from(new Float32Array(floats).buffer)
        : source.subarray(from + 4, from + 4 + size);
    parts.push(length(data.length), data);
    from += 4 + size;
  }
  const tail = Buffer.concat(parts);
  const transaction = (granted: boolean) =>
    record(
      {
        ...sceneMeta,
        unsupported: sceneMeta.unsupported.filter(
          (row: { reason: string }) => row.reason === "unknown-texture",
        ),
        items: sceneMeta.items.map(
          (item: { id: number; commands: { op: string }[] }) => ({
            ...item,
            // The transaction's own list of refused commands names the others.
            commands:
              item.id === 1
                ? commands
                : item.commands.filter((c) => c.op === "unsupported"),
          }),
        ),
        textures: [texture(granted), ...sceneMeta.textures.slice(1)],
        blocks: blocks.map((b) =>
          b.name === "cmd_f32" ? { ...b, count: floats.length } : b,
        ),
      },
      tail,
    );
  const session = (granted: boolean) => {
    const m = structuredClone(sessionMeta);
    Object.assign(m.stream, { transport: "websocket", connection: 1 });
    Object.assign(m.resources, {
      fetch: "http",
      http_path: "/resources/",
      texture_delivery: granted
        ? { mode: "astc", encoder: "astcenc-5.3.0" }
        : { mode: "passthrough", encoder: null },
    });
    return Buffer.concat([
      wire.subarray(0, 8),
      record(m, tailOf(records[0].bytes)),
    ]);
  };

  // A live stream has no end record; the validator must object to nothing else.
  for (const granted of [true, false]) {
    const problems = validateRecording(
      Buffer.concat([session(granted), transaction(granted)]),
    );
    assert.deepEqual(
      problems.filter((p) => !p.startsWith("recording-incomplete")),
      [],
    );
  }

  const pictures = {} as Record<Case, Picture>;
  let restored: Picture | undefined;
  for (const [name, want] of Object.entries(CASES) as [
    Case,
    (typeof CASES)[Case],
  ][]) {
    const server = new HarnessServer({
      staticRoot,
      evidenceRoot: out,
      allowedLegNonces: [],
      role: "resource",
    });
    for (const [hash, bytes] of bodies)
      server.setResource(`/resources/${hash}`, bytes);
    const { origin } = await server.start();
    const { browser } = await launchHarnessBrowser({
      args: [
        ...BROWSER_LAUNCH_ARGS.filter((arg) => !arg.startsWith("--use-angle=")),
        "--use-angle=swiftshader",
        "--enable-unsafe-swiftshader",
      ],
    });
    try {
      const page = await browser.newPage();
      page.on("pageerror", (error) => console.error(error));
      await page.addInitScript((limit) => {
        const proto = WebGL2RenderingContext.prototype;
        const { getParameter, compressedTexImage2D, texImage2D } = proto;
        const sizes: number[][] = [];
        Object.assign(window, { uploadSizes: sizes, textureLimit: limit });
        Object.assign(proto, {
          getParameter(this: WebGL2RenderingContext, name: number) {
            const value = getParameter.call(this, name);
            const { textureLimit } = window as unknown as {
              textureLimit: number;
            };
            return name === 0x0d33 ? Math.min(textureLimit, value) : value;
          },
          compressedTexImage2D(
            this: WebGL2RenderingContext,
            ...args: unknown[]
          ) {
            sizes.push([args[3] as number, args[4] as number]);
            Reflect.apply(compressedTexImage2D, this, args);
          },
          texImage2D(this: WebGL2RenderingContext, ...args: unknown[]) {
            if (ArrayBuffer.isView(args[8]))
              sizes.push([args[3] as number, args[4] as number]);
            Reflect.apply(texImage2D, this, args);
          },
        });
      }, want.limit);
      let encodings = "";
      const acks: string[] = [];
      const url = `${origin.replace("http:", "ws:")}/render-stream`;
      await page.routeWebSocket(url, (ws) => {
        ws.onMessage((text) => {
          const control = JSON.parse(String(text));
          if (control.type === "ack")
            acks.push(`${control.stage} ${control.seq}`);
          if (control.type !== "hello") return;
          encodings = control.texture_encodings;
          const granted = encodings.split(",").includes("astc");
          ws.send(session(granted));
          ws.send(transaction(granted));
        });
      });
      await page.goto(origin);
      await page.waitForFunction(() => window.__rsc?.ready);
      await page.evaluate(
        ({ url, origin, directAstc }) =>
          window.__rsc.mount({
            endpoint: { url, resourceBase: origin, protocol: 24, token: null },
            core: {
              glueUrl: "/core/rs_gsw_wasm_client.js",
              wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
            },
            directAstc,
            creditWindow: 2,
          }),
        { url, origin, directAstc: want.directAstc },
      );
      const large = () =>
        page.evaluate(() =>
          (window as unknown as { uploadSizes: number[][] }).uploadSizes.filter(
            ([w]) => w >= 2048,
          ),
        );
      const deadline = Date.now() + 15_000;
      while (!acks.includes("applied 1") || (await large()).length === 0) {
        const statuses = await page.evaluate(() => window.__rsc.statuses);
        assert.ok(
          Date.now() < deadline && !statuses.some((s) => s.kind === "failed"),
          `${name}: no picture: ${JSON.stringify({ encodings, acks, statuses })}`,
        );
        await page.evaluate(
          () => new Promise((r) => requestAnimationFrame(() => r(null))),
        );
      }
      for (let i = 0; i < 10; i++)
        await page.evaluate(
          () => new Promise((r) => requestAnimationFrame(() => r(null))),
        );
      assert.equal(
        encodings,
        want.directAstc
          ? `block,astc,astcmax${want.limit},decoded`
          : "block,decoded",
      );
      assert.deepEqual(await large(), [want.upload], name);
      const got = want.directAstc
        ? name === "full"
          ? "full"
          : "reduced"
        : "decoded";
      for (const [body, { hash }] of Object.entries(hashes))
        assert.equal(
          server.getHits(`/resources/${hash}`).get,
          body === got ? 1 : 0,
          `${name}: GETs of the ${body} body`,
        );
      const picture = await page.locator("canvas").screenshot();
      const path = join(out, `${name}.png`);
      await writeFile(path, picture);
      const decoded = await decodePngRgba(path);
      assert.ok(decoded);
      pictures[name] = decoded;
      console.log(
        `ok ${name}: ${encodings}, uploaded ${want.upload.join("x")}`,
      );
      if (name !== "full") continue;

      // The context comes back with a smaller limit, as on another GPU.
      await page.evaluate((limit) => {
        Object.assign(window, { textureLimit: limit });
      }, CASES.reduced.limit);
      assert.ok(await page.evaluate(() => window.__rsc.loseAndRestore(100)));
      const until = Date.now() + 15_000;
      while ((await large()).length < 2) {
        assert.ok(Date.now() < until, "nothing was uploaded after the restore");
        await page.evaluate(
          () => new Promise((r) => requestAnimationFrame(() => r(null))),
        );
      }
      for (let i = 0; i < 10; i++)
        await page.evaluate(
          () => new Promise((r) => requestAnimationFrame(() => r(null))),
        );
      assert.deepEqual(await large(), [want.upload, CASES.reduced.upload]);
      const hits = (hash: string) => server.getHits(`/resources/${hash}`).get;
      assert.deepEqual(
        [hashes.decoded, hashes.full, hashes.reduced].map((b) => hits(b.hash)),
        [0, 1, 1],
        "GETs after the restore",
      );
      const restoredPath = join(out, "restored.png");
      await writeFile(restoredPath, await page.locator("canvas").screenshot());
      restored = await decodePngRgba(restoredPath);
      console.log("ok restored: the reduced body replaced the full one");
    } finally {
      await browser.close();
      await server.stop();
    }
  }

  assert.ok(restored);
  assert.deepEqual(
    Buffer.from(restored.data),
    Buffer.from(pictures.reduced.data),
    "a restored context draws the reduced picture",
  );

  const report: Record<string, unknown> = {};
  for (const [area, { rect }] of Object.entries(DRAWS)) {
    // A plain area would match anything.
    const flat = difference(
      pictures.decoded,
      { ...pictures.decoded, data: Buffer.alloc(pictures.decoded.data.length) },
      rect,
    );
    assert.ok(flat.mean > 20, `${area} drew nothing`);
    for (const name of ["full", "reduced", "halved"] as const) {
      const diff = difference(pictures.decoded, pictures[name], rect);
      const shifted = [-1, 1].map(
        (by) => difference(pictures.decoded, pictures[name], rect, by).mean,
      );
      report[`${area}, ${name}`] = { ...diff, shifted };
      console.log(
        `${area}, ${name}: mean ${diff.mean.toFixed(3)}, max ${diff.max}, shifted by a pixel ${shifted.map((n) => n.toFixed(3)).join(" / ")}`,
      );
    }
    const { mean } = report[`${area}, full`] as { mean: number };
    assert.ok(mean < 0.5, `${area}: full ASTC is not the decoded picture`);
    const reduced = report[`${area}, reduced`] as {
      mean: number;
      shifted: number[];
    };
    assert.ok(
      reduced.shifted.every((n) => n > 2 * reduced.mean),
      `${area}: the reduced picture is shifted`,
    );
    const halved = report[`${area}, halved`] as { mean: number };
    assert.ok(
      reduced.mean <= halved.mean,
      `${area}: reduced ASTC is further off than the halved decoded picture`,
    );
  }
  await writeFile(join(out, "report.json"), JSON.stringify(report, null, 2));
  console.log("PASS");
}

const [coreDir, dir] = process.argv.slice(2);
assert.ok(
  coreDir && dir,
  "usage: astc-limit.ts <core directory> <evidence directory>",
);
await main(coreDir, dir);
