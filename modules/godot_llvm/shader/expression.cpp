#include "stage.h"

#include <cstring>

namespace shader_ir {
static bool floating(TBasicType t) {
	return t == EbtFloat || t == EbtFloat16;
}
static bool signed_integer(TBasicType t) {
	return t == EbtInt || t == EbtInt16 || t == EbtInt8;
}

Value Stage::intrinsic(const char *name, Args args) {
	auto t = args.empty() ? nullptr : LLVMTypeOf(args[0]);
	auto id = LLVMLookupIntrinsicID(name, strlen(name));
	if (!id) {
		return reject(name);
	}
	bool overloaded = t && LLVMIntrinsicIsOverloaded(id);
	auto callee = LLVMGetIntrinsicDeclaration(module, id, overloaded ? &t : nullptr, overloaded ? 1 : 0);
	return LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args.data(), args.size(), "");
}

Value Stage::splat(Value x, int n) {
	if (n == 1 || LLVMGetTypeKind(LLVMTypeOf(x)) == LLVMVectorTypeKind) {
		return x;
	}
	auto type = LLVMVectorType(LLVMTypeOf(x), n);
	if (optimize_flow && !LLVMIsConstant(x)) {
		return native(spv::Op::OpCompositeConstruct, type, Args(n, x));
	}
	auto vec = LLVMGetUndef(type);
	vec = LLVMBuildInsertElement(b, vec, x, number(0), "");
	return LLVMBuildShuffleVector(b, vec, LLVMGetUndef(LLVMTypeOf(vec)), LLVMConstNull(LLVMVectorType(i32, n)), "");
}

Value Stage::binary(TOperator op, TIntermTyped *left, Value x, Value y) {
	if (LLVMGetTypeKind(LLVMTypeOf(x)) == LLVMArrayTypeKind || LLVMGetTypeKind(LLVMTypeOf(y)) == LLVMArrayTypeKind) {
		return matrix(op, x, y);
	}
	if (left->isStruct()) {
		return reject("structure operation");
	}
	const bool fp = floating(left->getBasicType());
	const bool sign = signed_integer(left->getBasicType());
	if (fp && (op == EOpVectorTimesScalar || op == EOpVectorTimesScalarAssign)) {
		if (LLVMGetTypeKind(LLVMTypeOf(y)) == LLVMVectorTypeKind) {
			std::swap(x, y);
		}
		return native(spv::Op::OpVectorTimesScalar, LLVMTypeOf(x), { x, y });
	}
	if (LLVMGetTypeKind(LLVMTypeOf(x)) == LLVMVectorTypeKind) {
		y = splat(y, LLVMGetVectorSize(LLVMTypeOf(x)));
	}
	if (LLVMGetTypeKind(LLVMTypeOf(y)) == LLVMVectorTypeKind) {
		x = splat(x, LLVMGetVectorSize(LLVMTypeOf(y)));
	}
	if (LLVMTypeOf(x) != LLVMTypeOf(y)) {
		return reject("operand types");
	}
	switch (op) {
		case EOpAdd:
		case EOpAddAssign:
			return fp ? LLVMBuildFAdd(b, x, y, "") : LLVMBuildAdd(b, x, y, "");
		case EOpSub:
		case EOpSubAssign:
			return fp ? LLVMBuildFSub(b, x, y, "") : LLVMBuildSub(b, x, y, "");
		case EOpMul:
		case EOpMulAssign:
		case EOpVectorTimesScalar:
		case EOpVectorTimesScalarAssign:
			return fp ? LLVMBuildFMul(b, x, y, "") : LLVMBuildMul(b, x, y, "");
		case EOpDiv:
		case EOpDivAssign:
			if (fp) {
				return LLVMBuildFDiv(b, x, y, "");
			}
			return sign ? LLVMBuildSDiv(b, x, y, "") : LLVMBuildUDiv(b, x, y, "");
		case EOpMod:
		case EOpModAssign:
			if (fp) {
				return native(spv::Op::OpFMod, LLVMTypeOf(x), { x, y });
			}
			return sign ? LLVMBuildSRem(b, x, y, "") : LLVMBuildURem(b, x, y, "");
		case EOpAnd:
		case EOpAndAssign:
			return LLVMBuildAnd(b, x, y, "");
		case EOpInclusiveOr:
		case EOpInclusiveOrAssign:
			return LLVMBuildOr(b, x, y, "");
		case EOpLogicalXor:
		case EOpExclusiveOr:
		case EOpExclusiveOrAssign:
			return LLVMBuildXor(b, x, y, "");
		case EOpLeftShift:
		case EOpLeftShiftAssign:
			return LLVMBuildShl(b, x, y, "");
		case EOpRightShift:
		case EOpRightShiftAssign:
			return sign ? LLVMBuildAShr(b, x, y, "") : LLVMBuildLShr(b, x, y, "");
		default:
			break;
	}
	LLVMIntPredicate ip;
	LLVMRealPredicate rp;
	switch (op) {
		case EOpEqual:
		case EOpVectorEqual:
			ip = LLVMIntEQ;
			rp = LLVMRealOEQ;
			break;
		case EOpNotEqual:
		case EOpVectorNotEqual:
			ip = LLVMIntNE;
			rp = LLVMRealUNE;
			break;
		case EOpGreaterThan:
			ip = sign ? LLVMIntSGT : LLVMIntUGT;
			rp = LLVMRealOGT;
			break;
		case EOpLessThan:
			ip = sign ? LLVMIntSLT : LLVMIntULT;
			rp = LLVMRealOLT;
			break;
		case EOpGreaterThanEqual:
			ip = sign ? LLVMIntSGE : LLVMIntUGE;
			rp = LLVMRealOGE;
			break;
		case EOpLessThanEqual:
			ip = sign ? LLVMIntSLE : LLVMIntULE;
			rp = LLVMRealOLE;
			break;
		default:
			return reject("binary " + std::to_string(op));
	}
	Value result = fp ? LLVMBuildFCmp(b, rp, x, y, "") : LLVMBuildICmp(b, ip, x, y, "");
	if (left->isVector() && (op == EOpEqual || op == EOpNotEqual)) {
		return intrinsic(op == EOpEqual ? "llvm.spv.all" : "llvm.spv.any", { result });
	}
	return result;
}

