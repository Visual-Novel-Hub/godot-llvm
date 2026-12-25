#include "serialize.h"

#include "Serializer.h"

#include <llvm/ADT/DenseSet.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Support/SaveAndRestore.h>
#include <mlir/Dialect/SCF/IR/SCF.h>
#include <mlir/Dialect/SPIRV/IR/SPIRVDialect.h>
#include <mlir/Dialect/SPIRV/IR/TargetAndABI.h>
#include <mlir/IR/Diagnostics.h>
#include <mlir/IR/Verifier.h>
#include <mlir/Target/SPIRV/Serialization.h>

#include <cctype>
#include <map>

namespace shader_ir {
namespace {
using namespace glslang;
using mlir::Block;
using mlir::Operation;
using mlir::Type;
using mlir::Value;
using mlir::ValueRange;
using mlir::VectorType;
namespace sp = mlir::spirv;
namespace scf = mlir::scf;
using SC = sp::StorageClass;
using BI = sp::BuiltIn;
using MS = sp::MemorySemantics;
using Cap = sp::Capability;

TOperator opcode(Operation *op) {
	auto a = op->getAttrOfType<mlir::IntegerAttr>("opcode");
	return a ? TOperator(a.getInt()) : EOpNull;
}

Value region(Operation *op, unsigned index) {
	return op->getRegion(index).front().back().getOperand(0);
}

// Region-local branches use spirv.Branch. Structured exits can name an
// enclosing loop or switch even when separated by several selection regions.
class ExitOp final : public mlir::Op<ExitOp, mlir::OpTrait::ZeroOperands, mlir::OpTrait::ZeroResults, mlir::OpTrait::IsTerminator> {
public:
	using Op::Op;
	MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ExitOp)
	static llvm::StringRef getOperationName() { return "spirv.mlir.exit"; }
	static llvm::ArrayRef<llvm::StringRef> getAttributeNames() { return {}; }
};

// These instructions are missing from the generated LLVM 23 grammar.
// Keep their checks in the dialect so malformed modules fail before encoding.
class ImageGatherOp final : public mlir::Op<ImageGatherOp, mlir::OpTrait::NOperands<3>::Impl, mlir::OpTrait::OneResult> {
public:
	using Op::Op;
	MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ImageGatherOp)
	static llvm::StringRef getOperationName() { return "spirv.ImageGather"; }
	static llvm::ArrayRef<llvm::StringRef> getAttributeNames() { return {}; }
	mlir::LogicalResult verify() {
		auto image = mlir::dyn_cast<sp::SampledImageType>(getOperand(0).getType());
		auto result = mlir::dyn_cast<VectorType>((*this)->getResult(0).getType());
		if (!image || !result || result.getNumElements() != 4 || result.getElementType() != mlir::cast<sp::ImageType>(image.getImageType()).getElementType() ||
				!getOperand(2).getType().isInteger(32)) {
			return emitOpError("expected sampled image, 32-bit component and matching four-component result");
		}
		return mlir::success();
	}
};

class ImageTexelPointerOp final : public mlir::Op<ImageTexelPointerOp, mlir::OpTrait::NOperands<3>::Impl, mlir::OpTrait::OneResult> {
public:
	using Op::Op;
	MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ImageTexelPointerOp)
	static llvm::StringRef getOperationName() { return "spirv.ImageTexelPointer"; }
	static llvm::ArrayRef<llvm::StringRef> getAttributeNames() { return {}; }
	mlir::LogicalResult verify() {
		auto ptr = mlir::dyn_cast<sp::PointerType>(getOperand(0).getType());
		auto result = mlir::dyn_cast<sp::PointerType>((*this)->getResult(0).getType());
		if (!ptr || ptr.getStorageClass() != SC::UniformConstant || !result || result.getStorageClass() != SC::Image) {
			return emitOpError("expected UniformConstant image pointer and Image texel pointer");
		}
		auto image = mlir::dyn_cast<sp::ImageType>(ptr.getPointeeType());
		if (!image || image.getImageFormat() == sp::ImageFormat::Unknown || image.getSamplerUseInfo() != sp::ImageSamplerUseInfo::NoSampler ||
				image.getElementType() != result.getPointeeType() || !getOperand(2).getType().isInteger(32)) {
			return emitOpError("expected a formatted storage image with matching texel type and a 32-bit sample");
		}
		return mlir::success();
	}
};

struct Lowering {
	Stage &stage;
	const Metadata &meta;
	mlir::OpBuilder b;
	mlir::Location loc;
	mlir::OwningOpRef<sp::ModuleOp> mod;
	sp::FuncOp fn;
	sp::GlobalVariableOp pointSize;
	llvm::SmallVector<mlir::Attribute> interface;
	llvm::SmallVector<Cap> caps{ Cap::Shader };
	llvm::DenseMap<long long, sp::GlobalVariableOp> globals;
	llvm::DenseMap<long long, Value> locals;
	llvm::DenseMap<Value, Value> values;
	std::map<std::string, Operation *> functions;
	llvm::DenseMap<Operation *, sp::FuncOp> declarations;
	llvm::DenseMap<long long, Value> bindings;
	llvm::DenseSet<long long> addressable;
	llvm::DenseMap<long long, sp::SpecConstantOp> specs;
	llvm::DenseMap<Type, mlir::FlatSymbolRefAttr> arrayLengths;
	sp::SpecConstantCompositeOp workgroupSize;
	llvm::SmallVector<mlir::Attribute> dimensions;
	bool extended = false;
	bool unsupported = false;
	bool helperQuery = false;

	Lowering(Stage &stage, const Metadata &meta, mlir::MLIRContext *context) :
			stage(stage), meta(meta), b(context), loc(b.getUnknownLoc()) {
		context->getOrLoadDialect<scf::SCFDialect>();
		auto *dialect = context->getOrLoadDialect<sp::SPIRVDialect>();
		mlir::RegisteredOperationName::insert<ExitOp>(*dialect);
		mlir::RegisteredOperationName::insert<ImageGatherOp>(*dialect);
		mlir::RegisteredOperationName::insert<ImageTexelPointerOp>(*dialect);
		mod = sp::ModuleOp::create(b, loc, sp::AddressingModel::Logical, sp::MemoryModel::GLSL450);
		b.setInsertionPointToStart(mod->getBody());
	}

	void capability(Cap c) {
		if (!llvm::is_contained(caps, c)) {
			caps.push_back(c);
		}
	}

	void nonUniform(Value value) {
		extended = true;
		capability(Cap::ShaderNonUniform);
		value.getDefiningOp()->setAttr("non_uniform", b.getUnitAttr());
	}

	Value fail(const std::string &reason) {
		if (!unsupported) {
			stage.error = reason;
			if (auto position = mlir::dyn_cast<mlir::FileLineColLoc>(loc)) {
				stage.error += " at " + position.getFilename().str() + ":" + std::to_string(position.getLine()) + ":" + std::to_string(position.getColumn());
			}
		}
		unsupported = true;
		return {};
	}

	TIntermTyped *typed(Value v) const {
		auto *node = meta.lookup(v.getDefiningOp());
		return node ? node->getAsTyped() : nullptr;
	}

	Type scalar(TBasicType t) {
		switch (t) {
			case EbtBool:
				return b.getI1Type();
			case EbtInt:
				return b.getIntegerType(32, true);
			case EbtUint:
				return b.getI32Type();
			case EbtFloat:
				return b.getF32Type();
			case EbtFloat16:
				capability(Cap::Float16);
				return b.getF16Type();
			case EbtInt64:
			case EbtUint64:
				capability(Cap::Int64);
				return t == EbtInt64 ? b.getIntegerType(64, true) : b.getI64Type();
			case EbtDouble:
				capability(Cap::Float64);
				return b.getF64Type();
			case EbtInt8:
			case EbtUint8:
				capability(Cap::Int8);
				return t == EbtInt8 ? b.getIntegerType(8, true) : b.getI8Type();
			case EbtInt16:
			case EbtUint16:
				capability(Cap::Int16);
				return t == EbtInt16 ? b.getIntegerType(16, true) : b.getI16Type();
			default:
				return {};
		}
	}

	Type image(const TType &t) {
		const auto &s = t.getSampler();
		if (s.isPureSampler()) {
			return sp::SamplerType::get(b.getContext());
		}
		if (s.shadow && s.dim != Esd2D && s.dim != EsdCube) {
			return {};
		}
		auto elem = scalar(s.type);
		if (!elem) {
			return {};
		}
		sp::Dim dim;
		if (s.isSubpass()) {
			capability(Cap::InputAttachment);
			dim = sp::Dim::SubpassData;
		} else {
			switch (s.dim) {
				case Esd2D:
					dim = sp::Dim::Dim2D;
					break;
				case Esd3D:
					dim = sp::Dim::Dim3D;
					break;
				case EsdCube:
					dim = sp::Dim::Cube;
					break;
				default:
					return {};
			}
		}
		auto format = sp::ImageFormat::Unknown;
		if (s.isImage() && !s.isSubpass()) {
			std::string name = TQualifier::getLayoutFormatString(t.getQualifier().layoutFormat);
			if (name.empty()) {
				return {};
			}
			name[0] = std::toupper(name[0]);
			if (auto i = name.find("_snorm"); i != std::string::npos) {
				name.replace(i, 6, "Snorm");
			}
			if (name == "Rgb10_a2") {
				name = "Rgb10A2";
			}
			if (name == "Rgb10_a2ui") {
				name = "Rgb10a2ui";
			}
			if (name == "R11f_g11f_b10f") {
				name = "R11fG11fB10f";
			}
			auto found = sp::symbolizeImageFormat(name);
			if (!found) {
				return {};
			}
			format = *found;
			if (format != sp::ImageFormat::Rgba8 && format != sp::ImageFormat::R32ui && format != sp::ImageFormat::R32i &&
					format != sp::ImageFormat::R32f) {
				capability(Cap::StorageImageExtendedFormats);
			}
		}
		if (s.ms && s.isImage() && !s.isSubpass()) {
			capability(Cap::StorageImageMultisample);
		}
		auto img = sp::ImageType::get(elem, dim, s.shadow ? sp::ImageDepthInfo::IsDepth : sp::ImageDepthInfo::NoDepth,
				s.arrayed ? sp::ImageArrayedInfo::Arrayed : sp::ImageArrayedInfo::NonArrayed,
				s.ms ? sp::ImageSamplingInfo::MultiSampled : sp::ImageSamplingInfo::SingleSampled,
				(s.isImage() || s.isSubpass()) ? sp::ImageSamplerUseInfo::NoSampler : sp::ImageSamplerUseInfo::NeedSampler, format);
		if (s.isCombined()) {
			return sp::SampledImageType::get(img);
		}
		return img;
	}

	Type type(const TType &t, TLayoutPacking packing = ElpNone, bool row = false) {
		const auto &q = t.getQualifier();
		if (q.layoutPacking != ElpNone) {
			packing = q.layoutPacking;
		}
		bool storage = packing == ElpStd140 || packing == ElpStd430 || packing == ElpScalar;
		stage.scalar_layout |= packing == ElpScalar;
		if (q.layoutMatrix != ElmNone) {
			row = q.layoutMatrix == ElmRowMajor;
		}
		if (t.isArray()) {
			TType item(t, 0);
			auto elem = type(item, packing, row);
			if (!elem) {
				return {};
			}
			int size = 0, stride = 0;
			if (t.getBasicType() != EbtBlock && storage) {
				TIntermediate::getMemberAlignment(t, size, stride, packing, row);
			}
			if (t.isUnsizedArray()) {
				return sp::RuntimeArrayType::get(elem, stride);
			}
			if (t.getOuterArraySize() <= 0) {
				return {};
			}
			auto array = sp::ArrayType::get(elem, t.getOuterArraySize(), stride);
			mlir::FlatSymbolRefAttr length;
			if (auto *dim = t.getArraySizes()->getDimNode(0)) {
				auto *sym = dim->getAsSymbolNode();
				if (!sym || !spec(sym)) {
					fail("unsupported specialization expression in array length");
					return {};
				}
				length = mlir::FlatSymbolRefAttr::get(specs.lookup(sym->getId()));
				extended = true;
			}
			// ArrayType is uniqued by element, default count and stride. Never
			// silently give a fixed array the length of a specialized one.
			auto [it, fresh] = arrayLengths.try_emplace(array, length);
			if (!fresh && it->second != length) {
				fail("distinct array lengths share an MLIR array type");
				return {};
			}
			return array;
		}
		if (t.isStruct()) {
			using Struct = sp::StructType;
			llvm::SmallVector<Type> members;
			llvm::SmallVector<Struct::OffsetInfo> offsets;
			llvm::SmallVector<Struct::MemberDecorationInfo> decorations;
			int end = 0;
			for (auto &field : *t.getStruct()) {
				auto &m = *field.type;
				auto &mq = m.getQualifier();
				bool rowMajor = mq.layoutMatrix == ElmNone ? row : mq.layoutMatrix == ElmRowMajor;
				auto item = type(m, packing, rowMajor);
				if (!item || mq.builtIn != EbvNone) {
					return {};
				}
				if (storage) {
					int size = 0, stride = 0;
					int align = TIntermediate::getMemberAlignment(m, size, stride, packing, rowMajor);
					if (align <= 0) {
						return {};
					}
					int offset = mq.hasOffset() ? mq.layoutOffset : (end + align - 1) / align * align;
					offsets.push_back(offset);
					end = offset + size;
					if (m.isMatrix()) {
						if (m.isArray()) {
							TType matrix;
							matrix.shallowCopy(m);
							matrix.clearArraySizes();
							TIntermediate::getMemberAlignment(matrix, size, stride, packing, rowMajor);
						}
						decorations.emplace_back(members.size(), sp::Decoration::MatrixStride, b.getI32IntegerAttr(stride));
						decorations.emplace_back(members.size(), rowMajor ? sp::Decoration::RowMajor : sp::Decoration::ColMajor, b.getUnitAttr());
					}
				}
				members.push_back(item);
			}
			if (members.empty()) {
				return {};
			}
			if (t.getBasicType() == EbtBlock && !offsets.empty()) {
				return Struct::get(members, offsets, decorations, { { sp::Decoration::Block, b.getUnitAttr() } });
			}
			return Struct::get(members, offsets, decorations);
		}
		if (t.getBasicType() == EbtSampler) {
			return image(t);
		}
		Type elem;
		if (storage && (t.getBasicType() == EbtInt8 || t.getBasicType() == EbtUint8)) {
			capability(packing == ElpStd140 ? Cap::UniformAndStorageBuffer8BitAccess : Cap::StorageBuffer8BitAccess);
			elem = t.getBasicType() == EbtInt8 ? b.getIntegerType(8, true) : b.getI8Type();
		} else if (storage && (t.getBasicType() == EbtInt16 || t.getBasicType() == EbtUint16 || t.getBasicType() == EbtFloat16)) {
			capability(packing == ElpStd140 ? Cap::StorageUniform16 : Cap::StorageBuffer16BitAccess);
			if (t.getBasicType() == EbtFloat16) {
				elem = b.getF16Type();
			} else {
				elem = t.getBasicType() == EbtInt16 ? b.getIntegerType(16, true) : b.getI16Type();
			}
		} else {
			elem = scalar(t.getBasicType());
		}
		if (!elem) {
			return {};
		}
		if (t.getBasicType() == EbtBool && storage) {
			elem = b.getI32Type();
		}
		if (t.isMatrix()) {
			return sp::MatrixType::get(VectorType::get({ t.getMatrixRows() }, elem), t.getMatrixCols());
		}
		if (t.isVector()) {
			return VectorType::get({ t.getVectorSize() }, elem);
		}
		return elem;
	}

