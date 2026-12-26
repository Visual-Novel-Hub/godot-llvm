// Dust on timelike Kerr geodesics, integrated on the GPU with RK4.
// RenderingDevice runs this as a compute shader. OpenGL and WebGL 2 use transform feedback.
// CUSTOM.xyz is the position in M, CUSTOM.w the energy and VELOCITY the momentum.
shader_type particles;
render_mode disable_velocity, disable_force, keep_data;

uniform vec3 ship = vec3(22.0, 0.0, 0.0);
uniform vec3 orbit_normal = vec3(0.0, 1.0, 0.0);
uniform float spin = 0.7;
uniform float dt = 0.0;
uniform int substeps = 4;
uniform float scene_scale = 50.0;
uniform float reach = 6.0;

uint mix_bits(uint v) {
	v = v * 747796405u + 2891336453u;
	uint w = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
	return (w >> 22u) ^ w;
}

float roll(inout uint seed) {
	seed = mix_bits(seed);
	return float(seed >> 8u) * (1.0 / 16777216.0);
}

// Coordinate time derivatives. The visible hole turns z -> x, hence the signs of the spin terms.
void fall(vec3 x, vec3 p, float e, out vec3 dx, out vec3 dp) {
	float a = spin;
	float a2 = a * a;
	float b = dot(x, x) - a2;
	float s = sqrt(b * b + 4.0 * a2 * x.y * x.y);
	float r2 = 0.5 * (b + s);
	float r = sqrt(r2);
	float k = 1.0 / (r2 + a2);
	float den = r2 * r2 + a2 * x.y * x.y;
	float d = 1.0 / den;
	float f = 2.0 * r * r2 * d;
	vec3 l = vec3((r * x.x - a * x.z) * k, x.y / r, (r * x.z + a * x.x) * k);
	float q = e + dot(l, p);
	float per_time = 1.0 / (e + f * q);
	dx = (p - f * q * l) * per_time;
	vec3 grad_r = (r2 * x + vec3(0.0, a2 * x.y, 0.0)) / (r * s);
	vec3 grad_f = 2.0 * r2 * d * d * ((3.0 * den - 4.0 * r2 * r2) * grad_r - vec3(0.0, 2.0 * a2 * r * x.y, 0.0));
	float along = x.x * p.x + x.z * p.z;
	float around = x.x * p.z - x.z * p.x;
	float c = along * k - 2.0 * r * (r * along + a * around) * k * k - x.y * p.y / r2;
	vec3 grad_lp = c * grad_r + vec3((r * p.x + a * p.z) * k, p.y / r, (r * p.z - a * p.x) * k);
	dp = (0.5 * q * q * grad_f + f * q * grad_lp) * per_time;
}

void launch(uint seed, float spread, out vec3 x, out vec3 p, out float e) {
	vec3 outward = normalize(ship);
	vec3 forward = normalize(cross(orbit_normal, outward));
	float u = roll(seed) + roll(seed) + roll(seed) - 1.5;
	float v = roll(seed) + roll(seed) + roll(seed) - 1.5;
	float w = roll(seed) + roll(seed) + roll(seed) - 1.5;
	x = ship + spread * (outward * u * 0.62 + forward * v * 0.66) + orbit_normal * w * 0.22;
	float r = length(x);
	vec3 way = normalize(cross(orbit_normal, x));
	vec3 vel = way * r / (r * sqrt(r) + spin);
	// Normalize the four-velocity and lower its index.
	float k = 1.0 / (r * r + spin * spin);
	vec3 l = vec3((r * x.x - spin * x.z) * k, x.y / r, (r * x.z + spin * x.x) * k);
	float f = 2.0 / r;
	float q = 1.0 + dot(l, vel);
	float ut = 1.0 / sqrt(1.0 - dot(vel, vel) - f * q * q);
	p = ut * (vel + f * q * l);
	e = ut * (1.0 - f * q);
}

void place(inout mat4 transform, vec3 x) {
	transform[3].xyz = (x - ship) * scene_scale;
}

void start() {
	uint seed = NUMBER * 2654435761u + RANDOM_SEED;
	vec3 x;
	vec3 p;
	float e;
	launch(seed, reach, x, p, e);
	CUSTOM = vec4(x, e);
	VELOCITY = p;
	TRANSFORM = mat4(1.0);
	place(TRANSFORM, x);
	float tone = roll(seed);
	COLOR = vec4(mix(vec3(1.0, 0.62, 0.34), vec3(0.75, 0.85, 1.0), tone * tone), 0.35 + 0.65 * roll(seed));
}

void process() {
	vec3 x = CUSTOM.xyz;
	vec3 p = VELOCITY;
	float e = CUSTOM.w;
	float h = dt / float(substeps);
	for (int i = 0; i < substeps; i++) {
		vec3 k1x, k1p, k2x, k2p, k3x, k3p, k4x, k4p;
		fall(x, p, e, k1x, k1p);
		fall(x + 0.5 * h * k1x, p + 0.5 * h * k1p, e, k2x, k2p);
		fall(x + 0.5 * h * k2x, p + 0.5 * h * k2p, e, k3x, k3p);
		fall(x + h * k3x, p + h * k3p, e, k4x, k4p);
		x += h / 6.0 * (k1x + 2.0 * (k2x + k3x) + k4x);
		p += h / 6.0 * (k1p + 2.0 * (k2p + k3p) + k4p);
	}
	vec3 offset = x - ship;
	if (!(dot(offset, offset) < reach * reach * 2.2)) {
		launch(NUMBER * 2654435761u + uint(TIME * 60.0), reach, x, p, e);
	}
	CUSTOM = vec4(x, e);
	VELOCITY = p;
	place(TRANSFORM, x);
}
