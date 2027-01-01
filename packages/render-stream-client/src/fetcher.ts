// The live HTTP fetcher: the native receiver's
// RsResourceFetcher over an injected request function. `GET <prefix><hash>`, up to `maxInFlight`
// at a time (default ONE, the harness's evidence order), polled from the rAF loop: `poll()` starts
// requests while a slot is free (after an optional delay, a timed wait, never a blocked loop) and
// hands back each completed one, in completion order. `onBody` runs between frames (in the
// request completion, or a yielded task for worker bodies), copying a 200 body into wasm where `stage_payload`
// verifies its SHA-256 and decodes it before anything uses it; this file never inspects a payload.
// The transaction that needs them stays unapplied meanwhile, and the canvas keeps the previous
// frame.
//
// With a `stager`, the fetcher asks for the body as a stream and writes each chunk into wasm
// as it arrives (hashed there, in its own buffer per hash), yielding a task after every
// `sliceBytes`, so no single task copies or hashes a whole large body; the result's
// `stage_error` is the stager's verdict and `onBody` is not called for it. A response without a
// stream (a transport that ignores the ask) goes through `onBody` as before. Worker bodies
// release their wire slot before staging; completions refill it without waiting for rAF. Their
// staging queue uses the same sliced writes, selecting ready demand bodies in issue order before
// advisory bodies. New starts require less than 64 MiB buffered. Requests already on
// the wire may complete over the byte threshold; an oversized body can always drain alone.
//
// A non-200 status, a request that cannot be made, and one that stalls (no progress for
// `timeoutMs`: no response yet, or no body bytes since the last ones) are `resource-unavailable`,
// each with a structured `outcome` (`fetchOutcome`): `missing` (404, 410), `temporary` (408, 429,
// 5xx, a rejected request, a stall, a read error) or `fatal` (401, 403, any other status, a request
// function that throws). With `failures: "stop"` (the default, rs_resource_fetcher.gd's evidence
// order) the first error stops the queue and aborts the other GETs in flight. With `"settle"` (the
// client) a `missing` or `temporary` GET settles on its own: the queue goes on and the other GETs
// keep going; only a `fatal` one stops it.
// The stall timeout counts from the last progress, not from the start, so a large body that keeps
// arriving over a shared, slow link is never cut off mid-way. Progress is the response, each
// streamed chunk, and each `progress()` call of a request that reports its whole-body reads.
//
// With a `memory` (`ResourceMemory`), a file it holds is not requested: it enters the buffered
// bodies as a worker body whose digest is its name, needing no request place, under the same byte
// bound and staging order. A fetched body goes in once the receiver accepted it under its hash
// (`stage_error` null). A worker body is taken over as it is; a streamed one is copied once beside
// the staging writes. The stored bytes are only ever read.
//
// The request is injectable: the client passes its transport's `fetchResource`, and the harness passes
// its own `fetch` with the token, the cache mode its sabotages need and the response headers its
// evidence records.

import type { StagingStream } from "./core";
import {
  fits,
  forget,
  holds,
  keep,
  type ResourceMemory,
  recall,
} from "./resource-memory";
import { ResourceWorkerError } from "./resource-worker";
import { type DigestPath, type StagingSample, stagingSample } from "./staging";

/** One GET's answer: its status, its body, and (the harness's evidence) its kept headers. With
 * `stream` asked, a 200 may carry `stream` (and `sizeHint`, its `Content-Length` or 0) instead
 * of `body`. */
export interface ResourceResponse {
  status: number;
  body: ArrayBuffer | null;
  headers?: Record<string, string>;
  stream?: ReadableStream<Uint8Array> | null;
  sizeHint?: number;
  /** A complete body transferred by the HTTP worker; its wire slot can be released now. */
  workerBody?: boolean;
  workerMessageMs?: number;
  /** Worker hash duration, excluding network reads; native digest includes its async wait. */
  workerHashMs?: number;
  /** SHA-256 of the worker-owned body, computed before ownership was transferred. */
  workerDigest?: string;
  workerDigestPath?: Exclude<DigestPath, "wasm" | "memory">;
}

/** `GET <path>`, aborted through `signal` (the fetcher's stall timeout, or `abort`).
 * `opts.stream`: the fetcher can take the body as a stream. `opts.progress`: a request that reads
 * a whole body itself may call it as bytes arrive, which restarts the stall timeout. */
export type ResourceRequest = (
  path: string,
  signal: AbortSignal,
  opts?: { stream: boolean; progress?: () => void; fresh?: boolean },
) => Promise<ResourceResponse>;

