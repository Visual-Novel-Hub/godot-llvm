// Freestanding bitcode linked into release script objects before LLVM O2.
// The template checks Variant size and offsets before providing these bases.
// Only trivial inline payloads are ever modified. See payload.ll for raw copies.
using Byte = unsigned char;
using Id = unsigned;
static_assert(sizeof(Id) == 4);

static inline Id type(const Byte *slot) {
	Id tag;
	__builtin_memcpy(&tag, slot, sizeof(tag));
	return tag;
}

static inline bool simple(Id t) {
	return t <= 3 || t == 5 || t == 9 || t == 12;
}

extern "C" int godot_llvm_rt_assign(void *, Id, Id, Id);
extern "C" int godot_llvm_rt_reset(void *, Id, Id);
extern "C" int godot_llvm_rt_truth(void *, Id);
extern "C" void godot_llvm_inline_copy(Byte *, const Byte *) noexcept;

#define FRAME_OP extern "C" __attribute__((always_inline))
FRAME_OP Byte *godot_llvm_inline_payload(Byte *base, Id offset, Id tag, Id write, Byte *local) {
	if (!base) {
		return nullptr;
	}
	Byte *slot = base + 24ull * offset;
	if (local && type(local)) {
		slot = local;
	}
	const Id old = type(slot);
	if (tag == 0) {
		return simple(old) ? slot : nullptr;
	}
	if (tag & 256) {
		return old == 0 || old == (tag & 255) ? slot : nullptr;
	}
	if (old != tag && !(write && old == 0)) {
		return nullptr;
	}
	if (write) {
		if (local) {
			slot = local;
		}
		__builtin_memcpy(slot, &tag, sizeof(tag));
	}
	return slot + 8;
}

// This local is private to the generated function. Zero means the Godot
// slot is authoritative. A live local always has a preflighted destination.
FRAME_OP void godot_llvm_inline_publish(Byte *base, Id index, Byte *local) {
	const Id tag = type(local);
	if (tag) {
		Byte *slot = base + 24ull * index;
		__builtin_memcpy(slot, &tag, sizeof(tag));
		// Keep this copy splittable by SROA so loop values stay in registers.
		__builtin_memcpy(slot + 8, local + 8, 16);
		__builtin_memset(local, 0, sizeof(tag));
	}
}

FRAME_OP int godot_llvm_inline_assign(void *frame, Byte *dst_base, Byte *src_base, Id dst, Id src, Id expected) {
	if (dst_base && src_base) {
		Byte *to = dst_base + 24ull * (dst & 0x0fffffffu);
		const Byte *from = src_base + 24ull * (src & 0x0fffffffu);
		const Id tag = type(from);
		if ((!expected || expected == tag) && simple(tag) && simple(type(to))) {
			if (to != from) {
				__builtin_memcpy(to, &tag, sizeof(tag));
				godot_llvm_inline_copy(to + 8, from + 8);
			}
			return 0;
		}
	}
	return godot_llvm_rt_assign(frame, dst, src, expected);
}

FRAME_OP int godot_llvm_inline_reset(void *frame, Byte *base, Id dst, Id tag) {
	if (base && simple(tag)) {
		Byte *to = base + 24ull * (dst & 0x0fffffffu);
		if (simple(type(to))) {
			__builtin_memcpy(to, &tag, sizeof(tag));
			if (tag) {
				__builtin_memset(to + 8, 0, 16);
			}
			return 0;
		}
	}
	return godot_llvm_rt_reset(frame, dst, tag);
}

FRAME_OP int godot_llvm_inline_truth(void *frame, Byte *base, Id src) {
	if (base) {
		const Byte *value = base + 24ull * (src & 0x0fffffffu);
		if (type(value) == 1) {
			return value[8] != 0;
		}
	}
	return godot_llvm_rt_truth(frame, src);
}

// Immutable int -> int dictionaries. The exporter inserts into aligned
// groups in the same triangular probe order. No tombstones or resizing.
using Word = unsigned long long;
using Group = Byte __attribute__((ext_vector_type(16)));
using Mask = bool __attribute__((ext_vector_type(16)));
FRAME_OP const Byte *godot_llvm_inline_lookup(const Byte *table, Id capacity, Word key) {
	Word hash = (key ^ (key >> 32)) * 0xd6e8feb86659fd93ULL;
	hash ^= hash >> 32;
	const Byte fingerprint = hash & 127;
	const Id mask = capacity / 16 - 1;
	Id group = (hash >> 7) & mask;
	for (Id step = 1; step <= mask + 1; ++step) {
		const Id offset = group * 16;
		Group tags;
		__builtin_memcpy(&tags, table + offset, 16);
		unsigned matches = __builtin_bit_cast(unsigned short, __builtin_convertvector(tags == fingerprint, Mask));
		while (matches) {
			const Id index = offset + __builtin_ctz(matches);
			Word stored;
			__builtin_memcpy(&stored, table + capacity + index * 8, 8);
			if (stored == key) {
				return table + capacity * 9 + index * 8;
			}
			matches &= matches - 1;
		}
		if (__builtin_reduce_max(tags) == 128) {
			break;
		}
		group = (group + step) & mask;
	}
	return nullptr;
}
