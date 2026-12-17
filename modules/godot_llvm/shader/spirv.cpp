#include "stage.h"

#include <cstring>
#include <spirv.hpp11>

namespace shader_ir {
using spv::Op;
using Words = std::vector<uint32_t>;

// LLVM sometimes rebuilds constant byte offsets as 64-bit access-chain
// indices. Replace only the index operands that fit, leaving all other
// uses intact. Dead-code elimination can then discard the wide constants.
bool Stage::narrow_indices(Words &words) {
	unsigned wide = 0, narrow = 0;
	std::unordered_map<unsigned, unsigned> values, constants;
	Words extra;
	size_t functions = words.size();
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpTypeInt && n == 4 && !words[i + 3]) {
			if (words[i + 2] == 64) {
				wide = words[i + 1];
			} else if (words[i + 2] == 32) {
				narrow = words[i + 1];
			}
		} else if (op == Op::OpConstant && n == 5 && words[i + 1] == wide && !words[i + 4] && words[i + 3] <= INT32_MAX) {
			values[words[i + 2]] = words[i + 3];
		} else if (op == Op::OpConstant && n == 4 && words[i + 1] == narrow) {
			constants[words[i + 3]] = words[i + 2];
		} else if (op == Op::OpFunction && functions == words.size()) {
			functions = i;
			if (values.empty()) {
				return true;
			}
		} else if (op == Op::OpAccessChain || op == Op::OpInBoundsAccessChain) {
			for (unsigned j = 4; j < n; ++j) {
				auto found = values.find(words[i + j]);
				if (found == values.end()) {
					continue;
				}
				if (!narrow) {
					narrow = words[3]++;
					extra.insert(extra.end(), { (4u << 16) | unsigned(Op::OpTypeInt), narrow, 32, 0 });
				}
				auto &id = constants[found->second];
				if (!id) {
					id = words[3]++;
					extra.insert(extra.end(), { (4u << 16) | unsigned(Op::OpConstant), narrow, id, found->second });
				}
				words[i + j] = id;
			}
		}
		i += n;
	}
	words.insert(words.begin() + functions, extra.begin(), extra.end());
	return true;
}

// LLVM's binding strings use bytes. Even when the strings and all wide
// indices disappear, SPIRV-Tools leaves their arithmetic capabilities.
// Storage-only GLSL extensions also don't imply narrow arithmetic.
bool Stage::finalize_capabilities(Words &words) const {
	using spv::Capability;
	bool byte = false, wide = false;
	size_t end = 5;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpCapability && n == 2 && i == end) {
			end += n;
		} else if (op == Op::OpTypeInt && n == 4) {
			byte |= words[i + 2] == 8;
			wide |= words[i + 2] == 64;
		} else if (op == Op::OpFunction) {
			break;
		}
		i += n;
	}
	const auto &extensions = source.getRequestedExtensions();
	auto storage_only = [&](const char *storage, const char *arithmetic) {
		return !storage_caps.empty() && extensions.count(storage) && !extensions.count(arithmetic) &&
				!extensions.count("GL_EXT_shader_explicit_arithmetic_types");
	};
	Words caps;
	auto add = [&](Capability cap) {
		caps.insert(caps.end(), { (2u << 16) | unsigned(Op::OpCapability), unsigned(cap) });
	};
	for (size_t i = 5; i < end; i += 2) {
		auto cap = Capability(words[i + 1]);
		if ((cap == Capability::Int64 && !wide) ||
				(cap == Capability::Int8 && (!byte || storage_only("GL_EXT_shader_8bit_storage", "GL_EXT_shader_explicit_arithmetic_types_int8"))) ||
				(cap == Capability::Int16 && storage_only("GL_EXT_shader_16bit_storage", "GL_EXT_shader_explicit_arithmetic_types_int16")) ||
				(cap == Capability::Float16 && storage_only("GL_EXT_shader_16bit_storage", "GL_EXT_shader_explicit_arithmetic_types_float16")) ||
				storage_caps.count(cap)) {
			continue;
		}
		add(cap);
	}
	for (auto cap : storage_caps) {
		add(cap);
	}
	words.erase(words.begin() + 5, words.begin() + end);
	words.insert(words.begin() + 5, caps.begin(), caps.end());
	return true;
}