	Value variable(Type t) {
		mlir::OpBuilder::InsertionGuard guard(b);
		b.setInsertionPointToStart(&fn.front());
		return sp::VariableOp::create(b, loc, sp::PointerType::get(t, SC::Function), SC::Function, Value());
	}

	sp::GlobalVariableOp global(TIntermSymbol *sym, bool used) {
		auto &t = sym->getType();
		auto &q = t.getQualifier();
		long long id = sym->getId();
		// The declaration can precede the symbol that carries the initializer.
		// WGSL always clears workgroup memory, and Vulkan 1.1 has no such feature.
		const bool nullInit = q.isNullInit() && !(stage.webgpu && q.storage == EvqShared);
		if (auto found = globals.lookup(id)) {
			if (nullInit) {
				extended = true;
				found->setAttr("null_init", b.getUnitAttr());
			}
			return found;
		}
		SC storage;
		if (q.isPipeInput()) {
			storage = SC::Input;
		} else if (q.isPipeOutput()) {
			storage = SC::Output;
		} else if (q.isPushConstant()) {
			storage = SC::PushConstant;
		} else if (q.storage == EvqShared) {
			storage = SC::Workgroup;
		} else if (q.storage == EvqGlobal) {
			storage = SC::Private;
		} else if (q.storage == EvqBuffer) {
			storage = SC::StorageBuffer;
		} else if (q.storage == EvqUniform) {
			storage = t.getBasicType() == EbtSampler ? SC::UniformConstant : SC::Uniform;
		} else {
			return {};
		}
		std::optional<BI> builtin;
		switch (q.builtIn) {
			case EbvNone:
				break;
			case EbvLocalInvocationIndex:
				builtin = BI::LocalInvocationIndex;
				break;
			case EbvLocalInvocationId:
				builtin = BI::LocalInvocationId;
				break;
			case EbvGlobalInvocationId:
				builtin = BI::GlobalInvocationId;
				break;
			case EbvWorkGroupId:
				builtin = BI::WorkgroupId;
				break;
			case EbvNumWorkGroups:
				builtin = BI::NumWorkgroups;
				break;
			case EbvVertexIndex:
				builtin = BI::VertexIndex;
				break;
			case EbvViewIndex:
				capability(Cap::MultiView);
				builtin = BI::ViewIndex;
				break;
			case EbvInstanceIndex:
				builtin = BI::InstanceIndex;
				break;
			case EbvPosition:
				builtin = BI::Position;
				break;
			case EbvSubgroupInvocation2:
			case EbvSubGroupInvocation:
				capability(Cap::GroupNonUniform);
				builtin = BI::SubgroupLocalInvocationId;
				break;
			case EbvSubgroupSize2:
			case EbvSubGroupSize:
				capability(Cap::GroupNonUniform);
				builtin = BI::SubgroupSize;
				break;
			case EbvFragDepth:
				builtin = BI::FragDepth;
				break;
			case EbvHelperInvocation:
				builtin = BI::HelperInvocation;
				break;
			case EbvFace:
				builtin = BI::FrontFacing;
				break;
			case EbvFragCoord:
				builtin = BI::FragCoord;
				break;
			default:
				return {};
		}
		bool perVertex = t.isStruct() && storage == SC::Output && !t.getStruct()->empty() && (*t.getStruct())[0].type->getQualifier().builtIn == EbvPosition;
		if (perVertex) {
			builtin = BI::Position;
		}
		if (!used && builtin) {
			return {};
		}
		if (q.isSpecConstant() || q.nonUniform || q.hasComponent() || q.hasIndex() || q.centroid || q.sample) {
			return {};
		}
		auto elem = perVertex ? type(*(*t.getStruct())[0].type) : type(t);
		if (!elem) {
			return {};
		}
		auto ptr = sp::PointerType::get(elem, storage);
		std::string name = sym->getName().c_str();
		if (perVertex) {
			name = "gl_Position";
		}
		if (name.empty()) {
			name = "var" + std::to_string(id);
		}
		mlir::OpBuilder::InsertionGuard guard(b);
		b.setInsertionPointToStart(mod->getBody());
		sp::GlobalVariableOp var;
		if (builtin) {
			var = sp::GlobalVariableOp::create(b, loc, ptr, name, *builtin);
		} else if (q.hasBinding()) {
			var = sp::GlobalVariableOp::create(b, loc, ptr, name, q.hasSet() ? q.layoutSet : 0, q.layoutBinding);
		} else {
			var = sp::GlobalVariableOp::create(b, loc, ptr, name);
		}
		if (nullInit) {
			extended = true;
			var->setAttr("null_init", b.getUnitAttr());
		}
		if (q.hasAttachment()) {
			extended = true;
			var->setAttr("input_attachment_index", b.getI32IntegerAttr(q.layoutAttachment));
		}
		if (q.hasLocation()) {
			var.setLocation(q.layoutLocation);
		}
		if (q.flat) {
			var->setAttr("flat", b.getUnitAttr());
		}
		if (q.nopersp) {
			var->setAttr("no_perspective", b.getUnitAttr());
		}
		// The depth and color passes compare positions from separate shaders.
		// WGSL has this attribute for the position only.
		if (perVertex ? (*t.getStruct())[0].type->getQualifier().invariant : q.invariant && !stage.webgpu) {
			var->setAttr("invariant", b.getUnitAttr());
		}
		if (q.isCoherent() || q.isVolatile()) {
			var->setAttr("coherent", b.getUnitAttr());
		}
		if (q.isVolatile() || builtin == BI::HelperInvocation) {
			extended = true;
			var->setAttr("volatile", b.getUnitAttr());
		}
		if (q.isRestrict()) {
			var->setAttr("restrict", b.getUnitAttr());
		}
		if (q.isReadOnly() && storage != SC::Input) {
			var->setAttr("non_writable", b.getUnitAttr());
		}
		if (q.isWriteOnly()) {
			var->setAttr("non_readable", b.getUnitAttr());
		}
		globals[id] = var;
		// SPIR-V 1.4 lists every global the entry point uses.
		if (stage.version >= EShTargetSpv_1_4 || storage == SC::Input || storage == SC::Output) {
			interface.push_back(mlir::FlatSymbolRefAttr::get(var));
		}
		return var;
	}

	// Keep values in SSA until an address escapes, an indexed write occurs,
	// or a write needs a merge across regions. Promote eligible slots via
	// memref once their complete use lists and SCF regions are available.
	void analyzeLocals(Operation *function);
	TIntermSymbol *direct(Value v) const {
		auto *node = typed(v);
		auto *sym = node ? node->getAsSymbolNode() : nullptr;
		if (!sym || addressable.contains(sym->getId())) {
			return nullptr;
		}
		auto &q = sym->getQualifier();
		if (q.storage != EvqTemporary && q.storage != EvqIn && q.storage != EvqConstReadOnly) {
			return nullptr;
		}
		if (q.precision == EpqMedium || q.precision == EpqLow || q.nonUniform || q.isNullInit() || sym->isArray() || sym->isStruct()) {
			return nullptr;
		}
		return sym;
	}
	bool emitStore(Value ptr, Value value, llvm::ArrayRef<int32_t> mask = {});

	Value address(Value v) {
		auto *op = v.getDefiningOp();
		auto *t = typed(v);
		if (!t) {
			return {};
		}
		if (auto *sym = t->getAsSymbolNode()) {
			if (direct(v) || bindings.count(sym->getId())) {
				return {};
			}
			if (auto ptr = locals.lookup(sym->getId())) {
				return ptr;
			}
			if (sym->getQualifier().storage == EvqTemporary || sym->getQualifier().storage == EvqConstReadOnly) {
				auto elem = type(sym->getType());
				if (!elem) {
					return {};
				}
				auto slot = variable(elem);
				auto precision = sym->getQualifier().precision;
				if (precision == EpqLow || precision == EpqMedium) {
					slot.getDefiningOp()->setAttr("relaxed_precision", b.getUnitAttr());
				}
				if (sym->getQualifier().isNullInit()) {
					extended = true;
					slot.getDefiningOp()->setAttr("null_init", b.getUnitAttr());
				}
				return locals[sym->getId()] = slot;
			}
			auto var = global(sym, true);
			if (!var) {
				return {};
			}
			return sp::AddressOfOp::create(b, loc, var);
		}
		auto code = opcode(op);
		if (code != EOpIndexDirect && code != EOpIndexIndirect && code != EOpIndexDirectStruct) {
			return {};
		}
		Value base = address(op->getOperand(0));
		if (!base) {
			return {};
		}
		if (code == EOpIndexDirectStruct && typed(op->getOperand(0))->getQualifier().isPipeOutput()) {
			if (t->getQualifier().builtIn == EbvPointSize) {
				if (!pointSize) {
					mlir::OpBuilder::InsertionGuard guard(b);
					b.setInsertionPointToStart(mod->getBody());
					pointSize = sp::GlobalVariableOp::create(b, loc, sp::PointerType::get(b.getF32Type(), SC::Output), "gl_PointSize", BI::PointSize);
					interface.push_back(mlir::FlatSymbolRefAttr::get(pointSize));
				}
				return sp::AddressOfOp::create(b, loc, pointSize);
			}
			return t->getQualifier().builtIn == EbvPosition ? base : Value();
		}
		Value index = read(op->getOperand(1));
		if (!index) {
			return {};
		}
		Value ptr = sp::AccessChainOp::create(b, loc, base, ValueRange{ index });
		auto pt = mlir::cast<sp::PointerType>(ptr.getType());
		if (typed(op->getOperand(1))->getQualifier().nonUniform || (base.getDefiningOp<sp::AccessChainOp>() && base.getDefiningOp()->hasAttr("non_uniform"))) {
			nonUniform(ptr);
			if (pt.getStorageClass() == SC::UniformConstant) {
				auto &sampler = t->getType().getSampler();
				capability(sampler.isSubpass() ? Cap::InputAttachmentArrayNonUniformIndexing :
						sampler.isImage() ? Cap::StorageImageArrayNonUniformIndexing : Cap::SampledImageArrayNonUniformIndexing);
			} else if (t->getBasicType() == EbtBlock) {
				capability(pt.getStorageClass() == SC::Uniform ? Cap::UniformBufferArrayNonUniformIndexing : Cap::StorageBufferArrayNonUniformIndexing);
			}
		}
		if (mlir::isa<sp::StructType>(pt.getPointeeType()) && (pt.getStorageClass() == SC::Uniform || pt.getStorageClass() == SC::StorageBuffer || pt.getStorageClass() == SC::PushConstant)) {
			extended = true;
		}
		return ptr;
	}

	// Scope and semantics operands in GL_KHR_memory_scope_semantics are
	// constant integers. GLSL keeps the storage mask separate from ordering.
	bool literal(Value v, uint32_t &out) const {
		auto *node = typed(v);
		auto *c = node ? node->getAsConstantUnion() : nullptr;
		if (!c || c->getQualifier().isSpecConstant() || c->getConstArray().size() != 1 || c->getBasicType() != EbtInt) {
			return false;
		}
		out = c->getConstArray()[0].getIConst();
		return true;
	}

	bool scopeOperand(Value v, sp::Scope &scope) const {
		uint32_t n;
		if (!literal(v, n) || n < unsigned(sp::Scope::Device) || n > unsigned(sp::Scope::Invocation)) {
			return false;
		}
		// The GLSL450 upgrade maps implicit Device to QueueFamily. An
		// explicit Device scope must never be narrowed by that pass.
		if (stage.source.usingVulkanMemoryModel() && n == unsigned(sp::Scope::Device)) {
			return false;
		}
		scope = sp::Scope(n);
		return true;
	}

	bool memoryOperands(Value storage, Value ordering, MS &result) const {
		uint32_t mask, semantics;
		constexpr auto allowed = MS::UniformMemory | MS::WorkgroupMemory | MS::ImageMemory;
		if (!literal(storage, mask) || !literal(ordering, semantics) || (mask & ~unsigned(allowed)) ||
				(semantics & ~unsigned(MS::Acquire | MS::Release | MS::AcquireRelease))) {
			return false;
		}
		result = MS(mask | semantics);
		return true;
	}

	Value number(Type t, int n) {
		if (auto vec = mlir::dyn_cast<VectorType>(t)) {
			auto attr = b.getIntegerAttr(vec.getElementType(), n);
			return sp::ConstantOp::create(b, loc, vec, mlir::DenseElementsAttr::get(vec, llvm::ArrayRef<mlir::Attribute>{ attr }));
		}
		return sp::ConstantOp::create(b, loc, t, b.getIntegerAttr(t, n));
	}
	Value extension(llvm::StringRef name, Type t, ValueRange inputs) {
		extended = true;
		mlir::OperationState state(loc, name);
		state.addOperands(inputs);
		state.addTypes(t);
		return b.create(state)->getResult(0);
	}
	bool spec(TIntermSymbol *sym);
	bool declare(Operation *op);
	bool function(Operation *op);
	Value call(Operation *op, bool *called = nullptr);
	bool exitRegion(llvm::StringRef kind) {
		extended = true;
		mlir::OperationState state(loc, ExitOp::getOperationName());
		state.addAttribute("kind", b.getStringAttr(kind));
		b.create(state);
		return true;
	}
	bool terminated() {
		auto *block = b.getInsertionBlock();
		return !block->empty() && block->back().hasTrait<mlir::OpTrait::IsTerminator>();
	}
	Value constant(Type type, llvm::ArrayRef<mlir::Attribute> &lanes);
	Value convertLayout(Type dest, Value value);
	Value subgroup(TOperator code, Type result, ValueRange a);
	Value read(Value v);
	Value eval(Value v);
	Value binary(TOperator code, Type result, Value x, Value y);
	Block *breakTarget = nullptr;
	Block *continueTarget = nullptr;
	// A region with a nonlocal exit needs an explicit branch target. Keep the
	// original SPIR-V path for these regions and for selection control hints.
	bool structured(Operation *op) {
		auto result = op->walk([&](Operation *nested) {
			auto *node = meta.lookup(nested);
			return node && (node->getAsBranchNode() || node->getAsSwitchNode()) ?
					mlir::WalkResult::interrupt() : mlir::WalkResult::advance();
		});
		return !result.wasInterrupted();
	}
	bool switchStatement(Operation *op);
	void loopControl(const TIntermLoop &source, Operation *loop);
	bool statement(Value v);
	bool run(Value root, std::vector<uint32_t> &words, bool capture);
};

