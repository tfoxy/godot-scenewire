// The transport seam: the protocol loop sees only this
// interface. The default is a WebSocket (binaryType arraybuffer) for the stream and `fetch` for the
// resource GETs, with `Authorization: Bearer` when a token is set. A later WebTransport or WebRTC
// data-channel transport implements the same interface; the hello, credit and records do not change.

import { type RenderStreamEndpoint, webSocketUrl } from "./endpoint";
import { ResourceWorker, type ResourceWorkerOptions } from "./resource-worker";

export interface RenderStreamTransport {
  /** Which carrier this transport is; absent on a custom transport. */
  readonly carrier?: "websocket" | "webtransport";
  /** One control message (JSON text: the hello, an ack, a resync). */
  send(text: string): void;
  close(code: number, reason: string): void;
  /** `GET resourceBase + path`; `body` is null when the response had none. With `stream`
   * set, a transport may answer a 200 with `stream` (the body as it arrives, which the caller
   * reads to its end or cancels) and `body` null instead; `sizeHint` is then its
   * `Content-Length`, 0 when unknown, and only a hint (a content-encoded body decodes longer).
   * A transport that ignores `stream` answers with `body` as always. `progress`, when set, is
   * called as the bytes of a body the transport reads whole arrive (the caller's stall
   * timeout restarts on each); a transport may ignore it. `fresh` requests a new body
   * from the host, bypassing stored copies. A custom transport may ignore it. */
  fetchResource(
    path: string,
    init: {
      token: string | null;
      signal: AbortSignal;
      stream?: boolean;
      progress?: () => void;
      fresh?: boolean;
    },
  ): Promise<{
    status: number;
    body: ArrayBuffer | null;
    stream?: ReadableStream<Uint8Array> | null;
    sizeHint?: number;
    /** Complete body transferred by the HTTP worker. */
    workerBody?: boolean;
  }>;
}

export interface RenderStreamTransportEvents {
  /** Opt-in native MessageEvent timestamp; select the handler once, off the message path. */
  messageTimestamp?: boolean;
  open(): void;
  message(data: ArrayBuffer | string, eventTime?: number): void;
  close(code: number, reason: string): void;
}

export type RenderStreamTransportFactory = (
  endpoint: RenderStreamEndpoint,
  subprotocol: string,
  on: RenderStreamTransportEvents,
) => RenderStreamTransport;

/** The default transport: a WebSocket on the descriptor's URL offering only `subprotocol`, and
 * `fetch` under its `resourceBase` (default cache mode, so the browser's HTTP cache answers a
 * reconnect's repeated GETs; no credentials). A socket that cannot be created throws here. */
export function createWebSocketTransport(
  options: ResourceWorkerOptions = {},
): RenderStreamTransportFactory {
  return (endpoint, subprotocol, on) => {
    const resources = new ResourceWorker(options);
    const ws = new WebSocket(webSocketUrl(endpoint.url, location.href), [
      subprotocol,
    ]);
    ws.binaryType = "arraybuffer";
    ws.onopen = () => on.open();
    ws.onmessage = on.messageTimestamp
      ? (ev: MessageEvent) =>
          on.message(ev.data as ArrayBuffer | string, ev.timeStamp)
      : (ev: MessageEvent) => on.message(ev.data as ArrayBuffer | string);
    // Every handler is dropped once the socket closed: a socket the browser still holds must not
    // keep the client (and its wasm instance) reachable after a dispose.
    ws.onclose = (ev: CloseEvent) => {
      resources.close();
      ws.onopen = ws.onmessage = ws.onclose = ws.onerror = null;
      on.close(ev.code, ev.reason);
    };
    ws.onerror = () => {};
    return {
      carrier: "websocket",
      send(text) {
        if (ws.readyState === WebSocket.OPEN) ws.send(text);
      },
      close(code, reason) {
        resources.close();
        // Nothing more is read once the client closes (the close event still arrives).
        ws.onopen = null;
        ws.onmessage = null;
        if (ws.readyState === WebSocket.CLOSED) return;
        try {
          ws.close(code, reason);
        } catch {
          ws.close();
        }
      },
      async fetchResource(path, init) {
        const headers: Record<string, string> = {};
        if (init.token !== null) headers.Authorization = `Bearer ${init.token}`;
        return resources.fetch(
          workerResourceUrl(`${endpoint.resourceBase}${path}`),
          headers,
          init.signal,
          init.progress,
          async () => {
            const res = await fetch(`${endpoint.resourceBase}${path}`, {
              headers,
              signal: init.signal,
              cache: init.fresh ? "reload" : "default",
              ...(options.rejectResourceRedirects && {
                redirect: "error" as const,
              }),
              credentials: "omit",
            });
            if (
              init.stream === true &&
              res.status === 200 &&
              res.body !== null
            ) {
              const length = Number(res.headers.get("content-length") ?? "");
              return {
                status: res.status,
                body: null,
                stream: res.body,
                sizeHint:
                  Number.isSafeInteger(length) && length > 0 ? length : 0,
              };
            }
            if (init.progress !== undefined && res.body !== null)
              return {
                status: res.status,
                body: await readBody(res.body, init.progress),
              };
            return { status: res.status, body: await res.arrayBuffer() };
          },
          init.fresh,
        );
      },
    };
  };
}

