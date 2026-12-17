#pragma once

#include <SPIRV/GLSL.std.450.h>
#include <glslang/MachineIndependent/localintermediate.h>
#include <llvm-c/Core.h>

#include <deque>
#include <map>
#include <set>
#include <spirv.hpp11>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace shader_ir {
using namespace glslang;
using Value = LLVMValueRef;
using Type = LLVMTypeRef;
using Block = LLVMBasicBlockRef;
using Args = std::vector<Value>;

// A stage is transactional. Unsupported nodes abandon this module before
// glslang sees any changes to its input tree or output buffer.
struct Stage {
	struct Target {
		const char *triple;
		const char *environment;
		unsigned version;
	};
	static Target target_for(unsigned version);

	const TIntermediate &source;
	const Target spv_target;
	LLVMContextRef ctx = LLVMContextCreate();
	LLVMModuleRef module = LLVMModuleCreateWithNameInContext("shader", ctx);
	LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
	Type i8 = LLVMInt8TypeInContext(ctx);
	Type i16 = LLVMInt16TypeInContext(ctx);
	Type f16 = LLVMHalfTypeInContext(ctx);
	Type i32 = LLVMInt32TypeInContext(ctx);
	Type f32 = LLVMFloatTypeInContext(ctx);
	Type boolean = LLVMInt1TypeInContext(ctx);
	std::unordered_map<std::string, Value> functions, resource_names;
	std::unordered_map<long long, Value> locals, interfaces, resource_params, sampler_params;
	std::unordered_map<Value, TIntermAggregate *> signatures;
	Value fn = nullptr, position = nullptr, point_size = nullptr, helper_input = nullptr;
	Block exit = nullptr, next = nullptr;
	unsigned exit_edges = 0;
	bool multiple_exits = false, has_loop = false, shared_merge = false;
	bool structured = false, optimize_flow = false;
	std::string error;
	const char *kind = nullptr;

	explicit Stage(const TIntermediate &ir) : source(ir), spv_target(target_for(ir.getSpv().spv)) {}
	Stage(const Stage &) = delete;
	~Stage() {
		LLVMDisposeBuilder(b);
		LLVMDisposeModule(module);
		LLVMContextDispose(ctx);
	}

