// Ray traced Kerr black hole. Units: G = c = M = 1, spin axis Y.
//
// Every pixel integrates a null geodesic with RK4 in Kerr-Schild coordinates:
//   H = 1/2 (-1 + p.p - f (1 + l.p)^2),  dx/ds = dH/dp,  dp/ds = -dH/dx
// Light is followed backwards in time. The time reversed Kerr metric is Kerr with
// the opposite spin, so the traced hole turns x -> z and the visible one z -> x.
shader_type spatial;
render_mode unshaded, cull_disabled, shadows_disabled, fog_disabled;

uniform vec3 cam_pos = vec3(22.0, 2.0, 0.0);
uniform vec3 cam_beta = vec3(0.0);
uniform float spin = 0.7;
uniform float horizon = 1.714;
uniform float disk_in = 3.39;
uniform float disk_out = 13.0;
uniform float clock = 0.0;
uniform float step_k = 0.08;
uniform int max_steps = 140;
uniform float beaming = 0.35;
// Density samples per light step. Zero draws the gas as a thin sheet.
uniform int gas_samples = 0;
uniform vec4 planet = vec4(17.0, 0.0, 0.0, 0.7);

varying vec3 ray;

const float TAU_ = 6.28318530718;

void vertex() {
	POSITION = vec4(VERTEX.xy, CLIP_SPACE_FAR, 1.0);
	vec4 v = INV_PROJECTION_MATRIX * vec4(VERTEX.xy, 1.0, 1.0);
	ray = mat3(INV_VIEW_MATRIX) * (v.xyz / v.w);
}

uint mix_bits(uint v) {
	v = v * 747796405u + 2891336453u;
	uint w = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
	return (w >> 22u) ^ w;
}

float hash3(ivec3 c) {
	uint h = mix_bits(uint(c.x) + mix_bits(uint(c.y) + mix_bits(uint(c.z))));
	return float(h >> 8u) * (1.0 / 16777216.0);
}

// Value noise with an integer period along y for the azimuth of the disk.
float ring_noise(vec2 p, int period, int seed) {
	ivec2 i = ivec2(floor(p));
	vec2 f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	int y0 = ((i.y % period) + period) % period;
	int y1 = (y0 + 1) % period;
	return mix(mix(hash3(ivec3(i.x, y0, seed)), hash3(ivec3(i.x + 1, y0, seed)), f.x),
			mix(hash3(ivec3(i.x, y1, seed)), hash3(ivec3(i.x + 1, y1, seed)), f.x), f.y);
}

float noise3(vec3 p) {
	ivec3 i = ivec3(floor(p));
	vec3 f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	vec4 a = vec4(hash3(i), hash3(i + ivec3(1, 0, 0)), hash3(i + ivec3(0, 1, 0)), hash3(i + ivec3(1, 1, 0)));
	vec4 b = vec4(hash3(i + ivec3(0, 0, 1)), hash3(i + ivec3(1, 0, 1)), hash3(i + ivec3(0, 1, 1)), hash3(i + ivec3(1, 1, 1)));
	a = mix(a, b, f.z);
	a.xy = mix(a.xz, a.yw, f.x);
	return mix(a.x, a.y, f.y);
}

// Planck radiance at 610, 550 and 465 nm, normalized to the brightest channel.
vec3 black_body(float kelvin) {
	vec3 x = vec3(23587.0, 26160.0, 30942.0) / max(kelvin, 700.0);
	vec3 b = vec3(2.13, 3.58, 8.29) / (exp(x) - 1.0) / vec3(1.0, 1.02, 1.12);
	return b / max(b.r, max(b.g, b.b));
}

float kerr_radius(vec3 x) {
	float b = dot(x, x) - spin * spin;
	return sqrt(0.5 * (b + sqrt(b * b + 4.0 * spin * spin * x.y * x.y)));
}

