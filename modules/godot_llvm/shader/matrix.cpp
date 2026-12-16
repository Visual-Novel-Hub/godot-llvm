#include "stage.h"

namespace shader_ir {
// Keep the array-of-columns ABI. Matrix products stay visible as single
// operations, while component-wise arithmetic uses ordinary LLVM vectors.
Value Stage::matrix(TOperator op, Value left, Value right) {
	auto scalar = [&](Value v) { return LLVMTypeOf(v) == f32 || LLVMTypeOf(v) == f16; };
	switch (op) {
		case EOpMul:
		case EOpAdd:
		case EOpAddAssign:
		case EOpSub:
		case EOpSubAssign:
		case EOpDiv:
		case EOpDivAssign: {
			auto ty = scalar(left) ? LLVMTypeOf(right) : LLVMTypeOf(left);
			if (LLVMGetTypeKind(ty) != LLVMArrayTypeKind || LLVMGetTypeKind(LLVMGetElementType(ty)) != LLVMVectorTypeKind) {
				return reject("matrix component type");
			}
			auto elem = LLVMGetElementType(LLVMGetElementType(ty));
			if ((elem != f32 && elem != f16) || (LLVMTypeOf(left) != ty && LLVMTypeOf(left) != elem) ||
					(LLVMTypeOf(right) != ty && LLVMTypeOf(right) != elem)) {
				return reject("matrix component type");
			}
			auto width = LLVMGetVectorSize(LLVMGetElementType(ty));
			auto result = LLVMGetUndef(ty);
			for (unsigned i = 0; i < LLVMGetArrayLength2(ty); ++i) {
				auto extract = [&](Value v) { return scalar(v) ? splat(v, width) : LLVMBuildExtractValue(b, v, i, ""); };
				auto a = extract(left), c = extract(right);
				Value column;
				if (op == EOpMul) {
					column = LLVMBuildFMul(b, a, c, "");
				} else if (op == EOpAdd || op == EOpAddAssign) {
					column = LLVMBuildFAdd(b, a, c, "");
				} else if (op == EOpSub || op == EOpSubAssign) {
					column = LLVMBuildFSub(b, a, c, "");
				} else {
					column = LLVMBuildFDiv(b, a, c, "");
				}
				result = LLVMBuildInsertValue(b, result, column, i, "");
			}
			return result;
		}
		case EOpMatrixTimesScalar:
		case EOpMatrixTimesScalarAssign:
			if (scalar(left)) {
				std::swap(left, right);
			}
			return native(spv::Op::OpMatrixTimesScalar, LLVMTypeOf(left), { left, right });
		case EOpMatrixTimesVector:
			return native(spv::Op::OpMatrixTimesVector, LLVMGetElementType(LLVMTypeOf(left)), { left, right });
		case EOpMatrixTimesMatrix:
		case EOpMatrixTimesMatrixAssign: {
			unsigned n = LLVMGetArrayLength2(LLVMTypeOf(right));
			return native(spv::Op::OpMatrixTimesMatrix, LLVMArrayType2(LLVMGetElementType(LLVMTypeOf(left)), n), { left, right });
		}
		case EOpVectorTimesMatrix:
		case EOpVectorTimesMatrixAssign:
			return native(spv::Op::OpVectorTimesMatrix, LLVMVectorType(LLVMGetElementType(LLVMTypeOf(left)), LLVMGetArrayLength2(LLVMTypeOf(right))), { left, right });
		default:
			return reject("matrix operation " + std::to_string(op));
	}
}
} // namespace shader_ir
