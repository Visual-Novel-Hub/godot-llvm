extends SceneTree

const VERTEX := """
#version 450
layout(location = 0) out vec2 uv;
void main() {
    uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
"""
const FRAGMENT := """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
float ramp(float x, float y) { return (x * 1.0 - (-y)) * 0.25; }
vec3 tint(vec3 v) { return (v * 1.0) * vec3(0.75, 0.5, 0.25); }
void main() {
    float width = fwidthFine(uv.x) + fwidthCoarse(uv.y);
    if (uv.x >= 0.375 && uv.x < 0.625) discard;
    color = vec4(tint(vec3(uv, ramp(uv.x, uv.y) + sin(uv.y * 1.0))), 1.0);
    color.b += width;
    vec3 n = vec3(0.0, 0.0, 1.0);
    vec3 v = reflect(vec3(uv, -0.5), n);
    float d = dot(cross(v, n), vec3(0.25, 0.125, 0.0));
    float t = smoothstep(0.0, 1.0, distance(uv, vec2(0.5)));
    color.g = mix(fract(d), inversesqrt(1.0 + t), step(0.5, uv.y));
}
"""
const COMPUTE := """
#version 450
layout(local_size_x = 64) in;
layout(push_constant, std430) uniform Params { uvec3 limits; uint skip; mat3 transform; } params;
layout(set = 0, binding = 0, std430) buffer Data { uint items[]; } data;
layout(constant_id = 0) const uint increment = 7u;
const bool use_increment = (increment & 15u) == 11u;
struct State { uint value; uint delta; };
uint change(State state) {
    uint x = state.value;
    switch (x & 3u) {
        case 0u: return use_increment ? x + state.delta : 0u;
        case 1u: return x ^ 15u;
        case 2u: return x * 3u;
        case 3u: return x - 1u;
        default: return 0u;
    }
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    uint value = data.items[i] + uint((params.transform * vec3(1.0, 2.0, 3.0)).y);
    for (uint j = 0u; j < (i & params.limits.z); ++j) {
        if (j == params.skip) continue;
        value = change(State(value, increment));
    }
    data.items[i] = value;
}
"""

func inspect_stage(label: String, data: PackedByteArray):
	if data.size() < 20:
		push_error("No SPIR-V for " + label)
		return
	var words := data.to_int32_array()
	if words[1] != 0x10600:
		push_error("Expected native SPIR-V 1.6 for " + label)
	var pos := 5
	var arithmetic := 0
	var switches := 0
	var lod_queries := 0
	var gathers := 0
	var strides := []
	var opcodes := {}
	var constants := {}
	var extended := {}
	var capabilities := {}
	var extensions := []
	var loop_merges := []
	var null_ids := {}
	var null_storage := []
	var volatile_loads := 0
	var volatile_binding := false
	var coherent_bindings := 0
	var attachment := -1
	var read_sample := false
	while pos < words.size():
		var op := words[pos] & 0xffff
		opcodes[op] = true
		if op == 96: # OpImageGather
			gathers += 1
		if op == 105:
			lod_queries += 1
		if op in [127, 129, 131, 133, 136, 142]:
			arithmetic += 1
		var size := words[pos] >> 16
		if size <= 0 or pos + size > words.size():
			push_error("Invalid SPIR-V instruction")
			return
		if op == 12 and size >= 5: # OpExtInst
			extended[words[pos + 4]] = true
		if op == 10: # OpExtension
			extensions.append(data.slice(4 * (pos + 1), 4 * (pos + size)).get_string_from_utf8())
		if op == 246: # OpLoopMerge
			loop_merges.append(Array(words.slice(pos + 3, pos + size)))
		if op == 46: # OpConstantNull
			null_ids[words[pos + 2]] = true
		if op == 59 and size == 5 and null_ids.has(words[pos + 4]): # OpVariable with initializer
			null_storage.append(words[pos + 3])
		if op == 17 and size == 2: # OpCapability
			capabilities[words[pos + 1]] = true
		if op == 43 and size == 4: # OpConstant
			constants[words[pos + 2]] = words[pos + 3]
		if label in ["mixed_images", "image_atomics", "volatile_atomics", "coherent_depth"] and op in [229, 230, 234, 236, 237, 238, 239, 240, 241, 242]:
			# Storage image and buffer atomics must reach other workgroups.
			if size < 5 or constants.get(words[pos + 4]) != 1: # ScopeDevice
				push_error("Incorrect atomic scope in " + label)
		if op == 61 and size >= 5 and (words[pos + 4] & 1): # OpLoad Volatile
			volatile_loads += 1
		if op == 71 and size == 3 and words[pos + 2] == 23: # OpDecorate Coherent
			coherent_bindings += 1
		if op == 71 and size == 3 and words[pos + 2] == 21: # OpDecorate Volatile
			volatile_binding = true
		if op == 71 and size == 4 and words[pos + 2] == 43: # InputAttachmentIndex
			attachment = words[pos + 3]
		if op == 98 and size >= 7 and (words[pos + 5] & 64): # OpImageRead Sample
			read_sample = true
		if op == 71 and size == 4 and words[pos + 2] == 6: # OpDecorate ArrayStride
			strides.append(words[pos + 3])
		if op == 251: # OpSwitch with a 32-bit selector.
			switches += 1
			var keys := []
			for i in range(pos + 3, pos + size, 2):
				keys.append(words[i])
			keys.sort()
			if label == "compute" and keys != [0, 1, 2, 3]:
				push_error("Unexpected switch keys %s" % [keys])
		pos += size
	if label in ["sampling", "combined"]:
		# Both paths need OpTypeSampledImage and OpImageSampleImplicitLod.
		# Only the separate pair should need OpSampledImage.
		if not opcodes.has(27) or not opcodes.has(87) or opcodes.has(86) != (label == "sampling"):
			push_error("Wrong sampled image representation for " + label)
	if label == "textures":
		if not opcodes.has(106) or not gathers:
			push_error("Missing OpImageQueryLevels or OpImageGather")
		print("Gather instructions ", gathers)
	if label == "queries":
		print("LOD queries ", lod_queries)
		for op in [104, 105, 107]:
			if not opcodes.has(op):
				push_error("Missing native image query %d" % op)
	if label == "branches":
		print("Logical pair ", opcodes.has(166) and opcodes.has(167))
	if label == "circular_filter":
		print("Circular filter loop ", opcodes.has(246)) # OpLoopMerge
	if label == "volatile_atomics" and not volatile_binding:
		push_error("Lost volatile storage buffer decoration")
	if label == "coherent_depth" and (coherent_bindings != 1 or volatile_binding or not opcodes.has(239)):
		push_error("Expected one coherent buffer with OpAtomicUMax")
	if label == "invocations":
		if not opcodes.has(5380) or not opcodes.has(4416) or opcodes.has(252):
			push_error("Missing demotion or termination")
		if not volatile_binding and volatile_loads < 2:
			push_error("HelperInvocation must be re-read after demotion")
		if opcodes.has(5381) and not extensions.has("SPV_EXT_demote_to_helper_invocation"):
			push_error("OpIsHelperInvocationEXT is not part of SPIR-V 1.6 and needs its extension")
	if label == "null_init":
		for storage in [4, 6]: # Workgroup and Private. Local slots can become SSA values.
			if not null_storage.has(storage):
				push_error("Lost null initializer in storage class %d" % storage)
	if label == "loop_controls":
		loop_merges.sort()
		# Unroll, DontUnroll and DependencyLength to PartialCount with literals.
		if loop_merges != [[1], [2], [2], [504, 4, 2, 16, 2, 1, 4]]:
			push_error("Wrong loop controls %s" % [loop_merges])
	if label == "integer_dots":
		for op in range(4450, 4456): # Signed, unsigned and mixed, with and without saturation.
			if not opcodes.has(op):
				push_error("Missing integer dot opcode %d" % op)
		for cap in range(6016, 6020): # All, 4x8, packed 4x8 and DotProduct.
			if not capabilities.has(cap):
				push_error("Missing integer dot capability %d" % cap)
	if label in ["subpass", "subpass_ms"]:
		if attachment != 3 or not opcodes.has(98) or read_sample != (label == "subpass_ms"):
			push_error("Wrong input attachment or sample in " + label)
		if not opcodes.has(27):
			push_error("Lost unused combined sampler")
	if label in ["narrow_storage", "storage_only"]:
		if not capabilities.has(4433) or not capabilities.has(4448):
			push_error("Missing narrow storage capabilities")
		if label == "storage_only" and (capabilities.has(9) or capabilities.has(22) or capabilities.has(39)):
			push_error("Storage alone should not require narrow arithmetic")
		if label == "narrow_storage" and (not strides.has(1) or not strides.has(2) or not strides.has(32)):
			push_error("Incorrect narrow array strides")
	if label == "fragment":
		# SPIR-V 1.6 demotes discarded fragments to helper invocations.
		if words[1] == 0x10600 and (not opcodes.has(5380) or opcodes.has(252)):
			push_error("Expected OpDemoteToHelperInvocation for discard")
		for op in [148, 212, 215]: # OpDot, OpFwidthFine, OpFwidthCoarse
			if not opcodes.has(op):
				push_error("Missing native fragment opcode %d" % op)
	if label == "mixed_images":
		if coherent_bindings < 2:
			push_error("Missing coherent image decorations")
		for op in [60, 98, 99, 104, 234, 241]: # Texel pointer, read, write, size, atomic add and OR.
			if not opcodes.has(op):
				push_error("Missing mixed image opcode %d" % op)
	if label in ["atomics", "image_atomics"]:
		# Exchange, compare-exchange, signed/unsigned min and max, and, xor.
		var required := [229, 230, 236, 238, 240, 242] if label == "atomics" else [60, 229, 230, 234, 237, 239, 240, 241, 242]
		for op in required:
			if not opcodes.has(op):
				push_error("Missing native atomic opcode %d for %s" % [op, label])
	if label == "subgroups":
		for op in [333, 334, 335, 336, 337, 338, 339, 340, 341, 342, 343, 344, 345, 346, 347, 348, 349, 351, 365, 366]:
			if not opcodes.has(op):
				push_error("Missing native subgroup opcode %d" % op)
	if label == "native_ops":
		# Transpose, mod, scalar/vector/matrix products, tests and bit fields.
		for core in [79, 80, 84, 141, 142, 143, 144, 145, 146, 147, 149, 150, 151, 152, 154, 155, 156, 157, 201, 202, 203]:
			if not opcodes.has(core):
				push_error("Missing SPIR-V opcode %d" % core)
		# GLSL.std.450 sign, angles, hyperbolics, determinant, inverse, min,
		# max, clamp, split results, normalized packing and geometric functions.
		for ext in [6, 7, 11, 12, 19, 20, 21, 22, 23, 24, 33, 34, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 52, 53, 54, 55, 56, 57, 60, 61, 63, 64, 70, 72]:
			if not extended.has(ext):
				push_error("Missing GLSL.std.450 operation %d" % ext)
	if label == "structures":
		for stride in [4, 12, 16, 96, 128, 464]:
			if not strides.has(stride):
				push_error("Missing ArrayStride %d in %s" % [stride, strides])
	print(label, " generator=", words[2] >> 16, " arithmetic=", arithmetic, " switches=", switches)