export interface FetchResult {
  staging?: StagingSample;
  hash: string;
  status: number | null;
  bytes: number;
  data: Uint8Array | null;
  start_us: number;
  end_us: number;
  delay_us: number;
  headers: Record<string, string>;
  /** `resource-unavailable: ...`, or "" */
  error: string;
  /** What the GET came to (`fetchOutcome`); "ok" with `error` "". */
  outcome?: FetchOutcome;
  /** Set by `onBody` (the verify and decode on arrival, and its refusal if any). */
  verify_us?: number;
  stage_error?: string | null;
  /** The body was a KTX2 whose transcode failed (`delivery-transcode-failed`): the variant
   * is refused and wasm's needed set recomputed; the caller fetches the fallback. */
  transcode_fallback?: boolean;
  /** Product client: a verified KTX2 whose worker transcode failed. */
  transcodeFailure?: string;
  /** The body was staged as it arrived (the stager's verdict is `stage_error`). */
  streamed?: boolean;
  /** The complete worker body stopped being wanted before staging and was released. */
  discarded?: boolean;
  /** The body came from the `memory`: no request was made. */
  fromMemory?: boolean;
}

/** A GET's structured result: `ok` (a 200 body), `missing` (the host does not hold the payload:
 * 404, 410), `temporary` (it could not be had now: 408, 429, 5xx, a rejected request, a stall, a
 * read error) or `fatal` (a configuration or protocol error: 401, 403, any other status, a request
 * that cannot be made). */
export type FetchOutcome = "ok" | "missing" | "temporary" | "fatal";

/** The outcome of an HTTP status (`FetchOutcome`). */
export function statusOutcome(status: number): FetchOutcome {
  if (status === 200) return "ok";
  if (status === 404 || status === 410) return "missing";
  if (status === 408 || status === 429 || (status >= 500 && status <= 599))
    return "temporary";
  return "fatal";
}

export interface LiveFetcherOptions {
  /** GETs in flight at once (default 1). */
  maxInFlight?: number;
  /** `stop` (default): the first error stops the queue and aborts the other GETs in flight.
   * `settle`: a `missing` or `temporary` GET is handed back on its own and the rest go on; a
   * `fatal` one still stops the queue. */
  failures?: "stop" | "settle";
  /** Allow a consumer that suspends delivery to decide a failed GET's relevance after resuming. */
  stopOnError?: (hash: string) => boolean;
  /** Client retries use its loop clock and live demand/hint eligibility. Absent: settle as before. */
  retry?: {
    now: () => number;
    mode: (hash: string, background: boolean) => "demand" | "prefetch" | null;
    onRetry: () => void;
  };
  /** Whether a buffered worker body is still useful before staging (default: true). */
  wanted?: (hash: string, background: boolean) => boolean;
  /** Stage bodies as they arrive (absent: whole bodies through `onBody`). */
  stager?:
    | ((
        hash: string,
        sizeHint: number,
        sample?: StagingSample,
        workerDigest?: string,
      ) => StagingStream)
    | null;
  /** KTX2 bodies need whole-file verification even with a streaming stager. */
  wholeBody?: (hash: string) => boolean;
  /** Streamed bytes written between two yielded tasks (default 256 KiB: a short task
   * even on a phone). */
  sliceBytes?: number;
  /** Yields the task (default `scheduler.yield`, else a MessageChannel round trip). */
  yieldTask?: () => Promise<void>;
  /** `cancel` also aborts the GETs it drops (default false: a reconnect's `cancel` lets a
   * whole-body GET complete unseen, as the harness's evidence expects). The client sets it, so a
   * superseded worker download stops instead of reading its whole body outside admission. */
  abortOnCancel?: boolean;
  /** Files kept from this and earlier receivers. With it, `onBody` must not change or transfer
   * `r.data`, which may be the stored bytes. */
  memory?: ResourceMemory;
  /** A file of this length is served from the `memory`. */
  onMemoryHit?: (bytes: number) => void;
  /** Bypass held bytes and request a new body from the host. */
  fresh?: (hash: string) => boolean;
  /** Check the decoded length of a complete body before retaining it in memory. */
  checkBodySize?: (hash: string, bytes: number) => string | null;
}

const us = (): number => Math.round(performance.now() * 1000);

const DEFAULT_SLICE_BYTES = 256 << 10;

/** A new task (not a microtask), unclamped: `scheduler.yield` where the page has it, else a
 * MessageChannel message (a nested `setTimeout(0)` is clamped to 4 ms). */
export function yieldTask(): Promise<void> {
  const sched = (globalThis as { scheduler?: { yield?: () => Promise<void> } })
    .scheduler;
  if (typeof sched?.yield === "function") return sched.yield();
  if (typeof MessageChannel === "function")
    return new Promise((resolve) => {
      const ch = new MessageChannel();
      ch.port1.onmessage = () => {
        ch.port1.close();
        resolve();
      };
      ch.port2.postMessage(null);
    });
  return new Promise((resolve) => setTimeout(resolve, 0));
}

// Three retries after the initial GET; bounded backoff avoids hammering a temporary outage.
const TEMPORARY_RETRY_DELAYS_MS = [250, 500, 1000] as const;

interface Retry {
  result: FetchResult;
  background: boolean;
  proof: boolean;
  due: number;
  attempt: number;
}

