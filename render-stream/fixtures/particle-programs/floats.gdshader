shader_type particles;
render_mode disable_velocity;

// Each square holds three results. K is the constant the negative control changes.
const float K = 0.3125;

void process() {
	float t = float(INDEX % 8u) * 0.25 + K;
	uint row = INDEX / 8u;
	vec3 r = vec3(0.0);
	if (row == 0u) r = vec3(sin(t), cos(t), tan(t * 0.5)) * 0.4 + 0.5;
	if (row == 1u) r = vec3(pow(t, 1.5) * 0.2, exp(-t), log(t + 1.0));
	if (row == 2u) r = vec3(sqrt(t) * 0.5, inversesqrt(t + 0.5) * 0.5, atan(t - 1.0, 0.75) * 0.3 + 0.5);
	if (row == 3u) r = vec3(mod(t * 1.7 - 2.0, 0.9), fract(-t * 1.3), (floor(t * 2.3 - 2.0) + ceil(t * 1.9) + 4.0) / 12.0);
	if (row == 4u) r = vec3(clamp(t - 1.0, 0.1, 0.8), smoothstep(0.2, 1.8, t), mix(0.9, 0.1, t * 0.4) * step(0.9, t));
	mat2 m2 = mat2(vec2(0.6, 0.2), vec2(-0.3, t * 0.4));
	mat3 m3 = mat3(vec3(0.5, 0.1, 0.0), vec3(0.2, 0.6, 0.1), vec3(t * 0.1, 0.0, 0.7));
	mat4 m4 = mat4(vec4(0.4, 0.1, 0.0, 0.0), vec4(0.0, 0.5, 0.2, 0.0), vec4(0.1, 0.0, 0.3, 0.0), vec4(t * 0.1, 0.05, 0.1, 1.0));
	if (row == 5u) r = vec3((m2 * vec2(0.8, 0.5)).x, (vec2(0.8, 0.5) * m2).y, determinant(m2) + 0.3);
	if (row == 6u) r = (inverse(m3) * vec3(0.2, 0.3, 0.4)).zyx * 0.5 + transpose(m3)[0].xzy * 0.3;
	if (row == 7u) {
		vec4 p = (m4 * vec4(0.3, 0.6, 0.9, 1.0)).wzyx;
		vec3 n = normalize(vec3(t, 1.0, 0.5));
		r = vec3(dot(n, p.gba), length(cross(n, p.stp)), reflect(vec3(0.3, -0.6, 0.2), n).y * 0.5 + 0.5);
	}
	COLOR = vec4(r, 1.0);
	TRANSFORM = mat4(1.0);
	TRANSFORM[3].xy = vec2(float(INDEX % 8u), float(row)) * 10.0 + 5.0;
}
