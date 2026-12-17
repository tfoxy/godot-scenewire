#!/usr/bin/env -S pnpm exec tsx --conditions=development

// Self-test for G8g's pieces that need no engine or browser: lib/reverse-proxy.ts (D14's proxy),
// lib/gate8-live-checks.ts (g8l) on missing and selected evidence.
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/test/self-test-gate8-live.ts
//
// 1. upstreamHeaders: Host rewritten to the upstream, X-Forwarded-* and Via added, hop-by-hop
//    headers dropped, a WebSocket upgrade's Connection/Upgrade kept (and only then).
// 2. createReverseProxy against an in-process upstream on 127.0.0.1: a GET is forwarded with the
//    rewritten Host and logged 200; an upgrade gets the upstream's 101 and its bytes both ways and
//    is logged 101; a dead upstream answers 502.
// 3. runG8l on an empty run: every g8l check fails with "evidence missing" or a problem, none passes.
// 4. G8L_ONLY persists its selection, keeps strict checks and rejects missing or invalid selections.
//
// Exits non-zero if any assertion fails.

import { createHash } from "node:crypto";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { createServer, request } from "node:http";
import { connect } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { runG8l } from "../lib/gate8-live-checks";
import {
  createReverseProxy,
  type ProxyLogLine,
  upstreamHeaders,
} from "../lib/reverse-proxy";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const tempRoots: string[] = [];
function tempDir(prefix: string): string {
  const root = makeSelfTestTempDir(prefix);
  tempRoots.push(root);
  return root;
}
process.once("exit", () => {
  for (const root of tempRoots) removeSelfTestTempDir(root);
});

let assertions = 0;
let failures = 0;
let last = "start";
// A hung socket fails the test instead of the run (the proxy cases are network round trips).
setTimeout(() => {
  console.error(`FAIL timed out after "${last}"`);
  process.exit(1);
}, 30000).unref();
function assert(condition: boolean, what: string): void {
  assertions++;
  last = what;
  if (!condition) {
    failures++;
    console.error(`FAIL ${what}`);
  }
}

const listen = (s: {
  listen: (p: number, h: string, cb: () => void) => unknown;
  address: () => unknown;
}) =>
  new Promise<number>((done) => {
    s.listen(0, "127.0.0.1", () => {
      const a = s.address() as { port: number };
      done(a.port);
    });
  });

function get(
  port: number,
  path: string,
): Promise<{ status: number; body: string }> {
  return new Promise((done, fail) => {
    const r = request(
      {
        host: "127.0.0.1",
        port,
        path,
        headers: { host: `127.0.0.1:${port}`, connection: "keep-alive" },
      },
      (res) => {
        let body = "";
        res.on("data", (c: Buffer) => {
          body += c.toString();
        });
        res.on("end", () => done({ status: res.statusCode ?? 0, body }));
      },
    );
    r.on("error", fail);
    r.end();
  });
}

