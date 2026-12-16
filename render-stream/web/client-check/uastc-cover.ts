// Compare the same opaque cover through decoded and compressed delivery.
// Run with tsx --conditions=development uastc-cover.ts <core directory> <evidence directory>.
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { EventEmitter, once } from "node:events";
import { copyFile, mkdir, readFile, writeFile } from "node:fs/promises";
import { join, resolve } from "node:path";
import { build } from "esbuild";
import { GPU_EXTENSIONS } from "../../../packages/render-stream-client/src/hello";
import type { RenderStreamCoverStats } from "../../../packages/render-stream-client/src/index";
import {
  BROWSER_LAUNCH_ARGS,
  HarnessServer,
  launchHarnessBrowser,
} from "../../scripts/lib/browser-harness";
import {
  decodeTexturePayload,
  type SessionMeta,
  splitRecords,
  type TransactionMeta,
  type TransactionTexture,
} from "../../scripts/lib/render-stream-2";
import type { ClientCheckPage } from "./page";

declare global {
  interface Window {
    coverCompressedFormats: number[];
  }
}

function u32(value: number): Buffer {
  const bytes = Buffer.alloc(4);
  bytes.writeUInt32LE(value);
  return bytes;
}

function f32Block(values: number[]): Buffer {
  const bytes = Buffer.alloc(4 * values.length);
  values.forEach((value, i) => {
    bytes.writeFloatLE(value, 4 * i);
  });
  return Buffer.concat([u32(bytes.length), bytes]);
}

function encode(meta: SessionMeta | TransactionMeta, blocks: Buffer[]): Buffer {
  const json = Buffer.from(JSON.stringify(meta));
  const record = Buffer.concat([u32(json.length), json, ...blocks]);
  return Buffer.concat([u32(record.length), record]);
}

function metaOf<T>(record: Uint8Array): T {
  const bytes = Buffer.from(record);
  return JSON.parse(bytes.subarray(8, 8 + bytes.readUInt32LE(4)).toString());
}

function frame(
  base: TransactionMeta,
  texture: TransactionTexture,
  seq: number,
  coverWidth: number,
): Buffer {
  const item = base.items[0];
  const tx: TransactionMeta = {
    ...base,
    seq,
    frame: seq,
    unsupported: [],
    canvases: [{ ...base.canvases[0], items: [1, 2, 3] }],
    items: [
      { ...item, commands: [{ op: "add_rect", aa: false, f: 0 }] },
      {
        ...item,
        id: 2,
        draw_index: 1,
        commands: [{ op: "add_rect", aa: false, f: 8 }],
      },
      {
        ...item,
        id: 3,
        draw_index: 2,
        content_version: seq,
        commands: [
          {
            op: "add_texture_rect",
            tex: 1,
            tile: false,
            transpose: false,
            f: 16,
          },
        ],
      },
    ],
    textures: [texture],
    blocks: base.blocks.map((block) => ({
      ...block,
      count: { item_f32: 54, canvas_f32: 10, cmd_f32: 24 }[block.name] ?? 0,
    })),
  };
  const identity = [1, 0, 0, 1, 0, 0, 1, 1, 1, 1];
  return encode(tx, [
    u32(tx.blocks.length),
    f32Block(
      Array.from({ length: 3 }, () => [
        ...identity,
        1,
        1,
        1,
        1,
        0,
        0,
        0,
        0,
      ]).flat(),
    ),
    f32Block(identity),
    f32Block([
      // One draw stays fully hidden. The wider draw needs a tile test in frame 2.
      32,
      32,
      128,
      128,
      1,
      0,
      0,
      0.5,
      64,
      64,
      544,
      256,
      0,
      1,
      0,
      0.5,
      0,
      0,
      coverWidth,
      360,
      1,
      1,
      1,
      1,
    ]),
    ...tx.blocks.slice(3).map(() => u32(0)),
  ]);
}

