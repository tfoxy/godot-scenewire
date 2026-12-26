// Self-test of the mip level legs' checks (lib/canvas-mips-checks.ts): a recording made up from
// fixtures/canvas-inputs/mips.json passes them, and one altered value of each kind fails.
import { readFileSync } from "node:fs";
import { zstdCompressSync } from "node:zlib";
import { describe, expect, it } from "vitest";

import {
  bodyKindProblems,
  type Delivery,
  drawProblems,
  expectedUploads,
  levelColour,
  type MipItem,
  type MipLayout,
  type MipMaterial,
  type MipSession,
  type MipTexture,
  offProblems,
  pixelProblems,
  type Rgb,
  replayVerdict,
  sameBodyProblems,
  sessionProblems,
} from "../lib/canvas-mips-checks";

const layout = JSON.parse(
  readFileSync(
    new URL("../../fixtures/canvas-inputs/mips.json", import.meta.url),
    "utf8",
  ),
) as MipLayout;

// --- bodies -----------------------------------------------------------------------------------

type Stored = "RGBA8" | "RGB8" | "DXT1" | "ASTC_4x4" | "UASTC";

/** One 4x4 block, or one texel, of a plain colour. */
function unit(format: Stored, [r, g, b]: Rgb): number[] {
  if (format === "RGB8") return [r, g, b];
  if (format === "RGBA8") return [r, g, b, 255];
  if (format === "DXT1") {
    const c = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    return [c & 255, c >> 8, c & 255, c >> 8, 0, 0, 0, 0];
  }
  if (format === "ASTC_4x4")
    return [
      0xfc,
      0xfd,
      255,
      255,
      255,
      255,
      255,
      255,
      r,
      r,
      g,
      g,
      b,
      b,
      255,
      255,
    ];
  const bits =
    0x17n |
    (BigInt(r) << 5n) |
    (BigInt(g) << 13n) |
    (BigInt(b) << 21n) |
    (255n << 29n);
  return Array.from({ length: 16 }, (_, i) =>
    Number((bits >> BigInt(8 * i)) & 255n),
  );
}

function chain(format: Stored, size: number, colours: Rgb[]): Uint8Array[] {
  return Array.from({ length: Math.log2(size) + 1 }, (_, level) => {
    const side = size >> level;
    const units =
      format === "RGB8" || format === "RGBA8"
        ? side * side
        : Math.ceil(side / 4) ** 2;
    const one = unit(format, colours[level] as Rgb);
    return new Uint8Array(Array.from({ length: units }, () => one).flat());
  });
}

function grt1(format: Stored, size: number, levels: Uint8Array[]): Uint8Array {
  const data = Buffer.concat(levels);
  const meta = Buffer.from(
    JSON.stringify({ format, width: size, height: size, mipmaps: true }),
  );
  const length = (n: number) => {
    const b = Buffer.alloc(4);
    b.writeUInt32LE(n);
    return b;
  };
  return Buffer.concat([
    Buffer.from("GRT1\r\n\x1a\n", "latin1"),
    length(meta.length),
    meta,
    length(data.length),
    data,
  ]);
}

/** A KTX2 as far as the checks read it: the header, the level index and zstd levels. */
function ktx2(size: number, levels: Uint8Array[]): Uint8Array {
  const packed = levels.map((l) => zstdCompressSync(l));
  const head = Buffer.alloc(80 + 24 * levels.length);
  Buffer.from("\xabKTX 20\xbb\r\n\x1a\n", "latin1").copy(head);
  for (const [at, value] of [
    [20, size],
    [24, size],
    [40, levels.length],
    [44, 2],
  ] as const)
    head.writeUInt32LE(value, at);
  let offset = head.length;
  packed.forEach((level, i) => {
    head.writeBigUInt64LE(BigInt(offset), 80 + 24 * i);
    head.writeBigUInt64LE(BigInt(level.length), 88 + 24 * i);
    offset += level.length;
  });
  return Buffer.concat([head, ...packed]);
}

/** The colours of texture `name`, level 0 first. */
const coloursOf = (name: string): Rgb[] =>
  layout.levels.map((_, level) => levelColour(layout, name, level));

function body(format: Stored, size: number, colours: Rgb[]) {
  const levels = chain(format, size, colours);
  return format === "UASTC" ? ktx2(size, levels) : grt1(format, size, levels);
}

// --- a recording ------------------------------------------------------------------------------

interface Recording {
  session: MipSession;
  textures: Record<string, MipTexture>;
  bodies: Map<string, Uint8Array>;
  items: MipItem[];
  materials: MipMaterial[];
  lines: Array<{ pixel: string; rgb: number[] }>;
  first: Map<string, string>;
}

const IDS: Record<string, number> = {
  decoded: 1,
  block: 2,
  encoded: 3,
  late: 4,
};

