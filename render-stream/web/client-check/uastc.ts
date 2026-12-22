// Correctness leg for the product page with BC families masked.
// Run from the repo root with the output of the client's build-web.sh:
// RS_RECEIVER_GPU_FORMAT_MASK=s3tc,bptc,rgtc pnpm exec tsx --conditions=development \
//   render-stream/web/client-check/uastc.ts <core directory> <evidence directory>
// Run with RS_RECEIVER_MAX_TEXTURE_SIDE=8 to check 16x16 decoded and 4x4 UASTC.
// Add RS_RECEIVER_TEST_UPLOAD_REFUSAL=1 to simulate a missing limit in the client probe.
// Set RS_RECEIVER_TEST_RESTORE=1 to check both sequential and overlapping KTX2 restores.
// RS_RECEIVER_UASTC_CASE=rgba masks every compressed family. transcode-failure serves corrupt KTX2 level data.
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { EventEmitter, once } from "node:events";
import {
  copyFile,
  mkdir,
  readdir,
  readFile,
  writeFile,
} from "node:fs/promises";
import { join, resolve } from "node:path";
import { build } from "esbuild";
import { GPU_EXTENSIONS } from "../../../packages/render-stream-client/src/hello";
import {
  BROWSER_LAUNCH_ARGS,
  HarnessServer,
  launchHarnessBrowser,
} from "../../scripts/lib/browser-harness";
import { splitRecords } from "../../scripts/lib/render-stream-2";
import type { ClientCheckPage } from "./page";

interface Upload {
  level: number;
  format: number;
  width: number;
  height: number;
  bytes: number;
  blocks?: number[];
  error: number;
}

declare global {
  interface Window {
    __rsc: ClientCheckPage;
    compressedUploads: Upload[];
    compressedUploadTextures: (WebGLTexture | null)[];
    decodedUploads: Upload[];
    acceptDuringRestore: () => void;
    restoreStagedAtUploads: number | null;
  }
}

function length(n: number): Buffer {
  const out = Buffer.alloc(4);
  out.writeUInt32LE(n);
  return out;
}

function withMeta(record: Uint8Array, meta: object): Buffer {
  const source = Buffer.from(record);
  const bytes = Buffer.from(JSON.stringify(meta));
  const tail = source.subarray(8 + source.readUInt32LE(4));
  return Buffer.concat([
    length(4 + bytes.length + tail.length),
    length(bytes.length),
    bytes,
    tail,
  ]);
}

