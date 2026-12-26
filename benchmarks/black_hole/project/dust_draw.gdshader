shader_type spatial;
render_mode unshaded, blend_add, depth_draw_never, cull_disabled, shadows_disabled, fog_disabled;

varying float strength;

void vertex() {
	vec4 center = VIEW_MATRIX * vec4(MODEL_MATRIX[3].xyz, 1.0);
	float away = max(-center.z, 0.01);
	// Keep every grain at least one pixel wide and dim it instead.
	float pixel = 2.0 * away / (PROJECTION_MATRIX[1][1] * VIEWPORT_SIZE.y);
	float size = max(0.035, abs(pixel) * 1.3);
	strength = COLOR.a * clamp(0.035 / size, 0.05, 1.0) * smoothstep(1.0, 6.0, away);
	center.xy += VERTEX.xy * size;
	POSITION = PROJECTION_MATRIX * center;
}

void fragment() {
	vec2 at = UV * 2.0 - 1.0;
	ALBEDO = COLOR.rgb;
	ALPHA = strength * max(1.0 - dot(at, at), 0.0) * 0.5;
}
