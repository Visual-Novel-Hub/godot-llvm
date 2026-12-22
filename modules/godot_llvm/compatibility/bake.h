#pragma once

#include "core/string/ustring.h"
#include "core/templates/hash_set.h"
#include "core/templates/vector.h"

class EditorExportPreset;

namespace compatibility {
extern const char *const FILE_PATH;
// Returns the contents of FILE_PATH. The result is empty if there is nothing to bake.
Vector<uint8_t> bake(EditorExportPreset &preset, const String &os, const HashSet<String> &paths);
bool translate(const String &source, bool vertex, bool desktop, String &output, String &error);
} // namespace compatibility
