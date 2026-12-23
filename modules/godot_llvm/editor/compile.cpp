#include "compile.h"
#include "generator.h"
#include "library.h"
#include "../metadata.h"

#include "core/io/dir_access.h"
#include "core/os/os.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "editor/file_system/editor_file_system.h"
#include "modules/gdscript/gdscript_cache.h"

#include <algorithm>
#include <memory>

namespace {
struct Sources {
	HashMap<String, Ref<GDScript>> scripts;
	HashSet<ObjectID> seen;

	// Resource storage also covers the bundled variant table of PackedScene.
	void inspect(const Variant &value, const String &path, int depth = 0) {
		if (depth > 64) {
			return;
		}
		if (value.get_type() == Variant::ARRAY) {
			Array list = value;
			for (int i = 0; i < list.size(); ++i) {
				inspect(list[i], path, depth + 1);
			}
		} else if (value.get_type() == Variant::DICTIONARY) {
			Dictionary dict = value;
			for (const KeyValue<Variant, Variant> &pair : dict) {
				inspect(pair.value, path, depth + 1);
				inspect(pair.key, path, depth + 1);
			}
		} else if (value.get_type() == Variant::OBJECT) {
			Ref<Resource> resource = value;
			if (resource.is_null() || seen.has(resource->get_instance_id())) {
				return;
			}
			const String id = resource->get_path();
			if (!id.is_empty() && id != path && !id.begins_with(path + "::")) {
				return;
			}
			seen.insert(resource->get_instance_id());
			Ref<GDScript> script = resource;
			if (script.is_valid()) {
				if (!id.is_empty()) {
					scripts.insert(id, script);
				}
				return;
			}
			List<PropertyInfo> fields;
			resource->get_property_list(&fields);
			for (const PropertyInfo &field : fields) {
				if (field.usage & PROPERTY_USAGE_STORAGE) {
					inspect(resource->get(field.name), path, depth + 1);
				}
			}
		}
	}

