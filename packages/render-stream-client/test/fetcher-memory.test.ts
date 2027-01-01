// LiveFetcher with a ResourceMemory: what it serves without a request, and what may go in.

import { describe, expect, it } from "vitest";
import type { StagingStream } from "../src/core";
import {
  type FetchResult,
  LiveFetcher,
  type LiveFetcherOptions,
  type ResourceResponse,
} from "../src/fetcher";
import { holds, keep, ResourceMemory, recall } from "../src/resource-memory";
import { flush } from "./fakes";

type OnBody = ConstructorParameters<typeof LiveFetcher>[4];

interface Setup extends LiveFetcherOptions {
  onBody?: OnBody;
  /** The stager's refusal of a body, by name. */
  refuse?: (hash: string) => boolean;
}

function setup(memory: ResourceMemory | undefined, o: Setup = {}) {
  const gets: {
    hash: string;
    signal: AbortSignal;
    resolve: (r: ResourceResponse) => void;
  }[] = [];
  const begun: { hash: string; digest: string | undefined }[] = [];
  /** Every chunk the stager was given, as given. */
  const written: Uint8Array[] = [];
  const hits: number[] = [];
  const f = new LiveFetcher(
    (path, signal) =>
      new Promise((resolve, reject) => {
        gets.push({ hash: path.slice(3), signal, resolve });
        signal.addEventListener("abort", () => reject(new Error("aborted")));
      }),
    "/r/",
    10000,
    0,
    o.onBody ?? null,
    {
      maxInFlight: 4,
      failures: "settle",
      memory,
      onMemoryHit: (bytes) => hits.push(bytes),
      stager: (hash, _size, _sample, digest): StagingStream => {
        begun.push({ hash, digest });
        return {
          write: (chunk) => void written.push(chunk),
          finish: () => (o.refuse?.(hash) ? "resource-hash: wrong" : null),
          abort: () => {},
        };
      },
      ...o,
    },
  );
  const get = (hash: string) => {
    const g = [...gets].reverse().find((x) => x.hash === hash);
    if (!g) throw new Error(`no GET of ${hash}`);
    return g;
  };
  const results: FetchResult[] = [];
  /** Lets staging tasks run and takes what completed. */
  const run = async () => {
    for (let i = 0; i < 20; i++) {
      await flush();
      results.push(...f.poll().results);
    }
  };
  return { f, gets, get, begun, written, hits, results, run };
}

const bytes = (n: number, fill = 7) => new Uint8Array(n).fill(fill);

const worker = (
  hash: string,
  body: Uint8Array = bytes(4),
  status = 200,
): ResourceResponse => ({
  status,
  body: body.buffer as ArrayBuffer,
  sizeHint: body.length,
  workerBody: true,
  workerDigest: hash,
  workerDigestPath: "native",
});

const streamed = (
  chunks: Uint8Array[],
  sizeHint: number,
  fail = false,
): ResourceResponse => ({
  status: 200,
  body: null,
  sizeHint,
  stream: new ReadableStream<Uint8Array>({
    start(c) {
      for (const chunk of chunks) c.enqueue(chunk);
      if (!fail) c.close();
    },
    pull(c) {
      if (fail) c.error(new Error("reset"));
    },
  }),
});

const held = (memory: ResourceMemory, hash: string) => {
  const body = memory[recall](hash);
  return body === undefined ? undefined : [...new Uint8Array(body)];
};

const filled = (...names: string[]) => {
  const memory = new ResourceMemory({ maxBytes: 1000 });
  for (const name of names) memory[keep](name, bytes(4));
  return memory;
};

