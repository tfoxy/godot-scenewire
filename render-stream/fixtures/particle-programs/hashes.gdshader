shader_type particles;
render_mode disable_velocity;

// Each row is one integer quantity, written out as its three low bytes: shifts must reach those.
uint mixed(uint x) {
	x = ((x >> 16u) ^ x) * 0x45d9f3bu;
	x = ((x >> 16u) ^ x) * 0x45d9f3bu;
	return (x >> 16u) ^ x;
}

void process() {
	uint column = INDEX % 8u;
	uint row = INDEX / 8u;
	uint value = INDEX * 2654435761u;
	if (row == 1u) value = mixed(INDEX + 1u);
	if (row == 2u) value = mixed(NUMBER);
	if (row == 3u) value = mixed(RANDOM_SEED + INDEX);
	if (row == 4u) value = ((~(INDEX << 27u) >> 8u) & 0x00f0f0f0u) | ((mixed(column) ^ (INDEX >> 2u)) & 0x000f0f0fu);
	if (row == 5u) value = uint((int(column) - 4) * 1000003 >> 16);
	if (row == 6u) value = 4294967295u / (column + 3u) + 4294967295u % (column + 7u) * 65537u;
	if (row == 7u) value = column < 4u ? NUMBER : RANDOM_SEED >> (column - 4u) * 8u;
	COLOR = vec4(float(value & 255u), float((value >> 8u) & 255u), float((value >> 16u) & 255u), 255.0) / 255.0;
	TRANSFORM = mat4(1.0);
	TRANSFORM[3].xy = vec2(float(column), float(row)) * 10.0 + 5.0;
}
