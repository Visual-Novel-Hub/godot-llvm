shader_type canvas_item;
render_mode unshaded;

float ramp(float x, float y) {
	return (x * 1.0 - (-y)) * 0.25;
}

vec3 tint(vec3 rgb) {
	return (rgb * vec3(1.0)) * vec3(0.75, 0.5, 0.25);
}

float wave(float x) {
	return sin(x * 1.0);
}

void fragment() {
	COLOR = vec4(tint(vec3(UV, ramp(UV.x, UV.y) + wave(UV.y))), 1.0);
}