/** One GET in flight. */
interface InFlight {
  abort: AbortController;
  order: number;
  /** Advisory work must never abort another GET when it fails. */
  background: boolean;
}

interface BufferedBody {
  workerDigest?: string;
  entry: InFlight;
  result: FetchResult;
  body: ArrayBuffer | null;
  sizeHint: number;
  wholeBody: boolean;
  started: boolean;
  current: () => boolean;
  settle: (error: string, outcome: FetchOutcome) => void;
  fail: (error: unknown) => void;
}

const MAX_BUFFERED_BYTES = 64 << 20;

export class LiveFetcher {
  private queue: string[] = [];
  private proofQueue: string[] = [];
  /** The GETs in flight, by hash. */
  private readonly inFlight = new Map<string, InFlight>();
  private delayUntil = -1;
  private done: FetchResult[] = [];
  /** Completed bodies whose `onBody` promise (a transcode) has not settled yet. */
  private staging = new Set<string>();
  /** Worker bodies keep a reservation until staging (including an async onBody) ends. */
  private readonly buffered = new Map<string, BufferedBody>();
  private bufferedBytes = 0;
  private stageRun: object | null = null;
  private pumping = false;
  private readonly wanted: LiveFetcherOptions["wanted"];
  private readonly retries = new Map<string, Retry>();
  private readonly retry: LiveFetcherOptions["retry"];
  private failed = false;
  private generation = 0;
  private issueOrder = 0;
  /** Every active request's abort controller. */
  private readonly aborts = new Set<AbortController>();
  private readonly maxInFlight: number;
  private readonly settleFailures: boolean;
  private readonly stopOnError: LiveFetcherOptions["stopOnError"];
  private readonly abortOnCancel: boolean;
  private readonly stager: LiveFetcherOptions["stager"];
  private readonly wholeBody: LiveFetcherOptions["wholeBody"];
  private readonly memory: ResourceMemory | undefined;
  private readonly onMemoryHit: LiveFetcherOptions["onMemoryHit"];
  private readonly fresh: LiveFetcherOptions["fresh"];
  private readonly checkBodySize: LiveFetcherOptions["checkBodySize"];
  private readonly sliceBytes: number;
  private readonly yieldTask: () => Promise<void>;

  constructor(
    private readonly request: ResourceRequest,
    private readonly pathPrefix: string,
    private readonly timeoutMs: number,
    private readonly delayMs: number,
    /** Called with each 200 result in its completion, before `poll` hands it back. It
     * may return a promise (a KTX2's transcode in the worker); the result is handed back when
     * it settles, while the next GET goes out meanwhile. */
    private readonly onBody:
      | ((
          r: FetchResult,
          current: () => boolean,
          wholeBody: boolean,
        ) => void | Promise<void>)
      | null = null,
    options: LiveFetcherOptions = {},
  ) {
    this.maxInFlight = Math.max(1, Math.floor(options.maxInFlight ?? 1));
    this.settleFailures = options.failures === "settle";
    this.stopOnError = options.stopOnError;
    this.abortOnCancel = options.abortOnCancel === true;
    this.stager = options.stager ?? null;
    this.retry = options.retry;
    this.wanted = options.wanted;
    this.wholeBody = options.wholeBody;
    this.memory = options.memory;
    this.onMemoryHit = options.onMemoryHit;
    this.fresh = options.fresh;
    this.checkBodySize = options.checkBodySize;
    this.sliceBytes = Math.max(1, options.sliceBytes ?? DEFAULT_SLICE_BYTES);
    this.yieldTask = options.yieldTask ?? yieldTask;
  }

  /** Queues one transaction's misses, in the order wasm needs them. */
  start(hashes: string[]): void {
    this.queue = [...hashes];
    this.proofQueue = [];
    this.done = [];
    this.failed = false;
    this.delayUntil = -1;
  }

  /** Credit window 2 (a fold in place): queues more misses after those already queued,
   * keeping the GETs in flight and every completed result not yet polled. A hash already queued,
   * in flight or completed and not yet polled is not queued twice. */
  extend(hashes: readonly string[], proof = false): void {
    const queue = proof ? this.proofQueue : this.queue;
    for (const h of hashes) if (!this.has(h)) queue.push(h);
  }

  /** Starts advisory work only in a free slot after every queued demand. No background queue:
   * the caller rechecks hint validity and its idle condition before each start. */
  prefetch(hash: string): boolean {
    if (
      this.failed ||
      this.queue.length > 0 ||
      this.proofQueue.length > 0 ||
      !(this.memory?.[holds](hash) ? this.roomToBuffer() : this.canIssue())
    )
      return false;
    const retry = this.retries.get(hash);
    if (retry !== undefined) {
      if (
        this.retry?.mode(hash, retry.background) !== "prefetch" ||
        this.retry.now() < retry.due
      )
        return false;
      this.retries.delete(hash);
      this.retry.onRetry();
      this.issue(hash, retry.background, retry.attempt, retry.proof);
    } else {
      if (this.has(hash)) return false;
      this.issue(hash, true);
    }
    return true;
  }

