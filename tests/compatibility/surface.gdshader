shader_type spatial;
render_mode unshaded, cull_disabled, fog_disabled;

uniform vec3 pigment = vec3(0.0, 1.0, 0.0);

void fragment() {
	if (UV.y < 0.05) {
		discard;
	}
	ALBEDO = pigment;
}
