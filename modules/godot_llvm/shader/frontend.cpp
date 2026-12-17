#include "stage.h"

#include <cstring>
#include <spirv.hpp11>

namespace shader_ir {
Stage::Target Stage::target_for(unsigned version) {
	// Vulkan 1.1 uses 1.5 as an intermediate because LLVM 23 cannot emit
	// 1.3 and its 1.4 target rejects subpass inputs. Lower before validation.
	if (version >= EShTargetSpv_1_6) {
		return { "spirv1.6-unknown-vulkan1.3", "vulkan1.3", EShTargetSpv_1_6 };
	}
	if (version == EShTargetSpv_1_3 || version >= EShTargetSpv_1_5) {
		return { "spirv1.5-unknown-vulkan1.2", "vulkan1.2", EShTargetSpv_1_5 };
	}
	return { "spirv-unknown-vulkan1.2", "vulkan1.2", EShTargetSpv_1_4 };
}

Type Stage::type(const TType &t) {
	if (t.getBasicType() == EbtBlock) {
		return nullptr;
	}
	if (t.isArray()) {
		if (!t.isSizedArray() || t.getOuterArraySize() > 4096 || t.getArraySizes()->getDimNode(0)) {
			return nullptr;
		}
		TType element(t, 0);
		auto ty = type(element);
		return ty ? LLVMArrayType2(ty, t.getOuterArraySize()) : nullptr;
	}
	if (t.getBasicType() == EbtSampler) {
		return image_type(t);
	}
	if (t.isStruct()) {
		auto found = struct_types.find(t.getStruct());
		if (found != struct_types.end()) {
			return found->second;
		}
		std::vector<Type> members;
		for (auto &item : *t.getStruct()) {
			auto field = type(*item.type);
			if (!field) {
				return nullptr;
			}
			members.push_back(field);
		}
		auto result = LLVMStructTypeInContext(ctx, members.data(), members.size(), false);
		struct_types.emplace(t.getStruct(), result);
		return result;
	}
	if (t.isMatrix()) {
		if (t.getBasicType() != EbtFloat && t.getBasicType() != EbtFloat16) {
			return nullptr;
		}
		auto scalar = t.getBasicType() == EbtFloat16 ? f16 : f32;
		return LLVMArrayType2(LLVMVectorType(scalar, t.getMatrixRows()), t.getMatrixCols());
	}
	Type base;
	switch (t.getBasicType()) {
		case EbtVoid:
			return LLVMVoidTypeInContext(ctx);
		case EbtBool:
			base = boolean;
			break;
		case EbtInt:
		case EbtUint:
			base = i32;
			break;
		case EbtInt8:
		case EbtUint8:
			base = i8;
			break;
		case EbtInt16:
		case EbtUint16:
			base = i16;
			break;
		case EbtFloat16:
			base = f16;
			break;
		case EbtFloat:
			base = f32;
			break;
		default:
			return nullptr;
	}
	return t.isVector() ? LLVMVectorType(base, t.getVectorSize()) : base;
}

Value Stage::literal(TIntermConstantUnion *c) {
	// glslang flattens composite constants into scalar lanes. Rebuild them
	// using the same logical type as locals, arguments and buffer reads.
	auto ty = type(c->getType());
	if (!ty || c->getQualifier().isSpecConstant()) {
		return reject("constant type");
	}
	const auto &data = c->getConstArray();
	int cursor = 0;
	auto build = [&](auto &self, Type t) -> Value {
		auto kind = LLVMGetTypeKind(t);
		if (kind == LLVMStructTypeKind || kind == LLVMArrayTypeKind || kind == LLVMVectorTypeKind) {
			unsigned count = kind == LLVMStructTypeKind ? LLVMCountStructElementTypes(t) : kind == LLVMArrayTypeKind ? LLVMGetArrayLength2(t)
																													 : LLVMGetVectorSize(t);
			Args elements;
			for (unsigned i = 0; i < count; ++i) {
				auto child = kind == LLVMStructTypeKind ? LLVMStructGetTypeAtIndex(t, i) : LLVMGetElementType(t);
				auto value = self(self, child);
				if (!value) {
					return nullptr;
				}
				elements.push_back(value);
			}
			if (kind == LLVMStructTypeKind) {
				return LLVMConstStructInContext(ctx, elements.data(), count, false);
			}
			return kind == LLVMArrayTypeKind ? LLVMConstArray2(LLVMGetElementType(t), elements.data(), count) : LLVMConstVector(elements.data(), count);
		}
		if (cursor >= data.size()) {
			return nullptr;
		}
		auto &lane = data[cursor++];
		switch (lane.getType()) {
			case EbtDouble:
				return t == f32 || t == f16 ? LLVMConstReal(t, lane.getDConst()) : nullptr;
			case EbtInt8:
				return t == i8 ? LLVMConstInt(t, lane.getI8Const(), true) : nullptr;
			case EbtUint8:
				return t == i8 ? LLVMConstInt(t, lane.getU8Const(), false) : nullptr;
			case EbtInt16:
				return t == i16 ? LLVMConstInt(t, lane.getI16Const(), true) : nullptr;
			case EbtUint16:
				return t == i16 ? LLVMConstInt(t, lane.getU16Const(), false) : nullptr;
			case EbtInt:
				return t == i32 ? number(lane.getIConst()) : nullptr;
			case EbtUint:
				return t == i32 ? number(lane.getUConst()) : nullptr;
			case EbtBool:
				return t == boolean ? LLVMConstInt(t, lane.getBConst(), false) : nullptr;
			default:
				return nullptr;
		}
	};
	auto result = build(build, ty);
	return result && cursor == data.size() ? result : reject("constant dimensions or scalar type");
}

// LLVM's logical SPIR-V address spaces 7 and 8 represent Input and Output.
static Value io(Stage &s, Type t, const char *name, bool input, spv::Decoration d, unsigned value, const TQualifier &q) {
	if (q.patch) {
		return s.reject("interface qualifier");
	}
	Value var = LLVMAddGlobalInAddressSpace(s.module, t, name, input ? 7 : 8);
	std::vector<LLVMMetadataRef> metadata;
	auto decorate = [&](spv::Decoration dec, int n = -1) {
		LLVMMetadataRef fields[] = { LLVMValueAsMetadata(s.number(unsigned(dec))), LLVMValueAsMetadata(s.number(n)) };
		metadata.push_back(LLVMMDNodeInContext2(s.ctx, fields, n == -1 ? 1 : 2));
	};
	decorate(d, value);
	if (q.hasIndex()) {
		decorate(spv::Decoration::Index, q.getIndex());
	}
	if (q.hasComponent()) {
		decorate(spv::Decoration::Component, q.layoutComponent);
	}
	if (q.sample) {
		decorate(spv::Decoration::Sample);
	}
	if (q.invariant) {
		decorate(spv::Decoration::Invariant);
	}
	if (q.flat) {
		decorate(spv::Decoration::Flat);
	}
	if (q.nopersp) {
		decorate(spv::Decoration::NoPerspective);
	}
	if (q.centroid) {
		decorate(spv::Decoration::Centroid);
	}
	const char key[] = "spirv.Decorations";
	LLVMGlobalSetMetadata(var, LLVMGetMDKindIDInContext(s.ctx, key, sizeof(key) - 1), LLVMMDNodeInContext2(s.ctx, metadata.data(), metadata.size()));
	return var;
}

Value Stage::helper_invocation(const TQualifier &q) {
	if (!helper_input) {
		helper_input = io(*this, boolean, "gl_HelperInvocation", true, spv::Decoration::BuiltIn, unsigned(spv::BuiltIn::HelperInvocation), q);
	}
	return helper_input;
}

Value Stage::interface(TIntermSymbol *symbol) {
	auto &var = interfaces[symbol->getId()];
	if (var) {
		return var;
	}
	const auto &q = symbol->getQualifier();
	auto t = type(symbol->getType());
	if (t && (q.storage == EvqGlobal || q.storage == EvqShared)) {
		if (symbol->isArray()) {
			nested_layout = true;
		}
		var = LLVMAddGlobalInAddressSpace(module, t, symbol->getName().c_str(), q.storage == EvqShared ? 3 : 10);
		LLVMSetLinkage(var, LLVMInternalLinkage);
		LLVMSetInitializer(var, LLVMGetUndef(t));
		return var;
	}
	if (!t || symbol->isStruct() || (!q.isPipeInput() && !q.isPipeOutput())) {
		return reject("resource " + std::string(symbol->getName().c_str()) + " " + symbol->getType().getCompleteString().c_str());
	}
	auto dec = spv::Decoration::BuiltIn;
	unsigned value;
	switch (q.builtIn) {
		case EbvSubGroupInvocation:
		case EbvSubgroupInvocation2:
			value = unsigned(spv::BuiltIn::SubgroupLocalInvocationId);
			break;
		case EbvSubGroupSize:
		case EbvSubgroupSize2:
			value = unsigned(spv::BuiltIn::SubgroupSize);
			break;
		case EbvHelperInvocation:
			var = helper_invocation(q);
			return var;
		case EbvNumWorkGroups:
			value = unsigned(spv::BuiltIn::NumWorkgroups);
			break;
		case EbvLocalInvocationIndex:
			value = unsigned(spv::BuiltIn::LocalInvocationIndex);
			break;
		case EbvVertexIndex:
			value = unsigned(spv::BuiltIn::VertexIndex);
			break;
		case EbvInstanceIndex:
			value = unsigned(spv::BuiltIn::InstanceIndex);
			break;
		case EbvFragDepth:
			value = unsigned(spv::BuiltIn::FragDepth);
			break;
		case EbvFragCoord:
			value = unsigned(spv::BuiltIn::FragCoord);
			break;
		case EbvFace:
			value = unsigned(spv::BuiltIn::FrontFacing);
			break;
		case EbvGlobalInvocationId:
			value = unsigned(spv::BuiltIn::GlobalInvocationId);
			break;
		case EbvLocalInvocationId:
			value = unsigned(spv::BuiltIn::LocalInvocationId);
			break;
		case EbvWorkGroupId:
			value = unsigned(spv::BuiltIn::WorkgroupId);
			break;
		case EbvNone:
			if (!q.hasLocation()) {
				return reject("missing location");
			}
			dec = spv::Decoration::Location;
			value = q.layoutLocation;
			break;
		default:
			return reject("built-in " + std::string(symbol->getName().c_str()));
	}
	var = io(*this, t, symbol->getName().c_str(), q.isPipeInput(), dec, value, q);
	return var;
}

Value Stage::temporary(Type t, const char *name) {
	auto entry = LLVMGetEntryBasicBlock(fn);
	auto alloc = LLVMCreateBuilderInContext(ctx);
	if (auto first = LLVMGetFirstInstruction(entry)) {
		LLVMPositionBuilderBefore(alloc, first);
	} else {
		LLVMPositionBuilderAtEnd(alloc, entry);
	}
	auto var = LLVMBuildAlloca(alloc, t, name);
	LLVMDisposeBuilder(alloc);
	return var;
}

Value Stage::address(TIntermTyped *node, bool *atomic_volatile) {
	if (auto *symbol = node->getAsSymbolNode()) {
		auto it = locals.find(symbol->getId());
		if (it != locals.end()) {
			return it->second;
		}
		if (symbol->getBasicType() == EbtSampler) {
			return reject("opaque lvalue");
		}
		if (symbol->getQualifier().storage != EvqTemporary && symbol->getQualifier().storage != EvqConstReadOnly) {
			return interface(symbol);
		}
		Type t = type(node->getType());
		if (!t) {
			return reject("local type");
		}
		// InstCombine rewrites local array GEPs as byte offsets. LLVM 23's
		// SPIR-V pointer legalizer cannot recover the vector element type.
		if (symbol->isArray() && symbol->isVector()) {
			nested_layout = true;
		}
		auto var = temporary(t, symbol->getName().c_str());
		locals[symbol->getId()] = var;
		return var;
	}
	if (auto *binary = node->getAsBinaryNode()) {
		if (binary->getOp() == EOpIndexDirectStruct || binary->getLeft()->isMatrix() || binary->getLeft()->isArray()) {
			if (auto ptr = indexed_access(binary, nullptr, true, atomic_volatile); ptr || !error.empty()) {
				return ptr;
			}
		}
		if ((binary->getOp() == EOpIndexDirect || binary->getOp() == EOpIndexIndirect) && (binary->getLeft()->isVector() || binary->getLeft()->isMatrix()) && !binary->getLeft()->isArray()) {
			auto ptr = address(binary->getLeft());
			auto lane = expression(binary->getRight());
			if (!ptr || !lane) {
				return nullptr;
			}
			Value indices[] = { number(0), lane };
			return LLVMBuildGEP2(b, type(binary->getLeft()->getType()), ptr, indices, 2, "");
		}
		if (binary->getOp() == EOpIndexDirectStruct && binary->getLeft()->getBasicType() == EbtStruct) {
			auto *field = binary->getRight()->getAsConstantUnion();
			auto ty = type(binary->getLeft()->getType());
			if (!field || !ty) {
				return reject("structure field");
			}
			auto ptr = address(binary->getLeft());
			return ptr ? LLVMBuildStructGEP2(b, ty, ptr, field->getConstArray()[0].getIConst(), "") : nullptr;
		}
		if (binary->getOp() == EOpIndexDirectStruct && node->getQualifier().builtIn == EbvPointSize &&
				source.getStage() == EShLangVertex && binary->getLeft()->getQualifier().isPipeOutput()) {
			if (!point_size) {
				point_size = io(*this, f32, "gl_PointSize", false, spv::Decoration::BuiltIn, unsigned(spv::BuiltIn::PointSize), node->getQualifier());
			}
			return point_size;
		}
		if (binary->getOp() == EOpIndexDirectStruct && node->getQualifier().builtIn == EbvPosition &&
				source.getStage() == EShLangVertex && binary->getLeft()->getQualifier().isPipeOutput()) {
			if (!position) {
				position = io(*this, LLVMVectorType(f32, 4), "gl_Position", false, spv::Decoration::BuiltIn, unsigned(spv::BuiltIn::Position), node->getQualifier());
			}
			return position;
		}
		if ((binary->getOp() == EOpIndexDirect || binary->getOp() == EOpIndexIndirect) && binary->getLeft()->isArray()) {
			auto *l = binary->getLeft();
			// A constant zero subscript on a global can disappear before
			// instruction selection. Retain every dimension in one GEP.
			if (l->getType().isArrayOfArrays() || l->getAsBinaryNode()) {
				std::vector<TIntermTyped *> subscripts;
				auto *root = node;
				while (auto *step = root->getAsBinaryNode()) {
					if ((step->getOp() != EOpIndexDirect && step->getOp() != EOpIndexIndirect) || !step->getLeft()->isArray()) {
						break;
					}
					subscripts.push_back(step->getRight());
					root = step->getLeft();
				}
				if (root->getAsSymbolNode() && root->getType().isArrayOfArrays()) {
					nested_layout = true;
					auto ptr = address(root);
					Args indices{ number(0) };
					for (auto it = subscripts.rbegin(); it != subscripts.rend(); ++it) {
						auto idx = expression(*it);
						if (!idx || LLVMTypeOf(idx) != i32) {
							return reject("multidimensional array index");
						}
						indices.push_back(idx);
					}
					return ptr ? LLVMBuildGEP2(b, type(root->getType()), ptr, indices.data(), indices.size(), "") : nullptr;
				}
			}
			// A split GEP for member zero can lose the struct index in SROA.
			// Keep both indices together for local arrays inside structures.
			auto *member = l->getAsBinaryNode();
			if (member && member->getOp() == EOpIndexDirectStruct && member->getLeft()->getBasicType() == EbtStruct) {
				auto *field = member->getRight()->getAsConstantUnion();
				auto ty = type(member->getLeft()->getType());
				auto ptr = address(member->getLeft());
				auto lane = expression(binary->getRight());
				if (!field || !ty || !ptr || !lane || LLVMTypeOf(lane) != i32) {
					return reject("structure array index");
				}
				nested_layout = true;
				Value indices[] = { number(0), number(field->getConstArray()[0].getIConst()), lane };
				return LLVMBuildGEP2(b, ty, ptr, indices, 3, "");
			}
			if (l->getType().isUnsizedArray()) {
				return reject("unmapped runtime array");
			}
			auto layout = type(l->getType());
			if (!layout || (!l->getAsSymbolNode() && !l->getAsBinaryNode())) {
				return reject("array storage " + std::string(l->getType().getCompleteString().c_str()).substr(0, 100));
			}
			auto ptr = address(l);
			auto lane = expression(binary->getRight());
			if (!ptr || !lane) {
				return nullptr;
			}
			Value indices[] = { number(0), lane };
			return LLVMBuildGEP2(b, layout, ptr, indices, 2, "");
		}
	}
	return reject("lvalue " + std::to_string(node->getAsOperator() ? int(node->getAsOperator()->getOp()) : -1) + " " + node->getType().getCompleteString().c_str());
}

static void attribute(LLVMContextRef ctx, Value fn, const char *key, const std::string &value) {
	LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex, LLVMCreateStringAttribute(ctx, key, strlen(key), value.c_str(), value.size()));
}

