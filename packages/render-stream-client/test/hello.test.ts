// @vitest-environment node
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { describe, expect, it } from "vitest";
import { itemMetaRequestProblem } from "../../../render-stream/scripts/lib/render-stream-2";
import { mergeWants } from "../src/extensions";
import {
  clientHello,
  clientProtocol,
  clientTextureEncodings,
  coreStartOptions,
  maxTextureSideOf,
  textureVariantPolicy,
  withoutAstc,
} from "../src/hello";

const golden = (name: string) =>
  JSON.parse(
    readFileSync(
      join(
        process.cwd(),
        `render-stream/protocol/golden-24/control/valid/hello-${name}.json`,
      ),
      "utf8",
    ),
  ) as Record<string, unknown>;

describe("clientHello", () => {
  it("encodes exact preview sizes last and matches internal core options", () => {
    const facts = {
      protocol: 24 as const,
      creditWindow: 2 as const,
      token: null,
      backing: [640, 360] as [number, number],
      css: [640, 360] as [number, number],
      dprMilli: 1000,
      gpuFormats: "none",
      clientTweens: true,
    };
    for (const page of [16, 32, 64] as const)
      for (const region of [0, 16, 32] as const) {
        const request = { page, region };
        const hello = clientHello(facts, request);
        expect(
          JSON.stringify(hello).endsWith(
            `"client_tweens":true,"loading_previews":${JSON.stringify(request)}}`,
          ),
        ).toBe(true);
        expect(
          JSON.parse(
            coreStartOptions(
              24,
              true,
              false,
              false,
              false,
              true,
              1,
              "white",
              request,
            ),
          ).loading_previews,
        ).toEqual(request);
      }
    expect(() => clientHello(facts, { region: 16, page: 32 })).toThrow(
      "loadingPreviews",
    );
  });
  it.each([
    "live-coding",
    "native-all",
    "item-meta",
    "preview",
    "flipbook",
  ])("matches the /24 %s hello grammar", (name) => {
    const g = golden(name);
    const hello = clientHello(
      {
        protocol: 24,
        creditWindow: 1,
        creditStage: "applied",
        token: null,
        backing: [640, 480],
        css: [640, 480],
        dprMilli: 1000,
        gpuFormats: "s3tc,bptc,rgtc,etc2,astc",
        textureTranscoderReady: true,
        itemMeta:
          name === "item-meta"
            ? {
                fields: [
                  "class",
                  "script",
                  "scene",
                  "path",
                  "instance_id",
                  "mouse_filter",
                ],
                groups: ["rs_hand", "rs_ui"],
                meta_keys: ["rs_tag"],
              }
            : undefined,
        clientFlipbooks: name === "flipbook",
      },
      name === "flipbook"
        ? { page: 32, region: 32 }
        : name === "preview"
          ? { page: 16, region: 16 }
          : undefined,
    );
    const entries = Object.entries(hello).filter(
      ([key]) => key !== "live_coding" || name === "live-coding",
    );
    expect(entries.map(([key]) => key)).toEqual(Object.keys(g));
    expect(Object.fromEntries(entries)).toEqual({
      ...g,
      receiver: "gsw-render-stream-client",
      receiver_kind: "gsw-canvas",
      texture_encodings: "block,uastc,decoded",
      ...(name === "live-coding" ? { live_coding: "zstd-base,zstd" } : {}),
    });
  });

  it.each([
    ["s3tc,bptc,rgtc", "block,decoded"],
    ["etc2,astc", "block,decoded"],
    ["bptc", "block,decoded"],
    ["none", "decoded"],
    ["", "decoded"],
  ])("offers texture_encodings %s → %s by default", (gpuFormats, enc) => {
    const hello = clientHello({
      protocol: 24,
      creditWindow: 2,
      token: null,
      backing: [640, 360],
      css: [640, 360],
      dprMilli: 1000,
      gpuFormats,
    });
    expect(hello.texture_encodings).toBe(enc);
    expect(clientTextureEncodings(gpuFormats)).toBe(enc);
  });

  it.each([
    ["s3tc,bptc,rgtc", "keep"],
    ["bptc,astc", "keep"],
    ["s3tc,etc2", "keep"],
    ["etc2,astc", "upgrade"],
    ["rgtc", "upgrade"],
    ["none", "upgrade"],
  ])("offers uastc with %s after startup and uses %s", (gpuFormats, policy) => {
    const hello = clientHello({
      protocol: 24,
      creditWindow: 2,
      token: null,
      backing: [640, 360],
      css: [640, 360],
      dprMilli: 1000,
      gpuFormats,
      textureTranscoderReady: true,
    });
    expect(hello).toMatchObject({
      texture_encodings: "block,uastc,decoded",
      gpu_formats: gpuFormats,
    });
    expect(textureVariantPolicy(gpuFormats)).toBe(policy);
    expect(hello).not.toHaveProperty("variant_policy");
  });

  it.each([
    ["etc2,astc", false, "block,astc,decoded"],
    ["etc2,astc", true, "block,astc,uastc,decoded"],
    ["s3tc,bptc,rgtc,astc", false, "block,astc,decoded"],
    ["s3tc,bptc,rgtc", false, "block,decoded"],
    ["s3tc,bptc,rgtc", true, "block,uastc,decoded"],
    ["none", false, "decoded"],
  ])("offers direct ASTC with %s (transcoder %s) → %s, in the hello and the core options", (gpuFormats, ready, encodings) => {
    const facts = {
      protocol: 24,
      creditWindow: 2,
      token: null,
      backing: [640, 360] as [number, number],
      css: [640, 360] as [number, number],
      dprMilli: 1000,
      gpuFormats,
      textureTranscoderReady: ready,
    } as const;
    const hello = clientHello({ ...facts, directAstc: true });
    expect(hello.texture_encodings).toBe(encodings);
    expect(hello.gpu_formats).toBe(gpuFormats);
    const off = clientHello(facts);
    expect(clientHello({ ...facts, directAstc: false })).toEqual(off);
    if (!gpuFormats.includes("astc"))
      expect(JSON.stringify(hello)).toBe(JSON.stringify(off));
    const core = (maskAstc?: boolean) =>
      JSON.parse(
        coreStartOptions(
          24,
          true,
          false,
          false,
          false,
          true,
          1,
          "white",
          undefined,
          undefined,
          false,
          undefined,
          {
            encodings: clientTextureEncodings(gpuFormats, ready, true),
            maskAstc,
          },
        ),
      );
    expect(core().texture_encodings).toBe(encodings);
    expect(core()).not.toHaveProperty("gpu_format_mask");
    expect(core(true).gpu_format_mask).toBe("astc");
  });

  it("states the texture limit only beside an ASTC offer", () => {
    const text = (gpu: string, ready: boolean, astc: boolean, side?: number) =>
      clientTextureEncodings(gpu, ready, astc, side);
    expect(text("etc2,astc", false, true, 4096)).toBe(
      "block,astc,astcmax4096,decoded",
    );
    expect(text("etc2,astc", true, true, 16384)).toBe(
      "block,astc,astcmax16384,uastc,decoded",
    );
    expect(text("etc2,astc", true, true, 999999999).length).toBeLessThan(97);
    for (const side of [-5, 0, 0.5, 1_000_000_000, Number.NaN])
      expect(text("etc2,astc", false, true, side)).toBe("block,astc,decoded");
    for (const [gpu, ready, astc] of [
      ["etc2,astc", false, false],
      ["etc2,astc", true, false],
      ["s3tc,bptc,rgtc", true, true],
      ["none", false, true],
    ] as const)
      expect(text(gpu, ready, astc, 4096)).toBe(text(gpu, ready, astc));
  });

  it("reads the limit of a context, and none from a lost one", () => {
    const gl = (side: unknown) =>
      ({
        MAX_TEXTURE_SIZE: 0x0d33,
        getParameter: (name: number) => (name === 0x0d33 ? side : 0),
      }) as unknown as WebGL2RenderingContext;
    expect(maxTextureSideOf(gl(8192))).toBe(8192);
    expect(maxTextureSideOf(gl(null))).toBeUndefined();
    expect(maxTextureSideOf(gl(0))).toBeUndefined();
    expect(maxTextureSideOf(null)).toBeUndefined();
  });

  it("drops a rejected ASTC family", () => {
    expect(withoutAstc("s3tc,astc")).toBe("s3tc");
    expect(withoutAstc("astc")).toBe("none");
    expect(withoutAstc("none")).toBe("none");
  });

  it("pins the pure and item metadata hello bytes", () => {
    const facts = {
      protocol: 24,
      creditWindow: 2,
      token: null,
      backing: [640, 360],
      css: [640, 360],
      dprMilli: 1000,
      gpuFormats: "none",
    } as const;
    const pure =
      '{"type":"hello","protocol":"render-stream/24","receiver":"gsw-render-stream-client","receiver_kind":"gsw-canvas","credit_stage":"submitted","credit_window":2,"inbound_buffer_bytes":16777216,"token":null,"manifest_sha256":null,"presentation_backing_w":640,"presentation_backing_h":360,"presentation_css_w":640,"presentation_css_h":360,"dpr_milli":1000,"texture_encodings":"decoded","gpu_formats":"none","live_coding":"zstd-base,zstd"}';
    const tag1 =
      pure.slice(0, -1) +
      ',"item_meta":{"fields":["class","scene","path"],"groups":["cards"],"meta_keys":["key"]}}';
    const encoded = (s: string) => new TextEncoder().encode(s);
    expect(
      encoded(
        JSON.stringify(clientHello({ ...facts, itemMeta: mergeWants([]) })),
      ),
    ).toEqual(encoded(pure));
    expect(JSON.stringify(clientHello({ ...facts, gpuFormats: "bptc" }))).toBe(
      pure.replace(
        '"texture_encodings":"decoded","gpu_formats":"none"',
        '"texture_encodings":"block,decoded","gpu_formats":"bptc"',
      ),
    );
    expect(
      encoded(
        JSON.stringify(
          clientHello({
            ...facts,
            itemMeta: mergeWants([
              {
                id: "tag1",
                wants: {
                  fields: ["path", "class", "scene"],
                  groups: ["cards"],
                  metaKeys: ["key"],
                },
              },
            ]),
          }),
        ),
      ),
    ).toEqual(encoded(tag1));
  });

  it.each([
    "instance_id",
    "mouse_filter",
  ] as const)("accepts %s in protocol 24 hellos and grants", (field) => {
    const request = { fields: [field], groups: [], meta_keys: [] };
    const facts = {
      protocol: 24,
      creditWindow: 2,
      token: null,
      backing: [640, 360],
      css: [640, 360],
      dprMilli: 1000,
      gpuFormats: "none",
      itemMeta: request,
    } as const;
    expect(clientHello(facts).item_meta).toEqual(request);
    expect(itemMetaRequestProblem(request, 24)).toBeNull();
  });

  it("carries the token only in the hello field", () => {
    const token = "a".repeat(64);
    const hello = clientHello({
      protocol: 24,
      creditWindow: 1,
      token,
      backing: [1920, 1080],
      css: [960, 540],
      dprMilli: 2000,
      gpuFormats: "none",
    });
    expect(hello.token).toBe(token);
    expect(hello.presentation_css_w).toBe(960);
    expect(hello.dpr_milli).toBe(2000);
    expect(hello.credit_window).toBe(1);
  });
});

