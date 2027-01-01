// The endpoint descriptor: where a render-stream host's live
// listener and its resource GETs are, the token, and the wire version the host streams. A product
// receives it from its own control channel; the client validates it before it connects.

/** The live render-stream protocol version. */
export type RenderStreamProtocol = 24;

export interface RenderStreamEndpoint {
  /** ws(s) URL of the host's `/render-stream`, absolute or page-relative (an http(s) page URL's
   * scheme is mapped to ws(s)). */
  url: string;
  /** URL prefix of the resource GETs, no trailing slash: GET `resourceBase + http_path + hash`
   * (the session names `http_path`). "" is the page's own origin. */
  resourceBase: string;
  /** 64 lowercase hex, or null for a host with `GRC_LIVE_AUTH=none`. Sent in the hello and as
   * `Authorization: Bearer` on every GET; never logged. */
  token: string | null;
  /** The host's wire version. Set to `24` for the `render-stream.24` subprotocol. */
  protocol: RenderStreamProtocol;
  /** The expected presentation size (the session confirms it). When set, the canvas's backing
   * store starts at this size before the hello. */
  presentation?: [number, number];
  /** Where the host's WebTransport carrier (`render-stream-wt/1`) is,
   * when it offers one. `url` is the `https:` URL of `/render-stream` (the transport appends
   * `?protocol=render-stream.<N>`). `certificateHashes` (1..4 SHA-256 digests, 64 lowercase hex
   * each) pin a self-signed host certificate (`serverCertificateHashes`); omit them for a
   * certificate the browser trusts. `url` above stays required: it is the WebSocket fallback. */
  webTransport?: { url: string; certificateHashes?: string[] };
  /** Whether the host advertises the optional input echo hello grant. */
  inputEcho?: boolean;
  /** Offer the `canvas2d` grant (version 2 adds skeletons, 3 adds point lights): global shader values, canvas textures' specular maps
   * and a root view (cull mask and clear colour) that can change. Set it when the host's capture
   * has `canvas2d` on: such a host refuses a viewer that does not offer it. */
  canvas2d?: 1 | 2 | 3;
}

const KEYS = new Set([
  "url",
  "resourceBase",
  "token",
  "protocol",
  "presentation",
  "webTransport",
  "inputEcho",
  "canvas2d",
]);
const WT_KEYS = new Set(["url", "certificateHashes"]);

/** A descriptor that cannot be used, and why. */
export class RenderStreamEndpointError extends Error {
  override name = "RenderStreamEndpointError";
}

