import { createHash } from "node:crypto";
import {
  existsSync,
  mkdirSync,
  readFileSync,
  watch,
  writeFileSync,
} from "node:fs";
import { dirname, join } from "node:path";
import { clientHello } from "../../../packages/render-stream-client/src/hello";

const [directory, mode] = process.argv.slice(2);
if (!directory || !["both", "late-only"].includes(mode)) {
  throw new Error("viewers.ts DIRECTORY both|late-only");
}

function waitFor<T>(file: string, read: () => T | undefined): Promise<T> {
  return new Promise((resolve, reject) => {
    const watcher = watch(dirname(file), check);
    const timer = setTimeout(() => {
      watcher.close();
      reject(new Error(`timed out waiting for ${file}`));
    }, 25_000);
    function check() {
      let value: T | undefined;
      try {
        value = read();
      } catch {
        // The file may still be in the middle of a write.
        return;
      }
      if (value === undefined) return;
      clearTimeout(timer);
      watcher.close();
      resolve(value);
    }
    check();
  });
}

function meta(bytes: Uint8Array, at: number): Record<string, unknown> {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const length = view.getUint32(at + 4, true);
  return JSON.parse(
    new TextDecoder().decode(bytes.subarray(at + 8, at + 8 + length)),
  );
}

function names(value: unknown, hashes: Set<string>) {
  if (!value || typeof value !== "object") return;
  for (const [key, child] of Object.entries(value)) {
    if (
      key === "hash" &&
      typeof child === "string" &&
      /^[a-f0-9]{64}$/.test(child)
    ) {
      hashes.add(child);
    } else {
      names(child, hashes);
    }
  }
}

function connect(port: number, label: string): Promise<void> {
  const out = join(directory, label);
  mkdirSync(join(out, "bodies"), { recursive: true });
  const ws = new WebSocket(`ws://127.0.0.1:${port}/render-stream`, [
    "render-stream.24",
  ]);
  ws.binaryType = "arraybuffer";
  const messages: Uint8Array[] = [];
  const have = new Set<string>();
  let stream = "";
  let first = true;
  let lastUs = 0;
  let ended = false;
  let queue = Promise.resolve();
  return new Promise((resolve, reject) => {
    const timer = setTimeout(
      () => fail(new Error(`${label} timed out`)),
      30_000,
    );
    const save = () =>
      writeFileSync(join(out, "recording.rs24"), Buffer.concat(messages));
    function fail(error: unknown) {
      clearTimeout(timer);
      save();
      ws.close();
      reject(error);
    }
    ws.addEventListener("open", () => {
      const hello = clientHello({
        protocol: 24,
        creditWindow: 1,
        token: null,
        backing: [640, 360],
        css: [640, 360],
        dprMilli: 1000,
        gpuFormats: "none",
        canvas2d: 3,
      });
      delete hello.live_coding;
      ws.send(JSON.stringify(hello));
    });
    ws.addEventListener("message", (event) => {
      if (typeof event.data === "string") return;
      const bytes = new Uint8Array(event.data as ArrayBuffer);
      messages.push(bytes);
      queue = queue
        .then(async () => {
          if (!stream) {
            const session = meta(bytes, 8);
            stream = (session.stream as { stream_id: string }).stream_id;
            return;
          }
          const record = meta(bytes, 0);
          if (record.type === "transaction") {
            const wanted = new Set<string>();
            names(record, wanted);
            for (const hash of wanted) {
              if (have.has(hash)) continue;
              const response = await fetch(
                `http://127.0.0.1:${port}/resources/sha256/${hash}`,
                {
                  signal: AbortSignal.timeout(4000),
                },
              );
              const body = Buffer.from(await response.arrayBuffer());
              if (
                !response.ok ||
                createHash("sha256").update(body).digest("hex") !== hash
              ) {
                throw new Error(
                  `${label}: body ${hash} HTTP ${response.status} or bad digest`,
                );
              }
              writeFileSync(join(out, "bodies", hash), body);
              have.add(hash);
            }
            for (const stage of ["received", "applied", "submitted"]) {
              lastUs = Math.max(
                lastUs + 1,
                Math.round(performance.now() * 1000),
              );
              ws.send(
                JSON.stringify({
                  type: "ack",
                  stream_id: stream,
                  seq: record.seq,
                  stage,
                  t_us: lastUs,
                }),
              );
            }
            if (first) {
              first = false;
              writeFileSync(
                join(directory, `${label}-ready`),
                String(record.frame),
              );
            }
          } else if (record.type === "end") {
            ended = true;
            clearTimeout(timer);
            save();
            ws.close(1000);
            resolve();
          }
        })
        .catch(fail);
    });
    ws.addEventListener("error", () =>
      fail(new Error(`${label} websocket error`)),
    );
    ws.addEventListener("close", () => {
      void queue.then(() => {
        if (!ended) fail(new Error(`${label} closed before end`));
      });
    });
  });
}

const liveFile = join(directory, "evidence", "live.json");
const port = await waitFor(liveFile, () => {
  if (!existsSync(liveFile)) return undefined;
  const live = JSON.parse(readFileSync(liveFile, "utf8"));
  return live.status === "listening" ? Number(live.port) : undefined;
});
const early = mode === "both" ? connect(port, "early") : Promise.resolve();
const lateFile = join(directory, "late-go");
const late = waitFor(lateFile, () =>
  existsSync(lateFile) ? true : undefined,
).then(() => connect(port, "late"));
await Promise.all([early, late]);
