#define SPV_ENABLE_UTILITY_CODE
#include "stage.h"

#include <SPIRV/GLSL.std.450.h>

#include <cstring>

namespace shader_ir {
using spv::Op;
using Words = std::vector<uint32_t>;

// An imported operation carries no capability in the llc output. Add
// only capabilities needed by calls that survived dead code elimination.
static spv::Capability capability(Op op) {
	using spv::Capability;
	if (op >= Op::OpSDot && op <= Op::OpSUDotAccSat) {
		return Capability::DotProduct;
	}
	if (op >= Op::OpGroupNonUniformBroadcast && op <= Op::OpGroupNonUniformBallotFindMSB) {
		return Capability::GroupNonUniformBallot;
	}
	switch (op) {
		case Op::OpImageQuerySize:
		case Op::OpImageQuerySamples:
			return Capability::ImageQuery;
		case Op::OpFwidthCoarse:
		case Op::OpFwidthFine:
			return Capability::DerivativeControl;
		case Op::OpGroupNonUniformAllEqual:
			return Capability::GroupNonUniformVote;
		case Op::OpGroupNonUniformShuffleXor:
			return Capability::GroupNonUniformShuffle;
		case Op::OpGroupNonUniformShuffleUp:
		case Op::OpGroupNonUniformShuffleDown:
			return Capability::GroupNonUniformShuffleRelative;
		case Op::OpGroupNonUniformQuadBroadcast:
			return Capability::GroupNonUniformQuad;
		case Op::OpGroupNonUniformIAdd:
		case Op::OpGroupNonUniformFAdd:
		case Op::OpGroupNonUniformIMul:
		case Op::OpGroupNonUniformFMul:
			return Capability::GroupNonUniformArithmetic;
		default:
			return Capability::Shader;
	}
}

// The Vulkan instruction set in LLVM 23 does not expose all the core
// operations as intrinsics. Give the target a typed declaration and resolve
// only its surviving imports, after LLVM has optimized the stage.
Value Stage::native(Op op, Type result, Args args) {
	std::vector<Type> types;
	for (auto arg : args) {
		types.push_back(LLVMTypeOf(arg));
	}
	auto sig = LLVMFunctionType(result, types.data(), types.size(), false);
	std::string base = std::string("__spirv_") + (spv::OpToString(op) + 2);
	auto name = base;
	Value fn;
	for (unsigned i = 1; (fn = LLVMGetNamedFunction(module, name.c_str())) && LLVMGlobalGetValueType(fn) != sig; ++i) {
		name = base + "." + std::to_string(i);
	}
	if (!fn) {
		fn = LLVMAddFunction(module, name.c_str(), sig);
		auto mark = [&](const char *attr) {
			LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex, LLVMCreateEnumAttribute(ctx, LLVMGetEnumAttributeKindForName(attr, strlen(attr)), 0));
		};
		mark("nounwind");
		if (op == Op::OpTerminateInvocation) {
			mark("noreturn");
			mark("convergent");
		} else {
			mark("willreturn");
			// Storage image operations can communicate across invocations.
			if (op != Op::OpImageRead && op != Op::OpImageWrite) {
				mark("memory");
			}
		}
		if (capability(op) == spv::Capability::DotProduct) {
			// The input capability depends on the overload, independently
			// of the signedness and presence of an accumulator.
			auto input = spv::Capability::DotProductInputAll;
			if (types[0] == i32) {
				input = spv::Capability::DotProductInput4x8BitPacked;
			} else if (types[0] == LLVMVectorType(i8, 4)) {
				input = spv::Capability::DotProductInput4x8Bit;
			}
			dot_inputs.emplace(name, input);
		} else if (capability(op) != spv::Capability::Shader) {
			mark("convergent");
		}
		native_ops.emplace(name, op);
	}
	return LLVMBuildCall2(b, sig, fn, args.data(), args.size(), "");
}

namespace {
struct Matrix {
	unsigned type = 0, column = 0, width = 0;
};
} //namespace