function recording(delivery: Delivery): Recording {
  const bodies = new Map<string, Uint8Array>();
  const textures: Record<string, MipTexture> = {};
  for (const { name, size, format } of layout.textures) {
    const entry: MipTexture = {
      kind: "image",
      status: "ok",
      format: "RGBA8",
      source_format: format === "dxt1" ? "DXT1" : null,
      width: size,
      height: size,
      mipmaps: true,
      hash: `${name}-decoded`,
      payload_bytes: 1,
      variants: [],
    };
    bodies.set(`${name}-decoded`, body("RGBA8", size, coloursOf(name)));
    const variant = (encoding: string, format: string | null) => {
      const hash = `${name}-${encoding}`;
      entry.variants.push({ encoding, format, hash, payload_bytes: 1 });
      bodies.set(
        hash,
        body((format as Stored | null) ?? "UASTC", size, coloursOf(name)),
      );
    };
    if (name === "block") variant("block", "DXT1");
    if (name === "encoded" && delivery === "astc") variant("astc", "ASTC_4x4");
    if (name === "encoded" && delivery === "basis-uastc")
      variant("uastc", null);
    textures[name] = entry;
  }
  const items = layout.draws.map((draw): MipItem => {
    const [x, y, side] = draw.rect;
    const id = IDS[draw.texture] as number;
    const size = layout.textures.find((t) => t.name === draw.texture)?.size;
    const source = draw.via === "sampler" ? 4 : (size as number);
    const scale = draw.via === "surface" ? 1 : side / source;
    return {
      xform: [scale, 0, 0, scale, x, y],
      texture_filter: draw.via === "sampler" ? "nearest" : draw.filter,
      material: draw.via === "sampler" ? 9 : null,
      commands: [
        draw.via === "surface"
          ? { op: "add_mesh", tex: id }
          : {
              op: "add_texture_rect_region",
              tex: draw.via === "sampler" ? 8 : id,
              rect: [0, 0, source, source],
            },
      ],
    };
  });
  return {
    session: {
      canvas2d: {
        version: 1,
        mipmap_blend: "linear",
        anisotropy: 4,
        mipmap_bias: 0,
      },
      resources: { texture_delivery: { mode: delivery } },
    },
    textures,
    bodies,
    items,
    materials: [
      {
        id: 9,
        status: "ok",
        params: [{ name: "chain", value: { tex: IDS.encoded } }],
      },
    ],
    first: new Map(
      layout.draws.map((d, i) => [
        `${d.rect[0]},${d.rect[1]}`,
        d.late ? "nearest" : (items[i]?.texture_filter ?? ""),
      ]),
    ),
    lines: layout.draws.map((d) => ({
      pixel: d.name,
      rgb: [...levelColour(layout, d.texture, d.level)],
    })),
  };
}

const problems = (r: Recording, delivery: Delivery) => ({
  session: sessionProblems(r.session, delivery, true),
  bodies: bodyKindProblems(layout, delivery, r.textures, r.bodies),
  draws: drawProblems(layout, IDS, r.items, r.materials, r.first),
  pixels: pixelProblems(layout, r.lines),
});

/** The texture's colours with level `level`'s replaced. */
const recoloured = (name: string, level: number): Rgb[] =>
  coloursOf(name).map(
    (c, i): Rgb => (i === level ? [255 - c[0], 255 - c[1], 255 - c[2]] : c),
  );

const item = (r: Recording, name: string) =>
  r.items[layout.draws.findIndex((d) => d.name === name)] as MipItem;

type Check = keyof ReturnType<typeof problems>;

const ALTERED: Array<
  [string, Delivery, Check, RegExp, (r: Recording) => void]
