#include "stage.h"

#include <spirv.hpp11>

namespace shader_ir {
// Keep resource handles in the entry point. LLVM's SPIR-V selector expects
// handles from binding intrinsics, and Metal reflection loses captures in
// helper functions that access VulkanBuffer resources indirectly.
void Stage::inline_resource_users() {
	Args work;
	for (auto f = LLVMGetFirstFunction(module); f; f = LLVMGetNextFunction(f)) {
		size_t len;
		const char *name = LLVMGetValueName2(f, &len);
		if (std::string(name, len).find("llvm.spv.resource.") == 0) {
			work.push_back(f);
		}
	}
	auto attr = LLVMCreateEnumAttribute(ctx, LLVMGetEnumAttributeKindForName("alwaysinline", 12), 0);
	std::set<Value> visited;
	while (!work.empty()) {
		auto callee = work.back();
		work.pop_back();
		for (auto use = LLVMGetFirstUse(callee); use; use = LLVMGetNextUse(use)) {
			auto call = LLVMGetUser(use);
			if (!LLVMIsACallInst(call)) {
				continue;
			}
			auto fn = LLVMGetBasicBlockParent(LLVMGetInstructionParent(call));
			if (LLVMGetLinkage(fn) == LLVMInternalLinkage && visited.insert(fn).second) {
				LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex, attr);
				work.push_back(fn);
			}
		}
	}
}

// A sampler parameter may be forwarded through several helpers. When all
// callers use the same constant descriptor, materialize that binding in the
// callee. This avoids inlining a complete filter once for each mip level.
// Varying descriptors still need inlining for LLVM's instruction selector.
static Value common_handle(Value fn, unsigned index) {
	Value handle = nullptr;
	for (auto use = LLVMGetFirstUse(fn); use; use = LLVMGetNextUse(use)) {
		auto call = LLVMGetUser(use);
		if (!LLVMIsACallInst(call) || LLVMGetCalledValue(call) != fn) {
			return nullptr;
		}
		auto arg = LLVMGetOperand(call, index);
		if (!LLVMIsACallInst(arg)) {
			return nullptr;
		}
		auto callee = LLVMGetCalledValue(arg);
		size_t len;
		const char *name = LLVMGetValueName2(callee, &len);
		if (std::string(name, len).find("llvm.spv.resource.handlefrombinding.") != 0 ||
				(handle && LLVMGetCalledValue(handle) != callee)) {
			return nullptr;
		}
		for (unsigned j = 0; j < LLVMGetNumArgOperands(arg); ++j) {
			auto v = LLVMGetOperand(arg, j);
			if (!LLVMIsConstant(v) || (handle && LLVMGetOperand(handle, j) != v)) {
				return nullptr;
			}
		}
		handle = arg;
	}
	return handle;
}

void Stage::bind_resource_parameters() {
	// A caller may itself have a parameter bound by a later iteration.
	bool changed;
	do {
		changed = false;
		for (auto f = LLVMGetFirstFunction(module); f; f = LLVMGetNextFunction(f)) {
			if (!signatures.count(f)) {
				continue;
			}
			for (unsigned i = 0; i < LLVMCountParams(f); ++i) {
				auto param = LLVMGetParam(f, i);
				if (!LLVMGetFirstUse(param) || LLVMGetTypeKind(LLVMTypeOf(param)) != LLVMTargetExtTypeKind) {
					continue;
				}
				auto handle = common_handle(f, i);
				if (handle) {
					LLVMPositionBuilderBefore(b, LLVMGetFirstInstruction(LLVMGetEntryBasicBlock(f)));
					auto copy = LLVMInstructionClone(handle);
					LLVMInsertIntoBuilder(b, copy);
					LLVMReplaceAllUsesWith(param, copy);
					changed = true;
				}
			}
		}
	} while (changed);

	auto id = LLVMGetEnumAttributeKindForName("alwaysinline", 12);
	for (auto &entry : signatures) {
		auto f = entry.first;
		LLVMRemoveEnumAttributeAtIndex(f, LLVMAttributeFunctionIndex, id);
		auto use = LLVMGetFirstUse(f);
		bool single_use = use && !LLVMGetNextUse(use);
		for (unsigned i = 0; i < LLVMCountParams(f); ++i) {
			auto param = LLVMGetParam(f, i);
			auto kind = LLVMGetTypeKind(LLVMTypeOf(param));
			// Inlining a single-use struct lets SROA remove unused fields.
			if ((kind == LLVMStructTypeKind && nested_layout && single_use) ||
					(kind == LLVMTargetExtTypeKind && LLVMGetFirstUse(param))) {
				LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex, LLVMCreateEnumAttribute(ctx, id, 0));
				break;
			}
		}
	}
}