void Stage::declare(TIntermAggregate *node) {
	auto &seq = node->getSequence();
	if (seq.empty() || !seq[0]->getAsAggregate() || seq[0]->getAsAggregate()->getOp() != EOpParameters) {
		reject("function parameters");
		return;
	}
	std::vector<Type> types;
	for (auto *param : seq[0]->getAsAggregate()->getSequence()) {
		auto *symbol = param->getAsSymbolNode();
		if (!symbol || !type(symbol->getType())) {
			reject("parameter type " + std::string(symbol ? symbol->getType().getBasicTypeString().c_str() : "unknown"));
			return;
		}
		types.push_back(symbol->getQualifier().isParamOutput() ? LLVMPointerTypeInContext(ctx, 0) : type(symbol->getType()));
		if (symbol->getBasicType() == EbtSampler && symbol->getType().getSampler().isCombined()) {
			types.push_back(sampler_type());
		}
	}
	auto ret = type(node->getType());
	if (!ret) {
		reject("function result");
		return;
	}
	std::string name = node->getName().c_str();
	bool entry = name == source.getEntryPointMangledName();
	auto sig = LLVMFunctionType(ret, types.data(), types.size(), false);
	Value function = LLVMAddFunction(module, entry ? "main" : name.c_str(), sig);
	functions[name] = function;
	signatures[function] = seq[0]->getAsAggregate();
	if (entry) {
		attribute(ctx, function, "hlsl.shader", kind);
		if (source.getStage() == EShLangFragment) {
			auto mode = [&](spv::ExecutionMode value) {
				LLVMMetadataRef args[] = { LLVMValueAsMetadata(function), LLVMValueAsMetadata(number(unsigned(value))) };
				LLVMAddNamedMetadataOperand(module, "spirv.ExecutionMode", LLVMMetadataAsValue(ctx, LLVMMDNodeInContext2(ctx, args, 2)));
			};
			if (source.getEarlyFragmentTests()) {
				mode(spv::ExecutionMode::EarlyFragmentTests);
			}
			if (source.isDepthReplacing()) {
				mode(spv::ExecutionMode::DepthReplacing);
				switch (source.getDepth()) {
					case EldGreater:
						mode(spv::ExecutionMode::DepthGreater);
						break;
					case EldLess:
						mode(spv::ExecutionMode::DepthLess);
						break;
					case EldUnchanged:
						mode(spv::ExecutionMode::DepthUnchanged);
						break;
					default:
						break;
				}
			}
		}
		if (source.getStage() == EShLangCompute) {
			attribute(ctx, function, "hlsl.numthreads", std::to_string(source.getLocalSize(0)) + "," + std::to_string(source.getLocalSize(1)) + "," + std::to_string(source.getLocalSize(2)));
		}
	} else {
		LLVMSetLinkage(function, LLVMInternalLinkage);
		// Eliminate copy-out pointers before InstCombine can lower vector
		// component addresses to byte offsets.
		for (auto t : types) {
			if (LLVMGetTypeKind(t) == LLVMPointerTypeKind) {
				auto attr = LLVMCreateEnumAttribute(ctx, LLVMGetEnumAttributeKindForName("alwaysinline", 12), 0);
				LLVMAddAttributeAtIndex(function, LLVMAttributeFunctionIndex, attr);
				break;
			}
		}
	}
}

