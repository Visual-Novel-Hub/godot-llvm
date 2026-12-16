#include "stage.h"

namespace shader_ir {
// GLSL constructors consume components in column-major order. Numeric casts
// are separate conversion nodes in TIntermediate.
Value Stage::construct(const TType &target, const Args &args) {
	auto t = type(target);
	if (target.isArray() || target.isStruct()) {
		bool structure = LLVMGetTypeKind(t) == LLVMStructTypeKind;
		auto count = structure ? LLVMCountStructElementTypes(t) : LLVMGetArrayLength2(t);
		if (args.size() != count) {
			return reject("composite constructor");
		}
		auto result = LLVMGetUndef(t);
		for (unsigned i = 0; i < args.size(); ++i) {
			auto ty = structure ? LLVMStructGetTypeAtIndex(t, i) : LLVMGetElementType(t);
			if (LLVMTypeOf(args[i]) != ty) {
				return reject("composite member");
			}
			result = LLVMBuildInsertValue(b, result, args[i], i, "");
		}
		return result;
	}
	if (args.empty()) {
		return reject("empty constructor");
	}
	auto first = LLVMTypeOf(args.front());
	bool matrix = target.isMatrix();
	unsigned cols = matrix ? target.getMatrixCols() : 1, rows = matrix ? target.getMatrixRows() : target.getVectorSize();
	auto column = matrix ? LLVMGetElementType(t) : t;
	auto scalar = rows == 1 ? column : LLVMGetElementType(column);
	bool diagonal = matrix && args.size() == 1 && first == scalar;
	bool resize = matrix && args.size() == 1 && LLVMGetTypeKind(first) == LLVMArrayTypeKind && LLVMGetTypeKind(LLVMGetElementType(first)) == LLVMVectorTypeKind;
	if (!matrix && args.size() == 1 && first == scalar) {
		return splat(args[0], rows);
	}
	// A vector constructor accepts both scalars and vectors. Keep whole
	// vectors intact instead of extracting and reinserting every component.
	if (optimize_flow && !matrix && rows > 1) {
		unsigned count = 0;
		bool constant = true;
		for (auto arg : args) {
			auto ty = LLVMTypeOf(arg);
			if (ty == scalar) {
				++count;
			} else if (LLVMGetTypeKind(ty) == LLVMVectorTypeKind && LLVMGetElementType(ty) == scalar) {
				count += LLVMGetVectorSize(ty);
			} else {
				return reject("vector constructor");
			}
			constant &= LLVMIsConstant(arg);
		}
		if (args.size() == 1 && count >= rows) {
			if (count == rows) {
				return args[0];
			}
			Value lanes[] = { number(0), number(1), number(2) };
			return LLVMBuildShuffleVector(b, args[0], LLVMGetUndef(first), LLVMConstVector(lanes, rows), "");
		}
		if (count == rows && !constant) {
			return native(spv::Op::OpCompositeConstruct, t, args);
		}
	}
	Args values;
	if (!diagonal && !resize) {
		for (auto arg : args) {
			auto ty = LLVMTypeOf(arg);
			if (ty == scalar) {
				values.push_back(arg);
			} else if (LLVMGetTypeKind(ty) == LLVMVectorTypeKind && LLVMGetElementType(ty) == scalar) {
				for (unsigned i = 0; i < LLVMGetVectorSize(ty); ++i) {
					values.push_back(LLVMBuildExtractElement(b, arg, number(i), ""));
				}
			} else {
				return reject("constructor component");
			}
		}
		if (values.size() < rows * cols) {
			return reject("constructor width");
		}
		if (rows == 1) {
			return values.front();
		}
	}
	auto result = LLVMGetUndef(t);
	for (unsigned i = 0; i < cols; ++i) {
		auto col = LLVMGetUndef(column);
		for (unsigned j = 0; j < rows; ++j) {
			Value x;
			if (diagonal) {
				x = i == j ? args[0] : LLVMConstNull(scalar);
			} else if (resize) {
				if (i < LLVMGetArrayLength2(first) && j < LLVMGetVectorSize(LLVMGetElementType(first))) {
					x = LLVMBuildExtractElement(b, LLVMBuildExtractValue(b, args[0], i, ""), number(j), "");
					if (LLVMTypeOf(x) != scalar) {
						x = LLVMBuildFPCast(b, x, scalar, "");
					}
				} else {
					x = LLVMConstReal(scalar, i == j);
				}
			} else {
				x = values[i * rows + j];
			}
			col = LLVMBuildInsertElement(b, col, x, number(j), "");
		}
		if (!matrix) {
			return col;
		}
		result = LLVMBuildInsertValue(b, result, col, i, "");
	}
	return result;
}
} // namespace shader_ir
