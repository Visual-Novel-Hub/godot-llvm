shader_type particles;

void start() {
	USERDATA1 = COLOR;
}

void process() {
	COLOR = USERDATA1;
}
