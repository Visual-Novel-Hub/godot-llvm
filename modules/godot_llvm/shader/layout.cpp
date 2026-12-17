#include "stage.h"

#include <algorithm>

namespace shader_ir {
// Build the buffer type separately from the value type. glslang supplies the
// byte sizes and strides. Explicit padding makes LLVM's packed types match.
const Stage::Layout *Stage::build_layout(const TType &t, TLayoutPacking packing, bool row_major, int stride) {
	auto order = t.getQualifier().layoutMatrix;
	if (order != ElmNone) {
		row_major = order == ElmRowMajor;
	}
	bool structure = !t.isArray() && t.isStruct();
	LayoutKey key{ structure ? t.getStruct() : nullptr, packing, row_major };
	if (structure) {
		if (t.getBasicType() == EbtStruct) {
			nested_layout = true;
		}
		auto found = struct_layouts.find(key);
		if (found != struct_layouts.end()) {
			return found->second;
		}
	}
	auto &out = layout_nodes.emplace_back();
	out.logical = type(t);
	if (!out.logical && t.getBasicType() != EbtBlock && !t.isUnsizedArray()) {
		return nullptr;
	}

	if (structure) {
		std::vector<Type> members;
		int offset = 0;
		auto pad = [&](int end) {
			if (end < offset || end > 65536) {
				return false;
			}
			// Even padding members need naturally aligned offsets in SPIR-V.
			// Reuse a narrow type already present in the block.
			while (offset < end) {
				if (offset % 4 == 0 && end - offset >= 4) {
					members.push_back(i32);
					offset += 4;
				} else if (t.contains8BitInt()) {
					members.push_back(i8);
					++offset;
				} else if (offset % 2 == 0 && end - offset >= 2 && (t.contains16BitInt() || t.contains16BitFloat())) {
					members.push_back(t.contains16BitInt() ? i16 : f16);
					offset += 2;
				} else {
					return false;
				}
			}
			return true;
		};
		for (auto &field : *t.getStruct()) {
			const auto &member = *field.type;
			auto child = build_layout(member, packing, row_major);
			if (!child) {
				return nullptr;
			}
			int size, step;
			int alignment = TIntermediate::getMemberAlignment(member, size, step, packing, false);
			if (alignment <= 0 || (size <= 0 && !member.isUnsizedArray()) || size > 65536 || member.getQualifier().coherent || member.getQualifier().volatil) {
				return nullptr;
			}
			auto &q = member.getQualifier();
			int start = q.hasOffset() ? q.layoutOffset : (offset + alignment - 1) / alignment * alignment;
			if (start % alignment || !pad(start)) {
				return nullptr;
			}
			out.fields.emplace_back(members.size(), child);
			if (member.isVector() && member.getVectorSize() == 3 && !member.isArray()) {
				// The next member can occupy the fourth lane of any vec3.
				members.insert(members.end(), 3, LLVMGetElementType(child->type));
			} else {
				members.push_back(child->type);
			}
			offset += size;
		}
		if (members.empty()) {
			return nullptr;
		}
		if (t.getBasicType() != EbtBlock) {
			int size, step;
			TIntermediate::getMemberAlignment(t, size, step, packing, false);
			if (!pad(size)) {
				return nullptr;
			}
		}
		out.type = LLVMStructTypeInContext(ctx, members.data(), members.size(), true);
		struct_layouts.emplace(key, &out);
	} else if (t.isArray() || t.isMatrix()) {
		if (t.isArray()) {
			runtime_header |= t.isUnsizedArray();
			nested_layout = true;
		}
		if (t.isMatrix() && row_major) {
			return nullptr;
		}
		int size, step;
		TIntermediate::getMemberAlignment(t, size, step, packing, false);
		if ((size <= 0 && !t.isUnsizedArray()) || size > 65536 || step <= 0) {
			return nullptr;
		}
		TType element(t, 0);
		out.element = build_layout(element, packing, row_major, step);
		if (!out.element) {
			return nullptr;
		}
		unsigned count = t.isArray() ? (t.isUnsizedArray() ? 0 : t.getOuterArraySize()) : t.getMatrixCols();
		out.type = LLVMArrayType2(out.element->type, count);
	} else {
		// Vulkan stores bool as a word. Array elements and matrix columns can
		// have a wider stride than their logical number of components.
		auto scalar = t.isVector() ? LLVMGetElementType(out.logical) : out.logical;
		if (scalar == boolean) {
			scalar = i32;
		}
		int bytes = scalar == i8 ? 1 : (scalar == i16 || scalar == f16 ? 2 : 4);
		int width = stride ? stride / bytes : t.getVectorSize();
		if (stride % bytes || width < t.getVectorSize() || width > 4) {
			return nullptr;
		}
		out.type = width == 1 ? scalar : LLVMVectorType(scalar, width);
	}
	return &out;
}

bool Stage::layout(TIntermSymbol *symbol) {
	const auto &q = symbol->getQualifier();
	if (symbol->isArray() || symbol->getBasicType() != EbtBlock || (!q.isPushConstant() && !q.hasBinding()) ||
			(q.layoutPacking != ElpStd430 && q.layoutPacking != ElpStd140)) {
		reject("block layout");
		return false;
	}
	auto info = build_layout(symbol->getType(), q.layoutPacking, false);
	if (!info) {
		reject("block layout " + std::string(symbol->getType().getTypeName().c_str()));
		return false;
	}
	layouts.emplace(symbol->getId(), info);
	if (q.isPushConstant()) {
		auto ptr = LLVMAddGlobalInAddressSpace(module, info->type, symbol->getName().c_str(), 13);
		LLVMSetExternallyInitialized(ptr, true);
		interfaces[symbol->getId()] = ptr;
	}
	return true;
}

// A runtime array is addressed by VulkanBuffer's element
// index. Its elements use the same type and field mapping as a uniform.
const Stage::Layout *Stage::storage_layout(TIntermSymbol *symbol) {
	auto cached = layouts.find(symbol->getId());
	if (cached != layouts.end()) {
		return cached->second;
	}
	auto &q = symbol->getQualifier();
	if (q.storage != EvqBuffer || (q.layoutPacking != ElpStd430 && q.layoutPacking != ElpStd140) || symbol->getBasicType() != EbtBlock ||
			symbol->getType().getStruct()->size() != 1) {
		return nullptr;
	}
	auto &array = *symbol->getType().getStruct()->front().type;
	auto &member = array.getQualifier();
	if (!array.isUnsizedArray() || (!q.volatil && member.volatil) ||
			(!q.volatil && !q.coherent && member.coherent) || (member.hasOffset() && member.layoutOffset != 0)) {
		return nullptr;
	}
	TType item(array, 0);
	if (q.volatil || q.coherent) {
		if (type(item) != i32) {
			return nullptr;
		}
		auto &qualified = q.volatil ? volatile_buffers : coherent_buffers;
		qualified.emplace(q.hasSet() ? unsigned(q.layoutSet) : 0, unsigned(q.layoutBinding));
	}
	int size, stride;
	TIntermediate::getMemberAlignment(array, size, stride, q.layoutPacking, false);
	auto item_layout = build_layout(item, q.layoutPacking, q.layoutMatrix == ElmRowMajor, stride);
	if (item_layout) {
		layouts.emplace(symbol->getId(), item_layout);
	}
	return item_layout;
}

// The access path is stored leaf first. Evaluate each dynamic index once,
// walking from the root, and transfer only the requested value.
Value Stage::indexed_access(TIntermBinary *node, TIntermTyped *rhs, bool pointer, bool *atomic_volatile) {
	Access access;
	TIntermTyped *root = node;
	while (auto *step = root->getAsBinaryNode()) {
		auto op = step->getOp();
		if (op != EOpIndexDirectStruct && op != EOpIndexDirect && op != EOpIndexIndirect) {
			return nullptr;
		}
		access.path.push_back(step);
		root = step->getLeft();
	}
	auto *symbol = root->getAsSymbolNode();
	if (!symbol || symbol->getBasicType() != EbtBlock) {
		return nullptr;
	}
	const Layout *info;
	auto &q = symbol->getQualifier();
	access.pointer = pointer;
	if ((rhs || pointer) && (q.storage != EvqBuffer || q.readonly)) {
		return nullptr;
	}
	// Without storage image atomics, volumetric fog uses volatile counters
	// and FSR 2 uses coherent depth buffers for atomic max and plain stores.
	if (q.volatil || q.coherent) {
		if ((pointer && !atomic_volatile) || q.storage != EvqBuffer || access.path.size() != 2 || symbol->getType().getStruct()->size() != 1 ||
				!access.path.back()->getType().isUnsizedArray() || type(node->getType()) != i32) {
			return reject("buffer memory qualifier");
		}
		if (atomic_volatile) {
			*atomic_volatile = q.volatil;
		}
		// LLVM cannot see the final descriptor decorations. Keep the
		// individual memory operations until SPIR-V emission.
		access.preserve_access = true;
	}
	// A fixed header followed by a runtime array needs the whole block as
	// the base pointer. Only a sole runtime array can use element indexing.
	auto &members = *symbol->getType().getStruct();
	bool block_storage = q.storage == EvqBuffer && (members.size() != 1 || !members.back().type->isUnsizedArray());
	if (q.storage == EvqUniform || block_storage) {
		nested_layout |= block_storage && !q.readonly;
		if (block_storage && !layouts.count(symbol->getId()) && !layout(symbol)) {
			return nullptr;
		}
		access.base = block_pointer(symbol);
		if (!access.base) {
			return nullptr;
		}
		info = layouts.at(symbol->getId());
	} else if (symbol->getQualifier().storage == EvqBuffer && access.path.size() >= 2 &&
			access.path.back()->getType().isUnsizedArray()) {
		info = storage_layout(symbol);
		if (!info) {
			return reject("storage structure layout " + std::string(symbol->getType().getTypeName().c_str()));
		}
		access.path.pop_back();
		auto index = expression(access.path.back()->getRight());
		if (!index || LLVMTypeOf(index) != i32) {
			return reject("storage structure index");
		}
		access.path.pop_back();
		access.base = element(symbol, info->type, index);
		if (!access.base) {
			return nullptr;
		}
	} else {
		return nullptr;
	}
	access.type = info->type;
	access.indices.push_back(number(0));
	Value src = rhs ? expression(rhs) : nullptr;
	if (rhs && (!src || LLVMTypeOf(src) != type(node->getType()))) {
		return reject("storage assignment type");
	}
	return transfer(*info, access, access.path.size(), src);
}

Value Stage::transfer(const Layout &info, Access &access, size_t depth, Value src) {
	// Keep a single GEP rooted in the physical block. Separate zero-offset
	// GEPs can fold away and lose a level of SPIR-V OpAccessChain indexing.
	auto exchange = [&](Type type, Value value) {
		auto ptr = access.indices.size() == 1 ? access.base : LLVMBuildGEP2(b, access.type, access.base, access.indices.data(), access.indices.size(), "");
		auto inst = value ? LLVMBuildStore(b, value, ptr) : LLVMBuildLoad2(b, type, ptr, "");
		if (access.preserve_access) {
			LLVMSetVolatile(inst, true);
		}
		return value ? value : inst;
	};
	auto logical = info.logical;
	if (!depth && !logical) {
		return reject("whole runtime block");
	}
	if (!depth && access.pointer) {
		if (logical != info.type) {
			return reject("packed storage lvalue");
		}
		return access.indices.size() == 1 ? access.base : LLVMBuildGEP2(b, access.type, access.base, access.indices.data(), access.indices.size(), "");
	}
	// An all-zero access chain can fold to the enclosing block pointer.
	// LLVM 23 cannot legalize an aggregate load through that pointer.
	// Load individual elements instead, including for SSBO elements.
	bool first_array = info.element && std::all_of(access.indices.begin(), access.indices.end(), LLVMIsNull);
	// A buffer array carries ArrayStride in SPIR-V, so it cannot receive a
	// direct store of an undecorated local array even if LLVM types match.
	if (!depth && info.type == logical && !first_array && !(src && info.element)) {
		return exchange(logical, src);
	}
	auto child = [&](unsigned index, Value subscript) -> Value {
		auto part = src && !depth ? LLVMBuildExtractValue(b, src, index, "") : src;
		auto descend = [&](const Layout &child_layout, Value sub) {
			access.indices.push_back(sub);
			auto value = transfer(child_layout, access, depth ? depth - 1 : 0, part);
			access.indices.pop_back();
			return value;
		};
		if (info.element) {
			return descend(*info.element, subscript);
		}
		if (index >= info.fields.size()) {
			return reject("structure index");
		}
		auto [member, field] = info.fields[index];
		if (LLVMGetTypeKind(field->type) == LLVMVectorTypeKind && LLVMGetVectorSize(field->type) == 3) {
			if (depth > 1 || access.pointer) {
				return reject("packed vector component");
			}
			auto vec = part ? part : LLVMGetUndef(field->type);
			if (part && field->logical != field->type) {
				vec = LLVMBuildZExt(b, part, field->type, "");
			}
			for (unsigned lane = 0; lane < 3; ++lane) {
				access.indices.push_back(number(member + lane));
				auto value = exchange(LLVMGetElementType(field->type), part ? LLVMBuildExtractElement(b, vec, number(lane), "") : nullptr);
				access.indices.pop_back();
				if (!part) {
					vec = LLVMBuildInsertElement(b, vec, value, number(lane), "");
				}
			}
			if (part) {
				return part;
			}
			return field->type == field->logical ? vec : LLVMBuildICmp(b, LLVMIntNE, vec, LLVMConstNull(field->type), "");
		}
		return descend(*field, number(member));
	};
	if (depth) {
		auto step = access.path[depth - 1];
		if (info.element) {
			auto index = expression(step->getRight());
			if (!index || LLVMTypeOf(index) != i32) {
				return reject("block array index");
			}
			return child(0, index);
		}
		auto field = step->getRight()->getAsConstantUnion();
		if (!field || step->getOp() != EOpIndexDirectStruct) {
			return reject("block field");
		}
		return child(field->getConstArray()[0].getIConst(), nullptr);
	}
	if (info.element || !info.fields.empty()) {
		auto result = LLVMGetUndef(logical);
		unsigned count = info.element ? LLVMGetArrayLength2(logical) : info.fields.size();
		for (unsigned i = 0; i < count; ++i) {
			auto v = child(i, number(i));
			if (!v) {
				return nullptr;
			}
			if (!src) {
				result = LLVMBuildInsertValue(b, result, v, i, "");
			}
		}
		return src ? src : result;
	}
	if (src) {
		// Expand Vulkan booleans and pad array elements to their declared stride.
		bool vector = LLVMGetTypeKind(logical) == LLVMVectorTypeKind;
		auto scalar = vector ? LLVMGetElementType(logical) : logical;
		auto value = scalar == boolean ? LLVMBuildZExt(b, src, vector ? LLVMVectorType(i32, LLVMGetVectorSize(logical)) : i32, "") : src;
		if (LLVMTypeOf(value) != info.type) {
			auto padded = LLVMConstNull(info.type);
			unsigned width = vector ? LLVMGetVectorSize(logical) : 1;
			for (unsigned i = 0; i < width; ++i) {
				auto lane = vector ? LLVMBuildExtractElement(b, value, number(i), "") : value;
				padded = LLVMBuildInsertElement(b, padded, lane, number(i), "");
			}
			value = padded;
		}
		exchange(info.type, value);
		return src;
	}
	auto v = exchange(info.type, nullptr);
	if (LLVMGetTypeKind(info.type) == LLVMVectorTypeKind) {
		bool vector = LLVMGetTypeKind(logical) == LLVMVectorTypeKind;
		if (!vector) {
			v = LLVMBuildExtractElement(b, v, number(0), "");
		} else if (LLVMGetVectorSize(logical) < LLVMGetVectorSize(info.type)) {
			Value lanes[] = { number(0), number(1), number(2) };
			v = LLVMBuildShuffleVector(b, v, LLVMGetUndef(info.type), LLVMConstVector(lanes, LLVMGetVectorSize(logical)), "");
		}
	}
	if (logical != LLVMTypeOf(v)) {
		return LLVMBuildICmp(b, LLVMIntNE, v, LLVMConstNull(LLVMTypeOf(v)), "");
	}
	return v;
}
} // namespace shader_ir