bool Lowering::spec(TIntermSymbol *sym) {
	if (specs.count(sym->getId())) {
		return true;
	}
	auto &q = sym->getQualifier();
	auto &data = sym->getConstArray();
	if (!q.hasSpecConstantId() || data.size() != 1) {
		return false;
	}
	auto ty = type(sym->getType());
	if (!ty) {
		return false;
	}
	mlir::TypedAttr attr;
	switch (sym->getBasicType()) {
		case EbtUint:
			attr = b.getIntegerAttr(ty, data[0].getUConst());
			break;
		case EbtInt:
			attr = b.getIntegerAttr(ty, data[0].getIConst());
			break;
		case EbtFloat:
			attr = b.getFloatAttr(ty, data[0].getDConst());
			break;
		case EbtBool:
			attr = b.getBoolAttr(data[0].getBConst());
			break;
		default:
			return false;
	}
	mlir::OpBuilder::InsertionGuard guard(b);
	b.setInsertionPointToStart(mod->getBody());
	auto var = sp::SpecConstantOp::create(b, loc, sym->getName().c_str(), attr);
	var->setAttr("spec_id", b.getI32IntegerAttr(q.layoutSpecConstantId));
	specs[sym->getId()] = var;
	return true;
}

bool Lowering::declare(Operation *op) {
	auto name = op->getAttrOfType<mlir::StringAttr>("name").getValue().str();
	functions[name] = op;
	llvm::SmallVector<Type> inputs, outputs;
	for (auto param : region(op, 0).getDefiningOp()->getOperands()) {
		auto *arg = typed(param);
		if (!arg || !arg->getAsSymbolNode()) {
			return false;
		}
		auto t = type(arg->getType());
		if (!t) {
			return false;
		}
		auto storage = arg->getQualifier().storage;
		if (storage == EvqOut || storage == EvqInOut) {
			t = sp::PointerType::get(t, SC::Function);
		}
		inputs.push_back(t);
	}
	auto *ret = typed(op->getResult(0));
	if (ret->getBasicType() != EbtVoid) {
		auto t = type(ret->getType());
		if (!t) {
			return false;
		}
		outputs.push_back(t);
	}
	auto symbol = name == "main(" ? "main" : "fn" + std::to_string(functions.size()) + "_" + name.substr(0, name.find('('));
	declarations[op] = sp::FuncOp::create(b, loc, symbol, b.getFunctionType(inputs, outputs));
	return true;
}

void Lowering::analyzeLocals(Operation *function) {
	addressable.clear();
	auto requireAddress = [&](Value v) {
		while (auto *node = typed(v)) {
			if (auto *sym = node->getAsSymbolNode()) {
				addressable.insert(sym->getId());
				break;
			}
			auto *op = v.getDefiningOp();
			auto code = opcode(op);
			if (code != EOpIndexDirect && code != EOpIndexIndirect && code != EOpIndexDirectStruct && code != EOpVectorSwizzle) {
				break;
			}
			v = op->getOperand(0);
		}
	};
	function->walk([&](Operation *op) {
		auto code = opcode(op);
		if (code >= EOpAssign && code <= EOpRightShiftAssign) {
			auto lhs = op->getOperand(0);
			if (opcode(lhs.getDefiningOp()) == EOpVectorSwizzle) {
				lhs = lhs.getDefiningOp()->getOperand(0);
			}
			if (op->getParentOp() != function || !direct(lhs)) {
				requireAddress(lhs);
			}
		} else if (code == EOpPostIncrement || code == EOpPreIncrement || code == EOpPostDecrement || code == EOpPreDecrement) {
			requireAddress(op->getOperand(0));
		} else if (code == EOpModf || code == EOpFrexp) {
			requireAddress(op->getOperand(1));
		} else if (code == EOpAddCarry || code == EOpSubBorrow || code == EOpIMulExtended || code == EOpUMulExtended) {
			for (auto output : op->getOperands().drop_front(2)) {
				requireAddress(output);
			}
		} else if (code == EOpFunctionCall) {
			auto found = functions.find(op->getAttrOfType<mlir::StringAttr>("name").getValue().str());
			if (found != functions.end()) {
				auto params = region(found->second, 0).getDefiningOp()->getOperands();
				for (auto [input, param] : llvm::zip(op->getOperands(), params)) {
					auto storage = typed(param)->getQualifier().storage;
					if (storage == EvqOut || storage == EvqInOut) {
						requireAddress(input);
					}
				}
			}
		}
	});
}

bool Lowering::emitStore(Value ptr, Value value, llvm::ArrayRef<int32_t> mask) {
	if (mask.empty()) {
		auto stored = convertLayout(mlir::cast<sp::PointerType>(ptr.getType()).getPointeeType(), value);
		if (!stored) {
			fail("store mismatch");
			return false;
		}
		sp::StoreOp::create(b, loc, ptr, stored);
		return true;
	}
	// The RHS is evaluated once. Do not write untouched lanes of shared or
	// buffer storage, even if a read/modify/write would be cheaper.
	auto vec = mlir::dyn_cast<VectorType>(value.getType());
	if (!vec || unsigned(vec.getNumElements()) != mask.size()) {
		return false;
	}
	for (int i = 0; i < int(mask.size()); ++i) {
		Value elem = sp::CompositeExtractOp::create(b, loc, value, llvm::ArrayRef<int32_t>{ i });
		Value lane = sp::AccessChainOp::create(b, loc, ptr, ValueRange{ number(b.getI32Type(), mask[i]) });
		if (!emitStore(lane, elem)) {
			return false;
		}
	}
	return true;
}

bool Lowering::function(Operation *op) {
	fn = declarations.lookup(op);
	locals.clear();
	bindings.clear();
	analyzeLocals(op);
	values.clear();
	auto *block = b.createBlock(&fn.getBody());
	b.setInsertionPointToEnd(block);
	for (Value param : region(op, 0).getDefiningOp()->getOperands()) {
		auto *sym = typed(param)->getAsSymbolNode();
		auto t = fn.getFunctionType().getInput(block->getNumArguments());
		Value arg = block->addArgument(t, loc);
		if (mlir::isa<sp::PointerType>(t)) {
			locals[sym->getId()] = arg;
		} else if (sym->getBasicType() == EbtSampler || direct(param)) {
			bindings[sym->getId()] = arg;
		} else {
			auto ptr = variable(t);
			sp::StoreOp::create(b, loc, ptr, arg);
			locals[sym->getId()] = ptr;
		}
	}
	if (op->getNumRegions() == 2 && (!statement(region(op, 1)) || unsupported)) {
		return false;
	}
	if (!terminated()) {
		if (fn.getFunctionType().getNumResults()) {
			Value undef = sp::UndefOp::create(b, loc, fn.getFunctionType().getResult(0));
			sp::ReturnValueOp::create(b, loc, undef);
		} else {
			sp::ReturnOp::create(b, loc);
		}
	}
	return true;
}

Value Lowering::call(Operation *op, bool *called) {
	auto found = functions.find(op->getAttrOfType<mlir::StringAttr>("name").getValue().str());
	if (found == functions.end()) {
		return {};
	}
	auto callee = declarations.lookup(found->second);
	auto params = region(found->second, 0).getDefiningOp()->getOperands();
	if (params.size() != op->getNumOperands()) {
		return {};
	}
	llvm::SmallVector<Value> args;
	struct Output {
		Value ptr, tmp;
		llvm::SmallVector<int32_t> mask;
	};
	llvm::SmallVector<Output> outputs;
	for (unsigned i = 0; i < params.size(); ++i) {
		auto storage = typed(params[i])->getQualifier().storage;
		auto input = op->getOperand(i);
		if (storage == EvqInOut || storage == EvqOut) {
			auto *op = input.getDefiningOp();
			bool swizzle = opcode(op) == EOpVectorSwizzle;
			auto ptr = address(swizzle ? op->getOperand(0) : input);
			if (!ptr) {
				return fail("out pointer " + callee.getSymName().str());
			}
			auto ty = mlir::cast<sp::PointerType>(callee.getFunctionType().getInput(i)).getPointeeType();
			auto tmp = variable(ty);
			llvm::SmallVector<int32_t> mask;
			if (swizzle) {
				for (auto idx : op->getOperand(1).getDefiningOp()->getOperands()) {
					auto *c = typed(idx)->getAsConstantUnion();
					if (!c) {
						return {};
					}
					mask.push_back(c->getConstArray()[0].getIConst());
				}
			} else if (ty != mlir::cast<sp::PointerType>(ptr.getType()).getPointeeType()) {
				return {};
			}
			if (storage == EvqInOut) {
				Value orig = sp::LoadOp::create(b, loc, ptr);
				if (swizzle) {
					orig = sp::VectorShuffleOp::create(b, loc, ty, orig, orig, b.getI32ArrayAttr(mask));
				}
				sp::StoreOp::create(b, loc, tmp, orig);
			}
			outputs.push_back({ ptr, tmp, mask });
			args.push_back(tmp);
		} else {
			auto value = read(input);
			if (!value) {
				return {};
			}
			auto converted = convertLayout(callee.getFunctionType().getInput(i), value);
			if (!converted) {
				return fail("argument " + std::to_string(i) + " of " + callee.getSymName().str());
			}
			args.push_back(converted);
		}
		if (args.back().getType() != callee.getFunctionType().getInput(i)) {
			return {};
		}
	}
	auto rets = callee.getFunctionType().getResults();
	auto c = sp::FunctionCallOp::create(b, loc, rets.empty() ? Type() : rets[0], mlir::FlatSymbolRefAttr::get(callee), args);
	for (auto &[ptr, tmp, mask] : outputs) {
		Value value = sp::LoadOp::create(b, loc, tmp);
		if (!emitStore(ptr, value, mask)) {
			return {};
		}
	}
	if (called) {
		*called = true;
	}
	if (rets.empty()) {
		return {};
	}
	return c->getResult(0);
}

Type component(Type t) {
	if (auto vec = mlir::dyn_cast<VectorType>(t)) {
		return vec.getElementType();
	}
	if (auto mat = mlir::dyn_cast<sp::MatrixType>(t)) {
		return mat.getElementType();
	}
	return t;
}

Value Lowering::binary(TOperator code, Type result, Value x, Value y) {
	auto lhs = x.getType(), rhs = y.getType();
	auto base = component(lhs);
	bool fp = mlir::isa<mlir::FloatType>(base), sign = base.isSignedInteger();
	if ((code == EOpVectorTimesScalar || code == EOpMatrixTimesScalar) && mlir::isa<mlir::FloatType>(lhs)) {
		return binary(code, result, y, x);
	}
	if (code == EOpMatrixTimesMatrix) {
		return sp::MatrixTimesMatrixOp::create(b, loc, result, x, y);
	}
	if (code == EOpMatrixTimesVector) {
		return sp::MatrixTimesVectorOp::create(b, loc, result, x, y);
	}
	if (code == EOpVectorTimesMatrix) {
		return sp::VectorTimesMatrixOp::create(b, loc, result, x, y);
	}
	if (code == EOpMatrixTimesScalar) {
		return sp::MatrixTimesScalarOp::create(b, loc, result, x, y);
	}
	if (code == EOpVectorTimesScalar && fp) {
		return sp::VectorTimesScalarOp::create(b, loc, result, x, y);
	}
	if (auto mat = mlir::dyn_cast<sp::MatrixType>(result)) {
		if (lhs != rhs || lhs != result) {
			return {};
		}
		llvm::SmallVector<Value> cols;
		for (int i = 0; i < int(mat.getNumColumns()); ++i) {
			auto a = sp::CompositeExtractOp::create(b, loc, x, llvm::ArrayRef<int32_t>{ i });
			auto c = sp::CompositeExtractOp::create(b, loc, y, llvm::ArrayRef<int32_t>{ i });
			auto col = binary(code, mat.getColumnType(), a, c);
			if (!col) {
				return {};
			}
			cols.push_back(col);
		}
		return sp::CompositeConstructOp::create(b, loc, result, cols);
	}
	auto splat = [&](Value v, VectorType vec) -> Value {
		llvm::SmallVector<Value> vs(vec.getNumElements(), v);
		return sp::CompositeConstructOp::create(b, loc, vec, vs);
	};
	if ((code == EOpLeftShift || code == EOpRightShift) && mlir::isa<VectorType>(lhs) && rhs.isIntOrIndex()) {
		y = splat(y, VectorType::get(mlir::cast<VectorType>(lhs).getShape(), rhs));
	} else if (lhs != rhs) {
		if (auto v = mlir::dyn_cast<VectorType>(lhs); v && v.getElementType() == rhs) {
			y = splat(y, v);
		} else if (auto v = mlir::dyn_cast<VectorType>(rhs); v && v.getElementType() == lhs) {
			x = splat(x, v);
		} else if (code != EOpLeftShift && code != EOpRightShift) {
			return {};
		}
	}
	// For simple operations without attributes the opcode and SSA operands
	// are the entire SPIR-V operation. Keep signedness on the scalar type.
	llvm::StringRef op;
	switch (code) {
		case EOpAdd:
			op = fp ? "FAdd" : "IAdd";
			break;
		case EOpSub:
			op = fp ? "FSub" : "ISub";
			break;
		case EOpVectorTimesScalar:
		case EOpMul:
			op = fp ? "FMul" : "IMul";
			break;
		case EOpDiv:
			op = fp ? "FDiv" : sign ? "SDiv"
									: "UDiv";
			break;
		case EOpMod:
			op = fp ? "FMod" : sign ? "SMod"
									: "UMod";
			break;
		case EOpLeftShift:
			op = "ShiftLeftLogical";
			break;
		case EOpRightShift:
			op = sign ? "ShiftRightArithmetic" : "ShiftRightLogical";
			break;
		case EOpAnd:
			op = "BitwiseAnd";
			break;
		case EOpInclusiveOr:
			op = "BitwiseOr";
			break;
		case EOpExclusiveOr:
			op = "BitwiseXor";
			break;
		case EOpLessThan:
			op = fp ? "FOrdLessThan" : sign ? "SLessThan"
											: "ULessThan";
			break;
		case EOpGreaterThan:
			op = fp ? "FOrdGreaterThan" : sign ? "SGreaterThan"
											   : "UGreaterThan";
			break;
		case EOpLessThanEqual:
			op = fp ? "FOrdLessThanEqual" : sign ? "SLessThanEqual"
												 : "ULessThanEqual";
			break;
		case EOpGreaterThanEqual:
			op = fp ? "FOrdGreaterThanEqual" : sign ? "SGreaterThanEqual"
													: "UGreaterThanEqual";
			break;
		case EOpEqual:
		case EOpVectorEqual:
			op = fp ? "FOrdEqual" : base.isInteger(1) ? "LogicalEqual"
													  : "IEqual";
			break;
		case EOpNotEqual:
		case EOpVectorNotEqual:
			op = fp ? "FUnordNotEqual" : base.isInteger(1) ? "LogicalNotEqual"
														   : "INotEqual";
			break;
		case EOpDot:
			if (!fp) {
				return {};
			}
			op = "Dot";
			break;
		default:
			return {};
	}
	if ((code == EOpEqual || code == EOpNotEqual) && mlir::isa<VectorType>(lhs) && result.isInteger(1)) {
		auto vec = VectorType::get(mlir::cast<VectorType>(lhs).getShape(), result);
		auto cmp = binary(code == EOpEqual ? EOpVectorEqual : EOpVectorNotEqual, vec, x, y);
		if (!cmp) {
			return {};
		}
		if (code == EOpEqual) {
			return sp::AllOp::create(b, loc, result, cmp);
		}
		return sp::AnyOp::create(b, loc, result, cmp);
	}
	mlir::OperationState state(loc, ("spirv." + op).str());
	if (!state.name.isRegistered()) {
		return {};
	}
	state.addOperands({ x, y });
	state.addTypes(result);
	return b.create(state)->getResult(0);
}

