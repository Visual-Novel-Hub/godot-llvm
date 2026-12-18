#pragma once

#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"

class EditorExportPreset;

namespace compatibility {
HashMap<String, String> bake(EditorExportPreset &preset, const String &os, const HashSet<String> &paths);
bool translate(const String &source, bool vertex, bool desktop, String &output, String &error);
} // namespace compatibility
