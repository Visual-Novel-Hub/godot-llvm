def can_build(env, platform):
    env.module_add_dependencies("godot_llvm", ["gdscript"])
    return True


def configure(env):
    pass


def get_opts(platform):
    return [
        ("godot_llvm_generated", "Path to a godot-llvm export for this template", ""),
        ("godot_llvm_cpu", "Expected target CPU", "generic"),
        ("godot_llvm_features", "Expected target CPU features", ""),
    ]
