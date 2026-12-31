shader_type particles;

// The usual path: a seeded start in the emitter's space, gravity, moving sprites.
uniform float shift = 0.0;

float random(inout uint seed) {
	seed = seed * 747796405u + 2891336453u;
	uint word = ((seed >> ((seed >> 28u) + 4u)) ^ seed) * 277803737u;
	return float(((word >> 22u) ^ word) & 65535u) / 65535.0;
}

void start() {
	uint seed = NUMBER + RANDOM_SEED;
	// One column per particle keeps the sprites apart.
	if (RESTART_POSITION) {
		TRANSFORM = mat4(1.0);
		TRANSFORM[3].xy = vec2(float(INDEX) * 50.0 + 45.0 + shift, 20.0 + random(seed) * 30.0);
		TRANSFORM = EMISSION_TRANSFORM * TRANSFORM;
	}
	if (RESTART_VELOCITY) {
		VELOCITY = vec3(random(seed) * 16.0 - 8.0, 10.0 + random(seed) * 30.0, 0.0);
		VELOCITY = (EMISSION_TRANSFORM * vec4(VELOCITY, 0.0)).xyz;
	}
}

void process() {
	VELOCITY.y += 40.0 * DELTA;
}
