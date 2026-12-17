#define SPV_ENABLE_UTILITY_CODE
#include "stage.h"

namespace shader_ir {
using spv::Op;
using Words = std::vector<uint32_t>;

// LLVM 23's oldest Vulkan target emits 1.4. Lower the optimized module,
// including instructions introduced by SPIRV-Tools, before Vulkan 1.1 validation.
bool Stage::lower_spirv13(Words &words) {
	std::set<unsigned> io, signed_images;
	std::unordered_map<unsigned, unsigned> types, vectors, constants;
	std::unordered_map<unsigned, size_t> arrays;
	std::map<unsigned, unsigned> bool_vectors;
	unsigned boolean_type = 0, signed_type = 0, signed_vec4 = 0;
	size_t signed_decl = 0, first_image = words.size();
	size_t functions = words.size();
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		auto op = Op(words[i] & 0xffff);
		bool result, typed;
		spv::HasResultAndType(op, &result, &typed);
		if (typed && n >= 3) {
			types[words[i + 2]] = words[i + 1];
		}
		if (op == Op::OpVariable && n >= 4) {
			auto storage = spv::StorageClass(words[i + 3]);
			if (storage == spv::StorageClass::Input || storage == spv::StorageClass::Output) {
				io.insert(words[i + 2]);
			}
		} else if (op == Op::OpTypeInt && n == 4 && words[i + 2] == 32 && words[i + 3] == 1) {
			signed_type = words[i + 1];
			signed_decl = i;
		} else if (op == Op::OpTypeImage && n >= 9 && words[i + 8] >= unsigned(spv::ImageFormat::Rgba32i) && words[i + 8] <= unsigned(spv::ImageFormat::R8i)) {
			signed_images.insert(words[i + 1]);
			first_image = std::min(first_image, i);
		} else if (op == Op::OpTypeBool && n == 2) {
			boolean_type = words[i + 1];
		} else if (op == Op::OpTypeVector && n == 4) {
			vectors[words[i + 1]] = words[i + 3];
			if (words[i + 2] == signed_type && words[i + 3] == 4) {
				signed_vec4 = words[i + 1];
			} else if (words[i + 2] == boolean_type) {
				bool_vectors[words[i + 3]] = words[i + 1];
			}
		} else if (op == Op::OpTypeArray && n == 4) {
			arrays[words[i + 1]] = i;
		} else if (op == Op::OpConstant && n == 4) {
			constants[words[i + 2]] = words[i + 3];
		} else if (op == Op::OpFunction && functions == words.size()) {
			functions = i;
		}
		i += n;
	}

