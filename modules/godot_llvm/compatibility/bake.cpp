#include "bake.h"
#include "../shader/profile.h"

#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/marshalls.h"
#include "core/os/os.h"
#include "drivers/gles3/shaders/canvas_occlusion.glsl.gen.h"
#include "drivers/gles3/shaders/canvas_sdf.glsl.gen.h"
#include "drivers/gles3/shaders/effects/copy.glsl.gen.h"
#include "drivers/gles3/shaders/effects/cubemap_filter.glsl.gen.h"
#include "drivers/gles3/shaders/effects/glow.glsl.gen.h"
#include "drivers/gles3/shaders/effects/post.glsl.gen.h"
#include "drivers/gles3/shaders/feed.glsl.gen.h"
#include "drivers/gles3/shaders/particles_copy.glsl.gen.h"
#include "drivers/gles3/shaders/skeleton.glsl.gen.h"
#include "drivers/gles3/storage/material_storage.h"
#include "editor/export/editor_export_preset.h"
#include "servers/rendering/shader_preprocessor.h"

#include <zstd.h>

namespace compatibility {
namespace {
// Portable captures use ShaderGLES3's common prologue. Change only the
// target-specific lines. All defines and shader code still enter the key.
String retarget(String stage, bool desktop, bool half) {
	const String samplers = "precision highp sampler2D;\nprecision highp samplerCube;\nprecision highp sampler2DArray;\nprecision highp sampler3D;\n";
	const String precision = "precision highp float;\nprecision highp int;\n";
	const String gl = "#version 330\n#define USE_GLES_OVER_GL\n";
	const String es = "#version 300 es\n";
	const String polyfill = "#define USE_HALF2FLOAT\n";
	if (stage.begins_with(gl)) {
		stage = stage.substr(gl.length());
	} else if (stage.begins_with(es)) {
		stage = stage.substr(es.length()).replace_first(precision + samplers, precision);
	} else {
		return {};
	}
	stage = stage.trim_prefix(polyfill);
	if (!desktop) {
		stage = stage.replace_first(precision, precision + samplers);
	}
	return (desktop ? gl : es) + (half ? polyfill : String()) + stage;
}

// Specialization defines end at the first blank line and unlit variants omit
// the light limit. The rest of the source is the same for one material.
String material_of(const String &fragment) {
	const int start = MAX(fragment.find("\n\n"), 0);
	const int limit = fragment.find("#define MAX_LIGHTS ", start);
	if (limit < 0) {
		return fragment.substr(start).sha256_text();
	}
	return (fragment.substr(start, limit - start) + fragment.substr(fragment.find("\n", limit) + 1)).sha256_text();
}

// Without a recorded session, look for 2D lights in scenes and scripts.
// A wrong guess costs size or falls back to Godot's GLSL at runtime.
bool uses_canvas_lights(const HashSet<String> &paths) {
	constexpr char name[] = "Light2D";
	constexpr int length = sizeof(name) - 1;
	for (const String &path : paths) {
		const String type = path.get_extension().to_lower();
		if (type != "tscn" && type != "tres" && type != "scn" && type != "res" && type != "gd" && type != "cs") {
			continue;
		}
		const Vector<uint8_t> data = FileAccess::get_file_as_bytes(path);
		if (data.size() >= 4 && memcmp(data.ptr(), "RSCC", 4) == 0) {
			return true; // Compressed resource.
		}
		for (int64_t i = 0; i + length <= data.size(); ++i) {
			const void *next = memchr(data.ptr() + i, name[0], data.size() - length + 1 - i);
			if (!next) {
				break;
			}
			i = (const uint8_t *)next - data.ptr();
			if (memcmp(next, name, length) == 0) {
				return true;
			}
		}
	}
	return false;
}

// A shader can appear in many materials and several specializations share
// one stage. Cache failures too, but never mix profiles or export sessions.
struct Baker {
	bool desktop;
	bool trace;
	HashMap<String, String> stages;
	bool lights = true;
	struct Pair {
		String key;
		String vertex;
		String fragment;
	};
	// Insertion order keeps the output reproducible.
	HashMap<String, LocalVector<Pair>> materials;
	uint32_t baked = 0;
	HashSet<String> seen;

