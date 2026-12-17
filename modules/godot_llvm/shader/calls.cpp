#include "serialize.h"

#include <llvm/ADT/StringMap.h>
#include <mlir/Dialect/SPIRV/IR/SPIRVOps.h>
#include <mlir/IR/IRMapping.h>

namespace shader_ir {
namespace {
using namespace mlir;
namespace sp = mlir::spirv;
using Calls = SmallVector<sp::FunctionCallOp>;

unsigned width(Type type) {
	if (auto vector = dyn_cast<VectorType>(type)) {
		return vector.getNumElements();
	}
	return type.isIntOrFloat() ? 1 : 64;
}

// Lowering::call gives each out/inout its own private copy. If the callee
// uses just one such slot in straight-line code, pass its contents through
// the function signature instead. Even a non-inlined call then needs no
// temporary. Never read an out-only argument before its first assignment.
bool promoteOutput(sp::FuncOp fn, Calls &calls) {
	auto &body = fn.getBody().front();
	// Even a single top-level block can contain an early return in a
	// nested selection. All paths must reach the same final store.
	if (fn.getFunctionType().getNumResults() || !isa<sp::ReturnOp>(body.back()) ||
			llvm::any_of(body, [](Operation &op) { return op.getNumRegions() != 0; })) {
		return false;
	}
	BlockArgument slot;
	for (auto arg : body.getArguments()) {
		if (isa<sp::PointerType>(arg.getType())) {
			if (slot) {
				return false;
			}
			slot = arg;
		}
	}
	if (!slot || slot.use_empty()) {
		return false;
	}
	Type type = cast<sp::PointerType>(slot.getType()).getPointeeType();
	if (width(type) > 4) {
		return false;
	}
	for (Operation *user : slot.getUsers()) {
		if (user->getBlock() != &body || !isa<sp::LoadOp, sp::StoreOp>(user) || !user->getAttrs().empty() || user->getOperand(0) != slot) {
			return false;
		}
	}
	unsigned index = slot.getArgNumber();
	Value current;
	bool input = false;
	slot.setType(type);
	for (auto &op : llvm::make_early_inc_range(body)) {
		if (!isa<sp::LoadOp, sp::StoreOp>(op) || op.getOperand(0) != slot) {
			continue;
		}
		if (isa<sp::LoadOp>(op)) {
			if (!current) {
				input = true;
				current = slot;
			}
			op.getResult(0).replaceAllUsesWith(current);
		} else {
			current = op.getOperand(1);
		}
		op.erase();
	}
	if (!input) {
		body.eraseArgument(index);
	}
	OpBuilder builder(&body.back());
	fn.setFunctionType(builder.getFunctionType(body.getArgumentTypes(), { type }));
	sp::ReturnValueOp::create(builder, fn.getLoc(), current);
	body.back().erase();
	for (auto &call : calls) {
		builder.setInsertionPoint(call);
		SmallVector<Value> args(call->getOperands());
		auto ptr = args[index];
		if (input) {
			args[index] = sp::LoadOp::create(builder, call.getLoc(), ptr);
		} else {
			args.erase(args.begin() + index);
		}
		auto replacement = sp::FunctionCallOp::create(builder, call.getLoc(), type, call.getCalleeAttr(), args);
		sp::StoreOp::create(builder, call.getLoc(), ptr, replacement->getResult(0));
		call.erase();
		call = replacement;
	}
	return true;
}

// Restrict cloning to small, leaf expressions. Count both code growth and
// temporary components so even a short matrix helper can stay out of line.
bool smallLeaf(Block &body, size_t sites) {
	if (!isa<sp::ReturnValueOp>(body.back())) {
		return false;
	}
	unsigned cost = 0, words = 0;
	for (auto &op : body.without_terminator()) {
		if (isa<sp::ConstantOp>(op)) {
			continue;
		}
		if (!isa<sp::FAddOp, sp::FSubOp, sp::FMulOp, sp::FNegateOp, sp::IAddOp, sp::ISubOp,
					sp::IMulOp, sp::BitcastOp, sp::DotOp, sp::VectorTimesScalarOp, sp::CompositeExtractOp,
					sp::CompositeConstructOp, sp::VectorShuffleOp, sp::GLFmaOp>(op)) {
			return false;
		}
		words += width(op.getResult(0).getType());
		++cost;
	}
	return words <= 16 && cost <= 8 && (cost <= 1 || (sites - 1) * (cost - 1) <= 8);
}
} // namespace

void optimizeCalls(Stage &stage, Operation *module) {
	llvm::StringMap<Calls> sites;
	module->walk([&](sp::FunctionCallOp call) { sites[call.getCallee()].push_back(call); });
	for (auto fn : llvm::make_early_inc_range(cast<sp::ModuleOp>(module).getBody()->getOps<sp::FuncOp>())) {
		auto it = sites.find(fn.getSymName());
		if (it == sites.end() || !fn.getBody().hasOneBlock()) {
			continue;
		}
		auto &calls = it->second;
		if (promoteOutput(fn, calls)) {
			++stage.promoted;
		}
		auto &body = fn.getBody().front();
		if (!smallLeaf(body, calls.size())) {
			continue;
		}
		for (auto call : calls) {
			OpBuilder b(call);
			IRMapping map;
			map.map(body.getArguments(), call->getOperands());
			for (auto &op : body.without_terminator()) {
				b.clone(op, map);
			}
			call->getResult(0).replaceAllUsesWith(map.lookup(body.back().getOperand(0)));
			call.erase();
			++stage.inlined;
		}
		fn.erase();
	}
}
} // namespace shader_ir
