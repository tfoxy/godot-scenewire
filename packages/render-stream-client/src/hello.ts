import type { RenderStreamProtocol } from "./endpoint";

// The GSW receiver's texture-delivery hello keys (render-stream.md "Hello"), pure so
// scripts/test/self-test-gate8kp.ts can pin them, and the client's whole hello.

/** Godot's feature names (the hello's gpu_formats) and the WebGL extension each needs. */
export const GPU_EXTENSIONS: readonly (readonly [string, string])[] = [
  ["s3tc", "WEBGL_compressed_texture_s3tc"],
  ["bptc", "EXT_texture_compression_bptc"],
  ["rgtc", "EXT_texture_compression_rgtc"],
  ["etc2", "WEBGL_compressed_texture_etc"],
  ["astc", "WEBGL_compressed_texture_astc"],
];

/** gpu_formats from a context's extension list minus RS_RECEIVER_GPU_FORMAT_MASK: the families
 * in GPU_EXTENSIONS order, `none` when empty (the hello grammar forbids an empty list). */
export function gpuFormatsOf(
  extensions: Iterable<string>,
  mask: string | null,
): string {
  const have = new Set(extensions);
  const masked = new Set((mask ?? "").split(",").filter(Boolean));
  const out = GPU_EXTENSIONS.filter(
    ([f, ext]) => have.has(ext) && !masked.has(f),
  ).map(([f]) => f);
  return out.length > 0 ? out.join(",") : "none";
}

const TRANSCODER_ENCODINGS = "block,uastc,decoded";

/** Prefer the game's own blocks where available, then ASTC the host encodes (`directAstc`, only
 * with the `astc` family). A ready transcoder can also take UASTC. `decoded` is always the
 * fallback. `maxTextureSide`, the context's MAX_TEXTURE_SIZE, follows an ASTC offer as its limit.
 * The hello and the core's options both state this answer. */
export function clientTextureEncodings(
  gpuFormats: string,
  textureTranscoderReady = false,
  directAstc = false,
  maxTextureSide?: number,
): string {
  if (directAstc && gpuFormats.split(",").includes("astc")) {
    const side = maxTextureSide ?? 0;
    const stated = Number.isInteger(side) && side > 0 && side <= 999_999_999;
    const limit = stated ? `,astcmax${side}` : "";
    return `block,astc${limit},${textureTranscoderReady ? "uastc," : ""}decoded`;
  }
  if (textureTranscoderReady) return TRANSCODER_ENCODINGS;
  return gpuFormats === "" || gpuFormats === "none"
    ? "decoded"
    : "block,decoded";
}

/** The context's MAX_TEXTURE_SIZE, or undefined when it answers none (a lost context). */
export function maxTextureSideOf(
  gl: WebGL2RenderingContext | null,
): number | undefined {
  const side: unknown = gl?.getParameter(gl.MAX_TEXTURE_SIZE);
  return Number.isSafeInteger(side) && (side as number) > 0
    ? (side as number)
    : undefined;
}

/** `gpuFormats` without the `astc` family, for a context that rejects its uploads. */
export function withoutAstc(gpuFormats: string): string {
  return (
    gpuFormats
      .split(",")
      .filter((family) => family !== "astc")
      .join(",") || "none"
  );
}

/** What the core must know about this context's textures beyond its extension list. */
export interface CoreTextureOptions {
  /** `clientTextureEncodings` of the context. */
  encodings: string;
  /** The context lists ASTC but rejected the probe upload. */
  maskAstc?: boolean;
  /** Fetch the opacity proofs of compressed variants. A transcoder implies it. */
  opacityMaps?: boolean;
}

/** Match the wasm receiver's default for a late variant of the same content version. */
export function textureVariantPolicy(gpuFormats: string): "keep" | "upgrade" {
  const families = gpuFormats.split(",");
  return families.includes("bptc") || families.includes("s3tc")
    ? "keep"
    : "upgrade";
}

/** This client's `receiver` name in the hello (a free string at the host, rs_live.cpp). */
export const CLIENT_RECEIVER_NAME = "gsw-render-stream-client";
/** The client's live coding offer (W11t), the harness's default. */
export const CLIENT_LIVE_CODING = "zstd-base,zstd";
/** The inbound buffer the client announces (the harness's default, 16 MiB). */
export const CLIENT_INBOUND_BYTES = 16777216;