// GLSL out/inout parameters use copy-out semantics, including when caller
// arguments alias. Capture each lvalue once before evaluating the call.
Value Stage::call(TIntermAggregate *node) {
	auto it = functions.find(node->getName().c_str());
	if (it == functions.end()) {
		return reject("callee");
	}
	Value callee = it->second;
	auto &params = signatures.at(callee)->getSequence();
	auto &seq = node->getSequence();
	if (seq.size() != params.size()) {
		return reject("call arity");
	}
	Args args;
	struct Output {
		Type t;
		Value temp, dest;
		Type base;
		Args lanes;
	};
	std::vector<Output> outputs;
	for (unsigned i = 0; i < seq.size(); ++i) {
		auto *arg = seq[i]->getAsTyped();
		auto *param = params[i]->getAsSymbolNode();
		auto &q = param->getQualifier();
		if (param->getBasicType() == EbtSampler && param->getType().getSampler().isCombined()) {
			Value image = nullptr, sampler = nullptr;
			if (!sampled_pair(arg, image, sampler, true) || LLVMTypeOf(image) != LLVMTypeOf(LLVMGetParam(callee, args.size()))) {
				return reject("combined argument");
			}
			args.push_back(image);
			args.push_back(sampler);
			continue;
		}
		Value value;
		if (q.isParamOutput()) {
			auto t = type(arg->getType());
			auto *target = arg->getAsBinaryNode();
			Args lanes;
			if (target && target->getOp() == EOpVectorSwizzle) {
				for (auto *lane : target->getRight()->getAsAggregate()->getSequence()) {
					lanes.push_back(number(lane->getAsConstantUnion()->getConstArray()[0].getIConst()));
				}
				arg = target->getLeft();
			}
			auto dest = address(arg);
			auto base = type(arg->getType());
			if (!dest || !t || !base) {
				return reject("out argument");
			}
			value = temporary(t, "out.tmp");
			if (q.isParamInput()) {
				auto input = LLVMBuildLoad2(b, base, dest, "");
				if (!lanes.empty()) {
					input = LLVMBuildShuffleVector(b, input, LLVMGetUndef(base), LLVMConstVector(lanes.data(), lanes.size()), "");
				}
				LLVMBuildStore(b, input, value);
			}
			outputs.push_back({ t, value, dest, base, lanes });
		} else {
			value = expression(arg);
		}
		if (!value || LLVMTypeOf(value) != LLVMTypeOf(LLVMGetParam(callee, args.size()))) {
			return reject("call argument");
		}
		args.push_back(value);
	}
	auto result = LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args.data(), args.size(), "");
	for (auto &o : outputs) {
		auto value = LLVMBuildLoad2(b, o.t, o.temp, "");
		if (!o.lanes.empty()) {
			auto base = LLVMBuildLoad2(b, o.base, o.dest, "");
			for (unsigned i = 0; i < o.lanes.size(); ++i) {
				base = LLVMBuildInsertElement(b, base, LLVMBuildExtractElement(b, value, number(i), ""), o.lanes[i], "");
			}
			value = base;
		}
		LLVMBuildStore(b, value, o.dest);
	}
	return result;
}

Value Stage::atomic(TOperator op, Value ptr, Value operand, Value replacement, bool is_signed) {
	bool workgroup = LLVMGetPointerAddressSpace(LLVMTypeOf(ptr)) == 3;
	bool image = op >= EOpImageAtomicAdd && op <= EOpImageAtomicCompSwap;
	if (replacement) {
		// LLVM 23 crashes when legalizing cmpxchg on opaque resource
		// pointers. Keep the compare-exchange as a side-effecting import.
		// The texel pointer gets its own storage class in legalize_texel_pointer.
		using Mask = spv::MemorySemanticsMask;
		const char *name;
		unsigned memory;
		if (image) {
			name = "__spirv_AtomicCompareExchange.image";
			memory = unsigned(Mask::ImageMemory);
		} else if (workgroup) {
			name = "__spirv_AtomicCompareExchange.shared";
			memory = unsigned(Mask::WorkgroupMemory);
		} else {
			name = "__spirv_AtomicCompareExchange.buffer";
			memory = unsigned(Mask::UniformMemory);
		}
		auto callee = LLVMGetNamedFunction(module, name);
		if (!callee) {
			Type types[] = { LLVMTypeOf(ptr), i32, i32, i32, i32, i32 };
			callee = LLVMAddFunction(module, name, LLVMFunctionType(i32, types, 6, false));
			if (!image) {
				LLVMAddAttributeAtIndex(callee, 1, LLVMCreateTypeAttribute(ctx, LLVMGetEnumAttributeKindForName("byref", 5), i32));
			}
			native_ops.emplace(name, spv::Op::OpAtomicCompareExchange);
		}
		auto scope = workgroup ? spv::Scope::Workgroup : spv::Scope::Device;
		Value args[] = { ptr, number(unsigned(scope)), number(memory | unsigned(Mask::AcquireRelease)),
			number(memory | unsigned(Mask::Acquire)), replacement, operand };
		return LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args, 6, "");
	}
	LLVMAtomicRMWBinOp kind;
	switch (op) {
		case EOpAtomicAdd:
		case EOpImageAtomicAdd:
			kind = LLVMAtomicRMWBinOpAdd;
			break;
		case EOpAtomicSubtract:
			kind = LLVMAtomicRMWBinOpSub;
			break;
		case EOpAtomicMin:
		case EOpImageAtomicMin:
			kind = is_signed ? LLVMAtomicRMWBinOpMin : LLVMAtomicRMWBinOpUMin;
			break;
		case EOpAtomicMax:
		case EOpImageAtomicMax:
			kind = is_signed ? LLVMAtomicRMWBinOpMax : LLVMAtomicRMWBinOpUMax;
			break;
		case EOpAtomicAnd:
		case EOpImageAtomicAnd:
			kind = LLVMAtomicRMWBinOpAnd;
			break;
		case EOpAtomicOr:
		case EOpImageAtomicOr:
			kind = LLVMAtomicRMWBinOpOr;
			break;
		case EOpAtomicXor:
		case EOpImageAtomicXor:
			kind = LLVMAtomicRMWBinOpXor;
			break;
		case EOpAtomicExchange:
		case EOpImageAtomicExchange:
			kind = LLVMAtomicRMWBinOpXchg;
			break;
		default:
			return reject("atomic operation");
	}
	auto inst = LLVMBuildAtomicRMW(b, kind, ptr, operand, LLVMAtomicOrderingAcquireRelease, false);
	auto scope = workgroup ? "workgroup" : "device";
	LLVMSetAtomicSyncScopeID(inst, LLVMGetSyncScopeID(ctx, scope, strlen(scope)));
	if (image) {
		LLVMSetVolatile(inst, true);
	}
	return inst;
}