	Error scan(EditorFileSystemDirectory *dir, const HashSet<String> &selection) {
		for (int i = 0; i < dir->get_subdir_count(); ++i) {
			Error err = scan(dir->get_subdir(i), selection);
			ERR_FAIL_COND_V(err != OK, err);
		}
		for (int i = 0; i < dir->get_file_count(); ++i) {
			const String path = dir->get_file_path(i);
			if (!selection.has(path)) {
				continue;
			}
			const String ext = path.get_extension();
			if (ext == "gd") {
				Error err = OK;
				Ref<GDScript> source = GDScriptCache::get_full_script(path, err);
				ERR_FAIL_COND_V_MSG(err != OK || source.is_null(), ERR_COMPILATION_FAILED, path);
				String disk = FileAccess::get_file_as_string(path, &err);
				ERR_FAIL_COND_V_MSG(err != OK || disk.replace("\r\n", "\n") != source->get_source_code().replace("\r\n", "\n"), ERR_FILE_CANT_READ, "Save before export: " + path);
				scripts.insert(path, source);
			} else if (ext == "tscn" || ext == "tres" || ext == "res" || ext == "scn") {
				const PackedByteArray data = FileAccess::get_file_as_bytes(path);
				const uint8_t marker[] = "GDScript";
				if (data.is_empty() || std::search(data.ptr(), data.ptr() + data.size(), marker, marker + sizeof(marker) - 1) == data.ptr() + data.size()) {
					continue;
				}
				Ref<Resource> root = ResourceLoader::load(path);
				ERR_FAIL_COND_V_MSG(root.is_null(), ERR_CANT_OPEN, path);
				inspect(root, path);
			}
		}
		return OK;
	}
};

Error publish(const String &path, const String &text) {
	String tmp = path + ".tmp";
	Ref<FileAccess> file = FileAccess::open(tmp, FileAccess::WRITE);
	ERR_FAIL_COND_V(file.is_null() || !file->store_string(text), ERR_FILE_CANT_WRITE);
	file->flush();
	ERR_FAIL_COND_V(file->get_error() != OK, ERR_FILE_CANT_WRITE);
	file->close();
	return DirAccess::rename_absolute(tmp, path);
}

// Iterative Kosaraju traversal. Long call chains must not consume the
// editor's stack. Typed edges carry the ABI. Frame edges check it at runtime.
struct NodeEdges {
	Vector<int> calls, callers;
	int group = -1;
	bool seen = false;
};

using Groups = LocalVector<Vector<int>>;

Groups components(const Vector<Binding> &functions, LocalVector<NodeEdges> &nodes, bool frames) {
	HashMap<String, int> ids;
	const int count = functions.size();
	nodes.resize(count);
	for (int i = 0; i < count; ++i) {
		const Binding &fn = functions[i];
		ids.insert(frames ? fn.qualified : fn.qualified + "/" + fn.abi, i);
	}
	for (int i = 0; i < count; ++i) {
		for (const auto &edge : (frames ? functions[i].frame_calls : functions[i].dependencies)) {
			const int *target = ids.getptr(edge.key);
			nodes[i].calls.push_back(target ? *target : -1);
			if (target) {
				nodes[*target].callers.push_back(i);
			}
		}
	}

	struct Visit {
		int id, next;
	};
	Vector<int> order;
	LocalVector<Visit> stack;
	for (int root = 0; root < count; ++root) {
		if (nodes[root].seen) {
			continue;
		}
		nodes[root].seen = true;
		stack.push_back({ root, 0 });
		while (!stack.is_empty()) {
			Visit &visit = stack[stack.size() - 1];
			const auto &calls = nodes[visit.id].calls;
			if (visit.next == calls.size()) {
				order.push_back(visit.id);
				stack.resize(stack.size() - 1);
				continue;
			}
			const int next = calls[visit.next++];
			if (next >= 0 && !nodes[next].seen) {
				nodes[next].seen = true;
				stack.push_back({ next, 0 });
			}
		}
	}

	Groups groups;
	for (int i = count - 1; i >= 0; --i) {
		const int root = order[i];
		if (nodes[root].group >= 0) {
			continue;
		}
		Vector<int> members;
		nodes[root].group = groups.size();
		members.push_back(root);
		for (int j = 0; j < members.size(); ++j) {
			for (int caller : nodes[members[j]].callers) {
				if (nodes[caller].group < 0) {
					nodes[caller].group = nodes[root].group;
					members.push_back(caller);
				}
			}
		}
		groups.push_back(members);
	}

	return groups;
}

void resolve_frames(const Vector<Binding> &functions, HashMap<String, int> &frames) {
	LocalVector<NodeEdges> nodes;
	const Groups groups = components(functions, nodes, true);
	for (int i = 0; i < functions.size(); ++i) {
		const int group = nodes[i].group;
		if (groups[group].size() > 1 || nodes[i].calls.has(i)) {
			frames.insert(functions[i].qualified, group);
		}
	}
}

void resolve_calls(const Vector<Binding> &functions, HashMap<String, Binding> &targets) {
	LocalVector<NodeEdges> nodes;
	const Groups groups = components(functions, nodes, false);
	// Process callees first. Only cycles with identical argument layouts
	// and tail edges can share the typed dispatcher.
	for (int g = int(groups.size()) - 1; g >= 0; --g) {
		const Vector<int> &members = groups[g];
		bool valid = true;
		bool recursive = false;
		bool guard = false;
		PackedStringArray symbols;
		for (int id : members) {
			const Binding &fn = functions[id];
			symbols.push_back(fn.symbol);
			const auto &calls = nodes[id].calls;
			for (int j = 0; j < calls.size(); ++j) {
				const int callee = calls[j];
				const auto &edge = fn.dependencies[j];
				if (callee < 0) {
					valid = false;
				} else if (nodes[callee].group == g) {
					// The probe compiled the actual self call and proved that
					// tailcallelim removed all uses of the function.
					if (members.size() == 1 && edge.reduction) {
						continue;
					}
					recursive = true;
					guard |= edge.needs_receiver;
					valid &= edge.tail && fn.abi == functions[callee].abi;
				} else {
					const Binding *resolved = targets.getptr(functions[callee].qualified);
					valid &= !edge.needs_receiver && resolved && !resolved->tail_guard;
				}
			}
		}
		if (!valid) {
			continue;
		}
		for (int i = 0; i < members.size(); ++i) {
			Binding fn = functions[members[i]];
			if (recursive) {
				fn.tail_guard = guard;
				fn.tail_group = symbols;
				fn.tail_index = i;
			}
			targets.insert(fn.qualified, fn);
		}
	}
}

struct LinkInputs {
	GodotLLVMMetadata metadata;
	NamePool names;
	PackedStringArray objects;
	HashSet<String> keys;
	Vector<Binding> linked;
	String declarations = "#include \"godot_llvm/runtime.h\"\n";
	String entries;

