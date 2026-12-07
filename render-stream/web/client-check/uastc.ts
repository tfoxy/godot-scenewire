// Correctness leg for the product page with BC families masked.
// Run from the repo root with the output of the client's build-web.sh:
// RS_RECEIVER_GPU_FORMAT_MASK=s3tc,bptc,rgtc pnpm exec tsx --conditions=development \
//   render-stream/web/client-check/uastc.ts <core directory> <evidence directory>
// Run with RS_RECEIVER_MAX_TEXTURE_SIDE=8 to check 16x16 decoded and 4x4 UASTC.
// Add RS_RECEIVER_TEST_UPLOAD_REFUSAL=1 to simulate a missing limit in the client probe.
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
  error: number;
}

declare global {
  interface Window {
    __rsc: ClientCheckPage;
    compressedUploads: Upload[];
    decodedUploads: Upload[];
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

async function main(coreDir: string, dir: string): Promise<void> {
  const out = resolve(dir);
  const staticRoot = join(out, "static");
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
  const fixture = join(protocolDir, "golden-11");
  const wire = await readFile(join(fixture, "full.rs11"));
  const { records, errors } = splitRecords(wire, 11);
  assert.deepEqual(errors, []);
  const meta = JSON.parse(
    await readFile(join(fixture, "full.decoded.json"), "utf8"),
  ).records;
  const session = meta[0].meta;
  Object.assign(session.stream, { transport: "websocket", connection: 1 });
  Object.assign(session.resources, {
    fetch: "http",
    http_path: "/resources/",
  });
  const maxSide = Number(process.env.RS_RECEIVER_MAX_TEXTURE_SIDE ?? 0);
  const testRefusal = process.env.RS_RECEIVER_TEST_UPLOAD_REFUSAL === "1";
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
  const uastc = uastcHash(texture);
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
  const next = withMeta(records[1].bytes, { ...first, seq: 2, frame: 2 });

  const mask = (
    process.env.RS_RECEIVER_GPU_FORMAT_MASK ?? "s3tc,bptc,rgtc"
  ).split(",");
  const maskedExtensions = GPU_EXTENSIONS.filter(([family]) =>
    mask.includes(family),
  ).map(([, ext]) => ext);
  const server = new HarnessServer({
    staticRoot,
    evidenceRoot: out,
    allowedLegNonces: [],
    role: "resource",
  });
  const bodies = join(protocolDir, "golden-9/payloads");
  for (const name of await readdir(bodies)) {
    const body = await readFile(join(bodies, name));
    server.setResource(
      `/resources/${createHash("sha256").update(body).digest("hex")}`,
      body,
    );
  }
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
      const hello: { texture_encodings: string; gpu_formats: string }[] = [];
      const acks: { seq: number; stage: string }[] = [];
      const submitted = new EventEmitter();
      let advance: (() => void) | undefined;
      page.on("console", (m) => {
        if (m.type() === "error") console.error(m.text());
      });
      page.on("pageerror", (error) => console.error(error));
      await page.addInitScript(
        ({ extensions, maxSide, testRefusal }) => {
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
          window.decodedUploads = [];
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
              window.compressedUploads.push({
                level,
                format,
                width,
                height,
                bytes: source.byteLength,
                error: this.getError(),
              });
            },
          });
        },
        { extensions: maskedExtensions, maxSide, testRefusal },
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
      await page.evaluate(
        ({ url, origin }) =>
          window.__rsc.mount({
            endpoint: { url, resourceBase: origin, protocol: 11, token: null },
            core: {
              glueUrl: "/core/rs_gsw_wasm_client.js",
              wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
            },
            textureTranscoder: { wasmUrl: "/core/basis_transcoder.wasm" },
            creditWindow: 1,
          }),
        { url, origin },
      );
      const received = await page
        .waitForFunction(
          (maxSide) =>
            window.__rsc.statuses.some((status) => status.kind === "failed") ||
            (window.compressedUploads.length > 0 &&
              (maxSide === 0 ||
                window.decodedUploads.some(
                  (u) => u.width === 8 && u.height === 8 && u.bytes === 256,
                )) &&
              window.__rsc.statuses.some(
                (status) => status.kind === "streaming" && status.firstFrame,
              )),
          maxSide,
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
      const report = {
        mask,
        maxSide,
        testRefusal,
        hello,
        acks,
        uastcGets: server.getHits(`/resources/${uastc}`).get,
        decodedGets: server.getHits(`/resources/${texture.hash}`).get,
        smallUastcGets: server.getHits(`/resources/${smallUastc}`).get,
        smallDecodedGets: server.getHits(`/resources/${small.hash}`).get,
        ...(await page.evaluate(() => ({
          uploads: window.compressedUploads,
          decodedUploads: window.decodedUploads,
          statuses: window.__rsc.statuses,
        }))),
      };
      await writeFile(join(out, "uastc.json"), JSON.stringify(report, null, 2));
      assert.ok(received, "timed out waiting for a compressed upload");
      assert.ok(
        !report.statuses.some((s) => s.kind === "failed"),
        JSON.stringify(report.statuses),
      );
      assert.equal(hello[0]?.texture_encodings, "block,uastc,decoded");
      const families = hello[0].gpu_formats.split(",");
      assert.ok(!families.some((f) => ["s3tc", "bptc", "rgtc"].includes(f)));
      assert.ok(families.includes("astc") || families.includes("etc2"));
      assert.equal(report.uastcGets, maxSide === 0 || testRefusal ? 1 : 0);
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
await main(core, evidence);