export const webSocketTransport = createWebSocketTransport();

// ------------------------------------------------------------------------------------------
// Carrier selection. The WebTransport code (`./webtransport`: framing, resource streams,
// the resource cache) is a separate chunk, loaded by dynamic import only when the descriptor
// offers `webTransport` and the page can open one, so a WebSocket-only page never loads it.

/** `auto`: how long a WebTransport attempt (its chunk load included) may take to open before
 * WebSocket is tried. */
const DEFAULT_OPEN_TIMEOUT_MS = 3000;

/** Whether this page can open a WebTransport session: the API exists and the context is secure
 * (an https page, or http on loopback). */
export function webTransportAvailable(): boolean {
  return (
    typeof (globalThis as { WebTransport?: unknown }).WebTransport ===
      "function" && globalThis.isSecureContext === true
  );
}

/** Whether this page runs on Android (`navigator.userAgentData.platform`, else the UA
 * string). `auto` prefers WebSocket there. */
export function isAndroidPage(): boolean {
  const nav = (
    globalThis as {
      navigator?: {
        userAgent?: string;
        userAgentData?: { platform?: string };
      };
    }
  ).navigator;
  const platform = nav?.userAgentData?.platform;
  if (typeof platform === "string" && platform !== "")
    return platform === "Android";
  return /Android/i.test(nav?.userAgent ?? "");
}

export type RenderStreamCarrier = "auto" | "websocket" | "webtransport";

/** The close reason (prefix) of a WebTransport session whose client-to-host uplink could
 * not deliver a batch. The loop reconnects as for any
 * loss; `auto` reconnects over WebSocket for the client's lifetime. */
export const UPLINK_STALLED = "uplink-stalled";

export interface CarrierDeps {
  websocket?: RenderStreamTransportFactory;
  rejectResourceRedirects?: boolean;
  fetchInWorker?: boolean;
  /** The WebTransport factory (default: `createWebTransportTransport()` from the lazily imported
   * `./webtransport`, one cache per carrier). */
  webtransport?: () => Promise<RenderStreamTransportFactory>;
  /** `auto`: ms a WebTransport attempt may take to open (default 3000). */
  openTimeoutMs?: number;
  /** `auto` uses WebSocket when this returns true (default: `isAndroidPage`). An explicit
   * `webtransport` ignores it. */
  isAndroid?: () => boolean;
}

/** The transport factory for a `carrier` option, one per client (the sticky fallback
 * and the WebTransport cache live in it). `auto` uses WebTransport when the descriptor offers it
 * and the page can open one, and WebSocket otherwise (always WebSocket on Android); if the WebTransport attempt closes before
 * `open` (or takes `openTimeoutMs`, or its chunk fails to load), the same connect attempt is
 * retried over WebSocket and every later connect of this factory stays on WebSocket. A track's
 * `track-connect-timeout` before `open` ends the attempt and makes later connects stick to WebSocket.
 * A failure after `open` is an ordinary close, except that `auto` also sticks to WebSocket after a session
 * that closed `uplink-stalled`. `webtransport` never falls back: a failure is a close
 * without `open`. */