func draw_triangle(rd: RenderingDevice, fragment: String, label: String, input: RDUniform = null, params := PackedByteArray()) -> PackedByteArray:
	var source := RDShaderSource.new()
	source.source_vertex = VERTEX
	source.source_fragment = fragment
	var code := rd.shader_compile_spirv_from_source(source, false)
	if code.compile_error_vertex or code.compile_error_fragment:
		push_error(code.compile_error_vertex + code.compile_error_fragment)
		return PackedByteArray()
	inspect_stage("vertex", code.bytecode_vertex)
	inspect_stage(label, code.bytecode_fragment)
	var shader := rd.shader_create_from_spirv(code)
	var fmt := RDTextureFormat.new()
	fmt.format = RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM
	fmt.width = 128
	fmt.height = 64
	fmt.usage_bits = RenderingDevice.TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	var tex := rd.texture_create(fmt, RDTextureView.new())
	var fb := rd.framebuffer_create([tex])
	var blend := RDPipelineColorBlendState.new()
	blend.attachments = [RDPipelineColorBlendStateAttachment.new()]
	var pipeline := rd.render_pipeline_create(shader, rd.framebuffer_get_format(fb),
		RenderingDevice.INVALID_ID, RenderingDevice.RENDER_PRIMITIVE_TRIANGLES,
		RDPipelineRasterizationState.new(), RDPipelineMultisampleState.new(),
		RDPipelineDepthStencilState.new(), blend)
	var uniforms := rd.uniform_set_create([input], shader, 0) if input else RID()
	var commands := rd.draw_list_begin(fb, RenderingDevice.DRAW_CLEAR_COLOR_0, [Color.BLACK])
	rd.draw_list_bind_render_pipeline(commands, pipeline)
	if uniforms.is_valid():
		rd.draw_list_bind_uniform_set(commands, uniforms, 0)
	if not params.is_empty():
		rd.draw_list_set_push_constant(commands, params, params.size())
	rd.draw_list_draw(commands, false, 1, 3)
	rd.draw_list_end()
	rd.submit()
	rd.sync()
	var pixels := rd.texture_get_data(tex, 0)
	if uniforms.is_valid():
		rd.free_rid(uniforms)
	for rid in [pipeline, fb, tex, shader]:
		rd.free_rid(rid)
	return pixels

func render(rd: RenderingDevice):
	var pixels := draw_triangle(rd, FRAGMENT, "fragment")
	if pixels.size() != 128 * 64 * 4 or pixels[127 * 4] - pixels[0] < 160:
		push_error("Invalid gradient")
	else:
		for x in range(128):
			var black := pixels.decode_u32(x * 4) == 0xff000000
			if black != (x >= 48 and x < 80):
				push_error("Wrong discard mask at column %d" % x)
				break
	print("Triangle ", pixels.hex_encode().sha256_text())

func check_shared_exits(rd: RenderingDevice):
	# SimplifyCFG can give the outer and inner conditionals the same exit.
	# Check all four paths, including both paths that keep the default.
	var pixels := draw_triangle(rd, """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
float shared_exit_curve(float x) { return sin(x) * cos(2.0 * x); }
void main() {
    float v = 0.125;
    if (uv.x >= 0.25) {
        if (uv.x < 0.5) {
            v = shared_exit_curve(uv.x);
        } else if (uv.x >= 0.75) {
            v = 1.0 - shared_exit_curve(1.0 - uv.x);
        }
    }
    color = vec4(v, 0.0, 0.0, 1.0);
}
""", "shared_exits")
	if pixels.size() != 128 * 64 * 4:
		push_error("Missing nested branch readback")
		return
	for x in range(128):
		var u := (x + 0.5) / 128.0
		var expected := 0.125
		if x >= 32 and x < 64:
			expected = sin(u) * cos(2.0 * u)
		elif x >= 96:
			expected = 1.0 - sin(1.0 - u) * cos(2.0 * (1.0 - u))
		if absf(float(pixels[x * 4]) - 255.0 * expected) > 1.0:
			push_error("Incorrect nested branch at column %d" % x)
			break

func check_circular_filter(rd: RenderingDevice):
	# A constant angular step can fold during full unrolling. Keep a
	# separate dynamic angle to check the nonconstant operations as well.
	var pixels := draw_triangle(rd, """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main() {
    float sum = 0.0;
    for (int i = 0; i < 8; ++i) {
        float a = float(i) * 0.7853981634;
        sum += abs(dot(vec2(cos(a), sin(a)), vec2(uv.x, 0.0)));
    }
    color = vec4(sum * 0.2, sin(uv.y), cos(uv.y), 1.0);
}
""", "circular_filter")
	if pixels.size() != 128 * 64 * 4:
		push_error("Missing circular filter readback")
		return
	for x in range(128):
		var expected := 255.0 * (x + 0.5) / 128.0 * 0.2 * (2.0 + 2.0 * sqrt(2.0))
		if absf(float(pixels[x * 4]) - expected) > 1.0:
			push_error("Incorrect circular filter sum at column %d" % x)
			break

func check_cached_samples(rd: RenderingDevice):
	# A stopped tap keeps its coordinate while the other one continues.
	# Each red texel has a distinct value to catch stale or shifted reads.
	var fragment := """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D tex;
vec4 taps_valid(vec2 p) {
    if (p.x < 0.125) return vec4(0.0, 0.0, 0.0, 1.0);
    vec2 delta = vec2(0.0625, 0.0);
    vec2 q = p + delta;
    float a = textureLod(tex, p, 0.0).r;
    float b = textureLod(tex, q, 0.0).r;
    bool left = a >= 0.5;
    bool right = b >= 0.5;
    if (!left) p -= delta;
    if (!right) q += delta;
    for (int i = 1; i < 5; i++) {
        if (!left) a = textureLod(tex, p, 0.0).r;
        if (!right) b = textureLod(tex, q, 0.0).r;
        left = a >= 0.5;
        right = b >= 0.5;
        if (!left) p -= delta;
        if (!right) q += delta;
        if (left && right) break;
    }
    return vec4(a, b, 0.0, 1.0);
}
void main() { color = taps_valid(uv); }
"""
	var values := PackedByteArray([159, 11, 12, 13, 184, 197, 16, 17, 18, 19, 20, 21, 22, 23, 218, 249])
	var fmt := RDTextureFormat.new()
	fmt.format = RenderingDevice.DATA_FORMAT_R8_UNORM
	fmt.width = values.size()
	fmt.height = 1
	fmt.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT
	var image := rd.texture_create(fmt, RDTextureView.new(), [values])
	var sampler := rd.sampler_create(RDSamplerState.new())
	var input := RDUniform.new()
	input.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
	input.binding = 0
	input.add_id(sampler)
	input.add_id(image)
	var pixels := draw_triangle(rd, fragment, "taps_valid", input)
	for x in range(128):
		var expected := 0xff000000
		if x >= 16:
			for side in range(2):
				var pos: int = (x >> 3) + side
				for step in range(5):
					var v := values[clampi(pos, 0, 15)]
					if v >= 128 or step == 4:
						expected |= v << (side * 8)
						break
					pos += 2 * side - 1
		if pixels.decode_u32(x * 4) != expected:
			push_error("Wrong filtered texel at column %d" % x)
			break
	print("Filter pixels ", pixels.hex_encode().sha256_text())

	# The unused threshold would change the stopping point if a typed field
	# were lost when InstCombine canonicalizes constant pointer arithmetic.
	var block := fragment.replace("vec4 taps_valid(vec2 p)", """
layout(push_constant, std430) uniform Params {
    float thresholds[1];
    float cutoff;
    float low;
    float high;
} pc;
vec4 taps_valid(vec2 p)""").replace("void main() { color = taps_valid(uv); }", """
void main() {
    if (uv.x < pc.low) { color = vec4(0.0); return; }
    if (uv.x > pc.high) { color = vec4(1.0); return; }
    color = taps_valid(uv);
}""")
	var direct := block.replace("taps_valid", "taps_direct").replace(">= 0.5", ">= pc.cutoff")
	var nested := block.replace("taps_valid", "taps_nested").replace(">= 0.5", ">= pc.thresholds[0]")
	var params := PackedFloat32Array([0.95, 0.5, 0.0, 1.0]).to_byte_array()
	if draw_triangle(rd, direct, "taps_direct", input, params) != pixels:
		push_error("Direct push constant field changed filter results")
	params = PackedFloat32Array([0.5, 0.95, 0.0, 1.0]).to_byte_array()
	if draw_triangle(rd, nested, "taps_nested", input, params) != pixels:
		push_error("Nested push constant field changed filter results")
	rd.free_rid(sampler)
	rd.free_rid(image)

	# In each variant at least one of the two reads must remain conditional.
	var variants := {
		"guard": fragment.replace("\n    if (!left) p -=", "\n    if (!right) p -="),
		"backedge": fragment.replace("\n        if (!left) p -=", "\n        if (!right) p -="),
		"seed": fragment.replace("float a = textureLod(tex, p, 0.0).r", "float a = textureLod(tex, p, 0.0).g"),
		"coordinate": fragment.replace("float a = textureLod(tex, p,", "float a = textureLod(tex, q,"),
		"level": fragment.replace("if (!left) a = textureLod(tex, p, 0.0)", "if (!left) a = textureLod(tex, p, 1.0)"),
		"implicit": fragment.replace("textureLod(tex, p, 0.0)", "texture(tex, p)"),
		"effect": fragment.replace("if (!left) a = textureLod(tex, p, 0.0).r;", "if (!left) { a = textureLod(tex, p, 0.0).r; q += delta; }"),
		"write": fragment.replace("void main() {", """
layout(set = 0, binding = 1, rgba8) uniform writeonly image2D dst;
void main() { imageStore(dst, ivec2(gl_FragCoord.xy), vec4(1.0));"""),
	}
	var source := RDShaderSource.new()
	for name in variants:
		var label := "taps_" + str(name)
		if variants[name] == fragment:
			push_error("Missing test variant " + label)
		source.source_fragment = variants[name].replace("taps_valid", label)
		var code := rd.shader_compile_spirv_from_source(source, false)
		inspect_stage(label, code.bytecode_fragment)