	Words out(words.begin(), words.begin() + 5), declarations;
	out[1] = EShTargetSpv_1_3;
	size_t insert_types = 0;
	for (size_t i = 5; i < words.size();) {
		auto n = words[i] >> 16;
		auto op = Op(words[i] & 0xffff);
		if (i == functions) {
			insert_types = out.size();
		}
		if (op == Op::OpEntryPoint && n >= 4) {
			// Before 1.4 the interface must contain only inputs and outputs.
			size_t start = out.size(), j = i + 3;
			while (j < i + n && (words[j++] & 0xff000000u)) {
			}
			out.insert(out.end(), words.begin() + i, words.begin() + j);
			for (; j < i + n; ++j) {
				if (io.count(words[j])) {
					out.push_back(words[j]);
				}
			}
			out[start] = ((out.size() - start) << 16) | unsigned(op);
		} else if (op == Op::OpSelect && n == 6 && vectors.count(words[i + 1]) && types[words[i + 3]] == boolean_type) {
			// Vector selects require one boolean per lane.
			unsigned count = vectors.at(words[i + 1]);
			auto &type = bool_vectors[count];
			if (!type) {
				type = out[3]++;
				declarations.insert(declarations.end(), { (4u << 16) | unsigned(Op::OpTypeVector), type, boolean_type, count });
			}
			unsigned splat = out[3]++;
			out.insert(out.end(), { ((3 + count) << 16) | unsigned(Op::OpCompositeConstruct), type, splat });
			out.insert(out.end(), count, words[i + 3]);
			out.insert(out.end(), { words[i], words[i + 1], words[i + 2], splat, words[i + 4], words[i + 5] });
		} else if (op == Op::OpCopyLogical && n == 4) {
			// ArrayStride can give block arrays distinct type IDs at every
			// dimension. Extract with the source type and reconstruct each
			// differing array with its destination type, even without DCE.
			unsigned budget = 4096;
			auto copy_array = [&](auto &self, unsigned dst, unsigned src, unsigned value, unsigned id, unsigned depth) -> bool {
				auto to = arrays.find(dst), from = arrays.find(src);
				if (depth == 0 || to == arrays.end() || from == arrays.end()) {
					return false;
				}
				unsigned count = constants[words[to->second + 3]];
				if (!count || count > budget || count != constants[words[from->second + 3]]) {
					return false;
				}
				budget -= count;
				unsigned element = words[from->second + 2], target = words[to->second + 2];
				unsigned first = out[3];
				out[3] += count;
				for (unsigned j = 0; j < count; ++j) {
					unsigned part = element == target ? first + j : out[3]++;
					out.insert(out.end(), { (5u << 16) | unsigned(Op::OpCompositeExtract), element, part, value, j });
					if (element != target && !self(self, target, element, part, first + j, depth - 1)) {
						return false;
					}
				}
				out.insert(out.end(), { ((3 + count) << 16) | unsigned(Op::OpCompositeConstruct), dst, id });
				for (unsigned j = 0; j < count; ++j) {
					out.push_back(first + j);
				}
				return true;
			};
			if (!copy_array(copy_array, words[i + 1], types[words[i + 3]], words[i + 3], words[i + 2], 32)) {
				return false;
			}
		} else if (op == Op::OpTypeImage && n >= 9 && signed_images.count(words[i + 1])) {
			// Without SignExtend the sampled type must match the signed format.
			if (i == first_image && (!signed_type || signed_decl > i)) {
				if (!signed_type) {
					signed_type = out[3]++;
				}
				out.insert(out.end(), { (4u << 16) | unsigned(Op::OpTypeInt), signed_type, 32, 1 });
			}
			words[i + 2] = signed_type;
			out.insert(out.end(), words.begin() + i, words.begin() + i + n);
		} else if (i == signed_decl && i > first_image) {
			// The declaration was moved before the first image.
		} else if ((op == Op::OpImageRead && n >= 5) || (op == Op::OpImageWrite && n >= 4)) {
			// Keep LLVM's signless values everywhere except at the image boundary.
			bool read = op == Op::OpImageRead;
			unsigned mask = read ? 5 : 4;
			if (n > mask) {
				words[i + mask] &= ~unsigned(spv::ImageOperandsMask::SignExtend | spv::ImageOperandsMask::ZeroExtend);
			}
			if (signed_images.count(types[words[i + (read ? 3 : 1)]])) {
				if (!signed_vec4) {
					signed_vec4 = out[3]++;
					declarations.insert(declarations.end(), { (4u << 16) | unsigned(Op::OpTypeVector), signed_vec4, signed_type, 4 });
				}
				unsigned temp = out[3]++;
				if (read) {
					out.insert(out.end(), { words[i], signed_vec4, temp });
					out.insert(out.end(), words.begin() + i + 3, words.begin() + i + n);
					out.insert(out.end(), { (4u << 16) | unsigned(Op::OpBitcast), words[i + 1], words[i + 2], temp });
				} else {
					out.insert(out.end(), { (4u << 16) | unsigned(Op::OpBitcast), signed_vec4, temp, words[i + 3] });
					words[i + 3] = temp;
					out.insert(out.end(), words.begin() + i, words.begin() + i + n);
				}
			} else {
				out.insert(out.end(), words.begin() + i, words.begin() + i + n);
			}
		} else {
			out.insert(out.end(), words.begin() + i, words.begin() + i + n);
		}
		i += n;
	}
	if (!insert_types) {
		return false;
	}
	out.insert(out.begin() + insert_types, declarations.begin(), declarations.end());
	words.swap(out);
	return true;
}
} // namespace shader_ir