void Stage::define(TIntermAggregate *node) {
	auto &seq = node->getSequence();
	fn = functions.at(node->getName().c_str());
	exit_edges = 0;
	locals.clear();
	resource_params.clear();
	sampler_params.clear();
	LLVMPositionBuilderAtEnd(b, block("entry"));
	unsigned i = 0;
	for (auto *param : seq[0]->getAsAggregate()->getSequence()) {
		auto *symbol = param->getAsSymbolNode();
		auto arg = LLVMGetParam(fn, i++);
		if (symbol->getBasicType() == EbtSampler) {
			if (symbol->isArray() || symbol->getQualifier().isParamOutput()) {
				reject("opaque parameter");
				return;
			}
			resource_params[symbol->getId()] = arg;
			if (symbol->getType().getSampler().isCombined()) {
				sampler_params[symbol->getId()] = LLVMGetParam(fn, i++);
			}
			continue;
		}
		if (symbol->getQualifier().isParamOutput()) {
			locals[symbol->getId()] = arg;
			continue;
		}
		auto var = LLVMBuildAlloca(b, LLVMTypeOf(arg), symbol->getName().c_str());
		LLVMBuildStore(b, arg, var);
		locals[symbol->getId()] = var;
	}
	for (size_t j = 1; j < seq.size(); ++j) {
		statement(seq[j]);
	}
	if (!terminated()) {
		if (node->getBasicType() == EbtVoid) {
			++exit_edges;
			LLVMBuildRetVoid(b);
		} else {
			LLVMBuildUnreachable(b);
		}
	}
	// Multiple early exits in one function often yield overlapping selections
	// when LLVM 23 folds branches into a shared return or loop latch.
	multiple_exits |= exit_edges > 2;
}

