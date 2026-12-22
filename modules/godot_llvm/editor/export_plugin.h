#pragma once

#include "editor/export/editor_export_plugin.h"

class AotExportPlugin : public EditorExportPlugin {
	GDCLASS(AotExportPlugin, EditorExportPlugin);

	Error status = OK;
	// Where the compiled scripts of this export go.
	enum Output { VM, LIBRARY, TEMPLATE } output = VM;
	Error compile_targets(const HashSet<String> &p_features, bool p_debug, const HashSet<String> &p_paths);

protected:
	virtual void _export_begin(const HashSet<String> &p_features, bool p_debug, const String &p_path, int p_flags) override;
	virtual Error _export_paths(const HashSet<String> &p_features, bool p_debug, HashSet<String> &r_paths) override;
	virtual Error _get_export_begin_error() const override { return status; }
	virtual void _export_end() override { status = OK; }
	virtual void _get_export_options(const Ref<EditorExportPlatform> &p_platform, List<EditorExportPlatform::ExportOption> *r_options) const override;

public:
	static constexpr const char *SETTING_ENABLED = "godot_llvm/export/enabled";
	static constexpr const char *SETTING_GENERATED_DIRECTORY = "godot_llvm/export/generated_directory";

	virtual String get_name() const override { return "godot-llvm"; }
};
