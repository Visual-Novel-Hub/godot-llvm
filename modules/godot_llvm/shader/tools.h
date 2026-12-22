#pragma once

#include "core/io/file_access.h"

#include <string>
#include <vector>

namespace shader_tools {
// Release editors ship the tools next to their executable. Local builds use the
// path that SCons found.
String locate(const char *built);

// A single compilation owns the scratch files, even when some steps hit the cache.
struct Tools {
	std::string &error;
	unsigned version;
	Ref<FileAccess> input, output;

	Tools(std::string &reason, unsigned target) : error(reason), version(target) {}
	bool run(const String &tool, const List<String> &options, const uint8_t *bytes, size_t size, std::vector<uint32_t> *result = nullptr);

private:
	bool invoke(const String &tool, const List<String> &options, const uint8_t *bytes, size_t size, std::vector<uint32_t> *result);
};
} // namespace shader_tools
