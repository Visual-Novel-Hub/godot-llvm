#include "serialize.h"

#include <llvm/ADT/SetVector.h>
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

void copyLoopControl(Operation *from, Operation *to) {
	for (auto name : { "loop_control", "loop_operands" }) {
		if (auto attr = from->getAttr(name)) {
			to->setAttr(name, attr);
		}
	}
}

void materializeLocal(sp::VariableOp var) {
	if (var->getNumOperands() || var->hasAttr("null_init") || var->hasAttr("relaxed_precision") || var->hasAttr("volatile")) {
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

// A hoisted value stays in a register for the whole loop. On Mali GPUs that
// costs more than a repeated addition or float product, often free in an FMA.
// Move only operations worth a register, with the cheap inputs they need.
bool worthRegister(Operation *op) {
	return isa<sp::ConstantOp, sp::IMulOp, sp::MatrixTimesMatrixOp, sp::MatrixTimesVectorOp,
			sp::VectorTimesMatrixOp, sp::MatrixTimesScalarOp>(op);
}

void hoist(LoopLikeOpInterface loop) {
	for (Region *region : loop.getLoopRegions()) {
		llvm::SetVector<Operation *> invariant;
		for (auto &op : region->front()) {
			if (invariantCandidate(&op) && llvm::all_of(op.getOperands(), [&](Value v) {
						return loop.isDefinedOutsideOfLoop(v) || invariant.contains(v.getDefiningOp());
					})) {
				invariant.insert(&op);
			}
		}
		llvm::DenseSet<Operation *> moved;
		for (auto *op : llvm::reverse(invariant)) {
			if (moved.contains(op) || worthRegister(op)) {
				moved.insert(op);
				for (Value v : op->getOperands()) {
					if (invariant.contains(v.getDefiningOp())) {
						moved.insert(v.getDefiningOp());
					}
				}
			}
		}
		for (auto *op : invariant) {
			if (moved.contains(op)) {
				op->moveBefore(loop);
			}
		}
	}
}

// Restrict reuse to immutable shader inputs. A load of a mutable buffer
// may observe a store through an alias, even within the same basic block.
bool reusableLoad(Operation &op) {
	auto load = dyn_cast<sp::LoadOp>(op);
	if (!load || load.getMemoryAccess() || op.hasAttr("non_uniform")) {
		return false;
	}
	Value ptr = op.getOperand(0);
	auto storage = cast<sp::PointerType>(ptr.getType()).getStorageClass();
	if (storage != sp::StorageClass::Input && storage != sp::StorageClass::PushConstant && storage != sp::StorageClass::Uniform) {
		return false;
	}
	while (auto chain = ptr.getDefiningOp<sp::AccessChainOp>()) {
		if (chain->hasAttr("non_uniform")) {
			return false;
		}
		ptr = chain->getOperand(0);
	}
	auto address = ptr.getDefiningOp<sp::AddressOfOp>();
	if (!address) {
		return false;
	}
	auto var = op.getParentOfType<sp::ModuleOp>().lookupSymbol<sp::GlobalVariableOp>(address.getVariable());
	return var && !var->hasAttr("coherent") && !var->hasAttr("volatile");
}

bool closeLoads(Operation *previous, Operation *load) {
	auto type = load->getResult(0).getType();
	auto vector = dyn_cast<VectorType>(type);
	if (!vector && !type.isIntOrFloat()) {
		return false;
	}
	unsigned width = vector ? vector.getNumElements() : 1;
	// Limit the extra lifetime to four component-instruction pairs:
	// a scalar can span four operations, a vec4 only one. Ignore addresses
	// and constants, which do not keep an intermediate result live.
	unsigned limit = 4 / width;
	unsigned gap = 0;
	for (auto *op = previous->getNextNode(); op != load; op = op->getNextNode()) {
		if (op->getNumRegions() || isa<sp::FunctionCallOp>(op)) {
			return false;
		}
		if (!isa<sp::ConstantOp, sp::AccessChainOp, sp::AddressOfOp>(op) && ++gap > limit) {
			return false;
		}
	}
	return true;
}

void shareExpressions(Block &block) {
	using Eq = OperationEquivalence;
	constexpr auto flags = Eq::IgnoreLocations | Eq::IgnoreCommutativity;
	llvm::DenseMap<llvm::hash_code, SmallVector<Operation *, 1>> known;
	for (auto &op : llvm::make_early_inc_range(block)) {
		if (!invariantCandidate(&op) && !isa<sp::AddressOfOp, sp::AccessChainOp>(op) && !reusableLoad(op)) {
			continue;
		}
		auto &bucket = known[Eq::computeHash(&op, Eq::directHashValue, Eq::ignoreHashValue, flags)];
		auto found = llvm::find_if(bucket, [&](Operation *prev) { return Eq::isEquivalentTo(prev, &op, flags); });
		if (found == bucket.end()) {
			bucket.push_back(&op);
		} else if (isa<sp::LoadOp>(op) && !closeLoads(*found, &op)) {
			*found = &op;
		} else {
			op.replaceAllUsesWith(*found);
			op.erase();
		}
	}
	// A narrowing swizzle can disappear during SPIR-V simplification,
	// leaving the original wide vector live across an entire loop. Reuse
	// dominating scalar extracts only if they cover every nested use.
	for (auto shuffle : block.getOps<sp::VectorShuffleOp>()) {
		Value result = shuffle->getResult(0);
		if (shuffle->getOperand(0) != shuffle->getOperand(1) ||
				cast<VectorType>(result.getType()).getNumElements() >= cast<VectorType>(shuffle->getOperand(0).getType()).getNumElements()) {
			continue;
		}
		SmallVector<Operation *> lanes;
		SmallVector<Operation *> nested;
		for (auto *user : result.getUsers()) {
			if (!isa<sp::CompositeExtractOp>(user)) {
				nested.clear();
				break;
			}
			(user->getBlock() == &block ? lanes : nested).push_back(user);
		}
		SmallVector<Operation *> replacements;
		for (auto *user : nested) {
			auto *anchor = block.findAncestorOpInBlock(*user);
			auto found = llvm::find_if(lanes, [&](Operation *lane) {
				return anchor && lane->isBeforeInBlock(anchor) && Eq::isEquivalentTo(lane, user, flags);
			});
			if (found == lanes.end()) {
				break;
			}
			replacements.push_back(*found);
		}
		if (replacements.size() == nested.size()) {
			for (auto [user, lane] : llvm::zip(nested, replacements)) {
				user->replaceAllUsesWith(lane);
				user->erase();
			}
		}
	}
}

unsigned liveWords(Type type) {
	if (auto vector = dyn_cast<VectorType>(type)) {
		return vector.getNumElements();
	}
	if (auto matrix = dyn_cast<sp::MatrixType>(type)) {
		return matrix.getNumColumns() * liveWords(matrix.getColumnType());
	}
	return type.isIntOrFloat() ? 1 : 0;
}

// A read of an immutable input that is valid on every path. The branch may
// guard an array index, even a constant one if a specialization constant
// sets the length. Array types do not record that, so reject them all.
bool speculatableLoad(Operation *op) {
	if (!reusableLoad(*op)) {
		return false;
	}
	Value ptr = op->getOperand(0);
	while (auto chain = ptr.getDefiningOp<sp::AccessChainOp>()) {
		ptr = chain->getOperand(0);
		Type type = cast<sp::PointerType>(ptr.getType()).getPointeeType();
		for (Value v : llvm::drop_begin(chain->getOperands())) {
			auto index = constantIndex(v);
			if (!index || isa<sp::ArrayType, sp::RuntimeArrayType>(type)) {
				return false;
			}
			if (auto structure = dyn_cast<sp::StructType>(type)) {
				type = structure.getElementType(*index);
			} else if (auto matrix = dyn_cast<sp::MatrixType>(type)) {
				type = matrix.getColumnType();
			} else {
				type = cast<VectorType>(type).getElementType();
			}
		}
	}
	return true;
}

// The addition absorbs one product as a fused multiply-add. This only sets
// the price: contraction itself stays with fuseProducts or the driver.
bool fusesWithSum(Operation *op) {
	auto product = [](Operation *def) { return def && isa<sp::FMulOp, sp::VectorTimesScalarOp>(def); };
	return product(op) && !op->hasAttr("no_contraction") && !op->use_empty() && llvm::all_of(op->getUses(), [&](OpOperand &use) {
		auto *sum = use.getOwner();
		return sum->getBlock() == op->getBlock() && isa<sp::FAddOp, sp::FSubOp>(sum) && !sum->hasAttr("no_contraction") &&
				(use.getOperandNumber() == 0 || !product(sum->getOperand(0).getDefiningOp()));
	});
}

// Components a branch arm computes if it runs unconditionally. Return no
// value for operations that must not run on the other path: mutable memory,
// samples, derivatives, calls, and divisions, shifts or conversions that can
// be undefined. GPUs apply a floating point sign or absolute value for free.
std::optional<unsigned> speculationCost(Operation *op) {
	// SROA can leave unused index constants behind.
	if (isa<arith::ConstantIndexOp, sp::ConstantOp, sp::ReferenceOfOp, sp::BitcastOp, sp::VectorShuffleOp,
				sp::CompositeExtractOp, sp::CompositeConstructOp, sp::CompositeInsertOp,
				sp::AddressOfOp, sp::AccessChainOp, sp::FNegateOp, sp::GLFAbsOp>(op) ||
			fusesWithSum(op)) {
		return 0;
	}
	if (isa<sp::LoadOp>(op)) {
		auto type = op->getResult(0).getType();
		if ((!type.isIntOrFloat() && !isa<VectorType>(type)) || !speculatableLoad(op)) {
			return std::nullopt;
		}
		return liveWords(type);
	}
	if (isa<sp::DotOp>(op)) {
		return liveWords(op->getOperand(0).getType());
	}
	if (isa<sp::IAddOp, sp::ISubOp, sp::IMulOp, sp::SNegateOp,
				sp::FAddOp, sp::FSubOp, sp::FMulOp, sp::VectorTimesScalarOp, sp::GLSAbsOp, sp::GLFMinOp, sp::GLUMinOp, sp::GLSMinOp,
				sp::GLFMaxOp, sp::GLUMaxOp, sp::GLSMaxOp,
				sp::BitwiseAndOp, sp::BitwiseOrOp, sp::BitwiseXorOp, sp::NotOp,
				sp::ConvertSToFOp, sp::ConvertUToFOp, sp::SelectOp,
				sp::LogicalAndOp, sp::LogicalOrOp, sp::LogicalNotOp, sp::LogicalEqualOp, sp::LogicalNotEqualOp,
				sp::IEqualOp, sp::INotEqualOp, sp::ULessThanOp, sp::ULessThanEqualOp, sp::UGreaterThanOp, sp::UGreaterThanEqualOp,
				sp::SLessThanOp, sp::SLessThanEqualOp, sp::SGreaterThanOp, sp::SGreaterThanEqualOp,
				sp::FOrdEqualOp, sp::FOrdNotEqualOp, sp::FOrdLessThanOp, sp::FOrdLessThanEqualOp,
				sp::FOrdGreaterThanOp, sp::FOrdGreaterThanEqualOp,
				sp::FUnordEqualOp, sp::FUnordNotEqualOp, sp::FUnordLessThanOp, sp::FUnordLessThanEqualOp,
				sp::FUnordGreaterThanOp, sp::FUnordGreaterThanEqualOp>(op)) {
		return liveWords(op->getResult(0).getType());
	}
	return std::nullopt;
}

// Evaluate both arms of a small branch and select the results. SPIRV-Tools
// only converts joins whose inputs already dominate the merge block. Visit
// inner branches first, so that a short else-if chain can fold completely.
void selectResults(scf::IfOp op, Stage &stage) {
	// Both arms stay live up to the selects. Beyond eight components the
	// extra work and registers can cost more than the branch.
	constexpr unsigned limit = 8;
	unsigned cost = 0;
	for (Region &region : op->getRegions()) {
		if (region.empty()) {
			continue;
		}
		for (auto &nested : region.front().without_terminator()) {
			auto components = speculationCost(&nested);
			if (!components || (cost += *components) > limit) {
				return;
			}
		}
	}
	if (!llvm::all_of(op.getResultTypes(), [](Type t) { return t.isIntOrFloat() || isa<VectorType>(t); })) {
		return;
	}
	for (Region &region : op->getRegions()) {
		if (!region.empty()) {
			for (auto &nested : llvm::make_early_inc_range(region.front().without_terminator())) {
				nested.moveBefore(op);
			}
		}
	}
	if (op.getNumResults()) {
		OpBuilder b(op);
		auto loc = op.getLoc();
		Value cond = op.getCondition();
		llvm::SmallDenseMap<Type, Value, 2> masks;
		for (auto [result, yes, no] : llvm::zip_equal(op.getResults(), op.thenYield().getOperands(), op.elseYield().getOperands())) {
			Value value;
			if (yes == no) {
				value = yes;
			} else if (no == cond) { // cond && yes
				value = sp::LogicalAndOp::create(b, loc, cond, yes);
			} else if (yes == cond) { // cond || no
				value = sp::LogicalOrOp::create(b, loc, cond, no);
			} else {
				Value mask = cond;
				if (auto vector = dyn_cast<VectorType>(result.getType())) {
					// Before SPIR-V 1.4 a vector select needs one condition per component.
					auto type = VectorType::get(vector.getShape(), cond.getType());
					auto &splat = masks[type];
					if (!splat) {
						splat = sp::CompositeConstructOp::create(b, loc, type, SmallVector<Value>(vector.getNumElements(), cond));
					}
					mask = splat;
				}
				value = sp::SelectOp::create(b, loc, result.getType(), mask, yes, no);
			}
			result.replaceAllUsesWith(value);
		}
	}
	op.erase();
	++stage.selected;
}

// Stay inside a basic block. Sink a computation if the result occupies
// more lanes than the inputs that would have to live longer. Restrict
// rematerialization to cheap operations across a gap, with inputs still live.
void shortenLiveRanges(Block &block, Stage &stage) {
	SmallVector<Operation *> candidates;
	for (auto &op : llvm::reverse(block)) {
		if (invariantCandidate(&op) && op.getNumOperands() && !op.use_empty()) {
			candidates.push_back(&op);
		}
	}
	for (auto *op : candidates) {
		Operation *first = nullptr, *last = nullptr;
		for (auto *user : op->getUsers()) {
			auto *anchor = block.findAncestorOpInBlock(*user);
			if (!anchor) {
				first = nullptr;
				break;
			}
			if (!first || anchor->isBeforeInBlock(first)) {
				first = anchor;
			}
			if (!last || last->isBeforeInBlock(anchor)) {
				last = anchor;
			}
		}
		if (!first) {
			continue;
		}
		auto extraWords = [&](Operation *at) {
			unsigned words = 0;
			llvm::SmallDenseSet<Value, 4> counted;
			for (Value input : op->getOperands()) {
				if (!counted.insert(input).second || input.getDefiningOp<sp::ConstantOp>()) {
					continue;
				}
				if (!llvm::any_of(input.getUsers(), [&](Operation *user) {
						auto *anchor = block.findAncestorOpInBlock(*user);
						return anchor && !anchor->isBeforeInBlock(at);
					})) {
					words += liveWords(input.getType());
				}
			}
			return words;
		};
		if (first != op->getNextNode() && extraWords(first) < liveWords(op->getResult(0).getType())) {
			op->moveBefore(first);
			++stage.scheduled;
		}
		if (first == last || !isa<sp::CompositeExtractOp, sp::FNegateOp, sp::SNegateOp, sp::BitcastOp>(op) ||
				!llvm::hasNItems(op->getUses(), 2) || extraWords(last) != 0) {
			continue;
		}
		Operation *gap = first;
		for (int i = 0; i < 8 && gap != last; ++i) {
			gap = gap->getNextNode();
		}
		if (gap == last) {
			continue;
		}
		for (OpOperand &use : op->getUses()) {
			if (use.getOwner() == last) {
				OpBuilder b(last);
				use.set(b.clone(*op)->getResult(0));
				++stage.rematerialized;
				break;
			}
		}
	}
	// Bring a reduction forward when it releases more components than
	// it produces. Never move before the last other use of a dying input.
	for (auto *op : llvm::reverse(candidates)) {
		Operation *after = nullptr;
		auto require = [&](Operation *anchor) {
			if (!after || after->isBeforeInBlock(anchor)) {
				after = anchor;
			}
		};
		unsigned released = 0;
		llvm::SmallDenseSet<Value, 4> seen;
		for (Value input : op->getOperands()) {
			auto *def = input.getDefiningOp();
			if (!def || def->getBlock() != &block || !seen.insert(input).second) {
				continue;
			}
			require(def);
			if (isa<sp::ConstantOp>(def)) {
				continue;
			}
			Operation *previous = def;
			bool dies = true;
			for (auto *user : input.getUsers()) {
				if (user == op) {
					continue;
				}
				auto *anchor = block.findAncestorOpInBlock(*user);
				if (!anchor || !anchor->isBeforeInBlock(op)) {
					dies = false;
					break;
				}
				if (previous->isBeforeInBlock(anchor)) {
					previous = anchor;
				}
			}
			if (dies) {
				released += liveWords(input.getType());
				require(previous);
			}
		}
		if (after && after->getNextNode() != op && released > liveWords(op->getResult(0).getType())) {
			op->moveAfter(after);
			++stage.scheduled;
		}
	}
}

// Keep 16-bit arithmetic within a block and widen at every boundary. In
// particular, never change the type of a branch argument, phi or interface.
// Isolated arithmetic generally costs more conversions than it saves.
void narrowChains(Block &block, Stage &stage) {
	auto eligible = [&](Operation *op) {
		return op && op->getBlock() == &block && isa<sp::FMulOp, sp::FAddOp, sp::FSubOp>(op) &&
				op->hasAttr("relaxed_precision") && !op->hasAttr("no_contraction");
	};
	SmallVector<Operation *> chain;
	for (auto &op : block) {
		if (eligible(&op) && (llvm::any_of(op.getOperands(), [&](Value v) { return eligible(v.getDefiningOp()); }) ||
									llvm::any_of(op.getUsers(), eligible))) {
			chain.push_back(&op);
		}
	}
	llvm::DenseMap<Value, Value> halves;
	for (auto *op : chain) {
		auto result = op->getResult(0);
		Type full = result.getType();
		auto vec = dyn_cast<VectorType>(full);
		if (!(vec ? vec.getElementType() : full).isF32()) {
			continue;
		}
		OpBuilder b(op);
		Type half = b.getF16Type();
		if (vec) {
			half = VectorType::get(vec.getShape(), half);
		}
		for (OpOperand &arg : op->getOpOperands()) {
			auto &v = halves[arg.get()];
			if (!v) {
				v = sp::FConvertOp::create(b, op->getLoc(), half, arg.get());
			}
			arg.set(v);
		}
		op->removeAttr("relaxed_precision");
		result.setType(half);
		b.setInsertionPointAfter(op);
		auto wide = sp::FConvertOp::create(b, op->getLoc(), full, result);
		result.replaceAllUsesExcept(wide.getResult(), wide);
		halves[wide.getResult()] = result;
		++stage.narrowed;
	}
}

// An explicit fused operation changes rounding. Only contract single-use
// products in fast mode, never across precision or precise boundaries.
void fuseProducts(Block &block, Stage &stage) {
	for (auto &op : llvm::make_early_inc_range(block)) {
		if (!isa<sp::FAddOp>(op) || !op.getAttrs().empty()) {
			continue;
		}
		auto type = op.getResult(0).getType();
		auto vector = dyn_cast<VectorType>(type);
		if (!(vector ? vector.getElementType() : type).isF32()) {
			continue;
		}
		for (unsigned i = 0; i < 2; ++i) {
			auto mul = op.getOperand(i).getDefiningOp<sp::FMulOp>();
			if (!mul || mul->getBlock() != &block || !mul->hasOneUse() || !mul->getAttrs().empty()) {
				continue;
			}
			OpBuilder b(&op);
			auto fma = sp::GLFmaOp::create(b, op.getLoc(), type, mul->getOperand(0), mul->getOperand(1), op.getOperand(1 - i));
			op.getResult(0).replaceAllUsesWith(fma.getResult());
			op.erase();
			mul.erase();
			++stage.fused;
			break;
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
	copyLoopControl(op, next);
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
	copyLoopControl(op, loop);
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
	if (stage.level >= 2) {
		optimizeCalls(stage, module);
	}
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
		if (!stage.moltenvk) {
			module->walk([&](scf::IfOp op) { selectResults(op, stage); });
		}
		module->walk([](LoopLikeOpInterface loop) { hoist(loop); });
		module->walk<WalkOrder::PreOrder>([&](Block *block) {
			shareExpressions(*block);
			if (stage.math == MathMode::Fast) {
				if (stage.has_float16 && !stage.webgpu) {
					narrowChains(*block, stage);
				}
				fuseProducts(*block, stage);
			}
			shortenLiveRanges(*block, stage);
		});
	}
	if (capture) {
		dump(module, stage.ssa_ir);
	}
	auto result = module->walk([&](Operation *op) {
		if (!stage.partial_matrix_store && isa<sp::StoreOp>(op)) {
			Value ptr = op->getOperand(0);
			while (auto chain = ptr.getDefiningOp<sp::AccessChainOp>()) {
				ptr = chain->getOperand(0);
				auto base = cast<sp::PointerType>(ptr.getType());
				if (base.getStorageClass() == sp::StorageClass::Function && isa<sp::MatrixType>(base.getPointeeType())) {
					stage.partial_matrix_store = true;
					break;
				}
			}
		} else if (auto selection = dyn_cast<scf::IfOp>(op)) {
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