	bool stage(const String &source, bool vertex, String &output) {
		const String key = (vertex ? "v" : "f") + source.sha256_text();
		if (const String *hit = stages.getptr(key)) {
			output = *hit;
		} else {
			String error;
			if (!translate(source, vertex, desktop, output, error)) {
				output = String();
				if (trace) {
					print_line("godot-llvm GLES3 fallback " + key + " " + error);
				}
			}
			stages.insert(key, output);
		}
		return !output.is_empty();
	}

	void pair(ShaderGLES3 &shader, RID version, int variant, uint64_t mask, const String &label) {
		String vs, fs;
		shader.get_bake_sources(version, variant, mask, vs, fs);
		limits(vs, fs, label);
	}

	void limits(const String &vs, const String &fs, const String &label) {
		sources(vs, fs, label);
		// RasterizerCanvasGLES3 chooses between these two limits based on
		// the device UBO size. Unlit variants omit the define altogether.
		const String large = "#define MAX_LIGHTS 256\n";
		const String compact = "#define MAX_LIGHTS 64\n";
		if (vs.contains(large) && fs.contains(large)) {
			sources(vs.replace_first(large, compact), fs.replace_first(large, compact), label);
		} else if (vs.contains(compact) && fs.contains(compact)) {
			sources(vs.replace_first(compact, large), fs.replace_first(compact, large), label);
		}
	}

	void sources(const String &vs, const String &fs, const String &label) {
		const String key = ShaderGLES3::baked_key(vs, fs);
		if (seen.has(key)) {
			return;
		}
		seen.insert(key);
		String vertex, fragment;
		if (!stage(vs, true, vertex) || !stage(fs, false, fragment)) {
			if (trace) {
				print_line("godot-llvm GLES3 skipped " + label + " " + key);
			}
			return;
		}
		materials[material_of(fs)].push_back({ key, vertex, fragment });
		++baked;
		if (trace) {
			print_line("godot-llvm GLES3 baked " + label + " " + key);
		}
	}

	void variants(ShaderGLES3 &shader, const String &label, std::initializer_list<uint64_t> masks,
			const ShaderCompiler::GeneratedCode &code = {}) {
		RID version = shader.version_create();
		shader.version_set_code(version, code.code, code.uniforms, code.stage_globals[ShaderCompiler::STAGE_VERTEX],
				code.stage_globals[ShaderCompiler::STAGE_FRAGMENT], code.defines, {});
		for (int i = 0; i < shader.get_variant_count(); ++i) {
			for (uint64_t mask : masks) {
				pair(shader, version, i, mask, label);
			}
		}
		shader.version_free(version);
	}

	template <typename Shader>
	void builtin(const String &label, bool half, std::initializer_list<uint64_t> masks = { 0 }, const String &defines = "") {
		Shader shader;
		shader.initialize_for_baking(defines, desktop, half);
		variants(shader, label, masks);
	}

	void canvas(CanvasShaderGLES3 &shader, const ShaderCompiler::GeneratedCode &code, const String &label) {
		using C = CanvasShaderGLES3;
		RID version = shader.version_create();
		shader.version_set_code(version, code.code, code.uniforms, code.stage_globals[ShaderCompiler::STAGE_VERTEX],
				code.stage_globals[ShaderCompiler::STAGE_FRAGMENT], code.defines, {});
		for (uint64_t command : { 0, int(C::USE_NINEPATCH), int(C::USE_PRIMITIVE), int(C::USE_ATTRIBUTES), int(C::USE_ATTRIBUTES | C::USE_INSTANCING) }) {
			pair(shader, version, C::MODE_DEFAULT, command | C::DISABLE_LIGHTING, label);
			if (!lights) {
				continue;
			}
			pair(shader, version, C::MODE_DEFAULT, command, label);
			pair(shader, version, C::MODE_DEFAULT, command | C::USE_RGBA_SHADOWS, label);
		}
		shader.version_free(version);
	}