// A Godot uniform set is shared by shader variants. Even when a particular
// stage never reads a resource, its binding must survive reflection.
bool Stage::keep_resources() {
	// A referenced sampler can become unused during instcombine if the user
	// shader overwrites its contribution. Inspect the optimized calls.
	std::set<std::pair<unsigned, unsigned>> live;
	for (Value f = LLVMGetFirstFunction(module); f; f = LLVMGetNextFunction(f)) {
		size_t len;
		const char *name = LLVMGetValueName2(f, &len);
		if (std::string(name, len).find("llvm.spv.resource.handlefrombinding.") != 0) {
			continue;
		}
		Args handles;
		for (auto use = LLVMGetFirstUse(f); use; use = LLVMGetNextUse(use)) {
			handles.push_back(LLVMGetUser(use));
		}
		for (auto call : handles) {
			if (!LLVMGetFirstUse(call)) {
				LLVMInstructionEraseFromParent(call);
				continue;
			}
			live.emplace(LLVMConstIntGetZExtValue(LLVMGetOperand(call, 0)), LLVMConstIntGetZExtValue(LLVMGetOperand(call, 1)));
			// Instruction selection in LLVM 23 expects a handle intrinsic in
			// the same block as the image operation, including after inlining.
			for (auto use = LLVMGetFirstUse(call); use;) {
				auto user = LLVMGetUser(use);
				use = LLVMGetNextUse(use);
				if (!LLVMIsACallInst(user) || LLVMGetInstructionParent(user) == LLVMGetInstructionParent(call)) {
					continue;
				}
				LLVMPositionBuilderBefore(b, user);
				auto copy = LLVMInstructionClone(call);
				LLVMInsertIntoBuilder(b, copy);
				for (unsigned i = 0; i < LLVMGetNumArgOperands(user); ++i) {
					if (LLVMGetOperand(user, i) == call) {
						LLVMSetOperand(user, i, copy);
					}
				}
			}
			if (!LLVMGetFirstUse(call)) {
				LLVMInstructionEraseFromParent(call);
			}
		}
	}
	for (auto *symbol : resources) {
		auto &q = symbol->getQualifier();
		if (live.count({ q.hasSet() ? unsigned(q.layoutSet) : 0, unsigned(q.layoutBinding) })) {
			continue;
		}
		if (symbol->getBasicType() == EbtSampler) {
			if (!descriptor(symbol)) {
				return false;
			}
			continue;
		}
		// LLVM 23 materializes VulkanBuffer bindings only on access. Emit
		// an uncalled internal accessor, with no reads on the entry path.
		bool storage = q.storage == EvqBuffer && symbol->getType().getStruct()->size() == 1 && symbol->getType().getStruct()->back().type->isUnsizedArray();
		if (q.storage == EvqBuffer && !storage && !layouts.count(symbol->getId())) {
			if (q.volatil || q.coherent || !layout(symbol)) {
				reject("unused buffer block");
				return false;
			}
		}
		auto found = layouts.find(symbol->getId());
		const Layout *info = found != layouts.end() ? found->second : storage_layout(symbol);
		Type elem = info ? info->type : nullptr;
		Args indices{ number(0) };
		while (elem && (LLVMGetTypeKind(elem) == LLVMStructTypeKind || LLVMGetTypeKind(elem) == LLVMArrayTypeKind)) {
			indices.push_back(number(0));
			elem = LLVMGetTypeKind(elem) == LLVMStructTypeKind ? LLVMStructGetTypeAtIndex(elem, 0) : LLVMGetElementType(elem);
		}
		if (!elem) {
			reject("unused buffer layout " + std::string(symbol->getType().getTypeName().c_str()));
			return false;
		}
		auto accessor = LLVMAddFunction(module, "descriptor", LLVMFunctionType(elem, nullptr, 0, false));
		LLVMSetLinkage(accessor, LLVMInternalLinkage);
		LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(ctx, accessor, "entry"));
		auto ptr = storage ? element(symbol, info->type, number(0)) : block_pointer(symbol);
		if (!ptr) {
			return false;
		}
		if (indices.size() > 1) {
			ptr = LLVMBuildGEP2(b, info->type, ptr, indices.data(), indices.size(), "");
		}
		LLVMBuildRet(b, LLVMBuildLoad2(b, elem, ptr, ""));
	}
	return true;
}

