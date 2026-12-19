#pragma once

// Shared by the freestanding frame bitcode and the linked Godot runtime.
// Match src/dictionary.rs: immutable groups, 7-bit fingerprints, no tombstones.
namespace GodotLLVM::Swiss {
using Byte = unsigned char;
using Id = unsigned;
using Word = unsigned long long;
constexpr Id WIDTH = 16;
constexpr Byte EMPTY = 128;

inline Id integer_hash(Word key) {
	Word hash = (key ^ (key >> 32)) * 0xd6e8feb86659fd93ULL;
	return Id(hash ^ (hash >> 32));
}

// A StringName already has a cached hash. Use four of its bits to prefer a
// lane within the initial group, so most calls need only a pointer check.
inline Id home(Id capacity, Id hash) {
	return (hash >> 3) & (capacity - 1);
}

struct Probe {
	Id mask;
	Id group;
	Id step = 0;
	Byte tag;

	Probe(Id capacity, Id hash) {
		mask = capacity / WIDTH - 1;
		group = (hash >> 7) & mask;
		tag = hash & 127;
	}

	Id offset() const { return group * WIDTH; }
	bool advance() {
		group = (group + ++step) & mask;
		return step <= mask;
	}
};

#if defined(__clang__) && __clang_major__ >= 16
using Group = Byte __attribute__((ext_vector_type(16)));
using Mask = bool __attribute__((ext_vector_type(16)));

inline Id matches(const Byte *tags, Byte tag) {
	Group group;
	__builtin_memcpy(&group, tags, WIDTH);
	return __builtin_bit_cast(unsigned short, __builtin_convertvector(group == tag, Mask));
}
#else
inline Id matches(const Byte *tags, Byte tag) {
	Id mask = 0;
	for (Id i = 0; i < WIDTH; ++i) {
		mask |= Id(tags[i] == tag) << i;
	}
	return mask;
}
#endif

inline Id first(Id bits) {
#if defined(__clang__) || defined(__GNUC__)
	return __builtin_ctz(bits);
#else
	Id lane = 0;
	while (!(bits & 1)) {
		bits >>= 1;
		++lane;
	}
	return lane;
#endif
}

// The caller owns the payload layout. Capacity is a power of two >= WIDTH
// and also serves as the miss sentinel.
template <typename Key, typename KeyAt>
inline Id find(const Byte *tags, Id capacity, Id hash, Key key, KeyAt key_at) {
	Probe probe(capacity, hash);
	do {
		const Id offset = probe.offset();
		Id bits = matches(tags + offset, probe.tag);
		while (bits) {
			const Id index = offset + first(bits);
			if (key_at(index) == key) {
				return index;
			}
			bits &= bits - 1;
		}
		if (matches(tags + offset, EMPTY)) {
			break;
		}
	} while (probe.advance());
	return capacity;
}

// Only used while constructing a table with unique keys at load time.
inline Id insert(Byte *tags, Id capacity, Id hash) {
	Probe probe(capacity, hash);
	const Id preferred = home(capacity, hash);
	if (tags[preferred] == EMPTY) {
		tags[preferred] = probe.tag;
		return preferred;
	}
	do {
		const Id offset = probe.offset();
		if (const Id empty = matches(tags + offset, EMPTY)) {
			const Id index = offset + first(empty);
			tags[index] = probe.tag;
			return index;
		}
	} while (probe.advance());
	return capacity;
}
} // namespace GodotLLVM::Swiss