	// See ShaderGLES3::BAKE_FILE for the layout.
	Vector<uint8_t> pack() const {
		constexpr uint32_t block_size = 512 << 10;
		LocalVector<uint8_t> sizes, index, blocks, raw;
		HashMap<String, uint32_t> offsets;
		uint32_t block_count = 0;
		const auto put = [](LocalVector<uint8_t> &out, uint32_t value) {
			uint8_t bytes[4];
			encode_uint32(value, bytes);
			for (uint8_t byte : bytes) {
				out.push_back(byte);
			}
		};
		const auto append = [](LocalVector<uint8_t> &out, const uint8_t *data, uint32_t size) {
			const uint32_t start = out.size();
			out.resize(start + size);
			memcpy(out.ptr() + start, data, size);
		};
		const auto flush = [&]() {
			if (raw.is_empty()) {
				return true;
			}
			LocalVector<uint8_t> packed;
			packed.resize(ZSTD_compressBound(raw.size()));
			const size_t size = ZSTD_compress(packed.ptr(), packed.size(), raw.ptr(), raw.size(), 19);
			ERR_FAIL_COND_V_MSG(ZSTD_isError(size), false, ZSTD_getErrorName(size));
			put(sizes, size);
			put(sizes, raw.size());
			append(blocks, packed.ptr(), size);
			raw.clear();
			offsets.clear();
			++block_count;
			return true;
		};
		const auto stage = [&](const String &source) {
			const CharString text = source.utf8();
			const uint32_t *hit = offsets.getptr(source);
			const uint32_t offset = hit ? *hit : raw.size();
			if (!hit) {
				offsets.insert(source, offset);
				append(raw, (const uint8_t *)text.get_data(), text.length());
			}
			put(index, offset);
			put(index, text.length());
		};
		for (const KeyValue<String, LocalVector<Pair>> &material : materials) {
			for (const Pair &pair : material.value) {
				if (raw.size() >= block_size && !flush()) {
					return {};
				}
				const Vector<uint8_t> key = pair.key.hex_decode();
				append(index, key.ptr(), key.size());
				put(index, block_count);
				stage(pair.vertex);
				stage(pair.fragment);
			}
		}
		if (!flush()) {
			return {};
		}
		LocalVector<uint8_t> body;
		put(body, block_count);
		put(body, baked);
		for (const LocalVector<uint8_t> *part : { &sizes, &index, &blocks }) {
			append(body, part->ptr(), part->size());
		}
		uint8_t hash[32];
		CryptoCore::sha256(body.ptr(), body.size(), hash);
		LocalVector<uint8_t> file;
		put(file, ShaderGLES3::BAKE_MAGIC);
		append(file, hash, sizeof(hash));
		append(file, body.ptr(), body.size());
		return Vector<uint8_t>(file);
	}