// Each of LLVM's scalar LOD intrinsics emits a two-component query
// followed by an extract. Reuse the first query for the other component
// only within a basic block, on the same descriptors and coordinates.
// SPIRV-Tools can then remove the unused query and handle loads.
struct LodQueries {
	std::unordered_map<unsigned, unsigned> loads, aliases;
	std::unordered_map<unsigned, std::pair<unsigned, unsigned>> sampled;
	std::map<std::tuple<unsigned, unsigned, unsigned>, unsigned> queries;

	void visit(Op op, unsigned *w, unsigned n) {
		if (op == Op::OpLabel) {
			loads.clear();
			sampled.clear();
			queries.clear();
			aliases.clear();
		} else if (op == Op::OpLoad && n == 4) {
			loads.emplace(w[2], w[3]);
		} else if (op == Op::OpSampledImage && n == 5 && loads.count(w[3]) && loads.count(w[4])) {
			sampled[w[2]] = { loads.at(w[3]), loads.at(w[4]) };
		} else if (op == Op::OpImageQueryLod && n == 5 && sampled.count(w[3])) {
			auto [texture, sampler] = sampled.at(w[3]);
			auto [first, fresh] = queries.emplace(std::make_tuple(texture, sampler, w[4]), w[2]);
			if (!fresh) {
				aliases.emplace(w[2], first->second);
			}
		} else if (op == Op::OpCompositeExtract && n == 5 && aliases.count(w[3])) {
			w[3] = aliases.at(w[3]);
		}
	}
};

// LLVM has signless integers and emits unsigned constants for image offsets.
// SPIRV-Cross passes them straight to Metal, whose texture methods require
// signed offsets. Clone just these constants, keeping shared indices intact.
bool Stage::legalize_images(Words &words) {
	LodQueries lod;
	std::unordered_map<unsigned, size_t> constants;
	std::unordered_map<unsigned, unsigned> signed_ids, vectors;
	std::set<unsigned> multisampled, ms_images;
	unsigned integer = 0;
	size_t functions = words.size();
	Words extra;
	auto declare = [&](Op op, unsigned id, unsigned a, unsigned b) {
		extra.insert(extra.end(), { (4u << 16) | unsigned(op), id, a, b });
	};
	auto signed_offset = [&](auto &self, unsigned id) -> unsigned {
		if (signed_ids.count(id)) {
			return signed_ids.at(id);
		}
		if (!constants.count(id)) {
			return 0;
		}
		if (!integer) {
			integer = words[3]++;
			declare(Op::OpTypeInt, integer, 32, 1);
		}
		size_t i = constants.at(id);
		auto result = words[3]++;
		if (Op(words[i] & 0xffff) == Op::OpConstant) {
			declare(Op::OpConstant, integer, result, words[i + 3]);
		} else {
			unsigned count = (words[i] >> 16) - 3;
			if (!vectors.count(count)) {
				vectors[count] = words[3]++;
				declare(Op::OpTypeVector, vectors.at(count), integer, count);
			}
			Words composite{ words[i], vectors.at(count), result };
			for (unsigned j = 0; j < count; ++j) {
				auto lane = words[i + 3 + j];
				if (!constants.count(lane) || Op(words[constants.at(lane)] & 0xffff) != Op::OpConstant) {
					return 0;
				}
				composite.push_back(self(self, lane));
			}
			extra.insert(extra.end(), composite.begin(), composite.end());
		}
		signed_ids[id] = result;
		return result;
	};
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = Op(words[i] & 0xffff);
		if (query_lod) {
			lod.visit(op, words.data() + i, n);
		}
		if (op == Op::OpTypeInt && n == 4 && words[i + 2] == 32 && words[i + 3] == 1) {
			integer = words[i + 1];
		} else if (op == Op::OpTypeVector && n == 4 && words[i + 2] == integer) {
			vectors[words[i + 3]] = words[i + 1];
		} else if ((op == Op::OpConstant && n == 4) || (op == Op::OpConstantComposite && n >= 5 && n <= 6)) {
			constants[words[i + 2]] = i;
		} else if (op == Op::OpFunction && functions == words.size()) {
			functions = i;
		} else if (op == Op::OpTypeImage && n >= 9 && words[i + 6] == 1) {
			multisampled.insert(words[i + 1]);
		} else if (op == Op::OpLoad && n >= 4 && multisampled.count(words[i + 1])) {
			ms_images.insert(words[i + 2]);
		} else if (op >= Op::OpImageSampleImplicitLod && op <= Op::OpImageDrefGather && n >= 6) {
			bool dref = op == Op::OpImageSampleDrefImplicitLod || op == Op::OpImageSampleDrefExplicitLod;
			unsigned mask = dref || op == Op::OpImageGather || op == Op::OpImageDrefGather ? 6 : 5;
			if (n > mask) {
				auto &flags = words[i + mask];
				// For MS fetches the last integer is a sample index. LLVM 23
				// uses the Lod operand for every resource.load.level call.
				if (op == Op::OpImageFetch && ms_images.count(words[i + 3]) && (flags & unsigned(spv::ImageOperandsMask::Lod))) {
					flags = (flags & ~unsigned(spv::ImageOperandsMask::Lod)) | unsigned(spv::ImageOperandsMask::Sample);
				}
				if (flags & unsigned(spv::ImageOperandsMask::ConstOffset)) {
					// The frontend never requests operands after ConstOffset.
					auto &offset = words[i + n - 1];
					offset = signed_offset(signed_offset, offset);
					if (!offset) {
						return false;
					}
				}
			}
		}
		i += n;
	}
	words.insert(words.begin() + functions, extra.begin(), extra.end());
	return true;
}