  /** `hash` is queued, waiting to retry, in flight, or completed and not yet polled. */
  has(hash: string): boolean {
    if (
      this.inFlight.has(hash) ||
      this.staging.has(hash) ||
      this.buffered.has(hash) ||
      this.retries.has(hash)
    )
      return true;
    if (this.queue.includes(hash) || this.proofQueue.includes(hash))
      return true;
    for (const r of this.done) if (r.hash === hash) return true;
    return false;
  }

  /** `hash` is in flight (issued, or its body being staged), not merely queued. */
  active(hash: string): boolean {
    return (
      this.inFlight.has(hash) ||
      this.staging.has(hash) ||
      this.buffered.has(hash)
    );
  }

  /** Drops `hash` from the queue (not yet issued); one in flight is kept. */
  unqueue(hash: string): void {
    const at = this.queue.indexOf(hash);
    if (at >= 0) this.queue.splice(at, 1);
    const proofAt = this.proofQueue.indexOf(hash);
    if (proofAt >= 0) this.proofQueue.splice(proofAt, 1);
  }

  /** The hashes queued and not yet issued. */
  queued(): readonly string[] {
    return [...this.queue, ...this.proofQueue];
  }

  /** Every hash queued, waiting to retry, in flight, or completed and not yet polled
   * (a fold queues only the others). */
  requested(): Set<string> {
    const out = new Set(this.queued());
    for (const h of this.inFlight.keys()) out.add(h);
    for (const h of this.staging) out.add(h);
    for (const h of this.buffered.keys()) out.add(h);
    for (const h of this.retries.keys()) out.add(h);
    for (const r of this.done) out.add(r.hash);
    return out;
  }

  /** Drops the queued (not yet issued) hashes not in `keep`; those in flight are kept. */
  retain(keep: ReadonlySet<string>): void {
    this.queue = this.queue.filter((h) => keep.has(h));
    this.proofQueue = this.proofQueue.filter((h) => keep.has(h));
  }

  /** A request queued, waiting to retry, in flight, or completed and not yet polled. */
  busy(): boolean {
    return (
      this.inFlight.size > 0 ||
      this.staging.size > 0 ||
      this.buffered.size > 0 ||
      this.done.length > 0 ||
      this.retries.size > 0 ||
      (!this.failed && (this.queue.length > 0 || this.proofQueue.length > 0))
    );
  }

  /** The GETs in flight now. */
  inFlightCount(): number {
    return this.inFlight.size;
  }

  /** Drops everything queued or in flight (a reconnect or supersession), aborting those GETs with
   * `abortOnCancel`. Buffered bodies are released and a streamed body stops at its next chunk with
   * its staging buffer freed. A window-1 supersession can keep waiting retries,
   * preserving their deadlines and attempt counts while the new accepted state is rebuilt. */
  cancel(options: { keepRetries?: boolean } = {}): void {
    this.generation++;
    this.queue = [];
    this.proofQueue = [];
    if (this.abortOnCancel)
      for (const { abort } of this.inFlight.values()) {
        abort.abort();
        this.aborts.delete(abort);
      }
    this.inFlight.clear();
    this.clearBuffered();
    this.staging.clear();
    if (!options.keepRetries) this.retries.clear();
    this.done = [];
    this.delayUntil = -1;
  }

  /** The client's dispose: `cancel`, and every GET still in flight is aborted too. */
  abort(): void {
    this.cancel();
    for (const a of this.aborts) a.abort();
    this.aborts.clear();
  }

  /** One rAF step: completed results (in completion order), and whether the queue is finished. */
  poll(): { results: FetchResult[]; finished: boolean } {
    // Leaving the accepted names or hint window cancels a wait, never an in-flight GET.
    for (const [hash, retry] of this.retries)
      if (this.retry?.mode(hash, retry.background) == null) {
        this.retries.delete(hash);
        this.done.push(retry.result);
      }
    this.pump();
    const results = this.done;
    this.done = [];
    return {
      results,
      finished:
        this.failed ||
        (this.inFlight.size === 0 &&
          this.staging.size === 0 &&
          this.buffered.size === 0 &&
          this.queue.length === 0 &&
          this.proofQueue.length === 0 &&
          this.retries.size === 0),
    };
  }

  private canIssue(): boolean {
    return this.inFlight.size < this.maxInFlight && this.roomToBuffer();
  }

  private roomToBuffer(): boolean {
    return this.buffered.size === 0 || this.bufferedBytes < MAX_BUFFERED_BYTES;
  }

  private refuseSize(r: FetchResult): boolean {
    const error = this.checkBodySize?.(r.hash, r.bytes);
    if (!error) return false;
    r.stage_error = error;
    return true;
  }