// Keep storage layouts and LLVM's array-of-columns ABI intact. Only the SSA
// operands and result of a matrix instruction use OpTypeMatrix.
bool Stage::legalize_native(Words &words) {
	std::unordered_map<unsigned, Op> builtins;
	std::set<unsigned> packed_dots;
	std::unordered_map<unsigned, unsigned> literals;
	std::unordered_map<unsigned, Matrix> arrays;
	std::unordered_map<unsigned, unsigned> value_types;
	unsigned glsl_id = 0;
	auto is_matrix_ext = [&](size_t i) {
		return glsl_id && words[i + 3] == glsl_id && (words[i + 4] == GLSLstd450MatrixInverse || words[i + 4] == GLSLstd450Determinant);
	};
	std::set<spv::Capability> required, declared;
	bool other_linkage = false;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpDecorate && n >= 5 && words[i + 2] == unsigned(spv::Decoration::LinkageAttributes)) {
			const auto *name = reinterpret_cast<const char *>(words.data() + i + 3);
			auto size = (n - 4) * 4;
			if (!memchr(name, 0, size)) {
				return false;
			}
			auto found = native_ops.find(name);
			if (found != native_ops.end() && words[i + n - 1] == unsigned(spv::LinkageType::Import)) {
				builtins.emplace(words[i + 1], found->second);
				required.insert(capability(found->second));
				if (auto dot = dot_inputs.find(found->first); dot != dot_inputs.end()) {
					required.insert(dot->second);
					if (dot->second == spv::Capability::DotProductInput4x8BitPacked) {
						packed_dots.insert(words[i + 1]);
					}
				}
			} else {
				other_linkage = true;
			}
		} else if (op == Op::OpCapability && n == 2) {
			declared.insert(spv::Capability(words[i + 1]));
		} else if (op == Op::OpConstantNull && n == 3) {
			literals[words[i + 2]] = 0;
		} else if (op == Op::OpConstant && n == 4) {
			literals[words[i + 2]] = words[i + 3];
		} else if (op == Op::OpTypeArray && n == 4 && literals.count(words[i + 3])) {
			arrays[words[i + 1]] = { 0, words[i + 2], literals.at(words[i + 3]) };
		} else if (op == Op::OpExtInstImport && n == 6 && !memcmp(words.data() + i + 2, "GLSL.std.450", sizeof("GLSL.std.450"))) {
			glsl_id = words[i + 1];
		} else if (n >= 3 && arrays.count(words[i + 1])) {
			bool has_result, typed;
			spv::HasResultAndType(op, &has_result, &typed);
			if (typed) {
				value_types[words[i + 2]] = words[i + 1];
			}
		}
		i += n;
	}
	if (builtins.empty() && !matrix_ext) {
		return true;
	}

	Words result(words.begin(), words.begin() + 5);
	for (auto cap : required) {
		if (!declared.count(cap)) {
			result.insert(result.end(), { (2u << 16) | unsigned(Op::OpCapability), unsigned(cap) });
		}
	}
	Words declarations;
	std::map<std::pair<unsigned, unsigned>, unsigned> matrices;
	auto declare_matrix = [&](Matrix &matrix) {
		if (matrix.width < 2 || matrix.width > 4) {
			return false;
		}
		auto &ty = matrices[{ matrix.column, matrix.width }];
		if (!ty) {
			ty = result[3]++;
			declarations.insert(declarations.end(), { (4u << 16) | unsigned(Op::OpTypeMatrix), ty, matrix.column, matrix.width });
		}
		matrix.type = ty;
		return true;
	};
	auto convert = [&](const Matrix &m, unsigned source, unsigned type, unsigned dest) {
		Words values{ ((3 + m.width) << 16) | unsigned(Op::OpCompositeConstruct), type, dest };
		for (unsigned i = 0; i < m.width; ++i) {
			auto col = result[3]++;
			result.insert(result.end(), { (5u << 16) | unsigned(Op::OpCompositeExtract), m.column, col, source, i });
			values.push_back(col);
		}
		result.insert(result.end(), values.begin(), values.end());
	};
	size_t functions = 0;
	bool declaration = false;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpFunction && n == 5) {
			if (!functions) {
				functions = result.size();
			}
			declaration = builtins.count(words[i + 2]);
		}
		if (declaration) {
			if (op != Op::OpFunction && op != Op::OpFunctionParameter && op != Op::OpFunctionEnd) {
				return false;
			}
			declaration = op != Op::OpFunctionEnd;
		} else if ((op == Op::OpFunctionCall && n >= 4 && builtins.count(words[i + 3])) ||
				(op == Op::OpExtInst && n == 6 && is_matrix_ext(i))) {
			auto opcode = op == Op::OpExtInst ? op : builtins.at(words[i + 3]);
			if (opcode == Op::OpImageWrite) {
				// OpImageWrite has neither a result type nor a result ID.
				if (n != 7) {
					return false;
				}
				result.insert(result.end(), { (4u << 16) | unsigned(opcode), words[i + 4], words[i + 5], words[i + 6] });
				i += n;
				continue;
			}
			if (opcode == Op::OpTerminateInvocation) {
				// Replace exactly the noreturn call and its mandatory terminator.
				if (n != 4 || i + n >= words.size() || words[i + n] != ((1u << 16) | unsigned(Op::OpUnreachable))) {
					return false;
				}
				result.push_back((1u << 16) | unsigned(opcode));
				i += n + 1;
				continue;
			}
			auto ty = words[i + 1], id = words[i + 2];
			bool matrix = arrays.count(ty);
			if (matrix && !declare_matrix(arrays.at(ty))) {
				return false;
			}
			Words instruction{ unsigned(opcode), matrix ? arrays.at(ty).type : ty, matrix ? result[3]++ : id };
			if (op == Op::OpExtInst) {
				instruction.insert(instruction.end(), { glsl_id, words[i + 4] });
			}
			for (unsigned j = op == Op::OpExtInst ? 5 : 4; j < n; ++j) {
				auto arg = words[i + j];
				if (value_types.count(arg)) {
					auto &m = arrays.at(value_types.at(arg));
					if (!declare_matrix(m)) {
						return false;
					}
					auto tmp = result[3]++;
					convert(m, arg, m.type, tmp);
					arg = tmp;
				}
				if ((opcode == Op::OpVectorShuffle && j >= 6) || (opcode == Op::OpImageRead && j == 6) ||
						(j == 5 && (opcode == Op::OpGroupNonUniformBallotBitCount || capability(opcode) == spv::Capability::GroupNonUniformArithmetic))) {
					// Shuffle components, image masks and group operations are literals.
					if (!literals.count(arg)) {
						return false;
					}
					arg = literals.at(arg);
				}
				instruction.push_back(arg);
			}
			if (op == Op::OpFunctionCall && packed_dots.count(words[i + 3])) {
				instruction.push_back(unsigned(spv::PackedVectorFormat::PackedVectorFormat4x8Bit));
			}
			instruction[0] |= unsigned(instruction.size()) << 16;
			result.insert(result.end(), instruction.begin(), instruction.end());
			if (matrix) {
				convert(arrays.at(ty), instruction[2], ty, id);
			}
		} else if (!(op == Op::OpCapability && n == 2 && words[i + 1] == unsigned(spv::Capability::Linkage) && !other_linkage) &&
				!((op == Op::OpName || op == Op::OpDecorate) && n >= 2 && builtins.count(words[i + 1]))) {
			result.insert(result.end(), words.begin() + i, words.begin() + i + n);
		}
		i += n;
	}
	result.insert(result.begin() + functions, declarations.begin(), declarations.end());
	words.swap(result);
	return true;
}

// SPIRV-Cross may forward a shuffle into one arm of a Metal ternary.
// A neighbouring lane can then become inactive before the shuffle. Keep
// the result in SSA at the original call site after the final optimizer.
void Stage::keep_subgroup_results(Words &words) {
	Words result;
	size_t start = 0;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		auto op = Op(words[i] & 0xffff);
		if (op >= Op::OpGroupNonUniformElect && op <= Op::OpGroupNonUniformQuadSwap && n >= 4) {
			auto id = words[i + 2], tmp = words[3]++;
			if (result.empty()) {
				result.reserve(words.size());
			}
			result.insert(result.end(), words.begin() + start, words.begin() + i + n);
			result[result.size() - n + 2] = tmp;
			result.insert(result.end(), { (4u << 16) | unsigned(Op::OpCopyObject), words[i + 1], id, tmp });
			start = i + n;
		}
		i += n;
	}
	if (!result.empty()) {
		result.insert(result.end(), words.begin() + start, words.end());
		result[3] = words[3];
		words.swap(result);
	}
}
} // namespace shader_ir