async function main(coreDir: string, evidenceDir: string) {
  const staticRoot = join(evidenceDir, "static");
  await mkdir(join(staticRoot, "core"), { recursive: true });
  await copyFile(
    join(import.meta.dirname, "index.html"),
    join(staticRoot, "index.html"),
  );
  for (const file of [
    "build.json",
    "rs_gsw_wasm_client.js",
    "rs_gsw_wasm_bg.wasm",
    "basis-worker.js",
    "basis_transcoder.wasm",
  ]) {
    await copyFile(join(coreDir, file), join(staticRoot, "core", file));
  }
  await build({
    entryPoints: [join(import.meta.dirname, "page.ts")],
    bundle: true,
    platform: "browser",
    format: "esm",
    target: "es2022",
    conditions: ["development"],
    outfile: join(staticRoot, "page.js"),
  });

  const fixtureDir = join(import.meta.dirname, "../../protocol/golden-24");
  const { store } = JSON.parse(
    await readFile(join(fixtureDir, "index.json"), "utf8"),
  ) as { store: { aliases: string[]; file: string }[] };
  const payload = (name: string) => {
    const entry = store.find(({ aliases }) => aliases.includes(name));
    assert.ok(entry, `golden-24 is missing ${name}`);
    return readFile(join(fixtureDir, entry.file));
  };
  const [wire, pixels, ktx2] = await Promise.all([
    readFile(join(fixtureDir, "uastc-opacity.rs24")),
    payload("dec.grt"),
    payload("uastc-4x4.ktx2"),
  ]);
  const sessionEnd = 12 + wire.readUInt32LE(8);
  const sessionBytes = wire.subarray(8, sessionEnd);
  const session = metaOf<SessionMeta>(sessionBytes);
  Object.assign(session.stream, { transport: "websocket", connection: 1 });
  Object.assign(session.resources, { fetch: "http", http_path: "/resources/" });
  const sessionBody = sessionBytes.subarray(8 + sessionBytes.readUInt32LE(4));
  const sessionMessage = Buffer.concat([
    wire.subarray(0, 8),
    encode(session, [sessionBody]),
  ]);
  const original = splitRecords(wire, 24)
    .records.map(({ bytes }) => metaOf<SessionMeta | TransactionMeta>(bytes))
    .find((meta): meta is TransactionMeta => meta.type === "transaction");
  assert.ok(original);
  const { width, height, data } = decodeTexturePayload(pixels, 24);
  assert.ok(data.every((byte, i) => i % 4 !== 3 || byte === 255));
  const hash = (bytes: Buffer) =>
    createHash("sha256").update(bytes).digest("hex");
  // A whole-opacity GOM1 fixture for the opaque ASTC transcode.
  const opacity = Buffer.concat([
    Buffer.from("GOM1\r\n\x1a\n"),
    u32(width),
    u32(height),
    Buffer.from([2, 1]),
  ]);
  const texture = {
    ...original.textures[0],
    hash: hash(pixels),
    width,
    height,
    payload_bytes: pixels.length,
    variants: [
      {
        encoding: "uastc" as const,
        hash: hash(ktx2),
        payload_bytes: ktx2.length,
        format: null,
        params: "basisu-1.60/uastc-l1/zstd6/linear",
        opacity: { hash: hash(opacity), payload_bytes: opacity.length },
      },
    ],
  };
  const messages = [
    frame(original, texture, 1, 640),
    frame(original, texture, 2, 512),
  ];

  const server = new HarnessServer({
    staticRoot,
    evidenceRoot: evidenceDir,
    allowedLegNonces: [],
    role: "resource",
  });
  const decodedPath = `/resources/${hash(pixels)}`;
  const uastcPath = `/resources/${hash(ktx2)}`;
  const opacityPath = `/resources/${hash(opacity)}`;
  server.setResource(decodedPath, pixels);
  server.setResource(uastcPath, ktx2);
  server.setResource(opacityPath, opacity);
  const { origin } = await server.start();
  type Sample = RenderStreamCoverStats & { seq: number };
  const results: Partial<
    Record<
      "decoded" | "uastc",
      {
        hello: {
          protocol: string;
          texture_encodings: string;
          gpu_formats: string;
        };
        requests: { decoded: number; uastc: number; opacity: number };
        compressedFormats: number[];
        frames: Sample[];
      }
    >
  > = {};
  try {
    const { browser } = await launchHarnessBrowser({
      args: [
        ...BROWSER_LAUNCH_ARGS.filter((arg) => !arg.startsWith("--use-angle=")),
        "--use-angle=swiftshader",
        "--enable-unsafe-swiftshader",
      ],
    });
    try {
      for (const delivery of ["decoded", "uastc"] as const) {
        const page = await browser.newPage();
        try {
          const extensions = GPU_EXTENSIONS.filter(
            ([family]) =>
              family === "s3tc" || family === "bptc" || family === "rgtc",
          ).map(([, extension]) => extension);
          await page.addInitScript((mask) => {
            const proto = WebGL2RenderingContext.prototype;
            const supported = proto.getSupportedExtensions;
            const extension = proto.getExtension;
            const upload = proto.compressedTexImage2D;
            window.coverCompressedFormats = [];
            proto.getSupportedExtensions = function () {
              return (
                supported.call(this)?.filter((name) => !mask.includes(name)) ??
                null
              );
            };
            proto.getExtension = function (name: string) {
              return mask.includes(name)
                ? null
                : Reflect.apply(extension, this, [name]);
            };
            proto.compressedTexImage2D = function (
              this: WebGL2RenderingContext,
              ...args: [
                target: number,
                level: number,
                format: number,
                ...rest: unknown[],
              ]
            ) {
              window.coverCompressedFormats.push(args[2]);
              Reflect.apply(upload, this, args);
            };
          }, extensions);
          const url = `${origin.replace("http:", "ws:")}/render-stream`;
          const submitted = new EventEmitter();
          let hello: NonNullable<typeof results.decoded>["hello"] | undefined;
          let send: ((message: Buffer) => void) | undefined;
          await page.routeWebSocket(url, (socket) => {
            send = (message) => socket.send(message);
            socket.onMessage((text) => {
              const control = JSON.parse(String(text));
              if (control.type === "hello") {
                const { protocol, texture_encodings, gpu_formats } = control;
                hello = { protocol, texture_encodings, gpu_formats };
                socket.send(sessionMessage);
                socket.send(messages[0]);
              } else if (
                control.type === "ack" &&
                control.stage === "submitted"
              ) {
                submitted.emit(String(control.seq));
              }
            });
          });
          const hits = () => ({
            decoded: server.getHits(decodedPath).get,
            uastc: server.getHits(uastcPath).get,
            opacity: server.getHits(opacityPath).get,
          });
          const before = hits();
          await page.goto(origin);
          const first = once(submitted, "1", {
            signal: AbortSignal.timeout(15_000),
          });
          await page.evaluate(
            ({ url, origin, delivery }) => {
              const api = (window as unknown as { __rsc: ClientCheckPage })
                .__rsc;
              api.mount({
                endpoint: {
                  url,
                  resourceBase: origin,
                  protocol: 24,
                  token: null,
                },
                core: {
                  glueUrl: "/core/rs_gsw_wasm_client.js",
                  wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
                },
                creditWindow: 1,
                resourceHoldMs: Infinity,
                ...(delivery === "uastc" && {
                  textureTranscoder: { wasmUrl: "/core/basis_transcoder.wasm" },
                }),
              });
            },
            { url, origin, delivery },
          );
          const frames: Sample[] = [];
          const sample = async (seq: number, ack: Promise<unknown>) => {
            await ack.catch(async (error) => {
              const statuses = await page.evaluate(
                () =>
                  (window as unknown as { __rsc: ClientCheckPage }).__rsc
                    .statuses,
              );
              throw new Error(
                `${delivery} frame ${seq}: ${JSON.stringify(statuses)}`,
                { cause: error },
              );
            });
            const stats = await page.evaluate(() =>
              (window as unknown as { __rsc: ClientCheckPage }).__rsc.stats(),
            );
            assert.ok(stats?.cover, "the core must expose cover diagnostics");
            frames.push({ seq, ...stats.cover });
          };
          await sample(1, first);
          assert.ok(send);
          const second = once(submitted, "2", {
            signal: AbortSignal.timeout(15_000),
          });
          send(messages[1]);
          await sample(2, second);
          assert.ok(hello);
          const after = hits();
          results[delivery] = {
            hello,
            requests: {
              decoded: after.decoded - before.decoded,
              uastc: after.uastc - before.uastc,
              opacity: after.opacity - before.opacity,
            },
            compressedFormats: await page.evaluate(
              () => window.coverCompressedFormats,
            ),
            frames,
          };
        } finally {
          await page.close();
        }
      }
    } finally {
      await browser.close();
    }
  } finally {
    await writeFile(
      join(evidenceDir, "uastc-cover.json"),
      JSON.stringify(results, null, 2),
    );
    await server.stop();
  }
  assert.equal(results.decoded?.hello.protocol, "render-stream/24");
  assert.equal(results.uastc?.hello.protocol, "render-stream/24");
  assert.deepEqual(results.decoded.requests, {
    decoded: 1,
    uastc: 0,
    opacity: 0,
  });
  assert.deepEqual(results.uastc.requests, {
    decoded: 0,
    uastc: 1,
    opacity: 1,
  });
  assert.deepEqual(results.decoded.compressedFormats, []);
  assert.match(results.uastc.hello.gpu_formats, /\bastc\b/);
  assert.ok(
    results.uastc.compressedFormats.includes(0x93b0),
    "the UASTC texture must reach an ASTC 4x4 WebGL upload",
  );
  assert.ok((results.decoded.frames[0]?.culledDraws ?? 0) > 0);
  assert.ok((results.decoded.frames[1]?.culledTiles ?? 0) > 0);
  assert.deepEqual(results.uastc.frames, results.decoded.frames);
  console.log(`GOM1 body: ${opacity.length} bytes`);
  console.table(
    Object.entries(results).flatMap(([delivery, row]) =>
      row.frames.map((frame) => ({ delivery, ...frame })),
    ),
  );
}

const [core, evidence] = process.argv.slice(2);
assert.ok(
  core && evidence,
  "usage: uastc-cover.ts <core directory> <evidence directory>",
);
await main(resolve(core), resolve(evidence));
