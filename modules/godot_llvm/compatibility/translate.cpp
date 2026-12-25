#include "bake.h"
#include "core/string/char_utils.h"

GODOT_GCC_WARNING_PUSH_AND_IGNORE("-Wshadow")
#include <glslang/MachineIndependent/localintermediate.h>
#include <glslang/Public/ResourceLimits.h>
#include <spirv_glsl.hpp>
GODOT_GCC_WARNING_POP

extern Error godot_llvm_shader(const glslang::TIntermediate &, std::vector<uint32_t> &, bool, String *, bool, bool);

namespace compatibility {
namespace {
constexpr const char *loose = "GodotLooseUniforms";

// glslang accumulates non-opaque OpenGL uniforms in a synthetic Vulkan
// block. Restore their original GL names, leaving real std140 blocks intact.
bool restore_uniforms(String &code, const glslang::TType &block) {
	const int pos = code.find("uniform GodotLooseUniforms\n");
	if (pos < 0) {
		return false;
	}
	const int start = code.rfind("\n", pos);
	const int open = code.find("{", pos);
	const String end = "} godotLoose;";
	const int close = code.find(end, open);
	if (start < 0 || open < 0 || close <= open) {
		return false;
	}
	String body = code.substr(close + end.length());
	String declarations;
	size_t index = 0;
	for (const String &line : code.substr(open + 1, close - open - 1).split("\n", false)) {
		const String field = line.strip_edges();
		if (!field.ends_with(";") || field.contains("layout") || index >= block.getStruct()->size()) {
			return false;
		}
		const auto &type = *(*block.getStruct())[index++].type;
		const String name = String::utf8(type.getFieldName().c_str());
		const int space = field.rfind(" ");
		const String emitted = field.substr(space + 1).get_slice("[", 0).trim_suffix(";");
		if (space < 0 || !emitted.is_valid_identifier() || !name.is_valid_identifier()) {
			return false;
		}
		// glslang represents a bool in a Vulkan UBO as uint. Godot sets
		// loose bool uniforms with glUniform1i, which cannot set a uint.
		const bool boolean = type.getBasicType() == glslang::EbtBool;
		if (boolean && (type.isArray() || type.isVector())) {
			return false;
		}
		String declaration = field.left(space + 1) + name + field.substr(space + 1 + emitted.length());
		if (boolean) {
			declaration = declaration.replace("uint ", "bool ");
		}
		declarations += "uniform " + declaration + "\n";
		// Match a complete field, including cases like scale and scale_x.
		const String ref = "godotLoose." + emitted;
		int offset = 0;
		while ((offset = body.find(ref, offset)) >= 0) {
			const int after = offset + ref.length();
			if (after < body.length() && is_ascii_identifier_char(body[after])) {
				offset = after;
				continue;
			}
			const String value = boolean ? "uint(" + name + ")" : name;
			body = body.left(offset) + value + body.substr(after);
			offset += value.length();
		}
	}
	code = code.left(start + 1) + declarations + body;
	return index == block.getStruct()->size() && !body.contains("godotLoose.");
}

bool emit_glsl(const glslang::TIntermediate &ir, std::vector<uint32_t> words, bool desktop, bool multiview, String &output, String &error) {
	spirv_cross::CompilerGLSL cross(std::move(words));
	auto options = cross.get_common_options();
	options.ovr_multiview_view_count = multiview && ir.getStage() == EShLangVertex ? 2 : 0;
	options.version = desktop ? 330 : 300;
	options.es = !desktop;
	options.enable_420pack_extension = false;
	// OpenGL gl_InstanceID excludes the base instance.
	options.vertex.support_nonzero_base_instance = false;
	options.fragment.default_float_precision = spirv_cross::CompilerGLSL::Options::Highp;
	// Avoid refolding independently rounded texture expressions into one tree.
	options.force_temporary = true;
	cross.set_common_options(options);
	const glslang::TType *restore = nullptr;
	std::vector<std::string> block_names;
	const auto resources = cross.get_shader_resources();
	for (const auto &buffer : resources.uniform_buffers) {
		const auto *objects = ir.findLinkerObjects();
		if (!objects) {
			return false;
		}
		const glslang::TType *block = nullptr;
		for (auto *node : objects->getSequence()) {
			auto *symbol = node->getAsSymbolNode();
			if (symbol && symbol->getBasicType() == glslang::EbtBlock &&
					symbol->getQualifier().layoutBinding == cross.get_decoration(buffer.id, spv::DecorationBinding)) {
				block = &symbol->getType();
				break;
			}
		}
		if (!block || block->isArray() || block->getStruct()->size() != cross.get_type(buffer.base_type_id).member_types.size()) {
			error = "unknown uniform block " + String::utf8(buffer.name.c_str());
			return false;
		}
		const std::string name = block->getTypeName().c_str();
		block_names.push_back(name);
		cross.set_name(buffer.base_type_id, name);
		if (name == loose) {
			restore = block;
			cross.set_name(buffer.id, "godotLoose");
		}
		uint32_t index = 0;
		for (const auto &member : *block->getStruct()) {
			cross.set_member_name(buffer.base_type_id, index++, member.type->getFieldName().c_str());
		}
	}
	output = String::utf8(cross.compile().c_str());
	// SPIR-V can merge structurally identical block types (omni, spot,
	// area). Godot binds them by each variable's original interface name.
	size_t index = 0;
	for (const auto &buffer : resources.uniform_buffers) {
		const String emitted = String::utf8(cross.get_remapped_declared_block_name(buffer.id).c_str());
		const String expected = String::utf8(block_names[index++].c_str());
		const String declaration = "uniform " + emitted + "\n";
		if (!output.contains(declaration)) {
			error = "missing uniform block " + expected;
			return false;
		}
		output = output.replace(declaration, "uniform " + expected + "\n");
	}
	if (output.replace("#extension GL_OVR_multiview2 : require", "").contains("#extension")) {
		error = "requires " + output.substr(output.find("#extension")).get_slice("\n", 0);
		return false;
	}
	if (restore && !restore_uniforms(output, *restore)) {
		error = "cannot restore loose uniforms";
		return false;
	}
	for (const auto &sampled : resources.sampled_images) {
		if (!output.contains(String::utf8(cross.get_name(sampled.id).c_str()))) {
			error = "unknown sampler";
			return false;
		}
	}
	return true;
}
} // namespace

bool translate(const String &source, bool vertex, bool desktop, String &output, String &error) {
	// Reject collisions with temporary identifiers used during translation.
	if (source.contains("godotLoose") || source.contains(loose) || source.contains("godotViewId")) {
		error = "unsupported interface";
		return false;
	}
	const EShLanguage stage = vertex ? EShLangVertex : EShLangFragment;
	glslang::TShader shader(stage);
	String glsl = "#version 450\n" + source.substr(source.find("\n") + 1).replace("gl_VertexID", "gl_VertexIndex").replace("gl_InstanceID", "gl_InstanceIndex");
	// Particle transform feedback packs user attributes immediately after
	// the fixed 2D/3D transform. mapIO would reuse occupied location zero.
	if (vertex && glsl.contains("in highp vec4 userdata1;")) {
		int slot = glsl.contains("#define MODE_3D\n") ? 6 : 5;
		for (int i = 1; i <= 6; ++i) {
			if (glsl.contains("#define USERDATA" + itos(i) + "_USED\n")) {
				const String input = "in highp vec4 userdata" + itos(i) + ";";
				glsl = glsl.replace(input, "layout(location = " + itos(slot++) + ") " + input);
			}
		}
	}
	const bool multiview = glsl.contains("#define USE_MULTIVIEW\n") && glsl.contains("#define ViewIndex gl_ViewID_OVR");
	if (multiview) {
		const int start = glsl.find("#if defined(GL_OVR_multiview2)");
		const int end = glsl.find("#define MAX_VIEWS 2", start);
		if (start < 0 || end < 0) {
			return false;
		}
		// SPIRV-Cross only accepts the multiview capability on vertices.
		// Preserve the fragment built-in as an opaque read until GLSL emission.
		const String view = vertex ? "#extension GL_EXT_multiview : require\n#define ViewIndex uint(gl_ViewIndex)\n" :
									 "uniform uint godotViewId;\n#define ViewIndex godotViewId\n";
		glsl = glsl.left(start) + view + glsl.substr(end);
	}
	const CharString bytes = glsl.utf8();
	const char *text = bytes.get_data();
	shader.setStrings(&text, 1);
	shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
	// SPIR-V 1.3 preserves GLSL discard as OpKill. Demote is Vulkan-only.
	const bool kill = !vertex && source.contains("discard");
	shader.setEnvClient(glslang::EShClientVulkan, kill ? glslang::EShTargetVulkan_1_1 : glslang::EShTargetVulkan_1_3);
	shader.setEnvTarget(glslang::EShTargetSpv, kill ? glslang::EShTargetSpv_1_3 : glslang::EShTargetSpv_1_6);
	shader.setEnvInputVulkanRulesRelaxed();
	shader.setGlobalUniformBlockName(loose);
	shader.setGlobalUniformBinding(63);
	shader.setAutoMapBindings(true);
	shader.setAutoMapLocations(true);
	const auto flags = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
	if (!shader.parse(GetDefaultResources(), 450, false, flags)) {
		error = String::utf8(shader.getInfoLog());
		return false;
	}
	glslang::TProgram program;
	program.addShader(&shader);
	if (!program.link(flags) || !program.mapIO()) {
		error = String::utf8(program.getInfoLog());
		return false;
	}
	auto &ir = *program.getIntermediate(stage);
	// mapIO only assigns bindings to live resources. The MLIR importer
	// preserves declarations until DCE, so even unused ones need bindings.
	if (auto *objects = ir.findLinkerObjects()) {
		unsigned binding = 1024;
		for (auto *node : objects->getSequence()) {
			auto *symbol = node->getAsSymbolNode();
			if (symbol && symbol->getQualifier().storage == glslang::EvqUniform && !symbol->getQualifier().hasBinding()) {
				symbol->getWritableType().getQualifier().layoutBinding = binding++;
			}
		}
	}
	std::vector<uint32_t> words;
	if (godot_llvm_shader(ir, words, false, &error, kill, false) != OK) {
		return false;
	}
	try {
		if (!emit_glsl(ir, std::move(words), desktop, multiview, output, error)) {
			return false;
		}
		if (multiview && !vertex && output.contains("godotViewId")) {
			if (!output.contains("uniform uint godotViewId;")) {
				error = "cannot restore multiview index";
				return false;
			}
			const int version = output.find("\n") + 1;
			output = output.left(version) + "#extension GL_OVR_multiview2 : require\n" +
					output.substr(version).replace("uniform uint godotViewId;", "#define godotViewId gl_ViewID_OVR");
		}
		// The Vulkan input aliases external samplers to 2D. Only restore
		// external declarations when the target driver supports the extension.
		bool external = false;
		if (!desktop && source.contains("samplerExternalOES ")) {
			for (const String &line : source.split("\n", false)) {
				if (!line.contains("uniform ") || !line.contains("samplerExternalOES ") ||
						(line.contains("sourceFeed") && !source.contains("#define USE_EXTERNAL_SAMPLER\n"))) {
					continue;
				}
				const String name = line.get_slice("samplerExternalOES ", 1).get_slice(";", 0).strip_edges();
				if (!name.is_valid_identifier()) {
					error = "unsupported external sampler";
					return false;
				}
				const String sampler = "sampler2D " + name + ";";
				if (output.contains(sampler)) {
					output = output.replace(sampler, "samplerExternalOES " + name + ";");
					external = true;
				}
			}
		}
		if (external) {
			const int version = output.find("\n") + 1;
			output = output.left(version) + "#ifdef GL_OES_EGL_image_external_essl3\n#extension GL_OES_EGL_image_external_essl3 : require\n#else\n#define samplerExternalOES sampler2D\n#endif\n" + output.substr(version);
		}
		return true;
	} catch (const spirv_cross::CompilerError &e) {
		error = String::utf8(e.what());
		return false;
	}
}
} // namespace compatibility
