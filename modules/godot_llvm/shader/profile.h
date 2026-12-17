#pragma once

#include "core/string/ustring.h"

#include <map>
#include <vector>

namespace shader_profile {
struct Options {
	int level;
	int math;
	bool enabled;
	bool lto;
	bool training;
	String output;
	String digest;
	String error;
	std::map<String, int64_t> binds;

	Options();
};

const Options &options();
void record_stage(const String &key, const std::vector<uint32_t> &words);
} // namespace shader_profile