Value Stage::integer_dot(TIntermAggregate *node, Args &args) {
	auto op = node->getOp();
	const bool packed = op == EOpDotPackedEXT || op == EOpDotPackedAccSatEXT;
	const bool saturate = op == EOpDotAccSatEXT || op == EOpDotPackedAccSatEXT;
	if (spv_target.version < EShTargetSpv_1_6 || type(node->getType()) != i32 || args.size() != (saturate ? 3u : 2u) ||
			LLVMTypeOf(args[0]) != LLVMTypeOf(args[1]) || (saturate && LLVMTypeOf(args[2]) != i32)) {
		return reject("integer dot product");
	}
	const auto input = LLVMTypeOf(args[0]);
	if (packed ? input != i32 : LLVMGetTypeKind(input) != LLVMVectorTypeKind) {
		return reject("integer dot operands");
	}
	auto &seq = node->getSequence();
	const bool left = signed_integer(seq[0]->getAsTyped()->getBasicType());
	const bool right = signed_integer(seq[1]->getAsTyped()->getBasicType());
	const bool mixed = left != right;
	// LLVM's vector intrinsics return the input element type. Narrow inputs
	// require a widening dot. The packed intrinsics add without saturation.
	if (!mixed && !saturate) {
		if (packed) {
			return intrinsic(left ? "llvm.spv.dot4add.i8packed" : "llvm.spv.dot4add.u8packed", { number(0), args[0], args[1] });
		}
		if (LLVMGetElementType(input) == i32) {
			return intrinsic(left ? "llvm.spv.sdot" : "llvm.spv.udot", args);
		}
	}
	// OpSUDot always takes the signed input first. Swap the evaluated values
	// only, preserving the original order of any effects in their expressions.
	if (mixed && right) {
		std::swap(args[0], args[1]);
	}
	using spv::Op;
	if (saturate) {
		return native(mixed ? Op::OpSUDotAccSat : left ? Op::OpSDotAccSat : Op::OpUDotAccSat, i32, args);
	}
	return native(mixed ? Op::OpSUDot : left ? Op::OpSDot : Op::OpUDot, i32, args);
}

