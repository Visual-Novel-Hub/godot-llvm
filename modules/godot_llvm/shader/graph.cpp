#include "serialize.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/Support/raw_ostream.h>
#include <mlir/IR/Builders.h>
#include <mlir/IR/BuiltinOps.h>
#include <mlir/IR/Verifier.h>

#include <algorithm>
#include <map>

namespace shader_ir {
namespace {
using namespace glslang;
using mlir::Operation;
using mlir::Value;

class YieldOp final : public mlir::Op<YieldOp, mlir::OpTrait::OneOperand, mlir::OpTrait::ZeroResults, mlir::OpTrait::IsTerminator> {
public:
	using Op::Op;
	MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(YieldOp)
	static llvm::StringRef getOperationName() { return "shader.yield"; }
	static llvm::ArrayRef<llvm::StringRef> getAttributeNames() { return {}; }
};

class MatrixMulOp final : public mlir::Op<MatrixMulOp, mlir::OpTrait::NOperands<2>::Impl, mlir::OpTrait::OneResult> {
public:
	using Op::Op;
	MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(MatrixMulOp)
	static llvm::StringRef getOperationName() { return "shader.matrix_mul"; }
	static llvm::ArrayRef<llvm::StringRef> getAttributeNames() { return {}; }

	mlir::LogicalResult verify() {
		// GLSL stores matrices as vectors of columns, including rectangular ones.
		auto lhs = mlir::dyn_cast<mlir::VectorType>(getOperand(0).getType());
		auto rhs = mlir::dyn_cast<mlir::VectorType>(getOperand(1).getType());
		auto out = mlir::dyn_cast<mlir::VectorType>(getOperation()->getResult(0).getType());
		if (!lhs || !rhs || !out || lhs.getRank() != 2 || rhs.getRank() != 2 || out.getRank() != 2 ||
				lhs.getDimSize(0) != rhs.getDimSize(1) || lhs.getDimSize(1) != out.getDimSize(1) ||
				rhs.getDimSize(0) != out.getDimSize(0) || lhs.getElementType() != rhs.getElementType() ||
				lhs.getElementType() != out.getElementType()) {
			return emitOpError("incompatible column-major matrix types");
		}
		return mlir::success();
	}
};

class SampleTextureOp final : public mlir::Op<SampleTextureOp, mlir::OpTrait::AtLeastNOperands<2>::Impl, mlir::OpTrait::OneResult> {
public:
	using Op::Op;
	MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(SampleTextureOp)
	static llvm::StringRef getOperationName() { return "shader.sample_texture"; }
	static llvm::ArrayRef<llvm::StringRef> getAttributeNames() { return {}; }
};

class BarrierOp final : public mlir::Op<BarrierOp, mlir::OpTrait::VariadicOperands, mlir::OpTrait::OneResult> {
public:
	using Op::Op;
	MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(BarrierOp)
	static llvm::StringRef getOperationName() { return "shader.barrier"; }
	static llvm::ArrayRef<llvm::StringRef> getAttributeNames() { return {}; }
	mlir::LogicalResult verify() {
		if (getNumOperands() != 0 && getNumOperands() != 4) {
			return emitOpError("expected barrier() or four explicit control barrier operands");
		}
		return mlir::success();
	}
};

// A shader operation represents a GLSL expression or a statement. Its operands
// are values in evaluation order. Conditional and repeating operands live in
// separate regions so a rewrite cannot evaluate either arm speculatively.
class ShaderDialect final : public mlir::Dialect {
public:
	MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ShaderDialect)
	static llvm::StringRef getDialectNamespace() { return "shader"; }
	explicit ShaderDialect(mlir::MLIRContext *context) :
			Dialect(getDialectNamespace(), context, mlir::TypeID::get<ShaderDialect>()) {
		addOperations<YieldOp, MatrixMulOp, SampleTextureOp, BarrierOp>();
		allowUnknownOperations();
		allowUnknownTypes();
	}
};

const char *name(TOperator op) {
	switch (op) {
		case EOpFunction:
			return "shader.function";
		case EOpFunctionCall:
			return "shader.call";
		case EOpSequence:
			return "shader.sequence";
		case EOpParameters:
			return "shader.parameters";
		case EOpLinkerObjects:
			return "shader.interface";
		case EOpAssign:
			return "shader.assign";
		case EOpAdd:
			return "shader.add";
		case EOpSub:
			return "shader.sub";
		case EOpMul:
			return "shader.mul";
		case EOpDiv:
			return "shader.div";
		case EOpMatrixTimesMatrix:
			return "shader.matrix_mul";
		case EOpMatrixTimesVector:
			return "shader.matrix_vector_mul";
		case EOpVectorTimesMatrix:
			return "shader.vector_matrix_mul";
		case EOpMatrixTimesScalar:
			return "shader.matrix_scale";
		case EOpVectorTimesScalar:
			return "shader.vector_scale";
		case EOpConstructTextureSampler:
			return "shader.combine_sampler";
		case EOpTexture:
			return "shader.sample_texture";
		case EOpTextureLod:
			return "shader.sample_texture_lod";
		case EOpTextureFetch:
			return "shader.texel_fetch";
		case EOpTextureGather:
			return "shader.gather";
		case EOpImageLoad:
			return "shader.image_load";
		case EOpImageStore:
			return "shader.image_store";
		case EOpBarrier:
			return "shader.barrier";
		case EOpMemoryBarrierShared:
			return "shader.shared_memory_barrier";
		case EOpMemoryBarrier:
			return "shader.memory_barrier";
		case EOpGroupMemoryBarrier:
			return "shader.group_memory_barrier";
		case EOpIndexDirect:
		case EOpIndexIndirect:
		case EOpIndexDirectStruct:
			return "shader.access";
		default:
			return "shader.builtin";
	}
}

struct Graph {
	Stage &stage;
	mlir::MLIRContext context{ mlir::MLIRContext::Threading::DISABLED };
	mlir::OpBuilder b{ &context };
	mlir::Location loc = b.getUnknownLoc();
	mlir::OwningOpRef<mlir::ModuleOp> module{ mlir::ModuleOp::create(loc) };
	// Linked types, resource decorations and source locations are owned by
	// glslang's stage arena. Keep them out of the process-wide profile key.
	llvm::DenseMap<Operation *, TIntermNode *> source;