Value Lowering::read(Value v) {
	if (unsupported) {
		return {};
	}
	if (auto r = values.lookup(v)) {
		return r;
	}
	llvm::SaveAndRestore location(loc, v.getLoc());
	Value r = eval(v);
	if (!r) {
		auto *op = v.getDefiningOp();
		std::string why = op->getName().getStringRef().str() + " " + std::to_string(opcode(op));
		if (op->getNumOperands()) {
			why += " arg " + std::to_string(opcode(op->getOperand(0).getDefiningOp()));
		}
		return fail(why);
	}
	if (auto *def = r.getDefiningOp()) {
		auto &q = typed(v)->getQualifier();
		if ((q.isNoContraction() || stage.math == MathMode::Strict) && mlir::isa<sp::FAddOp, sp::FSubOp, sp::FMulOp, sp::FDivOp, sp::FRemOp,
					sp::FModOp, sp::DotOp, sp::MatrixTimesMatrixOp, sp::MatrixTimesVectorOp, sp::VectorTimesMatrixOp,
					sp::MatrixTimesScalarOp, sp::VectorTimesScalarOp>(def)) {
			def->setAttr("no_contraction", b.getUnitAttr());
		}
		if ((q.precision == EpqMedium || q.precision == EpqLow) &&
				(mlir::isa<sp::LoadOp>(def) || (stage.math == MathMode::Fast && !q.isNoContraction() &&
						mlir::isa<sp::FMulOp, sp::FAddOp, sp::FSubOp>(def)))) {
			def->setAttr("relaxed_precision", b.getUnitAttr());
		}
	}
	if (!v.hasOneUse()) {
		values[v] = r;
	}
	return r;
}

// GLSL stores arrays, matrices and structs as a flat sequence of literals.
Value Lowering::constant(Type dest, llvm::ArrayRef<mlir::Attribute> &lanes) {
	auto lane = [&](Type elem) -> mlir::Attribute {
		if (lanes.empty()) {
			return {};
		}
		auto attr = lanes.front();
		lanes = lanes.drop_front();
		if (auto f = mlir::dyn_cast<mlir::FloatAttr>(attr)) {
			return b.getFloatAttr(elem, f.getValueAsDouble());
		}
		if (auto i = mlir::dyn_cast<mlir::IntegerAttr>(attr)) {
			return b.getIntegerAttr(elem, i.getValue().zextOrTrunc(elem.getIntOrFloatBitWidth()));
		}
		return {};
	};
	if (dest.isIntOrFloat()) {
		auto value = lane(dest);
		if (!value) {
			return {};
		}
		return sp::ConstantOp::create(b, loc, dest, value);
	}
	if (auto vec = mlir::dyn_cast<VectorType>(dest)) {
		llvm::SmallVector<mlir::Attribute> items;
		for (int i = 0; i < vec.getNumElements(); ++i) {
			auto attr = lane(vec.getElementType());
			if (!attr) {
				return {};
			}
			items.push_back(attr);
		}
		return sp::ConstantOp::create(b, loc, vec, mlir::DenseElementsAttr::get(vec, items));
	}
	auto aggregate = mlir::dyn_cast<sp::CompositeType>(dest);
	if (!aggregate || mlir::isa<sp::RuntimeArrayType>(dest)) {
		return {};
	}
	llvm::SmallVector<Value> parts;
	for (unsigned i = 0; i < aggregate.getNumElements(); ++i) {
		auto part = constant(aggregate.getElementType(i), lanes);
		if (!part) {
			return {};
		}
		parts.push_back(part);
	}
	return sp::CompositeConstructOp::create(b, loc, dest, parts);
}

// Interface blocks have explicit offsets and array strides, function arguments
// have logical types. Convert each member, including 32-bit buffer booleans.
Value Lowering::convertLayout(Type dest, Value value) {
	auto src = value.getType();
	if (src == dest) {
		return value;
	}
	auto from = mlir::dyn_cast<VectorType>(src);
	auto to = mlir::dyn_cast<VectorType>(dest);
	if (bool(from) != bool(to) || (from && from.getShape() != to.getShape())) {
		return {};
	}
	if (component(src).isInteger(32) && component(dest).isInteger(1)) {
		return sp::INotEqualOp::create(b, loc, dest, value, number(src, 0));
	}
	if (component(src).isInteger(1) && component(dest).isInteger(32)) {
		return sp::SelectOp::create(b, loc, dest, value, number(dest, 1), number(dest, 0));
	}
	if (!mlir::isa<sp::StructType, sp::ArrayType>(src) || !mlir::isa<sp::StructType, sp::ArrayType>(dest)) {
		return {};
	}
	auto a = mlir::cast<sp::CompositeType>(src), d = mlir::cast<sp::CompositeType>(dest);
	if (arrayLengths.lookup(src) || arrayLengths.lookup(dest) || a.getNumElements() != d.getNumElements() || d.getNumElements() > 256) {
		return {};
	}
	llvm::SmallVector<Value> members;
	for (int i = 0; i < int(d.getNumElements()); ++i) {
		Value field = sp::CompositeExtractOp::create(b, loc, value, llvm::ArrayRef<int32_t>{ i });
		auto member = convertLayout(d.getElementType(i), field);
		if (!member) {
			return {};
		}
		members.push_back(member);
	}
	return sp::CompositeConstructOp::create(b, loc, dest, members);
}

Value Lowering::subgroup(TOperator code, Type result, ValueRange a) {
	auto scope = sp::Scope::Subgroup;
	auto scopeId = [&]() { return number(b.getI32Type(), int(scope)); };
	using Group = sp::GroupOperation;
	using Direction = sp::QuadSwapDirection;
	capability(Cap::GroupNonUniform);
	switch (code) {
		case EOpSubgroupOr:
			capability(Cap::GroupNonUniformArithmetic);
			return sp::GroupNonUniformBitwiseOrOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
		case EOpSubgroupAnd:
			capability(Cap::GroupNonUniformArithmetic);
			return sp::GroupNonUniformBitwiseAndOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
		case EOpSubgroupElect:
			return sp::GroupNonUniformElectOp::create(b, loc, result, scope);
		case EOpSubgroupAll:
			capability(Cap::GroupNonUniformVote);
			return sp::GroupNonUniformAllOp::create(b, loc, result, scope, a[0]);
		case EOpSubgroupAny:
			capability(Cap::GroupNonUniformVote);
			return sp::GroupNonUniformAnyOp::create(b, loc, result, scope, a[0]);
		case EOpSubgroupAllEqual:
			capability(Cap::GroupNonUniformVote);
			return sp::GroupNonUniformAllEqualOp::create(b, loc, result, scope, a[0]);
		case EOpSubgroupBallot:
			capability(Cap::GroupNonUniformBallot);
			return sp::GroupNonUniformBallotOp::create(b, loc, result, scope, a[0]);
		case EOpSubgroupBroadcastFirst:
			capability(Cap::GroupNonUniformBallot);
			return sp::GroupNonUniformBroadcastFirstOp::create(b, loc, result, scope, a[0]);
		case EOpSubgroupBroadcast:
			capability(Cap::GroupNonUniformBallot);
			return sp::GroupNonUniformBroadcastOp::create(b, loc, result, scope, a[0], a[1]);
		case EOpSubgroupBallotFindLSB:
			capability(Cap::GroupNonUniformBallot);
			return sp::GroupNonUniformBallotFindLSBOp::create(b, loc, result, scope, a[0]);
		case EOpSubgroupBallotFindMSB:
			capability(Cap::GroupNonUniformBallot);
			return sp::GroupNonUniformBallotFindMSBOp::create(b, loc, result, scope, a[0]);
		case EOpSubgroupShuffle:
			capability(Cap::GroupNonUniformShuffle);
			return sp::GroupNonUniformShuffleOp::create(b, loc, result, scope, a[0], a[1]);
		case EOpSubgroupShuffleXor:
			capability(Cap::GroupNonUniformShuffle);
			return sp::GroupNonUniformShuffleXorOp::create(b, loc, result, scope, a[0], a[1]);
		case EOpSubgroupShuffleUp:
			capability(Cap::GroupNonUniformShuffleRelative);
			return sp::GroupNonUniformShuffleUpOp::create(b, loc, result, scope, a[0], a[1]);
		case EOpSubgroupShuffleDown:
			capability(Cap::GroupNonUniformShuffleRelative);
			return sp::GroupNonUniformShuffleDownOp::create(b, loc, result, scope, a[0], a[1]);
		case EOpSubgroupInverseBallot:
			capability(Cap::GroupNonUniformBallot);
			return extension("spirv.GroupNonUniformInverseBallot", result, { scopeId(), a[0] });
		case EOpSubgroupBallotBitExtract:
			capability(Cap::GroupNonUniformBallot);
			return extension("spirv.GroupNonUniformBallotBitExtract", result, { scopeId(), a[0], a[1] });
		case EOpSubgroupQuadBroadcast:
			capability(Cap::GroupNonUniformQuad);
			return extension("spirv.GroupNonUniformQuadBroadcast", result, { scopeId(), a[0], a[1] });
		case EOpSubgroupQuadSwapHorizontal:
			capability(Cap::GroupNonUniformQuad);
			return sp::GroupNonUniformQuadSwapOp::create(b, loc, result, scope, a[0], Direction::Horizontal);
		case EOpSubgroupQuadSwapVertical:
			capability(Cap::GroupNonUniformQuad);
			return sp::GroupNonUniformQuadSwapOp::create(b, loc, result, scope, a[0], Direction::Vertical);
		case EOpSubgroupQuadSwapDiagonal:
			capability(Cap::GroupNonUniformQuad);
			return sp::GroupNonUniformQuadSwapOp::create(b, loc, result, scope, a[0], Direction::Diagonal);
		case EOpSubgroupBallotBitCount:
			capability(Cap::GroupNonUniformBallot);
			return sp::GroupNonUniformBallotBitCountOp::create(b, loc, result, scope, Group::Reduce, a[0]);
		case EOpSubgroupAdd:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFAddOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
			}
			return sp::GroupNonUniformIAddOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
		case EOpSubgroupMul:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMulOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
			}
			return sp::GroupNonUniformIMulOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
		case EOpSubgroupMin:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMinOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
			}
			if (component(result).isSignedInteger()) {
				return sp::GroupNonUniformSMinOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
			}
			return sp::GroupNonUniformUMinOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
		case EOpSubgroupMax:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMaxOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
			}
			if (component(result).isSignedInteger()) {
				return sp::GroupNonUniformSMaxOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
			}
			return sp::GroupNonUniformUMaxOp::create(b, loc, result, scope, Group::Reduce, a[0], Value());
		case EOpSubgroupBallotInclusiveBitCount:
			capability(Cap::GroupNonUniformBallot);
			return sp::GroupNonUniformBallotBitCountOp::create(b, loc, result, scope, Group::InclusiveScan, a[0]);
		case EOpSubgroupInclusiveAdd:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFAddOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
			}
			return sp::GroupNonUniformIAddOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
		case EOpSubgroupInclusiveMul:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMulOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
			}
			return sp::GroupNonUniformIMulOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
		case EOpSubgroupInclusiveMin:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMinOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
			}
			if (component(result).isSignedInteger()) {
				return sp::GroupNonUniformSMinOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
			}
			return sp::GroupNonUniformUMinOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
		case EOpSubgroupInclusiveMax:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMaxOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
			}
			if (component(result).isSignedInteger()) {
				return sp::GroupNonUniformSMaxOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
			}
			return sp::GroupNonUniformUMaxOp::create(b, loc, result, scope, Group::InclusiveScan, a[0], Value());
		case EOpSubgroupBallotExclusiveBitCount:
			capability(Cap::GroupNonUniformBallot);
			return sp::GroupNonUniformBallotBitCountOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0]);
		case EOpSubgroupExclusiveAdd:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFAddOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
			}
			return sp::GroupNonUniformIAddOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
		case EOpSubgroupExclusiveMul:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMulOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
			}
			return sp::GroupNonUniformIMulOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
		case EOpSubgroupExclusiveMin:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMinOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
			}
			if (component(result).isSignedInteger()) {
				return sp::GroupNonUniformSMinOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
			}
			return sp::GroupNonUniformUMinOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
		case EOpSubgroupExclusiveMax:
			capability(Cap::GroupNonUniformArithmetic);
			if (mlir::isa<mlir::FloatType>(component(result))) {
				return sp::GroupNonUniformFMaxOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
			}
			if (component(result).isSignedInteger()) {
				return sp::GroupNonUniformSMaxOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
			}
			return sp::GroupNonUniformUMaxOp::create(b, loc, result, scope, Group::ExclusiveScan, a[0], Value());
		default:
			return {};
	}
}

