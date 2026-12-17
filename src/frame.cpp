// Freestanding bitcode linked into release script objects before LLVM optimization.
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
	// Inline math values through Vector3i and Vector4 through Quaternion.
	// Transform2D (11), AABB and the larger transforms own heap storage.
	constexpr Id mask = 0x000f | 0x07e0 | 0xf000 | (1u << 20);
	return t <= 20 && ((mask >> t) & 1u);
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
	// Color and Quaternion have a nonzero default fourth lane.
	if (base && simple(tag) && tag != 15 && tag != 20) {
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

extern "C" int godot_llvm_rt_iterate(void *, Id, Id, Id, Id);
extern "C" int godot_llvm_rt_range(void *, Id, Id, Id, Id);

using Integer = long long;
static inline Integer integer(const Byte *slot) {
	Integer n;
	__builtin_memcpy(&n, slot + 8, sizeof(n));
	return n;
}

static inline void set_integer(Byte *slot, Integer n) {
	const Id tag = 2;
	__builtin_memcpy(slot, &tag, sizeof(tag));
	__builtin_memcpy(slot + 8, &n, sizeof(n));
}

extern "C" const void *godot_llvm_packed_data(const void *, Integer *);
extern "C" const void *godot_llvm_array_data(const void *, Integer *, Integer *);
extern "C" int godot_llvm_rt_call(void *, Id, Id, Id, const Id *, Id);

// A preheader may run even when the size expression is never reached.
// Only inspect a matching builtin. Discard the borrowed pointer immediately:
// element writes can detach a packed buffer without changing its length.
FRAME_OP Integer godot_llvm_inline_length(const Byte *stack, Id base, Id tag) {
	if (!stack) {
		return -1;
	}
	const Byte *slot = stack + 24ull * (base & 0x0fffffffu);
	if (type(slot) != tag) {
		return -1;
	}
	Integer count, stride;
	if (tag == 28) {
		godot_llvm_array_data(slot, &count, &stride);
	} else {
		godot_llvm_packed_data(slot, &count);
	}
	return count;
}

FRAME_OP int godot_llvm_inline_size(void *frame, Byte *temps, Integer count, Id dst, Id base, Id method) {
	if (temps && count >= 0) {
		Byte *slot = temps + 24ull * (dst & 0x0fffffffu);
		if (type(slot) == 0 || type(slot) == 2) {
			set_integer(slot, count);
			return 0;
		}
	}
	return godot_llvm_rt_call(frame, dst, base, method, nullptr, 0);
}

// Keep the counter separate from the user variable. Both slots must be
// safe to overwrite before advancing, since the fallback retries this step.
FRAME_OP int godot_llvm_inline_iterate(void *frame, Byte *stack, Id base, Id dst, Id expected, Id first) {
	if (stack && !first) {
		Byte *counter = stack + 24ull * (base & 0x0fffffffu);
		Byte *var = stack + 24ull * (dst & 0x0fffffffu);
		if (type(counter + 24) == 2 && type(counter) == 2 && type(var) == 2) {
			Integer i;
			if (__builtin_add_overflow(integer(counter), 1, &i) || i >= integer(counter + 24)) {
				return 0;
			}
			set_integer(counter, i);
			set_integer(var, i);
			return 1;
		}
	}
	return godot_llvm_rt_iterate(frame, base, dst, expected, first);
}

FRAME_OP int godot_llvm_inline_range(void *frame, Byte *stack, Id base, Id dst, Id expected, Id first) {
	if (stack && !first) {
		Byte *counter = stack + 24ull * (base & 0x0fffffffu);
		Byte *var = stack + 24ull * (dst & 0x0fffffffu);
		if (type(counter) == 2 && type(counter + 48) == 2 && type(counter + 72) == 2 && type(var) == 2) {
			const Integer step = integer(counter + 72);
			const Integer limit = integer(counter + 48);
			Integer i;
			if (__builtin_add_overflow(integer(counter), step, &i)) {
				return 0;
			}
			if (step > 0 ? i >= limit : step == 0 || i <= limit) {
				return 0;
			}
			set_integer(counter, i);
			set_integer(var, i);
			return 1;
		}
	}
	return godot_llvm_rt_range(frame, base, dst, expected, first);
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