// VulkanBuffer wraps its payload in a single-member Block. When the payload
// itself ends with a runtime array, Vulkan requires that payload to be the
// outermost Block. Keep its original member decorations and remove the extra
// zero-index step emitted by resource.getbasepointer.
bool Stage::flatten_storage_blocks(Words &words) {
	std::set<unsigned> arrays, payloads, blocks, zero;
	std::unordered_map<unsigned, unsigned> wrappers, pointers, bases;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpDecorate && n == 3 && words[i + 2] == unsigned(spv::Decoration::Block)) {
			blocks.insert(words[i + 1]);
		} else if (op == Op::OpConstant && n == 4 && !words[i + 3]) {
			zero.insert(words[i + 2]);
		} else if (op == Op::OpTypeRuntimeArray && n == 3) {
			arrays.insert(words[i + 1]);
		} else if (op == Op::OpTypeStruct && n >= 3) {
			auto id = words[i + 1];
			if (n > 3 && arrays.count(words[i + n - 1]) && !blocks.count(id)) {
				payloads.insert(id);
			} else if (n == 3 && blocks.count(id) && payloads.count(words[i + 2])) {
				wrappers[id] = words[i + 2];
			}
		} else if (op == Op::OpTypePointer && n == 4 && words[i + 2] == unsigned(spv::StorageClass::StorageBuffer)) {
			pointers[words[i + 1]] = words[i + 3];
		} else if ((op == Op::OpVariable || op == Op::OpCopyObject) && n >= 4 && wrappers.count(pointers[words[i + 1]])) {
			bases[words[i + 2]] = words[i + 1];
		}
		i += n;
	}
	if (wrappers.empty()) {
		return true;
	}
	Words result(words.begin(), words.begin() + 5);
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpAccessChain && n >= 5 && bases.count(words[i + 3])) {
			auto ptr = bases.at(words[i + 3]);
			if (n != 5 || !zero.count(words[i + 4]) || pointers[words[i + 1]] != wrappers.at(pointers.at(ptr))) {
				return false;
			}
			result.insert(result.end(), { (4u << 16) | unsigned(Op::OpCopyObject), ptr, words[i + 2], words[i + 3] });
		} else if (n >= 2 && wrappers.count(words[i + 1]) && (op == Op::OpTypeStruct || op == Op::OpMemberDecorate || op == Op::OpName)) {
			// The wrapper has no fields or names of its own to preserve.
		} else {
			if (op == Op::OpTypePointer && n == 4 && wrappers.count(words[i + 3])) {
				words[i + 3] = wrappers.at(words[i + 3]);
			} else if (op == Op::OpDecorate && n >= 3 && wrappers.count(words[i + 1])) {
				words[i + 1] = wrappers.at(words[i + 1]);
			}
			result.insert(result.end(), words.begin() + i, words.begin() + i + n);
		}
		i += n;
	}
	words.swap(result);
	return true;
}

