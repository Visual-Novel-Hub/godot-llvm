#include "core/io/file_access.h"
#include "core/object/class_db.h"
#include "modules/gdscript/gdscript_parser.h"
#include "scene/resources/curve_texture.h"
#include "scene/resources/gradient_texture.h"
#include "scene/resources/particle_process_material.h"
#include "scene/resources/shader.h"

namespace {
using Parser = GDScriptParser;
using Expr = Parser::ExpressionNode;
using Member = Parser::ClassNode::Member;
using NodeType = Parser::Node;
using Resources = Vector<Ref<Resource>>;

StringName identifier(const Expr *expr) {
	if (expr && expr->type == NodeType::IDENTIFIER) {
		return static_cast<const Parser::IdentifierNode *>(expr)->name;
	}
	return StringName();
}

const Parser::SubscriptNode *attribute(const Expr *expr) {
	if (!expr || expr->type != NodeType::SUBSCRIPT) {
		return nullptr;
	}
	const auto *sub = static_cast<const Parser::SubscriptNode *>(expr);
	return sub->is_attribute ? sub : nullptr;
}

// Only inspect syntax. Never execute a game's constructors or texture factories
// in the editor. The generated particle program depends on texture presence,
// while their actual contents and the numeric uniforms belong to the game.
void particle_option(ParticleProcessMaterial &material, const StringName &name, const Expr *value) {
	if (name == "emission_shape") {
		const auto *shape = attribute(value);
		if (shape && identifier(shape->base) == "ParticleProcessMaterial" && String(shape->attribute->name).begins_with("EMISSION_SHAPE_")) {
			bool found = false;
			int64_t index = ClassDB::get_integer_constant("ParticleProcessMaterial", shape->attribute->name, &found);
			if (found && index >= 0 && index < ParticleProcessMaterial::EMISSION_SHAPE_MAX) {
				material.set_emission_shape(ParticleProcessMaterial::EmissionShape(index));
			}
		}
	} else if (name == "turbulence_enabled" && value->type == NodeType::LITERAL) {
		const Variant &flag = static_cast<const Parser::LiteralNode *>(value)->value;
		if (flag.get_type() == Variant::BOOL) {
			material.set_turbulence_enabled(flag);
		}
	} else if (value->type == NodeType::CALL || value->type == NodeType::IDENTIFIER) {
		if (name == "color_ramp" || name == "color_initial_ramp") {
			Ref<GradientTexture1D> ramp;
			ramp.instantiate();
			material.set(name, ramp);
		} else if (name == "alpha_curve" || name == "scale_curve" || name == "emission_curve" || name == "velocity_limit_curve") {
			Ref<CurveTexture> curve;
			curve.instantiate();
			material.set(name, curve);
		}
	}
}

void shader_literal(const Parser::ClassNode *owner, const Expr *value, Resources &resources) {
	const StringName name = identifier(value);
	if (!name.is_empty() && owner->has_member(name)) {
		auto member = owner->get_member(name);
		if (member.type == Member::CONSTANT) {
			value = member.constant->initializer;
		}
	}
	if (!value || value->type != NodeType::LITERAL) {
		return;
	}
	const Variant &literal = static_cast<const Parser::LiteralNode *>(value)->value;
	if (literal.get_type() != Variant::STRING || !String(literal).strip_edges().begins_with("shader_type ")) {
		return;
	}
	Ref<Shader> shader;
	shader.instantiate();
	shader->set_code(literal);
	resources.push_back(shader);
}

void collect_suite(const Parser::ClassNode *owner, const Parser::SuiteNode *suite, Resources &resources) {
	if (!suite) {
		return;
	}
	HashMap<StringName, Ref<ParticleProcessMaterial>> particles;
	for (const auto *node : suite->statements) {
		if (node->type == NodeType::IF) {
			const auto *branch = static_cast<const Parser::IfNode *>(node);
			collect_suite(owner, branch->true_block, resources);
			collect_suite(owner, branch->false_block, resources);
		} else if (node->type == NodeType::VARIABLE) {
			const auto *var = static_cast<const Parser::VariableNode *>(node);
			if (var->initializer && var->initializer->type == NodeType::CALL) {
				const auto *call = static_cast<const Parser::CallNode *>(var->initializer);
				const auto *ctor = attribute(call->callee);
				if (ctor && ctor->attribute->name == "new" && identifier(ctor->base) == "ParticleProcessMaterial") {
					auto &material = particles[var->identifier->name];
					material.instantiate();
					resources.push_back(material);
				}
			}
		} else if (node->type == NodeType::ASSIGNMENT) {
			const auto *assign = static_cast<const Parser::AssignmentNode *>(node);
			const auto *field = attribute(assign->assignee);
			if (!field || assign->operation != Parser::AssignmentNode::OP_NONE) {
				continue;
			}
			if (field->attribute->name == "code") {
				shader_literal(owner, assign->assigned_value, resources);
			} else if (auto *material = particles.getptr(identifier(field->base))) {
				particle_option(*material->ptr(), field->attribute->name, assign->assigned_value);
			}
		}
	}
}
} // namespace

Vector<Ref<Resource>> godot_llvm_script_shader_resources(const String &path) {
	Resources resources;
	const String source = FileAccess::get_file_as_string(path);
	if (!source.contains("shader_type") && !source.contains("ParticleProcessMaterial")) {
		return resources;
	}
	Parser parser;
	if (parser.parse(source, path, false) == OK) {
		const auto *owner = parser.get_tree();
		for (const auto &member : owner->members) {
			if (member.type == Member::FUNCTION) {
				collect_suite(owner, member.function->body, resources);
			}
		}
	}
	return resources;
}
