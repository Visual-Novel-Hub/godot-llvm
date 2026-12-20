#pragma once

namespace GodotLLVM {
inline constexpr const char *SETTING_STRICT = "godot_llvm/export/strict";
inline constexpr const char *SETTING_FULL_BYTECODE = "godot_llvm/export/full_bytecode";
// RenderingDeviceCommons::get_vulkan_shader_target() reads both values.
inline constexpr const char *SETTING_VULKAN_VERSION = "godot_llvm/shader/vulkan_version";
inline constexpr const char *SETTING_SPIRV_VERSION = "godot_llvm/shader/spirv_version";
} // namespace GodotLLVM