> = [
  [
    "a decoded body's level colour",
    "passthrough",
    "bodies",
    /decoded decoded body level 2 holds/,
    (r) =>
      r.bodies.set(
        "decoded-decoded",
        body("RGBA8", 64, recoloured("decoded", 2)),
      ),
  ],
  [
    "a block body's level colour",
    "passthrough",
    "bodies",
    /block block body level 3 holds/,
    (r) =>
      r.bodies.set("block-block", body("DXT1", 64, recoloured("block", 3))),
  ],
  [
    "an ASTC body's level colour",
    "astc",
    "bodies",
    /encoded astc body level 4 holds/,
    (r) =>
      r.bodies.set(
        "encoded-astc",
        body("ASTC_4x4", 128, recoloured("encoded", 4)),
      ),
  ],
  [
    "a Basis body's level colour",
    "basis-uastc",
    "bodies",
    /encoded uastc body level 3 holds/,
    (r) =>
      r.bodies.set(
        "encoded-uastc",
        body("UASTC", 128, recoloured("encoded", 3)),
      ),
  ],
  [
    "a chain that ends one level early",
    "basis-uastc",
    "bodies",
    /encoded uastc body 7 levels of 8/,
    (r) =>
      r.bodies.set(
        "encoded-uastc",
        ktx2(128, chain("UASTC", 128, coloursOf("encoded")).slice(0, -1)),
      ),
  ],
  [
    "a decoded fallback for the ASTC body",
    "astc",
    "bodies",
    /encoded: variants \[\], expected \[\["astc","ASTC_4x4"\]\]/,
    (r) => {
      (r.textures.encoded as MipTexture).variants = [];
    },
  ],
  [
    "the session's delivery",
    "astc",
    "session",
    /delivery mode passthrough/,
    (r) => {
      r.session.resources = { texture_delivery: { mode: "passthrough" } };
    },
  ],
  [
    "a missing grant",
    "passthrough",
    "session",
    /canvas2d undefined/,
    (r) => {
      delete r.session.canvas2d;
    },
  ],
  [
    "a draw's filter",
    "passthrough",
    "draws",
    /block-linear_mipmaps-8: filter nearest/,
    (r) => {
      item(r, "block-linear_mipmaps-8").texture_filter = "nearest";
    },
  ],
  [
    "a draw's scale",
    "passthrough",
    "draws",
    /decoded-nearest_mipmaps-16: 32 px wide/,
    (r) => {
      item(r, "decoded-nearest_mipmaps-16").xform[0] = 0.5;
    },
  ],
  [
    "a late draw that had its mipmap filter from the start",
    "passthrough",
    "draws",
    /late-linear_mipmaps-8: first drawn with linear_mipmaps/,
    (r) => {
      const [x, y] = layout.draws.find((d) => d.late)?.rect ?? [];
      r.first.set(`${x},${y}`, "linear_mipmaps");
    },
  ],
  [
    "the surface's texture",
    "passthrough",
    "draws",
    /decoded-surface-linear_mipmaps-16:/,
    (r) => {
      const command = item(r, "decoded-surface-linear_mipmaps-16").commands[0];
      if (command) command.tex = IDS.block;
    },
  ],
  [
    "the sampler's texture",
    "passthrough",
    "draws",
    /encoded-sampler-linear_mipmaps-16: material/,
    (r) => {
      const param = r.materials[0]?.params[0];
      if (param) param.value = { tex: IDS.block };
    },
  ],
  [
    "a drawn colour past the tolerance",
    "passthrough",
    "pixels",
    /block-nearest_mipmaps-16: the engine drew/,
    (r) => {
      const line = r.lines.find((l) => l.pixel === "block-nearest_mipmaps-16");
      // The block texture's level 2 is its colour 3, yellow: red is 255 there.
      if (line?.rgb) line.rgb[0] = 255 - layout.tolerance - 1;
    },
  ],
];

describe("canvas mip level checks", () => {
  it.each<Delivery>([
    "passthrough",
    "astc",
    "basis-uastc",
  ])("pass a %s recording that matches mips.json", (delivery) => {
    expect(problems(recording(delivery), delivery)).toEqual({
      session: [],
      bodies: [],
      draws: [],
      pixels: [],
    });
  });

  it.each(ALTERED)("fail on %s", (_, delivery, check, message, alter) => {
    const r = recording(delivery);
    alter(r);
    expect(problems(r, delivery)[check].join("; ")).toMatch(message);
  });

  it("fail on a rendered body that is not the headless one", () => {
    const headless = recording("astc").textures;
    const rendered = recording("astc").textures;
    expect(sameBodyProblems(headless, rendered)).toEqual([]);
    const variant = rendered.encoded?.variants[0];
    if (variant) variant.hash = "other";
    expect(sameBodyProblems(headless, rendered).join()).toMatch(/^encoded:/);
  });

  it("fail on a canvas2d key without the grant", () => {
    const metas = [{ type: "session" }, { type: "transaction" }];
    expect(offProblems(metas)).toEqual([]);
    expect(offProblems([{ type: "session", canvas2d: {} }])).toEqual([
      'a session record has "canvas2d"',
    ]);
  });
});

describe("canvas mip level replay verdict", () => {
  // The formats the NVIDIA desktop renderer offers: no ASTC.
  const astc = expectedUploads(layout, "astc", "s3tc,bptc,rgtc");
  const covered = expectedUploads(layout, "astc", "s3tc,astc");
  const leg = (not_covered: string[], problems: string[] = []) => ({
    checks: { colours: problems },
    not_covered,
  });

  // The verdict takes no renderer: the GPU and SwiftShader end alike.
  it("is unsuccessful when a wanted format is missing", () => {
    expect(astc.uploads.encoded).toBe("decoded");
    expect(astc.notCovered).toHaveLength(1);
    const verdict = replayVerdict([leg(astc.notCovered)], true);
    expect(verdict.success).toBe(false);
    expect(verdict.line).toContain("missing format");
    expect(verdict.line).toContain("every check that ran passed");
  });

  it("is successful when every format was covered", () => {
    expect(covered.notCovered).toEqual([]);
    expect(replayVerdict([leg(covered.notCovered)], true)).toEqual({
      success: true,
      line: null,
    });
  });

  it("does not excuse a failed check with the missing format", () => {
    const failed = [leg(astc.notCovered, ["a wrong colour"])];
    const verdict = replayVerdict(failed, false);
    expect(verdict.success).toBe(false);
    expect(verdict.line).toContain("missing format");
    expect(verdict.line).toContain("checks failed too");
  });
});