	Error append(AotExport *out, const Vector<Binding> &bindings) {
		const String object = String::utf8(godot_llvm_message(out));
		PackedStringArray symbols = String::utf8(godot_llvm_symbols(out)).split("\n", false);
		ERR_FAIL_COND_V(symbols.size() != bindings.size() || object.is_empty() != bindings.is_empty(), ERR_INVALID_DATA);
		if (!object.is_empty()) {
			objects.push_back(object.get_file());
		}
		int index = 0;
		for (const Binding &fn : bindings) {
			ERR_FAIL_COND_V(symbols[index++] != fn.symbol || keys.has(fn.key), ERR_INVALID_DATA);
			metadata.bind(fn.function, keys.size(), fn.lambda_id);
			linked.push_back(fn);
			// Keep names searchable in the generated source without linking strings.
			entries += "\t/* " + fn.key.c_escape().replace("*/", "* /") + " */ {";
			keys.insert(fn.key);
			if (fn.frame) {
				declarations += vformat("extern \"C\" int32_t %s(void *, uint32_t, void *, void *, int *);\n", fn.symbol);
				entries += vformat("nullptr, &%s<%s>},\n", fn.recursive_frame ? "invoke_recursive" : "invoke_frame", fn.symbol);
			} else {
				PackedStringArray args = fn.parameters;
				String symbol = fn.symbol;
				if (!fn.fields.is_empty()) {
					args.insert(0, "void **");
				}
				if (fn.vector_result) {
					args.insert(0, fn.result + " *");
					symbol = "VectorReturn<" + symbol + ">::call";
				}
				declarations += vformat("extern \"C\" %s %s(%s);\n", fn.vector_result ? String("void") : fn.result, fn.symbol, String(", ").join(args));
				String wide;
				if (fn.guarded || fn.tail_guard) {
					wide = ", " + fn.symbol + "_wide";
					declarations += vformat("extern \"C\" int32_t %s_wide(void *, uint32_t, void *, void *, int *);\n", fn.symbol);
				}
				if (!fn.fields.is_empty()) {
					declarations += "static constexpr GodotLLVM::Field " + fn.symbol + "_fields[] = {";
					for (const AotField &field : fn.fields) {
						declarations += vformat("{%d, %d, %d, %d},", field.base, field.index, field.script, field.type);
					}
					declarations += "};\n";
					const String adapter = vformat("&FieldAdapter<%s, %s_fields%s>", symbol, fn.symbol, wide);
					const bool members = std::all_of(fn.fields.ptr(), fn.fields.ptr() + fn.fields.size(), [](const AotField &field) { return field.base == 2u << 28; });
					entries += vformat("%s, %s::body},\n", members && !fn.checked ? adapter + "::call" : String("nullptr"), adapter);
					continue;
				}
				if (fn.tail_guard) {
					wide += ", true";
				}
				const String adapter = vformat("&Adapter<%s, %s%s>", symbol, fn.receiver ? "true" : "false", wide);
				const String fast = fn.checked ? String("nullptr") : adapter + "::call";
				entries += vformat("%s, %s::body},\n", fast, adapter);
			}
		}
		return OK;
	}

	Error write(const AotTarget &target, const String &digest) {
		String source = declarations + vformat("static_assert(sizeof(real_t) == %d, \"Editor and export template precision must match.\");\n", int(sizeof(real_t)));
		// Older ABI 17 templates can still execute the original operations.
		if (!target.debug) {
			source += "#ifndef GODOT_LLVM_HAS_FIELD_PAYLOAD\n"
					  "extern \"C\" void *godot_llvm_rt_field_payload(void *, uint32_t, uint32_t, uint32_t, uint32_t) { return nullptr; }\n"
					  "#endif\n"
					  "#ifndef GODOT_LLVM_HAS_FRAME_OPERANDS\n"
					  "extern \"C\" int32_t godot_llvm_rt_is_null(void *, uint32_t) { return -1; }\n"
					  "extern \"C\" void *godot_llvm_rt_result_payload(void *, uint32_t) { return nullptr; }\n"
					  "#endif\n"
					  "#ifndef GODOT_LLVM_HAS_STRING_OPERANDS\n"
					  "extern \"C\" int32_t godot_llvm_rt_string_test(void *, uint32_t, uint32_t, uint32_t) { return -1; }\n"
					  "extern \"C\" int32_t godot_llvm_rt_string_concat(void *, uint32_t, uint32_t, uint32_t) { return 0; }\n"
					  "#endif\n";
		}
		if (names.engine_calls) {
			source += names.engine_source();
		}
		source += "namespace GodotLLVM {\nstatic const Entry methods[] = {\n" + entries;
		source += "\t{nullptr, nullptr}\n";
		source += "};\nstatic const char *const linked_names[] = {\n";
		for (const String &name : names.values) {
			source += "\t\"" + name.c_escape() + "\",\n";
		}
		source += "\tnullptr\n};\nstatic const Site sites[] = {\n";
		for (const String &site : names.sites) {
			source += "\t" + site + ",\n";
		}
		source += "\t{}\n};\n";
		Error err = metadata.emit(source, keys.size());
		ERR_FAIL_COND_V(err != OK, err);
		source += "Table linked_scripts() { return {\"" + digest + "\", methods, linked_names, sites, metadata, sizeof(metadata), raw_size, entry_count, ";
		source += target.full_bytecode ? "true" : "false";
		source += "}; }\n}\n";
		err = publish(target.directory.path_join("bindings.gen.cpp"), source);
		ERR_FAIL_COND_V(err != OK, err);
		String header = target.platform + "\n" + target.arch + "\n" + (target.debug ? "template_debug" : "template_release") + "\n";
		header += target.triple + "\n" + (target.native ? "native:" : "") + target.cpu + "\n" + target.features + "\ngodot-llvm/17";
		header += target.strict ? "-strict\n" : target.full_bytecode ? "-full\n" : "\n";
		return publish(target.directory.path_join("godot_llvm.objects"), header + String("\n").join(objects) + "\n");
	}
};
} // namespace

