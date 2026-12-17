#include "stage.h"

#include <cstring>
#include <spirv.hpp11>

namespace shader_ir {
// The enum ordinals differ between glslang and SPIR-V.
static spv::ImageFormat image_format(TLayoutFormat format) {
	switch (format) {
		case ElfRgba32f:
			return spv::ImageFormat::Rgba32f;
		case ElfRgba16f:
			return spv::ImageFormat::Rgba16f;
		case ElfR32f:
			return spv::ImageFormat::R32f;
		case ElfRgba8:
			return spv::ImageFormat::Rgba8;
		case ElfRgba8Snorm:
			return spv::ImageFormat::Rgba8Snorm;
		case ElfRg32f:
			return spv::ImageFormat::Rg32f;
		case ElfRg16f:
			return spv::ImageFormat::Rg16f;
		case ElfR11fG11fB10f:
			return spv::ImageFormat::R11fG11fB10f;
		case ElfR16f:
			return spv::ImageFormat::R16f;
		case ElfRgba16:
			return spv::ImageFormat::Rgba16;
		case ElfRgb10A2:
			return spv::ImageFormat::Rgb10A2;
		case ElfRg16:
			return spv::ImageFormat::Rg16;
		case ElfRg8:
			return spv::ImageFormat::Rg8;
		case ElfR16:
			return spv::ImageFormat::R16;
		case ElfR8:
			return spv::ImageFormat::R8;
		case ElfRgba16Snorm:
			return spv::ImageFormat::Rgba16Snorm;
		case ElfRg16Snorm:
			return spv::ImageFormat::Rg16Snorm;
		case ElfRg8Snorm:
			return spv::ImageFormat::Rg8Snorm;
		case ElfR16Snorm:
			return spv::ImageFormat::R16Snorm;
		case ElfR8Snorm:
			return spv::ImageFormat::R8Snorm;
		case ElfRgba32i:
			return spv::ImageFormat::Rgba32i;
		case ElfRgba16i:
			return spv::ImageFormat::Rgba16i;
		case ElfRgba8i:
			return spv::ImageFormat::Rgba8i;
		case ElfR32i:
			return spv::ImageFormat::R32i;
		case ElfRg32i:
			return spv::ImageFormat::Rg32i;
		case ElfRg16i:
			return spv::ImageFormat::Rg16i;
		case ElfRg8i:
			return spv::ImageFormat::Rg8i;
		case ElfR16i:
			return spv::ImageFormat::R16i;
		case ElfR8i:
			return spv::ImageFormat::R8i;
		case ElfRgba32ui:
			return spv::ImageFormat::Rgba32ui;
		case ElfRgba16ui:
			return spv::ImageFormat::Rgba16ui;
		case ElfRgba8ui:
			return spv::ImageFormat::Rgba8ui;
		case ElfR32ui:
			return spv::ImageFormat::R32ui;
		case ElfRgb10a2ui:
			return spv::ImageFormat::Rgb10a2ui;
		case ElfRg32ui:
			return spv::ImageFormat::Rg32ui;
		case ElfRg16ui:
			return spv::ImageFormat::Rg16ui;
		case ElfRg8ui:
			return spv::ImageFormat::Rg8ui;
		case ElfR16ui:
			return spv::ImageFormat::R16ui;
		case ElfR8ui:
			return spv::ImageFormat::R8ui;
		default:
			return spv::ImageFormat::Unknown;
	}
}

Type Stage::image_type(const TType &t, bool atomic, bool combined_descriptor) {
	const auto &sampler = t.getSampler();
	if (sampler.isPureSampler()) {
		return sampler_type();
	}
	if ((!sampler.isTexture() && !sampler.isImage() && !sampler.isSubpass()) || sampler.isExternal() || sampler.isYuv()) {
		return nullptr;
	}
	if (sampler.type != EbtFloat && sampler.type != EbtUint && sampler.type != EbtInt) {
		return nullptr;
	}
	auto format = image_format(t.getQualifier().layoutFormat);
	if (sampler.isImage() && (format == spv::ImageFormat::Unknown || (!atomic && t.getQualifier().volatil))) {
		return nullptr;
	}
	spv::Dim dim;
	switch (sampler.dim) {
		case Esd1D:
			dim = spv::Dim::Dim1D;
			break;
		case Esd2D:
			dim = spv::Dim::Dim2D;
			break;
		case Esd3D:
			dim = spv::Dim::Dim3D;
			break;
		case EsdCube:
			dim = spv::Dim::Cube;
			break;
		case EsdSubpass:
			dim = spv::Dim::SubpassData;
			break;
		default:
			return nullptr;
	}
	unsigned fields[] = { unsigned(dim), 2, unsigned(sampler.isArrayed()), unsigned(sampler.isMultiSample()), sampler.isImageClass() ? 2u : 1u, unsigned(format) };
	Type scalar = sampler.type == EbtFloat ? f32 : i32;
	if (combined_descriptor) {
		// LLVM takes the image parameters directly, not a nested spirv.Image.
		return LLVMTargetExtTypeInContext(ctx, "spirv.SampledImage", &scalar, 1, fields, 6);
	}
	return LLVMTargetExtTypeInContext(ctx, sampler.type == EbtInt ? "spirv.SignedImage" : "spirv.Image", &scalar, 1, fields, 6);
}

// A binding shared by image reads, writes and atomics must use the same
// decorated variable as OpImageTexelPointer. LLVM resource intrinsics
// require a binding handle, so use native image operations for this path.
bool Stage::uses_image_variable(TIntermTyped *image) {
	const auto &q = image->getQualifier();
	return image->getAsSymbolNode() && q.storage == EvqUniform && image->getType().getSampler().isImage() &&
			(q.coherent || q.layoutFormat == ElfR32ui);
}

Value Stage::image_query(TOperator op, TIntermTyped *image, unsigned width, TIntermTyped *level) {
	Value tex = nullptr, smp = nullptr;
	if (op == EOpImageQuerySize || op == EOpImageQuerySamples) {
		tex = expression(image);
	} else if (!sampled_pair(image, tex, smp, false)) {
		return nullptr;
	}
	if (!tex) {
		return nullptr;
	}
	if (op == EOpImageQuerySamples && uses_image_variable(image)) {
		return native(spv::Op::OpImageQuerySamples, i32, { tex });
	}
	if (!level && (op == EOpTextureQuerySize || op == EOpImageQuerySize)) {
		if (width < 1 || width > 3) {
			return reject("image dimensions");
		}
		if (op == EOpImageQuerySize && uses_image_variable(image)) {
			return native(spv::Op::OpImageQuerySize, width == 1 ? i32 : LLVMVectorType(i32, width), { tex });
		}
		const char *names[] = { "llvm.spv.resource.getdimensions.x", "llvm.spv.resource.getdimensions.xy", "llvm.spv.resource.getdimensions.xyz" };
		return intrinsic(names[width - 1], { tex });
	}
	// The last component of getdimensions is either the mip count
	// or the sample count. Array layers contribute a size component.
	auto &info = image->getType().getSampler();
	unsigned dimensions = (info.dim == Esd1D ? 1u : info.dim == Esd3D ? 3u
																	  : 2u) +
			info.isArrayed();
	Value sizes;
	if ((op == EOpTextureQueryLevels || level) && !info.isMultiSample() && dimensions <= 3) {
		auto lod = level ? expression(level) : number(0);
		if (!lod || LLVMTypeOf(lod) != i32) {
			return reject("texture size");
		}
		const char *names[] = { "llvm.spv.resource.getdimensions.levels.x", "llvm.spv.resource.getdimensions.levels.xy", "llvm.spv.resource.getdimensions.levels.xyz" };
		sizes = intrinsic(names[dimensions - 1], { tex, lod });
	} else if (info.isMultiSample() && info.dim == Esd2D) {
		sizes = intrinsic(info.isArrayed() ? "llvm.spv.resource.getdimensions.ms.xyz" : "llvm.spv.resource.getdimensions.ms.xy", { tex });
	} else {
		return reject("image query");
	}
	if (!sizes) {
		return nullptr;
	}
	if (!level) {
		return LLVMBuildExtractElement(b, sizes, number(dimensions), "");
	}
	if (width != dimensions) {
		return reject("texture size dimensions");
	}
	if (width == 1) {
		return LLVMBuildExtractElement(b, sizes, number(0), "");
	}
	Value lanes[] = { number(0), number(1), number(2) };
	return LLVMBuildShuffleVector(b, sizes, LLVMGetUndef(LLVMTypeOf(sizes)), LLVMConstVector(lanes, width), "");
}

Value Stage::subpass_load(TIntermTyped *image, TIntermTyped *sample, Type result) {
	auto *symbol = image->getAsSymbolNode();
	if (!symbol || symbol->isArray() || !symbol->getQualifier().hasAttachment() || source.getStage() != EShLangFragment ||
			!symbol->getType().getSampler().isSubpass() || symbol->getType().getSampler().isMultiSample() != bool(sample)) {
		return reject("input attachment");
	}
	auto var = descriptor(symbol);
	if (!var) {
		return nullptr;
	}
	// Input attachments always read the current pixel. The ordinary
	// resource.load.level intrinsic drops the sample index for SubpassData.
	uses_subpass = true;
	auto tex = LLVMBuildLoad2(b, LLVMGlobalGetValueType(var), var, "");
	Args args{ tex, LLVMConstNull(LLVMVectorType(i32, 2)) };
	if (sample) {
		auto index = expression(sample);
		if (!index || LLVMTypeOf(index) != i32) {
			return reject("input attachment sample");
		}
		args.push_back(number(unsigned(spv::ImageOperandsMask::Sample)));
		args.push_back(index);
	}
	return native(spv::Op::OpImageRead, result, args);
}

// LLVM folds the image pointer and its load/store into OpImageRead/Write.
Value Stage::image_access(TIntermAggregate *node) {
	auto &seq = node->getSequence();
	bool store = node->getOp() == EOpImageStore;
	if (seq.size() != (store ? 3 : 2)) {
		return reject("image signature");
	}
	auto *image = seq[0]->getAsTyped();
	auto &sampler = image->getType().getSampler();
	if (!sampler.isImage() || sampler.isMultiSample()) {
		return reject("image access");
	}
	auto tex = expression(image);
	auto coord = expression(seq[1]->getAsTyped());
	if (!tex || !coord) {
		return nullptr;
	}
	if (uses_image_variable(image)) {
		if (!store) {
			return native(spv::Op::OpImageRead, type(node->getType()), { tex, coord });
		}
		auto value = expression(seq[2]->getAsTyped());
		return value ? native(spv::Op::OpImageWrite, LLVMVoidTypeInContext(ctx), { tex, coord, value }) : nullptr;
	}
	if (image->getQualifier().coherent) {
		return reject("indirect coherent image");
	}
	Type overloads[] = { LLVMPointerTypeInContext(ctx, 11), LLVMTypeOf(tex), LLVMTypeOf(coord) };
	const char *name = "llvm.spv.resource.getpointer";
	auto get = LLVMGetIntrinsicDeclaration(module, LLVMLookupIntrinsicID(name, strlen(name)), overloads, 3);
	Value inputs[] = { tex, coord };
	auto ptr = LLVMBuildCall2(b, LLVMGlobalGetValueType(get), get, inputs, 2, "");
	if (!store) {
		return LLVMBuildLoad2(b, type(node->getType()), ptr, "");
	}
	auto value = expression(seq[2]->getAsTyped());
	return value ? LLVMBuildStore(b, value, ptr) : nullptr;
}

Value Stage::image_atomic(TIntermAggregate *node) {
	auto &seq = node->getSequence();
	bool compare = node->getOp() == EOpImageAtomicCompSwap;
	auto *image = seq.size() == (compare ? 4u : 3u) ? seq[0]->getAsSymbolNode() : nullptr;
	if (!image || image->isArray() || image->getQualifier().layoutFormat != ElfR32ui) {
		return reject("image atomic type");
	}
	const auto &sampler = image->getType().getSampler();
	if (!sampler.isImage() || sampler.isArrayed() || sampler.isMultiSample() || sampler.type != EbtUint ||
			(sampler.dim != Esd2D && sampler.dim != Esd3D)) {
		return reject("image atomic type");
	}
	auto var = descriptor(image);
	auto coord = expression(seq[1]->getAsTyped());
	auto value = expression(seq[2]->getAsTyped());
	auto replacement = compare ? expression(seq[3]->getAsTyped()) : nullptr;
	if (!var || !coord || !value || LLVMTypeOf(coord) != LLVMVectorType(i32, sampler.dim == Esd2D ? 2 : 3) || LLVMTypeOf(value) != i32 ||
			(compare && (!replacement || LLVMTypeOf(replacement) != i32))) {
		return reject("image atomic operands");
	}
	uses_image_atomics = true;
	const char *name = sampler.dim == Esd2D ? "__spirv_ImageTexelPointer.2d" : "__spirv_ImageTexelPointer.3d";
	auto callee = LLVMGetNamedFunction(module, name);
	if (!callee) {
		Type types[] = { LLVMGlobalGetValueType(var), LLVMTypeOf(coord), i32 };
		callee = LLVMAddFunction(module, name, LLVMFunctionType(LLVMPointerTypeInContext(ctx, 11), types, 3, false));
	}
	// Isolate each image RMW in a straight-line function. LLVM 23 loses
	// the pointer's inferred type across divergent control flow in main.
	unsigned count = compare ? 3 : 2;
	auto label = std::string(image->getName().c_str()) + ".atomic." + std::to_string(node->getOp());
	auto helper = LLVMGetNamedFunction(module, label.c_str());
	if (!helper) {
		Type types[] = { LLVMTypeOf(coord), i32, i32 };
		helper = LLVMAddFunction(module, label.c_str(), LLVMFunctionType(i32, types, count, false));
		LLVMSetLinkage(helper, LLVMInternalLinkage);
		auto saved = LLVMGetInsertBlock(b);
		LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(ctx, helper, "entry"));
		Value args[] = { LLVMBuildLoad2(b, LLVMGlobalGetValueType(var), var, ""), LLVMGetParam(helper, 0), number(0) };
		auto ptr = LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args, 3, "");
		auto previous = atomic(node->getOp(), ptr, LLVMGetParam(helper, 1), compare ? LLVMGetParam(helper, 2) : nullptr, false);
		LLVMBuildRet(b, previous);
		LLVMPositionBuilderAtEnd(b, saved);
	}
	Value operands[] = { coord, value, replacement };
	return LLVMBuildCall2(b, LLVMGlobalGetValueType(helper), helper, operands, count, "");
}

