// Correctness leg for the product page with BC families masked.
// Run from the repo root with the output of the client's build-web.sh:
// RS_RECEIVER_GPU_FORMAT_MASK=s3tc,bptc,rgtc pnpm exec tsx --conditions=development \
//   render-stream/web/client-check/uastc.ts <core directory> <evidence directory>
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
  const first = meta[1].meta;
  // Draw the golden's mipmapped 16x16 texture in the first snapshot's existing textured item.
  const texture = meta[8].meta.textures.find(
    (t: { id: number }) => t.id === 11,
  );
  const uastc = texture.variants.find(
    (v: { encoding: string }) => v.encoding === "uastc",
  ).hash;
  first.textures[0] = { ...texture, id: first.textures[0].id };
  const messages = [
    Buffer.concat([wire.subarray(0, 8), withMeta(records[0].bytes, session)]),
    withMeta(records[1].bytes, first),
  ];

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
      page.on("console", (m) => {
        if (m.type() === "error") console.error(m.text());
      });
      page.on("pageerror", (error) => console.error(error));
      await page.addInitScript((extensions) => {
        const proto = WebGL2RenderingContext.prototype;
        const supported = proto.getSupportedExtensions;
        const getExtension = proto.getExtension;
        proto.getSupportedExtensions = function () {
          return (
            supported.call(this)?.filter((ext) => !extensions.includes(ext)) ??
            null
          );
        };
        const upload = proto.compressedTexImage2D;
        window.compressedUploads = [];
        Object.assign(proto, {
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
      }, maskedExtensions);
      const url = `${origin.replace("http:", "ws:")}/render-stream`;
      await page.routeWebSocket(url, (ws) => {
        ws.onMessage((text) => {
          const control = JSON.parse(String(text));
          if (control.type === "hello") {
            hello.push(control);
            for (const message of messages) ws.send(message);
          }
          if (control.type === "ack") acks.push(control);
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
          () =>
            window.__rsc.statuses.some((status) => status.kind === "failed") ||
            (window.compressedUploads.length > 0 &&
              window.__rsc.statuses.some(
                (status) => status.kind === "streaming" && status.firstFrame,
              )),
          undefined,
          { timeout: 15_000 },
        )
        .then(
          () => true,
          () => false,
        );
      const report = {
        mask,
        hello,
        acks,
        uastcGets: server.getHits(`/resources/${uastc}`).get,
        decodedGets: server.getHits(`/resources/${texture.hash}`).get,
        ...(await page.evaluate(() => ({
          uploads: window.compressedUploads,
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
      assert.equal(report.uastcGets, 1);
      assert.equal(report.decodedGets, 0);
      const formats = families.includes("astc") ? [0x93b0] : [0x9274, 0x9278];
      assert.ok(
        report.uploads.some(
          ({ level, width, height, format, error }) =>
            level === 0 &&
            width === 16 &&
            height === 16 &&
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