export function carrierTransport(
  carrier: RenderStreamCarrier,
  deps: CarrierDeps = {},
): RenderStreamTransportFactory {
  const ws =
    deps.websocket ??
    createWebSocketTransport({
      fetchInWorker: deps.fetchInWorker,
      rejectResourceRedirects: deps.rejectResourceRedirects,
    });
  if (carrier === "websocket") return ws;
  let loaded: Promise<RenderStreamTransportFactory> | null = null;
  const load = () =>
    (loaded ??= deps.webtransport
      ? deps.webtransport()
      : import("./webtransport").then((m) => m.createWebTransportTransport()));
  const auto = carrier === "auto";
  const android = deps.isAndroid ?? isAndroidPage;
  let sticky = false;
  return (endpoint, subprotocol, on) => {
    if (
      auto &&
      (sticky ||
        !endpoint.webTransport ||
        !webTransportAvailable() ||
        android())
    )
      return ws(endpoint, subprotocol, on);
    let current: RenderStreamTransport | null = null;
    let attempt: RenderStreamTransport | null = null;
    let abandoned = false;
    let opened = false;
    let userClosed = false;
    let ended = false;
    let timer: ReturnType<typeof setTimeout> | null = null;
    const clear = () => {
      if (timer !== null) clearTimeout(timer);
      timer = null;
    };
    const end = (code: number, reason: string) => {
      if (ended) return;
      ended = true;
      on.close(code, reason);
    };
    const failed = (code: number, reason: string) => {
      if (!auto || opened || userClosed || abandoned) return end(code, reason);
      // Fall back: the same connect attempt over WebSocket, for good.
      clear();
      sticky = true;
      abandoned = true;
      const dead = current;
      current = null;
      try {
        dead?.close(1000, "fallback");
      } catch {
        // already gone
      }
      try {
        current = ws(endpoint, subprotocol, on);
      } catch (e) {
        end(1006, `cannot connect: ${String(e)}`);
      }
    };
    load().then(
      (factory) => {
        if (abandoned || userClosed) return;
        try {
          attempt = factory(endpoint, subprotocol, {
            messageTimestamp: on.messageTimestamp,
            // Events of an abandoned attempt are dropped by the identity check.
            open() {
              if (current !== attempt || abandoned) return;
              opened = true;
              clear();
              on.open();
            },
            message(d, eventTime) {
              if (current === attempt && !abandoned) on.message(d, eventTime);
            },
            close(code, reason) {
              if (current !== attempt || abandoned) return;
              if (auto && opened && reason.startsWith(UPLINK_STALLED))
                sticky = true;
              if (opened || userClosed || !auto) end(code, reason);
              else failed(code, reason);
            },
          });
          current = attempt;
        } catch (e) {
          failed(1006, `cannot connect: ${String(e)}`);
        }
      },
      (e: unknown) => failed(1006, `webtransport unavailable: ${String(e)}`),
    );
    if (auto)
      timer = setTimeout(() => {
        if (!opened && !userClosed && !abandoned) failed(1006, "open timeout");
      }, deps.openTimeoutMs ?? DEFAULT_OPEN_TIMEOUT_MS);
    return {
      get carrier() {
        return current?.carrier;
      },
      send: (t) => current?.send(t),
      close(code, reason) {
        if (auto && !opened && !abandoned && reason === "track-connect-timeout")
          sticky = true;
        userClosed = true;
        clear();
        if (current) current.close(code, reason);
        else end(code, reason);
      },
      fetchResource: (path, init) =>
        (current as RenderStreamTransport).fetchResource(path, init),
    };
  };
}

/** Blob workers have no page URL base; keep fetch's page-relative resolution on this thread. */
function workerResourceUrl(url: string): string {
  const base =
    (typeof document === "undefined" ? undefined : document.baseURI) ??
    (typeof location === "undefined" ? undefined : location.href);
  if (base === undefined) return url;
  try {
    return new URL(url, base).href;
  } catch {
    // Leave invalid URLs to fetch's ordinary request-error path, without changing the fallback.
    return url;
  }
}

/** A whole body, `progress` called at every chunk. */
async function readBody(
  stream: ReadableStream<Uint8Array>,
  progress: () => void,
): Promise<ArrayBuffer> {
  const reader = stream.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    progress();
    chunks.push(value);
    total += value.length;
  }
  const out = new Uint8Array(total);
  let at = 0;
  for (const c of chunks) {
    out.set(c, at);
    at += c.length;
  }
  return out.buffer;
}
