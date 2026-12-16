#include "stage.h"

#include <cstring>

namespace shader_ir {
// A sole runtime array at offset zero. LLVM's VulkanBuffer takes the
// SPIR-V storage class, while getpointer uses LLVM address space 11.
Value Stage::element(TIntermSymbol *block, Type elem, Value i) {
	auto &member = block->getType().getStruct()->front().type->getQualifier();
	bool writable = !block->getQualifier().readonly && !member.readonly;
	unsigned properties[] = { 12, unsigned(writable) };
	auto array = LLVMArrayType2(elem, 0);
	auto resource = LLVMTargetExtTypeInContext(ctx, "spirv.VulkanBuffer", &array, 1, properties, 2);
	auto pointer = LLVMPointerTypeInContext(ctx, 11);
	auto resource_value = handle(block, resource);
	if (!resource_value) {
		return nullptr;
	}
	Type overloads[] = { pointer, resource, i32 };
	auto get = LLVMGetIntrinsicDeclaration(module, LLVMLookupIntrinsicID("llvm.spv.resource.getpointer", strlen("llvm.spv.resource.getpointer")), overloads, 3);
	Value args[] = { resource_value, i };
	return LLVMBuildCall2(b, LLVMGlobalGetValueType(get), get, args, 2, "");
}

Value Stage::handle(TIntermSymbol *symbol, Type resource, Value index) {
	const auto &q = symbol->getQualifier();
	if (!q.hasBinding() || (symbol->isArray() != (index != nullptr))) {
		return reject("descriptor array or binding");
	}
	const char *op = "llvm.spv.resource.handlefrombinding";
	auto get = LLVMGetIntrinsicDeclaration(module, LLVMLookupIntrinsicID(op, strlen(op)), &resource, 1);
	const char *name = symbol->isStruct() ? symbol->getType().getTypeName().c_str() : symbol->getName().c_str();
	// LLVM uses resource names to distinguish handles with the same binding.
	std::string label_name = name;
	if (symbol->getBasicType() == EbtSampler && symbol->getType().getSampler().isCombined() && resource == sampler_type()) {
		label_name += ".sampler";
	}
	auto &label = resource_names[label_name];
	if (!label) {
		label = LLVMBuildGlobalStringPtr(b, label_name.c_str(), "binding");
	}
	Value binding[] = { number(q.hasSet() ? q.layoutSet : 0), number(q.layoutBinding), number(index ? symbol->getType().getOuterArraySize() : 1), index ? index : number(0), label };
	return LLVMBuildCall2(b, LLVMGlobalGetValueType(get), get, binding, 5, "");
}

Value Stage::block_pointer(TIntermSymbol *symbol) {
	auto info = layouts.find(symbol->getId());
	if (info == layouts.end()) {
		return reject("block member");
	}
	Value ptr = interfaces[symbol->getId()];
	if (!ptr) {
		bool storage = symbol->getQualifier().storage == EvqBuffer;
		unsigned properties[] = { storage ? 12u : 2u, unsigned(storage && !symbol->getQualifier().readonly) };
		auto ty = info->second->type;
		auto resource = LLVMTargetExtTypeInContext(ctx, "spirv.VulkanBuffer", &ty, 1, properties, 2);
		auto object = handle(symbol, resource);
		if (!object) {
			return nullptr;
		}
		Type overloads[] = { LLVMPointerTypeInContext(ctx, storage ? 11 : 12), resource };
		const char *op = "llvm.spv.resource.getbasepointer";
		auto get = LLVMGetIntrinsicDeclaration(module, LLVMLookupIntrinsicID(op, strlen(op)), overloads, 2);
		ptr = LLVMBuildCall2(b, LLVMGlobalGetValueType(get), get, &object, 1, "");
	}
	return ptr;
}

Value Stage::spec(TIntermSymbol *symbol) {
	uses_spec_constant = true;
	if (!symbol->isScalar() || symbol->getConstArray().size() != 1) {
		return reject("specialization constant type");
	}
	auto &c = symbol->getConstArray()[0];
	const char *name;
	Value def;
	switch (symbol->getBasicType()) {
		case EbtUint:
			name = "_Z20__spirv_SpecConstantij";
			def = number(c.getUConst());
			break;
		case EbtInt:
			name = "_Z20__spirv_SpecConstantii";
			def = number(c.getIConst());
			break;
		case EbtFloat:
			name = "_Z20__spirv_SpecConstantif";
			def = LLVMConstReal(f32, c.getDConst());
			break;
		case EbtBool:
			name = "_Z20__spirv_SpecConstantib";
			def = LLVMConstInt(boolean, c.getBConst(), false);
			break;
		default:
			return reject("specialization constant");
	}
	Type params[] = { i32, LLVMTypeOf(def) };
	auto sig = LLVMFunctionType(params[1], params, 2, false);
	auto callee = LLVMGetNamedFunction(module, name);
	if (!callee) {
		callee = LLVMAddFunction(module, name, sig);
	}
	Value args[] = { number(symbol->getQualifier().layoutSpecConstantId), def };
	return LLVMBuildCall2(b, sig, callee, args, 2, "");
}
} // namespace shader_ir