void geodesic(vec3 x, vec3 p, out vec3 dx, out vec3 dp) {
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
	vec3 l = vec3((r * x.x + a * x.z) * k, x.y / r, (r * x.z - a * x.x) * k);
	float q = 1.0 + dot(l, p);
	dx = p - f * q * l;

	vec3 grad_r = (r2 * x + vec3(0.0, a2 * x.y, 0.0)) / (r * s);
	vec3 grad_f = 2.0 * r2 * d * d * ((3.0 * den - 4.0 * r2 * r2) * grad_r - vec3(0.0, 2.0 * a2 * r * x.y, 0.0));
	float along = x.x * p.x + x.z * p.z;
	float around = x.z * p.x - x.x * p.z;
	float c = along * k - 2.0 * r * (r * along + a * around) * k * k - x.y * p.y / r2;
	vec3 grad_lp = c * grad_r + vec3((r * p.x - a * p.z) * k, p.y / r, (r * p.z + a * p.x) * k);
	dp = 0.5 * q * q * grad_f + f * q * grad_lp;
}

float disk_edge(float r) {
	return smoothstep(disk_in, disk_in * 1.12, r) * (1.0 - smoothstep(disk_out * 0.55, disk_out, r));
}

float disk_gas(float r, float phi, float t) {
	float rate = 1.0 / (r * sqrt(r) + spin);
	float radial = log(r) * 11.0;
	float sum = 0.0;
	// Two overlapping phases hide the winding caused by differential rotation.
	for (int j = 0; j < 2; j++) {
		float cycle = t / 90.0 + 0.5 * float(j);
		float age = fract(cycle);
		int seed = int(floor(cycle)) * 2 + j;
		// The visible gas turns z -> x, so its azimuth decreases with time.
		float u = (phi + rate * (age - 0.5) * 90.0) / TAU_ + 1.0;
		float n = 0.5 * ring_noise(vec2(radial, u * 7.0), 7, seed)
				+ 0.3 * ring_noise(vec2(radial * 2.7, u * 17.0), 17, seed + 31)
				+ 0.2 * ring_noise(vec2(radial * 7.1, u * 41.0), 41, seed + 57);
		sum += n * (1.0 - abs(2.0 * age - 1.0));
	}
	return sum;
}

vec4 gas_light(vec3 x, vec3 p, float r, float gas, float shift) {
	// Circular prograde orbit: frequency ratio between the gas and the observer.
	float w = r * sqrt(r);
	float omega = 1.0 / (w + spin);
	float ut = (w + spin) / sqrt(max(r * r * r - 3.0 * r * r + 2.0 * spin * w, 0.02));
	float momentum = x.x * p.z - x.z * p.x;
	float g = shift / (ut * (1.0 - omega * momentum));
	g = mix(1.0, g, beaming);
	float heat = pow(disk_in / r, 0.75);
	vec3 light = black_body(5000.0 * mix(0.40, 1.0, heat) * g);
	float power = 2.9 * (0.06 + heat * heat) * g * g * g * g;
	return vec4(light * vec3(1.0, 0.86, 0.72) * power * (0.35 + 1.1 * gas), 1.0);
}

vec4 shade_disk(vec3 x, vec3 p, float shift) {
	float r = kerr_radius(x);
	if (r < disk_in || r > disk_out) {
		return vec4(0.0);
	}
	float gas = disk_gas(r, atan(x.z, x.x), clock);
	float density = smoothstep(0.22, 0.72, gas) * disk_edge(r);
	return gas_light(x, p, r, gas, shift) * vec4(vec3(density), density * 0.93);
}

// The same gas with a vertical structure. Layers of noise blend along the height.
float volume_gas(float r, float phi, float height, float t) {
	float rate = 1.0 / (r * sqrt(r) + spin);
	float radial = log(r) * 11.0;
	float layer = height * 0.55 + 40.0;
	int below = int(floor(layer));
	float blend = smoothstep(0.0, 1.0, fract(layer));
	float sum = 0.0;
	for (int j = 0; j < 2; j++) {
		float cycle = t / 90.0 + 0.5 * float(j);
		float age = fract(cycle);
		int seed = int(floor(cycle)) * 2 + j;
		float u = (phi + rate * (age - 0.5) * 90.0) / TAU_ + 1.0;
		float n = 0.0;
		for (int i = 0; i < 2; i++) {
			int s = seed * 131 + below + i;
			float o = 0.45 * ring_noise(vec2(radial, u * 7.0), 7, s)
					+ 0.28 * ring_noise(vec2(radial * 2.7, u * 17.0), 17, s + 1031)
					+ 0.17 * ring_noise(vec2(radial * 7.1, u * 41.0), 41, s + 2057)
					+ 0.10 * ring_noise(vec2(radial * 15.3, u * 97.0), 97, s + 4099);
			n += o * (i == 0 ? 1.0 - blend : blend);
		}
		sum += n * (1.0 - abs(2.0 * age - 1.0));
	}
	return sum;
}

