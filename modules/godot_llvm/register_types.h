#pragma once
#include "modules/register_module_types.h"

void initialize_godot_llvm_module(ModuleInitializationLevel level);
void uninitialize_godot_llvm_module(ModuleInitializationLevel level);
#ifndef TOOLS_ENABLED
bool godot_llvm_startup_ok();
#endif
