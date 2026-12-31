shader_type particles;
render_mode disable_velocity;

// One row per texture, filter and repeat mode; one column per coordinate.
uniform sampler2D half_nearest_repeat : filter_nearest, repeat_enable;
uniform sampler2D half_nearest_clamp : filter_nearest, repeat_disable;
uniform sampler2D half_linear_repeat : filter_linear, repeat_enable;
uniform sampler2D half_linear_clamp : filter_linear, repeat_disable;
uniform sampler2D tall_nearest_repeat : filter_nearest, repeat_enable;
uniform sampler2D tall_nearest_clamp : filter_nearest, repeat_disable;
uniform sampler2D tall_linear_repeat : filter_linear, repeat_enable;
uniform sampler2D tall_linear_clamp : filter_linear, repeat_disable;

vec2 coordinate(uint column, bool linear) {
	// Inside, at the four edges, and beyond them.
	if (column == 0u) return vec2(0.125, 0.07);
	if (column == 1u) return vec2(0.375, 0.5);
	if (column == 2u) return vec2(0.625, 0.93);
	if (column == 3u) return vec2(0.875, 0.22);
	if (column == 4u) return vec2(0.02, 0.02);
	if (column == 5u) return vec2(0.98, 0.98);
	if (column == 6u) return vec2(-0.1, 0.5);
	if (column == 7u) return vec2(1.1, 0.5);
	if (column == 8u) return vec2(0.3, -0.05);
	if (column == 9u) return vec2(0.3, 1.05);
	if (column == 10u) return vec2(1.3, 1.7);
	if (column == 11u) return vec2(-0.6, -0.8);
	// Exactly on an edge, a nearest read may take either neighbour.
	if (column == 12u) return linear ? vec2(0.0, 0.0) : vec2(2.45, 0.22);
	if (column == 13u) return linear ? vec2(1.0, 1.0) : vec2(-1.55, 0.93);
	if (column == 14u) return linear ? vec2(0.0, 0.5) : vec2(0.875, 0.99);
	return linear ? vec2(0.5, 1.0) : vec2(0.625, 0.01);
}

void process() {
	uint column = INDEX % 16u;
	uint row = INDEX / 16u;
	vec2 at = coordinate(column, row % 4u >= 2u);
	vec4 v = vec4(0.0);
	if (row == 0u) v = textureLod(half_nearest_repeat, at, 0.0);
	if (row == 1u) v = textureLod(half_nearest_clamp, at, 0.0);
	if (row == 2u) v = textureLod(half_linear_repeat, at, 0.0);
	if (row == 3u) v = textureLod(half_linear_clamp, at, 0.0);
	if (row == 4u) v = textureLod(tall_nearest_repeat, at, 0.0);
	if (row == 5u) v = textureLod(tall_nearest_clamp, at, 0.0);
	if (row == 6u) v = textureLod(tall_linear_repeat, at, 0.0);
	if (row == 7u) v = textureLod(tall_linear_clamp, at, 0.0);
	// The RGBAH textures hold -1 to 3, red up to 2.6; the RF ones hold 0 to 2.12 in red.
	vec3 shown = v.rgb * 0.25 + 0.25;
	if (row < 4u && column % 2u == 1u) shown = vec3(v.a, v.r, v.a - v.g) * 0.25 + 0.25;
	if (row >= 4u) shown = vec3(v.r * 0.4, v.g + 0.25, v.a * 0.5);
	COLOR = vec4(shown, 1.0);
	TRANSFORM = mat4(1.0);
	TRANSFORM[3].xy = vec2(float(column), float(row)) * 10.0 + 5.0;
}
