// Exercise the real GSW live receiver with a lower texture limit after context restore.
// pnpm exec tsx --conditions=development render-stream/web/client-check/live-upload-restore.ts \
//   <build-rs-core.sh output directory> <evidence directory>
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { EventEmitter, once } from "node:events";
import { readdir, readFile, writeFile } from "node:fs/promises";
import { join, resolve } from "node:path";
import {
  BROWSER_LAUNCH_ARGS,
  HarnessServer,
  launchHarnessBrowser,
} from "../../scripts/lib/browser-harness";
import { buildGswBundle } from "../../scripts/lib/gsw-bundle";
import { splitRecords } from "../../scripts/lib/render-stream-2";

declare global {
  interface Window {
    __uploadRestore: {
      limit: number;
      blockUploads: number;
      lose(): Promise<void>;
      restore(): Promise<void>;
    };
  }
}

function withMeta(record: Uint8Array, meta: object): Buffer {
  const source = Buffer.from(record);
  const json = Buffer.from(JSON.stringify(meta));
  const blocks = source.subarray(8 + source.readUInt32LE(4));
  const header = Buffer.alloc(8);
  header.writeUInt32LE(4 + json.length + blocks.length);
  header.writeUInt32LE(json.length, 4);
  return Buffer.concat([header, json, blocks]);
}