	Value reject(const std::string &reason) {
		if (error.empty()) {
			error = reason;
		}
		return nullptr;
	}
	Value number(unsigned n) const { return LLVMConstInt(i32, n, false); }
	Block block(const char *name) { return LLVMAppendBasicBlockInContext(ctx, fn, name); }
	bool terminated() const { return LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(b)) != nullptr; }
	void jump(Block dest) {
		if (!terminated()) {
			LLVMBuildBr(b, dest);
		}
	}

	Type type(const TType &t);
	Value literal(TIntermConstantUnion *c);
	Value address(TIntermTyped *node, bool *atomic_volatile = nullptr);
	Value temporary(Type t, const char *name);
	Value call(TIntermAggregate *node);
	Value spec(TIntermSymbol *symbol);
	Value interface(TIntermSymbol *symbol);
	Value helper_invocation(const TQualifier &q);
	Value element(TIntermSymbol *symbol, Type elem, Value i);
	std::vector<TIntermSymbol *> resources;
	std::map<std::pair<unsigned, unsigned>, unsigned> bindings;
	std::set<std::pair<unsigned, unsigned>> combined, volatile_buffers, coherent_buffers;
	Type sampler_type() { return LLVMTargetExtTypeInContext(ctx, "spirv.Sampler", nullptr, 0, nullptr, 0); }
	bool sampled_pair(TIntermTyped *node, Value &tex, Value &smp, bool need_sampler);
	bool keep_resources();
	std::set<spv::Capability> storage_caps;
	static bool narrow_indices(std::vector<uint32_t> &words);
	bool finalize_capabilities(std::vector<uint32_t> &words) const;
	bool legalize_images(std::vector<uint32_t> &words);
	bool fix_image_operands = false, query_lod = false, runtime_header = false;
	bool flatten_storage_blocks(std::vector<uint32_t> &words);
	bool finalize_bindings(std::vector<uint32_t> &words);
	// A linked glslang declaration shares its TTypeList across shallow copies.
	// These maps belong to the same lifetime as this module's LLVMContext.
	std::unordered_map<const TTypeList *, Type> struct_types;
	struct Layout {
		Type type = nullptr;
		Type logical = nullptr;
		const Layout *element = nullptr;
		std::vector<std::pair<unsigned, const Layout *>> fields;
	};
	using LayoutKey = std::tuple<const TTypeList *, TLayoutPacking, bool>;
	std::map<LayoutKey, const Layout *> struct_layouts;
	std::deque<Layout> layout_nodes;
	std::unordered_map<long long, const Layout *> layouts;
	bool layout(TIntermSymbol *symbol);
	const Layout *build_layout(const TType &t, TLayoutPacking packing, bool row_major, int stride = 0);
	Value block_pointer(TIntermSymbol *symbol);
	const Layout *storage_layout(TIntermSymbol *symbol);
	bool nested_layout = false, uses_gather = false, uses_spec_constant = false, uses_subpass = false;
	struct Access {
		bool pointer = false;
		bool preserve_access = false;
		Value base;
		Type type;
		Args indices;
		std::vector<TIntermBinary *> path;
	};
	Value transfer(const Layout &info, Access &access, size_t depth, Value src);
	Value indexed_access(TIntermBinary *node, TIntermTyped *rhs = nullptr, bool pointer = false, bool *atomic_volatile = nullptr);
	Value matrix(TOperator op, Value left, Value right);
	Value construct(const TType &target, const Args &args);
	Value handle(TIntermSymbol *symbol, Type resource, Value index = nullptr);
	void inline_resource_users();
	void bind_resource_parameters();
	Args fold_cached_samples();
	Type image_type(const TType &type, bool atomic = false, bool combined_descriptor = false);
	static bool uses_image_variable(TIntermTyped *image);
	Value atomic(TOperator op, Value ptr, Value operand, Value replacement, bool is_signed);
	Value image_atomic(TIntermAggregate *node);
	bool uses_image_atomics = false;
	bool legalize_texel_pointer(std::vector<uint32_t> &words);
	Value image_access(TIntermAggregate *node);
	Value subpass_load(TIntermTyped *image, TIntermTyped *sample, Type result);
	Value image_query(TOperator op, TIntermTyped *image, unsigned width, TIntermTyped *level = nullptr);
	Value descriptor(TIntermSymbol *symbol);
	Value sample(TIntermAggregate *node);
	Value intrinsic(const char *name, Args args);
	Value native(spv::Op op, Type result, Args args);
	std::unordered_map<std::string, spv::Op> native_ops;
	std::unordered_map<std::string, spv::Capability> dot_inputs;
	Value integer_dot(TIntermAggregate *node, Args &args);
	bool legalize_native(std::vector<uint32_t> &words);
	static bool lower_spirv13(std::vector<uint32_t> &words);
	static void keep_subgroup_results(std::vector<uint32_t> &words);
	Value extended_integer(TIntermAggregate *node);
	Value glsl(GLSLstd450 op, Type result, Args args);
	Value builtin(const char *name, Type result, Args args);
	std::set<unsigned> glsl_ops;
	bool matrix_ext = false;
	bool legalize_glsl(std::vector<uint32_t> &words);
	Value splat(Value scalar, int width);
	Value binary(TOperator op, TIntermTyped *left, Value x, Value y);
	Value expression(TIntermTyped *node);
	Value aggregate(TIntermAggregate *node);
	static bool simple_value(TIntermTyped *node, unsigned depth = 4);
	Value selection(TIntermSelection *node);
	void statement(TIntermNode *node);
	void loop(TIntermLoop *node);
	void switch_body(TIntermSwitch *node);
	void declare(TIntermAggregate *node);
	void define(TIntermAggregate *node);
	bool lower();
};
} // namespace shader_ir
