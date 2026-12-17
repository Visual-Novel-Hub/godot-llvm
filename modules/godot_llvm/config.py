import os
from pathlib import Path


def can_build(env, platform):
    env.module_add_dependencies("godot_llvm", ["gdscript"])
    return True


def configure(env):
    # OpenGL-only builds have no glslang stage to compile.
    shader_ir = os.environ.get("GODOT_LLVM_SHADER_IR", "on")
    if env.editor_build and shader_ir not in ("on", "off"):
        raise ValueError("GODOT_LLVM_SHADER_IR must be on or off")
    env["godot_llvm_shader_ir"] = env.editor_build and shader_ir == "on" and any(
        env[driver] for driver in ("vulkan", "d3d12", "metal", "webgpu")
    )
    generated = env["godot_llvm_generated"]
    if generated and not env.editor_build:
        manifest = Path(generated) / "godot_llvm.objects"
        if manifest.is_file():
            lines = manifest.read_text(encoding="utf-8").splitlines()
            env["godot_llvm_manifest"] = lines
            env["godot_llvm_strict"] = lines[6:7] == ["godot-llvm/17-strict"]


def get_opts(platform):
    return [
        ("godot_llvm_generated", "Path to a godot-llvm export for this template", ""),
        ("godot_llvm_cpu", "Expected target CPU", "generic"),
        ("godot_llvm_features", "Expected target CPU features", ""),
    ]