  /** A harness's wait before a request, started by the first one that could go out. */
  private delayed(): boolean {
    if (this.delayMs > 0 && this.delayUntil < 0)
      this.delayUntil = performance.now() + this.delayMs;
    return this.delayUntil >= 0 && performance.now() < this.delayUntil;
  }

  /** Worker completions refill the wire between tasks, independently of frame polling. */
  private pump(): void {
    if (this.pumping) return;
    this.pumping = true;
    try {
      for (const [hash, job] of this.buffered) {
        if (
          !job.started &&
          this.wanted?.(hash, job.entry.background) === false
        ) {
          job.result.discarded = true;
          job.settle("", "ok");
        }
      }
      // Textures, meshes and shaders (including due retries) precede opacity proofs.
      // Each class preserves the original queue-first, then retry order.
      this.pumpClass(this.queue, false);
      if (this.queue.length === 0) this.pumpClass(this.proofQueue, true);
    } finally {
      this.pumping = false;
    }
  }

  private pumpClass(queue: string[], proof: boolean): void {
    let at = 0;
    while (!this.failed && at < queue.length) {
      const hash = queue[at];
      const held = this.memory?.[holds](hash) === true && !this.fresh?.(hash);
      const ready = held
        ? this.roomToBuffer()
        : this.canIssue() && !this.delayed();
      if (!ready) {
        // A held file needs no request place: look past a miss that waits for one.
        if (held || this.memory === undefined || !this.roomToBuffer()) break;
        at++;
        continue;
      }
      queue.splice(at, 1);
      if (!this.inFlight.has(hash)) this.issue(hash, false, 0, proof);
    }
    // Hint retries are started by `prefetch`, so its idle gate and priority still apply.
    if (this.failed || queue.length > 0) return;
    for (const [hash, retry] of this.retries) {
      if (!this.canIssue()) break;
      if (
        retry.proof !== proof ||
        this.retry?.mode(hash, retry.background) !== "demand" ||
        this.retry.now() < retry.due
      )
        continue;
      this.retries.delete(hash);
      this.retry.onRetry();
      this.issue(hash, retry.background, retry.attempt, proof);
    }
  }