async function main(
  coreDir: string,
  dir: string,
  restore: "sequential" | "overlap" | null,
): Promise<void> {
  const out = resolve(dir);
  const staticRoot = join(out, "static");
  const testRestore = restore !== null;
  const overlap = restore === "overlap";
  await mkdir(join(staticRoot, "core"), { recursive: true });
  await writeFile(join(staticRoot, "favicon.ico"), "");
  for (const file of [
    "build.json",
    "rs_gsw_wasm_client.js",
    "rs_gsw_wasm_bg.wasm",
    "basis-worker.js",
    "basis_transcoder.wasm",
  ])
    await copyFile(join(coreDir, file), join(staticRoot, "core", file));
  if (overlap) {
    await writeFile(
      join(staticRoot, "core", "restore-overlap.js"),
      `export { RENDER_STREAM_CLIENT_GLUE } from "./rs_gsw_wasm_client.js";
import createGlue from "./rs_gsw_wasm_client.js";
export default function () {
  const glue = createGlue();
  const proto = glue.GswRs.prototype;
  const stage = proto.stage_restore_transcoded;
  proto.stage_restore_transcoded = function (...args) {
    const result = stage.apply(this, args);
    if (result === 0) window.acceptDuringRestore();
    return result;
  };
  return glue;
}
`,
    );
  }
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

  const protocolDir = join(import.meta.dirname, "../../protocol");
  const fixture = join(protocolDir, "golden-24");
  const wire = await readFile(join(fixture, "scene-full.rs24"));
  const { records, errors } = splitRecords(wire, 24);
  assert.deepEqual(errors, []);
  const meta = JSON.parse(
    await readFile(join(fixture, "scene-full.decoded.json"), "utf8"),
  ).records;
  const session = meta[0].meta;
  Object.assign(session.stream, { transport: "websocket", connection: 1 });
  Object.assign(session.resources, {
    fetch: "http",
    http_path: "/resources/",
  });
  const maxSide = Number(process.env.RS_RECEIVER_MAX_TEXTURE_SIDE ?? 0);
  const testRefusal = process.env.RS_RECEIVER_TEST_UPLOAD_REFUSAL === "1";
  const mode = process.env.RS_RECEIVER_UASTC_CASE ?? "compressed";
  assert.ok(["compressed", "rgba", "transcode-failure"].includes(mode));
  const expectRgba = mode !== "compressed";
  assert.ok(!expectRgba || (!testRestore && !testRefusal && maxSide === 0));
  assert.ok(!testRestore || maxSide === 0, "use the 16x16 fixture for restore");
  assert.ok(!testRefusal || maxSide === 8);
  assert.ok(maxSide === 0 || maxSide === 8, "use 8 with these fixtures");
  if (maxSide > 0) {
    // Keep the render target inside the emulated context limit too.
    const size = [8, 8];
    Object.assign(session.viewport, {
      logical_size: size,
      presentation_size: size,
      host_window_size: size,
    });
  }
  const first = meta[1].meta;
  // Draw the two golden textures using the snapshot's existing textured items.
  const texture = meta[8].meta.textures.find(
    (t: { id: number }) => t.id === 11,
  );
  const small = meta[8].meta.textures.find((t: { id: number }) => t.id === 7);
  const uastcHash = (t: typeof texture): string =>
    t.variants.find((v: { encoding: string }) => v.encoding === "uastc").hash;
  const validUastc = uastcHash(texture);
  let uastc = validUastc;
  const bodies = join(fixture, "sha256");
  let corrupt: Buffer | undefined;
  if (mode === "transcode-failure") {
    corrupt = await readFile(join(bodies, `${validUastc}.ktx2`));
    assert.equal(
      createHash("sha256").update(corrupt).digest("hex"),
      validUastc,
    );
    const levelStart = Number(corrupt.readBigUInt64LE(80));
    assert.ok(levelStart >= 104 && levelStart + 4 <= corrupt.length);
    corrupt.fill(0, levelStart, levelStart + 4); // Break the Zstandard level frame.
    uastc = createHash("sha256").update(corrupt).digest("hex");
    texture.variants.find((v: { hash: string }) => v.hash === validUastc).hash =
      uastc;
  }
  const smallUastc = uastcHash(small);
  first.textures[0] = { ...texture, id: 1 };
  if (maxSide > 0) first.textures[4] = { ...small, id: 5 };
  const sessionRecord = withMeta(records[0].bytes, session);
  if (maxSide > 0) {
    let block = 12 + sessionRecord.readUInt32LE(4); // First block length.
    for (let i = 0; i < 2; i++) block += 4 + sessionRecord.readUInt32LE(block);
    const hostVisibleRect = block + 4;
    sessionRecord.writeFloatLE(maxSide, hostVisibleRect + 8);
    sessionRecord.writeFloatLE(maxSide, hostVisibleRect + 12);
  }
  const messages = [
    Buffer.concat([wire.subarray(0, 8), sessionRecord]),
    withMeta(records[1].bytes, first),
  ];
  const nextTextures = first.textures.slice();
  // The second transaction needs the same KTX2 for a different texture ID.
  if (testRestore)
    nextTextures[4] = {
      ...texture,
      id: 5,
      version: first.textures[4].version + 1,
    };
  const next = withMeta(records[1].bytes, {
    ...first,
    textures: nextTextures,
    seq: 2,
    frame: 2,
  });

  const mask =
    mode === "rgba"
      ? GPU_EXTENSIONS.map(([family]) => family)
      : (process.env.RS_RECEIVER_GPU_FORMAT_MASK ?? "s3tc,bptc,rgtc").split(
          ",",
        );
  const maskedExtensions = GPU_EXTENSIONS.filter(([family]) =>
    mask.includes(family),
  ).map(([, ext]) => ext);
  const server = new HarnessServer({
    staticRoot,
    evidenceRoot: out,
    allowedLegNonces: [],
    role: "resource",
  });
  for (const name of await readdir(bodies)) {
    const body = await readFile(join(bodies, name));
    server.setResource(
      `/resources/${createHash("sha256").update(body).digest("hex")}`,
      body,
    );
  }
  if (corrupt) server.setResource(`/resources/${uastc}`, corrupt);
  const { origin } = await server.start();
  try {
    // Desktop hardware can expose only BC. SwiftShader supplies ETC2 for this correctness leg.
    const { browser } = await launchHarnessBrowser({
      args: [
        ...BROWSER_LAUNCH_ARGS.filter((arg) => !arg.startsWith("--use-angle=")),
        "--use-angle=swiftshader",
        "--enable-unsafe-swiftshader",
      ],
    });
    try {
      const page = await browser.newPage();
      let uastcRequests = 0;
      page.on("request", (request) => {
        if (
          request.method() === "GET" &&
          request.url() === `${origin}/resources/${uastc}`
        )
          uastcRequests++;
      });
      const hello: { texture_encodings: string; gpu_formats: string }[] = [];
      const acks: { seq: number; stage: string }[] = [];
      const submitted = new EventEmitter();
      let advance: (() => void) | undefined;
      page.on("console", (m) => {
        if (m.type() === "error") console.error(m.text());
      });
      page.on("pageerror", (error) => console.error(error));
      await page.addInitScript(
        ({ extensions, maxSide, testRefusal, testRestore }) => {
          const proto = WebGL2RenderingContext.prototype;
          const supported = proto.getSupportedExtensions;
          const getExtension = proto.getExtension;
          const getParameter = proto.getParameter;
          const decodedUpload = proto.texImage2D;
          let readLimit = false;
          proto.getSupportedExtensions = function () {
            return (
              supported
                .call(this)
                ?.filter((ext) => !extensions.includes(ext)) ?? null
            );
          };
          const upload = proto.compressedTexImage2D;
          window.compressedUploads = [];
          window.compressedUploadTextures = [];
          window.decodedUploads = [];
          window.restoreStagedAtUploads = null;
          Object.assign(proto, {
            getParameter(this: WebGL2RenderingContext, parameter: number) {
              if (maxSide > 0 && parameter === this.MAX_TEXTURE_SIZE) {
                // The product reads this before the executor. For refusal, its first probe sees
                // the real (larger) limit and the executor sees the emulated small limit.
                if (!testRefusal || readLimit) return maxSide;
                readLimit = true;
              }
              return Reflect.apply(getParameter, this, [parameter]);
            },
            texImage2D(this: WebGL2RenderingContext, ...args: unknown[]) {
              Reflect.apply(decodedUpload, this, args);
              const [, level, format, width, height, , , , source] = args;
              if (ArrayBuffer.isView(source)) {
                window.decodedUploads.push({
                  level: Number(level),
                  format: Number(format),
                  width: Number(width),
                  height: Number(height),
                  bytes: source.byteLength,
                  error: this.getError(),
                });
              }
            },
            getExtension(this: WebGL2RenderingContext, name: string) {
              return extensions.includes(name)
                ? null
                : Reflect.apply(getExtension, this, [name]);
            },
            compressedTexImage2D(
              this: WebGL2RenderingContext,
              ...args: Parameters<typeof upload>
            ) {
              Reflect.apply(upload, this, args);
              const [, level, format, width, height, , source] = args;
              if (testRestore)
                window.compressedUploadTextures.push(
                  getParameter.call(this, this.TEXTURE_BINDING_2D),
                );
              window.compressedUploads.push({
                level,
                format,
                width,
                height,
                bytes: source.byteLength,
                ...(testRestore && {
                  blocks: Array.from(
                    new Uint8Array(
                      source.buffer,
                      source.byteOffset,
                      source.byteLength,
                    ),
                  ),
                }),
                error: this.getError(),
              });
            },
          });
        },
        { extensions: maskedExtensions, maxSide, testRefusal, testRestore },
      );
      const url = `${origin.replace("http:", "ws:")}/render-stream`;
      await page.routeWebSocket(url, (ws) => {
        advance = () => ws.send(next);
        ws.onMessage((text) => {
          const control = JSON.parse(String(text));
          if (control.type === "hello") {
            hello.push(control);
            for (const message of messages) ws.send(message);
          }
          if (control.type === "ack") {
            acks.push(control);
            if (control.stage === "submitted")
              submitted.emit(String(control.seq));
          }
        });
      });
      await page.goto(origin);
      await page.waitForFunction(() => window.__rsc?.ready);
      if (overlap) {
        // Deliver through the socket handler as soon as the new pixels reach the
        // store, while the loop is still restoring and before it can draw.
        await page.evaluate((bytes) => {
          window.WebSocket = class extends window.WebSocket {
            constructor(url: string | URL, protocols?: string | string[]) {
              super(url, protocols);
              window.acceptDuringRestore = () => {
                window.restoreStagedAtUploads = window.compressedUploads.length;
                this.dispatchEvent(
                  new MessageEvent("message", {
                    data: Uint8Array.from(bytes).buffer,
                  }),
                );
              };
            }
          };
        }, Array.from(next));
      }
      await page.evaluate(
        ({ url, origin, overlap }) =>
          window.__rsc.mount({
            endpoint: { url, resourceBase: origin, protocol: 24, token: null },
            core: {
              glueUrl: overlap
                ? "/core/restore-overlap.js"
                : "/core/rs_gsw_wasm_client.js",
              wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
            },
            textureTranscoder: { wasmUrl: "/core/basis_transcoder.wasm" },
            directAstc: false,
            creditWindow: 1,
          }),
        { url, origin, overlap },
      );
      const received = await page
        .waitForFunction(
          ({ maxSide, expectRgba }) =>
            window.__rsc.statuses.some((status) => status.kind === "failed") ||
            ((expectRgba
              ? window.decodedUploads.some(
                  (u) => u.width === 16 && u.height === 16 && u.bytes === 1024,
                )
              : window.compressedUploads.length > 0) &&
              (maxSide === 0 ||
                window.decodedUploads.some(
                  (u) => u.width === 8 && u.height === 8 && u.bytes === 256,
                )) &&
              window.__rsc.statuses.some(
                (status) => status.kind === "streaming" && status.firstFrame,
              )),
          { maxSide, expectRgba },
          { timeout: 15_000 },
        )
        .then(
          () => true,
          () => false,
        );
      if (
        maxSide > 0 &&
        received &&
        !(await page.evaluate(() =>
          window.__rsc.statuses.some((status) => status.kind === "failed"),
        ))
      ) {
        // Require another submitted frame after the replacement has reached WebGL.
        assert.ok(advance);
        const drewNext = once(submitted, "2", {
          signal: AbortSignal.timeout(15_000),
        });
        advance();
        await drewNext.catch(() => {}); // Keep the report even if the ack never arrives.
      }
      const state = () =>
        page.evaluate(() => {
          const stats = window.__rsc.stats();
          return {
            draws: stats?.draws ?? 0,
            heapBytes: stats?.heapBytes ?? 0,
            residency: stats?.residency ?? null,
            uploads: window.compressedUploads.length,
          };
        });
      const initial = await state();
      if (testRestore && received) {
        assert.ok(await page.evaluate(() => window.__rsc.loseAndRestore(200)));
        await page.waitForFunction(
          ({ draws, uploads }) =>
            window.__rsc.statuses.some((status) => status.kind === "failed") ||
            ((window.__rsc.stats()?.draws ?? 0) > draws &&
              window.compressedUploads.length > uploads),
          { draws: initial.draws, uploads: initial.uploads },
          { timeout: 15_000 },
        );
      }
      const restored = testRestore ? await state() : null;
      if (restored !== null && received) {
        const drewNext = acks.some(
          (ack) => ack.seq === 2 && ack.stage === "submitted",
        )
          ? Promise.resolve()
          : once(submitted, "2", { signal: AbortSignal.timeout(15_000) });
        if (!overlap) {
          assert.ok(advance);
          advance();
        }
        await drewNext.catch(() => {}); // Write evidence even on failure.
        // A submitted frame can defer a texture while its transcode is in flight.
        // Wait for the upload, which may happen on a later draw without an ack.
        await page
          .waitForFunction(
            () =>
              window.compressedUploads.length >= 3 ||
              window.__rsc.statuses.some((status) => status.kind === "failed"),
            undefined,
            { timeout: 15_000 },
          )
          .catch(() => {}); // Write evidence even if the upload never arrives.
      }
      const report = {
        mode,
        mask,
        maxSide,
        testRefusal,
        testRestore,
        restore,
        initial,
        restored,
        final: await state(),
        hello,
        acks,
        uastcRequests,
        uastcGets: server.getHits(`/resources/${uastc}`).get,
        decodedGets: server.getHits(`/resources/${texture.hash}`).get,
        smallUastcGets: server.getHits(`/resources/${smallUastc}`).get,
        smallDecodedGets: server.getHits(`/resources/${small.hash}`).get,
        ...(await page.evaluate(() => ({
          uploads: window.compressedUploads,
          decodedUploads: window.decodedUploads,
          restoreStagedAtUploads: window.restoreStagedAtUploads,
          restoredTextureCount: new Set(
            window.compressedUploadTextures.slice(1),
          ).size,
          statuses: window.__rsc.statuses,
        }))),
      };
      await writeFile(join(out, "uastc.json"), JSON.stringify(report, null, 2));
      assert.ok(received, `timed out waiting for the ${mode} upload`);
      assert.ok(
        !report.statuses.some((s) => s.kind === "failed"),
        JSON.stringify(report.statuses),
      );
      assert.equal(hello[0]?.texture_encodings, "block,uastc,decoded");
      if (expectRgba) {
        if (mode === "rgba") assert.equal(hello[0].gpu_formats, "none");
        assert.equal(report.uastcRequests, 1);
        assert.equal(report.uastcGets, 1);
        assert.equal(report.decodedGets, mode === "transcode-failure" ? 1 : 0);
        assert.deepEqual(report.uploads, []);
        assert.ok(
          report.decodedUploads.some(
            (u) =>
              u.level === 0 &&
              u.width === 16 &&
              u.height === 16 &&
              u.bytes === 1024 &&
              u.error === 0,
          ),
        );
        assert.ok(
          acks.some((ack) => ack.seq === 1 && ack.stage === "submitted"),
        );
        await page.evaluate(() => window.__rsc.dispose());
        console.log(`UASTC ${mode} passed`);
        return;
      }
      const families = hello[0].gpu_formats.split(",");
      assert.ok(!families.some((f) => ["s3tc", "bptc", "rgtc"].includes(f)));
      assert.ok(families.includes("astc") || families.includes("etc2"));
      assert.equal(
        report.uastcRequests,
        overlap ? 2 : testRestore ? 3 : maxSide === 0 || testRefusal ? 1 : 0,
      );
      if (!testRestore)
        assert.equal(report.uastcGets, maxSide === 0 || testRefusal ? 1 : 0);
      if (restored !== null) {
        assert.ok(
          acks.some((ack) => ack.seq === 2 && ack.stage === "submitted"),
        );
        assert.equal(initial.uploads, 1);
        assert.equal(report.uploads.length, 3);
        assert.equal(report.restoredTextureCount, 2);
        assert.deepEqual(
          report.uploads[1],
          report.uploads[0],
          "restored GPU upload",
        );
        assert.deepEqual(
          report.uploads[2],
          report.uploads[0],
          "new texture's upload",
        );
        assert.equal(initial.residency?.blockTextureBytes, 0);
        assert.equal(report.final.residency?.blockTextureBytes, 0);
        if (overlap) {
          assert.equal(report.restoreStagedAtUploads, 1);
        } else {
          assert.equal(restored.uploads, 2);
          assert.equal(restored.residency?.bytes, initial.residency?.bytes);
          assert.equal(
            restored.residency?.glTextureBytes,
            initial.residency?.glTextureBytes,
          );
        }
      }
      assert.equal(report.decodedGets, maxSide > 0 ? 1 : 0);
      if (maxSide > 0) {
        assert.equal(report.smallUastcGets, 1);
        assert.equal(report.smallDecodedGets, 0);
        assert.ok(
          report.acks.some((ack) => ack.seq === 2 && ack.stage === "submitted"),
        );
        assert.ok(
          report.decodedUploads.some(
            (u) =>
              u.width === 8 &&
              u.height === 8 &&
              u.bytes === 256 &&
              u.error === 0,
          ),
          JSON.stringify(report.decodedUploads),
        );
        assert.ok(
          report.uploads.every(
            (u) => u.width <= maxSide && u.height <= maxSide,
          ),
        );
      }
      const compressedSide = maxSide === 0 ? 16 : 4;
      const formats = families.includes("astc") ? [0x93b0] : [0x9274, 0x9278];
      assert.ok(
        report.uploads.some(
          ({ level, width, height, format, error }) =>
            level === 0 &&
            width === compressedSide &&
            height === compressedSide &&
            formats.includes(format) &&
            error === 0,
        ),
        JSON.stringify(report.uploads),
      );
      console.log(`UASTC upload passed (${hello[0].gpu_formats})`);
      await page.evaluate(() => window.__rsc.dispose());
    } finally {
      await browser.close();
    }
  } finally {
    await server.stop();
  }
}

const [core, evidence] = process.argv.slice(2);
if (!core || !evidence)
  throw new Error("usage: uastc.ts <core directory> <evidence directory>");
const testRestore = process.env.RS_RECEIVER_TEST_RESTORE === "1";
await main(core, evidence, testRestore ? "sequential" : null);
if (testRestore) await main(core, join(evidence, "overlap"), "overlap");
