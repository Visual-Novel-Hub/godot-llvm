shader_type canvas_item;
uniform vec4 tint = vec4(0.25, 0.6, 0.8, 1.0);
void fragment() {
    COLOR = tint * vec4(UV.x, UV.y, 1.0, 1.0);
}