// The descriptor count is an LLVM array dimension. The independent arrayed
// flag on spirv.Image describes layers inside each individual texture.
Value Stage::descriptor(TIntermSymbol *symbol) {
	auto &var = interfaces[symbol->getId()];
	if (var) {
		return var;
	}
	const auto &q = symbol->getQualifier();
	// An unused combined binding has no sample operation for spirv-opt to
	// recognize. Declare the actual combined type for reflection directly.
	const auto &t = symbol->getType();
	auto resource = t.isArray() ? type(t) : image_type(t, q.volatil && q.layoutFormat == ElfR32ui, t.getSampler().isCombined());
	if (!q.hasBinding() || !resource || q.storage != EvqUniform) {
		return reject("descriptor " + std::string(symbol->getType().getCompleteString().c_str()));
	}
	var = LLVMAddGlobalInAddressSpace(module, resource, symbol->getName().c_str(), 2);
	LLVMSetLinkage(var, LLVMInternalLinkage);
	LLVMSetInitializer(var, LLVMGetUndef(resource));
	LLVMSetExternallyInitialized(var, true);
	auto decoration = [&](spv::Decoration d, unsigned value) {
		LLVMMetadataRef pair[] = { LLVMValueAsMetadata(number(unsigned(d))), LLVMValueAsMetadata(number(value)) };
		return LLVMMDNodeInContext2(ctx, pair, 2);
	};
	std::vector<LLVMMetadataRef> decorations{ decoration(spv::Decoration::DescriptorSet, q.hasSet() ? q.layoutSet : 0), decoration(spv::Decoration::Binding, q.layoutBinding) };
	if (q.hasAttachment()) {
		decorations.push_back(decoration(spv::Decoration::InputAttachmentIndex, q.layoutAttachment));
	}
	auto mark = [&](spv::Decoration d) {
		auto tag = LLVMValueAsMetadata(number(unsigned(d)));
		decorations.push_back(LLVMMDNodeInContext2(ctx, &tag, 1));
	};
	if (q.volatil) {
		mark(spv::Decoration::Volatile);
	}
	if (q.coherent || q.volatil) {
		mark(spv::Decoration::Coherent);
	}
	const char key[] = "spirv.Decorations";
	LLVMGlobalSetMetadata(var, LLVMGetMDKindIDInContext(ctx, key, sizeof(key) - 1), LLVMMDNodeInContext2(ctx, decorations.data(), decorations.size()));
	return var;
}