Error compile_project(const AotTarget &target, String &digest) {
	Error err = DirAccess::make_dir_recursive_absolute(target.directory);
	ERR_FAIL_COND_V(err != OK, err);
	const String manifest = target.directory.path_join("godot_llvm.objects");
	if (FileAccess::exists(manifest)) {
		err = DirAccess::remove_absolute(manifest);
		ERR_FAIL_COND_V(err != OK, err);
	}
	std::unique_ptr<AotExport, decltype(&godot_llvm_end_export)> handle(
			godot_llvm_begin_export(target.triple.utf8().get_data(), target.cpu.utf8().get_data(), target.features.utf8().get_data(), 1, !target.debug),
			godot_llvm_end_export);
	AotExport *out = handle.get();
	ERR_FAIL_COND_V_MSG(*godot_llvm_message(out), FAILED, String::utf8(godot_llvm_message(out)));
	Sources sources;
	err = sources.scan(EditorFileSystem::get_singleton()->get_filesystem(), target.selection);
	ERR_FAIL_COND_V(err != OK, err);
	for (const String &path : target.selection) {
		ERR_FAIL_COND_V_MSG(path.has_extension("gdc") || (path.has_extension("gd") && !sources.scripts.has(path)),
				ERR_INVALID_DATA, "godot-llvm: missing script metadata for " + path);
	}
	PackedStringArray paths;
	for (const auto &item : sources.scripts) {
		ERR_FAIL_COND_V_MSG(!item.key.has_extension("gd"), ERR_UNAVAILABLE,
				"godot-llvm: save the built-in script as an external .gd file before exporting " + item.key);
		paths.push_back(item.key);
	}
	paths.sort();
	LinkInputs inputs;
	inputs.names.report_types = OS::get_singleton()->get_environment("GODOT_LLVM_REPORT_TYPES") == "1";
	inputs.names.vm_only = OS::get_singleton()->get_environment("GODOT_LLVM_VM_ONLY");
	const String engine_calls = OS::get_singleton()->get_environment("GODOT_LLVM_ENGINE_CALLS");
	ERR_FAIL_COND_V_MSG(!engine_calls.is_empty() && engine_calls != "on" && engine_calls != "off", ERR_INVALID_PARAMETER,
			"GODOT_LLVM_ENGINE_CALLS must be on or off");
	// The shared templates load a library that cannot name engine symbols.
	inputs.names.engine_calls = engine_calls == "on" && !target.debug && !target.library;
	HashMap<String, Binding> targets;
	if (!target.debug) {
		inputs.names.classes.strict = target.strict;
		for (const String &path : paths) {
			inputs.names.classes.add(sources.scripts[path].ptr());
		}
		Vector<Binding> candidates, frames;
		for (const String &path : paths) {
			ERR_FAIL_COND_V_MSG(godot_llvm_begin_script(out, path.utf8().get_data()) != 0, FAILED, String::utf8(godot_llvm_message(out)));
			ScriptExport probe{ inputs.names, out, path, "godot_llvm_fn_" + path.sha256_text().substr(0, 24) + "_", 0, {} };
			err = probe.run(sources.scripts[path].ptr(), false);
			ERR_FAIL_COND_V_MSG(err != OK, err, path);
			ERR_FAIL_COND_V_MSG(godot_llvm_discard_script(out) != 0, FAILED, String::utf8(godot_llvm_message(out)));
			for (const Binding &fn : probe.bindings) {
				if (fn.resumable && !fn.frame_calls.is_empty()) {
					frames.push_back(fn);
				}
				if (!fn.qualified.is_empty() && fn.frame && !fn.fields.is_empty()) {
					inputs.names.layouts.insert(fn.qualified, fn.fields);
				}
				if (!fn.direct_candidate()) {
					continue;
				}
				candidates.push_back(fn);
			}
		}
		resolve_calls(candidates, targets);
		Vector<Binding> remaining;
		for (const Binding &fn : frames) {
			if (!targets.has(fn.qualified)) {
				remaining.push_back(fn);
			}
		}
		resolve_frames(remaining, inputs.names.frame_groups);
	}
	String version = target.debug ? "godot-llvm/17-debug" : "godot-llvm/17-release";
	version += target.strict ? "-strict" : target.full_bytecode ? "-full" : "-fallback";
	if (!target.debug) {
		version += "-math" + itos(godot_llvm_fast_math());
	}
	version += inputs.names.vm_only.sha256_text();
	if (inputs.names.engine_calls) {
		version += "-engine";
	}
	for (const String &path : paths) {
		version += path.sha256_text() + sources.scripts[path]->get_source_code().sha256_text();
	}
	digest = version.sha256_text();
	const AotLto lto = target.debug ? AOT_LTO_OFF : godot_llvm_lto();
	if (!target.debug) {
		ERR_FAIL_COND_V_MSG(godot_llvm_profile(out, digest.utf8().get_data(), lto) != 0, FAILED, String::utf8(godot_llvm_message(out)));
	}
	for (const String &path : paths) {
		const Ref<GDScript> script = sources.scripts[path];
		const String hash = path.sha256_text();
		const String id = hash.substr(0, 24);
		const String object = target.directory.path_join(id + (target.platform == "windows" ? ".obj" : ".o"));
		ERR_FAIL_COND_V_MSG(godot_llvm_begin_script(out, path.utf8().get_data()) != 0, FAILED, String::utf8(godot_llvm_message(out)));
		ScriptExport unit{ inputs.names, out, path, "godot_llvm_fn_" + id + "_", 0, {}, &targets };
		unit.metadata = &inputs.metadata;
		unit.full_bytecode = target.full_bytecode;
		unit.direct_fields = !target.debug;
		err = unit.run(script.ptr(), target.debug);
		ERR_FAIL_COND_V_MSG(err != OK, err, path);
		ERR_FAIL_COND_V_MSG(target.strict && !unit.fallback.is_empty(), ERR_COMPILATION_FAILED, "godot-llvm strict: no native body for " + unit.fallback);
		ERR_FAIL_COND_V_MSG(godot_llvm_finish_script(out, object.utf8().get_data()) != 0, FAILED, String::utf8(godot_llvm_message(out)));
		for (const Binding &fn : unit.bindings) {
			const Binding *original = targets.getptr(fn.qualified);
			ERR_FAIL_COND_V_MSG(original && (!fn.direct_candidate() || original->symbol != fn.symbol ||
					original->abi != fn.abi || original->tail_guard != fn.tail_guard || original->signature != fn.signature),
					ERR_INVALID_DATA, "Changed AOT target " + fn.qualified);
		}
		err = inputs.append(out, unit.bindings);
		ERR_FAIL_COND_V(err != OK, err);
		err = inputs.metadata.add(script.ptr(), target.debug);
		ERR_FAIL_COND_V_MSG(err != OK, err, path);
	}
	if (lto != AOT_LTO_OFF && !inputs.objects.is_empty()) {
		const String file = digest.substr(0, 24) + (target.platform == "windows" ? ".obj" : ".o");
		ERR_FAIL_COND_V_MSG(godot_llvm_link_project(out, target.directory.path_join(file).utf8().get_data()) != 0, FAILED, String::utf8(godot_llvm_message(out)));
		if (lto == AOT_LTO_FULL) {
			inputs.objects.clear();
			inputs.objects.push_back(file);
		}
	}
	if (target.library) {
		LibraryInputs library{ inputs.linked, inputs.names, inputs.objects, {}, 0, digest };
		err = inputs.metadata.pack(library.metadata, library.raw_size);
		ERR_FAIL_COND_V(err != OK, err);
		err = link_library(out, target, library);
	} else {
		err = inputs.write(target, digest);
	}
	ERR_FAIL_COND_V(err != OK, err);
	print_line(vformat("godot-llvm %s emitted %d functions in %d objects to %s", target.triple, inputs.keys.size(), inputs.objects.size(), target.directory));
	return OK;
}