async function main(): Promise<void> {
  // 1.
  {
    const h = upstreamHeaders(
      {
        host: "proxy:1",
        connection: "keep-alive",
        "keep-alive": "5",
        origin: "http://page",
        accept: "*/*",
      },
      "127.0.0.1:9",
      "10.0.0.2",
      false,
    );
    assert(h.host === "127.0.0.1:9", "Host is the upstream");
    assert(
      h["x-forwarded-host"] === "proxy:1" &&
        h["x-forwarded-for"] === "10.0.0.2",
      "X-Forwarded-* added",
    );
    assert(
      h.origin === "http://page" && h.accept === "*/*",
      "end-to-end headers kept",
    );
    assert(
      h.connection === undefined && h["keep-alive"] === undefined,
      "hop-by-hop headers dropped",
    );
    const u = upstreamHeaders(
      { host: "p", connection: "Upgrade", upgrade: "websocket" },
      "u:2",
      "x",
      true,
    );
    assert(
      u.connection === "Upgrade" && u.upgrade === "websocket",
      "an upgrade keeps Connection/Upgrade",
    );
  }

  // 2.
  {
    const seen: string[] = [];
    const upstream = createServer((req, res) => {
      seen.push(String(req.headers.host));
      res.writeHead(200, { "content-type": "text/plain" });
      res.end(`ok ${req.url}`);
    });
    upstream.on("upgrade", (req, socket) => {
      seen.push(`upgrade ${req.headers.host} ${req.headers.upgrade}`);
      socket.write(
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n",
      );
      socket.on("data", (c: Buffer) =>
        socket.write(Buffer.concat([Buffer.from("echo:"), c])),
      );
    });
    const upPort = await listen(upstream);
    const log = join(tempDir(join(tmpdir(), "g8g-proxy-")), "requests.jsonl");
    const { server, stats } = createReverseProxy({
      targetHost: "127.0.0.1",
      targetPort: upPort,
      log,
    });
    const port = await listen(server);
    const r = await get(port, "/resources/sha256/abc");
    assert(
      r.status === 200 && r.body === "ok /resources/sha256/abc",
      "a GET is forwarded",
    );
    assert(seen[0] === `127.0.0.1:${upPort}`, "the upstream sees its own Host");
    const echoed = await new Promise<string>((done) => {
      const s = connect(port, "127.0.0.1", () => {
        s.write(
          "GET /render-stream HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: x\r\n\r\n",
        );
      });
      let buf = "";
      let sent = false;
      s.on("data", (c: Buffer) => {
        buf += c.toString("latin1");
        if (!sent && buf.includes("\r\n\r\n")) {
          sent = true;
          s.write("frame");
        }
        if (buf.includes("echo:frame")) {
          s.destroy();
          done(buf);
        }
      });
    });
    assert(
      echoed.startsWith("HTTP/1.1 101"),
      "the upgrade gets the upstream's 101",
    );
    assert(
      seen.includes(`upgrade 127.0.0.1:${upPort} websocket`),
      "the upstream sees the upgrade with its own Host",
    );
    await new Promise((d) => setTimeout(d, 100));
    const lines = readFileSync(log, "utf8")
      .split("\n")
      .filter(Boolean)
      .map((l) => JSON.parse(l) as ProxyLogLine);
    assert(
      lines.some((l) => !l.upgrade && l.method === "GET" && l.status === 200),
      "the GET is logged 200",
    );
    assert(
      lines.some((l) => l.upgrade && l.status === 101),
      "the upgrade is logged 101",
    );
    assert(
      stats.gets === 1 && stats.upgrades === 1,
      "stats count one GET and one upgrade",
    );
    upstream.close();
    upstream.closeAllConnections();
    await new Promise((d) => setTimeout(d, 50));
    const dead = await get(port, "/x");
    assert(dead.status === 502, "a dead upstream answers 502");
    server.close();
    server.closeAllConnections();
  }

  // 3.
  {
    const empty = tempDir(join(tmpdir(), "g8g-empty-"));
    const { checks } = await runG8l(empty);
    assert(
      checks.length >= 6 * 4 + 1,
      `every g8l check reported (${checks.length})`,
    );
    assert(
      checks.every((c) => !c.passed),
      "none passes on an empty run",
    );
    assert(
      checks.some((c) => c.id === "g8l-proxy-fronted"),
      "the proxy check is reported",
    );
  }

  // 4.
  {
    const tracks = tempDir(join(tmpdir(), "g8g-tracks-only-"));
    writeFileSync(
      join(tracks, "legs.json"),
      JSON.stringify({ g8l_only: ["trk", "inject"] }),
    );
    for (const name of ["trk", "inject"])
      mkdirSync(join(tracks, "g8l", name), { recursive: true });
    const { checks, report } = await runG8l(tracks);
    assert(
      checks.length > 0 && checks.every((c) => c.id.startsWith("g8l-trk-")),
      "G8L_ONLY judges only the declared track legs",
    );
    assert(
      checks.some((c) => c.id === "g8l-trk-inject-strict-compile"),
      "G8L_ONLY retains the strict compile check",
    );
    assert(
      checks.some((c) => !c.passed),
      "G8L_ONLY still fails when selected evidence is missing",
    );
    assert(
      report.not_applicable?.tex?.includes("G8L_ONLY") === true,
      "G8L_ONLY records why the rendered legs did not run",
    );
    for (const only of [["invalid"], [], "trk", ["trk", "missing"]]) {
      writeFileSync(
        join(tracks, "legs.json"),
        JSON.stringify({ g8l_only: only }),
      );
      let rejected = false;
      try {
        await runG8l(tracks);
      } catch {
        rejected = true;
      }
      assert(rejected, `invalid g8l_only ${JSON.stringify(only)} is rejected`);
    }
    const missing = tempDir(join(tmpdir(), "g8g-missing-selection-"));
    writeFileSync(
      join(missing, "legs.json"),
      JSON.stringify({ g8l_only: ["trk", "inject"] }),
    );
    mkdirSync(join(missing, "g8l", "trk"), { recursive: true });
    let rejected = false;
    try {
      await runG8l(missing);
    } catch {
      rejected = true;
    }
    assert(rejected, "a selected leg with no directory is rejected");
  }

  // 5. Judge the native texture leg's hello using the host's connection summary.
  {
    const root = tempDir(join(tmpdir(), "g8l-native-hello-"));
    const evidence = join(root, "g8l", "tex", "host", "evidence");
    mkdirSync(evidence, { recursive: true });
    writeFileSync(
      join(root, "legs.json"),
      JSON.stringify({ g8l_only: ["tex"] }),
    );
    const digest = createHash("sha256")
      .update(
        readFileSync(
          new URL(
            "../../fixtures/gate8-tex/hello-manifest.json",
            import.meta.url,
          ),
        ),
      )
      .digest("hex");

    for (const [name, value, passes] of [
      ["matching", digest, true],
      ["null", null, false],
      ["wrong", "0".repeat(64), false],
    ] as const) {
      writeFileSync(
        join(evidence, "live-summary.json"),
        JSON.stringify({
          connections: [{ receiver_kind: "native", manifest_sha256: value }],
        }),
      );
      const { checks } = await runG8l(root);
      const row = checks.find((c) => c.id === "native-hello-manifest-digest");
      assert(row?.passed === passes, `native hello: ${name} digest`);
    }
  }

  console.log(
    `\nself-test-gate8-live: ${assertions - failures}/${assertions} assertions passed`,
  );
  process.exit(failures > 0 ? 1 : 0);
}

main().catch((e) => {
  console.error(e);
  process.exit(1);
});