/** Checks a descriptor and returns a frozen copy of it (throws `RenderStreamEndpointError`). */
export function validateEndpoint(value: unknown): RenderStreamEndpoint {
  const fail = (why: string): never => {
    throw new RenderStreamEndpointError(`render-stream endpoint: ${why}`);
  };
  if (typeof value !== "object" || value === null || Array.isArray(value))
    fail("not an object");
  const e = value as Record<string, unknown>;
  for (const k of Object.keys(e))
    if (!KEYS.has(k)) fail(`unknown key ${JSON.stringify(k)}`);
  if (typeof e.url !== "string" || e.url.trim() === "")
    fail("url must be a non-empty string");
  const url = e.url as string;
  const scheme = /^([a-z][a-z0-9+.-]*):/i.exec(url)?.[1]?.toLowerCase();
  if (scheme !== undefined && !["ws", "wss", "http", "https"].includes(scheme))
    fail(`url scheme ${scheme}: is not ws, wss, http or https`);
  if (typeof e.resourceBase !== "string") fail("resourceBase must be a string");
  const resourceBase = e.resourceBase as string;
  if (resourceBase.endsWith("/"))
    fail("resourceBase must not end with a slash");
  const token = e.token;
  if (
    token !== null &&
    (typeof token !== "string" || !/^[0-9a-f]{64}$/.test(token))
  )
    fail("token must be 64 lowercase hex or null");
  const protocol = e.protocol;
  if (protocol !== 24)
    return fail(`protocol must be 24 (got ${JSON.stringify(protocol)})`);
  let presentation: [number, number] | undefined;
  if (e.presentation !== undefined) {
    const p = e.presentation;
    if (
      !Array.isArray(p) ||
      p.length !== 2 ||
      !p.every((n) => Number.isInteger(n) && n > 0 && n <= 16384)
    )
      fail("presentation must be [width, height], integers in 1..16384");
    presentation = [(p as number[])[0], (p as number[])[1]];
  }
  let webTransport: RenderStreamEndpoint["webTransport"];
  if (e.webTransport !== undefined) {
    const w = e.webTransport;
    if (typeof w !== "object" || w === null || Array.isArray(w))
      fail("webTransport must be an object");
    const wo = w as Record<string, unknown>;
    for (const k of Object.keys(wo))
      if (!WT_KEYS.has(k))
        fail(`unknown webTransport key ${JSON.stringify(k)}`);
    if (typeof wo.url !== "string") fail("webTransport.url must be a string");
    let parsed: URL | null = null;
    try {
      parsed = new URL(wo.url as string);
    } catch {
      // reported below
    }
    if (
      parsed === null ||
      parsed.protocol !== "https:" ||
      parsed.hostname === ""
    )
      fail("webTransport.url must be an absolute https URL with a host");
    let certificateHashes: string[] | undefined;
    if (wo.certificateHashes !== undefined) {
      const h = wo.certificateHashes;
      if (
        !Array.isArray(h) ||
        h.length < 1 ||
        h.length > 4 ||
        !h.every((x) => typeof x === "string" && /^[0-9a-f]{64}$/.test(x))
      )
        fail(
          "webTransport.certificateHashes must be 1..4 SHA-256 digests, 64 lowercase hex each",
        );
      certificateHashes = Object.freeze([...(h as string[])]) as string[];
    }
    webTransport = Object.freeze({
      url: wo.url as string,
      ...(certificateHashes ? { certificateHashes } : {}),
    });
  }
  const inputEcho = e.inputEcho;
  if (inputEcho !== undefined && typeof inputEcho !== "boolean")
    return fail("inputEcho must be a boolean");
  const canvas2d = e.canvas2d;
  if (
    canvas2d !== undefined &&
    canvas2d !== 1 &&
    canvas2d !== 2 &&
    canvas2d !== 3
  )
    return fail("canvas2d must be 1, 2 or 3");
  return Object.freeze({
    url,
    resourceBase,
    token: token as string | null,
    protocol,
    ...(presentation ? { presentation } : {}),
    ...(webTransport ? { webTransport } : {}),
    ...(inputEcho !== undefined ? { inputEcho } : {}),
    ...(canvas2d !== undefined ? { canvas2d } : {}),
  });
}

/** @internal A validated descriptor for a `rigid3d` client, with the profile's canvas size. */
export function rigid3dEndpoint(e: RenderStreamEndpoint): RenderStreamEndpoint {
  const size = e.presentation?.join() ?? "640,360";
  if (e.canvas2d !== undefined || e.inputEcho || size !== "640,360")
    throw new RenderStreamEndpointError(
      "render-stream endpoint: rigid3d excludes canvas2d, inputEcho and a presentation other than 640 x 360",
    );
  return { ...e, presentation: [640, 360] };
}

/** Whether two descriptors name the same connection (a changed one reconnects). */
export function sameEndpoint(
  a: RenderStreamEndpoint,
  b: RenderStreamEndpoint,
): boolean {
  return (
    a.url === b.url &&
    a.resourceBase === b.resourceBase &&
    a.token === b.token &&
    a.protocol === b.protocol &&
    (a.inputEcho === true) === (b.inputEcho === true) &&
    a.canvas2d === b.canvas2d &&
    a.presentation?.[0] === b.presentation?.[0] &&
    a.presentation?.[1] === b.presentation?.[1] &&
    a.webTransport?.url === b.webTransport?.url &&
    (a.webTransport?.certificateHashes ?? []).join() ===
      (b.webTransport?.certificateHashes ?? []).join()
  );
}

/** The descriptor's WebSocket URL, resolved against `base` (the page's URL), with an http(s)
 * scheme mapped to ws(s). */
export function webSocketUrl(url: string, base: string): string {
  const u = new URL(url, base);
  if (u.protocol === "http:") u.protocol = "ws:";
  else if (u.protocol === "https:") u.protocol = "wss:";
  return u.href;
}