Value Lowering::eval(Value v) {
	auto *op = v.getDefiningOp();
	auto *t = typed(v);
	if (!t) {
		return {};
	}
	auto code = opcode(op);
	auto arg = [&](unsigned i) { return op->getOperand(i); };
	auto result = type(t->getType());
	if (!result && t->getBasicType() != EbtVoid) {
		return {};
	}
	if (auto *sym = t->getAsSymbolNode()) {
		if (auto binding = bindings.lookup(sym->getId())) {
			return binding;
		}
		if (direct(v)) {
			return sp::UndefOp::create(b, loc, result);
		}
		if (sym->getQualifier().builtIn == EbvWorkGroupSize && workgroupSize) {
			return sp::ReferenceOfOp::create(b, loc, result, mlir::FlatSymbolRefAttr::get(workgroupSize));
		}
		if (sym->getQualifier().isSpecConstant()) {
			if (op->getNumOperands()) {
				return read(arg(0));
			}
			if (!spec(sym)) {
				return fail("specialization " + std::string(sym->getName().c_str()));
			}
			return sp::ReferenceOfOp::create(b, loc, result, mlir::FlatSymbolRefAttr::get(specs.lookup(sym->getId())));
		}
	}
	if (code == EOpFunctionCall) {
		return call(op);
	}
	if (t->getAsConstantUnion()) {
		auto data = op->getAttrOfType<mlir::ArrayAttr>("value");
		if (!data || !result) {
			return {};
		}
		auto lanes = data.getValue();
		auto value = constant(result, lanes);
		return lanes.empty() ? value : Value();
	}
	if (t->getAsSymbolNode() || code == EOpIndexDirectStruct || code == EOpIndexDirect || code == EOpIndexIndirect) {
		if (auto ptr = address(v)) {
			Value val = sp::LoadOp::create(b, loc, ptr);
			if (t->getQualifier().nonUniform || (ptr.getDefiningOp() && ptr.getDefiningOp()->hasAttr("non_uniform"))) {
				nonUniform(val);
			}
			if (t->getBasicType() == EbtBool && !t->isArray()) {
				auto vec = mlir::dyn_cast<VectorType>(val.getType());
				Type logical = b.getI1Type();
				if (vec) {
					logical = VectorType::get(vec.getShape(), logical);
				}
				return convertLayout(logical, val);
			}
			return val;
		}
		if (code == EOpIndexIndirect) {
			auto val = read(arg(0));
			auto index = read(arg(1));
			if (!val || !index) {
				return {};
			}
			if (mlir::isa<VectorType>(val.getType())) {
				return sp::VectorExtractDynamicOp::create(b, loc, result, val, index);
			}
			auto ptr = variable(val.getType());
			sp::StoreOp::create(b, loc, ptr, val);
			Value item = sp::AccessChainOp::create(b, loc, ptr, ValueRange{ index });
			return sp::LoadOp::create(b, loc, item);
		}
		if (t->getAsSymbolNode()) {
			return fail("symbol " + std::string(t->getAsSymbolNode()->getName().c_str()));
		}
		if (code != EOpIndexDirect && code != EOpIndexDirectStruct) {
			return {};
		}
		auto *c = typed(arg(1))->getAsConstantUnion();
		Value val = read(arg(0));
		if (!c || !val || !mlir::isa<VectorType, sp::MatrixType, sp::StructType, sp::ArrayType>(val.getType())) {
			return {};
		}
		int index = c->getConstArray()[0].getIConst();
		return sp::CompositeExtractOp::create(b, loc, val, llvm::ArrayRef<int32_t>{ index });
	}
	if (code == EOpVectorSwizzle) {
		Value val = read(arg(0));
		if (!val) {
			return {};
		}
		llvm::SmallVector<int32_t> mask;
		for (Value index : arg(1).getDefiningOp()->getOperands()) {
			auto *c = typed(index)->getAsConstantUnion();
			if (!c) {
				return {};
			}
			mask.push_back(c->getConstArray()[0].getIConst());
		}
		return sp::VectorShuffleOp::create(b, loc, result, val, val, b.getI32ArrayAttr(mask));
	}
	if (code >= EOpAssign && code <= EOpRightShiftAssign) {
		auto *left = arg(0).getDefiningOp();
		bool swizzle = opcode(left) == EOpVectorSwizzle;
		auto base = swizzle ? left->getOperand(0) : arg(0);
		auto *local = direct(base);
		auto ptr = local ? Value() : address(base);
		if (!local && !ptr) {
			auto *sym = typed(arg(0))->getAsSymbolNode();
			return fail(sym ? "assign " + std::string(sym->getName().c_str()) : "assign lhs");
		}
		auto value = read(arg(1));
		if (!value) {
			return {};
		}
		llvm::SmallVector<int32_t> mask;
		if (swizzle) {
			for (auto idx : left->getOperand(1).getDefiningOp()->getOperands()) {
				auto *c = typed(idx)->getAsConstantUnion();
				if (!c) {
					return {};
				}
				mask.push_back(c->getConstArray()[0].getIConst());
			}
		}
		if (code != EOpAssign) {
			TOperator arithmetic;
			switch (code) {
				case EOpAddAssign:
					arithmetic = EOpAdd;
					break;
				case EOpSubAssign:
					arithmetic = EOpSub;
					break;
				case EOpMulAssign:
					arithmetic = EOpMul;
					break;
				case EOpModAssign:
					arithmetic = EOpMod;
					break;
				case EOpExclusiveOrAssign:
					arithmetic = EOpExclusiveOr;
					break;
				case EOpMatrixTimesScalarAssign:
					arithmetic = EOpMatrixTimesScalar;
					break;
				case EOpDivAssign:
					arithmetic = EOpDiv;
					break;
				case EOpVectorTimesScalarAssign:
					arithmetic = EOpVectorTimesScalar;
					break;
				case EOpMatrixTimesMatrixAssign:
					arithmetic = EOpMatrixTimesMatrix;
					break;
				case EOpVectorTimesMatrixAssign:
					arithmetic = EOpVectorTimesMatrix;
					break;
				case EOpAndAssign:
					arithmetic = EOpAnd;
					break;
				case EOpInclusiveOrAssign:
					arithmetic = EOpInclusiveOr;
					break;
				case EOpLeftShiftAssign:
					arithmetic = EOpLeftShift;
					break;
				case EOpRightShiftAssign:
					arithmetic = EOpRightShift;
					break;
				default:
					return {};
			}
			Value old = local ? read(base) : sp::LoadOp::create(b, loc, ptr).getResult();
			if (!old) {
				return {};
			}
			if (swizzle) {
				old = sp::VectorShuffleOp::create(b, loc, result, old, old, b.getI32ArrayAttr(mask));
			}
			value = binary(arithmetic, result, old, value);
		}
		if (!value) {
			return {};
		}
		if (!local) {
			return emitStore(ptr, value, mask) ? value : Value();
		}
		auto dest = type(local->getType());
		Value next;
		if (swizzle) {
			auto old = read(base);
			if (!old || !mlir::isa<VectorType>(dest)) {
				return {};
			}
			int32_t width = mlir::cast<VectorType>(dest).getNumElements();
			llvm::SmallVector<int32_t> lanes;
			for (int32_t i = 0; i < width; ++i) {
				lanes.push_back(i);
			}
			for (int i = 0; i < int(mask.size()); ++i) {
				lanes[mask[i]] = width + i;
			}
			next = sp::VectorShuffleOp::create(b, loc, dest, old, value, b.getI32ArrayAttr(lanes));
		} else {
			next = convertLayout(dest, value);
		}
		if (!next) {
			return fail("SSA assignment type mismatch");
		}
		bindings[local->getId()] = next;
		return value;
	}
	if (code == EOpPostIncrement || code == EOpPreIncrement || code == EOpPostDecrement || code == EOpPreDecrement) {
		Value ptr = address(arg(0));
		if (!ptr || !result.isIntOrFloat()) {
			return {};
		}
		Value old = sp::LoadOp::create(b, loc, ptr);
		Value unit;
		if (mlir::isa<mlir::FloatType>(result)) {
			unit = sp::ConstantOp::create(b, loc, result, b.getFloatAttr(result, 1));
		} else {
			unit = number(result, 1);
		}
		auto next = binary(code == EOpPostIncrement || code == EOpPreIncrement ? EOpAdd : EOpSub, result, old, unit);
		if (!next) {
			return {};
		}
		sp::StoreOp::create(b, loc, ptr, next);
		return code == EOpPostIncrement || code == EOpPostDecrement ? old : next;
	}
	bool imageAtomic = code >= EOpImageAtomicAdd && code <= EOpImageAtomicStore;
	if (imageAtomic || (code >= EOpAtomicAdd && code <= EOpAtomicStore)) {
		Value ptr = address(arg(0));
		bool store = code == EOpAtomicStore || code == EOpImageAtomicStore;
		bool load = code == EOpAtomicLoad || code == EOpImageAtomicLoad;
		bool compare = code == EOpAtomicCompSwap || code == EOpImageAtomicCompSwap;
		if (store) {
			result = imageAtomic ? scalar(typed(arg(0))->getType().getSampler().type) : type(typed(arg(0))->getType());
		}
		if (!ptr || !result || (!result.isInteger(32) && !result.isInteger(64))) {
			return {};
		}
		if (result.isInteger(64)) {
			capability(Cap::Int64Atomics);
		}
		unsigned pos = 1;
		if (imageAtomic) {
			Value coord = read(arg(pos++));
			bool multisampled = typed(arg(0))->getType().getSampler().ms;
			Value sample = multisampled ? read(arg(pos++)) : number(b.getI32Type(), 0);
			if (!coord || !sample) {
				return {};
			}
			ptr = extension(ImageTexelPointerOp::getOperationName(), sp::PointerType::get(result, SC::Image), { ptr, coord, sample });
		}
		auto scope = mlir::cast<sp::PointerType>(ptr.getType()).getStorageClass() == SC::Workgroup ? sp::Scope::Workgroup : sp::Scope::Device;
		unsigned firstScope = pos + (load ? 0 : compare ? 2 : 1);
		MS semantics = MS::None, unequal = MS::None;
		if (op->getNumOperands() != firstScope) {
			if (op->getNumOperands() != firstScope + (compare ? 5 : 3) || !scopeOperand(arg(firstScope), scope) ||
					!memoryOperands(arg(firstScope + 1), arg(firstScope + 2), semantics) ||
					(compare && !memoryOperands(arg(firstScope + 3), arg(firstScope + 4), unequal))) {
				return fail("unsupported atomic scope or memory semantics");
			}
		}
		if (load) {
			return sp::AtomicLoadOp::create(b, loc, result, ptr, scope, semantics);
		}
		auto val = read(arg(pos++));
		if (!val) {
			return {};
		}
		if (store) {
			sp::AtomicStoreOp::create(b, loc, ptr, scope, semantics, val);
			return val;
		}
		switch (code) {
			case EOpImageAtomicAdd:
			case EOpAtomicAdd:
				return sp::AtomicIAddOp::create(b, loc, result, ptr, scope, semantics, val);
			case EOpImageAtomicOr:
			case EOpAtomicOr:
				return sp::AtomicOrOp::create(b, loc, result, ptr, scope, semantics, val);
			case EOpImageAtomicXor:
			case EOpAtomicXor:
				return sp::AtomicXorOp::create(b, loc, result, ptr, scope, semantics, val);
			case EOpImageAtomicAnd:
			case EOpAtomicAnd:
				return sp::AtomicAndOp::create(b, loc, result, ptr, scope, semantics, val);
			case EOpImageAtomicMin:
			case EOpAtomicMin:
				if (result.isSignedInteger()) {
					return sp::AtomicSMinOp::create(b, loc, result, ptr, scope, semantics, val);
				}
				return sp::AtomicUMinOp::create(b, loc, result, ptr, scope, semantics, val);
			case EOpImageAtomicMax:
			case EOpAtomicMax:
				if (result.isSignedInteger()) {
					return sp::AtomicSMaxOp::create(b, loc, result, ptr, scope, semantics, val);
				}
				return sp::AtomicUMaxOp::create(b, loc, result, ptr, scope, semantics, val);
			case EOpImageAtomicExchange:
			case EOpAtomicExchange:
				return sp::AtomicExchangeOp::create(b, loc, result, ptr, scope, semantics, val);
			case EOpImageAtomicCompSwap:
			case EOpAtomicCompSwap: {
				auto desired = read(arg(pos));
				if (!desired) {
					return {};
				}
				return sp::AtomicCompareExchangeOp::create(b, loc, result, ptr, scope, semantics, unequal, desired, val);
			}
			default:
				return {};
		}
	}
	bool logical = code == EOpLogicalAnd || code == EOpLogicalOr;
	if (logical || t->getAsSelectionNode()) {
		auto cond = read(arg(0));
		if (!cond || !result) {
			return {};
		}
		// Loading a local boolean has no observable effects. All other
		// right-hand sides remain inside their short-circuit branch.
		if (logical) {
			auto *rhs = typed(region(op, 0));
			if (!stage.moltenvk && rhs && rhs->getAsSymbolNode() && rhs->getQualifier().storage == EvqTemporary) {
				auto r = read(region(op, 0));
				if (!r) {
					return {};
				}
				if (code == EOpLogicalAnd) {
					return sp::LogicalAndOp::create(b, loc, result, cond, r);
				}
				return sp::LogicalOrOp::create(b, loc, result, cond, r);
			}
		}
		auto selection = scf::IfOp::create(b, loc, mlir::TypeRange{ result }, cond, true);
		mlir::OpBuilder::InsertionGuard guard(b);
		for (int i = 0; i < 2; ++i) {
			b.setInsertionPointToEnd(&selection->getRegion(i).front());
			Value value = logical ? ((i == 0) == (code == EOpLogicalAnd) ? read(region(op, 0)) : cond) : read(region(op, i));
			if (!value || value.getType() != result) {
				return {};
			}
			scf::YieldOp::create(b, loc, ValueRange{ value });
		}
		return selection.getResult(0);
	}
	if (op->getNumRegions() || code == EOpNull) {
		return {};
	}
	if (code == EOpIsHelperInvocation && stage.version >= EShTargetSpv_1_6) {
		// SPIR-V 1.6 made demotion core, but not this query.
		capability(Cap::DemoteToHelperInvocation);
		helperQuery = true;
		return extension("spirv.IsHelperInvocation", result, {});
	}
	if (code == EOpModf || code == EOpFrexp) {
		auto x = read(arg(0)), ptr = address(arg(1));
		if (!x || !ptr) {
			return {};
		}
		auto out = mlir::cast<sp::PointerType>(ptr.getType()).getPointeeType();
		auto pairType = sp::StructType::get({ result, out });
		Value pair = extension(code == EOpModf ? "spirv.GL.ModfStruct" : "spirv.GL.FrexpStruct", pairType, { x });
		Value second = sp::CompositeExtractOp::create(b, loc, pair, llvm::ArrayRef<int32_t>{ 1 });
		sp::StoreOp::create(b, loc, ptr, second);
		return sp::CompositeExtractOp::create(b, loc, pair, llvm::ArrayRef<int32_t>{ 0 });
	}
	if (code == EOpAddCarry || code == EOpSubBorrow || code == EOpIMulExtended || code == EOpUMulExtended) {
		auto x = read(arg(0)), y = read(arg(1)), hi = address(arg(2));
		if (!x || !y || !hi) {
			return {};
		}
		Value pair;
		if (code == EOpAddCarry) {
			pair = sp::IAddCarryOp::create(b, loc, x, y);
		}
		if (code == EOpSubBorrow) {
			pair = sp::ISubBorrowOp::create(b, loc, x, y);
		}
		if (code == EOpIMulExtended) {
			pair = sp::SMulExtendedOp::create(b, loc, x, y);
		}
		if (code == EOpUMulExtended) {
			pair = sp::UMulExtendedOp::create(b, loc, x, y);
		}
		Value low = sp::CompositeExtractOp::create(b, loc, pair, llvm::ArrayRef<int32_t>{ 0 });
		Value high = sp::CompositeExtractOp::create(b, loc, pair, llvm::ArrayRef<int32_t>{ 1 });
		sp::StoreOp::create(b, loc, hi, high);
		if (op->getNumOperands() == 4) {
			auto out = address(arg(3));
			if (!out) {
				return {};
			}
			sp::StoreOp::create(b, loc, out, low);
		}
		return low;
	}
	llvm::SmallVector<Value> a;
	for (auto input : op->getOperands()) {
		auto val = read(input);
		if (!val) {
			return {};
		}
		a.push_back(val);
	}
	if (code >= EOpSubgroupElect && code <= EOpSubgroupQuadSwapDiagonal) {
		return subgroup(code, result, a);
	}
	if (a.empty()) {
		return {};
	}
	Value x = a[0];
	if (code == EOpCopyObject) {
		auto copy = extension("spirv.CopyObject", result, { x });
		if (t->getQualifier().nonUniform) {
			nonUniform(copy);
		}
		return copy;
	}
	if (code == EOpConvNumeric) {
		if (auto mat = mlir::dyn_cast<sp::MatrixType>(result)) {
			if (!mlir::isa<sp::MatrixType>(x.getType())) {
				return {};
			}
			llvm::SmallVector<Value> cols;
			for (int i = 0; i < int(mat.getNumColumns()); ++i) {
				Value col = sp::CompositeExtractOp::create(b, loc, x, llvm::ArrayRef<int32_t>{ i });
				cols.push_back(sp::FConvertOp::create(b, loc, mat.getColumnType(), col));
			}
			return sp::CompositeConstructOp::create(b, loc, result, cols);
		}
		auto from = component(x.getType()), to = component(result);
		if (from == to) {
			return x;
		}
		if (to.isInteger(1)) {
			Value zero = sp::ConstantOp::create(b, loc, x.getType(), b.getZeroAttr(x.getType()));
			if (mlir::isa<mlir::FloatType>(from)) {
				return sp::FUnordNotEqualOp::create(b, loc, result, x, zero);
			}
			return sp::INotEqualOp::create(b, loc, result, x, zero);
		}
		if (from.isInteger(1)) {
			Value zero = sp::ConstantOp::create(b, loc, to, b.getZeroAttr(to));
			auto one = mlir::isa<mlir::FloatType>(to) ? mlir::Attribute(b.getFloatAttr(to, 1)) : mlir::Attribute(b.getIntegerAttr(to, 1));
			Value unit = sp::ConstantOp::create(b, loc, to, one);
			if (auto vec = mlir::dyn_cast<VectorType>(result)) {
				unit = sp::CompositeConstructOp::create(b, loc, result, llvm::SmallVector<Value>(vec.getNumElements(), unit));
				zero = sp::ConstantOp::create(b, loc, result, b.getZeroAttr(result));
			}
			return sp::SelectOp::create(b, loc, result, x, unit, zero);
		}
		if (mlir::isa<mlir::FloatType>(from)) {
			if (mlir::isa<mlir::FloatType>(to)) {
				return sp::FConvertOp::create(b, loc, result, x);
			}
			if (to.isSignedInteger()) {
				return sp::ConvertFToSOp::create(b, loc, result, x);
			}
			return sp::ConvertFToUOp::create(b, loc, result, x);
		}
		if (mlir::isa<mlir::FloatType>(to)) {
			if (from.isSignedInteger()) {
				return sp::ConvertSToFOp::create(b, loc, result, x);
			}
			return sp::ConvertUToFOp::create(b, loc, result, x);
		}
		if (from.getIntOrFloatBitWidth() != to.getIntOrFloatBitWidth()) {
			if (from.isSignedInteger()) {
				return sp::SConvertOp::create(b, loc, result, x);
			}
			Type dest = b.getIntegerType(to.getIntOrFloatBitWidth());
			if (auto vec = mlir::dyn_cast<VectorType>(result)) {
				dest = VectorType::get(vec.getShape(), dest);
			}
			Value converted = sp::UConvertOp::create(b, loc, dest, x);
			if (dest == result) {
				return converted;
			}
			return sp::BitcastOp::create(b, loc, result, converted);
		}
		return sp::BitcastOp::create(b, loc, result, x);
	}
	if ((code == EOpDot && component(x.getType()).isIntOrIndex()) || code == EOpDotAccSatEXT || code == EOpDotPackedEXT || code == EOpDotPackedAccSatEXT) {
		if (stage.version < EShTargetSpv_1_6) {
			return {};
		}
		capability(Cap::DotProduct);
		sp::PackedVectorFormatAttr format;
		if (code == EOpDotPackedEXT || code == EOpDotPackedAccSatEXT) {
			capability(Cap::DotProductInput4x8BitPacked);
			format = sp::PackedVectorFormatAttr::get(b.getContext(), sp::PackedVectorFormat::PackedVectorFormat4x8Bit);
		} else {
			auto vec = mlir::cast<VectorType>(x.getType());
			capability(vec.getNumElements() == 4 && vec.getElementType().isInteger(8) ? Cap::DotProductInput4x8Bit : Cap::DotProductInputAll);
		}
		Value y = a[1];
		bool sx = component(x.getType()).isSignedInteger(), sy = component(y.getType()).isSignedInteger();
		if (!sx && sy) {
			std::swap(x, y);
		}
		// LLVM 23 requires a result as wide as the complete input vector.
		// GLSL integer dots accumulate in a 32-bit component.
		if (!format && mlir::cast<VectorType>(x.getType()).getNumElements() * component(x.getType()).getIntOrFloatBitWidth() > 32) {
			if (a.size() == 3) {
				return extension(sx != sy ? "spirv.SUDotAccSatEXT" : sx ? "spirv.SDotAccSatEXT"
																		: "spirv.UDotAccSatEXT",
						result, { x, y, a[2] });
			}
			return extension(sx != sy ? "spirv.SUDotEXT" : sx ? "spirv.SDotEXT"
															  : "spirv.UDotEXT",
					result, { x, y });
		}
		if (a.size() == 3) {
			if (sx != sy) {
				return extension(format ? "spirv.SUDotPackedAccSatEXT" : "spirv.SUDotAccSatEXT", result, { x, y, a[2] });
			}
			if (sx) {
				return sp::SDotAccSatOp::create(b, loc, result, x, y, a[2], format);
			}
			return sp::UDotAccSatOp::create(b, loc, result, x, y, a[2], format);
		}
		if (sx != sy) {
			return extension(format ? "spirv.SUDotPackedEXT" : "spirv.SUDotEXT", result, { x, y });
		}
		if (sx) {
			return sp::SDotOp::create(b, loc, result, x, y, format);
		}
		return sp::UDotOp::create(b, loc, result, x, y, format);
	}
	if (code == EOpConstructTextureSampler && a.size() == 2) {
		if (t->getType().getSampler().shadow) {
			return extension("spirv.SampledDepthImage", result, a);
		}
		return sp::SampledImageOp::create(b, loc, result, x, a[1]);
	}
	if (t->getAsOperator() && t->getAsOperator()->isConstructor()) {
		if (mlir::isa<sp::StructType, sp::ArrayType>(result)) {
			return sp::CompositeConstructOp::create(b, loc, result, a);
		}
		if (x.getType() == result && a.size() == 1) {
			return x;
		}
		if (result.isIntOrFloat() && mlir::isa<VectorType>(x.getType()) && component(x.getType()) == result) {
			return sp::CompositeExtractOp::create(b, loc, x, llvm::ArrayRef<int32_t>{ 0 });
		}
		if (auto mat = mlir::dyn_cast<sp::MatrixType>(result)) {
			auto vec = mlir::cast<VectorType>(mat.getColumnType());
			auto scalar = vec.getElementType();
			auto src = mlir::dyn_cast<sp::MatrixType>(x.getType());
			if (a.size() == 1 && (src || x.getType() == scalar)) {
				llvm::SmallVector<Value> cols;
				for (int j = 0; j < int(mat.getNumColumns()); ++j) {
					llvm::SmallVector<Value> elements;
					for (int i = 0; i < vec.getNumElements(); ++i) {
						if (src && j < int(src.getNumColumns()) && i < int(src.getNumRows())) {
							elements.push_back(sp::CompositeExtractOp::create(b, loc, x, llvm::ArrayRef<int32_t>{ j, i }));
						} else if (!src && i == j) {
							elements.push_back(x);
						} else {
							elements.push_back(sp::ConstantOp::create(b, loc, scalar, b.getFloatAttr(scalar, i == j ? 1 : 0)));
						}
					}
					cols.push_back(sp::CompositeConstructOp::create(b, loc, vec, elements));
				}
				return sp::CompositeConstructOp::create(b, loc, result, cols);
			}
			if (a.size() == mat.getNumColumns() * vec.getNumElements() && x.getType() == scalar) {
				llvm::SmallVector<Value> cols;
				for (unsigned j = 0; j < a.size(); j += vec.getNumElements()) {
					cols.push_back(sp::CompositeConstructOp::create(b, loc, vec, ValueRange(a).slice(j, vec.getNumElements())));
				}
				return sp::CompositeConstructOp::create(b, loc, result, cols);
			}
			if (a.size() != mat.getNumColumns() || x.getType() != mat.getColumnType()) {
				return {};
			}
			return sp::CompositeConstructOp::create(b, loc, result, a);
		}
		if (auto vec = mlir::dyn_cast<VectorType>(result)) {
			llvm::SmallVector<Value> parts;
			for (auto element : a) {
				if (auto sub = mlir::dyn_cast<VectorType>(element.getType())) {
					for (int i = 0; i < sub.getNumElements() && parts.size() < vec.getNumElements(); ++i) {
						parts.push_back(sp::CompositeExtractOp::create(b, loc, element, llvm::ArrayRef<int32_t>{ i }));
					}
				} else {
					parts.push_back(element);
				}
			}
			if (parts.size() == 1) {
				parts.resize(vec.getNumElements(), parts.front());
			}
			if (parts.size() != vec.getNumElements() || parts.front().getType() != vec.getElementType()) {
				return {};
			}
			return sp::CompositeConstructOp::create(b, loc, result, parts);
		}
		return {};
	}
	if (((code == EOpTextureProj && stage.source.getStage() == EShLangFragment && a.size() == 2) ||
				(code == EOpTextureProjLod && a.size() == 3)) &&
			typed(arg(0))->getType().getSampler().shadow) {
		auto vec = mlir::dyn_cast<VectorType>(a[1].getType());
		if (!vec || vec.getNumElements() != 4) {
			return {};
		}
		Value dref = sp::CompositeExtractOp::create(b, loc, a[1], llvm::ArrayRef<int32_t>{ 2 });
		Value projected = sp::VectorShuffleOp::create(b, loc, vec, a[1], a[1], b.getI32ArrayAttr({ 0, 1, 3, 3 }));
		if (code == EOpTextureProjLod) {
			return extension("spirv.ImageSampleProjDrefExplicitLod", result, { x, projected, dref, a[2] });
		}
		return sp::ImageSampleProjDrefImplicitLodOp::create(b, loc, result, x, projected, dref, sp::ImageOperandsAttr(), ValueRange());
	}
	if (mlir::isa<sp::SampledImageType>(x.getType()) && typed(arg(0))->getType().getSampler().shadow) {
		if ((code != EOpTexture || a.size() != 2) && (code != EOpTextureLod || a.size() != 3)) {
			return {};
		}
		auto vec = mlir::dyn_cast<VectorType>(a[1].getType());
		auto &sampler = typed(arg(0))->getType().getSampler();
		int32_t width = (sampler.dim == EsdCube ? 3 : 2) + int(sampler.arrayed);
		if (!vec || vec.getNumElements() != width + 1) {
			return {};
		}
		Value dref = sp::CompositeExtractOp::create(b, loc, a[1], llvm::ArrayRef<int32_t>{ width });
		auto coords = VectorType::get({ width }, vec.getElementType());
		auto indices = width == 2 ? b.getI32ArrayAttr({ 0, 1 }) : b.getI32ArrayAttr({ 0, 1, 2 });
		Value uv = sp::VectorShuffleOp::create(b, loc, coords, a[1], a[1], indices);
		if (code == EOpTexture && stage.source.getStage() == EShLangFragment) {
			return extension("spirv.ImageSampleDrefImplicitLod", result, { x, uv, dref });
		}
		Value lod = code == EOpTextureLod ? a[2] : sp::ConstantOp::create(b, loc, b.getF32Type(), b.getF32FloatAttr(0)).getResult();
		return extension("spirv.ImageSampleDrefExplicitLod", result, { x, uv, dref, lod });
	}
	if (code == EOpTexture && stage.source.getStage() != EShLangFragment && a.size() == 2) {
		Value zero = sp::ConstantOp::create(b, loc, b.getF32Type(), b.getF32FloatAttr(0));
		return sp::ImageSampleExplicitLodOp::create(b, loc, result, x, a[1], sp::ImageOperands::Lod, ValueRange{ zero });
	}
	if (code == EOpTexture && stage.source.getStage() == EShLangFragment && a.size() == 3) {
		return sp::ImageSampleImplicitLodOp::create(b, loc, result, x, a[1], sp::ImageOperandsAttr::get(b.getContext(), sp::ImageOperands::Bias), ValueRange{ a[2] });
	}
	if (code == EOpTexture && stage.source.getStage() == EShLangFragment && a.size() == 2) {
		return sp::ImageSampleImplicitLodOp::create(b, loc, result, x, a[1], sp::ImageOperandsAttr(), ValueRange());
	}
	if (code == EOpTextureLodOffset && a.size() == 4) {
		return extension("spirv.ImageSampleLodConstOffset", result, a);
	}
	if (code == EOpTextureGrad && a.size() == 4) {
		return sp::ImageSampleExplicitLodOp::create(b, loc, result, x, a[1], sp::ImageOperands::Grad, ValueRange{ a[2], a[3] });
	}
	if (code == EOpTextureLod && a.size() == 3) {
		return sp::ImageSampleExplicitLodOp::create(b, loc, result, x, a[1], sp::ImageOperands::Lod, ValueRange{ a[2] });
	}
	if (code == EOpTextureGather && (a.size() == 2 || a.size() == 3)) {
		return extension(ImageGatherOp::getOperationName(), result, { x, a[1], a.size() == 3 ? a[2] : number(b.getI32Type(), 0) });
	}
	if (code == EOpSubpassLoad || code == EOpSubpassLoadMS) {
		auto type = VectorType::get({ 2 }, b.getI32Type());
		Value zero = sp::ConstantOp::create(b, loc, type, b.getZeroAttr(type));
		if (a.size() == 2) {
			return extension("spirv.ImageReadSample", result, { x, zero, a[1] });
		}
		return sp::ImageReadOp::create(b, loc, result, x, zero, sp::ImageOperandsAttr(), ValueRange());
	}
	if (code == EOpImageLoad && a.size() == 2) {
		return sp::ImageReadOp::create(b, loc, result, x, a[1], sp::ImageOperandsAttr(), ValueRange());
	}
	if (code == EOpImageStore && a.size() == 3) {
		sp::ImageWriteOp::create(b, loc, x, a[1], a[2], sp::ImageOperandsAttr(), ValueRange());
		return x;
	}
	if (code == EOpTextureQueryLod && a.size() == 2) {
		capability(Cap::ImageQuery);
		return extension("spirv.ImageQueryLod", result, a);
	}
	if (code == EOpTextureQuerySize || code == EOpImageQuerySize || code == EOpTextureQueryLevels || code == EOpTextureQuerySamples || code == EOpTextureFetch) {
		if (auto sampled = mlir::dyn_cast<sp::SampledImageType>(x.getType())) {
			x = sp::ImageOp::create(b, loc, sampled.getImageType(), x);
		}
		if (code == EOpTextureFetch) {
			if (a.size() != 3) {
				return {};
			}
			if (typed(arg(0))->getType().getSampler().ms) {
				return extension("spirv.ImageFetchSample", result, { x, a[1], a[2] });
			}
			return sp::ImageFetchOp::create(b, loc, result, x, a[1], sp::ImageOperandsAttr::get(b.getContext(), sp::ImageOperands::Lod), ValueRange{ a[2] });
		}
		capability(Cap::ImageQuery);
		if (code == EOpTextureQueryLevels) {
			return extension("spirv.ImageQueryLevels", result, { x });
		}
		if (code == EOpTextureQuerySamples) {
			return extension("spirv.ImageQuerySamples", result, { x });
		}
		if (a.size() == 2) {
			return extension("spirv.ImageQuerySizeLod", result, { x, a[1] });
		}
		return sp::ImageQuerySizeOp::create(b, loc, result, x);
	}
	if (code == EOpComma) {
		return a.back();
	}
	if (code == EOpIsNan) {
		return sp::IsNanOp::create(b, loc, result, x);
	}
	if (code == EOpIsInf) {
		return sp::IsInfOp::create(b, loc, result, x);
	}
	if (code == EOpNegative) {
		if (mlir::isa<mlir::FloatType>(component(result))) {
			return sp::FNegateOp::create(b, loc, result, x);
		}
		return sp::SNegateOp::create(b, loc, result, x);
	}
	if (code == EOpBitwiseNot) {
		return sp::NotOp::create(b, loc, result, x);
	}
	if (code == EOpLogicalNot) {
		return sp::LogicalNotOp::create(b, loc, result, x);
	}
	if (code == EOpAny) {
		return sp::AnyOp::create(b, loc, result, x);
	}
	if (code == EOpAll) {
		return sp::AllOp::create(b, loc, result, x);
	}
	if (code == EOpBitfieldExtract && a.size() == 3) {
		if (component(result).isSignedInteger()) {
			return sp::BitFieldSExtractOp::create(b, loc, result, x, a[1], a[2]);
		}
		return sp::BitFieldUExtractOp::create(b, loc, result, x, a[1], a[2]);
	}
	if (code == EOpBitfieldInsert && a.size() == 4) {
		return sp::BitFieldInsertOp::create(b, loc, result, x, a[1], a[2], a[3]);
	}
	if (code == EOpUnpackFloat2x16 || code == EOpPackFloat2x16 || code == EOpFloatBitsToUint || code == EOpUintBitsToFloat || code == EOpFloat16BitsToUint16 || code == EOpUint16BitsToFloat16) {
		return sp::BitcastOp::create(b, loc, result, x);
	}
	if (code == EOpMix && a.size() == 3 && component(a[2].getType()).isInteger(1)) {
		return sp::SelectOp::create(b, loc, result, a[2], a[1], a[0]);
	}
	auto elem = component(result);
	bool fp = mlir::isa<mlir::FloatType>(elem);
	bool sign = elem.isSignedInteger();
	const char *gl = nullptr;
	switch (code) {
		case EOpFaceForward:
			return extension("spirv.GL.FaceForward", result, a);
		case EOpRefract:
			return extension("spirv.GL.Refract", result, a);
		case EOpLdexp:
			gl = "Ldexp";
			break;
		case EOpPackSnorm4x8:
			gl = "PackSnorm4x8";
			break;
		case EOpUnpackSnorm4x8:
			gl = "UnpackSnorm4x8";
			break;
		case EOpPackUnorm2x16:
			return extension("spirv.GL.PackUnorm2x16", result, a);
		case EOpPackSnorm2x16:
			return extension("spirv.GL.PackSnorm2x16", result, a);
		case EOpUnpackSnorm2x16:
			return extension("spirv.GL.UnpackSnorm2x16", result, a);
		case EOpUnpackUnorm2x16:
			return extension("spirv.GL.UnpackUnorm2x16", result, a);
		case EOpFindLSB:
		case EOpFindMSB: {
			auto name = code == EOpFindLSB ? "spirv.GL.FindILsb" : component(x.getType()).isSignedInteger() ? "spirv.GL.FindSMsb"
																											: "spirv.GL.FindUMsb";
			auto value = extension(name, x.getType(), a);
			if (value.getType() == result) {
				return value;
			}
			return sp::BitcastOp::create(b, loc, result, value);
		}
		case EOpPackUnorm4x8:
			return extension("spirv.GL.PackUnorm4x8", result, a);
		case EOpUnpackUnorm4x8:
			return extension("spirv.GL.UnpackUnorm4x8", result, a);
		case EOpDeterminant:
			return extension("spirv.GL.Determinant", result, a);
		case EOpMatrixInverse:
			return extension("spirv.GL.MatrixInverse", result, a);
		case EOpDPdx:
			return extension("spirv.DPdx", result, a);
		case EOpDPdy:
			return extension("spirv.DPdy", result, a);
		case EOpFwidth:
			return extension("spirv.Fwidth", result, a);
		case EOpFwidthFine:
			capability(Cap::DerivativeControl);
			return extension("spirv.FwidthFine", result, a);
		case EOpFwidthCoarse:
			capability(Cap::DerivativeControl);
			return extension("spirv.FwidthCoarse", result, a);
		case EOpAbs:
			gl = fp ? "FAbs" : "SAbs";
			break;
		case EOpSign:
			gl = fp ? "FSign" : "SSign";
			break;
		case EOpMin:
			gl = fp ? "FMin" : sign ? "SMin"
									: "UMin";
			break;
		case EOpMax:
			gl = fp ? "FMax" : sign ? "SMax"
									: "UMax";
			break;
		case EOpClamp:
			gl = fp ? "FClamp" : sign ? "SClamp"
									  : "UClamp";
			break;
		case EOpAtan:
			gl = a.size() == 2 ? "Atan2" : "Atan";
			break;
		case EOpMix:
			gl = "FMix";
			break;
		case EOpSin:
			gl = "Sin";
			break;
		case EOpCos:
			gl = "Cos";
			break;
		case EOpTan:
			gl = "Tan";
			break;
		case EOpAcos:
			gl = "Acos";
			break;
		case EOpAsin:
			gl = "Asin";
			break;
		case EOpPow:
			gl = "Pow";
			break;
		case EOpExp:
			gl = "Exp";
			break;
		case EOpLog:
			gl = "Log";
			break;
		case EOpExp2:
			gl = "Exp2";
			break;
		case EOpLog2:
			gl = "Log2";
			break;
		case EOpSqrt:
			gl = "Sqrt";
			break;
		case EOpInverseSqrt:
			gl = "InverseSqrt";
			break;
		case EOpFloor:
			gl = "Floor";
			break;
		case EOpCeil:
			gl = "Ceil";
			break;
		case EOpFract:
			gl = "Fract";
			break;
		case EOpTrunc:
			gl = "Trunc";
			break;
		case EOpRound:
			gl = "Round";
			break;
		case EOpSmoothStep:
			gl = "SmoothStep";
			break;
		case EOpStep:
			gl = "Step";
			break;
		case EOpNormalize:
			gl = "Normalize";
			break;
		case EOpLength:
			gl = "Length";
			break;
		case EOpDistance:
			gl = "Distance";
			break;
		case EOpReflect:
			gl = "Reflect";
			break;
		case EOpCross:
			gl = "Cross";
			break;
		case EOpFma:
			gl = "Fma";
			break;
		case EOpRadians:
			gl = "Radians";
			break;
		case EOpDegrees:
			gl = "Degrees";
			break;
		case EOpSinh:
			gl = "Sinh";
			break;
		case EOpCosh:
			gl = "Cosh";
			break;
		case EOpTanh:
			gl = "Tanh";
			break;
		case EOpAsinh:
			gl = "Asinh";
			break;
		case EOpAcosh:
			gl = "Acosh";
			break;
		case EOpAtanh:
			gl = "Atanh";
			break;
		case EOpPackHalf2x16:
			gl = "PackHalf2x16";
			break;
		case EOpUnpackHalf2x16:
			gl = "UnpackHalf2x16";
			break;
		default:
			break;
	}
	if (gl) {
		mlir::OperationState state(loc, std::string("spirv.GL.") + gl);
		if (!state.name.isRegistered()) {
			return {};
		}
		if (auto vec = mlir::dyn_cast<VectorType>(result)) {
			for (auto &val : a) {
				if (val.getType() == vec.getElementType()) {
					llvm::SmallVector<Value> lanes(vec.getNumElements(), val);
					val = sp::CompositeConstructOp::create(b, loc, result, lanes);
				}
			}
		}
		state.addOperands(a);
		state.addTypes(result);
		return b.create(state)->getResult(0);
	}

	if (code == EOpOuterProduct) {
		return sp::OuterProductOp::create(b, loc, result, x, a[1]);
	}
	if (code == EOpTranspose) {
		return sp::TransposeOp::create(b, loc, result, x);
	}
	if (a.size() == 2) {
		return binary(code, result, x, a[1]);
	}
	return {};
}

