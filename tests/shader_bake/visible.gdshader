shader_type canvas_item;
render_mode unshaded;

uniform vec4 left_color = vec4(0.0, 0.0, 1.0, 1.0);
uniform vec4 right_color = vec4(1.0);
uniform float edge = 0.1;

void fragment() {
	COLOR = UV.x < edge ? left_color : right_color;
}
