import os
from pathlib import Path


def can_build(env, platform):
    env.module_add_dependencies("godot_llvm", ["gdscript"])
    return True


def configure(env):
    # GDScript's SCsub runs before ours. Both modules need the same mode.
    env["godot_llvm_shader_ir"] = env.editor_build and os.environ.get("GODOT_LLVM_SHADER_IR") == "1"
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