	explicit Graph(Stage &s) : stage(s) {
		context.getOrLoadDialect<ShaderDialect>();
		b.setInsertionPointToStart(module->getBody());
		if (stage.source.usingVulkanMemoryModel()) {
			(*module)->setAttr("shader.vulkan_memory_model", b.getUnitAttr());
		}
		(*module)->setAttr("shader.environment", b.getStringAttr(stage.environment));
		(*module)->setAttr("shader.version", b.getI32IntegerAttr(stage.version));
		(*module)->setAttr("shader.stage", b.getStringAttr(StageName(stage.source.getStage())));
	}

	mlir::Type type(TIntermTyped *node) {
		if (!node || node->getBasicType() == EbtVoid) {
			return b.getNoneType();
		}
		auto &t = node->getType();
		mlir::Type scalar;
		switch (t.getBasicType()) {
			case EbtBool:
				scalar = b.getI1Type();
				break;
			case EbtFloat:
				scalar = b.getF32Type();
				break;
			case EbtFloat16:
				scalar = b.getF16Type();
				break;
			case EbtDouble:
				scalar = b.getF64Type();
				break;
			case EbtInt8:
				scalar = b.getIntegerType(8, true);
				break;
			case EbtUint8:
				scalar = b.getIntegerType(8, false);
				break;
			case EbtInt16:
				scalar = b.getIntegerType(16, true);
				break;
			case EbtUint16:
				scalar = b.getIntegerType(16, false);
				break;
			case EbtInt64:
				scalar = b.getIntegerType(64, true);
				break;
			case EbtUint64:
				scalar = b.getIntegerType(64, false);
				break;
			case EbtInt:
				scalar = b.getIntegerType(32, true);
				break;
			case EbtUint:
				scalar = b.getIntegerType(32, false);
				break;
			default:
				break;
		}
		if (!scalar || t.isArray()) {
			const char *kind = t.isArray() ? "array" : t.isStruct() ? "struct"
					: t.getBasicType() == EbtSampler				? "texture"
																	: "resource";
			return mlir::OpaqueType::get(b.getStringAttr("shader"), kind);
		}
		if (t.isMatrix()) {
			return mlir::VectorType::get({ t.getMatrixCols(), t.getMatrixRows() }, scalar);
		}
		return t.isVector() ? mlir::VectorType::get({ t.getVectorSize() }, scalar) : scalar;
	}