  private issue(
    hash: string,
    background = false,
    attempt = 0,
    proof = false,
  ): void {
    const gen = this.generation;
    const wholeBody = this.wholeBody?.(hash) === true;
    const fresh = this.fresh?.(hash) === true;
    const remembered = fresh ? undefined : this.memory?.[recall](hash);
    const r: FetchResult = {
      hash,
      status: null,
      bytes: 0,
      data: null,
      start_us: us(),
      end_us: 0,
      delay_us: this.delayMs * 1000,
      headers: {},
      error: "",
    };
    const path = `${this.pathPrefix}${hash}`;
    const abort = new AbortController();
    const entry: InFlight = { abort, background, order: this.issueOrder++ };
    this.inFlight.set(hash, entry);
    this.aborts.add(abort);
    // The stall timeout: restarted by every sign of progress, so it fires only after
    // `timeoutMs` with none.
    let stalled = false;
    let timer: ReturnType<typeof setTimeout> | undefined;
    let over = false;
    const progress = (): void => {
      if (stalled || over) return;
      clearTimeout(timer);
      timer = setTimeout(() => {
        stalled = true;
        abort.abort();
      }, this.timeoutMs);
    };
    /** Whether this GET still counts (not cancelled, not aborted by another's failure). */
    const current = (): boolean =>
      gen === this.generation &&
      (this.inFlight.get(hash) === entry ||
        this.buffered.get(hash)?.entry === entry);
    let fromWorker = false;
    let handledBody = false;
    /** The request function threw: the request cannot be made at all (a configuration error). */
    let unmade = false;
    /** The fetched body to keep, and the digest a worker computed of it. */
    let fetched: (() => Uint8Array | null) | null = null;
    let digest: string | undefined;
    /** Once the receiver gave its verdict: keeps a body it checked against `hash` and accepted,
     * or forgets a held one it refused, so that the next receiver asks the host. */
    const account = (): void => {
      if (this.memory === undefined || r.error !== "" || r.discarded) return;
      const refused = r.transcodeFailure !== undefined || !!r.stage_error;
      if (r.fromMemory) {
        if (refused) this.memory[forget](hash);
        return;
      }
      // Null is the stager's acceptance; an absent verdict means nothing checked the body.
      if (refused || r.stage_error !== null || r.status !== 200) return;
      if (digest !== undefined && digest !== hash) return;
      const body = fetched?.();
      if (!body || body.byteLength !== r.bytes) return;
      // While opacity maps are off, wasm accepts one without reading it: only a request for a
      // proof, or a worker's digest, vouches for such a body.
      if (!proof && digest === undefined && isOpacityMap(body)) return;
      this.memory[keep](hash, body);
    };
    const settle = (error: string, outcome: FetchOutcome) => {
      over = true;
      clearTimeout(timer);
      this.aborts.delete(abort);
      if (!current()) return;
      r.end_us = us();
      r.error = error;
      r.outcome = outcome;
      this.inFlight.delete(hash);
      const buffered = this.buffered.get(hash);
      if (buffered) {
        this.bufferedBytes -= buffered.body?.byteLength ?? 0;
        buffered.body = null;
        if (error !== "" || r.discarded) r.data = null;
        this.buffered.delete(hash);
      }
      if (
        outcome === "temporary" &&
        attempt < TEMPORARY_RETRY_DELAYS_MS.length &&
        this.retry?.mode(hash, background) != null
      ) {
        this.retries.set(hash, {
          result: r,
          background,
          proof,
          due: this.retry.now() + TEMPORARY_RETRY_DELAYS_MS[attempt],
          attempt: attempt + 1,
        });
        if (fromWorker) this.pump();
        return;
      }
      if (
        error !== "" &&
        (entry.background ||
          (this.settleFailures && outcome !== "fatal") ||
          this.stopOnError?.(hash) === false)
      ) {
        // Settled on its own: the queue goes on, the other GETs keep going.
      } else if (error !== "") {
        this.failed = true;
        this.queue = [];
        this.proofQueue = [];
        this.retries.clear();
        this.clearBuffered();
        // The first error ends the queue: the other GETs in flight are aborted, unseen.
        for (const [h, other] of this.inFlight) {
          this.inFlight.delete(h);
          other.abort.abort();
        }
      } else if (this.onBody && !r.streamed && !handledBody && !r.stage_error) {
        const active = () => gen === this.generation && !this.failed;
        const pending = this.onBody(r, active, wholeBody);
        if (pending instanceof Promise) {
          this.staging.add(hash);
          const finish = () => {
            if (gen !== this.generation) return;
            this.staging.delete(hash);
            if (!active()) return;
            account();
            this.done.push(r);
          };
          void pending.then(finish, (e) => {
            r.stage_error = `resource-payload: ${String(e)}`;
            finish();
          });
          return;
        }
      }
      account();
      this.done.push(r);
      if (fromWorker) this.pump();
    };
    const fail = (e: unknown): void => {
      if (e instanceof ResourceWorkerError) fromWorker = true;
      const why = stalled
        ? `stalled, no progress for ${this.timeoutMs} ms`
        : abort.signal.aborted
          ? "aborted"
          : `the request failed (${e instanceof Error ? e.message : String(e)})`;
      settle(
        `resource-unavailable: GET ${path}: ${why}`,
        unmade ? "fatal" : "temporary",
      );
    };
    /** A whole local body waits its turn to be staged, holding no request place. */
    const buffer = (
      body: ArrayBuffer,
      sizeHint: number,
      workerDigest: string | undefined,
    ): void => {
      // Waiting or staging must never trip a wire stall.
      over = true;
      clearTimeout(timer);
      fromWorker = true;
      handledBody = true;
      r.bytes = body.byteLength;
      this.buffered.set(hash, {
        entry,
        result: r,
        body,
        sizeHint,
        workerDigest,
        wholeBody,
        started: false,
        current,
        settle,
        fail,
      });
      this.bufferedBytes += body.byteLength;
      this.inFlight.delete(hash);
    };
    if (remembered !== undefined) {
      r.status = 200;
      r.fromMemory = true;
      r.staging = stagingSample();
      // The streaming stager takes the name as the digest; a whole body is hashed by wasm.
      if (this.stager && !wholeBody) r.staging.digestPath = "memory";
      this.onMemoryHit?.(remembered.byteLength);
      // No `pump` here: a hint's caller has not yet noted what it asked for.
      buffer(remembered, remembered.byteLength, hash);
      this.stageBuffered();
      return;
    }
    this.delayUntil = -1;
    timer = setTimeout(() => {
      stalled = true;
      abort.abort();
    }, this.timeoutMs);
    let started: Promise<ResourceResponse>;
    try {
      started = this.request(path, abort.signal, {
        stream: this.stager !== null,
        progress,
        ...(fresh && { fresh: true }),
      });
    } catch (e) {
      unmade = true;
      started = Promise.reject(e);
    }
    started
      .then(async (res) => {
        if (!current()) {
          res.stream?.cancel().catch(() => {});
          over = true;
          clearTimeout(timer);
          this.aborts.delete(abort);
          return;
        }
        fromWorker = res.workerBody === true;
        r.staging = stagingSample();
        r.staging.workerMessageMs = res.workerMessageMs ?? 0;
        r.staging.workerHashMs = res.workerHashMs ?? 0;
        r.staging.digestPath = res.workerDigestPath;
        progress();
        r.status = res.status;
        if (res.headers) r.headers = res.headers;
        const stream = res.stream ?? null;
        if (res.status !== 200) {
          if (stream !== null) {
            r.bytes = 0;
            stream.cancel().catch(() => {});
          } else r.bytes = res.body?.byteLength ?? 0;
          settle(
            `resource-unavailable: GET ${path} answered HTTP ${res.status}`,
            statusOutcome(res.status),
          );
          return;
        }
        if (fromWorker) {
          const body = res.body ?? new ArrayBuffer(0);
          r.bytes = body.byteLength;
          if (this.refuseSize(r)) {
            settle("", "ok");
            return;
          }
          digest = res.workerDigest;
          fetched = () => new Uint8Array(body);
          buffer(body, res.sizeHint ?? 0, digest);
          this.pump();
          this.stageBuffered();
          return;
        }
        if (stream !== null && this.stager && !wholeBody) {
          const sizeHint = res.sizeHint ?? 0;
          const copy = this.memory ? streamCopy(sizeHint, this.memory) : null;
          if (copy) fetched = copy.take;
          if (
            !(await this.streamInto(
              r,
              stream,
              sizeHint,
              current,
              progress,
              abort.signal,
              copy,
            ))
          )
            return; // cancelled meanwhile: dropped unseen
          settle("", "ok");
          return;
        }
        const body =
          stream !== null
            ? await readStream(stream, progress, abort.signal)
            : new Uint8Array(res.body ?? new ArrayBuffer(0));
        r.bytes = body.length;
        if (!this.refuseSize(r)) {
          r.data = body;
          fetched = () => body;
        }
        settle("", "ok");
      })
      .catch(fail);
  }

