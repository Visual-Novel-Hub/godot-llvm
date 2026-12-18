shader_type canvas_item;

uniform samplerExternalOES movie;

void fragment() {
	COLOR = texture(movie, UV);
}
