extends "res://test.gd"

func _initialize():
	var rd := RenderingServer.create_local_rendering_device()
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x=1) in;
layout(set=0, binding=0, std430) buffer Results { float values[]; };
float small_leaf(float x, float y) { return x * y + x; }
void update(inout float x, float y) { x = x + y; }
void assign(out float x, float y) { x = y + y; }
void early(inout float x, float y) { if (x > y) return; x += y; }
void main() {
    float x = values[0], y = values[1];
    float a = small_leaf(x, y);
    precise float p = y * x + y;
    float b;
    assign(b, y);
    update(b, x);
    early(b, y);
    values[2] = a;
    values[3] = p;
    values[4] = b;
}
"""
	var data := PackedFloat32Array([2.0, 3.0, 0.0, 0.0, 0.0])
	var result := single_buffer(rd, source, "math_modes", data.size(), data.to_byte_array()).to_float32_array()
	if result != PackedFloat32Array([2.0, 3.0, 8.0, 9.0, 8.0]):
		push_error("Unexpected math results %s" % [result])
		quit(1)
		return
	# Compile only. The test device need not have native Float16 arithmetic.
	source.source_compute = """
#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
layout(local_size_x=1) in;
layout(set=0, binding=0, std430) buffer Data { float items[]; };
void main() {
    mediump float x = items[0], y = items[1];
    mediump float t = x * y + y;
    items[2] = t;
    items[3] = float(float16_t(items[4]) * float16_t(items[5]));
}
"""
	if not compile_stage(rd, source, "math_half"):
		return
	# Reusing the first uniform load across a branch would keep all 16
	# matrix components live even on the path that never uses it again.
	source.source_compute = """
#version 450
layout(local_size_x=1) in;
layout(set=0, binding=0, std140) uniform Transform { mat4 transform; };
layout(set=0, binding=1, std430) buffer Data { vec4 points[]; };
void main() {
    vec4 p = transform * points[0];
    points[1] = p;
    if (p.x > 0.0) {
        mat4 updated = transform;
        updated[0].x = p.y;
        updated[1].y = p.z;
        points[2] = updated * points[3];
    }
}
"""
	if not compile_stage(rd, source, "matrix_lifetime"):
		return
	# Both branches need the same two lanes of a four-component input.
	source.source_compute = """
#version 450
layout(local_size_x=1) in;
layout(set=0, binding=0, std430) buffer Data { vec4 points[]; };
void main() {
    vec2 pair = points[0].zw;
    points[1] = vec4(pair, 0.0, 1.0);
    if (points[2].x > 0.0) points[3] = vec4(pair, 1.0, 0.0);
}
"""
	if not compile_stage(rd, source, "live_lanes"):
		return
	# Consecutive scalar reads can share one load. Keep the two uses of
	# the wide uniform separate across the subtraction and the store.
	source.source_compute = """
#version 450
layout(local_size_x=1) in;
layout(set=0, binding=0, std140) uniform Params { float factor; vec4 region; };
layout(set=0, binding=1, std430) buffer Data { vec2 points[]; };
void main() {
    float scale = factor * factor;
    points[1] = points[0] - region.xy;
    points[2] = (points[1] * scale) / region.zw;
}
"""
	if not compile_stage(rd, source, "uniform_lifetime"):
		return
	# Canvas SDF uses an RG image and tests one component of the pair.
	# The original four-component image result should die at the swizzle.
	source.source_compute = """
#version 450
layout(local_size_x=1) in;
layout(set=0, binding=0, rg16i) uniform readonly iimage2D field;
layout(set=0, binding=1, std430) buffer Data { ivec2 points[]; };
void main() {
    ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
    for (int i = -1; i <= 1; ++i) {
        if (pos.x + i < 0) continue;
        ivec2 point = imageLoad(field, pos + ivec2(i, 0)).xy;
        if (point.x < 0) point = -point - ivec2(1);
        points[i + 1] = point;
    }
}
"""
	if not compile_stage(rd, source, "image_lifetime"):
		return
	rd.free()
	quit()

func compile_stage(rd: RenderingDevice, source: RDShaderSource, label: String) -> bool:
	var code := rd.shader_compile_spirv_from_source(source, false)
	if code.compile_error_compute:
		push_error(code.compile_error_compute)
		rd.free()
		quit(1)
		return false
	inspect_stage(label, code.bytecode_compute)
	return true

func inspect_stage(label: String, data: PackedByteArray):
	super.inspect_stage(label, data)
	var file := FileAccess.open("res://" + label + ".spv", FileAccess.WRITE)
	file.store_buffer(data)
