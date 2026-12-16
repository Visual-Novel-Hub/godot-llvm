#include "stage.h"

namespace shader_ir {
// A short chain of pure expressions can be evaluated on both sides of
// select. Leave conditional loads, texture samples and writes in their
// original control flow. In particular do not speculate a dynamic index.
bool Stage::simple_value(TIntermTyped *node, unsigned depth) {
	if (!node || node->getQualifier().volatil) {
		return false;
	}
	if (node->getAsConstantUnion()) {
		return true;
	}
	if (node->getAsSymbolNode()) {
		switch (node->getQualifier().storage) {
			case EvqTemporary:
			case EvqGlobal:
			case EvqIn:
			case EvqConst:
			case EvqConstReadOnly:
			case EvqUniform:
				return true;
			default:
				return false;
		}
	}
	if (!depth) {
		return false;
	}
	if (auto *bin = node->getAsBinaryNode()) {
		switch (bin->getOp()) {
			case EOpIndexDirect:
			case EOpIndexDirectStruct:
				return bin->getRight()->getAsConstantUnion() && simple_value(bin->getLeft(), depth - 1);
			case EOpVectorSwizzle:
				return simple_value(bin->getLeft(), depth - 1);
			case EOpAdd:
			case EOpSub:
			case EOpMul:
			case EOpEqual:
			case EOpNotEqual:
			case EOpLessThan:
			case EOpGreaterThan:
			case EOpLessThanEqual:
			case EOpGreaterThanEqual:
				return simple_value(bin->getLeft(), depth - 1) && simple_value(bin->getRight(), depth - 1);
			default:
				return false;
		}
	}
	if (auto *un = node->getAsUnaryNode()) {
		return (un->getOp() == EOpNegative || un->getOp() == EOpLogicalNot) && simple_value(un->getOperand(), depth - 1);
	}
	if (auto *select = node->getAsSelectionNode(); select && select->getTrueBlock() && select->getFalseBlock()) {
		return simple_value(select->getCondition(), depth - 1) && simple_value(select->getTrueBlock()->getAsTyped(), depth - 1) &&
				simple_value(select->getFalseBlock()->getAsTyped(), depth - 1);
	}
	return false;
}

Value Stage::selection(TIntermSelection *node) {
	auto cond = expression(node->getCondition());
	if (!cond) {
		return nullptr;
	}
	bool value = node->getBasicType() != EbtVoid;
	if (optimize_flow && !node->getDontFlatten() && value && (node->isScalar() || node->isVector()) && node->getTrueBlock() && node->getFalseBlock() &&
			simple_value(node->getTrueBlock()->getAsTyped()) && simple_value(node->getFalseBlock()->getAsTyped())) {
		auto x = expression(node->getTrueBlock()->getAsTyped());
		auto y = expression(node->getFalseBlock()->getAsTyped());
		return x && y ? LLVMBuildSelect(b, cond, x, y, "") : nullptr;
	}
	// SimplifyCFG can fold successive else-if arms into one shared merge.
	if (auto *other = node->getFalseBlock() ? node->getFalseBlock()->getAsSelectionNode() : nullptr) {
		shared_merge |= other->getFalseBlock() && other->getFalseBlock()->getAsSelectionNode();
	}
	Block yes = block("then"), no = block("else"), end = block("join");
	LLVMBuildCondBr(b, cond, yes, no);
	auto arm = [&](Block &where, TIntermNode *part) -> Value {
		LLVMPositionBuilderAtEnd(b, where);
		Value v = nullptr;
		if (value) {
			v = expression(part->getAsTyped());
		} else {
			statement(part);
		}
		where = LLVMGetInsertBlock(b);
		jump(end);
		return v;
	};
	auto x = arm(yes, node->getTrueBlock());
	auto y = arm(no, node->getFalseBlock());
	LLVMPositionBuilderAtEnd(b, end);
	// Rejoin two returning arms at their lexical merge. A chain of
	// such selections then remains structured without StructurizeCFG.
	if (!value) {
		auto left = LLVMGetBasicBlockTerminator(yes);
		auto right = LLVMGetBasicBlockTerminator(no);
		if (!optimize_flow || !LLVMIsAReturnInst(left) || !LLVMIsAReturnInst(right) || !LLVMGetNumOperands(left)) {
			return nullptr;
		}
		x = LLVMGetOperand(left, 0);
		y = LLVMGetOperand(right, 0);
		LLVMInstructionEraseFromParent(left);
		LLVMInstructionEraseFromParent(right);
		LLVMPositionBuilderAtEnd(b, yes);
		LLVMBuildBr(b, end);
		LLVMPositionBuilderAtEnd(b, no);
		LLVMBuildBr(b, end);
		LLVMPositionBuilderAtEnd(b, end);
	}
	if (!x || !y) {
		return nullptr;
	}
	auto phi = LLVMBuildPhi(b, LLVMTypeOf(x), "");
	LLVMAddIncoming(phi, &x, &yes, 1);
	LLVMAddIncoming(phi, &y, &no, 1);
	if (!value) {
		LLVMBuildRet(b, phi);
		return nullptr;
	}
	return phi;
}

void Stage::loop(TIntermLoop *node) {
	has_loop = true;
	Block test = block("test"), body = block("body"), step = block("step"), done = block("done");
	Block old_exit = exit, old_next = next;
	exit = done;
	next = step;
	jump(node->testFirst() ? test : body);
	LLVMPositionBuilderAtEnd(b, test);
	if (node->getTest()) {
		auto v = expression(node->getTest()->getAsTyped());
		if (v) {
			LLVMBuildCondBr(b, v, body, done);
		}
	} else {
		jump(body);
	}
	LLVMPositionBuilderAtEnd(b, body);
	statement(node->getBody());
	jump(next);
	// A break and the loop test can both branch to the same merge block.
	if (auto use = LLVMGetFirstUse(LLVMBasicBlockAsValue(done))) {
		shared_merge |= LLVMGetNextUse(use) != nullptr;
	}
	LLVMPositionBuilderAtEnd(b, step);
	if (node->getTerminal()) {
		expression(node->getTerminal());
	}
	jump(test);
	LLVMPositionBuilderAtEnd(b, done);
	exit = old_exit;
	next = old_next;
}

void Stage::switch_body(TIntermSwitch *node) {
	auto value = expression(node->getCondition()->getAsTyped());
	if (!value) {
		return;
	}
	auto old = exit;
	exit = block("end.switch");
	auto sw = LLVMBuildSwitch(b, value, exit, 0);
	for (auto *part : node->getBody()->getSequence()) {
		auto *label = part->getAsBranchNode();
		if (label && (label->getFlowOp() == EOpCase || label->getFlowOp() == EOpDefault)) {
			Block target = block("case");
			jump(target);
			LLVMPositionBuilderAtEnd(b, target);
			if (label->getFlowOp() == EOpDefault) {
				LLVMSetSuccessor(sw, 0, target);
			} else {
				auto *c = label->getExpression()->getAsConstantUnion();
				auto v = c ? literal(c) : reject("case expression");
				if (!v) {
					return;
				}
				LLVMAddCase(sw, v, target);
			}
		} else {
			statement(part);
		}
	}
	jump(exit);
	LLVMPositionBuilderAtEnd(b, exit);
	exit = old;
}

void Stage::statement(TIntermNode *node) {
	if (!node || !error.empty() || terminated()) {
		return;
	}
	if (auto *a = node->getAsAggregate()) {
		if (a->getOp() == EOpSequence || a->getOp() == EOpScope) {
			for (auto *item : a->getSequence()) {
				statement(item);
			}
			return;
		}
	}
	if (auto *decl = node->getAsVariableDecl()) {
		address(decl->getDeclSymbol());
		statement(decl->getInitNode());
	} else if (auto *branch = node->getAsBranchNode()) {
		switch (branch->getFlowOp()) {
			case EOpTerminateInvocation:
				if (spv_target.version < EShTargetSpv_1_6 || source.getStage() != EShLangFragment) {
					reject("terminate invocation");
					return;
				}
				native(spv::Op::OpTerminateInvocation, LLVMVoidTypeInContext(ctx), {});
				LLVMBuildUnreachable(b);
				break;
			case EOpDemote:
				if (spv_target.version < EShTargetSpv_1_6 || source.getStage() != EShLangFragment) {
					reject("demote to helper");
					return;
				}
				[[fallthrough]];
			case EOpKill: {
				// In SPIR-V 1.6 discard demotes a lane to a helper invocation.
				// Execution continues, so the intrinsic can stay at the call site.
				if (spv_target.version >= EShTargetSpv_1_6) {
					intrinsic("llvm.spv.discard", {});
					break;
				}
				// LLVM models discard as willreturn. Following it with unreachable
				// lets SimplifyCFG erase the path. Keep OpKill in its own block
				// so llc can terminate it without dropping a merge or phi edge.
				auto sig = LLVMFunctionType(LLVMVoidTypeInContext(ctx), nullptr, 0, false);
				auto kill = LLVMGetNamedFunction(module, "shader.discard");
				if (!kill) {
					kill = LLVMAddFunction(module, "shader.discard", sig);
					LLVMSetLinkage(kill, LLVMInternalLinkage);
					LLVMAddAttributeAtIndex(kill, LLVMAttributeFunctionIndex, LLVMCreateEnumAttribute(ctx, LLVMGetEnumAttributeKindForName("noinline", 8), 0));
					auto resume = LLVMGetInsertBlock(b);
					LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(ctx, kill, "entry"));
					intrinsic("llvm.spv.discard", {});
					LLVMBuildRetVoid(b);
					LLVMPositionBuilderAtEnd(b, resume);
				}
				LLVMBuildCall2(b, sig, kill, nullptr, 0, "");
				break;
			}
			case EOpReturn:
				++exit_edges;
				if (branch->getExpression()) {
					auto v = expression(branch->getExpression());
					if (v) {
						LLVMBuildRet(b, v);
					}
				} else {
					LLVMBuildRetVoid(b);
				}
				break;
			case EOpBreak:
				jump(exit);
				break;
			case EOpContinue:
				++exit_edges;
				if (optimize_flow) {
					// Give nested early continues distinct merge targets. The
					// final edge still runs the loop's iteration expression once.
					auto merge = block("continue.join");
					jump(merge);
					LLVMPositionBuilderAtEnd(b, merge);
					jump(next);
					next = merge;
				} else {
					jump(next);
				}
				break;
			default:
				reject("branch");
		}
	} else if (auto *cond = node->getAsSelectionNode()) {
		selection(cond);
	} else if (auto *iter = node->getAsLoopNode()) {
		loop(iter);
	} else if (auto *sw = node->getAsSwitchNode()) {
		switch_body(sw);
	} else {
		expression(node->getAsTyped());
	}
}
} // namespace shader_ir
