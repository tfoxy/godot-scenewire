shader_type particles;
render_mode disable_velocity;

// State carried from step to step, shown per particle. shift changes before the live restart.
uniform float shift = 0.0;

void start() {
	// The engine only hands the amount ratio to the program; dropping particles is its part.
	ACTIVE = float(INDEX) < AMOUNT_RATIO * 64.0;
	CUSTOM = vec4(0.0);
	VELOCITY = vec3(float(INDEX % 8u), 0.0, 0.0);
}

void process() {
	CUSTOM.x += DELTA;
	CUSTOM.y += 1.0;
	VELOCITY.x += DELTA * 4.0;
	VELOCITY.y = VELOCITY.y * 0.9 + CUSTOM.x;
	uint column = INDEX % 8u;
	uint row = INDEX / 8u;
	// Steps of this life, its age, the carried velocity.
	vec3 shown = vec3(CUSTOM.y * 8.0 / 255.0, CUSTOM.x, VELOCITY.x / 12.0);
	// Life number, the fixed step and lifetime, the amount ratio.
	if (row >= 4u) shown = vec3(float(NUMBER / 64u) * 32.0 / 255.0, DELTA * 12.0 + VELOCITY.y * 0.05, LIFETIME * 0.5 + AMOUNT_RATIO * 0.25);
	COLOR = vec4(shown.r + shift, shown.g, shown.b, 1.0);
	TRANSFORM = mat4(1.0);
	TRANSFORM[3].xy = vec2(float(column), float(row)) * 10.0 + 5.0;
}