  private clearBuffered(): void {
    for (const job of this.buffered.values()) {
      job.body = null;
      job.entry.abort.abort();
      this.aborts.delete(job.entry.abort);
    }
    this.buffered.clear();
    this.bufferedBytes = 0;
    this.stageRun = null;
  }

  /** Stage ready demand before advisory work, in issue order; never wait for a missing body. */
  private stageBuffered(): void {
    if (this.stageRun !== null || this.buffered.size === 0) return;
    const run = {};
    this.stageRun = run;
    void (async () => {
      try {
        await this.yieldTask();
        while (this.stageRun === run && this.buffered.size > 0) {
          this.pump(); // Names may have changed while this task was waiting.
          if (this.stageRun !== run) return;
          let job: BufferedBody | undefined;
          for (const candidate of this.buffered.values()) {
            if (candidate.started) continue;
            if (
              !job ||
              (job.entry.background && !candidate.entry.background) ||
              (job.entry.background === candidate.entry.background &&
                candidate.entry.order < job.entry.order)
            )
              job = candidate;
          }
          if (!job) break;
          job.started = true;
          // The transcoder owns the async work while the body keeps its reservation.
          // Other ready bodies can still stage during the worker round trip.
          if (job.result.fromMemory && this.refuseSize(job.result)) {
            job.settle("", "ok");
          } else if (job.wholeBody) {
            void this.stageWholeBody(job);
          } else if (!this.stager) {
            await this.stageWholeBody(job);
          } else {
            try {
              if (!(await this.bufferInto(job))) continue;
              job.settle("", "ok");
            } catch (error) {
              job.fail(error);
            }
          }
          if (this.stageRun === run && this.buffered.size > 0)
            await this.yieldTask();
        }
      } finally {
        if (this.stageRun === run) this.stageRun = null;
      }
    })();
  }

  private async stageWholeBody(job: BufferedBody): Promise<void> {
    job.result.data = new Uint8Array(job.body as ArrayBuffer);
    try {
      await this.onBody?.(job.result, job.current, job.wholeBody);
    } catch (error) {
      job.fail(error);
      return;
    }
    // Held bytes leave the memory only through `onBody`.
    if (job.result.fromMemory) job.result.data = null;
    job.settle("", "ok");
  }

  private async bufferInto(job: BufferedBody): Promise<boolean> {
    const sample = job.result.staging ?? stagingSample();
    const sink = this.stager?.(
      job.result.hash,
      job.sizeHint,
      sample,
      job.workerDigest,
    ) as StagingStream;
    let finished = false;
    let t = performance.now();
    try {
      let at = 0;
      while (job.body !== null && at < job.body.byteLength) {
        if (!job.current() || job.entry.abort.signal.aborted) return false;
        const n = Math.min(this.sliceBytes, job.body.byteLength - at);
        const chunk = new Uint8Array(job.body, at, n);
        sample.sliceMs += performance.now() - t;
        sink.write(chunk);
        t = performance.now();
        at += n;
        if (at < job.body.byteLength) {
          sample.sliceMs += performance.now() - t;
          await this.yieldTask();
          t = performance.now();
        }
      }
      if (!job.current() || job.entry.abort.signal.aborted) return false;
      job.result.streamed = true;
      sample.sliceMs += performance.now() - t;
      job.result.stage_error = sink.finish();
      finished = true;
      return true;
    } finally {
      if (!finished) {
        sample.sliceMs += performance.now() - t;
        sink.abort();
      }
    }
  }