async function run(core: string, out: string): Promise<void> {
  const staticRoot = join(out, "static");
  await buildGswBundle(staticRoot, core);

  const protocol = join(import.meta.dirname, "../../protocol");
  const fixture = join(protocol, "golden-11");
  const wire = await readFile(join(fixture, "full.rs11"));
  const { records, errors } = splitRecords(wire, 11);
  assert.deepEqual(errors, []);
  const meta = JSON.parse(
    await readFile(join(fixture, "full.decoded.json"), "utf8"),
  ).records;
  const session = meta[0].meta;
  Object.assign(session.stream, { transport: "websocket", connection: 1 });
  Object.assign(session.resources, { fetch: "http", http_path: "/resources/" });
  session.publication.credit_window = 2;
  Object.assign(session.viewport, {
    logical_size: [8, 8],
    presentation_size: [8, 8],
    host_window_size: [8, 8],
  });
  const sessionRecord = withMeta(records[0].bytes, session);
  let blockOffset = 12 + sessionRecord.readUInt32LE(4);
  for (let i = 0; i < 2; i++)
    blockOffset += 4 + sessionRecord.readUInt32LE(blockOffset);
  // The viewport's host-visible rectangle is in the third binary block.
  sessionRecord.writeFloatLE(8, blockOffset + 12);
  sessionRecord.writeFloatLE(8, blockOffset + 16);

  const textures = meta[8].meta.textures;
  const texture = textures.find((t: { id: number }) => t.id === 11);
  const small = textures.find((t: { id: number }) => t.id === 7);
  const [block, uastc] = texture.variants;
  assert.equal(block.encoding, "block");
  assert.equal(uastc.encoding, "uastc");
  const first = meta[1].meta;
  first.textures[0] = { ...texture, id: 1, variants: [block] };
  const next = {
    ...first,
    seq: 2,
    frame: 2,
    textures: [
      { ...texture, id: 1 },
      ...first.textures.slice(1, -1),
      // Keep a needed payload behind the UASTC GET to catch a stopped fetch queue.
      { ...small, id: 5, version: 2, variants: [] },
    ],
  };
  const firstRecord = withMeta(records[1].bytes, first);
  const nextRecord = withMeta(records[1].bytes, next);
  const end = meta.at(-1).meta;
  end.transactions = 2;
  Object.assign(end.stats, {
    bytes_total:
      8 + sessionRecord.length + firstRecord.length + nextRecord.length,
    max_record_bytes: Math.max(
      sessionRecord.length,
      firstRecord.length,
      nextRecord.length,
    ),
    full_transactions: 2,
  });
  const endRecord = withMeta(records.at(-1)!.bytes, end);
  const path = (hash: string) => `/resources/${hash}`;
  const server = new HarnessServer({
    staticRoot,
    evidenceRoot: out,
    allowedLegNonces: [],
    role: "resource",
  });
  const payloads = join(protocol, "golden-9/payloads");
  let uastcBody: Buffer | undefined;
  for (const name of await readdir(payloads)) {
    const body = await readFile(join(payloads, name));
    const hash = createHash("sha256").update(body).digest("hex");
    if (hash === uastc.hash) uastcBody = body;
    server.setResource(path(hash), body);
  }
  assert.ok(uastcBody);
  const { origin } = await server.start();
  try {
    const { browser } = await launchHarnessBrowser({
      args: [
        ...BROWSER_LAUNCH_ARGS.filter((arg) => !arg.startsWith("--use-angle=")),
        "--use-angle=swiftshader",
        "--enable-unsafe-swiftshader",
      ],
    });
    try {
      for (const resultStatus of [null, 200, 403]) {
        server.resetHits();
        const page = await browser.newPage();
        page.on("console", (message) => console.log(message.text()));
        page.on("pageerror", (error) => console.error(error));
        try {
          await page.addInitScript(() => {
            let loss: WEBGL_lose_context | null = null;
            const probe = {
              limit: 32,
              blockUploads: 0,
              context() {
                const canvas =
                  document.querySelector<HTMLCanvasElement>("#frame");
                if (!canvas) throw new Error("missing receiver canvas");
                const gl = canvas.getContext("webgl2");
                if (!gl) throw new Error("missing receiver context");
                return { canvas, gl };
              },
              async lose() {
                const { canvas, gl } = probe.context();
                loss = gl.getExtension("WEBGL_lose_context");
                if (!loss) throw new Error("WEBGL_lose_context unavailable");
                const lost = new Promise((done) =>
                  canvas.addEventListener("webglcontextlost", done, {
                    once: true,
                  }),
                );
                loss.loseContext();
                await lost;
              },
              async restore() {
                const { canvas } = probe.context();
                if (!loss) throw new Error("context was never lost");
                const restored = new Promise((done) =>
                  canvas.addEventListener("webglcontextrestored", done, {
                    once: true,
                  }),
                );
                probe.limit = 8;
                loss.restoreContext();
                await restored;
              },
            };
            window.__uploadRestore = probe;
            const gl = WebGL2RenderingContext.prototype;
            const getParameter = gl.getParameter;
            gl.getParameter = function (name) {
              return name === this.MAX_TEXTURE_SIZE
                ? probe.limit
                : Reflect.apply(getParameter, this, [name]);
            };
            const upload = gl.compressedTexImage2D;
            gl.compressedTexImage2D = function (...args: unknown[]) {
              Reflect.apply(upload, this, args);
              if (args[3] === 16 && args[4] === 16) probe.blockUploads++;
            };
          });

          const events = new EventEmitter();
          const wait = (name: string) =>
            once(events, name, { signal: AbortSignal.timeout(8000) });
          const acks: { seq: number; stage: string }[] = [];
          let send: ((bytes: Buffer) => void) | undefined;
          const url = `${origin.replace("http:", "ws:")}/stream`;
          await page.routeWebSocket(url, (ws) => {
            send = (bytes) => ws.send(bytes);
            ws.onMessage((text) => {
              const msg = JSON.parse(String(text));
              if (msg.type === "hello") {
                ws.send(Buffer.concat([wire.subarray(0, 8), sessionRecord]));
                ws.send(firstRecord);
              } else if (msg.type === "ack") {
                acks.push({ seq: msg.seq, stage: msg.stage });
                events.emit(`${msg.seq}-${msg.stage}`);
              }
            });
          });
          let issued = 0;
          let releaseGet = () => {};
          const heldGet = new Promise<void>((resolve) => {
            releaseGet = resolve;
          });
          if (resultStatus !== null) {
            await page.route(`**${path(uastc.hash)}`, async (route) => {
              issued++;
              events.emit("uastc-get");
              await heldGet;
              await route.fulfill({
                status: resultStatus,
                body: resultStatus === 200 ? uastcBody : "refused request",
              });
            });
          }
          await page.route("**/evidence/**", (route) =>
            route.fulfill({ status: 204 }),
          );
          const config = {
            env: {
              RS_RECEIVER_MODE: "live",
              RS_RECEIVER_URL: url,
              RS_RECEIVER_OUT: "/evidence/applied.json",
              RS_RECEIVER_EVIDENCE_URL: "/evidence",
              RS_RECEIVER_PROTOCOL: "11",
              RS_RECEIVER_CREDIT_WINDOW: "2",
              RS_RECEIVER_TEXTURE_ENCODINGS: "uastc,block,decoded",
              RS_RECEIVER_VARIANT_POLICY: "upgrade",
            },
            canvas: [8, 8],
          };
          const started = wait("1-submitted");
          await page.goto(
            `${origin}/receiver.html?env=${Buffer.from(JSON.stringify(config)).toString("base64url")}`,
          );
          await started;
          assert.ok(
            await page.evaluate(() => window.__uploadRestore.blockUploads > 0),
          );
          assert.ok(send);
          const received = wait("2-received");
          if (resultStatus === null) {
            await page.evaluate(() => window.__uploadRestore.lose());
            send(nextRecord);
            await received;
          } else {
            const requested = wait("uastc-get");
            send(nextRecord);
            await received;
            await requested;
            await page.evaluate(() => window.__uploadRestore.lose());
          }
          await page.evaluate(() => window.__uploadRestore.restore());
          if (resultStatus !== null) {
            await page.waitForFunction(
              () =>
                window.__rsShell?.lines.some(({ line }) =>
                  line.includes("context restore: redrew seq 1"),
                ),
              undefined,
              { timeout: 8000 },
            );
            releaseGet();
          }
          send(endRecord);
          await page.waitForFunction(
            () => !!window.__rsShell?.exit,
            undefined,
            {
              timeout: 8000,
            },
          );
          const report = {
            resultStatus,
            acks,
            blockGets: server.getHits(path(block.hash)).get,
            decodedGets: server.getHits(path(texture.hash)).get,
            smallGets: server.getHits(path(small.hash)).get,
            uastcGets: server.getHits(path(uastc.hash)).get + issued,
            shell: await page.evaluate(() => window.__rsShell),
          };
          await writeFile(
            join(out, `restore-${resultStatus ?? "queued"}.json`),
            JSON.stringify(report, null, 2),
          );
          assert.ok(report.shell);
          assert.equal(
            report.shell.exit?.code,
            0,
            JSON.stringify(report.shell.lines),
          );
          assert.ok(
            acks.some(({ seq, stage }) => seq === 2 && stage === "submitted"),
          );
          assert.equal(report.blockGets, 1);
          assert.equal(report.decodedGets, 1);
          assert.equal(report.smallGets, 1);
          assert.equal(report.uastcGets, resultStatus === null ? 0 : 1);
          console.log(`Live restore passed (${resultStatus ?? "queued"})`);
        } finally {
          await page.close();
        }
      }
    } finally {
      await browser.close();
    }
  } finally {
    await server.stop();
  }
}

const [core, evidence] = process.argv.slice(2);
assert.ok(
  core && evidence,
  "usage: live-upload-restore.ts <rs-core build> <evidence directory>",
);
await run(resolve(core), resolve(evidence));