/** Negotiated maximum preview sides in pixels. */
export interface LoadingPreviewRequest {
  page: 16 | 32 | 64;
  region: 0 | 16 | 32;
}

/** Validate public partial sizes and normalize the request before constructing the hello. */
export function loadingPreviewRequest(
  mode: "white" | "none" | "preview" | undefined,
  sizes?: Partial<LoadingPreviewRequest>,
): LoadingPreviewRequest | undefined {
  if (
    sizes !== undefined &&
    (sizes === null ||
      typeof sizes !== "object" ||
      Array.isArray(sizes) ||
      Object.keys(sizes).some((key) => key !== "page" && key !== "region") ||
      (sizes.page !== undefined && ![16, 32, 64].includes(sizes.page)) ||
      (sizes.region !== undefined && ![0, 16, 32].includes(sizes.region)))
  )
    throw new TypeError(
      "render-stream client: loadingPreview requires page 16/32/64 and region 0/16/32",
    );
  if (mode !== "preview") return undefined;
  return { page: sizes?.page ?? 64, region: sizes?.region ?? 32 };
}

function previewRequest(request: LoadingPreviewRequest): LoadingPreviewRequest {
  if (
    Object.keys(request).join(",") !== "page,region" ||
    ![16, 32, 64].includes(request.page) ||
    ![0, 16, 32].includes(request.region)
  )
    throw new TypeError(
      "render-stream client: loadingPreviews needs page/region sizes",
    );
  return { page: request.page, region: request.region };
}

/**
 * The core's start options (rs-gsw-wasm `parse_options`). `digest: "none"`, since the client
 * never reads a record's SHA-256 (`last_digest_ptr`, `digest()`); every check that reads no record
 * digest stays (resource payload hashes, mesh body digests, W11t's checksum, /13 `predict-check`,
 * the seq and base rules). The harness receiver keeps `inline`: its checks read the digests.
 */
export function coreStartOptions(
  protocol: RenderStreamProtocol,
  viewports = true,
  transparentClear = false,
  damageRedraw = false,
  clientTweens = false,
  coverTiles = true,
  backingScale = 1,
  loadingPlaceholder: "white" | "none" | "preview" = "white",
  loadingPreviews?: LoadingPreviewRequest,
  variantPolicy?: ReturnType<typeof textureVariantPolicy>,
  clientFlipbooks = false,
  shaderMode?: "parametersOnly",
  textures?: CoreTextureOptions,
  rigid3d?: 3,
): string {
  const previews =
    loadingPlaceholder === "preview"
      ? loadingPreviewRequest(loadingPlaceholder, loadingPreviews)
      : loadingPreviews;
  return JSON.stringify({
    digest: "none",
    sabotage: [],
    format: transparentClear ? "rgba8" : "rgb10a2",
    texture_encodings:
      textures?.encodings ??
      (variantPolicy === undefined ? "block,decoded" : TRANSCODER_ENCODINGS),
    ...(textures?.maskAstc ? { gpu_format_mask: "astc" } : {}),
    ...(textures?.opacityMaps ? { opacity_maps: true } : {}),
    ...(variantPolicy === undefined
      ? {}
      : { transcoder: true, variant_policy: variantPolicy }),
    live_protocol: protocol,
    ...(previews !== undefined
      ? { loading_previews: previewRequest(previews) }
      : {}),
    log: "summary",
    // The key is sent only when off, so a client that keeps the default sends the same
    // options as one that predates the option.
    ...(viewports ? {} : { viewports: false }),
    ...(transparentClear ? { transparent_clear: true } : {}),
    ...(damageRedraw ? { damage_redraw: true } : {}),
    ...(clientTweens ? { client_tweens: true } : {}),
    ...(shaderMode ? { shaderMode } : {}),
    ...(rigid3d ? { rigid3d } : {}),
    ...(clientFlipbooks ? { client_flipbooks: true } : {}),
    ...(coverTiles ? {} : { coverTiles: false }),
    ...(backingScale === 1 ? {} : { backing: String(backingScale) }),
    ...(loadingPlaceholder !== "white"
      ? { loading_placeholder: loadingPlaceholder }
      : {}),
  });
}