Value Stage::aggregate(TIntermAggregate *node) {
	if (node->getOp() == EOpIsHelperInvocation) {
		if (spv_target.version < EShTargetSpv_1_6 || source.getStage() != EShLangFragment) {
			return reject("helper invocation");
		}
		auto input = helper_invocation(node->getQualifier());
		if (!input) {
			return nullptr;
		}
		auto load = LLVMBuildLoad2(b, boolean, input, "");
		LLVMSetVolatile(load, true);
		return load;
	}
	if (node->getOp() == EOpSubgroupElect) {
		return intrinsic("llvm.spv.wave.is.first.lane", {});
	}
	if (node->getOp() >= EOpAtomicAdd && node->getOp() <= EOpAtomicCompSwap) {
		auto &seq = node->getSequence();
		bool compare = node->getOp() == EOpAtomicCompSwap;
		if (seq.size() != (compare ? 3u : 2u)) {
			return reject("atomic memory qualifiers");
		}
		auto *target = seq[0]->getAsTyped();
		bool volatile_buffer = false;
		auto ptr = address(target, &volatile_buffer);
		auto value = expression(seq[1]->getAsTyped());
		auto replacement = compare ? expression(seq[2]->getAsTyped()) : nullptr;
		if (!ptr || !value || LLVMTypeOf(value) != i32 || type(target->getType()) != i32 || (target->getQualifier().volatil && !volatile_buffer) ||
				(compare && (!replacement || LLVMTypeOf(replacement) != i32)) ||
				(LLVMGetPointerAddressSpace(LLVMTypeOf(ptr)) != 3 && LLVMGetPointerAddressSpace(LLVMTypeOf(ptr)) != 11)) {
			return reject("integer atomic");
		}
		auto result = atomic(node->getOp(), ptr, value, replacement, target->getBasicType() == EbtInt);
		if (result && volatile_buffer && !compare) {
			LLVMSetVolatile(result, true);
		}
		return result;
	}
	if (node->getOp() == EOpBarrier && source.getStage() == EShLangCompute) {
		return intrinsic("llvm.spv.group.memory.barrier.with.group.sync", {});
	}
	if (node->getOp() == EOpMemoryBarrier || node->getOp() == EOpGroupMemoryBarrier) {
		return intrinsic("llvm.spv.all.memory.barrier", {});
	}
	if (node->getOp() == EOpMemoryBarrierBuffer || node->getOp() == EOpMemoryBarrierImage) {
		return intrinsic("llvm.spv.device.memory.barrier", {});
	}
	if (node->getOp() == EOpMemoryBarrierShared) {
		return intrinsic("llvm.spv.group.memory.barrier", {});
	}
	if (node->getOp() == EOpAddCarry || node->getOp() == EOpSubBorrow || node->getOp() == EOpUMulExtended || node->getOp() == EOpIMulExtended) {
		return extended_integer(node);
	}
	if ((node->getOp() == EOpModf || node->getOp() == EOpFrexp) && node->getSequence().size() == 2) {
		auto x = expression(node->getSequence()[0]->getAsTyped());
		auto ptr = address(node->getSequence()[1]->getAsTyped());
		auto out = type(node->getSequence()[1]->getAsTyped()->getType());
		if (!x || !ptr || !out) {
			return reject("modf/frexp result");
		}
		Type fields[] = { LLVMTypeOf(x), out };
		auto pair = LLVMStructTypeInContext(ctx, fields, 2, false);
		auto parts = glsl(node->getOp() == EOpModf ? GLSLstd450ModfStruct : GLSLstd450FrexpStruct, pair, { x });
		if (!parts) {
			return nullptr;
		}
		LLVMBuildStore(b, LLVMBuildExtractValue(b, parts, 1, ""), ptr);
		return LLVMBuildExtractValue(b, parts, 0, "");
	}
	if (node->getOp() == EOpFunctionCall) {
		return call(node);
	}
	if (node->getOp() >= EOpImageAtomicAdd && node->getOp() <= EOpImageAtomicCompSwap) {
		return image_atomic(node);
	}
	if (node->getOp() == EOpImageLoad || node->getOp() == EOpImageStore) {
		return image_access(node);
	}
	if (node->getOp() == EOpSubpassLoad || node->getOp() == EOpSubpassLoadMS) {
		auto &seq = node->getSequence();
		if (seq.size() != 1 && seq.size() != 2) {
			return reject("subpass load signature");
		}
		return subpass_load(seq[0]->getAsTyped(), seq.size() == 2 ? seq[1]->getAsTyped() : nullptr, type(node->getType()));
	}
	if (node->getOp() >= EOpTextureGuardBegin && node->getOp() <= EOpTextureGuardEnd) {
		return sample(node);
	}
	Args args;
	for (auto *child : node->getSequence()) {
		auto v = expression(child->getAsTyped());
		if (!v) {
			return nullptr;
		}
		args.push_back(v);
	}
	auto op = node->getOp();
	Type t = type(node->getType());
	if (op == EOpComma && !args.empty()) {
		// Operands have already been evaluated in source order.
		return args.back();
	}
	if (op > EOpConstructGuardStart && op < EOpConstructGuardEnd) {
		return construct(node->getType(), args);
	}
	if ((op == EOpDot && !floating(node->getBasicType())) || op == EOpDotPackedEXT || op == EOpDotAccSatEXT || op == EOpDotPackedAccSatEXT) {
		return integer_dot(node, args);
	}
	if ((op == EOpBitfieldInsert || op == EOpBitfieldExtract) && args.size() >= 3) {
		auto offset = args[args.size() - 2], bits = args.back();
		if ((node->getBasicType() != EbtInt && node->getBasicType() != EbtUint) || LLVMTypeOf(bits) != i32 || LLVMTypeOf(offset) != i32) {
			return reject("bitfield bounds");
		}
		// Metal extract_bits/insert_bits cannot use offset 32 even for
		// an empty field. GLSL defines that case for 32-bit operands.
		const bool insert = op == EOpBitfieldInsert;
		auto empty = insert ? args[0] : LLVMConstNull(t);
		if (LLVMIsNull(bits)) {
			return empty;
		}
		auto zero_width = LLVMBuildICmp(b, LLVMIntEQ, bits, number(0), "");
		if (!LLVMIsAConstantInt(bits)) {
			args[args.size() - 2] = LLVMBuildSelect(b, zero_width, number(0), offset, "");
			args.back() = LLVMBuildSelect(b, zero_width, number(1), bits, "");
		}
		auto opcode = insert ? spv::Op::OpBitFieldInsert : node->getBasicType() == EbtUint ? spv::Op::OpBitFieldUExtract
																						   : spv::Op::OpBitFieldSExtract;
		return LLVMBuildSelect(b, zero_width, empty, native(opcode, t, args), "");
	}
	if (op == EOpOuterProduct) {
		return native(spv::Op::OpOuterProduct, t, args);
	}
	if (op == EOpMul && node->isMatrix() && args.size() == 2) {
		return matrix(op, args[0], args[1]);
	}
	if (op == EOpSubgroupShuffle) {
		return intrinsic("llvm.spv.wave.readlane", args);
	}
	auto subgroup = [&](spv::Op opcode) {
		return native(opcode, t, { number(unsigned(spv::Scope::Subgroup)), args[0], args[1] });
	};
	switch (op) {
		case EOpSubgroupBroadcast:
			return subgroup(spv::Op::OpGroupNonUniformBroadcast);
		case EOpSubgroupBallotBitExtract:
			return subgroup(spv::Op::OpGroupNonUniformBallotBitExtract);
		case EOpSubgroupShuffleXor:
			return subgroup(spv::Op::OpGroupNonUniformShuffleXor);
		case EOpSubgroupShuffleUp:
			return subgroup(spv::Op::OpGroupNonUniformShuffleUp);
		case EOpSubgroupShuffleDown:
			return subgroup(spv::Op::OpGroupNonUniformShuffleDown);
		case EOpSubgroupQuadBroadcast:
			return subgroup(spv::Op::OpGroupNonUniformQuadBroadcast);
		default:
			break;
	}
	if (op == EOpMix && args.size() == 3 && node->getSequence()[2]->getAsTyped()->getBasicType() == EbtBool) {
		return LLVMBuildSelect(b, args[2], args[1], args[0], "");
	}
	if (op >= EOpEqual && op <= EOpGreaterThanEqual && args.size() == 2) {
		return binary(op, node->getSequence()[0]->getAsTyped(), args[0], args[1]);
	}
	for (auto arg : args) {
		if (LLVMGetTypeKind(LLVMTypeOf(arg)) == LLVMArrayTypeKind) {
			return reject("matrix operation " + std::to_string(op));
		}
	}
	const bool sign = signed_integer(node->getBasicType());
	if ((sign || node->getBasicType() == EbtUint || node->getBasicType() == EbtUint16 || node->getBasicType() == EbtUint8) && (op == EOpMin || op == EOpMax || op == EOpClamp)) {
		for (auto &v : args) {
			v = splat(v, node->getVectorSize());
		}
		if (op == EOpMin) {
			return intrinsic(sign ? "llvm.smin" : "llvm.umin", args);
		}
		if (op == EOpMax) {
			return intrinsic(sign ? "llvm.smax" : "llvm.umax", args);
		}
		return intrinsic(sign ? "llvm.spv.sclamp" : "llvm.spv.uclamp", args);
	}
	auto scalar = node->getBasicType() == EbtFloat16 ? f16 : f32;
	if (!floating(node->getBasicType()) || args.size() < 2) {
		return reject("aggregate " + std::to_string(op));
	}
	if (op == EOpLdexp) {
		return glsl(GLSLstd450Ldexp, t, args);
	}
	if (op == EOpRefract) {
		const char *name = "llvm.spv.refract";
		Type overloads[] = { t, scalar };
		auto callee = LLVMGetIntrinsicDeclaration(module, LLVMLookupIntrinsicID(name, strlen(name)), overloads, 2);
		return LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args.data(), args.size(), "");
	}
	if (op == EOpFaceForward) {
		return intrinsic("llvm.spv.faceforward", args);
	}
	if (op == EOpCross) {
		return intrinsic("llvm.spv.cross", args);
	}
	if (op == EOpDistance) {
		if (LLVMTypeOf(args[0]) == scalar) {
			return intrinsic("llvm.fabs", { LLVMBuildFSub(b, args[0], args[1], "") });
		}
		return intrinsic("llvm.spv.distance", args);
	}
	if (op == EOpDot) {
		return LLVMTypeOf(args[0]) == scalar ? LLVMBuildFMul(b, args[0], args[1], "") : intrinsic("llvm.spv.fdot", args);
	}
	if (op == EOpReflect) {
		return intrinsic("llvm.spv.reflect", args);
	}
	for (auto &v : args) {
		v = splat(v, node->getVectorSize());
		if (LLVMTypeOf(v) != t) {
			return reject("builtin signature " + std::to_string(op));
		}
	}
	auto x = args[0], y = args[1];
	switch (op) {
		case EOpStep:
			return intrinsic("llvm.spv.step", args);
		case EOpSmoothStep:
			return intrinsic("llvm.spv.smoothstep", args);
		case EOpAtan:
			return intrinsic("llvm.atan2", args);
		case EOpPow:
			return intrinsic("llvm.pow", args);
		case EOpMin:
			return glsl(GLSLstd450FMin, t, args);
		case EOpMax:
			return glsl(GLSLstd450FMax, t, args);
		case EOpClamp:
			return glsl(GLSLstd450FClamp, t, args);
		case EOpMix:
			return intrinsic("llvm.spv.lerp", args);
		case EOpFma:
			return intrinsic("llvm.fma", args);
		case EOpMod:
			return binary(EOpMod, node, x, y);
		default:
			return reject("builtin " + std::to_string(op));
	}
}