	Vector<uint8_t> finish(const String &selection) const {
		const Vector<uint8_t> file = baked ? pack() : Vector<uint8_t>();
		print_verbose(vformat("godot-llvm GLES3 baked %d/%d pairs for %s, %s, %d bytes", baked, seen.size(),
				desktop ? "GLSL 330" : "GLSL ES 300", selection, file.size()));
		return file;
	}
};
} // namespace

const char *const FILE_PATH = ShaderGLES3::BAKE_FILE;

Vector<uint8_t> bake(EditorExportPreset &preset, const String &os, const HashSet<String> &paths) {
	const auto &options = shader_profile::options();
	if (!options.enabled || !options.error.is_empty()) {
		return {};
	}
	const bool desktop = os != "android" && os != "web" && os != "ios";
	const bool half = os != "web";
	Baker baker{ desktop, OS::get_singleton()->get_environment("GODOT_LLVM_SHADER_TRACE") == "1" };
	const String profile = OS::get_singleton()->get_environment("GODOT_LLVM_GLES3_PROFILE");
	if (!profile.is_empty() && (!profile.is_absolute_path() || !DirAccess::dir_exists_absolute(profile))) {
		WARN_PRINT("GODOT_LLVM_GLES3_PROFILE must point to an existing absolute directory.");
	} else if (!profile.is_empty()) {
		PackedStringArray entries = DirAccess::get_files_at(profile);
		entries.sort();
		for (const String &entry : entries) {
			if (!entry.has_extension("glsl") || entry.get_basename().length() != 64) {
				continue;
			}
			const String file = FileAccess::get_file_as_string(profile.path_join(entry));
			const int header = file.find("\n");
			const String separator = ShaderGLES3::STAGE_SEPARATOR;
			const int split = file.find(separator);
			if (header <= 0 || split <= header) {
				continue;
			}
			const String vs = file.substr(header + 1, split - header - 1);
			const String fs = file.substr(split + separator.length());
			if (entry.get_basename() == ShaderGLES3::baked_key(vs, fs)) {
				const String vertex = retarget(vs, desktop, half);
				const String fragment = retarget(fs, desktop, half);
				if (!vertex.is_empty() && !fragment.is_empty()) {
					baker.limits(vertex, fragment, "profile/" + file.left(header));
				}
			}
		}
	}
	// The recorded session lists the variants that the game draws.
	if (baker.baked) {
		return baker.finish("recorded variants");
	}
	if (!profile.is_empty()) {
		WARN_PRINT("GODOT_LLVM_GLES3_PROFILE has no usable shaders. Baking common variants instead.");
	}
	baker.lights = uses_canvas_lights(paths);
	baker.builtin<CopyShaderGLES3>("copy", half, { 0, CopyShaderGLES3::CONVERT_LINEAR_TO_SRGB });
	baker.builtin<GlowShaderGLES3>("glow", half);
	baker.builtin<PostShaderGLES3>("post", half, { 0, PostShaderGLES3::USE_GLOW, PostShaderGLES3::USE_LUMINANCE_MULTIPLIER,
			PostShaderGLES3::USE_GLOW | PostShaderGLES3::USE_LUMINANCE_MULTIPLIER });
	const int ggx = preset.get_project_setting("rendering/reflections/sky_reflections/ggx_samples");
	baker.builtin<CubemapFilterShaderGLES3>("cubemap", half, { 0 }, "\n#define MAX_SAMPLE_COUNT " + itos(4 * ggx) + "\n");
	baker.builtin<CanvasSdfShaderGLES3>("canvas_sdf", half);
	baker.builtin<CanvasOcclusionShaderGLES3>("canvas_occlusion", half);
	baker.builtin<FeedShaderGLES3>("feed", half, { 0, FeedShaderGLES3::USE_EXTERNAL_SAMPLER });
	baker.builtin<ParticlesCopyShaderGLES3>("particles_copy", half, { 0, ParticlesCopyShaderGLES3::MODE_3D });
	using Bone = SkeletonShaderGLES3;
	constexpr uint64_t skin = Bone::USE_SKELETON | Bone::FINAL_PASS;
	constexpr uint64_t normals = Bone::USE_NORMAL | Bone::USE_TANGENT;
	baker.builtin<Bone>("skeleton", half, { skin, skin | Bone::MODE_2D, skin | Bone::USE_NORMAL, skin | normals,
			skin | normals | Bone::USE_EIGHT_WEIGHTS, Bone::USE_BLEND_SHAPES | normals, skin | Bone::USE_BLEND_SHAPES | normals });

	const bool force_vertex = preset.get_project_setting("rendering/shading/overrides/force_vertex_shading");
	const String defines = "#define GLOBAL_SHADER_UNIFORM_TEXTURE_WIDTH_SHIFT " + itos(GLES3::GlobalShaderUniforms::TEXTURE_WIDTH_SHIFT) + "\n";
	String scene_defines = defines;
	scene_defines += "\n#define MAX_LIGHT_DATA_STRUCTS " + itos(preset.get_project_setting("rendering/limits/opengl/max_renderable_lights")) + "\n";
	scene_defines += "\n#define MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS 8\n";
	scene_defines += "\n#define MAX_FORWARD_LIGHTS " + itos(preset.get_project_setting("rendering/limits/opengl/max_lights_per_object")) + "u\n";
	scene_defines += "\n#define MAX_ROUGHNESS_LOD 7.0\n";
	scene_defines += "\n#define MAX_DECALS " + itos(preset.get_project_setting("rendering/limits/opengl/max_decals")) + "\n";
	if (force_vertex) {
		scene_defines += "\n#define USE_VERTEX_LIGHTING\n";
	}
	if (!bool(preset.get_project_setting("rendering/reflections/specular_occlusion/enabled"))) {
		scene_defines += "\n#define SPECULAR_OCCLUSION_DISABLED\n";
	}

	ShaderCompiler compilers[RSE::SHADER_MAX];
	using Storage = GLES3::MaterialStorage;
	Storage::initialize_canvas_compiler(compilers[RSE::SHADER_CANVAS_ITEM]);
	Storage::initialize_scene_compiler(compilers[RSE::SHADER_SPATIAL], force_vertex, false,
			preset.get_project_setting("rendering/shading/overrides/force_lambert_over_burley"));
	Storage::initialize_particles_compiler(compilers[RSE::SHADER_PARTICLES]);
	Storage::initialize_sky_compiler(compilers[RSE::SHADER_SKY]);
	Storage::initialize_tex_blit_compiler(compilers[RSE::SHADER_TEXTURE_BLIT]);

	CanvasShaderGLES3 canvas;
	canvas.initialize_for_baking(defines + "#define MAX_LIGHTS 256\n", desktop, half);
	using Scene = SceneShaderGLES3;
	constexpr uint64_t base = Scene::DISABLE_REFLECTION_PROBE | Scene::USE_RADIANCE_MAP | Scene::BASE_PASS;
	Scene scene;
	scene.initialize_for_baking(scene_defines, desktop, half);
	SkyShaderGLES3 sky;
	sky.initialize_for_baking(defines + "\n#define MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS 4\n", desktop, half);
	ParticlesShaderGLES3 particles;
	particles.initialize_for_baking(defines, desktop, half);
	TexBlitShaderGLES3 blit;
	blit.initialize_for_baking(defines, desktop, half);
	baker.canvas(canvas, {}, "canvas");
	baker.variants(scene, "scene", { base | Scene::APPLY_TONEMAPPING });
	baker.variants(sky, "sky", { SkyShaderGLES3::USE_INVERTED_Y | SkyShaderGLES3::APPLY_TONEMAPPING });
	baker.variants(particles, "particles", { 0, ParticlesShaderGLES3::MODE_3D });
	PackedStringArray materials;
	for (const String &path : paths) {
		if (path.has_extension("gdshader")) {
			materials.push_back(path);
		}
	}
	materials.sort();
	for (const String &path : materials) {
		ShaderPreprocessor preprocessor;
		String source;
		if (preprocessor.preprocess(FileAccess::get_file_as_string(path), path, source) != OK) {
			continue;
		}
		const String type = ShaderLanguage::get_shader_type(source);
		RSE::ShaderMode mode;
		ShaderCompiler::IdentifierActions actions;
		if (type == "canvas_item" || type == "spatial") {
			mode = type == "canvas_item" ? RSE::SHADER_CANVAS_ITEM : RSE::SHADER_SPATIAL;
			actions.entry_point_stages["vertex"] = ShaderCompiler::STAGE_VERTEX;
			actions.entry_point_stages["fragment"] = ShaderCompiler::STAGE_FRAGMENT;
			actions.entry_point_stages["light"] = ShaderCompiler::STAGE_FRAGMENT;
		} else if (type == "sky") {
			mode = RSE::SHADER_SKY;
			actions.entry_point_stages["sky"] = ShaderCompiler::STAGE_FRAGMENT;
		} else if (type == "particles") {
			mode = RSE::SHADER_PARTICLES;
			actions.entry_point_stages["start"] = ShaderCompiler::STAGE_VERTEX;
			actions.entry_point_stages["process"] = ShaderCompiler::STAGE_VERTEX;
		} else if (type == "texture_blit") {
			mode = RSE::SHADER_TEXTURE_BLIT;
			actions.entry_point_stages["blit"] = ShaderCompiler::STAGE_FRAGMENT;
		} else {
			continue;
		}
		HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> uniforms;
		actions.uniforms = &uniforms;
		ShaderCompiler::GeneratedCode code;
		if (compilers[mode].compile(mode, source, &actions, path, code) != OK) {
			continue;
		}
		if (mode == RSE::SHADER_CANVAS_ITEM) {
			baker.canvas(canvas, code, path);
		} else if (mode == RSE::SHADER_SPATIAL) {
			baker.variants(scene, path, { base | Scene::APPLY_TONEMAPPING, base, Scene::RENDER_SHADOWS, Scene::RENDER_SHADOWS_LINEAR }, code);
		} else if (mode == RSE::SHADER_SKY) {
			using Sky = SkyShaderGLES3;
			baker.variants(sky, path, { 0, Sky::USE_INVERTED_Y, Sky::APPLY_TONEMAPPING, Sky::USE_INVERTED_Y | Sky::APPLY_TONEMAPPING,
					Sky::USE_HALF_RES_PASS, Sky::USE_QUARTER_RES_PASS }, code);
		} else if (mode == RSE::SHADER_PARTICLES) {
			uint64_t mask = 0;
			for (int i = 0; i < 6; ++i) {
				if (source.contains("USERDATA" + itos(i + 1))) {
					mask |= ParticlesShaderGLES3::USERDATA1_USED << i;
				}
			}
			baker.variants(particles, path, { mask, mask | ParticlesShaderGLES3::MODE_3D }, code);
		} else {
			baker.variants(blit, path, { 0, 1, 2, 3, 4, 5, 6, 7 }, code);
		}
	}
	return baker.finish(baker.lights ? "common variants" : "common variants without 2D lights");
}
} // namespace compatibility