func dispatch(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = COMPUTE
	var code := rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("compute", code.bytecode_compute)
	var shader := rd.shader_create_from_spirv(code)
	var increment := RDPipelineSpecializationConstant.new()
	increment.constant_id = 0
	increment.value = 11
	var pipeline := rd.compute_pipeline_create(shader, [increment])
	var data := PackedInt32Array(range(4096))
	var buffer := rd.storage_buffer_create(data.size() * 4, data.to_byte_array())
	var uniform := RDUniform.new()
	uniform.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	uniform.binding = 0
	uniform.add_id(buffer)
	var bindings := rd.uniform_set_create([uniform], shader, 0)
	var commands := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(commands, pipeline)
	rd.compute_list_bind_uniform_set(commands, bindings, 0)
	var params := PackedInt32Array([1, 2, 7, 3]).to_byte_array()
	# std430 gives each mat3 column a 16-byte stride.
	params.append_array(PackedFloat32Array([1, 2, 3, 0, 4, 5, 6, 0, 7, 8, 9, 0]).to_byte_array())
	rd.compute_list_set_push_constant(commands, params, params.size())
	rd.compute_list_dispatch(commands, data.size() >> 6, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var result := rd.buffer_get_data(buffer).to_int32_array()
	for i in data.size():
		var value := i + 36
		for j in range(i & 7):
			if j == 3:
				continue
			match value & 3:
				0: value += 11
				1: value ^= 15
				2: value *= 3
				_: value -= 1
		if result[i] != value:
			push_error("Mismatch at %d, got %d expected %d" % [i, result[i], value])
			break
	print("Compute values ", result.size())
	for rid in [bindings, pipeline, buffer, shader]:
		rd.free_rid(rid)

func check_native_ops(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x = 8) in;
layout(set = 0, binding = 0, std430) buffer Results { float values[]; } result;
// SimplifyCFG can form a switch from the comparisons. Exercise both
// the synthesized switch and an explicit switch mixed with early returns.
float select_mode(uint mode, float x) {
    if (mode == 0u) return x;
    x = abs(x);
    if (mode == 1u) return x + 1.0;
    if (mode == 2u) return x * 2.0;
    if (mode == 3u) return x - 3.0;
    return x * x;
}
float with_switch(uint mode, float x) {
    if (mode >= 6u) return -x;
    if (mode == 0u) return x;
    switch (mode) {
        case 1u: x += 2.0; break;
        case 2u: x *= 3.0; break;
        case 3u: x -= 1.0; break;
        default: x += 4.0; break;
    }
    return x + 1.0;
}
void main() {
    uint i = gl_LocalInvocationIndex;
    uint b = i * 35u;
    float x = float(i) - 4.25;
    int k = int(i) - 4;
    vec2 v = vec2(x, -x);
    result.values[b] = min(x, 1.0) + max(x, -2.0) + clamp(v, -1.0, 1.0).y;
    result.values[b+1u] = float(min(k, 2) + max(k, -1) + clamp(k, -2, 2));
    result.values[b+2u] = float(min(i, 2u) + max(i, 3u) + clamp(i, 2u, 5u));
    result.values[b+3u] = sign(x) + float(sign(k));
    result.values[b+4u] = mod(x, 3.0);
    float whole;
    float part = modf(x, whole);
    result.values[b+5u] = whole + 2.0 * part;
    int exponent;
    float mantissa = frexp(x, exponent);
    result.values[b+6u] = ldexp(mantissa, exponent);
    result.values[b+7u] = degrees(radians(x));
    result.values[b+8u] = sinh(asinh(x)) + cosh(acosh(abs(x) + 1.0)) + tanh(atanh(x * 0.125));
    result.values[b+9u] = (all(lessThan(v, vec2(3.0))) && any(greaterThan(v, vec2(1.0)))) ? 1.0 : 0.0;
    result.values[b+10u] = any(isnan(v)) || any(isinf(v)) ? 1.0 : 0.0;
    vec3 n = vec3(0, 0, 1);
    vec3 d = vec3(0, 0, sign(x));
    result.values[b+11u] = refract(d, n, 0.75).z + faceforward(n, d, n).z;
    vec4 sn = vec4(sign(x), 0.0, -1.0, 1.0);
    vec4 un = abs(sn);
    result.values[b+12u] = unpackSnorm4x8(packSnorm4x8(sn)).x + unpackUnorm4x8(packUnorm4x8(un)).x;
    result.values[b+13u] = unpackSnorm2x16(packSnorm2x16(sn.xy)).x + unpackUnorm2x16(packUnorm2x16(un.xy)).x;
    result.values[b+14u] = float(bitfieldInsert(0x10u, i, 1, 3));
    result.values[b+15u] = float(bitfieldExtract(i, 1, 2));
    result.values[b+16u] = float(bitfieldExtract(int(i), 0, 3));
    mat2x3 m = mat2x3(vec3(x, 1, 2), vec3(3, 4, 5));
    vec2 w = vec2(2, 1);
    result.values[b+17u] = (m * w).x;
    result.values[b+18u] = (vec3(2, 1, 1) * m).x;
    result.values[b+19u] = (transpose(m) * m)[0][1];
    result.values[b+20u] = (m * x)[1][1];
    result.values[b+21u] = (v * x).x;
    mat2 a = mat2(vec2(x, 1), vec2(0, 2));
    result.values[b+22u] = determinant(a);
    result.values[b+23u] = inverse(a)[0][1];
    mat2x3 outer = outerProduct(vec3(x, 2, 3), vec2(3, 5));
    result.values[b+24u] = outer[1][0];
    result.values[b+25u] = matrixCompMult(outer, m)[0][0];
    uint total = 0u;
    uint j;
    for (j = 0u; j < 5u; ++j) {
        total += j;
        if (j == i) break;
    }
    result.values[b+26u] = float(j * 10u + total);
    uint calls = 0u;
    bool ok = i < 4u && ++calls == 1u;
    result.values[b+27u] = float(calls) + (ok ? 1.0 : 0.0);
    uint carry, borrow;
    uint sum = uaddCarry(0xfffffffcu, i, carry);
    uint diff = usubBorrow(i, 4u, borrow);
    result.values[b+28u] = float(int(sum)) + float(carry) * 10.0;
    result.values[b+29u] = float(int(diff)) + float(borrow) * 10.0;
    uint high, low;
    int signed_high, signed_low;
    umulExtended(i * 65536u + 1u, 65537u, high, low);
    imulExtended(-int(i * 65536u + 1u), 65537, signed_high, signed_low);
    result.values[b+30u] = float(high * 10u + low);
    result.values[b+31u] = float(signed_high * 10 + signed_low);
    result.values[b+32u] = select_mode(i, x);
    result.values[b+33u] = with_switch(i, x);
    vec4 lanes = vec4(vec2(x, x + 1.0), x + 2.0, x + 3.0);
    lanes.yzx = lanes.zxy;
    lanes.wy += vec2(x, 2.0);
    lanes.wzyx = lanes.xyzw;
    result.values[b+34u] = dot(lanes, vec4(1.0, 2.0, 4.0, 8.0));
}
"""
	var result := single_buffer(rd, source, "native_ops", 8 * 35).to_float32_array()
	if result.size() != 8 * 35:
		return
	for i in 8:
		var x := float(i) - 4.25
		var k := i - 4
		var expected := [
			minf(x, 1.0) + maxf(x, -2.0) + clampf(-x, -1.0, 1.0),
			mini(k, 2) + maxi(k, -1) + clampi(k, -2, 2),
			mini(i, 2) + maxi(i, 3) + clampi(i, 2, 5),
			signf(x) + signi(k), fposmod(x, 3.0), x + fmod(x, 1.0), x, x,
			x + absf(x) + 1.0 + x * 0.125, float(absf(x) < 3.0 and absf(x) > 1.0),
			0.0, -1.0 - signf(x), signf(x) + 1.0, signf(x) + 1.0,
			16 + (i << 1), i >> 1, i if i < 4 else i - 8,
			2.0 * x + 3.0, 2.0 * x + 3.0, 3.0 * x + 14.0, 4.0 * x, x * x, 2.0 * x, -0.5 / x,
			5.0 * x, 3.0 * x * x, 10 * mini(i, 5) + [0, 1, 3, 6, 10, 10, 10, 10][i], 2.0 if i < 4 else 0.0,
			k + (10 if i >= 4 else 0), k + (10 if i < 4 else 0),
			(i + 1) * 65536 + 1 + i * 10, -(i + 1) * 65536 - 1 - (i + 1) * 10,
			[x, absf(x) + 1.0, absf(x) * 2.0, absf(x) - 3.0, x * x, x * x, x * x, x * x][i],
			[x, x + 3.0, x * 3.0 + 1.0, x, x + 5.0, x + 5.0, -x, -x][i],
			16.0 * x + 27.0,
		]
		for j in expected.size():
			var got := result[i * expected.size() + j]
			if not is_finite(got) or absf(got - expected[j]) > 0.001:
				push_error("Native operation %d lane %d returned %f, expected %f" % [j, i, got, expected[j]])
	print("Native operation values ", result.size())

func check_invocations(rd: RenderingDevice):
	var pixels := draw_triangle(rd, """
#version 450
#extension GL_EXT_demote_to_helper_invocation : require
#extension GL_EXT_terminate_invocation : require
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main() {
    bool initial = gl_HelperInvocation;
    if (uv.x < 0.25) demote;
    bool helper = helperInvocationEXT();
    if (uv.x > 0.75) terminateInvocation;
    color = initial || helper ? vec4(1,0,0,1) : vec4(0,1,0,1);
}
""", "invocations")
	if pixels.size() != 128 * 64 * 4:
		push_error("Missing invocation mask")
		return
	for i in range(128 * 64):
		var x := i % 128
		var expected := 0xff00ff00 if x >= 32 and x < 96 else 0xff000000
		if pixels.decode_u32(4 * i) != expected:
			push_error("Wrong invocation mask at pixel %d" % i)
			return
	print("Invocation pixels ", pixels.size() / 4)

func check_null_init(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
#extension GL_EXT_null_initializer : require
layout(local_size_x = 8) in;
struct State { int a; vec3 b; bool c; mat3 d; };
layout(set = 0, binding = 0, std430) buffer Data { int v[]; } null_init;
shared int counts[5] = {};
shared State group = {};
int table[4] = {};
void main() {
    uint i = gl_LocalInvocationIndex;
    State state = {};
    int x = {};
    bool y = {};
    vec3 z = {};
    // The buffer starts at zero, so no assignment below executes.
    if (null_init.v[i] != 0) { state.a = 1; state.d[1].y = 1.0; x = 1; y = true; z.y = 1.0; }
    atomicAdd(counts[i % 4u], 1);
    table[i % 4u] += int(i);
    barrier();
    null_init.v[i] = counts[i % 4u] + 10 * counts[4] + 100 * (table[0] + table[1] + table[2] + table[3])
            + 10000 * (group.a + int(group.b.z) + int(group.c) + int(group.d[2].x))
            + 100000 * (state.a + int(state.b.x) + int(state.c) + int(state.d[1].y) + x + int(y) + int(z.y));
}
"""
	var initial := PackedByteArray()
	initial.resize(32)
	var values := single_buffer(rd, source, "null_init", 8, initial).to_int32_array()
	if values != PackedInt32Array([2, 102, 202, 302, 402, 502, 602, 702]):
		push_error("Null initializer readback failed %s" % [values])
	print("Null initializer values ", values.size())

func check_loop_controls(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
#extension GL_EXT_control_flow_attributes : require
layout(local_size_x = 8) in;
layout(set = 0, binding = 0, std430) buffer Data { int v[]; } loop_controls;
void main() {
    int n = loop_controls.v[gl_LocalInvocationIndex], a = 0, b = 0, c = 0, d = 0;
    [[dont_unroll]] for (int j = 0; j < n; ++j) a += j;
    [[dont_unroll]] for (int j = 0; j < n; ++j) { if (b > 9) break; b += j; }
    [[unroll]] do { c += 2; } while (c < n);
    [[dependency_length(4), min_iterations(2), max_iterations(16), iteration_multiple(2), peel_count(1), partial_count(4)]]
    for (int j = 0; j < n; ++j) d += 2 * j;
    loop_controls.v[gl_LocalInvocationIndex] = a + 100 * b + 10000 * c + 1000000 * d;
}
"""
	var initial := PackedInt32Array()
	var expected := PackedInt32Array()
	for i in 8:
		# Honor the iteration bounds and the multiple promised to the driver.
		var n := 2 + 2 * i
		var a := n * (n - 1) / 2
		initial.append(n)
		expected.append(a + 100 * (a if a <= 9 else 10) + 10000 * n + 1000000 * 2 * a)
	var values := single_buffer(rd, source, "loop_controls", 8, initial.to_byte_array()).to_int32_array()
	if values != expected:
		push_error("Loop control readback failed %s, expected %s" % [values, expected])
	print("Loop control values ", values.size())

func check_integer_dots(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require
#extension GL_EXT_integer_dot_product : require
layout(local_size_x = 8) in;
layout(set = 0, binding = 0, std430) buffer Data { int v[]; } data;
void main() {
    int x = int(gl_LocalInvocationIndex) + 1;
    ivec4 a = ivec4(x,-2,3,-4), b = ivec4(-5,x,7,-2);
    uvec4 u = uvec4(uint(x),201u,7u,5u), v = uvec4(3u,2u,1u,uint(x));
    int pa = int(0xfc03fe00u | uint(x)), pb = int(0xfe0700fbu | (uint(x) << 8u));
    uint pu = 0x0507c900u | uint(x), pv = 0x00010203u | (uint(x) << 24u);
    uint i = gl_LocalInvocationIndex * 18u;
    data.v[i+0] = dotEXT(a,b);
    data.v[i+1] = int(dotEXT(u,v));
    data.v[i+2] = dotEXT(a,u);
    data.v[i+3] = dotEXT(u,a);
    data.v[i+4] = dotPacked4x8EXT(pa,pb);
    data.v[i+5] = int(dotPacked4x8EXT(pu,pv));
    data.v[i+6] = dotPacked4x8EXT(pa,pu);
    data.v[i+7] = dotPacked4x8EXT(pu,pa);
    data.v[i+8] = dotAccSatEXT(a,a,2147483640);
    data.v[i+9] = int(dotAccSatEXT(u,v,0xfffffff0u));
    data.v[i+10] = dotAccSatEXT(u,a,-2147483640);
    data.v[i+11] = dotPacked4x8AccSatEXT(pa,pa,2147483640);
    data.v[i+12] = int(dotPacked4x8AccSatEXT(pu,pv,0xfffffff0u));
    data.v[i+13] = dotPacked4x8AccSatEXT(pa,pu,-2147483640);
    data.v[i+14] = dotEXT(i16vec2(300,x),i16vec2(300,-1));
    data.v[i+15] = dotEXT(i8vec4(a),i8vec4(b));
    data.v[i+16] = int(dotEXT(u8vec4(u),u8vec4(v)));
    data.v[i+17] = dotEXT(u8vec3(u.xyz),i8vec3(a.xyz));
}
"""
	var expected := PackedInt32Array()
	for x in range(1, 9):
		var s := 29 - 7 * x
		var u := 8 * x + 409
		var m := x * x - 401
		expected.append_array(PackedInt32Array([s, u, m, m, s, u, m, m,
			2147483647, -1, -2147483648, 2147483647, -1, -2147483648, 90000 - x, s, u, m + 20]))
	var values := single_buffer(rd, source, "integer_dots", expected.size()).to_int32_array()
	if values != expected:
		push_error("Integer dot readback failed %s" % [values])
	print("Integer dot values ", values.size())

func check_subgroups(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_vote : require
#extension GL_KHR_shader_subgroup_ballot : require
#extension GL_KHR_shader_subgroup_arithmetic : require
#extension GL_KHR_shader_subgroup_shuffle : require
#extension GL_KHR_shader_subgroup_shuffle_relative : require
#extension GL_KHR_shader_subgroup_quad : require
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) buffer Results { uint values[]; } result;
void main() {
    uint i = gl_LocalInvocationIndex;
    uint lane = gl_SubgroupInvocationID;
    uvec4 mask = subgroupBallot(true);
    uint prefix = subgroupBallotExclusiveBitCount(mask);
    uint count = subgroupBallotBitCount(mask);
    uint after = subgroupBallotInclusiveBitCount(mask);
    uint start = subgroupBroadcastFirst(lane);
    uint first = subgroupBallotFindLSB(mask);
    uint last = subgroupBallotFindMSB(mask);
    uint one = subgroupElect() ? 1u : 0u;
    uint elections = subgroupAdd(one);
    bool every = subgroupAll(subgroupInverseBallot(mask));
    bool some = subgroupAny(lane == first);
    bool same = subgroupAllEqual(count);
    uint sum = subgroupExclusiveAdd(1u);
    uint product = subgroupMul(1u);
    uint before = subgroupExclusiveMul(1u);
    uint copy = subgroupShuffle(lane, lane);
    uint total = subgroupBroadcastFirst(subgroupAdd(1u));
    bool bit = subgroupBallotBitExtract(mask, lane);
    uint broadcast = subgroupBroadcast(lane, BROADCAST_LANE);
    uint quad = subgroupQuadSwapHorizontal(1u) + subgroupQuadSwapVertical(1u) + subgroupQuadSwapDiagonal(1u);
    bool equal_pair = subgroupAllEqual(uvec2(count, first));
    uint inclusive = subgroupInclusiveAdd(1u);
    uint inclusive_product = subgroupInclusiveMul(1u);
    uint across = subgroupShuffleXor(lane, 1u);
    uint up = subgroupShuffleUp(lane, 1u);
    uint down = subgroupShuffleDown(lane, 1u);
    uint leader = subgroupQuadBroadcast(lane, 0u);
    bool pass = every && some && same && bit && prefix == sum && after == prefix + 1u;
    pass = pass && start == first && lane <= last && count == total && count <= gl_SubgroupSize;
    pass = pass && elections == 1u && copy == lane && before == 1u && product == 1u && broadcast == BROADCAST_LANE && quad == 3u;
    pass = pass && equal_pair && inclusive == after && inclusive_product == 1u && across == (lane ^ 1u);
    pass = pass && (lane == first || up == lane - 1u) && (lane == last || down == lane + 1u);
    pass = pass && leader == (lane & ~3u);
    result.values[i] = pass ? 1u : 0u;
}
"""
	# SPIR-V 1.5 permits a dynamically uniform lane instead of a constant.
	var dynamic_lane := RenderingServer.get_current_rendering_driver_name() in ["metal", "d3d12"]
	source.source_compute = source.source_compute.replace("BROADCAST_LANE", "last" if dynamic_lane else "0u")
	var result := single_buffer(rd, source, "subgroups", 64).to_int32_array()
	if result.count(1) != 64:
		push_error("Subgroup readback failed %s" % [result])
	print("Subgroup values ", result.count(1))

func single_buffer(rd: RenderingDevice, source: RDShaderSource, label: String, size: int, initial := PackedByteArray()) -> PackedByteArray:
	var code := rd.shader_compile_spirv_from_source(source, false)
	if code.compile_error_compute:
		push_error(code.compile_error_compute)
		return PackedByteArray()
	inspect_stage(label, code.bytecode_compute)
	var shader := rd.shader_create_from_spirv(code)
	var pipeline := rd.compute_pipeline_create(shader)
	var buffer := rd.storage_buffer_create(size * 4, initial)
	var uniform := RDUniform.new()
	uniform.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	uniform.binding = 0
	uniform.add_id(buffer)
	var bindings := rd.uniform_set_create([uniform], shader, 0)
	var commands := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(commands, pipeline)
	rd.compute_list_bind_uniform_set(commands, bindings, 0)
	rd.compute_list_dispatch(commands, 1, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var result := rd.buffer_get_data(buffer)
	for rid in [bindings, pipeline, buffer, shader]:
		rd.free_rid(rid)
	return result

func check_subpass(rd: RenderingDevice):
	for ms in [false, true]:
		var source := RDShaderSource.new()
		source.source_fragment = """
#version 450
layout(input_attachment_index=3, set=1, binding=0) uniform subpassInput%s scene;
layout(set=0, binding=1) uniform sampler2D unused_texture;
layout(location=0) out vec4 color;
void main() { color = subpassLoad(scene%s); }
""" % ["MS" if ms else "", ", 1" if ms else ""]
		var code := rd.shader_compile_spirv_from_source(source, false)
		if code.compile_error_fragment:
			push_error(code.compile_error_fragment)
			return
		inspect_stage("subpass_ms" if ms else "subpass", code.bytecode_fragment)

func check_signed_images(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0, rg16i) uniform readonly iimage2D src;
layout(set = 0, binding = 1, rg16i) uniform writeonly iimage2D dst;
void main() {
    ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
    ivec4 value = imageLoad(src, pos);
    imageStore(dst, pos, value.x < 0 ? value : -value);
}
"""
	var code := rd.shader_compile_spirv_from_source(source, false)
	if code.compile_error_compute:
		push_error(code.compile_error_compute)
		return
	inspect_stage("signed_images", code.bytecode_compute)

func check_storage_only(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
#extension GL_EXT_shader_8bit_storage : require
#extension GL_EXT_shader_16bit_storage : require
layout(local_size_x = 1) in;
layout(set=0, binding=0, std430) buffer Data {
    uint8_t u; int8_t i; int16_t s; float16_t h; int total;
} data;
void main() {
    data.total = int(data.u) + int(data.i) + int(data.s) + int(float(data.h));
}
"""
	var bytes := PackedByteArray()
	bytes.resize(12)
	bytes.encode_u8(0, 245)
	bytes.encode_s8(1, -3)
	bytes.encode_s16(2, -5000)
	bytes.encode_half(4, 33.5)
	var result := single_buffer(rd, source, "storage_only", 3, bytes)
	if result.size() != 12 or result.decode_s32(8) != -4725:
		push_error("Storage-only readback failed")

func check_narrow_storage(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
#extension GL_EXT_shader_8bit_storage : require
#extension GL_EXT_shader_16bit_storage : require
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
layout(local_size_x = 8) in;
struct Item {
    u8vec3 rgb; int8_t delta;
    uint8_t count; uint16_t index;
    f16vec3 value; int16_t scale;
    uint8_t bytes[3]; int16_t weights[2];
    int total;
};
layout(set = 0, binding = 0, std430) buffer Data { Item items[]; } data;
void main() {
    uint i = gl_LocalInvocationIndex;
    u8vec3 rgb = data.items[i].rgb;
    f16vec3 v = data.items[i].value;
    f16mat3 m = f16mat3(mat3(float(i) + 1.0));
    f16vec3 scaled = transpose(m) * v;
    data.items[i].total = int(rgb.y) + int(data.items[i].delta) + int(data.items[i].count)
        + int(data.items[i].index) + int(v.z) + int(data.items[i].scale)
        + int(data.items[i].bytes[i%3u]) + int(data.items[i].weights[i%2u])
        + int(mat3(m)[2][2]);
    data.items[i].rgb = rgb.zyx;
    data.items[i].value = scaled * float16_t(2.0);
    data.items[i].delta = int8_t(-100 + int(i));
    data.items[i].weights[0] = int16_t(-900 + int(i));
}
"""
	var bytes := PackedByteArray()
	bytes.resize(8 * 32)
	for i in range(8):
		var offset := i * 32
		bytes.encode_u32(offset, 0xfd03c801)
		bytes.encode_u8(offset + 4, 240)
		bytes.encode_u16(offset + 6, 60000 + i)
		for j in range(3):
			bytes.encode_half(offset + 8 + 2 * j, i + j + 0.5)
			bytes.encode_u8(offset + 16 + j, 128 + j)
		bytes.encode_s16(offset + 14, -700)
		bytes.encode_s16(offset + 20, -45)
		bytes.encode_s16(offset + 22, -55)
	var result := single_buffer(rd, source, "narrow_storage", 64, bytes)
	for i in range(8):
		var offset := i * 32
		bytes.encode_u32(offset, 0x0001c803)
		bytes.encode_s8(offset + 3, -100 + i)
		for j in range(3):
			bytes.encode_half(offset + 8 + 2 * j, (2 * (i + j) + 1) * (i + 1))
		bytes.encode_s16(offset + 20, -900 + i)
		var total := 200 - 3 + 240 + 60000 + i + i + 2 - 700 + 128 + i % 3 - 45 - 10 * (i % 2)
		bytes.encode_s32(offset + 24, total + i + 1)
	if result != bytes:
		push_error("Narrow storage mismatch %s expected %s" % [result.hex_encode(), bytes.hex_encode()])
	print("Narrow storage bytes ", result.size())

func check_uniform_layout(rd: RenderingDevice):
	var engine := OS.get_environment("GODOT_LLVM_TEST_ENGINE")
	if engine.is_empty():
		engine = OS.get_executable_path().get_base_dir().get_base_dir()
	var include := FileAccess.get_file_as_string(engine.path_join("servers/rendering/renderer_rd/shaders/light_data_inc.glsl"))
	var start := include.find("struct DirectionalLightData {")
	var end := include.find("};", start)
	if start < 0 or end < 0:
		push_error("Missing DirectionalLightData in Godot source")
		return
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
%s
layout(local_size_x = 4) in;
struct Weights { uint values[2]; bool enabled; };
struct Light { vec3 direction; float energy; mat3 basis; Weights weights; vec2 tail; };
layout(set = 0, binding = 0, std140) uniform Lights {
    uint start;
    Light data[4];
    Weights extra;
} lights;
layout(push_constant, std430) uniform Params { Weights overrides; } params;
layout(set = 0, binding = 1, std430) buffer Results { uint values[]; } result;
layout(set = 0, binding = 2, std140) uniform DirectionalLights { DirectionalLightData data[8]; } sun;
layout(set = 0, binding = 3, std430) readonly buffer Input { Weights data[]; } input_weights;
layout(set = 0, binding = 4, std430) writeonly buffer Copies { Light data[]; } copies;
uint evaluate(Light light) {
    return uint(light.direction.z + light.energy + light.basis[1].y + light.tail.y)
        + (light.weights.enabled ? light.weights.values[1] : light.weights.values[0]);
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    uint j = (i + lights.start) & 3u;
    const Weights lookup[2] = Weights[2](Weights(uint[2](2u, 3u), false), Weights(uint[2](4u, 5u), true));
    Weights extra = lookup[i & 1u];
    copies.data[i] = lights.data[j];
    copies.data[i].weights.values[i & 1u] = 900u + i;
    result.values[i] = extra.values[uint(extra.enabled)] + evaluate(lights.data[j]) + uint(lights.data[i].energy)
        + lights.extra.values[i & 1u] + params.overrides.values[uint(params.overrides.enabled)]
        + input_weights.data[i].values[uint(input_weights.data[i].enabled)]
        + uint(sun.data[i + 4u].energy + sun.data[i].shadow_matrix4[2].x + sun.data[j].uv_scale4.y);
}
""" % include.substr(start, end - start + 2)
	var code := rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("structures", code.bytecode_compute)
	var shader := rd.shader_create_from_spirv(code)
	var pipeline := rd.compute_pipeline_create(shader)
	# std140 places data at byte 16. Each Light ends with 8 bytes of padding.
	var bytes := PackedByteArray()
	bytes.resize(16 + 4 * 128 + 48)
	bytes.fill(0x55)
	bytes.encode_u32(0, 1)
	for i in 4:
		var offset := 16 + i * 128
		bytes.encode_float(offset + 8, 10 + i)
		bytes.encode_float(offset + 12, 20 + i)
		bytes.encode_float(offset + 36, 30 + i)
		bytes.encode_u32(offset + 64, 40 + i)
		bytes.encode_u32(offset + 80, 50 + i)
		bytes.encode_u32(offset + 96, i & 1)
		bytes.encode_float(offset + 116, 60 + i)
	bytes.encode_u32(528, 70)
	bytes.encode_u32(544, 71)
	var ubo := rd.uniform_buffer_create(bytes.size(), bytes)
	var output := rd.storage_buffer_create(16)
	var lights := RDUniform.new()
	lights.uniform_type = RenderingDevice.UNIFORM_TYPE_UNIFORM_BUFFER
	lights.binding = 0
	lights.add_id(ubo)
	var results := RDUniform.new()
	results.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	results.binding = 1
	results.add_id(output)
	# Godot 4.8 DirectionalLightData has a 464-byte stride.
	var sun_data := PackedByteArray()
	sun_data.resize(8 * 464)
	for i in 8:
		sun_data.encode_float(464 * i + 12, 100 + i)
		sun_data.encode_float(464 * i + 400, 200 + i)
		sun_data.encode_float(464 * i + 460, 300 + i)
	var sun_buffer := rd.uniform_buffer_create(sun_data.size(), sun_data)
	var sun := RDUniform.new()
	sun.uniform_type = RenderingDevice.UNIFORM_TYPE_UNIFORM_BUFFER
	sun.binding = 2
	sun.add_id(sun_buffer)
	var weights := PackedInt32Array()
	for i in 4:
		weights.append_array(PackedInt32Array([90 + i, 100 + i, i & 1]))
	var input_buffer := rd.storage_buffer_create(weights.size() * 4, weights.to_byte_array())
	var inputs := RDUniform.new()
	inputs.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	inputs.binding = 3
	inputs.add_id(input_buffer)
	var copy_buffer := rd.storage_buffer_create(4 * 96)
	var copies := RDUniform.new()
	copies.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	copies.binding = 4
	copies.add_id(copy_buffer)
	var bindings := rd.uniform_set_create([lights, results, sun, inputs, copies], shader, 0)
	var commands := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(commands, pipeline)
	rd.compute_list_bind_uniform_set(commands, bindings, 0)
	# The same Weights structure occupies only 12 bytes in std430.
	rd.compute_list_set_push_constant(commands, PackedInt32Array([80, 81, 1]).to_byte_array(), 12)
	rd.compute_list_dispatch(commands, 1, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var values := rd.buffer_get_data(output).to_int32_array()
	var copied := rd.buffer_get_data(copy_buffer)
	for i in 4:
		var j := (i + 1) & 3
		# The same Light has a 96-byte stride in std430. Ignore padding.
		var base := i * 96
		if copied.decode_float(base + 8) != 10 + j or copied.decode_float(base + 12) != 20 + j \
				or copied.decode_float(base + 36) != 30 + j or copied.decode_float(base + 84) != 60 + j \
				or copied.decode_u32(base + 64) != (900 + i if i % 2 == 0 else 40 + j) \
				or copied.decode_u32(base + 68) != (900 + i if i % 2 == 1 else 50 + j) \
				or copied.decode_u32(base + 72) != (j & 1):
			push_error("Unexpected std430 copy at index %d" % i)
		var expected := 160 + 5 * j + 10 * (j & 1) + 20 + i + 70 + (i & 1) + 81
		expected += 2 + 3 * (i & 1)
		expected += 90 + i + 10 * (i & 1)
		expected += 104 + i + 200 + i + 300 + j
		if values[i] != expected:
			push_error("Uniform index %d returned %d, expected %d" % [i, values[i], expected])
	print("Uniform values ", values)
	for rid in [bindings, pipeline, output, ubo, sun_buffer, input_buffer, copy_buffer, shader]:
		rd.free_rid(rid)

func check_textures(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x = 2) in;
layout(set = 0, binding = 0) uniform texture2DArray images[2];
layout(set = 0, binding = 1) uniform sampler nearest_sampler;
layout(set = 0, binding = 2, std430) buffer Results { uint count; uint values[]; } result;
layout(set = 0, binding = 3, rgba8) readonly uniform image2D src;
layout(set = 0, binding = 4, rgba8) writeonly uniform image2D dst;
layout(set = 0, binding = 5) uniform sampler2DArray combined_a;
layout(set = 0, binding = 6) uniform sampler2DArray combined_b;
shared vec4 cache[2];
float gather_combined(sampler2DArray t, uint layer) {
    return textureGather(t, vec3(0.5, 0.5, float(layer)), 0).x;
}
float sample_combined(sampler2DArray t, uint layer) {
    return textureLod(t, vec3(0.5, 0.5, float(layer)), 0.0).r;
}
float lookup(texture2DArray t, sampler s, uint layer) {
    return textureLod(sampler2DArray(t, s), vec3(0.5, 0.5, float(layer)), 0.0).r;
}
void main() {
    uint i = gl_LocalInvocationIndex;
    cache[i] = imageLoad(src, ivec2(i, 0));
    barrier();
    imageStore(dst, ivec2(i, 0), cache[1u - i].bgra);
    float a = lookup(images[0], nearest_sampler, i);
    float b = lookup(images[1], nearest_sampler, i);
    mat3 m = mat3(vec3(2.0, 0.0, 0.0), vec3(a, 2.0, 0.0), vec3(0.0, b, 1.0));
    vec3 v = inverse(m) * vec3(6.0, 4.0, 2.0);
    result.values[4u * i] = uint(a * 255.0 + 0.5);
    result.values[4u * i + 1u] = uint(b * 255.0 + 0.5);
    result.values[4u * i + 2u] = uint(v.x * 4.0 + 0.5);
    result.values[4u * i + 3u] = uint(determinant(m));
    result.values[8u + i] = uint(sample_combined(combined_a, i) * 255.0 + 0.5);
    result.values[10u + i] = uint(texelFetch(combined_b, ivec3(0, 0, i), 0).r * 255.0 + 0.5);
    result.values[12u + i] = uint(textureSize(combined_b, 0).z);
    vec3 coord = vec3(0.5, 0.5, float(i));
    result.values[14u + i] = uint(gather_combined(combined_a, i) * 255.0 + 0.5);
    result.values[16u + i] = uint(textureLodOffset(combined_b, coord, 0.0, ivec2(-1, 1)).r * 255.0 + 0.5);
    result.values[18u + i] = uint(textureQueryLevels(combined_a));
    result.values[20u + i] = uint(gather_combined(combined_a, 1u - i) * 255.0 + 0.5);
    atomicAdd(result.count, 1u);
}
"""
	var code := rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("textures", code.bytecode_compute)
	var shader := rd.shader_create_from_spirv(code)
	var pipeline := rd.compute_pipeline_create(shader)
	var fmt := RDTextureFormat.new()
	fmt.texture_type = RenderingDevice.TEXTURE_TYPE_2D_ARRAY
	fmt.format = RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM
	fmt.width = 1
	fmt.height = 1
	fmt.array_layers = 2
	fmt.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT
	var black := PackedByteArray([0, 0, 0, 255])
	var red := PackedByteArray([255, 0, 0, 255])
	var first := rd.texture_create(fmt, RDTextureView.new(), [black, red])
	var second := rd.texture_create(fmt, RDTextureView.new(), [red, black])
	var sampler := rd.sampler_create(RDSamplerState.new())
	var initial := PackedByteArray()
	initial.resize(23 * 4)
	initial.fill(0)
	var output := rd.storage_buffer_create(initial.size(), initial)
	var images := RDUniform.new()
	images.uniform_type = RenderingDevice.UNIFORM_TYPE_TEXTURE
	images.binding = 0
	images.add_id(first)
	images.add_id(second)
	var samplers := RDUniform.new()
	samplers.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER
	samplers.binding = 1
	samplers.add_id(sampler)
	var results := RDUniform.new()
	results.uniform_type = RenderingDevice.UNIFORM_TYPE_STORAGE_BUFFER
	results.binding = 2
	results.add_id(output)
	fmt.texture_type = RenderingDevice.TEXTURE_TYPE_2D
	fmt.width = 2
	fmt.array_layers = 1
	fmt.usage_bits = RenderingDevice.TEXTURE_USAGE_STORAGE_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	var pixels := PackedByteArray([255, 0, 0, 255, 0, 255, 0, 255])
	var src := rd.texture_create(fmt, RDTextureView.new(), [pixels])
	var dst := rd.texture_create(fmt, RDTextureView.new())
	var input_image := RDUniform.new()
	input_image.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
	input_image.binding = 3
	input_image.add_id(src)
	var output_image := RDUniform.new()
	output_image.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
	output_image.binding = 4
	output_image.add_id(dst)
	var uniforms := [images, samplers, results, input_image, output_image]
	for index in 2:
		var combined := RDUniform.new()
		combined.uniform_type = RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE
		combined.binding = 5 + index
		combined.add_id(sampler)
		combined.add_id(first if index == 0 else second)
		uniforms.append(combined)
	var bindings := rd.uniform_set_create(uniforms, shader, 0)
	var commands := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(commands, pipeline)
	rd.compute_list_bind_uniform_set(commands, bindings, 0)
	rd.compute_list_dispatch(commands, 1, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var values := rd.buffer_get_data(output).to_int32_array()
	if values != PackedInt32Array([2, 0, 255, 12, 4, 255, 0, 8, 4, 0, 255, 255, 0, 2, 2, 0, 255, 255, 0, 1, 1, 255, 0]):
		push_error("Incorrect texture array or inverse matrix result %s" % [values])
	var swapped := rd.texture_get_data(dst, 0)
	if swapped != PackedByteArray([0, 255, 0, 255, 0, 0, 255, 255]):
		push_error("Incorrect storage image result %s" % [swapped])
	print("Texture values ", values, " pixels ", swapped.hex_encode())
	for rid in [bindings, pipeline, output, sampler, first, second, src, dst, shader]:
		rd.free_rid(rid)

func check_branches(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x = 32) in;
layout(set = 0, binding = 0, std430) buffer Data { uint items[]; } data;
uint choose(uint x) {
    if (x == 0u) return 7u;
    switch (x & 3u) {
        case 0u: return x + 11u;
        case 1u: return x * 3u;
        case 2u: if (x < 6u) return 2u; break;
        default: return 17u;
    }
    return x + 19u;
}
uint delta(uint i) {
    if (i < 9u) return 3u;
    else if (i < 16u) return 5u;
    else if (i < 19u) return 7u;
    else return 11u;
}
uvec2 guarded(uint i) {
    if (i < 3u) return uvec2(0u);
    uint x = i * 7u;
    if ((x & 1u) != 0u) return uvec2(0u);
    x += 5u;
    if (x > 180u) return uvec2(0u);
    if (x % 3u == 0u) return uvec2(0u);
    return uvec2(x, i);
}
void main() {
    uint i = gl_LocalInvocationIndex;
    uvec2 pair = guarded(i);
    uint result = delta(i) + pair.x + pair.y;
    for (uint j = 0u; j < 5u; ++j) {
        if (j == (i & 3u)) continue;
        if (j == 3u) continue;
        result += choose(i + j);
    }
    bool a = i < 13u;
    bool b = (i & 1u) != 0u;
    bool c = i > 28u;
    bool enabled = (a && b) || c;
    // Exactly one of the two increments may run.
    uint count = 0u;
    bool first = a && (++count > 0u);
    bool second = a || (++count > 0u);
    data.items[i] = result + (enabled ? 512u : 0u) + (first ? 128u : 0u)
                      + (second ? 1024u : 0u) + count * 2048u;
}
"""
	var values := single_buffer(rd, source, "branches", 32).to_int32_array()
	if values.size() != 32:
		push_error("Missing branch results")
		return
	for i in range(32):
		var expected := 3 if i < 9 else (5 if i < 16 else (7 if i < 19 else 11))
		var guarded_x: int = i * 7 + 5
		if i >= 3 and i % 2 == 0 and guarded_x <= 180 and guarded_x % 3 != 0:
			expected += guarded_x + i
		for j in range(5):
			if j == (i & 3) or j == 3:
				continue
			var x: int = i + j
			match x & 3:
				0: expected += 7 if x == 0 else x + 11
				1: expected += x * 3
				2: expected += 2 if x < 6 else x + 19
				3: expected += 17
		expected += 512 if (i < 13 and (i & 1) != 0) or i > 28 else 0
		expected += 128 if i < 13 else 0
		expected += 1024 + 2048
		if values[i] != expected:
			push_error("Branch lane %d returned %d, expected %d" % [i, values[i], expected])
	print("Branch values ", values.size())

func check_int16(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require
layout(local_size_x = 8) in;
layout(set = 0, binding = 0, std430) buffer Data { int items[]; } data;
void main() {
    uint i = gl_LocalInvocationIndex;
    int16_t a = int16_t(i) - int16_t(4);
    uint16_t b = uint16_t(i);
    data.items[i] = int(max(a, int16_t(-2))) + int(min(b, uint16_t(3)));
    data.items[i + 8u] = int(clamp(a, int16_t(-1), int16_t(2))) + int(clamp(b, uint16_t(2), uint16_t(6)));
}
"""
	var values := single_buffer(rd, source, "int16", 16).to_int32_array()
	if values != PackedInt32Array([-2, -1, 0, 2, 3, 4, 5, 6, 1, 1, 1, 2, 4, 6, 8, 8]):
		push_error("Unexpected 16-bit min, max and clamp %s" % [values])
	print("16-bit values ", values.size())

func check_atomics(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x = 8) in;
layout(set = 0, binding = 0, std430) buffer Data { uint items[]; } data;
shared int low;
shared int high;
shared uint bits;
void main() {
    uint i = gl_LocalInvocationIndex;
    if (i == 0u) {
        low = 8;
        high = -9;
        bits = 0xffffffffu;
    }
    barrier();
    atomicMin(low, int(i) - 4);
    atomicMax(high, int(i) - 4);
    atomicAnd(bits, ~(1u << i));
    barrier();
    if (i == 0u) {
        data.items[0] = uint(low);
        data.items[1] = uint(high);
        data.items[2] = atomicCompSwap(bits, 0xffffff00u, 32u);
        data.items[7] = bits;
        atomicExchange(data.items[3], 12u);
        data.items[4] = atomicXor(data.items[3], 5u);
        data.items[5] = atomicCompSwap(data.items[3], 9u, 42u);
        data.items[6] = atomicCompSwap(data.items[3], 9u, 77u);
    }
}
"""
	var values := single_buffer(rd, source, "atomics", 8).to_int32_array()
	if values != PackedInt32Array([-4, 3, -256, 42, 12, 9, 42, 32]):
		push_error("Unexpected atomic buffer values %s" % [values])
	print("Atomic buffer values ", values)
	source.source_compute = """
#version 450
layout(local_size_x = 8) in;
layout(set = 0, binding = 0, std430) volatile buffer Counters { uint items[]; } counts;
void main() {
    atomicAdd(counts.items[0], 1u);
    atomicOr(counts.items[1], 1u << gl_LocalInvocationIndex);
}
"""
	var initial := PackedInt32Array([0, 0]).to_byte_array()
	var counters := single_buffer(rd, source, "volatile_atomics", 2, initial).to_int32_array()
	if counters != PackedInt32Array([8, 255]):
		push_error("Unexpected volatile atomic values %s" % [counters])
	# FSR 2 can use an SSBO for both reconstruction and clearing depth.
	# Each invocation owns one element and copies its result to a second.
	source.source_compute = """
#version 450
layout(local_size_x = 4) in;
layout(set = 0, binding = 0, std430) coherent buffer Depth { uint data[]; } depth;
void main() {
    uint i = gl_LocalInvocationIndex;
    depth.data[i] = 2u * i;
    atomicMax(depth.data[i], 3u);
    depth.data[4u + i] = depth.data[i] + 1u;
}
"""
	var depths := single_buffer(rd, source, "coherent_depth", 8).to_int32_array()
	if depths != PackedInt32Array([3, 3, 4, 6, 4, 4, 5, 7]):
		push_error("Unexpected coherent depth values %s" % [depths])

func check_forward_shaders(rd: RenderingDevice):
	# A counter used both as an atomic and as a regular storage image must
	# keep a single binding, even alongside a different texel pointer type.
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0, r32ui) coherent uniform uimage2D counter;
layout(set = 0, binding = 1, r32ui) restrict uniform uimage3D grid;
layout(set = 0, binding = 2, r16f) coherent uniform image2D mip;
layout(set = 0, binding = 3, r32ui) readonly uniform uimage2D inputs[2];
void main() {
    uint old = imageAtomicAdd(counter, ivec2(0), 1u);
    imageAtomicOr(grid, ivec3(0), old);
    imageStore(mip, ivec2(0), imageLoad(mip, ivec2(1)));
    imageStore(counter, imageSize(counter) - 1, imageLoad(inputs[1], ivec2(0)));
}
"""
	var code := rd.shader_compile_spirv_from_source(source, false)
	if code.compile_error_compute:
		push_error(code.compile_error_compute)
	inspect_stage("mixed_images", code.bytecode_compute)
	# Bypass the RenderingDevice cache and recompile across a binding change.
	var repeat := rd.shader_compile_spirv_from_source(source, false)
	if repeat.bytecode_compute != code.bytecode_compute:
		push_error("A repeated image shader changed SPIR-V")
	source.source_compute = source.source_compute.replace("binding = 3", "binding = 4")
	var changed := rd.shader_compile_spirv_from_source(source, false)
	if changed.compile_error_compute or changed.bytecode_compute == code.bytecode_compute:
		push_error("A changed image binding must produce different SPIR-V")
	# Exercise the zero-offset array member, a dynamically indexed local
	# vector array, and sequencing of side effects in the comma operator.
	source.source_compute = """
#version 450
layout(local_size_x = 4) in;
layout(set = 0, binding = 0, std430) buffer Data { uint items[]; } data;
struct Samples { uvec2 offsets[4]; uint bias; };
void main() {
    Samples table;
    uvec4 taps[4];
    uint i = gl_LocalInvocationIndex;
    for (uint j = 0u; j < 4u; j++) {
        table.offsets[j] = uvec2(j, j + 2u);
        taps[j] = uvec4(j * 3u);
    }
    uint lane = (table.bias = i + 1u, 3u - i);
    data.items[i] = taps[i].x + table.offsets[lane].y + table.bias;
}
"""
	var values := single_buffer(rd, source, "local_arrays", 4).to_int32_array()
	if values != PackedInt32Array([6, 9, 12, 15]):
		push_error("Unexpected indexed samples %s" % [values])

	# Forward+ scene data copies arrays with more than one ArrayStride
	# decoration into local values. Keep both indices dynamic and read back
	# a different vector lane from each copy.
	source.source_compute = """
#version 450
layout(local_size_x = 8) in;
struct Rows { uvec4 offsets[2][4]; };
layout(set = 0, binding = 0, std430) buffer Data { Rows table; uint items[8]; } data;
void main() {
    Rows local_table = data.table;
    uint i = gl_LocalInvocationIndex;
    uint column = i & 3u;
    data.items[i] = local_table.offsets[1u - (i >> 2u)][3u - column][column];
}
"""
	var indices := PackedInt32Array(range(40))
	var nested := single_buffer(rd, source, "nested_arrays", 40, indices.to_byte_array()).to_int32_array()
	if nested.slice(0, 32) != indices.slice(0, 32) or nested.slice(32) != PackedInt32Array([28, 25, 22, 19, 12, 9, 6, 3]):
		push_error("Unexpected nested array copy %s" % [nested])

func check_image_atomics(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
layout(local_size_x = 4) in;
layout(set = 0, binding = 0, r32ui) volatile uniform uimage3D counts;
void main() {
    uint i = gl_LocalInvocationIndex;
    float16_t a = float16_t(i) * float16_t(2.0) + float16_t(1.0);
    uint old = imageAtomicAdd(counts, ivec3(0), uint(a));
    imageAtomicOr(counts, ivec3(1, 0, 0), 1u << i);
    imageAtomicMin(counts, ivec3(2, 0, 0), i);
    imageAtomicMax(counts, ivec3(3, 0, 0), i);
    if (old == 0u) imageAtomicAdd(counts, ivec3(0, 0, 1), 1u);
    imageAtomicAnd(counts, ivec3(1, 0, 1), ~(1u << i));
    imageAtomicXor(counts, ivec3(2, 0, 1), 1u << i);
    if (i == 0u) {
        imageAtomicExchange(counts, ivec3(3, 0, 1), 1u);
        imageAtomicCompSwap(counts, ivec3(3, 0, 1), 1u, 42u);
    }
}
"""
	var code := rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("image_atomics", code.bytecode_compute)
	# Always check OpImageTexelPointer and the atomic instructions, even on
	# virtual Metal devices without atomic storage images.
	if not rd.texture_is_format_supported_for_usage(RenderingDevice.DATA_FORMAT_R32_UINT, RenderingDevice.TEXTURE_USAGE_STORAGE_ATOMIC_BIT):
		print("Atomic image SPIR-V only (R32_UINT storage atomics unsupported)")
		return
	var shader := rd.shader_create_from_spirv(code)
	var pipeline := rd.compute_pipeline_create(shader)
	var fmt := RDTextureFormat.new()
	fmt.texture_type = RenderingDevice.TEXTURE_TYPE_3D
	fmt.format = RenderingDevice.DATA_FORMAT_R32_UINT
	fmt.width = 4
	fmt.height = 1
	fmt.depth = 2
	fmt.usage_bits = RenderingDevice.TEXTURE_USAGE_STORAGE_BIT | RenderingDevice.TEXTURE_USAGE_STORAGE_ATOMIC_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT
	var image := rd.texture_create(fmt, RDTextureView.new(), [PackedInt32Array([0, 0, 9, 0, 0, 15, 0, 0]).to_byte_array()])
	var counts := RDUniform.new()
	counts.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
	counts.binding = 0
	counts.add_id(image)
	var bindings := rd.uniform_set_create([counts], shader, 0)
	var commands := rd.compute_list_begin()
	rd.compute_list_bind_compute_pipeline(commands, pipeline)
	rd.compute_list_bind_uniform_set(commands, bindings, 0)
	rd.compute_list_dispatch(commands, 1, 1, 1)
	rd.compute_list_end()
	rd.submit()
	rd.sync()
	var values := rd.texture_get_data(image, 0).to_int32_array()
	if values != PackedInt32Array([16, 15, 0, 3, 1, 0, 15, 42]):
		push_error("Unexpected atomic image values %s" % [values])
	print("Atomic image values ", values)
	for rid in [bindings, pipeline, image, shader]:
		rd.free_rid(rid)

func sampling(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_fragment = """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform texture2D tex;
layout(set = 0, binding = 1) uniform sampler smp;
void main() {
    color = texture(sampler2D(tex, smp), uv);
}
"""
	var code := rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("sampling", code.bytecode_fragment)
	source.source_fragment = """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D tex;
void main() { color = texture(tex, uv); }
"""
	code = rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("combined", code.bytecode_fragment)
	source.source_fragment = """
#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform texture2D tex;
layout(set = 0, binding = 1) uniform sampler smp;
layout(set = 0, binding = 2) uniform texture2DMS ms;
void main() {
    vec2 levels = textureQueryLod(sampler2D(tex, smp), uv);
    color = vec4(levels, float(textureSamples(ms)), float(textureSize(ms).x));
}
"""
	code = rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("queries", code.bytecode_fragment)
	source.source_fragment = """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform texture2D bias_tex;
layout(set = 0, binding = 1) uniform sampler smp;
void main() {
    color = texture(sampler2D(bias_tex, smp), vec2(uv.x > 0.5 ? uv.x : 1.0 - uv.x, uv.y), ceil(uv.y));
}
"""
	code = rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("biased_sample", code.bytecode_fragment)
	source.source_fragment = """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D graph_tex;
void main() {
    color = texture(graph_tex, uv) * texture(graph_tex, uv);
}
"""
	code = rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("material_graph", code.bytecode_fragment)
	source.source_fragment = """
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D alpha_tex;
void main() {
    color = vec4(vec4(texture(alpha_tex, uv).rgb, 1.0).a);
}
"""
	code = rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("constant_channel", code.bytecode_fragment)
	# Row-major matrices now use the same path in strict and normal mode.
	source.source_fragment = """
#version 450
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0, std140, row_major) uniform Data { mat4 transform; } data;
void main() { color = data.transform[1]; }
"""
	code = rd.shader_compile_spirv_from_source(source, false)
	inspect_stage("row_major", code.bytecode_fragment)

func check_tiled_compute(rd: RenderingDevice):
	var source := RDShaderSource.new()
	source.source_compute = """
#version 450
layout(local_size_x = 8) in;
layout(set = 0, binding = 0, std430) buffer Results { int values[]; } result;
shared int tiled_values[8];
void main() {
    int lane = int(gl_LocalInvocationIndex);
    int sum = 0;
    for (int i = 0; i < 16; ++i) {
        sum += i * lane;
    }
    tiled_values[lane] = sum;
    memoryBarrierShared();
    barrier();
    result.values[lane] = tiled_values[7 - lane];
}
"""
	var values := single_buffer(rd, source, "tiled_compute", 8).to_int32_array()
	if values != PackedInt32Array([840, 720, 600, 480, 360, 240, 120, 0]):
		push_error("Incorrect tiled workgroup values %s" % [values])

func check_ssa(rd: RenderingDevice):
	var shader := RDShaderSource.new()
	shader.source_compute = """
#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) buffer Data { uvec4 data[]; } d;
shared uvec4 tmp[64];
void update(in uint a, inout uint b, out uint c) {
    a += 11u;
    b += a;
    c = b + a;
}
void main() {
    uint i = gl_LocalInvocationID.x;
    uvec4 v = uvec4(i, i + 7u, 22u, 33u);
    v.xy = v.yx;
    uint n = 0u;
    bool a = i % 2u == 0u && (++n == 1u);
    bool b = i % 2u == 0u || (++n == 1u);
    uint k = 0u;
    for (uint j = 0u; j < i % 5u; j++) k += 2u;
    uint x = v.x;
    uint y;
    update(i, x, y);
    tmp[i] = uvec4(0u, 0u, 777u, 888u);
    tmp[i].xy = v.xy;
    barrier();
    d.data[i] = tmp[i];
    d.data[i].zw = uvec2(x + y + k, n + uint(a) + uint(b) + i);
}
"""
	var data := single_buffer(rd, shader, "runtime_ssa", 256).to_int32_array()
	for i in 64:
		var expected := PackedInt32Array([i + 7, i, 5 * i + 47 + 2 * (i % 5), i + 2 + int(i % 2 == 0)])
		if data.slice(4 * i, 4 * i + 4) != expected:
			push_error("Incorrect SSA values in lane %d" % i)
			return
	print("SSA lanes 64")
	shader.source_compute = """
#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) buffer Data { uvec4 data[]; } scf_values;
void main() {
    uint i = gl_LocalInvocationID.x;
    uint base = i + 3u;
    uint sum = i;
    for (int j = 0; j < 7; ++j) sum += base * base;
    uint a[2];
    a[0] = sum;
    a[1] = i;
    uint checks = 0u;
    for (uint j = 0u; j < i % 5u && ++checks < 4u; ++j) {
        if (j % 2u == 0u) a[0] += j + 1u;
        else a[0] *= 2u;
        a[1] += a[0];
    }
    uvec4 v = uvec4(sum, a[0], a[1], checks);
    v[i % 4u] += 17u;
    scf_values.data[i] = v;
}
"""
	data = single_buffer(rd, shader, "scf_values", 256).to_int32_array()
	for i in 64:
		var total := i + 7 * (i + 3) * (i + 3)
		var x := total
		var y := i
		for j in mini(i % 5, 3):
			x = x + j + 1 if j % 2 == 0 else x * 2
			y += x
		var expected := PackedInt32Array([total, x, y, i % 5])
		expected[i % 4] += 17
		if data.slice(4 * i, 4 * i + 4) != expected:
			push_error("Incorrect SCF values in lane %d" % i)
			return
	print("SCF lanes 64")
	# Cheap arms can run unconditionally. The guarded division and the
	# twelve-component product must stay in their branches.
	shader.source_compute = """
#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0, std430) buffer Data { uvec4 data[]; } select_values;
void main() {
    uint i = gl_LocalInvocationID.x;
    uint a = (i & 1u) == 0u ? i + 5u : i * 3u;
    uint b;
    if (i < 10u) b = 1u;
    else if (i < 20u) b = 2u;
    else if (i < 30u) b = i * 4u;
    else b = 3u;
    bool inside = i > 7u && i < 50u && (i & 3u) != 0u;
    bool edge = i == 0u || i == 63u;
    uvec3 v = uvec3(i, a, b);
    if (inside) v = v.zxy + 1u;
    uint q = 9u;
    if (i % 4u != 0u) q = 1000u / (i % 4u);
    uvec4 w = uvec4(i, a, b, q);
    if (edge) w = (w * w + w.wzyx) * w;
    select_values.data[i] = uvec4(v, 0u) + w;
}
"""
	data = single_buffer(rd, shader, "select_values", 256).to_int32_array()
	for i in 64:
		var a: int = i + 5 if i % 2 == 0 else i * 3
		var b: int = 1 if i < 10 else (2 if i < 20 else (i * 4 if i < 30 else 3))
		var v := [i, a, b, 0]
		if i > 7 and i < 50 and i % 4 != 0:
			v = [b + 1, i + 1, a + 1, 0]
		@warning_ignore("integer_division")
		var q: int = 1000 / (i % 4) if i % 4 != 0 else 9
		var w := [i, a, b, q]
		for j in 4:
			var x: int = w[j]
			if i == 0 or i == 63:
				x = (x * x + w[3 - j]) * x
			if data[4 * i + j] != v[j] + x:
				push_error("Incorrect selected values in lane %d" % i)
				return
	print("Select lanes 64")
	shader.source_compute = """
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0, std430) buffer Data { bvec4 flags; ivec4 values; } d;
void main() {
    d.flags = greaterThan(d.values, ivec4(0));
    d.flags.yz = d.flags.zy;
    d.values = mix(ivec4(2), ivec4(3), d.flags);
}
"""
	var initial := PackedInt32Array([0, 0, 0, 0, 7, -9, 3, 0]).to_byte_array()
	var result := single_buffer(rd, shader, "bool_layout", 8, initial).to_int32_array()
	if result != PackedInt32Array([1, 1, 0, 0, 3, 3, 2, 2]):
		push_error("Incorrect physical boolean vector %s" % [result])

func check_lowering(rd: RenderingDevice):
	# Compile-only. These features can require optional device capabilities.
	var fields := ""
	for i in 32:
		fields += "uint field%d; " % i
	var probes := {
		"large_input": """
struct Scene { %s vec4 unused[32]; };
layout(set=0, binding=0, std140) uniform Uniforms { Scene scene; } large_input;
layout(set=0, binding=1, std430) buffer Data { uint value; } result;
uint read_field(Scene scene) { return scene.field31; }
void main() { result.value = read_field(large_input.scene); }""" % fields,
		"ssa_choice": """
layout(set=0, binding=0, std430) buffer Data { uint a; uint b; uint c; } ssa_choice;
void main() {
    uint a = ssa_choice.a;
    uint b = ssa_choice.b;
    uint x;
    if (ssa_choice.c == 0u) x = a; else x = b;
    ssa_choice.c = x;
}""",
		"select_fused": """
layout(set=0, binding=0, std430) buffer Data { vec4 a; vec4 b; vec4 c; vec4 fused; vec4 exact; } select_fused;
void main() {
    vec4 a = select_fused.a, b = select_fused.b, c = select_fused.c;
    select_fused.fused = c.x > 0.0 ? a * b + c : a * c - b;
    precise vec4 x;
    if (c.y > 0.0) x = a * b + c; else x = a * c - b;
    select_fused.exact = x;
}""",
		"select_inputs": """
layout(push_constant, std430) uniform Push { vec4 tint; } push;
layout(set=0, binding=0, std140) uniform Params { vec4 color; uint mode; vec4 items[4]; } select_inputs;
layout(set=0, binding=1, std430) buffer Data { vec4 field; vec4 item; } result;
void main() {
    uint mode = select_inputs.mode;
    result.field = mode == 0u ? select_inputs.color : push.tint;
    result.item = mode == 1u ? select_inputs.items[1] : vec4(0.0);
}""",
		"ssa_values": """
layout(set=0, binding=0, std430) buffer Data {vec4 a; vec4 b;} ssa_values;
void main() {
    vec4 v = ssa_values.a;
    v.xy = v.yx;
    precise float z = v.x * v.y + v.z;
    ssa_values.a.w = z + (v + ssa_values.b)[int(ssa_values.b.x)];
}""",
		"ssa_merge": """
layout(set=0, binding=0, std430) buffer Data {vec4 a;} ssa_merge;
void main() {
    float x = ssa_merge.a.x;
    if (ssa_merge.a.y > 0.0) x += ssa_merge.a.z; else x *= 2.0;
    for (int j = 0; j < int(ssa_merge.a.z); ++j) x = 2.0 * x + 1.0;
    ssa_merge.a.w = x;
}""",
		"ssa_medium": """
layout(set=0, binding=0, std430) buffer Data {float x;} ssa_medium;
void main() { mediump float z = ssa_medium.x * 2.0; ssa_medium.x = z; }""",
		"scalar_block": """
#extension GL_EXT_scalar_block_layout : require
layout(set=0, binding=0, scalar) buffer Data {vec3 a; vec3 b;} scalar_block;
void main() { scalar_block.a.x = scalar_block.b.z; }""",
		"specialized": """
layout(local_size_x_id=5) in;
layout(constant_id=2) const int n = 4;
layout(set=0, binding=0, std430) buffer Data {uint a[n];} specialized;
void main() { specialized.a[0] = gl_WorkGroupSize.x; }""",
		"indexed_shadow": """
#extension GL_EXT_nonuniform_qualifier : require
layout(set=0, binding=0) uniform sampler2DShadow indexed_shadow[4];
layout(set=0, binding=1, std430) buffer Data {float v;} d;
void main() { d.v = textureLod(indexed_shadow[nonuniformEXT(gl_GlobalInvocationID.x % 4)], vec3(0), 0); }""",
		"atomic_ms": """
layout(set=0, binding=0, r32ui) uniform uimage2DMS atomic_ms;
void main() { imageAtomicAdd(atomic_ms, ivec2(0), 1, 2u); }""",
		"scoped_atomic": """
#extension GL_KHR_memory_scope_semantics : require
layout(set=0, binding=0, std430) buffer Data {uint a;} scoped_atomic;
shared uint counter;
void main() {
    atomicStore(counter, 1u, gl_ScopeWorkgroup, gl_StorageSemanticsShared, gl_SemanticsRelease);
    controlBarrier(gl_ScopeWorkgroup, gl_ScopeWorkgroup, gl_StorageSemanticsShared, gl_SemanticsAcquireRelease);
    uint v = atomicLoad(counter, gl_ScopeWorkgroup, gl_StorageSemanticsShared, gl_SemanticsAcquire);
    atomicAdd(scoped_atomic.a, v, gl_ScopeDevice, gl_StorageSemanticsBuffer, gl_SemanticsAcquireRelease);
    memoryBarrier(gl_ScopeWorkgroup, gl_StorageSemanticsBuffer, gl_SemanticsAcquire);
}""",
		"wide_int": """
#extension GL_ARB_gpu_shader_int64 : require
layout(set=0, binding=0, std430) buffer Data {int64_t a; uint64_t b;} wide_int;
void main() { wide_int.a /= 3l; wide_int.b /= 3ul; }""",
	}
	for label in probes:
		var shader := RDShaderSource.new()
		shader.source_compute = "#version 450\nlayout(local_size_x=1) in;\n" + probes[label]
		var code := rd.shader_compile_spirv_from_source(shader, false)
		if code.compile_error_compute:
			push_error(code.compile_error_compute)
			return
		inspect_stage(label, code.bytecode_compute)

func _initialize():
	var rd := RenderingServer.create_local_rendering_device()
	if rd == null or RenderingServer.get_video_adapter_type() == RenderingDevice.DEVICE_TYPE_CPU:
		push_error("Shader tests require a GPU rendering device")
		quit(1)
		return
	print("GPU driver=", RenderingServer.get_current_rendering_driver_name(),
			" renderer=", RenderingServer.get_current_rendering_method(), " device=", rd.get_device_name())
	render(rd)
	check_shared_exits(rd)
	check_circular_filter(rd)
	check_cached_samples(rd)
	dispatch(rd)
	check_native_ops(rd)
	check_tiled_compute(rd)
	check_ssa(rd)
	check_lowering(rd)
	check_null_init(rd)
	check_loop_controls(rd)
	if RenderingServer.get_current_rendering_driver_name() in ["metal", "vulkan"]:
		check_invocations(rd)
		check_integer_dots(rd)
	if RenderingServer.get_current_rendering_driver_name() == "metal":
		check_subpass(rd)
		check_storage_only(rd)
		check_narrow_storage(rd)
	elif RenderingServer.get_current_rendering_driver_name() == "vulkan":
		check_subpass(rd)
		check_signed_images(rd)
	if OS.get_environment("GODOT_LLVM_TEST_SUBGROUPS") == "1":
		check_subgroups(rd)
	check_uniform_layout(rd)
	check_textures(rd)
	check_branches(rd)
	check_int16(rd)
	check_atomics(rd)
	check_image_atomics(rd)
	check_forward_shaders(rd)
	sampling(rd)
	rd.free()
	var material := ShaderMaterial.new()
	material.shader = load("res://math.gdshader")
	var rect := ColorRect.new()
	rect.size = Vector2(128, 64)
	rect.material = material
	var viewport := SubViewport.new()
	viewport.size = Vector2i(128, 64)
	viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	root.add_child(viewport)
	viewport.add_child(rect)
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	var image := viewport.get_texture().get_image()
	if image.get_pixel(120, 52).r - image.get_pixel(10, 10).r < 0.5:
		push_error("Missing gradient")
		quit(1)
		return
	print("Rendered pixels ", image.get_data().hex_encode().sha256_text())
	quit()
