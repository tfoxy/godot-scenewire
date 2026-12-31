// Copied from packages/effects/test/item-shader.test.ts at 735ee1d98.

import { describe, expect, it } from "vitest";
import {
  ITEM_SHADER_PRELUDE_NAMES,
  parseShader,
  stripIncludeMarkers,
  transpileGodotItemShader,
  transpileGodotShader,
  UnsupportedShaderError,
} from "../../src/godot/shaders";

// What a Godot 4.5.1 RenderingServer receives for a `.gdshader` (the scene layer's preprocessor:
// every run of spaces/tabs is one space, an `#include` becomes `@@>path`, the include's output and
// `@@<path`). The synthetic shaders are render-stream fixtures'; they are
// written out here so this package test needs nothing outside the package.
const server = (text: string) => text.replace(/[ \t]+/g, " ");

describe("lit item shader", () => {
  const translate = (fragment: string, light = "", declarations = "") =>
    transpileGodotItemShader(
      `shader_type canvas_item;
      ${declarations}
      void fragment() { ${fragment} }
      void light() { ${light} }`,
      { lit: true },
    );

  it("keeps a single fragment entry and a per-light entry with all RD inputs", () => {
    const shader = translate(
      "frag_value = gain; NORMAL_MAP = texture(TEXTURE, UV).rgb; NORMAL_MAP_DEPTH = gain; LIGHT_VERTEX.z = gain; SHADOW_VERTEX += vec2(1.0);",
      `if (LIGHT_IS_DIRECTIONAL) return;
      float angle = shade(NORMAL, LIGHT_DIRECTION);
      LIGHT = COLOR * LIGHT_COLOR * LIGHT_ENERGY * angle * gain;
      LIGHT += vec4(LIGHT_POSITION - LIGHT_VERTEX, 0.0);
      LIGHT += vec4(SCREEN_UV + UV + TEXTURE_PIXEL_SIZE, FRAGCOORD.zw);
      LIGHT += texture(TEXTURE, UV) * SPECULAR_SHININESS * frag_value;
      SHADOW_MODULATE = vec4(0.5);`,
      `uniform float gain = 0.5;
      varying float frag_value;
      float shade(vec3 normal, vec3 direction) { return dot(normal, direction); }`,
    );
    expect(shader.lit).toBe(true);
    expect(shader.specularShininess).toBe(true);
    expect(shader.glsl).toContain("#define GSW_LIT");
    expect(shader.glsl).toContain("#define GSW_LIGHT_CODE");
    expect(shader.glsl).toContain("#define GSW_NORMAL_MAP_USED");
    expect(shader.glsl).toContain("#define GSW_SPECULAR_SHININESS_USED");
    expect(shader.glsl).toContain(
      "#define FRAGCOORD vec4(gl_FragCoord.xy, 0.0, gl_FragCoord.w)",
    );
    expect(shader.glsl).toContain("inout vec3 NORMAL_MAP");
    expect(shader.glsl).toContain("inout float NORMAL_MAP_DEPTH");
    expect(shader.glsl).toContain("inout vec3 LIGHT_VERTEX");
    expect(shader.glsl).toContain("inout vec2 SHADOW_VERTEX");
    expect(shader.glsl).toContain("void godot_item_light(inout vec4 LIGHT");
    expect(shader.glsl).toContain("if (LIGHT_IS_DIRECTIONAL) return;");
    expect(shader.glsl).toContain("float shade(vec3 normal, vec3 direction)");
    expect(shader.glsl).toContain("float frag_value;");
    expect(shader.uniforms.map((uniform) => uniform.name)).toEqual(["gain"]);
    expect(shader.screenPixelSize).toBe(true);
  });

  it("keeps globals used only by light() and lets NORMAL affect COLOR", () => {
    const shader = translate(
      "COLOR.rgb = NORMAL;",
      "LIGHT = vec4(light_value);",
      "global uniform float light_value;",
    );
    expect(shader.glsl).toContain("COLOR.rgb = NORMAL;");
    expect(shader.glsl).toContain("#define GSW_NORMAL_USED");
    expect(shader.uniforms[0]).toMatchObject({
      name: "light_value",
      global: true,
    });
  });

  it("emits the engine light mode when there is no light()", () => {
    const shader = transpileGodotItemShader(
      "shader_type canvas_item; render_mode light_only; void fragment() {}",
      { lit: true },
    );
    expect(shader.glsl).toContain("#define GSW_LIGHT_ONLY");
    expect(shader.glsl).not.toContain("GSW_LIGHT_CODE");
    expect(shader.glsl).not.toContain("godot_item_light");
    expect(translate("", "", "render_mode unshaded;").glsl).toContain(
      "#define GSW_UNSHADED",
    );
  });

  it.each([
    "NORMAL_TEXTURE",
    "SPECULAR_SHININESS_TEXTURE",
    "REGION_RECT",
    "POINT_COORD",
    "VERTEX",
    "MODEL_MATRIX",
    "texture_sdf",
    "texture_sdf_normal",
    "sdf_to_screen_uv",
    "screen_uv_to_sdf",
    "NORMAL_MAP",
    "NORMAL_MAP_DEPTH",
    "SHADOW_VERTEX",
    "AT_LIGHT_PASS",
    "SCREEN_PIXEL_SIZE",
  ])("refuses unsupported light() input %s by name", (name) => {
    expect(() => translate("", `LIGHT = vec4(${name});`)).toThrow(name);
  });

  it("renames a user sampler colliding with the lit atlas", () => {
    const shader = translate(
      "",
      "LIGHT = texture(GSW_LIGHT_ATLAS, UV);",
      "uniform sampler2D GSW_LIGHT_ATLAS;",
    );
    expect(shader.samplers[0]).toMatchObject({
      name: "GSW_LIGHT_ATLAS",
      glslName: "GSW_UNIFORM_GSW_LIGHT_ATLAS",
    });
    expect(shader.glsl).toContain("texture(GSW_UNIFORM_GSW_LIGHT_ATLAS, UV)");
  });

  it("keeps a colliding screen sampler alias out of the lit executor", () => {
    const shader = translate(
      "COLOR *= texture(GSW_LIGHT_ATLAS, SCREEN_UV);",
      "LIGHT = LIGHT_COLOR;",
      "uniform sampler2D GSW_LIGHT_ATLAS : hint_screen_texture;",
    );
    expect(shader.screenTexture?.names).toEqual(["GSW_LIGHT_ATLAS"]);
    expect(shader.glsl).not.toContain("#define GSW_LIGHT_ATLAS SCREEN_TEXTURE");
    expect(shader.glsl).toContain(
      "#define GSW_UNIFORM_GSW_LIGHT_ATLAS SCREEN_TEXTURE",
    );
    expect(shader.glsl).toContain(
      "texture(GSW_UNIFORM_GSW_LIGHT_ATLAS, SCREEN_UV)",
    );
  });

  it("preserves the old translation and refusals without the opt-in", () => {
    const code =
      "shader_type canvas_item; void fragment() { COLOR.rgb = NORMAL; }";
    expect(() => transpileGodotItemShader(code)).toThrow("NORMAL");
    const old =
      "shader_type canvas_item; void fragment() {} void light() { LIGHT = vec4(NORMAL_TEXTURE); }";
    expect(transpileGodotItemShader(old)).toEqual(
      transpileGodotItemShader("shader_type canvas_item; void fragment() {}"),
    );
  });
});

const TINT = server(`shader_type canvas_item;

@@>res://inc/common.gdshaderinc
vec4 grid(vec4 c) {
	return vec4(c.rgb, 1.0);
}

@@<res://inc/common.gdshaderinc

uniform vec4 tint = vec4(1.0);
uniform float gain = 1.0;

void fragment() {
	COLOR = grid(tint * gain);
}
`);

const PHASE = server(`shader_type canvas_item;

uniform int phase;

void fragment() {
	int p = phase % 6;
	COLOR = vec4(float(p) * 0.2, float(5 - p) * 0.2, 0.4, 1.0);
}
`);

const PHASE_TINT = server(`shader_type canvas_item;

uniform int phase;
uniform vec4 tint;

void fragment() {
	COLOR = vec4(tint.rgb * (float(phase % 6) * 0.2), 1.0);
}
`);

const TYPES = server(`shader_type canvas_item;

uniform bool on;
uniform int k;
uniform float f;
uniform vec2 v2;
uniform vec3 v3;
uniform ivec2 iv;
uniform float lv[4];

void fragment() {
	COLOR = on ? vec4(v2.x, v3.y, lv[k], 1.0) : vec4(f, float(iv.y) * 0.2, 0.0, 1.0);
}
`);

const INST = server(`shader_type canvas_item;

instance uniform vec4 inst_color = vec4(1.0);

void fragment() {
	COLOR = vec4(inst_color.rgb, 1.0);
}
`);

const PAL = server(`shader_type canvas_item;

uniform sampler2D pal : filter_nearest;
uniform vec4 mul = vec4(1.0);

void fragment() {
	COLOR = texture(pal, UV) * mul;
}
`);

const BURN = server(`shader_type canvas_item;

uniform int iterations;

void fragment() {
	float acc = 0.0;
	vec2 p = UV;
	for (int i = 0; i < iterations; i++) {
		acc += fract(sin(dot(p, vec2(12.9898, 78.233)) + float(i)) * 43758.5453);
		p += vec2(0.001 * acc, 0.0);
	}
	COLOR = vec4(0.0, 0.0, 0.0, step(1e9, acc));
}
`);

const SH_A = server(`shader_type canvas_item;

void fragment() {
	COLOR = vec4(0.2, 0.8, 0.4, 1.0);
}
`);

