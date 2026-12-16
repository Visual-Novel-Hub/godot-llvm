#include "stage.h"

#include <SPIRV/GLSL.std.450.h>

#include <cstring>
#include <spirv.hpp11>

namespace shader_ir {
// Use the SPIR-V target's demangled GLSL builtins for operations without a
// matching LLVM intrinsic. For example, llvm.minnum maps to NMin while
// the GLSL min operation requires FMin.
Value Stage::glsl(GLSLstd450 op, Type result, Args args) {
	const char *name;
#define GLSL_NAME(m_op) \
	case GLSLstd450##m_op: \
		name = #m_op; \
		break
	switch (op) {
		GLSL_NAME(Acosh);
		GLSL_NAME(Asinh);
		GLSL_NAME(Atanh);
		GLSL_NAME(Determinant);
		GLSL_NAME(FClamp);
		GLSL_NAME(FMax);
		GLSL_NAME(FMin);
		GLSL_NAME(FSign);
		GLSL_NAME(FrexpStruct);
		GLSL_NAME(Ldexp);
		GLSL_NAME(MatrixInverse);
		GLSL_NAME(ModfStruct);
		GLSL_NAME(PackSnorm2x16);
		GLSL_NAME(PackSnorm4x8);
		GLSL_NAME(PackUnorm2x16);
		GLSL_NAME(PackUnorm4x8);
		GLSL_NAME(SSign);
		GLSL_NAME(UnpackSnorm2x16);
		GLSL_NAME(UnpackSnorm4x8);
		GLSL_NAME(UnpackUnorm2x16);
		GLSL_NAME(UnpackUnorm4x8);
		default:
			return reject("GLSL extended instruction");
	}
#undef GLSL_NAME
	glsl_ops.insert(unsigned(op));
	return builtin(name, result, std::move(args));
}

Value Stage::builtin(const char *name, Type result, Args args) {
	std::string symbol = "_Z" + std::to_string(strlen(name)) + name;
	std::vector<Type> types;
	for (auto arg : args) {
		auto t = LLVMTypeOf(arg);
		types.push_back(t);
		if (LLVMGetTypeKind(t) == LLVMArrayTypeKind) {
			matrix_ext = true;
			symbol += "A" + std::to_string(LLVMGetArrayLength2(t)) + "_";
			t = LLVMGetElementType(t);
		}
		if (LLVMGetTypeKind(t) == LLVMVectorTypeKind) {
			symbol += "Dv" + std::to_string(LLVMGetVectorSize(t)) + "_";
			t = LLVMGetElementType(t);
		}
		if (t == f32) {
			symbol += "f";
		} else if (t == f16) {
			symbol += "Dh";
		} else if (t == i32) {
			symbol += "j";
		} else if (t == i16) {
			symbol += "s";
		} else {
			return reject("GLSL builtin argument");
		}
	}
	auto sig = LLVMFunctionType(result, types.data(), types.size(), false);
	auto callee = LLVMGetNamedFunction(module, symbol.c_str());
	if (!callee) {
		callee = LLVMAddFunction(module, symbol.c_str(), sig);
		for (const char *attr : { "nounwind", "willreturn", "memory" }) {
			LLVMAddAttributeAtIndex(callee, LLVMAttributeFunctionIndex, LLVMCreateEnumAttribute(ctx, LLVMGetEnumAttributeKindForName(attr, strlen(attr)), 0));
		}
	} else if (LLVMGlobalGetValueType(callee) != sig) {
		return reject("builtin overload");
	}
	return LLVMBuildCall2(b, sig, callee, args.data(), args.size(), "");
}

// GLSL exposes the high half through an output parameter. LLVM's
// add/sub overflow intrinsics use a boolean carry, whereas the SPIR-V
// extended multiplication builtins produce two full-width integers.
Value Stage::extended_integer(TIntermAggregate *node) {
	auto op = node->getOp();
	const bool product = op == EOpUMulExtended || op == EOpIMulExtended;
	auto &args = node->getSequence();
	if (args.size() != (product ? 4 : 3)) {
		return reject("extended integer signature");
	}
	auto x = expression(args[0]->getAsTyped());
	auto y = expression(args[1]->getAsTyped());
	auto high = address(args[2]->getAsTyped());
	auto low = product ? address(args[3]->getAsTyped()) : nullptr;
	if (!x || !y || !high || (product && !low)) {
		return reject("extended integer result");
	}
	auto t = LLVMTypeOf(x);
	if (!product) {
		auto pair = intrinsic(op == EOpAddCarry ? "llvm.uadd.with.overflow" : "llvm.usub.with.overflow", { x, y });
		if (!pair) {
			return nullptr;
		}
		LLVMBuildStore(b, LLVMBuildZExt(b, LLVMBuildExtractValue(b, pair, 1, ""), t, ""), high);
		return LLVMBuildExtractValue(b, pair, 0, "");
	}
	Type fields[] = { t, t };
	auto pair = builtin(op == EOpUMulExtended ? "__spirv_UMulExtended" : "__spirv_SMulExtended", LLVMStructTypeInContext(ctx, fields, 2, false), { x, y });
	if (!pair) {
		return nullptr;
	}
	LLVMBuildStore(b, LLVMBuildExtractValue(b, pair, 1, ""), high);
	return LLVMBuildStore(b, LLVMBuildExtractValue(b, pair, 0, ""), low);
}

// LLVM's i32 is signless. Metal requires the second member of a frexp
// result to be signed. Give the operation its own result type and bitcast
// the exponent back, leaving unrelated { float, uint } structures alone.
static bool signed_exponents(std::vector<uint32_t> &words, unsigned glsl) {
	using spv::Op;
	using Words = std::vector<uint32_t>;
	Words out(words.begin(), words.begin() + 5), types;
	std::unordered_map<unsigned, unsigned> widths, vectors, pairs;
	std::unordered_map<unsigned, std::pair<unsigned, unsigned>> fields;
	unsigned integer = 0;
	size_t functions = 0;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpTypeInt && n == 4 && words[i + 2] == 32 && words[i + 3] == 1) {
			integer = words[i + 1];
		} else if (op == Op::OpTypeVector && n == 4) {
			widths[words[i + 1]] = words[i + 3];
			if (words[i + 2] == integer) {
				vectors[words[i + 3]] = words[i + 1];
			}
		} else if (op == Op::OpTypeStruct && n == 4) {
			fields[words[i + 1]] = { words[i + 2], words[i + 3] };
		} else if (op == Op::OpFunction && !functions) {
			functions = out.size();
		}
		if (op == Op::OpExtInst && n == 6 && words[i + 3] == glsl && words[i + 4] == GLSLstd450FrexpStruct) {
			auto ty = words[i + 1];
			if (!fields.count(ty)) {
				return false;
			}
			auto [fraction, exponent] = fields.at(ty);
			if (!integer) {
				integer = out[3]++;
				types.insert(types.end(), { (4u << 16) | unsigned(Op::OpTypeInt), integer, 32, 1 });
			}
			unsigned signed_type = integer;
			if (widths.count(exponent)) {
				auto width = widths.at(exponent);
				auto &vec = vectors[width];
				if (!vec) {
					vec = out[3]++;
					types.insert(types.end(), { (4u << 16) | unsigned(Op::OpTypeVector), vec, integer, width });
				}
				signed_type = vec;
			}
			auto &pair = pairs[ty];
			if (!pair) {
				pair = out[3]++;
				types.insert(types.end(), { (4u << 16) | unsigned(Op::OpTypeStruct), pair, fraction, signed_type });
			}
			auto value = out[3]++, x = out[3]++, e = out[3]++, bits = out[3]++;
			out.insert(out.end(), { words[i], pair, value, glsl, GLSLstd450FrexpStruct, words[i + 5], (5u << 16) | unsigned(Op::OpCompositeExtract), fraction, x, value, 0, (5u << 16) | unsigned(Op::OpCompositeExtract), signed_type, e, value, 1, (4u << 16) | unsigned(Op::OpBitcast), exponent, bits, e, (5u << 16) | unsigned(Op::OpCompositeConstruct), ty, words[i + 2], x, bits });
		} else {
			out.insert(out.end(), words.begin() + i, words.begin() + i + n);
		}
		i += n;
	}
	out.insert(out.begin() + functions, types.begin(), types.end());
	words.swap(out);
	return true;
}

