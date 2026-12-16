#include "stage.h"

#include <cstring>

namespace shader_ir {
namespace {
// A diamond made by the frontend and promoted by SROA. Both arms must have
// exactly one predecessor. A phi with arbitrary incoming edges is not a select.
struct Choice {
	Value branch = nullptr, test = nullptr;
	// Successor zero is the true edge. XOR with true flips the two arms.
	unsigned yes = 0;

	Value pick(Value phi, bool when_true) const {
		auto arm = LLVMGetSuccessor(branch, when_true ? yes : 1 - yes);
		return LLVMGetIncomingValue(phi, LLVMGetIncomingBlock(phi, 0) == arm ? 0 : 1);
	}
};

Choice choice(Value phi) {
	if (!LLVMIsAPHINode(phi) || LLVMCountIncoming(phi) != 2 || LLVMGetIncomingBlock(phi, 0) == LLVMGetIncomingBlock(phi, 1)) {
		return {};
	}
	Choice result;
	for (unsigned i = 0; i < 2; ++i) {
		auto arm = LLVMGetIncomingBlock(phi, i);
		auto use = LLVMGetFirstUse(LLVMBasicBlockAsValue(arm));
		if (!use || LLVMGetNextUse(use) || LLVMGetNumSuccessors(LLVMGetBasicBlockTerminator(arm)) != 1) {
			return {};
		}
		auto branch = LLVMGetUser(use);
		if (!LLVMIsACondBrInst(branch) || (i && branch != result.branch)) {
			return {};
		}
		result.branch = branch;
	}
	result.test = LLVMGetCondition(result.branch);
	if (LLVMIsABinaryOperator(result.test) && LLVMGetInstructionOpcode(result.test) == LLVMXor &&
			LLVMIsAConstantInt(LLVMGetOperand(result.test, 1)) && LLVMConstIntGetZExtValue(LLVMGetOperand(result.test, 1))) {
		result.test = LLVMGetOperand(result.test, 0);
		result.yes = 1;
	}
	return result;
}

Value incoming(Value phi, Block edge) {
	return LLVMGetIncomingValue(phi, LLVMGetIncomingBlock(phi, 0) == edge ? 0 : 1);
}

bool intrinsic(Value callee, const char *name) {
	auto id = LLVMGetIntrinsicID(callee);
	return id && id == LLVMLookupIntrinsicID(name, strlen(name));
}

bool math_intrinsic(Value f) {
	return intrinsic(f, "llvm.spv.fdot") || intrinsic(f, "llvm.sqrt") || intrinsic(f, "llvm.fabs");
}

// Small scalar filters are often shared by the initial and subsequent taps.
// Bound both helper depth and inline cost. No memory, derivatives or subgroups.
bool scalar_math(Value fn, unsigned depth = 1) {
	if (LLVMCountBasicBlocks(fn) != 1 || LLVMGetLinkage(fn) != LLVMInternalLinkage ||
			LLVMGetTypeKind(LLVMGetReturnType(LLVMGlobalGetValueType(fn))) != LLVMFloatTypeKind) {
		return false;
	}
	unsigned count = 0;
	for (auto v = LLVMGetFirstInstruction(LLVMGetFirstBasicBlock(fn)); v; v = LLVMGetNextInstruction(v)) {
		if (++count > 9) {
			return false;
		}
		switch (LLVMGetInstructionOpcode(v)) {
			case LLVMRet:
			case LLVMFNeg:
			case LLVMFAdd:
			case LLVMFSub:
			case LLVMFMul:
			case LLVMFDiv:
			case LLVMFCmp:
			case LLVMSelect:
				break;
			case LLVMCall: {
				auto f = LLVMGetCalledValue(v);
				if (!math_intrinsic(f) && !(depth && scalar_math(f, depth - 1))) {
					return false;
				}
				break;
			}
			default:
				return false;
		}
	}
	return true;
}

// The cached value is valid by induction over the two incoming edges.
//
//   initial = f(p0)                 result = hold ? cached : f(p)
//   start   = hold0 ? p0 : ...      next   = hold_next ? p : ...
//   cached  = phi(initial, result)  p      = phi(start, next)
//
// On every iteration taking the hold edge, f(p) equals the cached value.
// Recompute the same explicit-LOD read so independent taps can issue together.
struct Tap {
	const Stage &stage;
	Block header, entry, latch, evaluate;
	Value hold;
	std::set<Value> seen;
	bool sampled = false;