bool Stage::lower() {
	switch (source.getStage()) {
		case EShLangVertex:
			kind = "vertex";
			break;
		case EShLangFragment:
			kind = "pixel";
			break;
		case EShLangCompute:
			kind = "compute";
			break;
		default:
			reject("stage");
			return false;
	}
	if (source.getXfbMode() || source.getPostDepthCoverage() ||
			source.getPixelCenterInteger() || source.isLocalSizeSpecialized()) {
		reject("execution mode");
		return false;
	}
	LLVMSetDataLayout(module, "e-p:32:32-i64:64-n8:16:32:64-G10");
	if (source.getSpv().spv < EShTargetSpv_1_3) {
		reject("SPIR-V target exceeds the renderer version");
		return false;
	}
	LLVMSetTarget(module, spv_target.triple);
	auto *root = source.getTreeRoot()->getAsAggregate();
	if (!root) {
		reject("stage root");
		return false;
	}
	std::vector<TIntermAggregate *> bodies;
	for (auto *child : root->getSequence()) {
		auto *a = child->getAsAggregate();
		if (a && a->getOp() == EOpLinkerObjects) {
			for (auto *obj : a->getSequence()) {
				auto *sym = obj->getAsSymbolNode();
				if (!sym) {
					reject("linker object");
					break;
				}
				const auto &q = sym->getQualifier();
				if (sym->getBasicType() == EbtBlock && (q.storage == EvqUniform || q.storage == EvqBuffer)) {
					using spv::Capability;
					const auto &t = sym->getType();
					if (t.contains8BitInt()) {
						if (spv_target.version < EShTargetSpv_1_5) {
							reject("8-bit storage requires SPIR-V 1.5");
							break;
						}
						storage_caps.insert(q.isPushConstant() ? Capability::StoragePushConstant8 :
								q.storage == EvqBuffer ? Capability::StorageBuffer8BitAccess : Capability::UniformAndStorageBuffer8BitAccess);
					}
					if (t.contains16BitInt() || t.contains16BitFloat()) {
						storage_caps.insert(q.isPushConstant() ? Capability::StoragePushConstant16 :
								q.storage == EvqBuffer ? Capability::StorageBuffer16BitAccess : Capability::UniformAndStorageBuffer16BitAccess);
					}
				}
				if ((q.storage == EvqUniform || q.storage == EvqBuffer) && !q.isPushConstant()) {
					if (!q.hasBinding() || (sym->isArray() && (sym->getBasicType() != EbtSampler || sym->getType().isArrayOfArrays() || !type(sym->getType())))) {
						reject(std::string(sym->isArray() ? "descriptor array " : "missing descriptor binding ") + sym->getName().c_str());
						break;
					}
					resources.push_back(sym);
					auto key = std::make_pair(unsigned(q.hasSet() ? q.layoutSet : 0), unsigned(q.layoutBinding));
					if (sym->getBasicType() == EbtSampler && sym->getType().getSampler().isCombined()) {
						if (sym->isArray() || !image_type(sym->getType())) {
							reject("combined descriptor type " + std::string(sym->getType().getBasicTypeString().c_str()));
							break;
						}
						combined.insert(key);
					}
					if (!bindings.emplace(key, sym->isArray() ? sym->getType().getOuterArraySize() : 1).second) {
						reject("aliased descriptor binding");
						break;
					}
				}
				if (q.storage == EvqUniform && sym->getBasicType() == EbtBlock) {
					if (!layout(sym)) {
						break;
					}
					continue;
				}
				if (q.storage == EvqBuffer || sym->getBasicType() == EbtSampler || q.hasSpecConstantId() || q.storage == EvqConst) {
					continue;
				}
				if (q.isPipeOutput() && sym->isStruct() && sym->getType().getTypeName() == "gl_PerVertex") {
					continue;
				}
				if (q.builtIn != EbvNone) {
					continue;
				}
				if (!interface(sym)) {
					break;
				}
			}
		} else if (a && a->getOp() == EOpFunction) {
			declare(a);
			bodies.push_back(a);
		} else {
			reject("global initializer");
		}
		if (!error.empty()) {
			return false;
		}
	}
	if (!LLVMGetNamedFunction(module, "main")) {
		reject("entry point");
		return false;
	}
	for (auto *body : bodies) {
		define(body);
		if (!error.empty()) {
			return false;
		}
	}
	return true;
}
} // namespace shader_ir