	mlir::Attribute literal(const TConstUnion &lane) {
		switch (lane.getType()) {
			case EbtDouble:
				return b.getF64FloatAttr(lane.getDConst());
			case EbtBool:
				return b.getBoolAttr(lane.getBConst());
			case EbtInt:
				return b.getI32IntegerAttr(lane.getIConst());
			case EbtUint:
				return b.getI32IntegerAttr(lane.getUConst());
			case EbtInt8:
				return b.getI8IntegerAttr(lane.getI8Const());
			case EbtUint8:
				return b.getI8IntegerAttr(lane.getU8Const());
			case EbtInt16:
				return b.getI16IntegerAttr(lane.getI16Const());
			case EbtUint16:
				return b.getI16IntegerAttr(lane.getU16Const());
			case EbtInt64:
				return b.getI64IntegerAttr(lane.getI64Const());
			case EbtUint64:
				return b.getI64IntegerAttr(lane.getU64Const());
			default:
				return {};
		}
	}

	Value import_node(TIntermNode *node) {
		auto location = loc;
		if (node && node->getLoc().line > 0) {
			const auto &sourceLoc = node->getLoc();
			location = mlir::FileLineColLoc::get(&context, sourceLoc.getStringNameOrNum(false),
					sourceLoc.line, std::max(0, sourceLoc.column));
		}
		mlir::OperationState state(location, "shader.absent");
		auto set_name = [&](const char *n) { state.name = mlir::OperationName(n, &context); };
		auto operand = [&](TIntermNode *child) { state.addOperands(import_node(child)); };
		auto region = [&](TIntermNode *child) {
			mlir::OpBuilder::InsertionGuard guard(b);
			b.createBlock(state.addRegion());
			auto v = import_node(child);
			mlir::OperationState yield(location, "shader.yield");
			yield.addOperands(v);
			b.create(yield);
		};
		auto *typed = node ? node->getAsTyped() : nullptr;
		state.addTypes(type(typed));
		if (auto *op = node ? node->getAsOperator() : nullptr) {
			set_name(name(op->getOp()));
			state.addAttribute("opcode", b.getI32IntegerAttr(op->getOp()));
			state.addAttribute("precision", b.getI32IntegerAttr(op->getOperationPrecision()));
			if (auto *binary = node->getAsBinaryNode()) {
				operand(binary->getLeft());
				if (op->getOp() == EOpLogicalAnd || op->getOp() == EOpLogicalOr) {
					region(binary->getRight());
				} else {
					operand(binary->getRight());
				}
			} else if (auto *unary = node->getAsUnaryNode()) {
				operand(unary->getOperand());
			} else if (auto *a = node->getAsAggregate()) {
				if (!a->getName().empty()) {
					state.addAttribute("name", b.getStringAttr(a->getName().c_str()));
				}
				for (auto *child : a->getSequence()) {
					if (op->getOp() == EOpFunction) {
						region(child);
					} else {
						operand(child);
					}
				}
			}
		} else if (!node) {
			// A missing loop test, else arm or return value is distinct from void.
		} else if (auto *sym = node->getAsSymbolNode()) {
			set_name(sym->getQualifier().storage == EvqShared ? "shader.shared" : "shader.symbol");
			if (sym->getQualifier().isSpecConstant() && !sym->getQualifier().hasSpecConstantId() && sym->getConstSubtree()) {
				operand(sym->getConstSubtree());
			}
			state.addAttribute("id", b.getI64IntegerAttr(sym->getId()));
			state.addAttribute("name", b.getStringAttr(sym->getName().c_str()));
		} else if (auto *c = node->getAsConstantUnion()) {
			set_name("shader.constant");
			llvm::SmallVector<mlir::Attribute> values;
			auto &data = c->getConstArray();
			for (int i = 0; i < data.size(); ++i) {
				if (auto v = literal(data[i])) {
					values.push_back(v);
				}
			}
			if (values.size() == size_t(data.size())) {
				state.addAttribute("value", b.getArrayAttr(values));
			}
		} else if (auto *sel = node->getAsSelectionNode()) {
			set_name("shader.select");
			operand(sel->getCondition());
			region(sel->getTrueBlock());
			region(sel->getFalseBlock());
		} else if (auto *loop = node->getAsLoopNode()) {
			set_name("shader.loop");
			state.addAttribute("test_first", b.getBoolAttr(loop->testFirst()));
			region(loop->getTest());
			region(loop->getBody());
			region(loop->getTerminal());
		} else if (auto *sw = node->getAsSwitchNode()) {
			set_name("shader.switch");
			operand(sw->getCondition());
			region(sw->getBody());
		} else if (auto *branch = node->getAsBranchNode()) {
			set_name("shader.branch");
			state.addAttribute("flow", b.getI32IntegerAttr(branch->getFlowOp()));
			operand(branch->getExpression());
		} else if (auto *decl = node->getAsVariableDecl()) {
			set_name("shader.declare");
			operand(decl->getDeclSymbol());
			operand(decl->getInitNode());
		} else {
			stage.error = "unsupported linked shader node";
		}
		if (typed && typed->getBasicType() != EbtVoid) {
			state.addAttribute("glsl_type", b.getStringAttr(typed->getCompleteString().c_str()));
		}
		auto *created = b.create(state);
		source[created] = node;
		return created->getResult(0);
	}