bool Lowering::switchStatement(Operation *op) {
	auto selector = read(op->getOperand(0));
	if (!selector || !selector.getType().isInteger(32)) {
		return false;
	}
	auto s = sp::SelectionOp::create(b, loc, sp::SelectionControl::None);
	mlir::OpBuilder::InsertionGuard guard(b);
	s.addMergeBlock(b);
	auto *end = s.getMergeBlock();
	auto *head = b.createBlock(end);
	auto *other = end;
	Block *current = nullptr;
	llvm::SmallVector<int32_t> literals;
	llvm::SmallVector<Block *> targets;
	llvm::SmallVector<ValueRange> inputs;
	auto *prev = breakTarget;
	breakTarget = end;
	for (auto item : region(op, 0).getDefiningOp()->getOperands()) {
		auto *node = meta.lookup(item.getDefiningOp());
		if (auto *label = node->getAsBranchNode(); label && (label->getFlowOp() == EOpCase || label->getFlowOp() == EOpDefault)) {
			// Consecutive case labels, including default, share a single
			// target. An extra branch here would imply case fallthrough.
			auto *next = current;
			if (!current || !current->empty()) {
				bool fallthrough = current && !terminated();
				next = b.createBlock(end);
				if (fallthrough) {
					b.setInsertionPointToEnd(current);
					sp::BranchOp::create(b, loc, next);
				}
				b.setInsertionPointToEnd(next);
				current = next;
			}
			if (label->getFlowOp() == EOpDefault) {
				other = next;
			} else {
				auto *literal = label->getExpression()->getAsConstantUnion();
				if (!literal) {
					return false;
				}
				auto &data = literal->getConstArray()[0];
				literals.push_back(literal->getBasicType() == EbtUint ? int32_t(data.getUConst()) : data.getIConst());
				targets.push_back(next);
				inputs.emplace_back();
			}
		} else if (!current || !statement(item)) {
			return false;
		}
	}
	breakTarget = prev;
	if (current && !terminated()) {
		sp::BranchOp::create(b, loc, end);
	}
	b.setInsertionPointToEnd(head);
	sp::SwitchOp::create(b, loc, selector, other, ValueRange(), literals, targets, inputs);
	return true;
}