describe("LiveFetcher with a resource memory", () => {
  it("gives the next fetcher the file with no request and no hash", async () => {
    const memory = new ResourceMemory({ maxBytes: 1000 });
    const body = bytes(4);
    const first = setup(memory);
    first.f.start(["a"]);
    first.f.poll();
    first.get("a").resolve(worker("a", body));
    await first.run();
    // Taken over as the worker sent it: no copy.
    expect(memory[recall]("a")).toBe(body.buffer);
    expect(first.hits).toEqual([]);

    const second = setup(memory);
    second.f.start(["a"]);
    await second.run();
    expect(second.gets).toEqual([]);
    expect(second.hits).toEqual([4]);
    // The name is the digest, so the stager computes none; it reads the stored bytes.
    expect(second.begun).toEqual([{ hash: "a", digest: "a" }]);
    expect(second.written[0].buffer).toBe(body.buffer);
    expect(second.results).toMatchObject([
      { hash: "a", status: 200, bytes: 4, error: "", fromMemory: true },
    ]);
    expect(second.results[0].staging?.digestPath).toBe("memory");
    expect(held(memory, "a")).toEqual([7, 7, 7, 7]);
  });

  it("serves held files past misses that wait for a request place, proofs last", async () => {
    const memory = filled("b", "d", "p");
    const s = setup(memory, { maxInFlight: 1 });
    s.f.start(["a", "b", "c", "d"]);
    s.f.extend(["p"], true);
    await s.run();
    expect(s.gets.map((g) => g.hash)).toEqual(["a"]);
    expect(s.results.map((r) => r.hash)).toEqual(["b", "d"]);
    expect(s.f.queued()).toEqual(["c", "p"]);
    s.get("a").resolve(worker("a"));
    await s.run();
    s.get("c").resolve(worker("c"));
    await s.run();
    // `c` went out with `a`'s answer, which emptied the demand queue: the held proof follows.
    expect(s.results.map((r) => r.hash)).toEqual(["b", "d", "a", "p", "c"]);
    expect(s.gets.map((g) => g.hash)).toEqual(["a", "c"]);
  });

  it("serves a held hint while every request place is taken", async () => {
    const s = setup(filled("h"), { maxInFlight: 1 });
    s.f.start(["a"]);
    s.f.poll();
    s.f.start([]);
    expect(s.f.prefetch("x")).toBe(false);
    expect(s.f.prefetch("h")).toBe(true);
    await s.run();
    expect(s.results.map((r) => r.hash)).toEqual(["h"]);
    expect(s.gets.map((g) => g.hash)).toEqual(["a"]);
  });

  it("keeps nothing a worker's digest or the stager refused", async () => {
    const memory = new ResourceMemory({ maxBytes: 1000 });
    const s = setup(memory, { refuse: (hash) => hash === "refused" });
    s.f.start(["refused", "other", "gone"]);
    s.f.poll();
    s.get("refused").resolve(worker("refused"));
    // A digest that is not the name, even where the stager would accept it.
    s.get("other").resolve(worker("not-other"));
    s.get("gone").resolve(worker("gone", bytes(4), 404));
    await s.run();
    expect(s.results).toHaveLength(3);
    expect(memory.bytes).toBe(0);
  });

  it("keeps a streamed body only after the stager accepted it", async () => {
    const memory = new ResourceMemory({ maxBytes: 1000 });
    const s = setup(memory, { refuse: (hash) => hash === "bad" });
    s.f.start(["bad", "good"]);
    s.f.poll();
    s.get("bad").resolve(streamed([bytes(2), bytes(2)], 4));
    s.get("good").resolve(streamed([bytes(2, 1), bytes(2, 2)], 4));
    await s.run();
    expect(memory[holds]("bad")).toBe(false);
    expect(held(memory, "good")).toEqual([1, 1, 2, 2]);
  });

  it("copies a streamed body once, with or without an announced length", async () => {
    const memory = new ResourceMemory({ maxBytes: 1000 });
    const one = bytes(3);
    const s = setup(memory, { sliceBytes: 3 });
    s.f.start(["announced", "unannounced", "one", "short", "long"]);
    s.f.poll();
    s.get("announced").resolve(streamed([bytes(4, 1), bytes(4, 2)], 8));
    s.get("unannounced").resolve(streamed([bytes(4, 3), bytes(4, 4)], 0));
    s.get("one").resolve(streamed([one], 0));
    s.get("short").resolve(streamed([bytes(4)], 5));
    await s.run();
    // A body that is not the announced length (a compressing proxy) is not kept.
    s.get("long").resolve(streamed([bytes(4)], 3));
    await s.run();
    expect(held(memory, "announced")).toEqual([1, 1, 1, 1, 2, 2, 2, 2]);
    expect(held(memory, "unannounced")).toEqual([3, 3, 3, 3, 4, 4, 4, 4]);
    expect(memory[recall]("one")).toBe(one.buffer);
    expect(memory[holds]("short")).toBe(false);
    expect(memory[holds]("long")).toBe(false);
  });

  it.each([
    ["cancelled between two slices", false],
    ["cut off by a read error", true],
  ])("keeps nothing of a stream %s", async (_name, fail) => {
    const memory = new ResourceMemory({ maxBytes: 1000 });
    const tasks: (() => void)[] = [];
    const s = setup(memory, {
      sliceBytes: 2,
      yieldTask: () => new Promise((r) => tasks.push(r)),
    });
    s.f.start(["a"]);
    s.f.poll();
    s.get("a").resolve(streamed([bytes(6)], fail ? 12 : 6, fail));
    await s.run();
    expect(s.written).toHaveLength(1);
    if (!fail) s.f.cancel();
    while (tasks.length > 0) {
      tasks.shift()?.();
      await flush();
    }
    await s.run();
    expect(memory.bytes).toBe(0);
  });

  it("keeps nothing of a worker body cancelled while it is staged", async () => {
    const memory = new ResourceMemory({ maxBytes: 1000 });
    const tasks: (() => void)[] = [];
    const s = setup(memory, {
      sliceBytes: 2,
      yieldTask: () => new Promise((r) => tasks.push(r)),
    });
    s.f.start(["a"]);
    s.f.poll();
    s.get("a").resolve(worker("a", bytes(6)));
    await flush();
    tasks.shift()?.();
    await flush();
    expect(s.written).toHaveLength(1);
    s.f.abort();
    while (tasks.length > 0) {
      tasks.shift()?.();
      await flush();
    }
    expect(memory.bytes).toBe(0);
  });

  it.each([
    ["accepted", null, true],
    ["refused", "resource-hash: wrong", false],
    // An `onBody` that gave no verdict checked nothing.
    ["not checked", undefined, false],
  ])("follows the verdict on a whole body: %s", async (_n, verdict, kept) => {
    const memory = new ResourceMemory({ maxBytes: 1000 });
    for (const asynchronous of [false, true]) {
      memory.clear();
      const s = setup(memory, {
        stager: null,
        onBody: (r) => {
          r.stage_error = verdict;
          return asynchronous ? Promise.resolve() : undefined;
        },
      });
      s.f.start(["main", "worker"]);
      s.f.poll();
      s.get("main").resolve({
        status: 200,
        body: bytes(4).buffer as ArrayBuffer,
      });
      s.get("worker").resolve(worker("worker"));
      await s.run();
      expect(s.results).toHaveLength(2);
      expect([memory[holds]("main"), memory[holds]("worker")]).toEqual([
        kept,
        kept,
      ]);
    }
  });

  it("keeps nothing after a failed transcode or a discarded body", async () => {
    const memory = new ResourceMemory({ maxBytes: 1000 });
    const s = setup(memory, {
      stager: null,
      wanted: (hash) => hash !== "unwanted",
      onBody: (r) => {
        r.stage_error = null;
        if (r.hash === "failed") r.transcodeFailure = "failed";
      },
    });
    s.f.start(["failed", "unwanted"]);
    s.f.poll();
    s.get("failed").resolve(worker("failed"));
    s.get("unwanted").resolve(worker("unwanted"));
    await s.run();
    expect(memory.bytes).toBe(0);
  });

  it("keeps an opacity map only where something vouches for it", async () => {
    const gom = () => new Uint8Array([0x47, 0x4f, 0x4d, 0x31, 0]);
    const memory = new ResourceMemory({ maxBytes: 1000 });
    const s = setup(memory, {
      stager: null,
      onBody: (r) => {
        r.stage_error = null;
      },
    });
    s.f.start(["plain", "digest"]);
    s.f.extend(["proof"], true);
    s.f.poll();
    s.get("plain").resolve({
      status: 200,
      body: gom().buffer as ArrayBuffer,
    });
    s.get("digest").resolve(worker("digest", gom()));
    await s.run();
    s.get("proof").resolve({
      status: 200,
      body: gom().buffer as ArrayBuffer,
    });
    await s.run();
    expect(["plain", "digest", "proof"].map((h) => memory[holds](h))).toEqual([
      false,
      true,
      true,
    ]);
  });

  it("hands a whole-body consumer the held bytes, and no result carries them", async () => {
    const memory = filled("a");
    const seen: number[][] = [];
    const s = setup(memory, {
      stager: null,
      onBody: (r) => {
        seen.push([...(r.data as Uint8Array)]);
        r.stage_error = null;
      },
    });
    s.f.start(["a"]);
    await s.run();
    expect(seen).toEqual([[7, 7, 7, 7]]);
    expect(s.results[0].data).toBeNull();
    expect(s.gets).toEqual([]);
  });

  it.each([
    [
      "the stager",
      {
        stager: (hash: string): StagingStream => ({
          write: () => {
            if (hash === "a") throw new RangeError("out of memory");
          },
          finish: () => null,
          abort: () => {},
        }),
      },
    ],
    [
      "a whole-body consumer",
      {
        stager: null,
        onBody: (r: FetchResult) =>
          r.hash === "a" ? Promise.reject(new Error("no")) : undefined,
      },
    ],
  ] as [
    string,
    Setup,
  ][])("settles a held file whose staging throws in %s, and stages the next", async (_name, o) => {
    const t = setup(filled("a", "b"), o);
    t.f.start(["a", "b"]);
    await t.run();
    expect(t.results.map((r) => [r.hash, r.outcome])).toEqual([
      ["a", "temporary"],
      ["b", "ok"],
    ]);
    expect([t.f.has("a"), t.f.has("b"), t.gets.length]).toEqual([
      false,
      false,
      0,
    ]);
  });

  it("forgets a held file the receiver refuses", async () => {
    const memory = filled("a", "b");
    const s = setup(memory, { refuse: (hash) => hash === "a" });
    s.f.start(["a", "b"]);
    await s.run();
    expect(memory[holds]("a")).toBe(false);
    expect(memory[holds]("b")).toBe(true);
    expect(memory.bytes).toBe(4);
  });

  it("keeps within the limit, and no file larger than it", async () => {
    const memory = new ResourceMemory({ maxBytes: 8 });
    const s = setup(memory);
    s.f.start(["a", "b", "c", "big"]);
    s.f.poll();
    for (const name of ["a", "b", "c"]) s.get(name).resolve(worker(name));
    s.get("big").resolve(worker("big", bytes(9)));
    await s.run();
    expect(memory.bytes).toBe(8);
    expect(["a", "b", "c", "big"].map((h) => memory[holds](h))).toEqual([
      false,
      true,
      true,
      false,
    ]);
    const long = setup(memory);
    long.f.start(["huge", "unannounced"]);
    long.f.poll();
    long.get("huge").resolve(streamed([bytes(9)], 9));
    long.get("unannounced").resolve(streamed([bytes(5), bytes(5)], 0));
    await long.run();
    expect(long.results).toHaveLength(2);
    expect(memory.bytes).toBe(8);
  });

  it("goes on when the memory is cleared under it", async () => {
    const memory = filled("a", "b");
    const tasks: (() => void)[] = [];
    const s = setup(memory, {
      maxInFlight: 1,
      sliceBytes: 2,
      yieldTask: () => new Promise((r) => tasks.push(r)),
    });
    s.f.start(["a", "b", "c"]);
    s.f.poll();
    tasks.shift()?.();
    await flush();
    memory.clear();
    expect(memory.bytes).toBe(0);
    while (tasks.length > 0) {
      tasks.shift()?.();
      await flush();
    }
    // The held files it had taken finish staging; the miss is fetched as usual.
    s.get("c").resolve(worker("c"));
    await flush();
    while (tasks.length > 0) {
      tasks.shift()?.();
      await flush();
    }
    expect(s.f.poll().results.map((r) => [r.hash, r.error])).toEqual([
      ["a", ""],
      ["b", ""],
      ["c", ""],
    ]);
    const after = setup(memory);
    after.f.start(["a", "c"]);
    after.f.poll();
    expect(after.gets.map((g) => g.hash)).toEqual(["a"]);
  });

  it("without a memory asks for every file and copies nothing", async () => {
    const body = bytes(4);
    const whole = new ArrayBuffer(4);
    const seen: ArrayBufferLike[] = [];
    const s = setup(undefined, {
      maxInFlight: 1,
      wholeBody: (hash) => hash === "b",
      onBody: (r) => void seen.push((r.data as Uint8Array).buffer),
    });
    s.f.start(["a", "b"]);
    s.f.poll();
    expect(s.gets.map((g) => g.hash)).toEqual(["a"]);
    s.get("a").resolve(worker("a", body));
    await s.run();
    s.get("b").resolve({ status: 200, body: whole });
    await s.run();
    expect(s.written[0].buffer).toBe(body.buffer);
    expect(seen).toEqual([whole]);
    expect(s.results.map((r) => r.fromMemory)).toEqual([undefined, undefined]);
    expect(s.hits).toEqual([]);
  });
});