	std::string print() {
		std::string result;
		llvm::raw_string_ostream stream(result);
		module->print(stream);
		return result;
	}

	void fold_channel(Operation *op);
	void tile(Operation *loop);
	void optimize(int level);
};

// Only combine an expression if every input is stable within that expression.
// In particular an image load, shared memory read, user call or conditional
// splits the graph, even if the operation itself has no result.
bool pure(TIntermNode *node) {
	auto *t = node ? node->getAsTyped() : nullptr;
	if (!t || t->getBasicType() == EbtVoid || t->getQualifier().isSpecConstant() ||
			t->getQualifier().isVolatile() || t->getQualifier().isCoherent() ||
			t->getQualifier().isNoContraction() || t->getQualifier().nonUniform) {
		return false;
	}
	if (node->getAsSymbolNode()) {
		auto storage = t->getQualifier().storage;
		return storage == EvqTemporary || storage == EvqIn || storage == EvqVaryingIn ||
				storage == EvqUniform || storage == EvqConst || storage == EvqConstReadOnly;
	}
	auto *op = node->getAsOperator();
	if (!op) {
		return node->getAsConstantUnion();
	}
	switch (op->getOp()) {
		case EOpAdd:
		case EOpSub:
		case EOpMul:
		case EOpDiv:
		case EOpNegative:
		case EOpConvNumeric:
		case EOpVectorTimesScalar:
		case EOpMatrixTimesMatrix:
		case EOpMatrixTimesVector:
		case EOpMatrixTimesScalar:
		case EOpVectorTimesMatrix:
		case EOpDot:
		case EOpTexture:
		case EOpTextureLod:
		case EOpTextureFetch:
		case EOpTextureGather:
		case EOpConstructTextureSampler:
			return true;
		default:
			return op->isConstructor() && !t->isStruct() && !t->isArray();
	}
}

// Strip-mine a small, single-entry counted loop into straight-line tiles.
// Never change invocation order or move a memory operation across a barrier.
// The final tile has no remainder and the induction variable keeps its exit value.
void Graph::tile(Operation *op) {
	auto *loop = source.lookup(op)->getAsLoopNode();
	if (!loop->testFirst() || loop->getDontUnroll() || !op->hasOneUse() ||
			loop->getLoopDependency() || loop->getMinIterations() || loop->getMaxIterations() != TIntermLoop::iterationsInfinite ||
			loop->getPeelCount() || loop->getPartialCount() || loop->getIterationMultiple() != 1) {
		return;
	}
	auto *seq = *op->getUsers().begin();
	if (seq->getName().getStringRef() != "shader.sequence" || seq->getNumOperands() != 2 || seq->getOperand(1) != op->getResult(0)) {
		return;
	}
	auto *init = seq->getOperand(0).getDefiningOp();
	if (init->getName().getStringRef() == "shader.sequence" && init->getNumOperands() == 1) {
		init = init->getOperand(0).getDefiningOp();
	}
	if (init->getName().getStringRef() != "shader.assign") {
		return;
	}
	auto *index = source.lookup(init->getOperand(0).getDefiningOp())->getAsSymbolNode();
	auto *start = source.lookup(init->getOperand(1).getDefiningOp())->getAsConstantUnion();
	auto *test = loop->getTest() ? loop->getTest()->getAsBinaryNode() : nullptr;
	auto *step = loop->getTerminal() ? loop->getTerminal()->getAsUnaryNode() : nullptr;
	if (!index || index->getBasicType() != EbtInt || !index->isScalar() || index->getQualifier().storage != EvqTemporary ||
			!start || start->getBasicType() != EbtInt || start->getQualifier().isSpecConstant() || start->getConstArray()[0].getIConst() != 0 ||
			!test || test->getOp() != EOpLessThan || !step || (step->getOp() != EOpPostIncrement && step->getOp() != EOpPreIncrement)) {
		return;
	}
	auto matches = [&](TIntermTyped *t) { return t->getAsSymbolNode() && t->getAsSymbolNode()->getId() == index->getId(); };
	auto *limit = test->getRight()->getAsConstantUnion();
	if (!matches(test->getLeft()) || !matches(step->getOperand()) || !limit ||
			limit->getBasicType() != EbtInt || limit->getQualifier().isSpecConstant()) {
		return;
	}
	int count = limit->getConstArray()[0].getIConst();
	if (count < 0) {
		return;
	}
	auto &body = op->getRegion(1).front();
	if (std::distance(body.begin(), body.end()) > 48 || !loop->getBody()) {
		return;
	}
	for (auto &item : body) {
		if (mlir::isa<YieldOp>(item)) {
			continue;
		}
		auto *node = source.lookup(&item);
		if (!node || item.getNumRegions() || !node->getAsTyped()) {
			return;
		}
		if (node->getAsSymbolNode() && !pure(node)) {
			return;
		}
		auto *expr = node->getAsOperator();
		if (!expr || expr->getOp() == EOpSequence) {
			continue;
		}
		if (expr->getOp() >= EOpAssign && expr->getOp() <= EOpRightShiftAssign) {
			auto *left = node->getAsBinaryNode()->getLeft()->getAsSymbolNode();
			if (!left || left->getQualifier().storage != EvqTemporary || matches(left)) {
				return;
			}
		} else if (!pure(node) && expr->getOp() != EOpIndexDirect && expr->getOp() != EOpSin && expr->getOp() != EOpCos && expr->getOp() != EOpAbs) {
			return;
		}
	}
	if (count >= 4 && count <= 256 && count % 4 == 0) {
		op->setAttr("tile_size", b.getI32IntegerAttr(count <= 8 ? count : 4));
	}
	op->setAttr("trip_count", b.getI32IntegerAttr(count));
}

// A material can override a sampled channel with a constant. Eliminate
// vec4(texture(...).rgb, 1.0).a only if the discarded inputs have no effects.
// No assumptions about the bound image or its contents are needed.
void Graph::fold_channel(Operation *op) {
	auto *access = source.lookup(op)->getAsBinaryNode();
	if (!access || access->getOp() != EOpIndexDirect || !access->getLeft()->isVector()) {
		return;
	}
	auto *ctor = op->getOperand(0).getDefiningOp();
	auto *index = op->getOperand(1).getDefiningOp();
	auto *init = source.lookup(ctor)->getAsAggregate();
	auto *lane = source.lookup(index)->getAsConstantUnion();
	if (!init || !init->isConstructor() || !init->isVector() || !pure(init) || !lane || !pure(lane) ||
			lane->getBasicType() != EbtInt || !ctor->getNumOperands()) {
		return;
	}
	int offset = lane->getConstArray()[0].getIConst();
	Value selected;
	llvm::SmallVector<Operation *> inputs;
	auto collect = [&](auto &self, Operation *item) -> bool {
		auto *node = source.lookup(item);
		auto *expr = node ? node->getAsOperator() : nullptr;
		if (!pure(node) && !(expr && expr->getOp() == EOpVectorSwizzle)) {
			return false;
		}
		inputs.push_back(item);
		if (expr && expr->getOp() == EOpVectorSwizzle) {
			// Swizzle masks consist entirely of literal indices.
			auto *mask = item->getOperand(1).getDefiningOp();
			inputs.push_back(mask);
			for (Value part : mask->getOperands()) {
				inputs.push_back(part.getDefiningOp());
			}
			return self(self, item->getOperand(0).getDefiningOp());
		}
		return llvm::all_of(item->getOperands(), [&](Value v) { return self(self, v.getDefiningOp()); });
	};
	for (Value input : ctor->getOperands()) {
		auto *node = source.lookup(input.getDefiningOp());
		if (!node || !node->getAsTyped() || !collect(collect, input.getDefiningOp())) {
			return;
		}
		if (offset == 0 && node->getAsConstantUnion() && input.getType() == op->getResult(0).getType()) {
			selected = input;
		}
		offset -= node->getAsTyped()->getType().computeNumComponents();
	}
	if (!selected) {
		return;
	}
	op->getResult(0).replaceAllUsesWith(selected);
	op->erase();
	ctor->erase();
	index->erase();
	for (auto *input : inputs) {
		if (input->use_empty()) {
			input->erase();
		}
	}
	++stage.folded;
}

void Graph::optimize(int level) {
	if (level == 0) {
		return;
	}
	if (level >= 2) {
		module->walk([&](Operation *op) {
			if (op->getName().getStringRef() == "shader.access") {
				fold_channel(op);
			}
		});
	}
	llvm::DenseMap<Operation *, bool> stable;
	llvm::SmallVector<Operation *> roots;
	module->walk([&](Operation *op) {
		auto *node = source.lookup(op);
		if (level >= 2 && node && node->getAsLoopNode()) {
			tile(op);
		}
		if (!pure(node)) {
			return;
		}
		auto *expr = node->getAsOperator();
		if (expr && (expr->getOp() == EOpMul || expr->getOp() == EOpVectorTimesScalar || expr->getOp() == EOpMatrixTimesScalar)) {
			auto rhs = op->getOperand(1);
			auto *constant = source.lookup(rhs.getDefiningOp())->getAsConstantUnion();
			if (constant && !constant->getQualifier().isSpecConstant() &&
					constant->getConstArray().size() == 1 && constant->getConstArray()[0].getType() == EbtDouble &&
					constant->getConstArray()[0].getDConst() == 1.0 && op->getOperand(0).getType() == op->getResult(0).getType()) {
				op->getResult(0).replaceAllUsesWith(op->getOperand(0));
				op->erase();
				++stage.folded;
				return;
			}
		}
		if (llvm::all_of(op->getOperands(), [&](Value v) { return stable.lookup(v.getDefiningOp()); })) {
			stable[op] = true;
			roots.push_back(op);
		}
	});
	if (level < 2) {
		return;
	}

	for (Operation *root : roots) {
		if (root->use_empty() || llvm::any_of(root->getUsers(), [&](Operation *user) { return stable.lookup(user); })) {
			continue;
		}
		// Value numbering is local to one unconditional material expression.
		// Number symbols and constants too, without turning lvalues into loads.
		using Key = std::pair<mlir::DictionaryAttr, std::vector<unsigned>>;
		struct Less {
			bool operator()(const Key &a, const Key &b) const {
				return a.first == b.first ? a.second < b.second : std::less<const void *>{}(a.first.getAsOpaquePointer(), b.first.getAsOpaquePointer());
			}
		};
		std::map<Key, std::pair<unsigned, Operation *>, Less> seen;
		auto number = [&](auto &self, Operation *op) -> unsigned {
			auto *node = source.lookup(op);
			if (node->getAsConstantUnion() && !op->hasAttr("value")) {
				return 0;
			}
			Key key{ op->getAttrDictionary(), {} };
			for (Value v : op->getOperands()) {
				auto id = self(self, v.getDefiningOp());
				if (!id) {
					return 0;
				}
				key.second.push_back(id);
			}
			auto [it, fresh] = seen.try_emplace(key, seen.size() + 1, op);
			if (!fresh && node->getAsOperator() && node->getAsTyped()->getBasicType() != EbtSampler) {
				auto *first = it->second.second;
				op->getResult(0).replaceAllUsesWith(first->getResult(0));
				op->erase();
				++stage.shared;
			}
			return it->second.first;
		};
		number(number, root);
	}
}

} // namespace

bool Stage::compile(std::vector<uint32_t> &words,
		const std::function<int(const std::string &)> &plan, bool capture, std::string &after) {
	Graph graph(*this);
	auto root = graph.import_node(source.getTreeRoot());
	if (!error.empty()) {
		return false;
	}
	if (mlir::failed(mlir::verify(*graph.module))) {
		error = "MLIR shader verification";
		return false;
	}
	level = plan(capture ? graph.print() : std::string());
	graph.optimize(level);
	if (mlir::failed(mlir::verify(*graph.module))) {
		error = "optimized MLIR shader verification";
		return false;
	}
	if (capture) {
		after = graph.print();
	}
	if (!serialize(*this, root, graph.source, words, capture)) {
		if (error.empty()) {
			error = "unsupported MLIR to SPIR-V lowering";
		}
		return false;
	}
	if (words.size() < 5 || words[0] != 0x07230203 || words[1] != version) {
		error = "SPIR-V target mismatch";
		return false;
	}
	return true;
}
} // namespace shader_ir