  /** Reads `stream` to its end into a staging stream, yielding a task after every
   * `sliceBytes`; sets `r.bytes`, `r.streamed` and `r.stage_error`. False when the GET stopped
   * counting meanwhile (the stream is cancelled). A read error rejects; the staging buffer is
   * freed on every path but a finished one. */
  private async streamInto(
    r: FetchResult,
    stream: ReadableStream<Uint8Array>,
    sizeHint: number,
    current: () => boolean,
    progress: () => void,
    signal: AbortSignal,
    copy: StreamCopy | null,
  ): Promise<boolean> {
    const stager = this.stager as NonNullable<LiveFetcherOptions["stager"]>;
    const sample = r.staging ?? stagingSample();
    const sink = stager(r.hash, sizeHint, sample);
    const reader = stream.getReader();
    const stop = abortRead(reader, signal);
    let finished = false;
    try {
      let sinceYield = 0;
      for (;;) {
        const { done, value } = await reader.read();
        if (!current()) {
          reader.cancel().catch(() => {});
          return false;
        }
        if (signal.aborted) throw new Error("aborted");
        if (done) break;
        progress();
        for (let at = 0; at < value.length; ) {
          if (sinceYield >= this.sliceBytes) {
            await this.yieldTask();
            sinceYield = 0;
            if (!current()) {
              reader.cancel().catch(() => {});
              return false;
            }
          }
          let t = performance.now();
          const n = Math.min(value.length - at, this.sliceBytes - sinceYield);
          const chunk =
            at === 0 && n === value.length ? value : value.subarray(at, at + n);
          sample.sliceMs += performance.now() - t;
          sink.write(chunk);
          t = performance.now();
          copy?.add(chunk);
          at += n;
          sinceYield += n;
          r.bytes += n;
          sample.sliceMs += performance.now() - t;
        }
      }
      r.streamed = true;
      if (this.refuseSize(r)) return true;
      finished = true;
      r.stage_error = sink.finish();
      return true;
    } finally {
      stop();
      if (!finished) sink.abort();
      reader.releaseLock();
    }
  }
}

/** A whole body read from `stream`, `progress` called at every chunk. */
async function readStream(
  stream: ReadableStream<Uint8Array>,
  progress: () => void,
  signal: AbortSignal,
): Promise<Uint8Array> {
  const reader = stream.getReader();
  const stop = abortRead(reader, signal);
  const chunks: Uint8Array[] = [];
  let total = 0;
  try {
    for (;;) {
      const { done, value } = await reader.read();
      if (signal.aborted) throw new Error("aborted");
      if (done) break;
      progress();
      chunks.push(value);
      total += value.length;
    }
  } finally {
    stop();
    reader.releaseLock();
  }
  return join(chunks, total);
}

/** `chunks` in one view of `total` bytes: the only chunk itself, else a copy of them all. */
function join(chunks: Uint8Array[], total: number): Uint8Array {
  if (chunks.length === 1) return chunks[0];
  const out = new Uint8Array(total);
  let at = 0;
  for (const c of chunks) {
    out.set(c, at);
    at += c.length;
  }
  return out;
}

/** A streamed body's one copy for the memory, taken beside the staging writes. */
interface StreamCopy {
  add(chunk: Uint8Array): void;
  /** The whole body, or null where it cannot be kept. */
  take(): Uint8Array | null;
}

/** With an announced length, one buffer filled slice by slice (a body that disagrees with it is
 * not kept). With none, the chunks as the stream gave them, joined once at the end. Null for a
 * body announced over the memory's limit. */
function streamCopy(
  sizeHint: number,
  memory: ResourceMemory,
): StreamCopy | null {
  if (!memory[fits](sizeHint)) return null;
  const whole = sizeHint > 0 ? new Uint8Array(sizeHint) : null;
  const chunks: Uint8Array[] = [];
  let total = 0;
  return {
    add(chunk) {
      const at = total;
      total += chunk.length;
      if (whole !== null) {
        if (total <= whole.length) whole.set(chunk, at);
      } else if (memory[fits](total)) chunks.push(chunk);
      else chunks.length = 0;
    },
    take() {
      if (whole !== null) return total === whole.length ? whole : null;
      return memory[fits](total) ? join(chunks, total) : null;
    },
  };
}

/** A body starting `GOM1`, the opacity map's magic. */
function isOpacityMap(body: Uint8Array): boolean {
  return (
    body[0] === 0x47 && body[1] === 0x4f && body[2] === 0x4d && body[3] === 0x31
  );
}

/** An abort of `signal` ends `reader`'s pending read (a transport whose body ignores the signal
 * would otherwise keep it waiting); returns the listener's removal. */
function abortRead(
  reader: ReadableStreamDefaultReader<Uint8Array>,
  signal: AbortSignal,
): () => void {
  const onAbort = () => {
    reader.cancel().catch(() => {});
  };
  signal.addEventListener("abort", onAbort, { once: true });
  return () => signal.removeEventListener("abort", onAbort);
}