// Emission and absorption along one light step.
void march_gas(vec3 x0, vec3 x1, vec3 p0, vec3 p1, float shift, float dither, inout vec3 color, inout float through) {
	float ds = length(x1 - x0) / float(gas_samples);
	for (int i = 0; i < gas_samples; i++) {
		float t = (float(i) + dither) / float(gas_samples);
		vec3 x = mix(x0, x1, t);
		float r = kerr_radius(x);
		float height = x.y / (0.035 * r + 0.03);
		if (abs(height) > 2.6 || r < disk_in || r > disk_out) {
			continue;
		}
		float gas = volume_gas(r, atan(x.z, x.x), height, clock);
		float density = smoothstep(0.40, 0.66, gas) * disk_edge(r) * exp(-height * height);
		vec4 light = gas_light(x, mix(p0, p1, t), r, 1.5 * smoothstep(0.36, 0.78, gas), shift);
		float alpha = 1.0 - exp(-density * ds * 4.0);
		color += through * alpha * light.rgb;
		through *= 1.0 - alpha;
	}
}

vec3 shade_planet(vec3 n, vec3 view) {
	vec3 to_hole = normalize(-planet.xyz);
	float day = max(dot(n, to_hole), 0.0);
	float clouds = 0.6 * noise3(n * vec3(4.0, 9.0, 4.0) + 7.0) + 0.4 * noise3(n * vec3(11.0, 23.0, 11.0));
	vec3 ground = mix(vec3(0.04, 0.12, 0.17), vec3(0.75, 0.78, 0.78), smoothstep(0.45, 0.72, clouds));
	float rim = pow(1.0 - max(dot(n, -view), 0.0), 3.0);
	return ground * (vec3(1.5, 1.05, 0.68) * day + 0.012) + vec3(0.25, 0.42, 0.6) * rim * (day + 0.03);
}

vec3 star_layer(vec3 d, float scale, float amount, float size) {
	ivec3 cell = ivec3(floor(d * scale));
	float seed = hash3(cell);
	if (seed > amount) {
		return vec3(0.0);
	}
	vec3 at = vec3(hash3(cell + ivec3(71, 0, 0)), hash3(cell + ivec3(0, 71, 0)), hash3(cell + ivec3(0, 0, 71)));
	vec3 star = normalize((vec3(cell) + 0.25 + 0.5 * at) / scale);
	vec3 offset = d - star;
	float glow = exp(-dot(offset, offset) / (size * size));
	return black_body(3000.0 + 9000.0 * at.x * at.y) * glow * (0.15 + 1.6 * at.z * at.z * at.z);
}

vec3 sky(vec3 d, float shift) {
	vec3 c = star_layer(d, 34.0, 0.16, 0.0010) * 1.8 + star_layer(d, 80.0, 0.13, 0.0007) * 0.8;
	const vec3 POLE = vec3(0.36, 0.80, 0.48);
	float band = dot(d, POLE);
	float wisps = 0.55 * noise3(d * 5.0) + 0.3 * noise3(d * 12.0) + 0.15 * noise3(d * 31.0);
	float dust = smoothstep(0.38, 0.62, 0.6 * noise3(d * 7.0 + 19.0) + 0.4 * noise3(d * 19.0));
	float milk = exp(-band * band * 22.0) * wisps * wisps;
	c += vec3(0.09, 0.075, 0.07) * milk * (1.0 - 0.75 * dust * exp(-band * band * 90.0));
	c += vec3(0.010, 0.013, 0.022) * wisps;
	return c * shift * shift;
}