describe("coreStartOptions (PH2)", () => {
  it("damage redraw is opt-in and composes with transparent clear", () => {
    expect(coreStartOptions(24, true, false, false)).toBe(coreStartOptions(24));
    expect(JSON.parse(coreStartOptions(24, false, true, true))).toMatchObject({
      damage_redraw: true,
      transparent_clear: true,
      viewports: false,
    });
  });

  it("keeps the default options identical and adds transparent_clear only when enabled", () => {
    for (const viewports of [true, false]) {
      const original = coreStartOptions(24, viewports);
      expect(coreStartOptions(24, viewports, false)).toBe(original);
      expect(original).not.toContain("transparent_clear");
      expect(coreStartOptions(24, viewports, true)).toBe(
        `${original.replace('"rgb10a2"', '"rgba8"').slice(0, -1)},"transparent_clear":true}`,
      );
    }
  });

  it("asks the core for no record digests, at the endpoint's protocol", () => {
    const o = JSON.parse(coreStartOptions(24));
    expect(o).toEqual({
      digest: "none",
      sabotage: [],
      format: "rgb10a2",
      texture_encodings: "block,decoded",
      live_protocol: 24,
      log: "summary",
    });
    // rs-gsw-wasm reads the option as the exact text `"digest":"none"` (parse_options).
    expect(coreStartOptions(24)).toContain('"digest":"none"');
  });

  it("omits default backing and passes a chosen scale to wasm only", () => {
    const original = coreStartOptions(24);
    expect(coreStartOptions(24, true, false, false, false, true, 1)).toBe(
      original,
    );
    expect(coreStartOptions(24, true, false, false, false, true, 0.5)).toBe(
      `${original.slice(0, -1)},"backing":"0.5"}`,
    );
  });

  it("omits default coverTiles and emits false only when disabled", () => {
    const original =
      '{"digest":"none","sabotage":[],"format":"rgb10a2","texture_encodings":"block,decoded","live_protocol":24,"log":"summary"}';
    expect(coreStartOptions(24)).toBe(original);
    expect(coreStartOptions(24, true, false, false, false, true)).toBe(
      original,
    );
    expect(coreStartOptions(24, true, false, false, false, false)).toBe(
      `${original.slice(0, -1)},"coverTiles":false}`,
    );
  });

  it("adds viewports:false only when asked (render-stream/24 D3)", () => {
    expect(coreStartOptions(24, true)).toBe(coreStartOptions(24));
    expect(JSON.parse(coreStartOptions(24, false))).toEqual({
      ...JSON.parse(coreStartOptions(24)),
      viewports: false,
    });
    // rs-gsw-wasm reads the option as the exact text `"viewports":false` (parse_options).
    expect(coreStartOptions(24, false)).toContain('"viewports":false');
    expect(coreStartOptions(24)).not.toContain("viewports");
  });
});

it("uses protocol 24 for the live offer", () => {
  expect(clientProtocol(24)).toBe(24);
});