describe("transpileGodotItemShader (item-space module)", () => {
  it("strips the preprocessor's include markers and keeps the included code", () => {
    expect(stripIncludeMarkers(TINT)).not.toContain("@@");
    const t = transpileGodotItemShader(TINT);
    expect(t.glsl).not.toContain("@@");
    expect(t.glsl).toContain("vec4 grid(vec4 c)");
    expect(t.glsl).toContain(
      `void ${ITEM_SHADER_PRELUDE_NAMES.entry}(inout vec4 COLOR, in vec2 UV) {`,
    );
    expect(t.glsl).toContain("COLOR = grid(tint * gain);");
    expect(t.uniforms).toEqual([
      {
        name: "tint",
        type: "vec4",
        instance: false,
        components: 4,
        integer: false,
        unset: [1, 1, 1, 1],
      },
      {
        name: "gain",
        type: "float",
        instance: false,
        components: 1,
        integer: false,
        unset: [1],
      },
    ]);
    expect(t.blend).toBe("mix");
    expect(t.lightMode).toBe("normal");
  });

  it("does not seed COLOR, multiply a modulate or own main()", () => {
    const t = transpileGodotItemShader(SH_A);
    expect(t.glsl).not.toMatch(/\bmain\s*\(/);
    expect(t.glsl).not.toContain("MODULATE");
    expect(t.glsl).not.toContain("texture(TEXTURE");
    expect(t.glsl).toContain("COLOR = vec4(0.2, 0.8, 0.4, 1.0);");
  });

  it("keeps int literals int where Godot does (int arithmetic) and floats elsewhere", () => {
    const phase = transpileGodotItemShader(PHASE).glsl;
    expect(phase).toContain("int p = phase % 6;");
    expect(phase).toContain("float(5 - p) * 0.2");
    const pt = transpileGodotItemShader(PHASE_TINT).glsl;
    expect(pt).toContain("float(phase % 6) * 0.2");
    const types = transpileGodotItemShader(TYPES);
    expect(types.glsl).toContain("lv[k]");
    expect(types.glsl).toContain("float(iv.y) * 0.2");
    expect(types.uniforms.map((u) => [u.name, u.type, u.unset])).toEqual([
      ["on", "bool", [0]],
      ["k", "int", [0]],
      ["f", "float", [0]],
      ["v2", "vec2", [0, 0]],
      ["v3", "vec3", [0, 0, 0]],
      ["iv", "ivec2", [0, 0]],
      ["lv", "float", [0, 0, 0, 0]],
    ]);
    expect(types.uniforms.find((u) => u.name === "lv")?.arrayLength).toBe(4);
    const burn = transpileGodotItemShader(BURN).glsl;
    expect(burn).toContain("for (int i = 0; i < iterations; i++)");
    expect(burn).toContain("step(1e9, acc)");
  });

  it("keeps the signed exponent of a float, but not a name that ends like one", () => {
    const { glsl } = transpileGodotItemShader(`shader_type canvas_item;
void fragment() {
  float a1e = 2.0;
  COLOR.a = max(UV.x, 1e-7) + 2.5E+3 + .5e-1 + (a1e-7);
}`);
    expect(glsl).toContain("max(UV.x, 1e-7) + 2.5E+3 + .5e-1 + (a1e-7.0)");
  });

  it("keeps the integers of texel functions, remainders and int arrays", () => {
    const { glsl } = transpileGodotItemShader(
      server(`shader_type canvas_item;

float edge(sampler2D picture, ivec2 at) {
	ivec2 size = textureSize(picture, 0);
	return texelFetch(picture, clamp(at, ivec2(0), size - 1), 0).a;
}

void fragment() {
	int[2] steps = {1, 3};
	vec2 s = 2.0 / vec2(textureSize(TEXTURE, (0)));
	float sum = max(0, edge(TEXTURE, ivec2(UV / s)));
	for (int i = 0; i < 4; i++) {
		sum += float(i * 672393 % 17) / 17.0 + float(7 % steps[i % 2]);
	}
	COLOR = vec4(sum, texelFetch(TEXTURE, ivec2(1, 2), 0).rgb);
}
`),
    );
    expect(glsl).toContain("ivec2 size = textureSize(picture, 0);");
    expect(glsl).toContain("clamp(at, ivec2(0.0), size - 1), 0).a");
    expect(glsl).toContain("int[2] steps = int[2](1, 3);");
    expect(glsl).toContain("vec2(textureSize(TEXTURE, (0)))");
    expect(glsl).toContain("max(0.0, edge(");
    expect(glsl).toContain("float(i * 672393 % 17) / 17.0");
    expect(glsl).toContain("float(7 % steps[i % 2])");
    expect(glsl).toContain("texelFetch(TEXTURE, ivec2(1.0, 2.0), 0).rgb");
  });

  it("writes Godot's array initialisers as constructors, in both stages", () => {
    const t = transpileGodotItemShader(
      server(`shader_type canvas_item;

const vec2 RING[2] = {
	vec2(1, 0), vec2(0, 1)
};

vec2 ring(int i) {
	return RING[i];
}

void vertex() {
	VERTEX += ring(1);
}

void fragment() {
	const float a[] = {1.0, 2.0}, b[2] = {3.0, 4.0};
	COLOR.rg = ring(0) * a[0] * b[1];
}
`),
    );
    // Declarations after a label and in a for header.
    const labelled = transpileGodotItemShader(
      server(`shader_type canvas_item;
void fragment() {
	switch (int(UV.x)) {
		case 0: float w[2] = {0.25, 0.75}; COLOR.r = w[1]; break;
		default: float[2] v = {0.5, 1.0}; COLOR.r = v[0];
	}
	for (float s[2] = {0.0, 2.0}; s[0] < s[1]; s[0] += 1.0) COLOR.g += 0.1;
}
`),
    ).glsl;
    expect(labelled).toContain("case 0: float w[2] = float[2](0.25, 0.75);");
    expect(labelled).toContain("default: float[2] v = float[2](0.5, 1.0);");
    expect(labelled).toContain("for (float s[2] = float[2](0.0, 2.0);");
    // Lists that declare nothing are refused, but light() is dropped before they are read.
    const assigned = "float w[2]; w = {0.25, 0.75};";
    expect(() =>
      transpileGodotItemShader(
        `shader_type canvas_item;\nvoid fragment() { ${assigned} COLOR.r = w[0]; }`,
      ),
    ).toThrow(/brace initialiser/);
    expect(
      transpileGodotItemShader(
        `shader_type canvas_item;\nvoid fragment() { COLOR.r = 0.5; }\nvoid light() { ${assigned} LIGHT = vec4(w[0]); }`,
      ).glsl,
    ).toContain("COLOR.r = 0.5;");
    // A list of constants hides no code, so lighting outputs may stand beside it.
    expect(
      transpileGodotItemShader(
        "shader_type canvas_item;\nconst float k[2] = {1.0, 2.0};\nvoid fragment() {\n NORMAL.x = 0.5;\n}",
      ).lightingOutputs,
    ).toEqual(["NORMAL"]);
    const ring = "const vec2 RING[2] = vec2[2](";
    expect(t.glsl).toContain(ring);
    expect(t.vertexGlsl).toContain(ring);
    expect(t.glsl).toContain("vec2(1.0, 0.0), vec2(0.0, 1.0)");
    expect(t.glsl).toContain(
      "const float a[] = float[](1.0, 2.0), b[2] = float[2](3.0, 4.0);",
    );
  });

  it("declares instance uniforms like any other, flagged instance", () => {
    const t = transpileGodotItemShader(INST);
    expect(t.glsl).toContain("uniform vec4 inst_color;");
    expect(t.glsl).not.toContain("instance");
    expect(t.uniforms[0]).toMatchObject({
      name: "inst_color",
      instance: true,
      unset: [1, 1, 1, 1],
    });
  });

  it("honours sampler filter and repeat hints", () => {
    const t = transpileGodotItemShader(PAL);
    expect(t.samplers).toEqual([
      { name: "pal", filter: "nearest", repeat: null, default: "white" },
    ]);
    expect(t.glsl).toContain("uniform sampler2D pal;");
    const r = transpileGodotItemShader(
      "shader_type canvas_item;\nuniform sampler2D n : filter_linear, repeat_enable;\nvoid fragment() { COLOR = texture(n, UV); }\n",
    );
    expect(r.samplers).toEqual([
      { name: "n", filter: "linear", repeat: true, default: "white" },
    ]);
  });

  it("takes mipmap sampler hints with canvasMaps only", () => {
    for (const [hint, filter, anisotropic] of [
      ["filter_nearest_mipmap", "nearest", false],
      ["filter_linear_mipmap", "linear", false],
      ["filter_nearest_mipmap_anisotropic", "nearest", true],
      ["filter_linear_mipmap_anisotropic", "linear", true],
    ] as const) {
      const source = `shader_type canvas_item;\nuniform sampler2D n : ${hint};\nvoid fragment() { COLOR = texture(n, UV); }\n`;
      expect(
        transpileGodotItemShader(source, { canvasMaps: true }).samplers,
      ).toEqual([
        {
          name: "n",
          filter,
          mipmaps: true,
          ...(anisotropic ? { anisotropic: true } : {}),
          repeat: null,
          default: "white",
        },
      ]);
      expect(() => transpileGodotItemShader(source)).toThrow(
        `sampler "n": hint "${hint}" is not supported`,
      );
    }
  });

  it("reads render modes", () => {
    const t = transpileGodotItemShader(
      "shader_type canvas_item;\nrender_mode blend_sub, unshaded;\nvoid fragment() { COLOR.rgb *= 0.5; }\n",
    );
    expect(t.blend).toBe("sub");
    expect(t.lightMode).toBe("unshaded");
  });

  it("keeps indexed vector arrays, a scalar and both samplers in an item program", () => {
    const shader = transpileGodotItemShader(`shader_type canvas_item;
      uniform vec3 cells[121];
      uniform vec3 palette[8];
      uniform float cutoff = 0.25;
      uniform sampler2D paper : source_color, filter_linear, repeat_enable;
      uniform sampler2D grain : filter_nearest, repeat_disable, hint_default_black;
      void fragment() {
        int cell = int(clamp(floor(UV.x * 121.0), 0.0, 120.0));
        vec3 entry = cells[cell];
        int shade = int(clamp(entry.y, 0.0, 7.0));
        vec3 surface = texture(paper, UV).rgb * texture(grain, UV).r;
        COLOR = vec4(surface * palette[shade], step(cutoff, entry.x));
      }`);
    expect(
      shader.uniforms.map(({ name, components, arrayLength, unset }) => [
        name,
        components,
        arrayLength,
        unset,
      ]),
    ).toEqual([
      ["cells", 3, 121, Array(363).fill(0)],
      ["palette", 3, 8, Array(24).fill(0)],
      ["cutoff", 1, undefined, [0.25]],
    ]);
    expect(shader.samplers).toEqual([
      { name: "paper", filter: "linear", repeat: true, default: "white" },
      { name: "grain", filter: "nearest", repeat: false, default: "black" },
    ]);
    expect(shader.glsl).toContain("uniform vec3 cells[121];");
    expect(shader.glsl).toContain("uniform vec3 palette[8];");
    expect(shader.glsl).toContain("uniform sampler2D paper;");
    expect(shader.glsl).toContain("uniform sampler2D grain;");
    expect(shader.glsl).toContain("cells[cell]");
    expect(shader.glsl).toContain("palette[shade]");
    expect(shader.glsl).not.toContain("source_color");
  });

  it("drops light(), which runs only per light", () => {
    const t = transpileGodotItemShader(
      "shader_type canvas_item;\nvoid fragment() { COLOR.a = 1.0; }\nvoid light() { LIGHT = vec4(1.0); }\n",
    );
    expect(t.glsl).not.toContain("LIGHT");
  });

  it("reads the screen through one SCREEN_TEXTURE and gl_FragCoord-based SCREEN_UV", () => {
    const t = transpileGodotItemShader(
      "shader_type canvas_item;\nuniform float lod = 5.0;\nuniform sampler2D screen_tex : hint_screen_texture, filter_linear_mipmap;\nvoid fragment() { COLOR = texture(screen_tex, SCREEN_UV, lod); }",
    );
    expect(t.screenTexture).toEqual({ names: ["screen_tex"], mipmaps: true });
    expect(t.screenPixelSize).toBe(true);
    expect(t.samplers).toEqual([]);
    expect(t.glsl).toContain("uniform sampler2D SCREEN_TEXTURE;");
    expect(t.glsl).toContain("#define screen_tex SCREEN_TEXTURE");
    expect(t.glsl).toContain("uniform vec2 SCREEN_PIXEL_SIZE;");
    expect(t.glsl).toContain(
      "#define SCREEN_UV (gl_FragCoord.xy * SCREEN_PIXEL_SIZE)",
    );
    // Named SCREEN_TEXTURE itself, nearest (GLES3 ignores the filter, so no mipmaps): no alias.
    const n = transpileGodotItemShader(
      "shader_type canvas_item;\nuniform sampler2D SCREEN_TEXTURE : hint_screen_texture, filter_nearest;\nvoid fragment() { COLOR = texture(SCREEN_TEXTURE, SCREEN_UV); }",
    );
    expect(n.screenTexture).toEqual({
      names: ["SCREEN_TEXTURE"],
      mipmaps: false,
    });
    expect(n.glsl).not.toContain("#define SCREEN_TEXTURE");
    // A mipmap filter on a screen sampler the code never reads asks for no mip chain.
    const unused = transpileGodotItemShader(
      "shader_type canvas_item;\nuniform sampler2D s : hint_screen_texture, filter_linear_mipmap;\nvoid fragment() { COLOR = vec4(SCREEN_PIXEL_SIZE, 0.0, 1.0); }",
    );
    expect(unused.screenTexture).toEqual({ names: ["s"], mipmaps: false });
    expect(unused.glsl).not.toContain("#define SCREEN_UV");
    const plain = transpileGodotItemShader(
      "shader_type canvas_item;\nvoid fragment() { COLOR.a = 1.0; }",
    );
    expect(plain.screenTexture).toBeNull();
    expect(plain.screenPixelSize).toBe(false);
  });

  it("refuses what an item draw cannot execute exactly, naming it", () => {
    const refused: [string, RegExp][] = [
      [
        "shader_type canvas_item;\nuniform sampler2D screen_tex : hint_screen_texture, hint_default_black;\nvoid fragment() { COLOR = texture(screen_tex, SCREEN_UV); }",
        /hint_default_black/,
      ],
      [
        "shader_type canvas_item;\nvoid fragment() { COLOR = vec4(0.4, 0.2, 0.8 - 0.0 * step(0.0, texture_sdf(vec2(0.0))), 1.0); }",
        /texture_sdf/,
      ],
      [
        "shader_type spatial;\nvoid fragment() { ALBEDO = vec3(1.0, 0.0, 0.0); }",
        /shader_type/,
      ],
      [
        "shader_type canvas_item;\nvoid fragment() { COLOR.rg = VERTEX; }",
        /VERTEX/,
      ],
      [
        "shader_type canvas_item;\nvoid fragment() { COLOR.a = POINT_SIZE; }",
        /POINT_SIZE/,
      ],
      [
        "shader_type canvas_item;\nuniform sampler2D n : hint_roughness_r;\nvoid fragment() { COLOR = texture(n, UV); }",
        /hint_roughness_r/,
      ],
      [
        "shader_type canvas_item;\nuniform float f = 0.5 * 2.0;\nvoid fragment() { COLOR.a = f; }",
        /not a literal/,
      ],
      [
        "shader_type canvas_item;\nrender_mode blend_mix, skip_everything;\nvoid fragment() {}",
        /render_mode/,
      ],
      [
        "shader_type canvas_item;\nuniform mat2 m;\nvoid fragment() { COLOR.rg = m * COLOR.rg; }",
        /matrix uniforms/,
      ],
    ];
    for (const [src, why] of refused) {
      expect(() => transpileGodotItemShader(src)).toThrow(
        UnsupportedShaderError,
      );
      expect(() => transpileGodotItemShader(src)).toThrow(why);
    }
  });
});

// vertex() and varyings. The STS2 settings gear's shape (COLOR copied into a varying that
// the fragment multiplies back in), written out synthetically.
const HSV_GEAR = server(`shader_type canvas_item;
uniform float v = 1;
varying vec4 modulate_color;
void vertex() {
	modulate_color = COLOR;
}
void fragment() {
	vec4 col = texture(TEXTURE, UV);
	col.rgb = mix(vec3(0,0,0), col.rgb, v);
	COLOR = col;
	COLOR *= modulate_color;
}
`);

const DISPLACE = server(`shader_type canvas_item;
const float SHEAR = 0.25;
uniform vec2 offset = vec2(4.0, 0.0);
uniform sampler2D lut : filter_nearest;
varying flat int corner;
varying smooth highp vec2 local;
varying float weights[2];
vec2 shear(vec2 p) { return vec2(p.x + p.y * SHEAR, p.y); }
vec2 helper_outer(vec2 p) { return shear(p) + offset; }
float frag_only(vec2 p) { return fwidth(p.x); }
void vertex() {
	VERTEX = helper_outer(VERTEX) + vec2(1.0 / TEXTURE_PIXEL_SIZE.x, 0.0) * 0.0;
	UV = UV * 2 - 0.5;
	corner = int(VERTEX.x > 10.0) + 2 * int(VERTEX.y > 10.0) + int(UV.x) % 3;
	local = (MODEL_MATRIX * vec4(VERTEX, 0.0, 1.0)).xy + (CANVAS_MATRIX * SCREEN_MATRIX)[3].xy * 0.0;
	weights[0] = INSTANCE_CUSTOM.x;
	weights[1] = AT_LIGHT_PASS ? 1.0 : 0.0;
	POINT_SIZE = 2.0;
}
void fragment() {
	COLOR = texture(lut, vec2(float(corner) / 4.0, frag_only(local) + weights[0]));
}
`);

describe("transpileGodotItemShader vertex() (P3-VX)", () => {
  it("emits a vertex module beside the fragment module, the varying out there and in here", () => {
    const t = transpileGodotItemShader(HSV_GEAR);
    expect(t.vertexStage).toBe(true);
    expect(t.skipVertexTransform).toBe(false);
    expect(t.worldVertexCoords).toBe(false);
    expect(t.varyings).toEqual([
      {
        name: "modulate_color",
        type: "vec4",
        interpolation: null,
        fromVertex: true,
      },
    ]);
    const v = t.vertexGlsl ?? "";
    expect(v).toContain("uniform float v;");
    expect(v).toContain("out vec4 modulate_color;");
    expect(v).toContain(
      `void ${ITEM_SHADER_PRELUDE_NAMES.vertexEntry}(inout vec2 VERTEX, inout vec2 UV, inout vec4 COLOR, inout float POINT_SIZE, in mat4 MODEL_MATRIX, in mat4 CANVAS_MATRIX, in mat4 SCREEN_MATRIX) {`,
    );
    expect(v).toContain("modulate_color = COLOR;");
    expect(v).not.toContain("texture(TEXTURE");
    expect(t.glsl).toContain("in vec4 modulate_color;");
    expect(t.glsl).toContain("COLOR *= modulate_color;");
    expect(t.glsl).not.toContain("out vec4 modulate_color");
  });

  it("keeps interpolation and precision qualifiers and arrays, and emits only the helpers vertex() reaches", () => {
    const t = transpileGodotItemShader(DISPLACE);
    const v = t.vertexGlsl ?? "";
    expect(v).toContain("flat out int corner;");
    expect(v).toContain("smooth out highp vec2 local;");
    expect(v).toContain("out float weights[2];");
    expect(t.glsl).toContain("flat in int corner;");
    expect(t.glsl).toContain("smooth in highp vec2 local;");
    expect(t.glsl).toContain("in float weights[2];");
    // Transitively reached helpers and every constant, but not the fragment-only helper (fwidth
    // does not compile in a vertex shader).
    expect(v).toContain("vec2 shear(vec2 p)");
    expect(v).toContain("vec2 helper_outer(vec2 p)");
    expect(v).toContain("const float SHEAR = 0.25;");
    expect(v).not.toContain("frag_only");
    expect(t.glsl).toContain("float frag_only(vec2 p)");
    // Samplers are declared in both stages (one GL uniform).
    expect(v).toContain("uniform sampler2D lut;");
    // Built-ins as canvas.glsl has them for a non-instanced draw.
    expect(v).toContain(
      "#define TEXTURE_PIXEL_SIZE (vec2(1.0) / vec2(textureSize(TEXTURE, 0)))",
    );
    expect(v).toContain("#define AT_LIGHT_PASS false");
    expect(v).toContain(
      "#ifdef GSW_INSTANCE_CUSTOM\n#define INSTANCE_CUSTOM GSW_INSTANCE_CUSTOM\n#else\n#define INSTANCE_CUSTOM vec4(0.0)\n#endif",
    );
    // Int literals become float in float arithmetic, as in fragment(), and stay int beside an
    // int constructor call.
    expect(v).toContain("UV = UV * 2.0 - 0.5;");
    expect(v).toContain(
      "corner = int(VERTEX.x > 10.0) + 2 * int(VERTEX.y > 10.0) + int(UV.x) % 3;",
    );
  });

  it("needs a vertex stage for skip_vertex_transform even without vertex(), not for world_vertex_coords", () => {
    const skip = transpileGodotItemShader(
      "shader_type canvas_item;\nrender_mode skip_vertex_transform;\nvoid fragment() {}",
    );
    expect(skip.vertexStage).toBe(true);
    expect(skip.skipVertexTransform).toBe(true);
    expect(skip.vertexGlsl).toContain(
      `#define ${ITEM_SHADER_PRELUDE_NAMES.skipVertexTransform}`,
    );
    const world = transpileGodotItemShader(
      "shader_type canvas_item;\nrender_mode world_vertex_coords;\nvoid fragment() {}",
    );
    expect(world.vertexStage).toBe(false);
    expect(world.vertexGlsl).toBeNull();
    expect(world.worldVertexCoords).toBe(true);
    const worldVertex = transpileGodotItemShader(
      "shader_type canvas_item;\nrender_mode world_vertex_coords;\nvoid vertex() { VERTEX.x += 1.0; }",
    );
    expect(worldVertex.vertexGlsl).toContain(
      `#define ${ITEM_SHADER_PRELUDE_NAMES.worldVertexCoords}`,
    );
  });

  it("passes a mat2 varying from vertex() to fragment() as a GLSL mat2", () => {
    const t = transpileGodotItemShader(
      server(`shader_type canvas_item;
varying mat2 basis;
varying smooth highp mat2 kept;
void vertex() {
	basis = mat2(vec2(0, 1), vec2(1, 0));
	kept = mat2(1);
}
void fragment() {
	COLOR.rg = basis * kept[0];
}
`),
    );
    expect(t.varyings).toEqual([
      { name: "basis", type: "mat2", interpolation: null, fromVertex: true },
      { name: "kept", type: "mat2", interpolation: "smooth", fromVertex: true },
    ]);
    expect(t.vertexGlsl).toContain("out mat2 basis;");
    expect(t.vertexGlsl).toContain("smooth out highp mat2 kept;");
    expect(t.vertexGlsl).toContain(
      "basis = mat2(vec2(0.0, 1.0), vec2(1.0, 0.0));",
    );
    expect(t.glsl).toContain("in mat2 basis;");
    expect(t.glsl).toContain("smooth in highp mat2 kept;");
    expect(t.glsl).toContain("COLOR.rg = basis * kept[0];");
  });

  it("admits a shader without fragment() and keeps a plain one on the plain vertex stage", () => {
    const t = transpileGodotItemShader(
      "shader_type canvas_item;\nvoid vertex() { UV *= 0.5; }",
    );
    expect(t.vertexStage).toBe(true);
    expect(t.glsl).toContain(
      `void ${ITEM_SHADER_PRELUDE_NAMES.entry}(inout vec4 COLOR, in vec2 UV) {\n\n}`,
    );
    const plain = transpileGodotItemShader(TINT);
    expect(plain.vertexStage).toBe(false);
    expect(plain.vertexGlsl).toBeNull();
    expect(plain.varyings).toEqual([]);
  });

  it("renames a varying that would collide with the renderer's own stage names", () => {
    const t = transpileGodotItemShader(
      "shader_type canvas_item;\nvarying vec4 v_color;\nvoid vertex() { v_color = COLOR; }\nvoid fragment() { COLOR = v_color; }",
    );
    expect(t.varyings[0].name).toBe("gsw_vary_v_color");
    expect(t.vertexGlsl).toContain("out vec4 gsw_vary_v_color;");
    expect(t.vertexGlsl).toContain("gsw_vary_v_color = COLOR;");
    expect(t.glsl).toContain("COLOR = gsw_vary_v_color;");
  });

  it("declares a varying vertex() never writes as a fragment global", () => {
    const t = transpileGodotItemShader(
      "shader_type canvas_item;\nvarying vec4 tint;\nvoid fragment() { tint = vec4(0.5); COLOR *= tint; }",
    );
    expect(t.vertexStage).toBe(false);
    expect(t.varyings[0].fromVertex).toBe(false);
    expect(t.glsl).toMatch(/^vec4 tint;$/m);
  });

  it("admits TIME in either stage as a renderer-set uniform (P3-TM)", () => {
    const frag = transpileGodotItemShader(
      "shader_type canvas_item;\nvoid fragment() { COLOR.rgb *= 0.5 + 0.5 * sin(TIME * 2.0); }",
    );
    expect(frag.time).toBe(true);
    expect(frag.glsl).toContain("uniform float TIME;");
    expect(frag.vertexGlsl).toBeNull();
    const helper = transpileGodotItemShader(
      "shader_type canvas_item;\nfloat h() { return TIME; }\nvoid vertex() { VERTEX.x += h(); }\nvoid fragment() { COLOR.a = 1.0; }",
    );
    expect(helper.time).toBe(true);
    expect(helper.vertexGlsl).toContain("uniform float TIME;");
    // The fragment module carries every helper, so it declares TIME too.
    expect(helper.glsl).toContain("uniform float TIME;");
    const plain = transpileGodotItemShader(
      "shader_type canvas_item;\nvoid fragment() { COLOR.a = 1.0; }",
    );
    expect(plain.time).toBe(false);
    expect(plain.glsl).not.toContain("TIME");
  });

  it("names GLES3's unset-sampler default per hint (P3-TM)", () => {
    const t = transpileGodotItemShader(
      [
        "shader_type canvas_item;",
        "uniform sampler2D w;",
        "uniform sampler2D w2 : hint_default_white, filter_nearest;",
        "uniform sampler2D b : hint_default_black;",
        "uniform sampler2D t : hint_default_transparent, repeat_enable;",
        "uniform sampler2D n : hint_normal;",
        "uniform sampler2D rn : hint_roughness_normal;",
        "uniform sampler2D a : hint_anisotropy;",
        "void fragment() { COLOR = texture(w, UV) * texture(w2, UV) + texture(b, UV) + texture(t, UV) + texture(n, UV) + texture(rn, UV) + texture(a, UV); }",
      ].join("\n"),
    );
    expect(t.samplers.map((s) => [s.name, s.default])).toEqual([
      ["w", "white"],
      ["w2", "white"],
      ["b", "black"],
      ["t", "transparent"],
      ["n", "normal"],
      ["rn", "normal"],
      ["a", "anisotropy"],
    ]);
  });

  it("opts into logical texel sizes in both stages without changing default output", () => {
    const code = `shader_type canvas_item;
void vertex() { VERTEX += TEXTURE_PIXEL_SIZE; }
void fragment() { COLOR = texture(TEXTURE, UV + TEXTURE_PIXEL_SIZE); }`;
    const original = transpileGodotItemShader(code);
    expect(
      transpileGodotItemShader(code, { texturePixelSizeUniform: false }),
    ).toEqual(original);
    for (const stage of [original.glsl, original.vertexGlsl]) {
      expect(stage).toContain(
        "#define TEXTURE_PIXEL_SIZE (vec2(1.0) / vec2(textureSize(TEXTURE, 0)))",
      );
      expect(stage).not.toContain("GSW_TEXTURE_PIXEL_SIZE");
    }
    const logical = transpileGodotItemShader(code, {
      texturePixelSizeUniform: true,
    });
    for (const stage of [logical.glsl, logical.vertexGlsl]) {
      expect(stage).toContain("uniform vec2 GSW_TEXTURE_PIXEL_SIZE;");
      expect(stage).toContain(
        "#define TEXTURE_PIXEL_SIZE GSW_TEXTURE_PIXEL_SIZE",
      );
      expect(stage).not.toContain("textureSize(TEXTURE");
    }
    expect(logical.uniforms).toEqual(original.uniforms);
  });

  it("admits TEXTURE_PIXEL_SIZE and AT_LIGHT_PASS in fragment()", () => {
    const t = transpileGodotItemShader(
      "shader_type canvas_item;\nvoid fragment() { if (!AT_LIGHT_PASS) COLOR = texture(TEXTURE, UV + TEXTURE_PIXEL_SIZE); }",
    );
    expect(t.glsl).toContain("#define TEXTURE_PIXEL_SIZE");
    expect(t.glsl).toContain("#define AT_LIGHT_PASS false");
  });

  it("maps vertex() INSTANCE_ID to gl_InstanceID", () => {
    const t = transpileGodotItemShader(
      "shader_type canvas_item;\nvoid vertex() { COLOR.g = float(INSTANCE_ID * 2 + INSTANCE_ID); }",
    );
    expect(t.vertexGlsl).toContain("#define INSTANCE_ID gl_InstanceID");
    expect(t.glsl).not.toContain("gl_InstanceID");
  });

  it("refuses what vertex() cannot execute exactly, naming it", () => {
    const refused: [string, RegExp][] = [
      ["void vertex() { VERTEX.x += float(VERTEX_ID); }", /VERTEX_ID/],
      ["void fragment() { COLOR.r = float(INSTANCE_ID); }", /INSTANCE_ID/],
      ["void vertex() { COLOR = CUSTOM0; }", /CUSTOM0/],
      ["void vertex() { COLOR = texture(TEXTURE, UV); }", /TEXTURE/],
      [
        "uniform sampler2D s : hint_screen_texture;\nvoid vertex() { COLOR = textureLod(s, UV, 0.0); }\nvoid fragment() { COLOR = texture(s, SCREEN_UV); }",
        /screen texture "s"/,
      ],
      [
        "varying flat mat2 m;\nvoid vertex() { m = mat2(1.0); }",
        /type flat mat2/,
      ],
      [
        "varying mat2 m[2];\nvoid vertex() { m[0] = mat2(1.0); }",
        /type mat2\[\]/,
      ],
      ["varying mat3 m;\nvoid vertex() { m = mat3(1.0); }", /type mat3/],
      ["varying mat4 m;\nvoid vertex() { m = mat4(1.0); }", /type mat4/],
      ["varying vec2 a, b;\nvoid vertex() { a = UV; }", /one name/],
      [
        "varying uvec2 u;\nvoid vertex() { u = uvec2(1); }",
        /unsigned and boolean-vector/,
      ],
      ...[
        "SHADOW_VERTEX",
        "LIGHT_VERTEX",
        "SPECULAR_SHININESS",
        "NORMAL_TEXTURE",
        "SPECULAR_SHININESS_TEXTURE",
      ].map((name): [string, RegExp] => [
        `void vertex() { VERTEX += ${name}.xy; }`,
        new RegExp(`${name} is not a vertex\\(\\) built-in`),
      ]),
    ];
    for (const [body, why] of refused) {
      const src = `shader_type canvas_item;\n${body}`;
      expect(() => transpileGodotItemShader(src)).toThrow(
        UnsupportedShaderError,
      );
      expect(() => transpileGodotItemShader(src)).toThrow(why);
    }
  });
});

const lit = (body: string, top = "") =>
  server(`shader_type canvas_item;\n${top}\nvoid fragment() {\n\t${body}\n}\n`);

describe("transpileGodotItemShader lighting outputs", () => {
  const written = (body: string, top = "") =>
    transpileGodotItemShader(lit(body, top)).lightingOutputs;

  it("declares the written ones as locals and lists them in a fixed order", () => {
    const t = transpileGodotItemShader(
      lit(`SHADOW_VERTEX = vec2(1.0);
	LIGHT_VERTEX.z = 4.0;
	NORMAL_MAP_DEPTH = 0.5;
	NORMAL_MAP = texture(TEXTURE, UV).rgb;
	NORMAL = vec3(0.0, 0.0, 1.0);
	COLOR.a = 0.5;`),
    );
    expect(t.lightingOutputs).toEqual([
      "NORMAL",
      "NORMAL_MAP",
      "NORMAL_MAP_DEPTH",
      "LIGHT_VERTEX",
      "SHADOW_VERTEX",
    ]);
    for (const local of [
      "vec3 NORMAL = ",
      "vec3 NORMAL_MAP = vec3(0.0, 0.0, 1.0);",
      "float NORMAL_MAP_DEPTH = 1.0;",
      "vec3 LIGHT_VERTEX = ",
      "vec2 SHADOW_VERTEX = ",
    ])
      expect(t.glsl).toContain(`  ${local}`);
    expect(t.glsl).not.toContain("SPECULAR_SHININESS");
    expect(written("COLOR.a = 0.5;")).toEqual([]);
    expect(transpileGodotItemShader(lit("COLOR.a = 0.5;")).glsl).not.toContain(
      "NORMAL",
    );
  });

  it("accepts values that only lighting outputs depend on", () => {
    // Partial write, then a read after it.
    expect(written("NORMAL.x = 0.5;\n\tNORMAL.y = NORMAL.x * 2.0;")).toEqual([
      "NORMAL",
    ]);
    // Read before any write, through a local.
    expect(
      written(
        "vec3 n = NORMAL, unused = vec3(1.0);\n\tNORMAL_MAP = n;\n\tCOLOR.rgb = unused;",
      ),
    ).toEqual(["NORMAL_MAP"]);
    expect(
      written("for (int i = 0; i < 2; i++) {\n\t\tNORMAL.xy *= 0.5;\n\t}"),
    ).toEqual(["NORMAL"]);
    // An early return or discard no tainted condition guards.
    expect(
      written("if (UV.x > 0.5) {\n\t\tdiscard;\n\t}\n\tNORMAL.z = 1.0;"),
    ).toEqual(["NORMAL"]);
    expect(
      written(
        "NORMAL = bent(NORMAL, 0.5);",
        "vec3 half_of(vec3 n) { return n * 0.5; }\nvec3 bent(vec3 n, float k) { return half_of(n) * k; }",
      ),
    ).toEqual(["NORMAL"]);
    expect(
      written("NORMAL_MAP = vec3(SPECULAR_SHININESS.rgb);\n\tCOLOR.a = 0.5;"),
    ).toEqual(["NORMAL_MAP"]);
    expect(
      written(
        "NORMAL_MAP = vec3(0.5);",
        "void light() { LIGHT = vec4(NORMAL, 1.0); }",
      ),
    ).toEqual(["NORMAL_MAP"]);
  });

  it("follows a helper whose parameter list nests parentheses", () => {
    const g = "float g(float n, float weights[(2)]) { return n * weights[0]; }";
    expect(written("float w[2];\n\tNORMAL.x = g(NORMAL.x, w);", g)).toEqual([
      "NORMAL",
    ]);
    const t = transpileGodotItemShader(
      server(
        `shader_type canvas_item;\n${g}\nvoid vertex() { float w[2]; VERTEX.x = g(VERTEX.x, w); }`,
      ),
    );
    expect(t.vertexGlsl).toContain("float g(");
  });

  it("accepts a normal turned by a mat2 varying", () => {
    const t = transpileGodotItemShader(
      lit(
        "NORMAL.xy = NORMAL_MATRIX * NORMAL.xy;",
        "varying mat2 NORMAL_MATRIX;\nvoid vertex() { NORMAL_MATRIX = mat2(1.0); }",
      ),
    );
    expect(t.lightingOutputs).toEqual(["NORMAL"]);
    expect(t.glsl).toContain("in mat2 NORMAL_MATRIX;");
  });

  it("refuses a value of a missing input that can affect the picture", () => {
    const refused: [string, string?, RegExp?][] = [
      [
        "COLOR.rg = NORMAL_MATRIX * NORMAL.xy;",
        "const mat2 NORMAL_MATRIX = mat2(1.0);",
        /NORMAL .*reaches COLOR/,
      ],
      ["COLOR.rgb = LIGHT_VERTEX;", "", /LIGHT_VERTEX .*reaches COLOR/],
      ["COLOR.rg = SHADOW_VERTEX;", "", /SHADOW_VERTEX .*reaches COLOR/],
      ["COLOR = SPECULAR_SHININESS;", "", /SPECULAR_SHININESS/],
      ["if (NORMAL.x < 0.0) discard;", "", /condition/],
      ["if (NORMAL.x < 0.0) {\n\t\tCOLOR.r = 1.0;\n\t}", "", /condition/],
      ["if (NORMAL.x < 0.0) return;\n\tCOLOR.r = 1.0;", "", /condition/],
      ["vec3 v = vec3(0.0);\n\tv.x = NORMAL.x;\n\tCOLOR.rgb = v;", "", /COLOR/],
      ["COLOR.rgb = v;\n\tvec3 v = w;\n\tvec3 w = NORMAL;", "", /COLOR/],
      ["float a[2];\n\ta[1] = NORMAL.x;\n\tCOLOR.r = a[0];", "", /COLOR/],
      [
        "float a[2];\n\ta[int(NORMAL.x)] = 1.0;\n\tCOLOR.r = a[0];",
        "",
        /COLOR/,
      ],
      ["vec3 v = vec3(0.0);\n\tv += NORMAL;\n\tCOLOR.rgb = v;", "", /COLOR/],
      ["for (float f = NORMAL.x; f < 1.0; f += 0.5) {}", "", /condition/],
      ["while (LIGHT_VERTEX.x > 1.0) {}", "", /condition/],
      ["switch (int(NORMAL.x)) { default: COLOR.r = 1.0; }", "", /condition/],
      ["NORMAL.z = NORMAL.x > 0.0 ? 1.0 : 0.0;", "", /\?:/],
      [
        "bool b = NORMAL.x > 0.0 && cut();",
        "bool cut() { discard; return true; }",
        /&& or \|\|/,
      ],
      ["NORMAL.x++;", "", /cannot be followed/],
      [
        "float v = 0.0;\n\tfloat u = (v = NORMAL.x) * 0.0;\n\tCOLOR.r = v;",
        "",
        /cannot be followed/,
      ],
      [
        "float v;\n\tfloat u = modf(NORMAL.x, v);\n\tCOLOR.r = v;",
        "",
        /out argument/,
      ],
      [
        "vec3 v;\n\tcopy(NORMAL, v);\n\tCOLOR.rgb = v;",
        "void copy(vec3 a, out vec3 b) { b = a; }",
        /cannot be followed/,
      ],
      [
        "float v;\n\tNORMAL.x = copy(NORMAL.x, v);\n\tCOLOR.r = v;",
        "float copy(float a, out float b) { b = a; return a; }",
        /helper "copy"/,
      ],
      [
        "COLOR.r = pick(NORMAL);",
        "float pick(vec3 n) { return n.x; }",
        /helper "pick"/,
      ],
      [
        "NORMAL.x = cut(NORMAL);",
        "float cut(vec3 n) { if (n.x < 0.0) discard; return 1.0; }",
        /helper "cut"/,
      ],
      [
        "NORMAL.x = timed(NORMAL);",
        "float timed(vec3 n) { return n.x * TIME; }",
        /helper "timed"/,
      ],
      ["", "vec3 peek() { return NORMAL; }", /outside fragment/],
      [
        "kept = NORMAL;\n\tCOLOR = shown();",
        "varying vec3 kept;\nvec4 shown() { return vec4(kept, 1.0); }",
        /varying "kept"/,
      ],
      ["COLOR = texture(NORMAL_TEXTURE, UV);", "", /NORMAL_TEXTURE/],
      [
        "NORMAL = texture(SPECULAR_SHININESS_TEXTURE, UV).rgb;",
        "",
        /SPECULAR_SHININESS_TEXTURE/,
      ],
      // An array bound is an expression, so a parameter list may nest parentheses.
      [
        "float w[2];\n\tfloat v;\n\tNORMAL.x = transfer(NORMAL.x, v, w);\n\tCOLOR.r = v;",
        "float transfer(float n, out float c, float weights[(2)]) { c = n * weights[0]; return n; }",
        /helper "transfer"/,
      ],
      [
        "float w[2];\n\tNORMAL.x = cut(NORMAL.x, w);",
        "float cut(float n, float weights[(2)]) { if (n < 0.1) discard; return weights[0]; }",
        /helper "cut"/,
      ],
      [
        "float w[2];\n\tNORMAL.x = o(NORMAL.x, w);",
        "varying float kept;\nfloat g(float n, float weights[int((2))]) { kept = n; return weights[0]; }\nfloat o(float n, float w[2]) { return g(n, w); }",
        /helper "g"/,
      ],
      // A top-level block that is no function cannot be looked into.
      ["NORMAL.x = 0.5;", "block { float k; }", /top-level .*block/],
    ];
    for (const [body, top, why] of refused) {
      const src = lit(body, top);
      expect(() => transpileGodotItemShader(src), src).toThrow(
        UnsupportedShaderError,
      );
      expect(() => transpileGodotItemShader(src), src).toThrow(why);
    }
  });
});

describe("global uniforms", () => {
  // Every declared type of the canvas2d stream's `globals` table, and an expression that reads it.
  const TYPES: [string, number, boolean, string][] = [
    ["bool", 1, true, "float(g)"],
    ["bvec2", 2, true, "float(g.y)"],
    ["bvec3", 3, true, "float(g.z)"],
    ["bvec4", 4, true, "float(g.w)"],
    ["int", 1, true, "float(g * 2)"],
    ["ivec2", 2, true, "float(g.y)"],
    ["ivec3", 3, true, "float(g.z)"],
    ["ivec4", 4, true, "float(g.w)"],
    ["uint", 1, true, "float(g)"],
    ["uvec2", 2, true, "float(g.y)"],
    ["uvec3", 3, true, "float(g.z)"],
    ["uvec4", 4, true, "float(g.w)"],
    ["float", 1, false, "g"],
    ["vec2", 2, false, "g.y"],
    ["vec3", 3, false, "g.z"],
    ["vec4", 4, false, "g.w"],
    ["mat2", 4, false, "g[1].y"],
    ["mat3", 9, false, "g[2].x"],
    ["mat4", 16, false, "g[3].x"],
  ];

  it.each(
    TYPES,
  )("declares a global %s and marks it", (type, components, integer, read) => {
    const t = transpileGodotItemShader(
      `shader_type canvas_item;\nglobal uniform ${type} g;\nvoid fragment() { COLOR.r = ${read}; }`,
    );
    expect(t.glsl).toContain(`uniform ${type} g;`);
    expect(t.uniforms).toEqual([
      {
        name: "g",
        type,
        instance: false,
        global: true,
        components,
        integer,
        unset: new Array<number>(components).fill(0),
      },
    ]);
  });

  it("keeps a global's unsigned and boolean-vector types usable in the code", () => {
    const t = transpileGodotItemShader(`shader_type canvas_item;
global uniform uint mode;
global uniform bvec2 on;
void fragment() {
  uint m = mode;
  bvec2 b = on;
  COLOR.r = float(m) * 0.5 + float(b.x);
}`);
    expect(t.glsl).toContain("uint m = mode;");
    expect(t.glsl).toContain("bvec2 b = on;");
    expect(t.glsl).toContain("float(m) * 0.5");
  });

  it("marks a global sampler and keeps its hints, in both stages", () => {
    const t = transpileGodotItemShader(`shader_type canvas_item;
global uniform sampler2D noise : filter_nearest, repeat_enable, hint_default_black;
uniform sampler2D own;
void vertex() { VERTEX += texture(noise, UV).rg; }
void fragment() { COLOR = texture(noise, UV) + texture(own, UV); }`);
    expect(t.samplers).toEqual([
      {
        name: "noise",
        filter: "nearest",
        repeat: true,
        default: "black",
        global: true,
      },
      { name: "own", filter: null, repeat: null, default: "white" },
    ]);
    expect(t.glsl).toContain("uniform sampler2D noise;");
    expect(t.vertexGlsl).toContain("uniform sampler2D noise;");
  });

  const item = (top: string, body: string) =>
    transpileGodotItemShader(
      `shader_type canvas_item;\n${top}\nvoid fragment() {\n\t${body}\n}`,
    );

  it("declares a global with a renderer prefix under a name the executor sets", () => {
    const t = item(
      `global uniform float u_gain;
global uniform int gsw_count;
global uniform float a_lift;
global uniform float v_fade;
global uniform sampler2D gsw_image : filter_nearest;
void vertex() { VERTEX.y += a_lift; }`,
      "COLOR = texture(gsw_image, UV) * u_gain * v_fade + float(gsw_count % 2);",
    );
    expect(t.uniforms.map((u) => [u.name, u.glslName])).toEqual([
      ["u_gain", "GSW_GLOBAL_u_gain"],
      ["gsw_count", "GSW_GLOBAL_gsw_count"],
      ["a_lift", "GSW_GLOBAL_a_lift"],
      ["v_fade", "GSW_GLOBAL_v_fade"],
    ]);
    expect(t.samplers).toMatchObject([
      { name: "gsw_image", glslName: "GSW_GLOBAL_gsw_image", global: true },
    ]);
    for (const glsl of [t.glsl, t.vertexGlsl]) {
      expect(glsl).toContain("uniform float GSW_GLOBAL_u_gain;");
      expect(glsl).toContain("uniform sampler2D GSW_GLOBAL_gsw_image;");
      expect(glsl).not.toMatch(/(?<!\w)(u_gain|gsw_image|gsw_count)(?!\w)/);
    }
    expect(t.glsl).toContain(
      "texture(GSW_GLOBAL_gsw_image, UV) * GSW_GLOBAL_u_gain",
    );
    // An int global stays an int context under its new name.
    expect(t.glsl).toContain("GSW_GLOBAL_gsw_count % 2)");
    expect(t.vertexGlsl).toContain("VERTEX.y += GSW_GLOBAL_a_lift;");
  });

  it("declares material and instance uniforms the executor would skip under another name", () => {
    const t = item(
      `uniform vec4 u_tint : source_color = vec4(0.5, 0.25, 1.0, 1.0);
uniform int gsw_count = 3;
uniform float u_steps[2];
instance uniform float a_lift = 0.5;
uniform sampler2D gsw_image : filter_nearest, hint_default_black;
uniform sampler2D u_screen : hint_screen_texture;
uniform float plain = 1.0;
void vertex() { VERTEX.y += a_lift; }`,
      "COLOR = texture(gsw_image, UV) * u_tint * u_steps[1] * plain + texture(u_screen, SCREEN_UV) * float(gsw_count % 2);",
    );
    expect(t.uniforms.map((u) => [u.name, u.glslName, u.instance])).toEqual([
      ["u_tint", "GSW_UNIFORM_u_tint", false],
      ["gsw_count", "GSW_UNIFORM_gsw_count", false],
      ["u_steps", "GSW_UNIFORM_u_steps", false],
      ["a_lift", "GSW_UNIFORM_a_lift", true],
      ["plain", undefined, false],
    ]);
    expect(t.uniforms[1].unset).toEqual([3]);
    expect(t.samplers).toMatchObject([
      { name: "gsw_image", glslName: "GSW_UNIFORM_gsw_image" },
    ]);
    expect(t.screenTexture?.names).toEqual(["u_screen"]);
    expect(t.glsl).toContain("uniform float GSW_UNIFORM_u_steps[2];");
    expect(t.glsl).toContain(
      "texture(GSW_UNIFORM_gsw_image, UV) * GSW_UNIFORM_u_tint * GSW_UNIFORM_u_steps[1] * plain",
    );
    // An int uniform stays an int context under its new name.
    expect(t.glsl).toContain("GSW_UNIFORM_gsw_count % 2)");
    expect(t.vertexGlsl).toContain("VERTEX.y += GSW_UNIFORM_a_lift;");
    for (const glsl of [t.glsl, t.vertexGlsl])
      expect(glsl).not.toMatch(/(?<!\w)(u_tint|u_steps|a_lift|gsw_\w+)(?!\w)/);
  });

  it("names a refused uniform as the shader does", () => {
    expect(() =>
      item("uniform mat4 u_basis;", "COLOR.r = u_basis[0][0];"),
    ).toThrow('uniform "u_basis": matrix uniforms are not supported');
  });

  it("renames a global past a name the shader already uses", () => {
    const t = item(
      "global uniform float u_gain;\nuniform float GSW_GLOBAL_u_gain;",
      "COLOR.r = u_gain + GSW_GLOBAL_u_gain;",
    );
    expect(t.uniforms.map((u) => u.glslName)).toEqual([
      "GSW_GLOBAL1_u_gain",
      undefined,
    ]);
    expect(t.glsl).toContain("GSW_GLOBAL1_u_gain + GSW_GLOBAL_u_gain");
  });

  it.each([
    ["an unused float", "global uniform float unused;", ""],
    ["an unused sampler", "global uniform sampler2D unused;", ""],
    [
      "a float only light() reads",
      "global uniform float unused;\nvoid light() { LIGHT.r = unused; }",
      "",
    ],
    [
      "a name read only as a member",
      "global uniform float x;",
      "vec2 p = UV;\n\tCOLOR.r = p.x;",
    ],
  ])("leaves out %s", (_case, top, body) => {
    const t = item(top, `${body}\n\tCOLOR = vec4(1.0);`);
    expect(t.uniforms).toEqual([]);
    expect(t.samplers).toEqual([]);
    expect(t.glsl).not.toContain("uniform float");
    expect(t.glsl).not.toContain("uniform sampler2D");
  });

  it("keeps a global that only a helper or only vertex() reads", () => {
    const t = item(
      `global uniform float in_helper;
global uniform float in_vertex;
global uniform sampler2D map_in_vertex;
float level() { return in_helper; }
void vertex() { VERTEX.x += in_vertex + texture(map_in_vertex, UV).r; }`,
      "COLOR.r = level();",
    );
    expect(t.uniforms.map((u) => u.name)).toEqual(["in_helper", "in_vertex"]);
    expect(t.samplers.map((s) => s.name)).toEqual(["map_in_vertex"]);
  });

  it("accepts a precision on a global, and on no other uniform", () => {
    const t = item(
      "global uniform highp float gain;\nglobal uniform lowp sampler2D mask;",
      "COLOR = texture(mask, UV) * gain;",
    );
    expect(t.uniforms).toMatchObject([
      { name: "gain", type: "float", global: true },
    ]);
    expect(t.samplers).toMatchObject([{ name: "mask", global: true }]);
    expect(t.glsl).toContain("uniform float gain;");
    for (const decl of [
      "uniform highp float gain;",
      "instance uniform mediump float gain;",
      "uniform lowp sampler2D gain;",
    ])
      expect(() => item(decl, "COLOR = vec4(1.0);")).toThrow(
        /unsupported uniform type "(lowp|mediump|highp)"/,
      );
  });

  it.each([
    "<<",
    ">>",
    "&",
    "|",
    "^",
  ])("keeps the int literals beside %s where a shader declares a global", (op) => {
    const t = item(
      "global uniform int flag;",
      `int acc = flag;
\tacc ${op}= 3;
\tCOLOR.r = float(flag ${op} 1) + float(1 ${op} flag) + float((flag + flag) ${op} 2);`,
    );
    expect(t.glsl).toContain(`acc ${op}= 3;`);
    expect(t.glsl).toContain(`flag ${op} 1)`);
    expect(t.glsl).toContain(`float(1 ${op} flag)`);
    expect(t.glsl).toContain(`) ${op} 2)`);
  });

  it("keeps a bit operand without a global too, and logical ones as they were", () => {
    const plain = item("uniform int flag;", "COLOR.r = float(flag >> 1);");
    expect(plain.glsl).toContain("flag >> 1)");
    const logical = item(
      "global uniform bool on;",
      "if (on && 1 > COLOR.r || COLOR.g < 1) COLOR.b = 1;",
    );
    expect(logical.glsl).toContain("on && 1.0 > COLOR.r || COLOR.g < 1.0");
    expect(logical.glsl).toContain("COLOR.b = 1.0;");
  });

  it("leaves material and instance uniforms of the global-only types refused", () => {
    for (const [decl, why] of [
      ["uniform mat4 m;", /matrix uniforms/],
      ["uniform bvec2 m;", /type bvec2/],
      ["instance uniform mat2 m;", /matrix uniforms/],
      ["uniform uint m;", /unsupported uniform type "uint"/],
      ["global uniform float m[2];", /arrays are not supported/],
      ["instance uniform sampler2D m;", /instance sampler/],
    ] as const) {
      expect(() =>
        transpileGodotItemShader(
          `shader_type canvas_item;\n${decl}\nvoid fragment() {}`,
        ),
      ).toThrow(why);
    }
  });
});

describe("shared parser additions", () => {
  it("the fullscreen emitter refuses instance and global uniforms instead of emitting junk", () => {
    expect(() => transpileGodotShader(INST)).toThrow(/instance uniform/);
    expect(() =>
      transpileGodotShader(
        "shader_type canvas_item;\nglobal uniform vec4 g;\nvoid fragment() { COLOR = g; }",
      ),
    ).toThrow(/global uniform/);
  });

  it("the fullscreen emitter's output for an existing shader is unchanged by the hint parse", () => {
    const t = transpileGodotShader(PAL);
    expect(t.samplers).toEqual([{ name: "pal", repeat: false }]);
    expect(t.fragmentGlsl).toContain("uniform sampler2D pal;");
  });

  it("reports a uniform named input under that name", () => {
    for (const [decl, list] of [
      ["global uniform float input;", "uniforms"],
      ["global uniform highp vec2 input;", "uniforms"],
      ["global uniform sampler2D input : filter_nearest;", "samplers"],
    ] as const) {
      const shader = canvas(decl, "COLOR.a = input.x;");
      expect(shader[list]).toEqual([
        expect.objectContaining({ name: "input", glslName: "inputValue" }),
      ]);
    }
    const shader = canvas(
      "uniform float input;\nglobal uniform float input_scale;",
      "COLOR.a = input * input_scale;",
    );
    expect(shader.uniforms.map((u) => [u.name, u.glslName])).toEqual([
      ["input", "inputValue"],
      ["input_scale", undefined],
    ]);
    expect(shader.glsl).toContain("uniform float inputValue;");
    expect(shader.glsl).toContain("COLOR.a = inputValue * input_scale;");
  });

  describe("SPECULAR_SHININESS with canvas textures' maps", () => {
    const code = (body: string) =>
      `shader_type canvas_item;\nvoid fragment() {\n\t${body}\n}`;
    const withMaps = (body: string) =>
      transpileGodotItemShader(code(body), { canvasMaps: true });

    it("is an ordinary input, sampled at the starting UV before the code", () => {
      const t = withMaps("UV += vec2(0.5);\n\tCOLOR = SPECULAR_SHININESS;");
      expect(t.specularShininess).toBe(true);
      expect(t.glsl).toContain("uniform sampler2D GSW_SPECULAR_MAP;");
      expect(t.glsl).toContain("uniform vec4 GSW_SPECULAR_SHININESS;");
      const at = t.glsl.indexOf(
        "vec4 SPECULAR_SHININESS = texture(GSW_SPECULAR_MAP, UV) * GSW_SPECULAR_SHININESS;",
      );
      expect(at).toBeGreaterThan(0);
      expect(t.glsl.indexOf("UV += vec2(0.5);")).toBeGreaterThan(at);
      // The renderer's own inputs are not the shader's parameters.
      expect(t.samplers).toEqual([]);
      expect(t.uniforms).toEqual([]);
    });

    it("keeps its refusal without the maps", () => {
      expect(() =>
        transpileGodotItemShader(code("COLOR = SPECULAR_SHININESS;")),
      ).toThrow(/SPECULAR_SHININESS can affect the picture/);
    });

    it("leaves the other lighting names tainted", () => {
      expect(() => withMaps("COLOR.rgb = NORMAL;")).toThrow(/NORMAL/);
      expect(() =>
        withMaps("COLOR = SPECULAR_SHININESS;\n\tCOLOR.rg = SHADOW_VERTEX;"),
      ).toThrow(/SHADOW_VERTEX/);
      expect(() => withMaps("COLOR = SPECULAR_SHININESS_TEXTURE;")).toThrow(
        /SPECULAR_SHININESS_TEXTURE/,
      );
    });

    it("changes nothing in a shader that does not read it", () => {
      const body = "NORMAL = vec3(0.0);\n\tCOLOR.a = 0.5;";
      expect(withMaps(body)).toEqual(transpileGodotItemShader(code(body)));
    });
  });
});

const canvas = (declarations: string, fragment = "", extra = "") =>
  transpileGodotItemShader(
    `shader_type canvas_item;\n${declarations}\nvoid fragment() { ${fragment} }\n${extra}`,
  );

describe("uniform array bounds", () => {
  it.each([
    ["", "2U", 2],
    ["", "3/2", 1],
    ["", "0x3", 3],
    ["", "010", 10],
    ["", "(1 << 2) - 1", 3],
    ["const int n = 2;", "n * n", 4],
    ["const highp int a = 2, b = a * 3;", "b", 6],
  ])("computes %s [%s] as an integer constant", (constants, bound, length) => {
    const shader = canvas(
      `${constants}\nuniform float w[${bound}];`,
      "COLOR.a = w[0];",
    );
    expect(shader.uniforms[0]).toMatchObject({
      name: "w",
      arrayLength: length,
    });
    expect(shader.glsl).toContain(`uniform float w[${length}];`);
  });

  it("computes a bound from const uint (the item translator refuses uint code itself)", () => {
    const parsed = parseShader(
      "shader_type canvas_item; const uint n = 3u; uniform float w[n + 1u]; void fragment() {}",
    );
    expect(parsed.uniforms[0].arrayLength).toBe(4);
  });

  it.each([
    "",
    "instance ",
  ])("reads a bound after the type of a %suniform as one after the name", (qualifier) => {
    const translate = (declaration: string) =>
      canvas(
        `const int n = 2;\n${qualifier}uniform ${declaration};`,
        "COLOR.rgb = tint[1];",
      );
    const after = translate("vec3 tint[n] : source_color");
    expect(translate("vec3[n] tint : source_color")).toEqual(after);
    expect(translate("vec3[2]tint:source_color")).toEqual(after);
    expect(after.uniforms[0]).toMatchObject({
      name: "tint",
      arrayLength: 2,
      instance: qualifier === "instance ",
    });
  });

  it("refuses a global array in both spellings instead of dropping it", () => {
    for (const declaration of ["float rates[2]", "float[2] rates"])
      expect(() =>
        canvas(`global uniform ${declaration};`, "COLOR.a = rates[0];"),
      ).toThrow('global uniform "rates": arrays are not supported');
  });

  it("shows either spelling to the renaming and integer passes", () => {
    const translate = (declaration: string) =>
      canvas(`uniform ${declaration};`, "COLOR.a = float(gsw_k[1] % 2);");
    const shader = translate("int[2] gsw_k");
    expect(shader).toEqual(translate("int gsw_k[2]"));
    expect(shader.uniforms[0]).toMatchObject({
      name: "gsw_k",
      glslName: "GSW_UNIFORM_gsw_k",
      arrayLength: 2,
    });
  });

  it.each([
    ["uniform float w[m];", 'uniform "w": array bound'],
    ["uniform float w[];", 'uniform "w": array bound'],
    ["uniform float w[int(2.0)];", 'uniform "w": array bound'],
    ["uniform float w[1 - 1];", 'uniform "w": array bound'],
    ["uniform float w[1 - 2];", 'uniform "w": array bound'],
    ["uniform float[m] w;", 'uniform "w": array bound'],
    ["global uniform float w[1 / 0];", 'uniform "w": array bound'],
    ["uniform sampler2D sky[2];", 'sampler "sky": sampler arrays'],
    ["uniform sampler2D[2] sky;", 'sampler "sky": sampler arrays'],
    ["uniform samplerCube[2] sky;", 'sampler "sky": sampler arrays'],
    ["uniform float a, b;", 'uniform declaration "uniform float a, b;"'],
    ["uniform float[2] a[2];", "uniform declaration"],
    ["uniform vec4;", 'uniform declaration "uniform vec4;"'],
  ])("refuses %s, also when nothing reads it", (declaration, message) => {
    expect(() => canvas(declaration)).toThrow(UnsupportedShaderError);
    expect(() => canvas(declaration)).toThrow(message);
  });

  it("makes an unset source_color array all zeros, a single vec4 opaque black", () => {
    const [many, one] = canvas(
      `uniform vec4[2] many : source_color;
      uniform vec4 one : source_color;`,
      "COLOR = many[1] + one;",
    ).uniforms;
    expect(many.unset).toEqual([0, 0, 0, 0, 0, 0, 0, 0]);
    expect(one.unset).toEqual([0, 0, 0, 1]);
  });

  it("evaluates no code from text", () => {
    const original = globalThis.Function;
    let shader: ReturnType<typeof canvas> | undefined;
    globalThis.Function = (() => {
      throw new EvalError("code from text");
    }) as unknown as FunctionConstructor;
    try {
      shader = canvas(
        "const int n = 2;\nuniform float w[n + 1];",
        "COLOR.a = w[2];",
      );
    } finally {
      globalThis.Function = original;
    }
    expect(shader?.uniforms[0].arrayLength).toBe(3);
  });

  it.each([
    "uniform_scale",
    "varying_scale",
    "render_mode_x",
    "my_uniform",
  ])("keeps a helper named %s", (name) => {
    const shader = canvas(
      `float ${name}(float s) { return s; }`,
      `COLOR.a = ${name}(1.0);`,
    );
    expect(shader.glsl).toContain(`float ${name}(float s)`);
    expect(shader.glsl).toContain(`COLOR.a = ${name}(1.0);`);
  });
});

describe("names GLSL does not take", () => {
  it("renames a uniform and reports its Godot name", () => {
    const shader = canvas(
      "uniform float sample = 0.5;\nuniform sampler2D filter;",
      "COLOR = texture(filter, UV) * sample;",
    );
    expect(shader.uniforms[0]).toMatchObject({
      name: "sample",
      glslName: "gd_sample",
      unset: [0.5],
    });
    expect(shader.samplers[0]).toMatchObject({
      name: "filter",
      glslName: "gd_filter",
    });
    expect(shader.glsl).toContain("uniform float gd_sample;");
    expect(shader.glsl).toContain("uniform sampler2D gd_filter;");
    expect(shader.glsl).toContain(
      "COLOR = texture(gd_filter, UV) * gd_sample;",
    );
  });

  it("renames locals, parameters and functions", () => {
    const shader = canvas(
      "vec4 sample(in float output, const vec2 filter) { float a = 1.0, mat2x2 = output; return vec4(a * mat2x2 * filter.x); }",
      "float sampler2DShadow = 0.5; COLOR = sample(sampler2DShadow, UV);",
    );
    expect(shader.glsl).toContain(
      "vec4 gd_sample(in float gd_output, const vec2 gd_filter) { float a = 1.0, gd_mat2x2 = gd_output; return vec4(a * gd_mat2x2 * gd_filter.x); }",
    );
    expect(shader.glsl).toContain(
      "float gd_sampler2DShadow = 0.5; COLOR = gd_sample(gd_sampler2DShadow, UV);",
    );
  });

  it("renames struct names and fields", () => {
    const shader = canvas(
      "struct common { float sample; };",
      "common active = common(0.5); COLOR.a = active.sample;",
    );
    expect(shader.glsl).toContain("struct gd_common { float gd_sample; };");
    expect(shader.glsl).toContain(
      "gd_common gd_active = gd_common(0.5); COLOR.a = gd_active.gd_sample;",
    );
  });

  it("renames a varying in both stages", () => {
    const shader = canvas(
      "varying vec2 sample;",
      "COLOR.rg = sample;",
      "void vertex() { sample = UV; }",
    );
    expect(shader.varyings).toEqual([
      expect.objectContaining({ name: "gd_sample", fromVertex: true }),
    ]);
    expect(shader.vertexGlsl).toContain("out vec2 gd_sample;");
    expect(shader.vertexGlsl).toContain("gd_sample = UV;");
    expect(shader.glsl).toContain("in vec2 gd_sample;");
    expect(shader.glsl).toContain("COLOR.rg = gd_sample;");
  });

  it("renames in light() and in a helper that both stages call", () => {
    const shader = transpileGodotItemShader(
      "shader_type canvas_item;\nfloat g(float sample) { return sample; }\nvoid fragment() { COLOR.a = g(0.5); }\nvoid light() { float output = g(1.0); LIGHT = vec4(output); }",
      { lit: true },
    );
    expect(shader.glsl).toContain(
      "float g(float gd_sample) { return gd_sample; }",
    );
    expect(shader.glsl).toContain("float gd_output = g(1.0);");
    expect(shader.glsl).toContain("LIGHT = vec4(gd_output);");
  });

  it("takes a new name that the source does not have", () => {
    const shader = canvas(
      "uniform float sample;\nuniform float gd_sample;\nuniform float c__d;\nuniform float c_d;\nuniform float gl_x;",
      "float gd_c_d = c__d; COLOR.a = sample * gd_sample * gd_c_d * c_d * gl_x;",
    );
    expect(shader.uniforms.map((u) => [u.name, u.glslName])).toEqual([
      ["sample", "gd1_sample"],
      ["gd_sample", undefined],
      ["c__d", "gd1_c_d"],
      ["c_d", undefined],
      ["gl_x", "gd_gl_x"],
    ]);
  });

  it("gives input another name where inputValue is declared beside it", () => {
    const shader = canvas(
      "uniform float input;\nuniform float inputValue;",
      "COLOR.a = input * inputValue;",
    );
    expect(shader.uniforms.map((u) => [u.name, u.glslName])).toEqual([
      ["input", "gd_input"],
      ["inputValue", undefined],
    ]);
    expect(shader.glsl).toContain("COLOR.a = gd_input * inputValue;");
  });

  it.each([
    [
      "a parameter",
      "vec4 g(sampler2D texture, vec2 u) { return texture(texture, u); }",
      "COLOR = g(TEXTURE, UV);",
      "vec4 g(sampler2D gd_texture, vec2 u) { return texture(gd_texture, u); }",
    ],
    [
      "a local",
      "",
      "float mix = 0.5; COLOR.a = mix(mix, 1.0, mix);",
      "float gd_mix = 0.5; COLOR.a = mix(gd_mix, 1.0, gd_mix);",
    ],
    [
      "a loop counter",
      "",
      "for (float abs = 0.0; abs < 1.0; abs += 0.5) { COLOR.a += abs(abs); } COLOR.r = abs(-1.0);",
      "for (float gd_abs = 0.0; gd_abs < 1.0; gd_abs += 0.5) { COLOR.a += abs(gd_abs); } COLOR.r = abs(-1.0);",
    ],
    [
      "a uniform beside a field",
      "struct S { float mix; };\nuniform float mix;",
      "S s; s.mix = mix; COLOR.a = mix(s.mix, 1.0, mix);",
      "S s; s.mix = gd_mix; COLOR.a = mix(s.mix, 1.0, gd_mix);",
    ],
    [
      "a constant",
      "float h() { return pow(2.0, 2.0); }\nconst float pow = 2.0;",
      "COLOR.a = h() + pow(pow, 2.0);",
      "COLOR.a = h() + pow(gd_pow, 2.0);",
    ],
  ])("renames %s that hides a function the shader calls", (_name, declarations, fragment, expected) => {
    expect(canvas(declarations, fragment).glsl).toContain(expected);
  });

  it.each([
    [
      "a local hides a global",
      "global uniform float input;",
      "float inputValue = 0.25; COLOR.a = input + inputValue;",
      "COLOR.a = gd_input + inputValue;",
    ],
    [
      "a parameter hides a global",
      "global uniform float input;\nfloat f(float inputValue) { return input + inputValue; }",
      "COLOR.a = f(0.5);",
      "return gd_input + inputValue;",
    ],
    [
      "a local hides a function",
      "float input(float x) { return x; }",
      "float inputValue = 0.25; COLOR.a = input(0.5) + inputValue;",
      "COLOR.a = gd_input(0.5) + inputValue;",
    ],
    [
      "a function has the same parameters",
      "float inputValue(float x) { return x + 1.0; }\nfloat input(float x) { return x; }",
      "COLOR.a = input(0.5);",
      "COLOR.a = gd_input(0.5);",
    ],
    [
      "a function would take the literal",
      "float inputValue(int x) { return 0.0; }\nfloat input(float x) { return x; }",
      "COLOR.a = input(1);",
      "COLOR.a = gd_input(1.0);",
    ],
  ])("gives input another name where, as inputValue, %s", (_name, declarations, fragment, expected) => {
    const shader = canvas(declarations, fragment);
    expect(shader.glsl).toContain(expected);
    if (shader.uniforms.length)
      expect(shader.uniforms).toEqual([
        expect.objectContaining({ name: "input", glslName: "gd_input" }),
      ]);
  });

  it("ends the scope of a for variable with a switch or do body without braces", () => {
    const kept =
      "float t = 0.0; for (int sign = 0; sign < 3; sign++) switch (int(UV.x)) { case 0: t += float(sign); break; } t = sign(t); COLOR.a = t;";
    expect(canvas("", kept).glsl).toContain(kept);
    expect(
      canvas(
        "",
        "float t = 0.0; for (int sign = 0; sign < 2; sign++) switch (sign) { case 0: t += sign(1.0); break; } float sign = 0.25; COLOR.a = sign + t;",
      ).glsl,
    ).toContain(
      "for (int gd_sign = 0; gd_sign < 2; gd_sign++) switch (gd_sign) { case 0: t += sign(1.0); break; } float sign = 0.25; COLOR.a = sign + t;",
    );
    expect(
      canvas(
        "",
        "float x = 0.0; for (int sign = 0; sign < 2; sign++) do x += sign(1.0); while (x < float(sign)); COLOR.a = x;",
      ).glsl,
    ).toContain("do x += sign(1.0); while (x < float(gd_sign)); COLOR.a = x;");
  });

  it("renames a screen sampler that hides a function it is read with", () => {
    const shader = canvas(
      "uniform sampler2D texture : hint_screen_texture;",
      "COLOR = texture(texture, SCREEN_UV);",
    );
    expect(shader.screenTexture?.names).toEqual(["texture"]);
    expect(shader.glsl).toContain("#define gd_texture SCREEN_TEXTURE");
    expect(shader.glsl).toContain("COLOR = texture(gd_texture, SCREEN_UV);");
  });

  it.each([
    [
      "no such name",
      "varying vec2 at;\nuniform float amount;",
      "COLOR.a = amount * mix(at.x, 1.0, 0.5);",
    ],
    [
      "a function name that is not called",
      "",
      "float mix = 0.5; COLOR.a = mix;",
    ],
    [
      "a call outside the variable's scope",
      "float g() { float length = 2.0; return length; }",
      "{ float step = 0.5; COLOR.a = step * g(); } COLOR.r = step(0.5, length(UV));",
    ],
    [
      "a call in the variable's own initializer",
      "",
      "float length = length(UV); COLOR.a = length;",
    ],
    [
      "a screen sampler, which is only a #define",
      "uniform sampler2D filter : hint_screen_texture;",
      "COLOR = texture(filter, SCREEN_UV);",
    ],
    [
      "input and inputValue in separate scopes",
      "uniform float input;",
      "float inputValue = input * 2.0; COLOR.a = inputValue;",
    ],
  ])("keeps the text of a shader with %s", (_name, declarations, fragment) => {
    const shader = canvas(declarations, fragment);
    expect(shader.glsl).not.toContain("gd_");
    expect(shader.glsl).toContain(fragment.replace(/\binput\b/g, "inputValue"));
  });
});

describe("integer literals", () => {
  const item = (code: string) =>
    transpileGodotItemShader(`shader_type canvas_item;\n${code}`, {
      lit: true,
      canvasMaps: true,
    });

  // Each line needs an integer, and is emitted as it is written.
  const lines = [
    "v = f(20);",
    "int i = int(v); i = clamp(i, 0, 3);",
    "i = max(i, 1);",
    "int j; j = 4;",
    "ivec2 p = ivec2(int(v)); p.x = 3;",
    "j = v > 0.5 ? 1 : 0;",
    "p = max(p, -1) * 2;",
    "S s = S(2, 0.5); s.n = 7;",
    "int a[2]; a[0] = 5;",
    "switch (j) { case 1: j = -2; break; }",
    "j = two() + (~3);",
  ];
  const body = `float v = UV.x;\n${lines.join("\n")}`;
  const decls = `struct S { int n; float w; };
    float f(int k) { return float(k); }
    int two() { return 2; }`;
  it.each([
    ["fragment()", `void fragment() { ${body} COLOR.a = v; }`, "glsl"],
    [
      "a helper",
      `float g(vec2 UV) { ${body} return v; }
      void fragment() { COLOR.a = g(UV); }`,
      "glsl",
    ],
    ["vertex()", `void vertex() { ${body} VERTEX.x += v; }`, "vertexGlsl"],
    ["light()", `void light() { ${body} LIGHT.a = v; }`, "glsl"],
  ] as const)("stay integers in %s", (_place, code, stage) => {
    const emitted = item(`${decls}\n${code}`)[stage];
    for (const line of lines) expect(emitted).toContain(line);
    expect(emitted).toContain("return 2;");
  });

  it("pick the integer overload, as Godot does", () => {
    const shader = item(`float f(int k) { return float(k); }
      float f(float k) { return k; }
      void fragment() { COLOR.a = f(2) + f(2.0); }`);
    expect(shader.glsl).toContain("COLOR.a = f(2) + f(2.0);");
  });

  it.each([
    ["clamp(TIME, 0, 1)", "clamp(TIME, 0.0, 1.0)"],
    ["h(2) + h(1 + 1)", "h(2.0) + h(1.0 + 1.0)"],
    ["min(1, 2)", "min(1.0, 2.0)"],
    ["vec2(1, 0).x", "vec2(1.0, 0.0).x"],
    ["float(j > 0 ? 1 : 0)", "float(j > 0 ? 1.0 : 0.0)"],
  ])("leave %s a float beside an integer one", (written, emitted) => {
    const shader = item(`float h(float x) { return x; }
      void fragment() { int j; j = 4; COLOR.a = ${written}; }`);
    expect(shader.glsl).toContain("j = 4;");
    expect(shader.glsl).toContain(`COLOR.a = ${emitted};`);
  });

  // A form the walk could not type would leave `j = 4.0`.
  it.each([
    ["a flat varying", "varying flat int kind;", "j = kind + 1;"],
    ["an instance uniform", "instance uniform int slot = 2;", "j = slot + 1;"],
    [
      "a global uniform and group_uniforms",
      "group_uniforms a.b;\nglobal uniform int level;",
      "j = level + 1;",
    ],
    [
      "a hint and a default",
      "uniform float k : hint_range(0, 4, 1) = 2;",
      "COLOR.a = k;",
    ],
    [
      "a sampler argument",
      "vec4 g(sampler2D t, vec2 at) { return texture(t, at); }",
      "COLOR = g(TEXTURE, UV);",
    ],
    [
      "a screen sampler",
      "uniform sampler2D SCREEN_TEXTURE : hint_screen_texture;",
      "COLOR = textureLod(SCREEN_TEXTURE, SCREEN_UV, 0.0);",
    ],
    ["discard", "", "if (UV.x > 0.5) discard;"],
    [
      "derivatives and a bias",
      "",
      "COLOR = texture(TEXTURE, UV, fwidth(UV.x) + dFdx(UV.y) + dFdy(UV.x));",
    ],
    ["an integer built-in", "", "j = textureSize(TEXTURE, 0).x / 2;"],
    [
      "a const integer array",
      "const int N[2] = { 1, 2 };",
      "j = N[1] * N.length();",
    ],
  ])("types a shader with %s", (_name, declarations, statement) => {
    const shader = item(`${declarations}
      void fragment() {
        int j; j = 4;
        ${statement}
      }`);
    expect(shader.glsl).toContain("j = 4;");
    expect(shader.glsl).toContain(statement);
  });

  it("types each stage function with its own built-ins", () => {
    const vertex = "int j; j = INSTANCE_ID + 1; VERTEX.x += float(j);";
    const fragment = "int j; j = 2; LIGHT_VERTEX.z = NORMAL.z * float(j);";
    const light =
      "int j; j = 3; LIGHT = LIGHT_COLOR * LIGHT_ENERGY * float(j);";
    const shader = item(`void vertex() { ${vertex} }
      void fragment() { ${fragment} }
      void light() { ${light} }`);
    expect(shader.vertexGlsl).toContain(vertex);
    expect(shader.glsl).toContain(fragment);
    expect(shader.glsl).toContain(light);
  });

  it("strips the zeros after a name that ends like an exponent", () => {
    const { glsl } = item(`struct S { int e; };
      void fragment() { int a1e = 10; S s = S(10); int j = a1e-08; j = a1e-010; j = s.e-08; COLOR.a = float(j) + 1e+05 + .5e-02; }`);
    expect(glsl).toContain("int j = a1e-8; j = a1e-10; j = s.e-8;");
    expect(glsl).toContain("1e+05 + .5e-02");
  });

  it("lose their leading zeros where they stay integers", () => {
    const shader = item(`const int N = 010;
      void fragment() { int j; j = 007; int k = int(1e+05); COLOR.a = float(j + k + N) + float(010); }`);
    expect(shader.glsl).toContain("const int N = 10;");
    expect(shader.glsl).toContain("j = 7;");
    expect(shader.glsl).toContain("int k = int(1e+05);");
    expect(shader.glsl).toContain("float(010.0);");
  });

  it("are left as before in a shader that cannot be typed", () => {
    const shader = item(`void fragment() {
        int j; j = 4;
        bool b = UV.x > 0.5 ^^ UV.y > 0.5;
      }`);
    expect(shader.glsl).toContain("j = 4.0;");
  });
});