void fragment() {
	// Aberration: from the moving ship to the frame of a static observer.
	vec3 look = normalize(ray);
	float beta2 = dot(cam_beta, cam_beta);
	float gamma = 1.0 / sqrt(1.0 - beta2);
	float ahead = dot(cam_beta, look);
	vec3 k = look + (gamma * gamma / (gamma + 1.0) * ahead - gamma) * cam_beta;
	float shift = 1.0 / (gamma * (1.0 - ahead));
	vec3 dir = normalize(k);

	vec3 x = cam_pos;
	float r = kerr_radius(x);
	// Scale the momentum so that H = 0 at the camera.
	float a = spin;
	float kk = 1.0 / (r * r + a * a);
	vec3 l = vec3((r * x.x + a * x.z) * kk, x.y / r, (r * x.z - a * x.x) * kk);
	float f = 2.0 * r * r * r / (r * r * r * r + a * a * x.y * x.y);
	float c = dot(l, dir);
	vec3 p = dir * (f * c + sqrt(1.0 + f - f * c * c)) / (1.0 - f * c * c);

	vec3 color = vec3(0.0);
	float through = 1.0;
	bool escaped = false;
	float far = max(r + 6.0, 32.0);
	vec3 v = dir;
	float dither = fract(52.9829189 * fract(dot(floor(FRAGCOORD.xy), vec2(0.06711056, 0.00583715))));
	float stride = step_k * (0.35 + 0.65 * dither);

	for (int i = 0; i < max_steps; i++) {
		float h = stride * r;
		stride = step_k;
		vec3 k1x, k1p, k2x, k2p, k3x, k3p, k4x, k4p;
		geodesic(x, p, k1x, k1p);
		geodesic(x + 0.5 * h * k1x, p + 0.5 * h * k1p, k2x, k2p);
		geodesic(x + 0.5 * h * k2x, p + 0.5 * h * k2p, k3x, k3p);
		geodesic(x + h * k3x, p + h * k3p, k4x, k4p);
		vec3 next = x + h / 6.0 * (k1x + 2.0 * (k2x + k3x) + k4x);
		vec3 next_p = p + h / 6.0 * (k1p + 2.0 * (k2p + k3p) + k4p);
		vec3 seg = next - x;

		// The planet is part of the traced scene, so the hole bends its image too.
		vec3 oc = x - planet.xyz;
		float qa = dot(seg, seg);
		float qb = dot(oc, seg);
		float disc = qb * qb - qa * (dot(oc, oc) - planet.w * planet.w);
		float hit_planet = 2.0;
		if (disc > 0.0) {
			float t = (-qb - sqrt(disc)) / qa;
			hit_planet = t >= 0.0 && t <= 1.0 ? t : 2.0;
		}
		if (gas_samples > 0) {
			float edge = 0.1 * max(length(x), length(next)) + 0.1;
			if (min(x.y, next.y) < edge && max(x.y, next.y) > -edge) {
				vec3 stop = hit_planet <= 1.0 ? mix(x, next, hit_planet) : next;
				march_gas(x, stop, p, next_p, shift, dither, color, through);
			}
		} else if (x.y * next.y < 0.0) {
			float t = x.y / (x.y - next.y);
			if (t < hit_planet) {
				vec4 gas = shade_disk(mix(x, next, t), mix(p, next_p, t), shift);
				color += through * gas.rgb;
				through *= 1.0 - gas.a;
			}
		}
		if (hit_planet <= 1.0) {
			color += through * shade_planet(normalize(x + seg * hit_planet - planet.xyz), normalize(seg));
			through = 0.0;
			break;
		}

		// Thin glowing atmosphere above the disk.
		vec3 mid = 0.5 * (x + next);
		float rho = length(mid.xz);
		float height = mid.y / (0.055 * rho + 0.05);
		float haze = exp(-height * height) * disk_edge(rho) * length(seg);
		color += through * vec3(1.0, 0.62, 0.33) * haze * 0.10 * disk_in / max(rho, 1.0);

		x = next;
		p = next_p;
		v = k4x;
		r = kerr_radius(x);
		if (r < horizon * 1.03 || through < 0.01) {
			break;
		}
		if (r > far && dot(x, v) > 0.0) {
			escaped = true;
			break;
		}
	}
	if (escaped) {
		color += through * sky(normalize(v), shift);
	}
	// The same tone curve in every renderer. The environment stays linear.
	color *= 0.95;
	color = (color * (2.51 * color + 0.03)) / (color * (2.43 * color + 0.59) + 0.14);
	color = clamp(color, vec3(0.0), vec3(1.0));
	if (OUTPUT_IS_SRGB) {
		// Compatibility reads material colors as sRGB.
		color = mix(12.92 * color, 1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, color));
	}
	ALBEDO = color;
}