	bool coordinate(Value first, Value p) const {
		if (!LLVMIsAPHINode(p) || LLVMGetInstructionParent(p) != header) {
			return false;
		}
		for (auto edge : { entry, latch }) {
			auto pos = incoming(p, edge);
			auto move = choice(pos);
			if (!move.test || move.test != incoming(hold, edge) || move.pick(pos, true) != (edge == entry ? first : p)) {
				return false;
			}
		}
		return true;
	}

	bool matches(Value first, Value now) {
		if (first == now) {
			return !LLVMIsUndef(first);
		}
		// Limit the extra work per tap and reject cycles or shared subtrees.
		if (!LLVMIsAInstruction(first) || !LLVMIsAInstruction(now) || seen.size() >= 16 || !seen.insert(now).second ||
				LLVMGetInstructionParent(now) != evaluate || LLVMTypeOf(first) != LLVMTypeOf(now) ||
				LLVMGetInstructionOpcode(first) != LLVMGetInstructionOpcode(now) || LLVMGetNumOperands(first) != LLVMGetNumOperands(now)) {
			return false;
		}
		int coord = -1;
		switch (LLVMGetInstructionOpcode(now)) {
			case LLVMFNeg:
			case LLVMFAdd:
			case LLVMFSub:
			case LLVMFMul:
			case LLVMExtractElement:
				break;
			case LLVMShuffleVector: {
				// GLSL swizzles use an undef second operand. Only the first
				// vector may contribute a lane, with the same mask on both paths.
				auto width = LLVMGetVectorSize(LLVMTypeOf(LLVMGetOperand(now, 0)));
				for (unsigned i = 0; i < LLVMGetNumMaskElements(now); ++i) {
					int lane = LLVMGetMaskValue(now, i);
					if (lane < 0 || unsigned(lane) >= width || lane != LLVMGetMaskValue(first, i)) {
						return false;
					}
				}
				return matches(LLVMGetOperand(first, 0), LLVMGetOperand(now, 0));
			}
			case LLVMLoad: {
				// The only allowed memory operand is a fixed push constant.
				auto addr = LLVMGetOperand(now, 0);
				return LLVMIsConstant(addr) && LLVMGetPointerAddressSpace(LLVMTypeOf(addr)) == 13 &&
						addr == LLVMGetOperand(first, 0) && !LLVMGetVolatile(now) && !LLVMGetVolatile(first) &&
						LLVMGetOrdering(now) == LLVMAtomicOrderingNotAtomic && LLVMGetOrdering(first) == LLVMAtomicOrderingNotAtomic;
			}
			case LLVMCall: {
				auto f = LLVMGetCalledValue(now);
				if (f != LLVMGetCalledValue(first)) {
					return false;
				}
				if (intrinsic(f, "llvm.spv.resource.samplelevel")) {
					if (sampled || LLVMGetNumArgOperands(now) != 5) {
						return false;
					}
					sampled = true;
					coord = 2; // Image, sampler, coordinate, explicit LOD, offset.
				} else if (!intrinsic(f, "llvm.spv.resource.handlefrombinding") && !math_intrinsic(f) && !scalar_math(f)) {
					size_t len;
					const char *name = LLVMGetValueName2(f, &len);
					auto op = stage.native_ops.find(std::string(name, len));
					if (op == stage.native_ops.end() || op->second != spv::Op::OpVectorTimesScalar) {
						return false;
					}
				}
				break;
			}
			default:
				return false;
		}
		for (int i = 0; i < LLVMGetNumOperands(now); ++i) {
			auto a = LLVMGetOperand(first, i);
			auto b = LLVMGetOperand(now, i);
			if (!(i == coord ? coordinate(a, b) : matches(a, b))) {
				return false;
			}
		}
		return true;
	}
};

// Reject other cycles, including nested loops that could change an operand
// between producing the initial result and using it on a later iteration.
bool single_loop(Block header, Block latch) {
	std::unordered_map<Block, unsigned> preds;
	for (auto b = LLVMGetFirstBasicBlock(LLVMGetBasicBlockParent(header)); b; b = LLVMGetNextBasicBlock(b)) {
		preds[b] = 0;
	}
	auto successors = [&](Block block, auto visit) {
		auto term = LLVMGetBasicBlockTerminator(block);
		for (unsigned i = 0; i < LLVMGetNumSuccessors(term); ++i) {
			auto next = LLVMGetSuccessor(term, i);
			if (block != latch || next != header) {
				visit(next);
			}
		}
	};
	for (const auto &item : preds) {
		successors(item.first, [&](Block b) { ++preds[b]; });
	}
	std::vector<Block> ready;
	for (const auto &item : preds) {
		if (!item.second) {
			ready.push_back(item.first);
		}
	}
	auto left = preds.size();
	while (!ready.empty()) {
		auto b = ready.back();
		ready.pop_back();
		--left;
		successors(b, [&](Block next) {
			if (!--preds[next]) {
				ready.push_back(next);
			}
		});
	}
	return left == 0;
}

Choice cached_tap(const Stage &stage, Value result, Block &loop) {
	auto update = choice(result);
	if (!update.test || !LLVMIsAPHINode(update.test) || LLVMCountIncoming(update.test) != 2 || LLVMIsAPHINode(LLVMGetNextInstruction(result))) {
		return {};
	}
	auto header = LLVMGetInstructionParent(update.test);
	auto cached = update.pick(result, true);
	auto skip = LLVMGetSuccessor(update.branch, update.yes);
	auto eval = LLVMGetSuccessor(update.branch, 1 - update.yes);
	if ((loop && header != loop) || !LLVMIsAPHINode(cached) || LLVMGetInstructionParent(cached) != header ||
			LLVMGetFirstInstruction(skip) != LLVMGetBasicBlockTerminator(skip)) {
		return {};
	}
	unsigned back = LLVMGetIncomingValue(cached, 0) == result ? 0 : 1;
	if (LLVMGetIncomingValue(cached, back) != result) {
		return {};
	}
	auto entry = LLVMGetIncomingBlock(cached, 1 - back);
	auto latch = LLVMGetIncomingBlock(cached, back);
	Tap tap{ stage, header, entry, latch, eval, update.test, {} };
	if (!tap.matches(incoming(cached, entry), update.pick(result, false)) || !tap.sampled) {
		return {};
	}
	// The branch must have no other effect, even when the cached value wins.
	for (auto v = LLVMGetFirstInstruction(eval); v != LLVMGetBasicBlockTerminator(eval); v = LLVMGetNextInstruction(v)) {
		if (!tap.seen.count(v)) {
			return {};
		}
	}
	if (!loop && !single_loop(header, latch)) {
		return {};
	}
	loop = header;
	return update;
}
} // namespace

Args Stage::fold_cached_samples() {
	Args filters;
	if (source.getStage() != EShLangFragment || uses_gather || uses_spec_constant) {
		return filters;
	}
	// No aliasing through writable descriptors or volatile resources.
	for (auto resource : resources) {
		auto &q = resource->getQualifier();
		if (q.storage == EvqBuffer || q.volatil || q.coherent ||
				(resource->getBasicType() == EbtSampler && resource->getType().getSampler().isImage())) {
			return filters;
		}
	}
	for (auto f = LLVMGetFirstFunction(module); f; f = LLVMGetNextFunction(f)) {
		Block header = nullptr;
		std::vector<Choice> taps;
		for (auto block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block)) {
			auto update = cached_tap(*this, LLVMGetFirstInstruction(block), header);
			if (update.branch) {
				taps.push_back(update);
			}
		}
		// With just one read there's no latency to hide behind another tap.
		if (taps.size() >= 2) {
			for (auto &tap : taps) {
				// Select the update arm. SimplifyCFG removes the dead cache.
				LLVMSetCondition(tap.branch, LLVMConstInt(boolean, tap.yes == 1, false));
			}
			filters.push_back(f);
		}
	}
	if (!filters.empty()) {
		auto attr = LLVMCreateEnumAttribute(ctx, LLVMGetEnumAttributeKindForName("alwaysinline", 12), 0);
		for (auto f = LLVMGetFirstFunction(module); f; f = LLVMGetNextFunction(f)) {
			if (scalar_math(f)) {
				LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex, attr);
			}
		}
	}
	return filters;
}
} // namespace shader_ir