// LLVM's Vulkan sampling intrinsics take separate handles. For a combined
// binding carry the pair through calls until the resource users are inlined.
bool Stage::sampled_pair(TIntermTyped *node, Value &tex, Value &smp, bool need_sampler) {
	auto *image = node;
	TIntermTyped *sampler = nullptr;
	auto *pair = node->getAsAggregate();
	if (pair && pair->getOp() == EOpConstructTextureSampler && pair->getSequence().size() == 2) {
		image = pair->getSequence()[0]->getAsTyped();
		sampler = pair->getSequence()[1]->getAsTyped();
	}
	if (!image || image->getBasicType() != EbtSampler || !image->getType().getSampler().isTexture() ||
			(need_sampler && image->getType().getSampler().isMultiSample()) || !image_type(image->getType())) {
		reject("texture type");
		return false;
	}
	tex = expression(image);
	if (!tex) {
		return false;
	}
	if (sampler) {
		if (sampler->getBasicType() != EbtSampler || !sampler->getType().getSampler().isPureSampler()) {
			reject("sampler type");
			return false;
		}
		smp = expression(sampler);
		return smp != nullptr;
	}
	if (!need_sampler) {
		return true;
	}
	auto *symbol = image->getAsSymbolNode();
	if (!symbol || !symbol->getType().getSampler().isCombined()) {
		reject("combined sampler source");
		return false;
	}
	auto found = sampler_params.find(symbol->getId());
	smp = found == sampler_params.end() ? handle(symbol, sampler_type()) : found->second;
	return smp != nullptr;
}

