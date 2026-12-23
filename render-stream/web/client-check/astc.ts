// Correctness leg for ASTC textures in the product client, on SwiftShader (which uploads ASTC).
// Run from the repo root with the output of the client's build-web.sh:
//   pnpm exec tsx --conditions=development \
//     render-stream/web/client-check/astc.ts <core directory> <evidence directory> [case ...]
// Cases: listed, pending, mismatch, probe-failure, upload-failure, off, restore, restore-failure.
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
import { splitRecords } from "../../scripts/lib/render-stream-2";
import type { ClientCheckPage } from "./page";

declare global {
  interface Window {
    __rsc: ClientCheckPage;
    /** ASTC uploads as `<width>x<height>:<bytes>`, and RGBA8 uploads likewise. */
    astcUploads: string[];
    rgbaUploads: string[];
    /** Corrupt ASTC uploads of this size (`probe` 4x4, `real` 16x16) from now on. */
    rejectAstc: "none" | "probe" | "real";
    errorReads: number;
  }
}

const CASES = [
  "off",
  "listed",
  "pending",
  "mismatch",
  "probe-failure",
  "upload-failure",
  "restore",
  "restore-failure",
] as const;
type Case = (typeof CASES)[number];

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

/** A `side` x `side` GRT1 body of constant-colour LDR blocks. */
function astcBody(magic: Uint8Array, side = 16): Buffer {
  const block = Buffer.from("fcfdffffffffffff0000ffff0000ffff", "hex");
  const data = Buffer.concat(
    Array.from({ length: (side / 4) ** 2 }, () => block),
  );
  const meta = Buffer.from(
    JSON.stringify({
      type: "texture-2d",
      format: "ASTC_4x4",
      width: side,
      height: side,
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

const sha256 = (bytes: Uint8Array) =>
  createHash("sha256").update(bytes).digest("hex");

async function main(coreDir: string, dir: string, cases: Case[]) {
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
  const meta = JSON.parse(
    await readFile(join(fixture, "scene-full.decoded.json"), "utf8"),
  ).records;
  const image = meta[1].meta.textures[0];
  assert.deepEqual([image.width, image.height, image.mipmaps], [16, 16, false]);
  const bodies = new Map<string, Buffer>();
  for (const name of await readdir(join(fixture, "sha256"))) {
    const body = await readFile(join(fixture, "sha256", name));
    bodies.set(sha256(body), body);
  }
  const decoded = bodies.get(image.hash);
  assert.ok(decoded);
  const body = astcBody(decoded.subarray(0, 8));
  const astc = sha256(body);
  bodies.set(astc, body);
  // The proof that every texel of the body is opaque.
  const proof = Buffer.from("474f4d310d0a1a0a10000000100000000201", "hex");
  const proofHash = sha256(proof);
  bodies.set(proofHash, proof);
  const variant = {
    encoding: "astc",
    hash: astc,
    payload_bytes: body.length,
    format: "ASTC_4x4",
    params: "astcenc-5.3.0/4x4/ldr-linear/fastest",
    opacity: { hash: proofHash, payload_bytes: proof.length },
  };
  const { canvas, ...head } = image;
  const listed = { ...head, variants: [variant], canvas };
  // A verified body of another size than the 16x16 entry naming it.
  const small = astcBody(decoded.subarray(0, 8), 8);
  const smallHash = sha256(small);
  bodies.set(smallHash, small);
  const mismatched = {
    ...head,
    variants: [{ ...variant, hash: smallHash, payload_bytes: small.length }],
    canvas,
  };
  const pending = { ...head, variants: [], pending: "astc", canvas };

  const session = (granted: boolean): Buffer => {
    const m = structuredClone(meta[0].meta);
    Object.assign(m.stream, { transport: "websocket", connection: 1 });
    Object.assign(m.resources, {
      fetch: "http",
      http_path: "/resources/",
      texture_delivery: granted
        ? { mode: "astc", encoder: "astcenc-5.3.0" }
        : { mode: "passthrough", encoder: null },
    });
    return Buffer.concat([wire.subarray(0, 8), withMeta(records[0].bytes, m)]);
  };
  const transaction = (seq: number, texture: object): Buffer =>
    withMeta(records[1].bytes, {
      ...meta[1].meta,
      seq,
      frame: seq,
      textures: [texture, ...meta[1].meta.textures.slice(1)],
    });

  const pictures = new Map<Case, Buffer>();
  for (const name of cases) {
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
      await page.addInitScript(
        (reject) => {
          const proto = WebGL2RenderingContext.prototype;
          const { compressedTexImage2D, texImage2D, getError } = proto;
          window.astcUploads = [];
          window.rgbaUploads = [];
          window.rejectAstc = reject;
          window.errorReads = 0;
          Object.assign(proto, {
            getError(this: WebGL2RenderingContext) {
              window.errorReads++;
              return getError.call(this);
            },
            compressedTexImage2D(
              this: WebGL2RenderingContext,
              ...args: Parameters<typeof compressedTexImage2D>
            ) {
              const [, , format, width, height, , source] = args;
              if (format === 0x93b0) {
                const probe = width === 4;
                if (!probe)
                  window.astcUploads.push(
                    `${width}x${height}:${source.byteLength}`,
                  );
                // An impossible size makes the driver itself raise the error.
                if (window.rejectAstc === (probe ? "probe" : "real"))
                  args[3] = width + 4;
              }
              Reflect.apply(compressedTexImage2D, this, args);
            },
            texImage2D(this: WebGL2RenderingContext, ...args: unknown[]) {
              Reflect.apply(texImage2D, this, args);
              const [, , , width, height, , , , source] = args;
              if (ArrayBuffer.isView(source))
                window.rgbaUploads.push(
                  `${width}x${height}:${source.byteLength}`,
                );
            },
          });
        },
        (name === "probe-failure"
          ? "probe"
          : name === "upload-failure"
            ? "real"
            : "none") as Window["rejectAstc"],
      );
      const hello: { texture_encodings: string; gpu_formats: string }[] = [];
      const acks: string[] = [];
      let send: ((message: Buffer) => void) | undefined;
      const url = `${origin.replace("http:", "ws:")}/render-stream`;
      await page.routeWebSocket(url, (ws) => {
        send = (message) => ws.send(message);
        ws.onMessage((text) => {
          const control = JSON.parse(String(text));
          if (control.type === "ack")
            acks.push(`${control.stage} ${control.seq}`);
          if (control.type !== "hello") return;
          hello.push(control);
          const granted =
            control.texture_encodings.split(",").includes("astc") &&
            control.gpu_formats.split(",").includes("astc");
          ws.send(session(granted));
          ws.send(
            transaction(
              1,
              !granted
                ? image
                : name === "pending"
                  ? pending
                  : name === "mismatch"
                    ? mismatched
                    : listed,
            ),
          );
        });
      });
      const settled = async (
        what: string,
        done: () => boolean | Promise<boolean>,
      ) => {
        const deadline = Date.now() + 15_000;
        while (!(await done())) {
          assert.ok(
            Date.now() < deadline,
            `${name}: timed out waiting for ${what}: ${JSON.stringify({ hello, acks, ...(await uploads()) })}`,
          );
          await page.evaluate(
            () => new Promise((r) => requestAnimationFrame(() => r(null))),
          );
        }
      };
      const uploads = () =>
        page.evaluate(() => ({
          astc: window.astcUploads,
          rgba: window.rgbaUploads.filter((u) => u === "16x16:1024").length,
          reads: window.errorReads,
          statuses: window.__rsc.statuses,
          draws: window.__rsc.stats()?.draws ?? 0,
        }));
      const frames = async (n: number) => {
        for (let i = 0; i < n; i++)
          await page.evaluate(
            () => new Promise((r) => requestAnimationFrame(() => r(null))),
          );
      };
      const gets = (hash: string) => server.getHits(`/resources/${hash}`).get;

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
        { url, origin, directAstc: name === "off" ? false : undefined },
      );
      await settled("the first ack", () => acks.includes("applied 1"));
      const offered = name !== "off" && name !== "probe-failure";
      const side = await page.evaluate(() => {
        const gl = document.createElement("canvas").getContext("webgl2");
        return gl?.getParameter(gl.MAX_TEXTURE_SIZE);
      });
      assert.equal(
        hello[0].texture_encodings,
        offered ? `block,astc,astcmax${side},decoded` : "block,decoded",
      );
      assert.equal(
        hello[0].gpu_formats.split(",").includes("astc"),
        name !== "probe-failure",
      );

      if (name === "pending") {
        await frames(20);
        assert.equal(gets(image.hash), 0, "pending never fetches decoded");
        assert.equal((await uploads()).astc.length, 0);
        assert.ok(send);
        send(transaction(2, listed));
      }
      const uploadsAstc = offered && name !== "mismatch";
      const expectAstc = uploadsAstc && name !== "upload-failure";
      await settled("the texture", async () => {
        const u = await uploads();
        return expectAstc
          ? u.astc.length > 0
          : gets(image.hash) > 0 && u.rgba > 0;
      });
      await frames(20);
      const first = await uploads();
      assert.equal(first.astc.length, uploadsAstc ? 1 : 0);
      assert.equal(
        gets(name === "mismatch" ? smallHash : astc),
        offered ? 1 : 0,
      );
      assert.equal(gets(image.hash), expectAstc ? 0 : 1);
      if (expectAstc || !offered)
        assert.equal(
          gets(proofHash),
          offered ? 1 : 0,
          "the drawn body's proof",
        );
      // Two reads in the probe (stale errors, its own), one after the first frame that uploaded ASTC.
      assert.equal(first.reads, name === "off" ? 0 : uploadsAstc ? 3 : 2);

      if (name === "restore" || name === "restore-failure") {
        if (name === "restore-failure")
          await page.evaluate(() => {
            window.rejectAstc = "probe";
          });
        assert.ok(await page.evaluate(() => window.__rsc.loseAndRestore(100)));
        await settled("the restored texture", async () => {
          const u = await uploads();
          return name === "restore"
            ? u.astc.length === 2
            : gets(image.hash) === 1 && u.rgba > first.rgba;
        });
        await frames(20);
        const after = await uploads();
        assert.equal(after.astc.length, name === "restore" ? 2 : 1);
        assert.equal(gets(image.hash), name === "restore" ? 0 : 1);
        assert.equal(after.reads - first.reads, name === "restore" ? 3 : 2);
      }
      const last = await uploads();
      assert.ok(
        !last.statuses.some((s) => s.kind === "failed"),
        JSON.stringify(last.statuses),
      );
      const picture = await page.locator("canvas").screenshot();
      pictures.set(name, picture);
      await writeFile(join(out, `${name}.png`), picture);
      await writeFile(
        join(out, `${name}.json`),
        JSON.stringify({ name, hello, acks, ...last }, null, 2),
      );
      console.log(
        `ok ${name}: ${hello[0].texture_encodings}, ${last.astc.length} ASTC upload(s), ${gets(image.hash)} decoded GET(s)`,
      );
    } finally {
      await browser.close();
      await server.stop();
    }
  }
  // The fixture's ASTC body is a different colour from its decoded one, so the picture tells
  // which body was drawn.
  const same = (a: Case, b: Case) => {
    const [x, y] = [pictures.get(a), pictures.get(b)];
    return x === undefined || y === undefined || x.equals(y);
  };
  for (const name of [
    "mismatch",
    "probe-failure",
    "upload-failure",
    "restore-failure",
  ] as const)
    assert.ok(same(name, "off"), `${name} must draw the decoded picture`);
  for (const name of ["pending", "restore"] as const)
    assert.ok(same(name, "listed"), `${name} must draw the ASTC picture`);
  const [plain, blocks] = [pictures.get("off"), pictures.get("listed")];
  if (plain && blocks) assert.ok(!plain.equals(blocks), "ASTC was not drawn");
  console.log("PASS");
}

const [coreDir, dir, ...names] = process.argv.slice(2);
assert.ok(
  coreDir && dir,
  "usage: astc.ts <core directory> <evidence directory>",
);
for (const name of names) assert.ok(CASES.includes(name as Case), name);
await main(coreDir, dir, names.length > 0 ? (names as Case[]) : [...CASES]);