/** What the client's hello states about itself. */
export interface ClientHelloFacts {
  /** Host support advertised by the stream descriptor. */
  inputEcho?: boolean;
  /** The `canvas2d` version the stream descriptor offers. */
  canvas2d?: 1 | 2 | 3;
  /** Ask for the rigid3d world. Its profile has no live coding. */
  rigid3d?: 3;
  clientTweens?: boolean;
  clientFlipbooks?: boolean;
  protocol: RenderStreamProtocol;
  creditWindow: 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8;
  /** The credit stage; default `submitted`. */
  creditStage?: "submitted" | "applied";
  token: string | null;
  /** The canvas's backing store and CSS box, and the device pixel ratio in thousandths. */
  backing: [number, number];
  css: [number, number];
  dprMilli: number;
  /** gpuFormatsOf the canvas's own context (`none` when empty). */
  gpuFormats: string;
  /** The opted-in KTX2 transcoder worker has initialized. */
  textureTranscoderReady?: boolean;
  /** Offer ASTC when `gpuFormats` lists it. */
  directAstc?: boolean;
  /** The canvas's own MAX_TEXTURE_SIZE, stated beside an ASTC offer. */
  maxTextureSide?: number;
  /** The extensions' merged `item_meta` request. Omit it when no metadata is needed. */
  itemMeta?: {
    fields: readonly string[];
    groups: readonly string[];
    meta_keys: readonly string[];
  } | null;
}

/** Validate the port's protocol before encoding its wire identifier. */
export function clientProtocol(protocol: unknown): RenderStreamProtocol {
  if (protocol !== 24)
    throw new TypeError("render-stream client: protocol must be 24");
  return protocol;
}

/** Encode the render-stream/24 hello in wire field order. */
export function clientHello(
  f: ClientHelloFacts,
  loadingPreviews?: LoadingPreviewRequest,
): Record<string, unknown> {
  const protocol = clientProtocol(f.protocol);
  if (
    !Number.isInteger(f.creditWindow) ||
    f.creditWindow < 1 ||
    f.creditWindow > 8
  )
    throw new TypeError("render-stream client: creditWindow must be in 1..8");
  const hello: Record<string, unknown> = {
    type: "hello",
    protocol: `render-stream/${protocol}`,
    receiver: CLIENT_RECEIVER_NAME,
    receiver_kind: "gsw-canvas",
    credit_stage: f.creditStage ?? "submitted",
    credit_window: f.creditWindow,
    inbound_buffer_bytes: CLIENT_INBOUND_BYTES,
    token: f.token,
    manifest_sha256: null,
    presentation_backing_w: f.backing[0],
    presentation_backing_h: f.backing[1],
    presentation_css_w: f.css[0],
    presentation_css_h: f.css[1],
    dpr_milli: f.dprMilli,
    texture_encodings: clientTextureEncodings(
      f.gpuFormats,
      f.textureTranscoderReady,
      f.directAstc,
      f.maxTextureSide,
    ),
    gpu_formats: f.gpuFormats,
    ...(f.rigid3d ? {} : { live_coding: CLIENT_LIVE_CODING }),
  };
  if (f.itemMeta) {
    hello.item_meta = {
      fields: [...f.itemMeta.fields],
      groups: [...f.itemMeta.groups],
      meta_keys: [...f.itemMeta.meta_keys],
    };
  }
  if (f.clientTweens) hello.client_tweens = true;
  if (f.inputEcho === true) hello.input_echo = true;
  if (f.canvas2d !== undefined) {
    if (f.canvas2d !== 1 && f.canvas2d !== 2 && f.canvas2d !== 3)
      throw new TypeError("render-stream client: canvas2d must be 1, 2 or 3");
    hello.canvas2d = f.canvas2d;
  }
  if (f.rigid3d) hello.rigid3d = f.rigid3d;
  if (loadingPreviews !== undefined)
    hello.loading_previews = previewRequest(loadingPreviews);
  if (f.clientFlipbooks) hello.client_flipbooks = true;
  return hello;
}
