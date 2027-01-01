// @scenewire/render-stream-client/world3d: the options of a client that draws the experimental
// rigid3d version 3 world. A separate subpath: the main and worker entries import none of it.
import type { RenderStreamClientOptions } from "./client";
import {
  type RenderStreamEndpoint,
  rigid3dEndpoint,
  validateEndpoint,
} from "./endpoint";

/** What rigid3d version 3 fixes (render-stream.md "Version 3" and the profile above it). The
 * texture encodings `decoded` and GPU formats `none` of the hello follow from these. */
const PROFILE = {
  rigid3d: 3,
  creditWindow: 1,
  creditStage: "submitted",
  resourceHoldMs: 0,
  shaderMode: "parametersOnly",
  rejectResourceRedirects: true,
  carrier: "websocket",
  directAstc: false,
  clientTweens: false,
  clientFlipbooks: false,
  damageRedraw: false,
  backingScale: 1,
} as const satisfies Partial<RenderStreamClientOptions>;

/** Options with no value that fits the profile. */
const EXCLUDED = [
  "pacing",
  "transport",
  "textureTranscoder",
  "loadingPreview",
  "staticBackground",
] as const satisfies readonly (keyof RenderStreamClientOptions)[];

export type Rigid3dOptions = typeof PROFILE & {
  endpoint: RenderStreamEndpoint;
};

/**
 * The rigid3d version 3 profile for a client created with `options`: plain data that can be
 * posted to a worker. Spread it over the same options for either client:
 * `createRenderStreamClient({ ...options, ...rigid3dOptions(options) })`. Throws an error that
 * names the option when one of `options` conflicts with the profile.
 */
export function rigid3dOptions(
  options: Partial<RenderStreamClientOptions> &
    Pick<RenderStreamClientOptions, "endpoint">,
): Rigid3dOptions {
  const refuse = (what: string): never => {
    throw new TypeError(`render-stream client: rigid3d excludes ${what}`);
  };
  for (const [key, value] of Object.entries(PROFILE)) {
    const given = options[key as keyof typeof PROFILE];
    if (given !== undefined && given !== value)
      refuse(`${key} other than ${JSON.stringify(value)}`);
  }
  for (const key of EXCLUDED) if (options[key] !== undefined) refuse(key);
  if (options.damageLimits) refuse("damageLimits");
  if (options.loadingPlaceholder === "preview")
    refuse('loadingPlaceholder "preview"');
  const asks = options.extensions?.find((e) => e.wants);
  if (asks) refuse(`extension "${asks.id}", which wants item metadata`);
  return {
    ...PROFILE,
    endpoint: rigid3dEndpoint(validateEndpoint(options.endpoint)),
  };
}
