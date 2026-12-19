#include "../modules/godot_llvm/swiss.h"

#include <cassert>

int main() {
	using namespace GodotLLVM::Swiss;
	constexpr Id capacity = 64;
	Byte tags[capacity];
	for (Byte &tag : tags) {
		tag = EMPTY;
	}
	Id keys[capacity] = {};
	// Force every key into the last group with exactly the same fingerprint.
	// The probe must wrap and visit groups 3, 0, 2 and 1 in that order.
	constexpr Id hash = (3 << 7) | 127;
	constexpr Id groups[] = { 3, 0, 2, 1 };
	auto lookup = [&](Id key) {
		return find(tags, capacity, hash, key, [&](Id i) { return keys[i]; });
	};
	for (Id i = 0; i < capacity; ++i) {
		assert(lookup(i + 1) == capacity);
		const Id index = insert(tags, capacity, hash);
		assert(index / WIDTH == groups[i / WIDTH]);
		assert(i || index == home(capacity, hash));
		keys[index] = i + 1;
		assert(lookup(i + 1) == index);
	}
	for (Id i = 0; i < capacity; ++i) {
		assert(lookup(keys[i]) == i);
	}
	assert(lookup(0) == capacity);
	assert(insert(tags, capacity, hash) == capacity);
}
