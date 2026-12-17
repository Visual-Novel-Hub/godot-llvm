#include "serialize.h"

#include <llvm/Support/raw_ostream.h>
#include <mlir/Dialect/Arith/IR/Arith.h>
#include <mlir/Dialect/MemRef/IR/MemRef.h>
#include <mlir/Dialect/MemRef/IR/MemRefMemorySlot.h>
#include <mlir/Dialect/SCF/IR/SCF.h>
#include <mlir/Dialect/SPIRV/IR/SPIRVOps.h>
#include <mlir/Dialect/UB/IR/UBOps.h>
#include <mlir/Pass/PassManager.h>
#include <mlir/Transforms/Passes.h>

namespace shader_ir {
namespace {
using namespace mlir;
namespace sp = mlir::spirv;

// Only private, non-escaping storage is promotable. In particular a pointer
// passed to a function, or accessed through an early exit, stays addressable.
bool simpleAccess(Operation *op) {
	if (!isa<sp::LoadOp, sp::StoreOp>(op) || !op->getAttrs().empty()) {
		return false;
	}
	for (auto *parent = op->getParentOp(); !isa<sp::FuncOp>(parent); parent = parent->getParentOp()) {
		if (!isa<scf::IfOp, scf::ForOp, scf::WhileOp>(parent)) {
			return false;
		}
	}
	return true;
}

std::optional<int32_t> constantIndex(Value v) {
	if (auto c = v.getDefiningOp<sp::ConstantOp>()) {
		if (auto attr = dyn_cast<IntegerAttr>(c.getValue())) {
			if (attr.getValue().getBitWidth() <= 32) {
				return attr.getValue().getSExtValue();
			}
		}
	}
	return std::nullopt;
}

void materializeLocal(sp::VariableOp var) {
	if (var->getNumOperands() || var->hasAttr("relaxed_precision") || var->hasAttr("volatile")) {
		return;
	}
	auto type = cast<sp::PointerType>(var.getType()).getPointeeType();
	auto array = dyn_cast<sp::ArrayType>(type);
	auto element = array ? array.getElementType() : type;
	if (!element.isIntOrFloat() && !isa<VectorType>(element)) {
		return;
	}
	SmallVector<sp::AccessChainOp> chains;
	SmallVector<Operation *> accesses;
	for (Operation *user : var->getUsers()) {
		if (auto chain = dyn_cast<sp::AccessChainOp>(user)) {
			if (chain->getNumOperands() != 2 || chain->hasAttr("non_uniform")) {
				return;
			}
			if (array) {
				auto i = constantIndex(chain->getOperand(1));
				if (!i || *i < 0 || unsigned(*i) >= array.getNumElements() || array.getNumElements() > 32) {
					return;
				}
			} else if (!isa<VectorType>(type)) {
				return;
			}
			for (auto *access : chain->getUsers()) {
				if (!simpleAccess(access)) {
					return;
				}
				accesses.push_back(access);
			}
			chains.push_back(chain);
		} else if (!array && simpleAccess(user)) {
			accesses.push_back(user);
		} else {
			return;
		}
	}

	OpBuilder b(var);
	SmallVector<int64_t> shape;
	if (array) {
		shape.push_back(array.getNumElements());
	}
	auto slot = memref::AllocaOp::create(b, var.getLoc(), MemRefType::get(shape, element));
	for (auto *op : accesses) {
		b.setInsertionPoint(op);
		auto loc = op->getLoc();
		SmallVector<Value> indices;
		Value lane;
		if (auto chain = op->getOperand(0).getDefiningOp<sp::AccessChainOp>()) {
			auto index = chain->getOperand(1);
			if (array) {
				indices.push_back(arith::ConstantIndexOp::create(b, loc, *constantIndex(index)));
			} else {
				lane = index;
			}
		}
		auto load = [&]() -> Value { return memref::LoadOp::create(b, loc, slot, indices); };
		if (isa<sp::LoadOp>(op)) {
			Value value = load();
			if (lane) {
				if (auto index = constantIndex(lane)) {
					value = sp::CompositeExtractOp::create(b, loc, value, ArrayRef<int32_t>{ *index });
				} else {
					value = sp::VectorExtractDynamicOp::create(b, loc, op->getResult(0).getType(), value, lane);
				}
			}
			op->getResult(0).replaceAllUsesWith(value);
		} else {
			Value value = op->getOperand(1);
			if (lane) {
				if (auto index = constantIndex(lane)) {
					value = sp::CompositeInsertOp::create(b, loc, value, load(), ArrayRef<int32_t>{ *index });
				} else {
					value = sp::VectorInsertDynamicOp::create(b, loc, load(), value, lane);
				}
			}
			memref::StoreOp::create(b, loc, value, slot, indices);
		}
		op->erase();
	}
	for (auto chain : chains) {
		chain.erase();
	}
	var.erase();
}

// Only speculate computations that remain valid for a zero-trip loop.
// In particular, do not move loads, texture samples, derivatives, subgroup
// operations or anything whose execution depends on the active lanes.
bool invariantCandidate(Operation *op) {
	return isa<sp::ConstantOp, sp::BitcastOp, sp::IAddOp, sp::IMulOp, sp::ISubOp,
			sp::FAddOp, sp::FMulOp, sp::FSubOp, sp::FNegateOp, sp::SNegateOp,
			sp::MatrixTimesMatrixOp, sp::MatrixTimesVectorOp, sp::VectorTimesMatrixOp,
			sp::MatrixTimesScalarOp, sp::VectorTimesScalarOp, sp::DotOp,
			sp::VectorShuffleOp, sp::CompositeExtractOp, sp::CompositeConstructOp>(op);
}

void hoist(LoopLikeOpInterface loop) {
	for (Region *region : loop.getLoopRegions()) {
		for (auto &op : llvm::make_early_inc_range(region->front())) {
			if (invariantCandidate(&op) && llvm::all_of(op.getOperands(), [&](Value v) { return loop.isDefinedOutsideOfLoop(v); })) {
				op.moveBefore(loop);
			}
		}
	}
}

// Reuse pure expressions, including pointer computations, but never the
// contents of a pointer. Equality includes precision and other decorations.
void shareExpressions(Block &block) {
	using Eq = OperationEquivalence;
	constexpr auto flags = Eq::IgnoreLocations | Eq::IgnoreCommutativity;
	llvm::DenseMap<llvm::hash_code, SmallVector<Operation *, 1>> known;
	for (auto &op : llvm::make_early_inc_range(block)) {
		if (!invariantCandidate(&op) && !isa<sp::AddressOfOp, sp::AccessChainOp>(op)) {
			continue;
		}
		auto &bucket = known[Eq::computeHash(&op, Eq::directHashValue, Eq::ignoreHashValue, flags)];
		auto found = llvm::find_if(bucket, [&](Operation *prev) { return Eq::isEquivalentTo(prev, &op, flags); });
		if (found == bucket.end()) {
			bucket.push_back(&op);
		} else {
			op.replaceAllUsesWith(*found);
			op.erase();
		}
	}
}

// Delay a pure operation until its first user, without extending the
// live range of any input. Stay in the same block and never move a load,
// derivative, sample, subgroup operation or other invocation-sensitive work.
void shortenLiveRanges(Block &block) {
	SmallVector<Operation *> candidates;
	for (auto &op : llvm::reverse(block)) {
		if (invariantCandidate(&op) && op.getNumOperands() && !op.use_empty()) {
			candidates.push_back(&op);
		}
	}
	for (auto *op : candidates) {
		Operation *first = nullptr;
		for (auto *user : op->getUsers()) {
			auto *anchor = block.findAncestorOpInBlock(*user);
			if (!anchor) {
				first = nullptr; // A user in a different CFG block.
				break;
			}
			if (!first || anchor->isBeforeInBlock(first)) {
				first = anchor;
			}
		}
		if (!first || first == op->getNextNode()) {
			continue;
		}
		auto liveAtFirstUse = [&](Value input) {
			if (input.getDefiningOp<sp::ConstantOp>()) {
				return true;
			}
			return llvm::any_of(input.getUsers(), [&](Operation *user) {
				auto *anchor = block.findAncestorOpInBlock(*user);
				return anchor && !anchor->isBeforeInBlock(first);
			});
		};
		if (llvm::all_of(op->getOperands(), liveAtFirstUse)) {
			op->moveBefore(first);
		}
	}
}

// mem2reg can carry an overwritten index or temporary through every
// iteration. Remove a lane only when both the incoming value and the
// result are unused. Keep the operations computing the yield for effects.
void pruneCarried(scf::ForOp op) {
	auto *body = op.getBody();
	auto yield = cast<scf::YieldOp>(body->back());
	llvm::BitVector drop(op.getNumResults());
	SmallVector<Value> init;
	for (auto [i, arg] : llvm::enumerate(op.getRegionIterArgs())) {
		if (arg.use_empty() && op.getResult(i).use_empty()) {
			drop.set(i);
		} else {
			init.push_back(op.getInitArgs()[i]);
		}
	}
	if (drop.none()) {
		return;
	}
	OpBuilder b(op);
	auto next = scf::ForOp::create(b, op.getLoc(), op.getLowerBound(), op.getUpperBound(), op.getStep(), init);
	next.getRegion().takeBody(op.getRegion());
	yield->eraseOperands(drop);
	unsigned kept = 0;
	for (unsigned i = 0; i < drop.size(); ++i) {
		if (!drop.test(i)) {
			op.getResult(i).replaceAllUsesWith(next.getResult(kept++));
		}
	}
	for (int i = drop.find_last(); i >= 0; i = drop.find_prev(i)) {
		body->eraseArgument(i + 1); // The induction variable comes first.
	}
	op.erase();
}

void moveBody(Block *from, Block *to, ValueRange inputs = {}) {
	for (auto [arg, value] : llvm::zip_equal(from->getArguments(), inputs)) {
		arg.replaceAllUsesWith(value);
	}
	to->getOperations().splice(to->end(), from->getOperations());
}

// SPIR-V merge block arguments serialize directly as OpPhi. Passing them
// through spirv.mlir.merge keeps the selection's results in SSA.
void lowerIf(scf::IfOp op) {
	OpBuilder b(op);
	auto loc = op.getLoc();
	auto selection = sp::SelectionOp::create(b, loc, op.getResultTypes(), sp::SelectionControl::None);
	auto *head = b.createBlock(&selection.getBody());
	auto *yes = b.createBlock(&selection.getBody());
	auto *no = b.createBlock(&selection.getBody());
	auto *end = b.createBlock(&selection.getBody());
	for (auto t : op.getResultTypes()) {
		end->addArgument(t, loc);
	}
	sp::MergeOp::create(b, loc, end->getArguments());
	b.setInsertionPointToEnd(head);
	sp::BranchConditionalOp::create(b, loc, op.getCondition(), yes, ValueRange(), no, ValueRange());
	Block *arms[] = { yes, no };
	for (auto [region, arm] : llvm::zip_equal(op->getRegions(), arms)) {
		b.setInsertionPointToEnd(arm);
		if (region.empty()) {
			sp::BranchOp::create(b, loc, end);
			continue;
		}
		moveBody(&region.front(), arm);
		auto yield = cast<scf::YieldOp>(arm->back());
		sp::BranchOp::create(b, loc, end, yield.getOperands());
		yield.erase();
	}
	op.replaceAllUsesWith(selection.getResults());
	op.erase();
}

void lowerLoop(Operation *op) {
	OpBuilder b(op);
	auto loc = op->getLoc();
	auto loop = sp::LoopOp::create(b, loc, op->getResultTypes(), sp::LoopControl::None);
	auto *entry = b.createBlock(&loop.getBody());
	auto *head = b.createBlock(&loop.getBody());
	auto *body = b.createBlock(&loop.getBody());
	auto *step = b.createBlock(&loop.getBody());
	auto *end = b.createBlock(&loop.getBody());
	SmallVector<Value> init, next, results;
	if (auto counted = dyn_cast<scf::ForOp>(op)) {
		init.push_back(counted.getLowerBound());
		llvm::append_range(init, counted.getInitArgs());
	} else {
		llvm::append_range(init, cast<scf::WhileOp>(op).getInits());
	}
	for (Value v : init) {
		head->addArgument(v.getType(), loc);
	}
	b.setInsertionPointToEnd(entry);
	sp::BranchOp::create(b, loc, head, init);
	if (auto counted = dyn_cast<scf::ForOp>(op)) {
		auto iv = head->getArgument(0);
		b.setInsertionPointToEnd(head);
		Value test = sp::SLessThanOp::create(b, loc, iv, counted.getUpperBound());
		sp::BranchConditionalOp::create(b, loc, test, body, ValueRange(), end, ValueRange());
		moveBody(counted.getBody(), body, head->getArguments());
		llvm::append_range(results, head->getArguments().drop_front());
		b.setInsertionPointToEnd(step);
		next.push_back(sp::IAddOp::create(b, loc, iv, counted.getStep()));
	} else {
		auto repeat = cast<scf::WhileOp>(op);
		// Nested short-circuit selections in a condition must follow the
		// loop header, which ends with OpLoopMerge and an immediate branch.
		auto *test = b.createBlock(body);
		b.setInsertionPointToEnd(head);
		sp::BranchOp::create(b, loc, test);
		moveBody(repeat.getBeforeBody(), test, head->getArguments());
		auto check = cast<scf::ConditionOp>(test->back());
		llvm::append_range(results, check.getArgs());
		b.setInsertionPointToEnd(test);
		sp::BranchConditionalOp::create(b, loc, check.getCondition(), body, ValueRange(), end, ValueRange());
		check.erase();
		moveBody(repeat.getAfterBody(), body, results);
	}
	auto yield = cast<scf::YieldOp>(body->back());
	// A backedge can refer to a nested selection/loop. LLVM 23 rewrites
	// those results during serialization, after recording the header's
	// forward references. Route them through stable continue arguments.
	SmallVector<Value> forwarded;
	for (Value value : yield.getOperands()) {
		if (isa_and_nonnull<sp::SelectionOp, sp::LoopOp>(value.getDefiningOp())) {
			forwarded.push_back(value);
			next.push_back(step->addArgument(value.getType(), loc));
		} else {
			next.push_back(value);
		}
	}
	yield.erase();
	b.setInsertionPointToEnd(body);
	sp::BranchOp::create(b, loc, step, forwarded);
	b.setInsertionPointToEnd(step);
	sp::BranchOp::create(b, loc, head, next);
	b.setInsertionPointToEnd(end);
	sp::MergeOp::create(b, loc, results);
	op->replaceAllUsesWith(loop.getResults());
	op->erase();
}

// OpSampledImage and its user must be in the same SPIR-V basic block.
// A selection in the coordinate can split even one MLIR block during
// serialization. Keep the loads in place and combine their values at use.
void placeSampledImages(Operation *module) {
	SmallVector<Operation *> images;
	module->walk([&](Operation *op) {
		if (isa<sp::SampledImageOp>(op) || op->getName().getStringRef() == "spirv.SampledDepthImage") {
			images.push_back(op);
		}
	});
	for (Operation *image : images) {
		for (OpOperand &use : llvm::make_early_inc_range(image->getUses())) {
			if (image->hasOneUse()) {
				image->moveBefore(use.getOwner());
			} else {
				OpBuilder builder(use.getOwner());
				use.set(builder.clone(*image)->getResult(0));
			}
		}
	}
}

void dump(Operation *mod, std::string &out) {
	llvm::raw_string_ostream stream(out);
	mod->print(stream, OpPrintingFlags().assumeVerified());
}
} // namespace

bool lowerStructured(Stage &stage, Operation *module, bool capture) {
	auto *context = module->getContext();
	DialectRegistry registry;
	memref::registerMemorySlotExternalModels(registry);
	context->appendDialectRegistry(registry);
	context->loadDialect<memref::MemRefDialect, arith::ArithDialect, ub::UBDialect>();
	// Rewriting a slot can also erase the next operation in the block.
	SmallVector<sp::VariableOp> locals;
	module->walk([&](sp::VariableOp op) { locals.push_back(op); });
	for (auto var : locals) {
		materializeLocal(var);
	}
	if (capture) {
		dump(module, stage.local_ir);
	}
	auto passes = PassManager::on<sp::FuncOp>(context);
	passes.addPass(createSROA());
	passes.addPass(createMem2Reg());
	for (auto fn : cast<sp::ModuleOp>(module).getBody()->getOps<sp::FuncOp>()) {
		if (failed(passes.run(fn))) {
			return false;
		}
	}
	if (stage.level >= 2) {
		module->walk([](scf::ForOp loop) { pruneCarried(loop); });
		module->walk([](LoopLikeOpInterface loop) { hoist(loop); });
		module->walk<WalkOrder::PreOrder>([](Block *block) {
			shareExpressions(*block);
			shortenLiveRanges(*block);
		});
	}
	if (capture) {
		dump(module, stage.ssa_ir);
	}
	auto result = module->walk([&](Operation *op) {
		if (auto selection = dyn_cast<scf::IfOp>(op)) {
			lowerIf(selection);
		} else if (isa<scf::ForOp, scf::WhileOp>(op)) {
			lowerLoop(op);
		} else if (isa<ub::PoisonOp>(op)) {
			OpBuilder b(op);
			auto undef = sp::UndefOp::create(b, op->getLoc(), op->getResult(0).getType());
			op->getResult(0).replaceAllUsesWith(undef);
			op->erase();
		} else if (isa<arith::ConstantIndexOp>(op) && op->use_empty()) {
			op->erase();
		} else if (op->getName().getDialectNamespace() == "memref") {
			op->emitError("local storage was not promoted");
			return WalkResult::interrupt();
		}
		return WalkResult::advance();
	});
	if (result.wasInterrupted()) {
		return false;
	}
	placeSampledImages(module);
	return true;
}
} // namespace shader_ir