Value Stage::expression(TIntermTyped *node) {
	if (!node || !error.empty()) {
		return reject("expression");
	}
	auto t = type(node->getType());
	if (auto *symbol = node->getAsSymbolNode(); symbol && symbol->getQualifier().isSpecConstant()) {
		if (symbol->getQualifier().hasSpecConstantId()) {
			return spec(symbol);
		}
		// A derived specialization constant has no ID of its own. Evaluate
		// its expression from the actual specialized values at the use site.
		return symbol->getConstSubtree() ? expression(symbol->getConstSubtree()) : reject("specialization expression");
	}
	if (!t || node->getQualifier().isNoContraction()) {
		return reject("expression type or qualifier " + std::string(node->getType().getCompleteString().c_str()));
	}
	if (auto *c = node->getAsConstantUnion()) {
		return literal(c);
	}
	if (node->getBasicType() == EbtSampler && node->getAsBinaryNode()) {
		auto access = node->getAsBinaryNode();
		auto array = access->getLeft()->getAsSymbolNode();
		if (!array || !array->isArray() || !type(array->getType()) ||
				(access->getOp() != EOpIndexDirect && access->getOp() != EOpIndexIndirect) || access->getRight()->getQualifier().isNonUniform()) {
			return reject("descriptor index");
		}
		auto index = expression(access->getRight());
		if (!index || LLVMTypeOf(index) != i32) {
			return reject("descriptor index");
		}
		return handle(array, t, index);
	}
	if (auto *s = node->getAsSymbolNode()) {
		auto param = resource_params.find(s->getId());
		if (param != resource_params.end()) {
			return param->second;
		}
		if (s->isArray() && s->getBasicType() == EbtSampler) {
			return reject("whole descriptor array");
		}
		if (s->getBasicType() == EbtSampler) {
			if (uses_image_variable(s)) {
				auto var = descriptor(s);
				return var ? LLVMBuildLoad2(b, t, var, "") : nullptr;
			}
			return handle(s, t);
		}
		Value ptr = address(s);
		if (!ptr) {
			return nullptr;
		}
		auto value = LLVMBuildLoad2(b, t, ptr, "");
		if (ptr == helper_input && spv_target.version >= EShTargetSpv_1_6) {
			// A non-volatile read after a demotion yields poison.
			LLVMSetVolatile(value, true);
		}
		return value;
	}
	if (auto *a = node->getAsAggregate()) {
		return aggregate(a);
	}
	if (auto *s = node->getAsSelectionNode()) {
		return selection(s);
	}
	if (auto *bin = node->getAsBinaryNode()) {
		auto *l = bin->getLeft(), *r = bin->getRight();
		auto op = bin->getOp();
		if (op >= EOpAssign && op <= EOpRightShiftAssign) {
			auto *target = l->getAsBinaryNode();
			if (target && target->getOp() == EOpVectorSwizzle) {
				auto *base = target->getLeft();
				auto ptr = address(base);
				auto y = expression(r);
				if (!ptr || !y) {
					return nullptr;
				}
				auto vec = LLVMBuildLoad2(b, type(base->getType()), ptr, "");
				if (op != EOpAssign) {
					Args lanes;
					for (auto *lane : target->getRight()->getAsAggregate()->getSequence()) {
						lanes.push_back(number(lane->getAsConstantUnion()->getConstArray()[0].getIConst()));
					}
					auto old = LLVMBuildShuffleVector(b, vec, LLVMGetUndef(LLVMTypeOf(vec)), LLVMConstVector(lanes.data(), lanes.size()), "");
					y = binary(op, l, old, y);
				}
				if (!y || LLVMTypeOf(y) != t) {
					return reject("swizzle assignment");
				}
				auto &swizzle = target->getRight()->getAsAggregate()->getSequence();
				unsigned width = LLVMGetVectorSize(LLVMTypeOf(vec));
				unsigned i = 0;
				if (optimize_flow) {
					// SPIR-V can shuffle two vectors of different lengths.
					// Preserve every component outside the assignment mask.
					Args operands{ vec, y };
					for (unsigned j = 0; j < width; ++j) {
						operands.push_back(number(j));
					}
					for (auto *lane : swizzle) {
						unsigned dest = lane->getAsConstantUnion()->getConstArray()[0].getIConst();
						if (dest >= width) {
							return reject("swizzle destination");
						}
						operands[dest + 2] = number(width + i++);
					}
					vec = native(spv::Op::OpVectorShuffle, LLVMTypeOf(vec), operands);
				} else {
					for (auto *lane : swizzle) {
						auto dest = lane->getAsConstantUnion()->getConstArray()[0].getIConst();
						vec = LLVMBuildInsertElement(b, vec, LLVMBuildExtractElement(b, y, number(i++), ""), number(dest), "");
					}
				}
				LLVMBuildStore(b, vec, ptr);
				return y;
			}
			if (op == EOpAssign && target && (target->getOp() == EOpIndexDirectStruct || target->getLeft()->isArray() || target->getLeft()->isMatrix())) {
				if (auto v = indexed_access(target, r); v || !error.empty()) {
					return v;
				}
			}
			auto ptr = address(l);
			if (!ptr) {
				return nullptr;
			}
			Value y = expression(r);
			if (!y) {
				return nullptr;
			}
			if (op != EOpAssign) {
				y = binary(op, l, LLVMBuildLoad2(b, t, ptr, ""), y);
			}
			if (!y || LLVMTypeOf(y) != t) {
				return reject("assignment type");
			}
			LLVMBuildStore(b, y, ptr);
			return y;
		}
		if (op == EOpIndexDirectStruct || ((op == EOpIndexDirect || op == EOpIndexIndirect) && (l->isArray() || l->isMatrix()))) {
			if (auto v = indexed_access(bin); v || !error.empty()) {
				return v;
			}
			if (l->isArray() && !l->getAsSymbolNode() && !l->getAsBinaryNode()) {
				auto source_value = expression(l);
				auto index = expression(r);
				if (!source_value || !index) {
					return nullptr;
				}
				if (LLVMIsAConstantInt(index) && LLVMConstIntGetZExtValue(index) < LLVMGetArrayLength2(LLVMTypeOf(source_value))) {
					return LLVMBuildExtractValue(b, source_value, LLVMConstIntGetZExtValue(index), "");
				}
				Value tmp;
				if (LLVMIsConstant(source_value)) {
					tmp = LLVMAddGlobalInAddressSpace(module, LLVMTypeOf(source_value), "constant.array", 10);
					LLVMSetLinkage(tmp, LLVMInternalLinkage);
					LLVMSetGlobalConstant(tmp, true);
					LLVMSetInitializer(tmp, source_value);
				} else {
					tmp = temporary(LLVMTypeOf(source_value), "indexed.value");
					LLVMBuildStore(b, source_value, tmp);
				}
				Value indices[] = { number(0), index };
				return LLVMBuildLoad2(b, t, LLVMBuildGEP2(b, LLVMTypeOf(source_value), tmp, indices, 2, ""), "");
			}
			if (!l->isMatrix() || l->isArray()) {
				auto ptr = address(bin);
				return ptr ? LLVMBuildLoad2(b, t, ptr, "") : nullptr;
			}
		}
		auto x = expression(l);
		if (!x) {
			return nullptr;
		}
		if (op == EOpVectorSwizzle) {
			Args lanes;
			for (auto *item : r->getAsAggregate()->getSequence()) {
				auto *index = item->getAsConstantUnion();
				if (!index) {
					return reject("swizzle index");
				}
				lanes.push_back(number(index->getConstArray()[0].getIConst()));
			}
			return LLVMBuildShuffleVector(b, x, LLVMGetUndef(LLVMTypeOf(x)), LLVMConstVector(lanes.data(), lanes.size()), "");
		}
		if (op == EOpLogicalAnd || op == EOpLogicalOr) {
			if (optimize_flow && simple_value(r)) {
				auto y = expression(r);
				if (!y) {
					return nullptr;
				}
				// Logical operations can propagate poison even when the LHS
				// determines the result. Freeze only the speculated operand.
				y = LLVMBuildFreeze(b, y, "");
				return op == EOpLogicalAnd ? LLVMBuildAnd(b, x, y, "") : LLVMBuildOr(b, x, y, "");
			}
			Block lhs = LLVMGetInsertBlock(b), rhs = block("rhs"), merge = block("merge");
			LLVMBuildCondBr(b, x, op == EOpLogicalAnd ? rhs : merge, op == EOpLogicalAnd ? merge : rhs);
			LLVMPositionBuilderAtEnd(b, rhs);
			Value y = expression(r);
			if (!y) {
				return nullptr;
			}
			rhs = LLVMGetInsertBlock(b);
			jump(merge);
			LLVMPositionBuilderAtEnd(b, merge);
			auto phi = LLVMBuildPhi(b, boolean, "");
			LLVMAddIncoming(phi, &x, &lhs, 1);
			LLVMAddIncoming(phi, &y, &rhs, 1);
			return phi;
		}
		auto y = expression(r);
		if (!y) {
			return nullptr;
		}
		if (op == EOpIndexDirect || op == EOpIndexIndirect) {
			if (l->isMatrix() && LLVMIsAConstantInt(y)) {
				auto i = LLVMConstIntGetZExtValue(y);
				if (i >= unsigned(l->getMatrixCols())) {
					return reject("column index");
				}
				return LLVMBuildExtractValue(b, x, i, "");
			}
			if (!l->isVector()) {
				return reject("index");
			}
			return LLVMBuildExtractElement(b, x, y, "");
		}
		return binary(op, l, x, y);
	}
	auto *un = node->getAsUnaryNode();
	if (!un) {
		return reject("node");
	}
	auto *arg = un->getOperand();
	auto op = un->getOp();
	if (op == EOpSubpassLoad) {
		return subpass_load(arg, nullptr, t);
	}
	if (op == EOpImageQuerySize || op == EOpImageQuerySamples || op == EOpTextureQuerySize ||
			op == EOpTextureQuerySamples || op == EOpTextureQueryLevels) {
		return image_query(op, arg, node->getVectorSize());
	}
	if ((op == EOpMatrixInverse || op == EOpDeterminant) && arg->isMatrix() && !arg->isArray()) {
		auto mat = expression(arg);
		return mat ? glsl(op == EOpMatrixInverse ? GLSLstd450MatrixInverse : GLSLstd450Determinant, t, { mat }) : nullptr;
	}
	if (op == EOpTranspose && arg->isMatrix() && !arg->isArray()) {
		auto mat = expression(arg);
		if (!mat) {
			return nullptr;
		}
		return native(spv::Op::OpTranspose, t, { mat });
	}
	if (op == EOpConvNumeric && arg->isMatrix() && node->isMatrix() && !arg->isArray() && !node->isArray()) {
		auto mat = expression(arg);
		if (!mat || arg->getMatrixCols() != node->getMatrixCols() || arg->getMatrixRows() != node->getMatrixRows()) {
			return reject("matrix conversion");
		}
		auto converted = LLVMGetUndef(t);
		for (int col = 0; col < node->getMatrixCols(); ++col) {
			auto v = LLVMBuildExtractValue(b, mat, col, "");
			converted = LLVMBuildInsertValue(b, converted, LLVMBuildFPCast(b, v, LLVMGetElementType(t), ""), col, "");
		}
		return converted;
	}
	if (arg->isMatrix() || node->isMatrix() || arg->isArray()) {
		return reject("aggregate unary " + std::to_string(op));
	}
	bool fp = floating(arg->getBasicType());
	auto scalar = arg->getBasicType() == EbtFloat16 ? f16 : f32;
	bool narrow_int = arg->getBasicType() == EbtInt16 || arg->getBasicType() == EbtUint16 ||
			arg->getBasicType() == EbtInt8 || arg->getBasicType() == EbtUint8;
	if (op >= EOpPostIncrement && op <= EOpPreDecrement) {
		auto ptr = address(arg);
		if (!ptr) {
			return nullptr;
		}
		auto x = LLVMBuildLoad2(b, t, ptr, "");
		auto element = arg->isVector() ? LLVMGetElementType(t) : t;
		auto one = splat(fp ? LLVMConstReal(scalar, 1) : LLVMConstInt(element, 1, false), arg->getVectorSize());
		auto y = binary(op == EOpPostIncrement || op == EOpPreIncrement ? EOpAdd : EOpSub, arg, x, one);
		LLVMBuildStore(b, y, ptr);
		return op == EOpPostIncrement || op == EOpPostDecrement ? x : y;
	}
	auto x = expression(arg);
	if (!x) {
		return nullptr;
	}
	switch (op) {
		case EOpNegative:
			return fp ? LLVMBuildFNeg(b, x, "") : LLVMBuildNeg(b, x, "");
		case EOpLogicalNot:
		case EOpVectorLogicalNot:
		case EOpBitwiseNot:
			return LLVMBuildNot(b, x, "");
		case EOpConvNumeric:
			if (LLVMTypeOf(x) == t) {
				return x;
			}
			if (node->getBasicType() == EbtBool) {
				return binary(EOpVectorNotEqual, arg, x, LLVMConstNull(LLVMTypeOf(x)));
			}
			if (floating(node->getBasicType())) {
				if (fp) {
					return LLVMBuildFPCast(b, x, t, "");
				}
				return signed_integer(arg->getBasicType()) ? LLVMBuildSIToFP(b, x, t, "") : LLVMBuildUIToFP(b, x, t, "");
			}
			if (fp) {
				return signed_integer(node->getBasicType()) ? LLVMBuildFPToSI(b, x, t, "") : LLVMBuildFPToUI(b, x, t, "");
			}
			return LLVMBuildIntCast2(b, x, t, signed_integer(arg->getBasicType()), "");
		case EOpFloat16BitsToInt16:
		case EOpFloat16BitsToUint16:
		case EOpInt16BitsToFloat16:
		case EOpUint16BitsToFloat16:
		case EOpPackFloat2x16:
		case EOpUnpackFloat2x16:
		case EOpPackInt2x16:
		case EOpUnpackInt2x16:
		case EOpPackUint2x16:
		case EOpUnpackUint2x16:
			return LLVMBuildBitCast(b, x, t, "");
		case EOpPackHalf2x16:
		case EOpUnpackHalf2x16: {
			bool pack = op == EOpPackHalf2x16;
			const char *name = pack ? "llvm.spv.packhalf2x16" : "llvm.spv.unpackhalf2x16";
			Type types[] = { t, LLVMTypeOf(x) };
			auto f = LLVMGetIntrinsicDeclaration(module, LLVMLookupIntrinsicID(name, strlen(name)), types, pack ? 2 : 1);
			return LLVMBuildCall2(b, LLVMGlobalGetValueType(f), f, &x, 1, "");
		}
		case EOpPackSnorm4x8:
			return glsl(GLSLstd450PackSnorm4x8, t, { x });
		case EOpUnpackSnorm4x8:
			return glsl(GLSLstd450UnpackSnorm4x8, t, { x });
		case EOpPackUnorm4x8:
			return glsl(GLSLstd450PackUnorm4x8, t, { x });
		case EOpUnpackUnorm4x8:
			return glsl(GLSLstd450UnpackUnorm4x8, t, { x });
		case EOpPackSnorm2x16:
			return glsl(GLSLstd450PackSnorm2x16, t, { x });
		case EOpUnpackSnorm2x16:
			return glsl(GLSLstd450UnpackSnorm2x16, t, { x });
		case EOpPackUnorm2x16:
			return glsl(GLSLstd450PackUnorm2x16, t, { x });
		case EOpUnpackUnorm2x16:
			return glsl(GLSLstd450UnpackUnorm2x16, t, { x });
		case EOpLength:
			return arg->isVector() ? intrinsic("llvm.spv.length", { x }) : intrinsic("llvm.fabs", { x });
		case EOpNormalize:
			return arg->isVector() ? intrinsic("llvm.spv.normalize", { x }) : reject("scalar normalize");
		case EOpFwidthCoarse:
		case EOpFwidthFine:
			return native(op == EOpFwidthCoarse ? spv::Op::OpFwidthCoarse : spv::Op::OpFwidthFine, t, { x });
		case EOpFwidth:
			return intrinsic("llvm.spv.fwidth", { x });
		case EOpSign:
			if (fp) {
				return glsl(GLSLstd450FSign, t, { x });
			}
			return narrow_int ? glsl(GLSLstd450SSign, t, { x }) : intrinsic("llvm.spv.sign", { x });
		case EOpRadians:
			return intrinsic("llvm.spv.radians", { x });
		case EOpDegrees:
			return intrinsic("llvm.spv.degrees", { x });
		case EOpAll:
			return intrinsic("llvm.spv.all", { x });
		case EOpAny:
			return intrinsic("llvm.spv.any", { x });
		case EOpSubgroupAll:
			return intrinsic("llvm.spv.wave.all", { x });
		case EOpSubgroupAny:
			return intrinsic("llvm.spv.wave.any", { x });
		case EOpSubgroupAllEqual:
			return arg->isScalar() ? intrinsic("llvm.spv.wave.all.equal", { x }) : native(spv::Op::OpGroupNonUniformAllEqual, t, { number(unsigned(spv::Scope::Subgroup)), x });
		case EOpSubgroupBroadcastFirst: {
			// A reduction evaluated in the very same expression already
			// gives every participating lane the identical result.
			auto *reduction = arg->getAsUnaryNode();
			if (reduction) {
				switch (reduction->getOp()) {
					case EOpSubgroupMin:
					case EOpSubgroupMax:
					case EOpSubgroupAdd:
					case EOpSubgroupMul:
					case EOpSubgroupAnd:
					case EOpSubgroupOr:
					case EOpSubgroupXor:
						return x;
					default:
						break;
				}
			}
			return native(spv::Op::OpGroupNonUniformBroadcastFirst, t, { number(unsigned(spv::Scope::Subgroup)), x });
		}
		case EOpSubgroupBallot:
			return intrinsic("llvm.spv.subgroup.ballot", { x });
		case EOpSubgroupInverseBallot:
			return native(spv::Op::OpGroupNonUniformInverseBallot, t, { number(unsigned(spv::Scope::Subgroup)), x });
		case EOpSubgroupBallotFindLSB:
		case EOpSubgroupBallotFindMSB:
			return native(op == EOpSubgroupBallotFindLSB ? spv::Op::OpGroupNonUniformBallotFindLSB : spv::Op::OpGroupNonUniformBallotFindMSB,
					t, { number(unsigned(spv::Scope::Subgroup)), x });
		case EOpSubgroupBallotBitCount:
		case EOpSubgroupBallotInclusiveBitCount:
		case EOpSubgroupBallotExclusiveBitCount: {
			auto mode = op == EOpSubgroupBallotBitCount ? spv::GroupOperation::Reduce : op == EOpSubgroupBallotInclusiveBitCount ? spv::GroupOperation::InclusiveScan
																																 : spv::GroupOperation::ExclusiveScan;
			return native(spv::Op::OpGroupNonUniformBallotBitCount, t, { number(unsigned(spv::Scope::Subgroup)), number(unsigned(mode)), x });
		}
		case EOpSubgroupMul:
			return intrinsic("llvm.spv.wave.product", { x });
		case EOpSubgroupInclusiveAdd:
		case EOpSubgroupInclusiveMul: {
			auto opcode = op == EOpSubgroupInclusiveAdd ? (fp ? spv::Op::OpGroupNonUniformFAdd : spv::Op::OpGroupNonUniformIAdd) : (fp ? spv::Op::OpGroupNonUniformFMul : spv::Op::OpGroupNonUniformIMul);
			return native(opcode, t, { number(unsigned(spv::Scope::Subgroup)), number(unsigned(spv::GroupOperation::InclusiveScan)), x });
		}
		case EOpSubgroupExclusiveAdd:
			return intrinsic("llvm.spv.wave.prefix.sum", { x });
		case EOpSubgroupExclusiveMul:
			return intrinsic("llvm.spv.wave.prefix.product", { x });
		case EOpSubgroupQuadSwapHorizontal:
			return intrinsic("llvm.spv.quad.read.across.x", { x });
		case EOpSubgroupQuadSwapVertical:
			return intrinsic("llvm.spv.quad.read.across.y", { x });
		case EOpSubgroupQuadSwapDiagonal:
			return intrinsic("llvm.spv.quad.read.across.diagonal", { x });
		case EOpSubgroupMin:
			return intrinsic(!fp && !signed_integer(arg->getBasicType()) ? "llvm.spv.wave.reduce.umin" : "llvm.spv.wave.reduce.min", { x });
		case EOpSubgroupMax:
			return intrinsic(!fp && !signed_integer(arg->getBasicType()) ? "llvm.spv.wave.reduce.umax" : "llvm.spv.wave.reduce.max", { x });
		case EOpSubgroupAdd:
			return intrinsic("llvm.spv.wave.reduce.sum", { x });
		case EOpSubgroupAnd:
			return intrinsic("llvm.spv.wave.reduce.and", { x });
		case EOpSubgroupOr:
			return intrinsic("llvm.spv.wave.reduce.or", { x });
		case EOpSubgroupXor:
			return intrinsic("llvm.spv.wave.reduce.xor", { x });
		case EOpAtan:
			return intrinsic("llvm.atan", { x });
		case EOpAsin:
			return intrinsic("llvm.asin", { x });
		case EOpAcos:
			return intrinsic("llvm.acos", { x });
		case EOpDPdxFine:
			return intrinsic("llvm.spv.ddx.fine", { x });
		case EOpDPdyFine:
			return intrinsic("llvm.spv.ddy.fine", { x });
		case EOpDPdxCoarse:
			return intrinsic("llvm.spv.ddx.coarse", { x });
		case EOpDPdyCoarse:
			return intrinsic("llvm.spv.ddy.coarse", { x });
		case EOpTan:
			return intrinsic("llvm.tan", { x });
		case EOpInverseSqrt:
			return intrinsic("llvm.spv.rsqrt", { x });
		case EOpFindLSB:
			return intrinsic("llvm.spv.firstbitlow", { x });
		case EOpFindMSB:
			return intrinsic(signed_integer(arg->getBasicType()) ? "llvm.spv.firstbitshigh" : "llvm.spv.firstbituhigh", { x });
		case EOpBitCount:
			return intrinsic("llvm.ctpop", { x });
		case EOpBitFieldReverse:
			return intrinsic("llvm.bitreverse", { x });
		case EOpDPdx:
			return intrinsic("llvm.spv.ddx", { x });
		case EOpDPdy:
			return intrinsic("llvm.spv.ddy", { x });
		case EOpIsNan:
			return intrinsic("llvm.spv.isnan", { x });
		case EOpIsInf:
			return intrinsic("llvm.spv.isinf", { x });
		case EOpSinh:
			return intrinsic("llvm.sinh", { x });
		case EOpCosh:
			return intrinsic("llvm.cosh", { x });
		case EOpTanh:
			return intrinsic("llvm.tanh", { x });
		case EOpAsinh:
			return glsl(GLSLstd450Asinh, t, { x });
		case EOpAcosh:
			return glsl(GLSLstd450Acosh, t, { x });
		case EOpAtanh:
			return glsl(GLSLstd450Atanh, t, { x });
		case EOpSin:
			return intrinsic("llvm.sin", { x });
		case EOpCos:
			return intrinsic("llvm.cos", { x });
		case EOpExp:
			return intrinsic("llvm.exp", { x });
		case EOpExp2:
			return intrinsic("llvm.exp2", { x });
		case EOpLog:
			return intrinsic("llvm.log", { x });
		case EOpLog2:
			return intrinsic("llvm.log2", { x });
		case EOpSqrt:
			return intrinsic("llvm.sqrt", { x });
		case EOpAbs:
			return fp ? intrinsic("llvm.fabs", { x }) : intrinsic("llvm.abs", { x, LLVMConstNull(boolean) });
		case EOpRound:
			return intrinsic("llvm.round", { x });
		case EOpRoundEven:
			return intrinsic("llvm.roundeven", { x });
		case EOpTrunc:
			return intrinsic("llvm.trunc", { x });
		case EOpFloor:
			return intrinsic("llvm.floor", { x });
		case EOpCeil:
			return intrinsic("llvm.ceil", { x });
		case EOpFract:
			return intrinsic("llvm.spv.frac", { x });
		case EOpFloatBitsToInt:
		case EOpFloatBitsToUint:
		case EOpIntBitsToFloat:
		case EOpUintBitsToFloat:
			return LLVMBuildBitCast(b, x, t, "");
		default:
			return reject("unary " + std::to_string(op));
	}
}
} // namespace shader_ir