Value Stage::sample(TIntermAggregate *node) {
	auto &seq = node->getSequence();
	auto op = node->getOp();
	bool fetch = op == EOpTextureFetch || op == EOpTextureFetchOffset;
	bool lod = op == EOpTextureLod || op == EOpTextureLodOffset;
	bool grad = op == EOpTextureGrad || op == EOpTextureGradOffset;
	bool lod_query = op == EOpTextureQueryLod;
	bool gather = op == EOpTextureGather || op == EOpTextureGatherOffset;
	bool project = op == EOpTextureProj;
	bool has_offset = op == EOpTextureOffset || op == EOpTextureFetchOffset || op == EOpTextureLodOffset || op == EOpTextureGradOffset || op == EOpTextureGatherOffset;
	if (seq.size() == 2 && op == EOpTextureQuerySize) {
		return image_query(op, seq[0]->getAsTyped(), node->getVectorSize(), seq[1]->getAsTyped());
	}
	if (seq.size() == 1 && (op == EOpTextureQuerySize || op == EOpTextureQuerySamples || op == EOpTextureQueryLevels)) {
		return image_query(op, seq[0]->getAsTyped(), node->getVectorSize());
	}
	if (seq.size() < 2 || !(fetch || lod || grad || lod_query || gather || project || op == EOpTexture || op == EOpTextureOffset)) {
		return reject("texture operation " + std::to_string(op));
	}
	auto *image = seq[0]->getAsTyped();
	if (!image || image->getBasicType() != EbtSampler) {
		return reject("texture operand");
	}
	auto &info = image->getType().getSampler();
	bool shadow = info.isShadow() && !lod_query;
	uses_gather |= gather;
	fix_image_operands |= has_offset || (fetch && info.isMultiSample());
	unsigned expected = 2 + has_offset + (grad ? 2 : lod || fetch ? 1
																  : 0);
	bool component = gather && seq.size() == expected + 1;
	bool bias = (op == EOpTexture || op == EOpTextureOffset) && seq.size() == expected + 1;
	if (seq.size() != expected + component + bias || (!lod_query && node->getVectorSize() != (shadow && !gather ? 1 : 4)) ||
			(shadow && (grad || bias || lod || (gather && !component)))) {
		return reject("texture signature " + std::to_string(op));
	}
	Value tex = nullptr, smp = nullptr;
	if (!sampled_pair(image, tex, smp, !fetch)) {
		return nullptr;
	}
	auto uv = expression(seq[1]->getAsTyped());
	if (!uv) {
		return nullptr;
	}
	if (lod_query) {
		if (source.getStage() != EShLangFragment) {
			return reject("implicit texture LOD outside a fragment");
		}
		query_lod = optimize_flow;
		fix_image_operands |= query_lod;
		Type types[] = { f32, LLVMTypeOf(tex), LLVMTypeOf(smp), LLVMTypeOf(uv) };
		Value args[] = { tex, smp, uv };
		auto result = LLVMGetUndef(LLVMVectorType(f32, 2));
		const char *names[] = { "llvm.spv.resource.calculate.lod", "llvm.spv.resource.calculate.lod.unclamped" };
		for (unsigned i = 0; i < 2; ++i) {
			auto callee = LLVMGetIntrinsicDeclaration(module, LLVMLookupIntrinsicID(names[i], strlen(names[i])), types, 4);
			auto level = LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args, 3, "");
			result = LLVMBuildInsertElement(b, result, level, number(i), "");
		}
		return result;
	}
	unsigned rank = info.dim == Esd1D ? 1 : info.dim == Esd2D ? 2
															  : 3;
	unsigned width = rank + info.isArrayed();
	Type offset_type = rank == 1 ? i32 : LLVMVectorType(i32, rank);
	auto offset = LLVMConstNull(offset_type);
	if (has_offset) {
		unsigned index = expected - 1 + (gather && shadow);
		offset = expression(seq[index]->getAsTyped());
		if (!offset || LLVMTypeOf(offset) != offset_type || !LLVMIsConstant(offset)) {
			return reject("texture offset");
		}
	}
	if (fetch) {
		auto level = expression(seq[2]->getAsTyped());
		if (!level || LLVMTypeOf(level) != i32) {
			return reject("texel LOD");
		}
		Type overloads[] = { type(node->getType()), LLVMTypeOf(tex), LLVMTypeOf(uv), i32, offset_type };
		const char *name = "llvm.spv.resource.load.level";
		auto load = LLVMGetIntrinsicDeclaration(module, LLVMLookupIntrinsicID(name, strlen(name)), overloads, 5);
		Value inputs[] = { tex, uv, level, offset };
		return LLVMBuildCall2(b, LLVMGlobalGetValueType(load), load, inputs, 4, "");
	}
	Value compare = nullptr;
	if (project || (shadow && !gather)) {
		if (LLVMGetTypeKind(LLVMTypeOf(uv)) != LLVMVectorTypeKind || width > 3) {
			return reject("projected or shadow coordinates");
		}
		unsigned count = LLVMGetVectorSize(LLVMTypeOf(uv));
		// 1D shadow samplers also put the depth reference in component z.
		unsigned depth_lane = width < 2 ? 2 : width;
		if (count < (shadow ? depth_lane + 1 : width) + project) {
			return reject("texture coordinate width");
		}
		if (project) {
			auto divisor = LLVMBuildExtractElement(b, uv, number(count - 1), "");
			uv = LLVMBuildFDiv(b, uv, splat(divisor, count), "");
		}
		if (shadow) {
			compare = LLVMBuildExtractElement(b, uv, number(depth_lane), "");
		}
		Value lanes[] = { number(0), number(1), number(2) };
		uv = width == 1 ? LLVMBuildExtractElement(b, uv, number(0), "") : LLVMBuildShuffleVector(b, uv, LLVMGetUndef(LLVMTypeOf(uv)), LLVMConstVector(lanes, width), "");
	}
	if (LLVMTypeOf(uv) != (width == 1 ? f32 : LLVMVectorType(f32, width))) {
		return reject("texture coordinates");
	}
	Args args = { tex, smp, uv };
	std::vector<Type> types = { type(node->getType()), LLVMTypeOf(tex), LLVMTypeOf(smp), LLVMTypeOf(uv) };
	const char *name = "llvm.spv.resource.sample";
	if (gather) {
		auto channel = component ? expression(seq[shadow ? 2 : expected]->getAsTyped()) : number(0);
		if (!channel || LLVMTypeOf(channel) != (shadow ? f32 : i32)) {
			return reject("gather component");
		}
		args.push_back(channel);
		name = shadow ? "llvm.spv.resource.gather.cmp" : "llvm.spv.resource.gather";
	} else if (shadow) {
		args.push_back(compare);
		name = source.getStage() == EShLangFragment ? "llvm.spv.resource.samplecmp" : "llvm.spv.resource.samplecmplevelzero";
	} else if (grad) {
		for (unsigned i : { 2u, 3u }) {
			auto v = expression(seq[i]->getAsTyped());
			if (!v) {
				return nullptr;
			}
			types.push_back(LLVMTypeOf(v));
			args.push_back(v);
		}
		name = "llvm.spv.resource.samplegrad";
	} else if (lod || bias) {
		auto level = expression(seq[bias ? expected : 2]->getAsTyped());
		if (!level || LLVMTypeOf(level) != f32) {
			return reject("texture level");
		}
		args.push_back(level);
		name = bias ? "llvm.spv.resource.samplebias" : "llvm.spv.resource.samplelevel";
	} else if (source.getStage() != EShLangFragment) {
		// Only fragment shaders have implicit derivatives in the supported modes.
		args.push_back(LLVMConstReal(f32, 0));
		name = "llvm.spv.resource.samplelevel";
	}
	types.push_back(offset_type);
	args.push_back(offset);
	auto id = LLVMLookupIntrinsicID(name, strlen(name));
	if (!id) {
		return reject(name);
	}
	auto callee = LLVMGetIntrinsicDeclaration(module, id, types.data(), types.size());
	return LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args.data(), args.size(), "");
}
} // namespace shader_ir