bool Stage::finalize_bindings(std::vector<uint32_t> &words) {
	// Follow each descriptor variable through its pointer type. Only the
	// outer OpTypeArray is the descriptor count, never an array inside a block.
	std::unordered_map<unsigned, unsigned> sets, indices, variables, pointees, lengths, constants;
	std::set<unsigned> sampled, samplers, redundant;
	std::vector<uint32_t> decorations;
	size_t annotations = 0;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = spv::Op(words[i] & 0xffff);
		if (op == spv::Op::OpTypeSampler && n == 2) {
			samplers.insert(words[i + 1]);
		}
		if (op == spv::Op::OpTypeSampledImage && n == 3) {
			sampled.insert(words[i + 1]);
		}
		if (op == spv::Op::OpVariable && n >= 4) {
			variables[words[i + 2]] = words[i + 1];
		}
		if (op == spv::Op::OpTypePointer && n == 4) {
			pointees[words[i + 1]] = words[i + 3];
		}
		if (op == spv::Op::OpTypeArray && n == 4) {
			lengths[words[i + 1]] = words[i + 3];
		}
		if (op == spv::Op::OpConstant && n == 4) {
			constants[words[i + 2]] = words[i + 3];
		}
		if (op == spv::Op::OpDecorate && n == 4) {
			annotations = i;
			auto d = spv::Decoration(words[i + 2]);
			if (d == spv::Decoration::DescriptorSet) {
				sets[words[i + 1]] = words[i + 3];
			}
			if (d == spv::Decoration::Binding) {
				indices[words[i + 1]] = words[i + 3];
			}
		}
		i += n;
	}
	auto expected = bindings;
	for (auto [id, index] : indices) {
		if (!sets.count(id) || !variables.count(id) || !pointees.count(variables.at(id))) {
			return false;
		}
		auto key = std::make_pair(sets.at(id), index);
		auto resource = pointees.at(variables.at(id));
		if (combined.count(key) && samplers.count(resource)) {
			redundant.insert(id);
			continue;
		}
		auto found = expected.find(key);
		if (found == expected.end()) {
			return false;
		}
		unsigned count = lengths.count(resource) ? constants[lengths.at(resource)] : 1;
		if (count != found->second || sampled.count(resource) != combined.count(found->first)) {
			return false;
		}
		if (volatile_buffers.count(key)) {
			decorations.insert(decorations.end(), { (3u << 16) | unsigned(spv::Op::OpDecorate), id, unsigned(spv::Decoration::Volatile) });
		}
		if (volatile_buffers.count(key) || coherent_buffers.count(key)) {
			decorations.insert(decorations.end(), { (3u << 16) | unsigned(spv::Op::OpDecorate), id, unsigned(spv::Decoration::Coherent) });
		}
		expected.erase(found);
	}
	if (!expected.empty()) {
		return false;
	}
	words.insert(words.begin() + annotations, decorations.begin(), decorations.end());
	if (redundant.empty()) {
		return true;
	}
	// --preserve-bindings keeps the unused Godot resources as well as the
	// sampler halves of converted pairs. Remove only those sampler variables
	// and their interface records. spirv-val checks for any remaining uses.
	std::vector<uint32_t> result(words.begin(), words.begin() + 5);
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		auto op = spv::Op(words[i] & 0xffff);
		if (op == spv::Op::OpEntryPoint && n >= 4) {
			size_t start = result.size();
			size_t j = i + 3;
			// Skip the null-terminated entry point name before the list of IDs.
			while (j < i + n && (words[j++] & 0xff000000u)) {
			}
			result.insert(result.end(), words.begin() + i, words.begin() + j);
			for (; j < i + n; ++j) {
				if (!redundant.count(words[j])) {
					result.push_back(words[j]);
				}
			}
			result[start] = ((result.size() - start) << 16) | unsigned(op);
		} else if (!((op == spv::Op::OpName || op == spv::Op::OpDecorate) && n >= 2 && redundant.count(words[i + 1])) &&
				!(op == spv::Op::OpVariable && n >= 3 && redundant.count(words[i + 2]))) {
			result.insert(result.end(), words.begin() + i, words.begin() + i + n);
		}
		i += n;
	}
	words.swap(result);
	return true;
}
} // namespace shader_ir