// LLVM 23's generateExtInst selects the GLSL instruction number but labels
// demangled calls with OpenCL.std. Use the existing GLSL import if possible.
// Never reinterpret an unknown instruction in the other instruction set.
bool Stage::legalize_glsl(std::vector<uint32_t> &words) {
	using spv::Op;
	unsigned glsl_id = 0, cl_id = 0;
	size_t import = 0;
	bool frexp = false;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpExtInstImport) {
			if (n == 5 && !memcmp(words.data() + i + 2, "OpenCL.std", sizeof("OpenCL.std"))) {
				cl_id = words[i + 1];
				import = i;
			} else if (n == 6 && !memcmp(words.data() + i + 2, "GLSL.std.450", sizeof("GLSL.std.450"))) {
				glsl_id = words[i + 1];
			}
		} else if (op == Op::OpExtInst && n >= 5 && glsl_id && words[i + 3] == glsl_id) {
			frexp |= words[i + 4] == GLSLstd450FrexpStruct;
		} else if (op == Op::OpExtInst && n >= 5 && cl_id && words[i + 3] == cl_id) {
			if (!glsl_ops.count(words[i + 4])) {
				return false;
			}
			frexp |= words[i + 4] == GLSLstd450FrexpStruct;
			if (glsl_id) {
				words[i + 3] = glsl_id;
			}
		}
		i += n;
	}
	if (cl_id) {
		if (glsl_id) {
			words.erase(words.begin() + import, words.begin() + import + 5);
		} else {
			words.insert(words.begin() + import + 5, 0);
			words[import] = (6u << 16) | unsigned(Op::OpExtInstImport);
			memcpy(words.data() + import + 2, "GLSL.std.450", sizeof("GLSL.std.450"));
		}
	}
	return !frexp || signed_exponents(words, glsl_id ? glsl_id : cl_id);
}
} // namespace shader_ir