// GL_EXT_control_flow_attributes. The literals follow the order of the
// control bits, as in glslang. SCF loops carry both until lowerLoop.
void Lowering::loopControl(const TIntermLoop &source, Operation *loop) {
	using Control = sp::LoopControl;
	auto control = Control::None;
	llvm::SmallVector<int32_t> literals;
	auto add = [&](bool enabled, Control bit, unsigned literal) {
		if (enabled) {
			control = control | bit;
			literals.push_back(int32_t(literal));
		}
	};
	if (source.getUnroll()) {
		control = control | Control::Unroll;
	}
	if (source.getDontUnroll()) {
		control = control | Control::DontUnroll;
	}
	const int dependency = source.getLoopDependency();
	if (unsigned(dependency) == TIntermLoop::dependencyInfinite) {
		control = control | Control::DependencyInfinite;
	} else {
		add(dependency > 0, Control::DependencyLength, dependency);
	}
	if (stage.version >= EShTargetSpv_1_4) {
		add(source.getMinIterations() > 0, Control::MinIterations, source.getMinIterations());
		add(source.getMaxIterations() < TIntermLoop::iterationsInfinite, Control::MaxIterations, source.getMaxIterations());
		add(source.getIterationMultiple() > 1, Control::IterationMultiple, source.getIterationMultiple());
		add(source.getPeelCount() > 0, Control::PeelCount, source.getPeelCount());
		add(source.getPartialCount() > 0, Control::PartialCount, source.getPartialCount());
	}
	if (control == Control::None) {
		return;
	}
	loop->setAttr("loop_control", sp::LoopControlAttr::get(b.getContext(), control));
	if (!literals.empty()) {
		extended = true;
		loop->setAttr("loop_operands", b.getDenseI32ArrayAttr(literals));
	}
}