// LLVM 23 emits the atomic RMW but leaves __spirv_ImageTexelPointer as an
// import in the Vulkan environment. Resolve this one builtin and specialize
// the pointer's storage class and the corresponding memory semantics.
bool Stage::legalize_texel_pointer(Words &words) {
	constexpr char name2d[] = "__spirv_ImageTexelPointer.2d";
	constexpr char name3d[] = "__spirv_ImageTexelPointer.3d";
	std::set<unsigned> builtins;
	unsigned integer = 0;
	std::unordered_map<unsigned, unsigned> images;
	std::set<unsigned> pointers;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpDecorate && n >= 4 && words[i + 2] == unsigned(spv::Decoration::LinkageAttributes)) {
			auto *name = words.data() + i + 3;
			if ((n - 4) * 4 < sizeof(name2d) || (memcmp(name, name2d, sizeof(name2d)) && memcmp(name, name3d, sizeof(name3d))) ||
					words[i + n - 1] != unsigned(spv::LinkageType::Import)) {
				return false;
			}
			builtins.insert(words[i + 1]);
		} else if (op == Op::OpTypeInt && n == 4 && words[i + 2] == 32 && !words[i + 3]) {
			integer = words[i + 1];
		} else if (op == Op::OpLoad && n == 4) {
			images[words[i + 2]] = words[i + 3];
		}
		i += n;
	}
	if (builtins.empty() || !integer) {
		return false;
	}
	unsigned pointer = words[3]++, semantics = words[3]++;
	constexpr unsigned image = unsigned(spv::MemorySemanticsMask::ImageMemory);
	Words result(words.begin(), words.begin() + 5);
	bool declaration = false, emitted = false;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		auto op = Op(words[i] & 0xffff);
		if (op == Op::OpFunction && n == 5) {
			if (!emitted) {
				result.insert(result.end(), { (4u << 16) | unsigned(Op::OpTypePointer), pointer, unsigned(spv::StorageClass::Image), integer });
				result.insert(result.end(), { (4u << 16) | unsigned(Op::OpConstant), integer, semantics, image | unsigned(spv::MemorySemanticsMask::AcquireRelease) });
				emitted = true;
			}
			declaration = builtins.count(words[i + 2]);
		}
		if (declaration) {
			if (op != Op::OpFunction && op != Op::OpFunctionParameter && op != Op::OpFunctionEnd) {
				return false;
			}
			declaration = op != Op::OpFunctionEnd;
		} else if (op == Op::OpFunctionCall && n == 7 && builtins.count(words[i + 3])) {
			if (!images.count(words[i + 4])) {
				return false;
			}
			pointers.insert(words[i + 2]);
			result.insert(result.end(), { (6u << 16) | unsigned(Op::OpImageTexelPointer), pointer, words[i + 2], images.at(words[i + 4]), words[i + 5], words[i + 6] });
		} else if (n == 7 && (op == Op::OpAtomicExchange || (op >= Op::OpAtomicIAdd && op <= Op::OpAtomicXor)) && pointers.count(words[i + 3])) {
			words[i + 5] = semantics;
			result.insert(result.end(), words.begin() + i, words.begin() + i + n);
		} else if (!(op == Op::OpCapability && n == 2 && words[i + 1] == unsigned(spv::Capability::Linkage)) &&
				!((op == Op::OpName || op == Op::OpDecorate) && n >= 2 && builtins.count(words[i + 1]))) {
			result.insert(result.end(), words.begin() + i, words.begin() + i + n);
		}
		i += n;
	}
	words.swap(result);
	return !pointers.empty();
}
} // namespace shader_ir