bool Lowering::statement(Value v) {
	llvm::SaveAndRestore location(loc, v.getLoc());
	auto *op = v.getDefiningOp();
	if (!meta.lookup(op)) {
		return true;
	}
	if ((opcode(op) == EOpBarrier || opcode(op) == EOpMemoryBarrier) && op->getNumOperands()) {
		unsigned i = opcode(op) == EOpBarrier ? 1 : 0;
		sp::Scope execution = sp::Scope::Workgroup, memory;
		MS semantics;
		if (op->getNumOperands() != 3 + i || (i && !scopeOperand(op->getOperand(0), execution)) ||
				!scopeOperand(op->getOperand(i), memory) || !memoryOperands(op->getOperand(i + 1), op->getOperand(i + 2), semantics)) {
			fail("unsupported barrier scope or memory semantics");
			return false;
		}
		if (i) {
			sp::ControlBarrierOp::create(b, loc, execution, memory, semantics);
		} else {
			sp::MemoryBarrierOp::create(b, loc, memory, semantics);
		}
		return true;
	}
	switch (opcode(op)) {
		case EOpSequence:
		case EOpScope:
			for (auto child : op->getOperands()) {
				if (terminated()) {
					break;
				}
				if (!statement(child)) {
					if (!unsupported) {
						fail(child.getDefiningOp()->getName().getStringRef().str() + " statement " + std::to_string(opcode(child.getDefiningOp())));
					}
					return false;
				}
			}
			return true;
		case EOpBarrier:
			sp::ControlBarrierOp::create(b, loc, sp::Scope::Workgroup, sp::Scope::Workgroup, MS::AcquireRelease | MS::WorkgroupMemory);
			return true;
		case EOpMemoryBarrier:
		case EOpGroupMemoryBarrier:
			sp::MemoryBarrierOp::create(b, loc, opcode(op) == EOpMemoryBarrier ? sp::Scope::Device : sp::Scope::Workgroup,
					MS::AcquireRelease | MS::WorkgroupMemory | MS::UniformMemory | MS::ImageMemory | MS::AtomicCounterMemory);
			return true;
		case EOpMemoryBarrierBuffer:
		case EOpMemoryBarrierImage:
			sp::MemoryBarrierOp::create(b, loc, sp::Scope::Device, MS::AcquireRelease | (opcode(op) == EOpMemoryBarrierBuffer ? MS::UniformMemory : MS::ImageMemory));
			return true;
		case EOpMemoryBarrierShared:
			sp::MemoryBarrierOp::create(b, loc, sp::Scope::Device, MS::AcquireRelease | MS::WorkgroupMemory);
			return true;
		default:
			break;
	}
	if (meta.lookup(op)->getAsSwitchNode()) {
		return switchStatement(op);
	}
	if (auto *branch = meta.lookup(op)->getAsBranchNode()) {
		if (branch->getFlowOp() == EOpBreak || branch->getFlowOp() == EOpContinue) {
			auto *target = branch->getFlowOp() == EOpBreak ? breakTarget : continueTarget;
			if (!target) {
				return false;
			}
			if (branch->getFlowOp() == EOpBreak && mlir::isa<sp::LoopOp>(target->getParentOp())) {
				stage.loop_break = true;
			}
			if (target->getParent() != b.getInsertionBlock()->getParent()) {
				return exitRegion(branch->getFlowOp() == EOpBreak ? "break" : "continue");
			}
			sp::BranchOp::create(b, loc, target);
			return true;
		}
		if (branch->getFlowOp() == EOpReturn) {
			if (!branch->getExpression()) {
				sp::ReturnOp::create(b, loc);
			} else {
				auto value = read(op->getOperand(0));
				if (!value) {
					return false;
				}
				auto ret = convertLayout(fn.getFunctionType().getResult(0), value);
				if (!ret) {
					return false;
				}
				sp::ReturnValueOp::create(b, loc, ret);
			}
			return true;
		}
		if (branch->getFlowOp() == EOpTerminateInvocation) {
			return stage.version >= EShTargetSpv_1_6 && exitRegion("terminate");
		}
		// Like glslang, demote discarded fragments only from SPIR-V 1.6.
		if (branch->getFlowOp() == EOpKill && stage.version < EShTargetSpv_1_6) {
			return exitRegion("kill");
		}
		if (branch->getFlowOp() == EOpKill || branch->getFlowOp() == EOpDemote) {
			if (stage.version < EShTargetSpv_1_6) {
				return false;
			}
			capability(Cap::DemoteToHelperInvocation);
			extended = true;
			mlir::OperationState state(loc, "spirv.DemoteToHelperInvocation");
			b.create(state);
			return true;
		}
		return false;
	}
	if (opcode(op) == EOpFunctionCall && typed(v)->getBasicType() == EbtVoid) {
		bool called = false;
		call(op, &called);
		return called;
	}
	if (auto *sel = meta.lookup(op)->getAsSelectionNode()) {
		if (sel->getBasicType() != EbtVoid) {
			return bool(read(v));
		}
		auto cond = read(op->getOperand(0));
		if (!cond) {
			return false;
		}
		if (!sel->getFlatten() && !sel->getDontFlatten() && structured(op)) {
			auto selection = scf::IfOp::create(b, loc, cond, true);
			mlir::OpBuilder::InsertionGuard guard(b);
			for (unsigned i = 0; i < 2; ++i) {
				auto &arm = selection->getRegion(i).front();
				arm.back().erase(); // Replace the builder's implicit yield.
				b.setInsertionPointToEnd(&arm);
				if (!statement(region(op, i))) {
					return false;
				}
				scf::YieldOp::create(b, loc);
			}
			return true;
		}
		auto s = sp::SelectionOp::create(b, loc, sel->getFlatten() ? sp::SelectionControl::Flatten : sel->getDontFlatten() ? sp::SelectionControl::DontFlatten
																														   : sp::SelectionControl::None);
		mlir::OpBuilder::InsertionGuard guard(b);
		s.addMergeBlock(b);
		auto *end = s.getMergeBlock();
		auto *head = b.createBlock(end);
		auto *yes = b.createBlock(end);
		auto *no = b.createBlock(end);
		b.setInsertionPointToEnd(head);
		sp::BranchConditionalOp::create(b, loc, cond, yes, ValueRange(), no, ValueRange());
		b.setInsertionPointToEnd(yes);
		if (!statement(region(op, 0))) {
			return false;
		}
		if (!terminated()) {
			sp::BranchOp::create(b, loc, end);
		}
		b.setInsertionPointToEnd(no);
		if (!statement(region(op, 1))) {
			return false;
		}
		if (!terminated()) {
			sp::BranchOp::create(b, loc, end);
		}
		return true;
	}
	if (auto *loop = meta.lookup(op)->getAsLoopNode()) {
		auto tile = op->getAttrOfType<mlir::IntegerAttr>("tile_size");
		int width = tile ? tile.getInt() : 1;
		bool full = tile && width == op->getAttrOfType<mlir::IntegerAttr>("trip_count").getInt();
		auto body = [&]() {
			for (int i = 0; i < width; ++i) {
				values.clear();
				if (!statement(region(op, 1))) {
					return false;
				}
				if ((full || i + 1 < width) && !statement(region(op, 2))) {
					return false;
				}
			}
			return true;
		};
		if (full) {
			return body();
		}
		if (auto count = op->getAttrOfType<mlir::IntegerAttr>("trip_count")) {
			// The graph proved a zero start, unit increment and an unmodified
			// signed counter. Bind it to the SCF induction variable per tile.
			auto index = region(op, 0).getDefiningOp()->getOperand(0);
			auto ptr = address(index);
			if (!ptr) {
				return false;
			}
			auto ty = mlir::cast<sp::PointerType>(ptr.getType()).getPointeeType();
			auto zero = number(b.getI32Type(), 0);
			auto limit = number(b.getI32Type(), count.getInt());
			auto stride = number(b.getI32Type(), width);
			auto loopOp = scf::ForOp::create(b, loc, zero, limit, stride);
			loopControl(*loop, loopOp);
			{
				mlir::OpBuilder::InsertionGuard guard(b);
				auto *block = loopOp.getBody();
				block->back().erase();
				b.setInsertionPointToEnd(block);
				auto induction = sp::BitcastOp::create(b, loc, ty, loopOp.getInductionVar());
				sp::StoreOp::create(b, loc, ptr, induction);
				if (!body()) {
					return false;
				}
				scf::YieldOp::create(b, loc);
			}
			sp::StoreOp::create(b, loc, ptr, number(ty, count.getInt()));
			return true;
		}
		if (loop->testFirst() && loop->getTest() && structured(op)) {
			auto whileOp = scf::WhileOp::create(b, loc, mlir::TypeRange(), ValueRange());
			loopControl(*loop, whileOp);
			mlir::OpBuilder::InsertionGuard guard(b);
			b.createBlock(&whileOp.getBefore());
			auto cond = read(region(op, 0));
			if (!cond) {
				return false;
			}
			scf::ConditionOp::create(b, loc, cond, ValueRange());
			b.createBlock(&whileOp.getAfter());
			if (!body() || !statement(region(op, 2))) {
				return false;
			}
			scf::YieldOp::create(b, loc);
			return true;
		}
		auto l = sp::LoopOp::create(b, loc, sp::LoopControl::None);
		loopControl(*loop, l);
		mlir::OpBuilder::InsertionGuard guard(b);
		l.addEntryAndMergeBlock(b);
		auto *end = l.getMergeBlock();
		auto *head = b.createBlock(end);
		auto *block = b.createBlock(end);
		auto *step = b.createBlock(end);
		b.setInsertionPointToEnd(l.getEntryBlock());
		sp::BranchOp::create(b, loc, head);
		b.setInsertionPointToEnd(head);
		if (loop->testFirst() && loop->getTest()) {
			auto cond = read(region(op, 0));
			if (!cond) {
				return false;
			}
			sp::BranchConditionalOp::create(b, loc, cond, block, ValueRange(), end, ValueRange());
		} else {
			sp::BranchOp::create(b, loc, block);
		}
		b.setInsertionPointToEnd(block);
		auto *oldBreak = breakTarget;
		auto *oldContinue = continueTarget;
		breakTarget = end;
		continueTarget = step;
		if (!body()) {
			return false;
		}
		breakTarget = oldBreak;
		continueTarget = oldContinue;
		if (!terminated()) {
			sp::BranchOp::create(b, loc, step);
		}
		b.setInsertionPointToEnd(step);
		if (!statement(region(op, 2))) {
			return false;
		}
		if (!loop->testFirst() && loop->getTest()) {
			auto cond = read(region(op, 0));
			if (!cond) {
				return false;
			}
			sp::BranchConditionalOp::create(b, loc, cond, head, ValueRange(), end, ValueRange());
		} else {
			sp::BranchOp::create(b, loc, head);
		}
		return true;
	}
	return bool(read(v));
}

bool Lowering::run(Value root, std::vector<uint32_t> &words, bool capture) {
	auto stageKind = stage.source.getStage();
	sp::ExecutionModel model;
	switch (stageKind) {
		case EShLangVertex:
			model = sp::ExecutionModel::Vertex;
			break;
		case EShLangFragment:
			model = sp::ExecutionModel::Fragment;
			break;
		case EShLangCompute:
			model = sp::ExecutionModel::GLCompute;
			break;
		default:
			return false;
	}
	if (stageKind == EShLangCompute) {
		bool specialized = false;
		for (int i = 0; i < 3; ++i) {
			specialized |= stage.source.getLocalSizeSpecId(i) != TQualifier::layoutNotSet;
		}
		if (specialized) {
			for (int i = 0; i < 3; ++i) {
				auto id = stage.source.getLocalSizeSpecId(i);
				auto dim = sp::SpecConstantOp::create(b, loc, "__local_size_" + std::to_string(i),
						b.getI32IntegerAttr(stage.source.getLocalSize(i)));
				if (id != TQualifier::layoutNotSet) {
					dim->setAttr("spec_id", b.getI32IntegerAttr(id));
				}
				dimensions.push_back(mlir::FlatSymbolRefAttr::get(dim));
			}
			workgroupSize = sp::SpecConstantCompositeOp::create(b, loc, VectorType::get({ 3 }, b.getI32Type()),
					"gl_WorkGroupSize", b.getArrayAttr(dimensions));
			// Vulkan accepts LocalSizeId only with maintenance4 (core in 1.3).
			if (stage.version < EShTargetSpv_1_6) {
				workgroupSize->setAttr("built_in", b.getStringAttr("WorkgroupSize"));
				extended = true;
			}
		}
	}
	Operation *entry = nullptr;
	for (auto top : root.getDefiningOp()->getOperands()) {
		auto *op = top.getDefiningOp();
		if (opcode(op) == EOpFunction && (op->getNumRegions() == 2 || op->getNumRegions() == 1)) {
			if (!declare(op)) {
				fail("function declaration");
				return false;
			}
			if (op->getAttrOfType<mlir::StringAttr>("name").getValue() == "main(") {
				entry = op;
			}
		} else if (opcode(op) == EOpLinkerObjects) {
			for (auto var : op->getOperands()) {
				auto *sym = typed(var) ? typed(var)->getAsSymbolNode() : nullptr;
				if (!sym) {
					return false;
				}
				auto &t = sym->getType();
				auto &q = t.getQualifier();
				if (q.storage == EvqConst && !q.isSpecConstant()) {
					continue;
				}
				if (q.builtIn != EbvNone || (t.isStruct() && q.isPipeOutput())) {
					continue;
				}
				if (q.isSpecConstant()) {
					if (q.hasSpecConstantId() && !spec(sym)) {
						fail("spec " + std::string(sym->getName().c_str()));
						return false;
					}
					continue;
				}
				if (!global(sym, false)) {
					fail("global " + std::string(sym->getName().c_str()));
					return false;
				}
			}
		} else {
			return false;
		}
	}
	if (!entry) {
		return false;
	}
	for (auto top : root.getDefiningOp()->getOperands()) {
		auto *op = top.getDefiningOp();
		if (opcode(op) == EOpFunction && !function(op)) {
			if (stage.error.empty()) {
				fail("function " + op->getAttrOfType<mlir::StringAttr>("name").getValue().str());
			}
			return false;
		}
	}
	fn = declarations.lookup(entry);
	b.setInsertionPointToEnd(mod->getBody());
	sp::EntryPointOp::create(b, loc, model, fn, interface);
	if (!dimensions.empty() && stage.version >= EShTargetSpv_1_6) {
		sp::ExecutionModeIdOp::create(b, loc, fn, sp::ExecutionMode::LocalSizeId, dimensions);
	} else if (stageKind == EShLangCompute) {
		llvm::SmallVector<int32_t> sizes;
		for (int i = 0; i < 3; ++i) {
			sizes.push_back(stage.source.getLocalSize(i));
		}
		sp::ExecutionModeOp::create(b, loc, fn, sp::ExecutionMode::LocalSize, sizes);
	}
	if (stageKind == EShLangFragment) {
		sp::ExecutionModeOp::create(b, loc, fn, sp::ExecutionMode::OriginUpperLeft, llvm::ArrayRef<int32_t>{});
		if (llvm::any_of(globals, [](auto &kv) { return kv.second.getBuiltIn() == "FragDepth"; })) {
			sp::ExecutionModeOp::create(b, loc, fn, sp::ExecutionMode::DepthReplacing, llvm::ArrayRef<int32_t>{});
		}
		if (stage.source.getEarlyFragmentTests()) {
			sp::ExecutionModeOp::create(b, loc, fn, sp::ExecutionMode::EarlyFragmentTests, llvm::ArrayRef<int32_t>{});
		}
	}
	// Array lengths must be serialized before any global referencing them.
	for (auto constant : llvm::make_early_inc_range(mod->getBody()->getOps<sp::SpecConstantOp>())) {
		constant->moveBefore(mod->getBody(), mod->getBody()->begin());
	}
	// optimize.cpp only accepts SPIR-V 1.3 through 1.6.
	auto version = sp::Version((stage.version >> 8) & 0xff);
	llvm::SmallVector<sp::Extension> extensions;
	// SPIR-V 1.5 made descriptor indexing and 8-bit storage core. Every
	// non-uniform array indexing capability comes with ShaderNonUniform.
	if (stage.version < EShTargetSpv_1_5) {
		if (llvm::is_contained(caps, Cap::ShaderNonUniform)) {
			extensions.push_back(sp::Extension::SPV_EXT_descriptor_indexing);
		}
		if (llvm::is_contained(caps, Cap::StorageBuffer8BitAccess) || llvm::is_contained(caps, Cap::UniformAndStorageBuffer8BitAccess)) {
			extensions.push_back(sp::Extension::SPV_KHR_8bit_storage);
		}
	}
	if (helperQuery) {
		extensions.push_back(sp::Extension::SPV_EXT_demote_to_helper_invocation);
	}
	stage.has_float16 = llvm::is_contained(caps, Cap::Float16);
	auto triple = sp::VerCapExtAttr::get(version, caps, extensions, b.getContext());
	mod->setVceTripleAttr(triple);
	(*mod)->setAttr(sp::getTargetEnvAttrName(), sp::TargetEnvAttr::get(triple, sp::getDefaultResourceLimits(b.getContext()), sp::ClientAPI::Vulkan));
	mlir::ScopedDiagnosticHandler handler(b.getContext(), [&](mlir::Diagnostic &d) { stage.error = d.str(); });
	if (!lowerStructured(stage, *mod, capture) || mlir::failed(mlir::verify(*mod))) {
		return false;
	}
	if (capture) {
		llvm::raw_string_ostream stream(stage.spirv_ir);
		mod->print(stream, mlir::OpPrintingFlags().enableDebugInfo());
	}
	llvm::SmallVector<uint32_t> binary;
	if (extended) {
		sp::shader::Serializer serializer(*mod, {});
		for (auto [array, length] : arrayLengths) {
			if (length) {
				serializer.setArrayLength(array, length);
			}
		}
		if (mlir::failed(serializer.serialize())) {
			return false;
		}
		serializer.collect(binary);
	} else if (mlir::failed(sp::serialize(*mod, binary))) {
		return false;
	}
	words.assign(binary.begin(), binary.end());
	stage.backend = extended ? "spirv-ext" : "spirv";
	return true;
}
} // namespace

bool serialize(Stage &stage, Value root, const Metadata &metadata, std::vector<uint32_t> &words, bool capture) {
	Lowering lowering(stage, metadata, root.getContext());
	return lowering.run(root, words, capture);
}
} // namespace shader_ir
