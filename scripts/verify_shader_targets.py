#!/usr/bin/env python3
"""Check imported platform variants and their conversion to WGSL without a graphics session."""
import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

from build import OUT, ROOT
from verify_shader_ir import instructions

SHADER = """#[compute]
#version 450
layout(local_size_x = 8) in;
layout(set = 0, binding = 0, std430) buffer Data { vec4 values[]; } data;
layout(set = 0, binding = 1) uniform sampler2D graph_tex;
shared vec4 work[8];
void main() {
    uint i = gl_LocalInvocationIndex;
    vec2 uv = vec2(float(i) / 8.0, 0.5);
    mat4 transform = mat4(data.values[0], data.values[1], data.values[2], data.values[3]);
    work[i] = (transform * transform + transform * transform)
            * (textureLod(graph_tex, uv, 0.0) + textureLod(graph_tex, uv, 0.0));
    memoryBarrierShared();
    barrier();
    data.values[i + 4u] = work[7u - i];
}
"""

# Consume the gathered value so dead code elimination cannot drop OpImageGather.
IMAGES = """#[compute]
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) uniform sampler2D tex_sampler;
layout(set = 0, binding = 1, r32i) uniform iimage2D storage_img;
void main() {
    vec4 r = textureGather(tex_sampler, vec2(0.5), 0);
    imageAtomicAdd(storage_img, ivec2(4, 8), int(r.x) + 1);
}
"""

LOOP = """#[compute]
#version 450
layout(local_size_x = 1) in;
layout(set=0, binding=0, std430) buffer Data { uint n; uint value; } loop_data;
void main() {
    uint x = 1u;
    for (uint j = 0u; j < loop_data.n; ++j) {
        x = x * 3u + j;
        if (x > loop_data.value) break;
    }
    loop_data.value = x;
}
"""

STRUCTURED = """#[compute]
#version 450
layout(local_size_x = 1) in;
layout(set=0, binding=0, std430) buffer Data { uint n; uint value; } scf_data;
void main() {
    uint x = scf_data.value;
    uint checks = 0u;
    for (uint j = 0u; j < scf_data.n && ++checks < 4u; ++j) {
        if (j % 2u == 0u) x += j;
        else x *= 2u;
    }
    scf_data.value = x + checks;
}
"""

# Like the SDFGI debug shader, the inner loop exits early and the outer
# loop consumes its hit flag before choosing between continue and break.
NESTED_EXIT = """#[compute]
#version 450
layout(local_size_x = 1) in;
layout(set=0, binding=0, std430) buffer Data { uint n; uint value; } nested_exit;
void main() {
    uint x = nested_exit.value;
    for (uint i = 0u; i < nested_exit.n; ++i) {
        uint j = 0u;
        bool hit = false;
        while (j < 8u) {
            if (x + j == i) { hit = true; break; }
            ++j;
        }
        if (!hit) { x += j; continue; }
        x = i;
        break;
    }
    nested_exit.value = x;
}
"""

# SPIRV-Cross in MoltenVK can evaluate the sample or the shuffle on some lanes
# only, if they end up inside a select or a logical operation.
BRANCHES = """#[compute]
#version 450
#extension GL_KHR_shader_subgroup_shuffle_relative : require
layout(local_size_x = 8) in;
layout(set=0, binding=0) uniform sampler2D branch_tex;
layout(set=0, binding=1, std430) buffer Data { float v[]; } branch_data;
void main() {
    uint i = gl_LocalInvocationIndex;
    float x = branch_data.v[i];
    float s = textureLod(branch_tex, vec2(x), 0.0).x;
    bool down = subgroupShuffleDown(i, 1u) + 1u == i;
    bool ok = gl_SubgroupInvocationID == 0u || down;
    float r = x > 0.5 ? s * 2.0 : x;
    if (ok) r += 1.0;
    branch_data.v[i] = r;
}
"""

SPECIALIZED = """#[compute]
#version 450
layout(local_size_x_id = 5) in;
layout(constant_id = 2) const int n = 4;
layout(set=0, binding=0, std430) buffer Data {uint a[n];} spec_data;
void main() { spec_data.a[0] = gl_WorkGroupSize.x; }
"""

# WGSL clears workgroup memory itself, so Web omits only that initializer.
# The iteration bounds of a loop control need SPIR-V 1.4.
NULL_INIT = """#[compute]
#version 450
#extension GL_EXT_null_initializer : require
#extension GL_EXT_control_flow_attributes : require
layout(local_size_x = 4) in;
layout(set=0, binding=0, std430) buffer Data { int v[]; } null_data;
shared int counts[4] = {};
int table[4] = {};
void main() {
    uint i = gl_LocalInvocationIndex;
    atomicAdd(counts[i & 1u], 1);
    [[dont_unroll, dependency_length(4), max_iterations(16)]]
    for (int j = 0; j < null_data.v[i]; ++j) table[j & 3] += j;
    barrier();
    null_data.v[i] = counts[i & 1u] + table[0] + table[i];
}
"""


def check_null_init(root, version, web=False, cli=None):
    for path in root.glob("*.spirv.mlir"):
        if "@null_data" not in path.read_text():
            continue
        binary = root / (path.name.split(".")[0] + ".spv")
        data = binary.read_bytes()
        if struct.unpack_from("<I", data, 4)[0] != version:
            continue
        code = list(instructions(data, version))
        nulls = {args[1] for op, args in code if op == 46}
        storage = {args[2] for op, args in code if op == 59 and len(args) == 4 and args[3] in nulls}
        if storage != ({6} if web else {4, 6}):
            raise RuntimeError(f"Incorrect null initializers {storage} in {path}")
        control = (2 | 8, 4) if version == 0x10300 else (2 | 8 | 32, 4, 16)
        if [args[2:] for op, args in code if op == 246] != [control]:
            raise RuntimeError(f"Incorrect loop control in {path}")
        if web and cli:
            subprocess.run([cli, binary], stdout=subprocess.DEVNULL, check=True, timeout=30)
        return
    raise RuntimeError(f"Missing null initializer stage for SPIR-V {version:#x}")


def check_control_flow(root, cli):
    seen = set()
    for path in root.glob("*.spirv.mlir"):
        module = path.read_text()
        if not any(name in module for name in ("@loop_data", "@spec_data", "@scf_data", "@nested_exit")):
            continue
        binary = root / (path.name.split(".")[0] + ".spv")
        data = binary.read_bytes()
        version = struct.unpack_from("<I", data, 4)[0]
        web = version == 0x10300
        code = list(instructions(data, version))
        if "@nested_exit" in module:
            seen.add(("nested", version))
            if sum(op == 246 for op, _ in code) != 2:
                raise RuntimeError(f"Expected nested loops in {path}")
        elif "@scf_data" in module:
            seen.add(("scf", version))
            local = binary.with_suffix(".scf.mlir").read_text()
            ssa = binary.with_suffix(".ssa.mlir").read_text()
            # The loop stays structured. Its small branches become selects,
            # except in the variant for MoltenVK.
            folded = any(op == 169 for op, _ in code)
            if not folded:
                seen.add(("branches", version))
            if ("scf.while" not in ssa or "scf.if" not in local or ("scf.if" in ssa) == folded
                    or "spirv.Variable" in module
                    or not any(op == 245 for op, _ in code)):
                raise RuntimeError(f"Lost structured SSA in {path}")
        elif "@loop_data" in module:
            seen.add(("loop", version))
            # The additional SSA pass is safe on native. Tint cannot always
            # reconstruct values arriving from different loop exits.
            if any(op == 245 for op, _ in code) == web:
                raise RuntimeError(f"Incorrect loop promotion in {path}")
        else:
            seen.add(("spec", version))
            specs = {args[2]: args[0] for op, args in code if op == 71 and args[1] == 1}
            if not any(op == 28 and args[2] == specs.get(2) for op, args in code):
                raise RuntimeError(f"Lost specialization of array length in {path}")
            if web:
                sizes = {args[0] for op, args in code if op == 71 and args[1:] == (11, 25)}
                valid = any(op == 51 and args[1] in sizes and args[2] == specs.get(5) for op, args in code)
            else:
                valid = any(op == 331 and args[1] == 38 and args[2] == specs.get(5) for op, args in code)
            if not valid:
                raise RuntimeError(f"Lost specialization of workgroup size in {path}")
        if web and cli and "@spec_data" not in module:
            subprocess.run([cli, binary], stdout=subprocess.DEVNULL, check=True, timeout=30)
    expected = {(kind, version) for kind in ("loop", "spec", "scf", "nested") for version in (0x10300, 0x10600)}
    if seen != expected | {("branches", 0x10600)}:
        raise RuntimeError(f"Missing control flow or specialization variant: {seen}")


def check_moltenvk(root):
    for target in ("macos", "ios", "pc", "mobile"):
        ops = [op for op, _ in instructions((root / f"branches-{target}.spv").read_bytes(), 0x10600)]
        # OpSelect, OpLogicalOr, OpLogicalAnd and OpBranchConditional
        selects, branches = sum(ops.count(op) for op in (169, 166, 167)), ops.count(250)
        if (selects, branches) != (0, 3) if target in ("macos", "ios") else not selects or branches:
            raise RuntimeError(f"Expected {target} to {'keep' if target in ('macos', 'ios') else 'fold'} "
                               f"branches, got {selects} selects and {branches} branches")
    # The first matching feature wins, and macOS also matches "pc".
    remaps = [line.split("=")[0] for line in (root / "check.glsl.import").read_text().splitlines()
              if line.startswith("path.")]
    if remaps != [f"path.{target}" for target in ("macos", "ios", "pc", "mobile", "web")]:
        raise RuntimeError(f"Incorrect order of platform variants {remaps}")


READBACK = """extends SceneTree
func _initialize():
    for name in ["check", "branches"]:
        var config := ConfigFile.new()
        if not FileAccess.file_exists("res://" + name + ".glsl"):
            continue
        if config.load("res://" + name + ".glsl.import") != OK:
            quit(1)
            return
        for target in ["macos", "ios", "pc", "mobile", "web"]:
            var path = config.get_value("remap", "path." + target, "")
            if path.is_empty():
                quit(2)
                return
            var shader: RDShaderFile = load(path)
            var output = target if name == "check" else name + "-" + target
            var file := FileAccess.open("res://" + output + ".spv", FileAccess.WRITE)
            file.store_buffer(shader.get_spirv().bytecode_compute)
            file.close()
    quit()
"""


# A depth pass and a color pass must compute the same position.
INVARIANT = """#[vertex]
#version 450
layout(push_constant) uniform Params { mat4 m; } POSITION;
layout(location = 0) in vec4 vertex;
layout(location = 0) INVARIANT out vec4 shade;
INVARIANT gl_Position;
void main() {
    gl_Position = POSITION.m * vertex;
    shade = POSITION.m * vertex.wzyx;
}
#[fragment]
#version 450
layout(location = 0) in vec4 shade;
layout(location = 0) out vec4 color;
void main() { color = shade; }
"""


def check_invariant(root, cli):
    seen = set()
    for path in root.glob("*.spirv.mlir"):
        module = path.read_text()
        name = next((name for name in ("invariant_pc", "plain_pc") if "@" + name in module), None)
        if not name or 'spirv.EntryPoint "Vertex"' not in module:
            continue
        binary = root / (path.name.split(".")[0] + ".spv")
        data = binary.read_bytes()
        version = struct.unpack_from("<I", data, 4)[0]
        code = list(instructions(data, version))
        position = {args[0] for op, args in code if op == 71 and args[1:] == (11, 0)}
        output = {args[0] for op, args in code if op == 71 and args[1] == 30} & {
            args[1] for op, args in code if op == 59 and args[2] == 3}
        invariant = {args[0] for op, args in code if op == 71 and args[1] == 18}
        # WGSL accepts the attribute for the position only.
        expected = set() if name == "plain_pc" else position if version == 0x10300 else position | output
        if len(position) != 1 or len(output) != 1 or invariant != expected:
            raise RuntimeError(f"Incorrect Invariant decorations in {path}")
        if version == 0x10300 and cli:
            wgsl = subprocess.check_output([cli, binary], text=True, timeout=30)
            if ("@invariant" in wgsl) != (name == "invariant_pc"):
                raise RuntimeError(f"Incorrect @invariant attribute in WGSL for {path}")
        seen.add((name, version))
    if seen != {(name, version) for name in ("invariant_pc", "plain_pc") for version in (0x10300, 0x10600)}:
        raise RuntimeError(f"Missing invariant position stages: {seen}")


# Below SPIR-V 1.6 a discard lowers to OpKill instead of a demote.
DISCARD = """#[vertex]
#version 450
void main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }
#[fragment]
#version 450
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D discard_tex;
void main() {
    vec4 c = texture(discard_tex, gl_FragCoord.xy);
    if (c.a < 0.5) discard;
    color = c;
}
"""

# GODOT_LLVM_VULKAN_VERSION and GODOT_LLVM_SPIRV_VERSION select the native
# target. WebGPU keeps SPIR-V 1.3 with Vulkan 1.1.
LEGACY_TARGETS = (("1.1", "auto", "vulkan1.1", 0x10300), ("1.1", "1.4", "vulkan1.1spv1.4", 0x10400),
                  ("1.2", "auto", "vulkan1.2", 0x10500), ("1.2", "1.3", "vulkan1.2", 0x10300))


def check_legacy_targets(editor):
    for vulkan, spirv, environment, expected in LEGACY_TARGETS:
        with tempfile.TemporaryDirectory(dir=OUT) as directory:
            root = Path(directory)
            (root / "project.godot").write_text("config_version=5\n[godot_llvm]\nexport/strict=true\n")
            (root / "check.glsl").write_text(SHADER)
            (root / "specialized.glsl").write_text(SPECIALIZED)
            (root / "discard.glsl").write_text(DISCARD)
            (root / "null_init.glsl").write_text(NULL_INIT)
            (root / "read.gd").write_text(READBACK)
            env = dict(os.environ, GODOT_LLVM_SHADER_TRACE="1", GODOT_LLVM_SHADER_DUMP=directory,
                       GODOT_LLVM_OPT_LEVEL="2", GODOT_LLVM_PROFILE_USE="", GODOT_LLVM_PROFILE_GENERATE="0",
                       GODOT_LLVM_VULKAN_VERSION=vulkan, GODOT_LLVM_SPIRV_VERSION=spirv)
            cmd = [editor, "--headless", "--path", root]
            result = subprocess.run([*cmd, "--import"], env=env, text=True, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, check=True, timeout=180)
            label = f"Vulkan {vulkan} with SPIR-V {spirv}"
            for kind in ("compute", "pixel"):
                if f"{kind} direct {environment}" not in result.stdout:
                    raise RuntimeError(f"No MLIR {kind} stage for {label}\n{result.stdout[-3000:]}")
            if " rejected " in result.stdout or " fallback " in result.stdout:
                raise RuntimeError(result.stdout[-3000:])
            subprocess.run([*cmd, "--script", "read.gd"], env=env, check=True, timeout=30)
            for target in ("macos", "ios", "pc", "mobile"):
                if struct.unpack_from("<II", (root / f"{target}.spv").read_bytes()) != (0x07230203, expected):
                    raise RuntimeError(f"Incorrect {target} SPIR-V version for {label}")
            # Imports also contain a Web stage, which shares version 1.3.
            if expected != 0x10300:
                check_null_init(root, expected)
            seen = set()
            for path in root.glob("*.spirv.mlir"):
                module = path.read_text()
                binary = (root / (path.name.split(".")[0] + ".spv")).read_bytes()
                version = struct.unpack_from("<I", binary, 4)[0]
                if version != expected:
                    continue
                code = list(instructions(binary, version))
                ops = [op for op, _ in code]
                if "@spec_data" in module:
                    # LocalSizeId needs maintenance4, so older targets
                    # decorate the specialized size as WorkgroupSize.
                    seen.add("spec")
                    if 331 in ops or not any(op == 71 and args[1:] == (11, 25) for op, args in code):
                        raise RuntimeError(f"Expected a WorkgroupSize built-in for {label}")
                elif "@discard_tex" in module and "spirv.EntryPoint \"Fragment\"" in module:
                    seen.add("discard")
                    if 252 not in ops or 5380 in ops:
                        raise RuntimeError(f"Expected OpKill without demotion for {label}")
            if seen != {"spec", "discard"}:
                raise RuntimeError(f"Missing SPIR-V {expected:#x} stages for {label}: {seen}")
    print("Verified Vulkan 1.1 and 1.2 targets with SPIR-V 1.3, 1.4 and 1.5.")


def check_temporary_files(editor):
    with tempfile.TemporaryDirectory(dir=OUT) as directory:
        root = Path(directory)
        (root / "project.godot").write_text("config_version=5\n[godot_llvm]\nexport/strict=true\n")
        (root / "check.glsl").write_text(SHADER)
        # Without the worker, the editor passes files to spirv-opt and spirv-val.
        env = dict(os.environ, GODOT_LLVM_SHADER_WORKER="0", GODOT_LLVM_SHADER_TRACE="1")
        if os.name == "nt":
            temporary = root / "temporary"
            temporary.mkdir()
            env.update(TMP=str(temporary), TEMP=str(temporary))
        else:
            # Godot ignores TMPDIR here. 65537 is _CS_DARWIN_USER_TEMP_DIR.
            temporary = Path(os.confstr(65537) if sys.platform == "darwin" else "/tmp")
        before = set(temporary.glob("godot-llvm-*"))
        result = subprocess.run([editor, "--headless", "--path", root, "--import"], env=env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=True, timeout=180)
        if "compute direct vulkan1.3" not in result.stdout:
            raise RuntimeError(f"No MLIR stage without the worker\n{result.stdout[-3000:]}")
        left = sorted(path.name for path in set(temporary.glob("godot-llvm-*")) - before)
        if left:
            raise RuntimeError(f"The editor left {len(left)} temporary files, such as {left[0]}")
    print("The SPIR-V tools left no temporary files.")


def check_tint_fixtures(cli, root):
    # ID 13 and the literal for GLSL.std.450 Sin have the same value.
    # A literal rewrite can still yield valid WGSL with a different function.
    assembler = shutil.which("spirv-as") or shutil.which("spirv-as", path=str(OUT / "spirv-tools/bin"))
    if not assembler:
        raise RuntimeError("The Tint regression tests require spirv-as from SPIRV-Tools")

    def convert(name, *flags):
        source = ROOT / "tests/shader_ir" / f"{name}.spvasm"
        binary = root / f"{name}.spv"
        subprocess.run([assembler, "--target-env", "vulkan1.1", "--preserve-numeric-ids", source, "-o", binary],
                       check=True, timeout=30)
        return subprocess.check_output([cli, *flags, binary], text=True, timeout=30)

    text = convert("binding_ids")
    if "sin(" not in text:
        raise RuntimeError(f"WebGPU binding remapping changed the GLSL instruction\n{text}")

    # Exercise Tint directly, before driver optimizations can remove helpers.
    text = convert("canvas_returns", "--raw")
    if "return vec3<f32>();" in text or text.count("return f32();") != 1:
        raise RuntimeError(f"Incorrect WGSL return at a selection merge\n{text}")
    text = convert("texture_calls", "--raw")
    if text.count("textureNumLevels(") != 2:
        raise RuntimeError(f"Nested calls lost a texture query\n{text}")


def check(editor, cli):
    with tempfile.TemporaryDirectory(dir=OUT) as directory:
        root = Path(directory)
        (root / "project.godot").write_text("config_version=5\n[godot_llvm]\nexport/strict=true\n")
        (root / "check.glsl").write_text(SHADER)
        (root / "images.glsl").write_text(IMAGES)
        (root / "loop.glsl").write_text(LOOP)
        (root / "structured.glsl").write_text(STRUCTURED)
        (root / "nested.glsl").write_text(NESTED_EXIT)
        (root / "branches.glsl").write_text(BRANCHES)
        (root / "invariant.glsl").write_text(INVARIANT.replace("POSITION", "invariant_pc").replace("INVARIANT", "invariant"))
        (root / "plain.glsl").write_text(INVARIANT.replace("POSITION", "plain_pc").replace("INVARIANT gl_Position;", "")
                                         .replace("INVARIANT ", ""))
        (root / "specialized.glsl").write_text(SPECIALIZED)
        (root / "null_init.glsl").write_text(NULL_INIT)
        (root / "read.gd").write_text(READBACK)
        env = dict(os.environ, GODOT_LLVM_SHADER_TRACE="1", GODOT_LLVM_SHADER_DUMP=directory,
                   GODOT_LLVM_OPT_LEVEL="2", GODOT_LLVM_PROFILE_USE="", GODOT_LLVM_PROFILE_GENERATE="0")
        cmd = [editor, "--headless", "--path", root]
        result = subprocess.run([*cmd, "--import"], env=env, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, check=True, timeout=180)
        for target in ("vulkan1.3", "vulkan1.1"):
            if f"compute direct {target}" not in result.stdout:
                raise RuntimeError(f"No MLIR stage for {target}\n{result.stdout[-3000:]}")
        if " rejected " in result.stdout or " fallback " in result.stdout:
            raise RuntimeError(result.stdout[-3000:])
        check_control_flow(root, cli)
        check_invariant(root, cli)
        check_null_init(root, 0x10600)
        check_null_init(root, 0x10300, web=True, cli=cli)
        images = set()
        for path in root.glob("*.spirv.mlir"):
            module = path.read_text()
            if "@storage_img" not in module:
                continue
            required = ("@tex_sampler bind(0, 0)", "@storage_img bind(0, 1)", "R32i", "spirv.ImageGather",
                        "spirv.ImageTexelPointer", "spirv.AtomicIAdd <Device> <None>")
            if not all(token in module for token in required):
                raise RuntimeError(f"Invalid image operations in {path}")
            binary = (root / (path.name.split(".")[0] + ".spv")).read_bytes()
            version = struct.unpack_from("<I", binary, 4)[0]
            operations = dict(instructions(binary, version))
            # The pointer operand of OpAtomicIAdd must be the result of OpImageTexelPointer.
            if not {60, 96, 234} <= operations.keys() or operations[234][2] != operations[60][1]:
                raise RuntimeError("Expected gather and an atomic add through the image texel pointer")
            images.add(version)
        if images != {0x10600, 0x10300}:
            raise RuntimeError(f"Missing native or Web image module\n{result.stdout[-3000:]}")
        subprocess.run([*cmd, "--script", "read.gd"], check=True, timeout=30)
        check_moltenvk(root)
        for target, version in (("macos", 0x10600), ("ios", 0x10600), ("pc", 0x10600), ("mobile", 0x10600), ("web", 0x10300)):
            binary = (root / f"{target}.spv").read_bytes()
            if struct.unpack_from("<II", binary) != (0x07230203, version):
                raise RuntimeError(f"Incorrect target for {target}")
            stage = next((f for f in root.glob("[0-9]*.spv") if f.read_bytes() == binary), None)
            if stage is None:
                raise RuntimeError(f"Unvalidated SPIR-V for {target}")
            ops = [op for op, _ in instructions(binary, version)]
            if ops.count(88) != 1 or 224 not in ops or 225 not in ops:
                raise RuntimeError(f"Expected one explicit LOD sample and both barriers for {target}")
            module = stage.with_suffix(".spirv.mlir").read_text()
            vce = "v1.3" if target == "web" else "v1.6"
            if f"#spirv.target_env<#spirv.vce<{vce}," not in module or "api=Vulkan" not in module:
                raise RuntimeError(f"Incorrect MLIR target for {target}")
            for op in ("MatrixTimesMatrix", "MatrixTimesVector", "ImageSampleExplicitLod",
                       "ControlBarrier", "MemoryBarrier", "EntryPoint"):
                if "spirv." + op not in module:
                    raise RuntimeError(f"Missing spirv.{op} for {target}")
            before = stage.with_suffix(".before.mlir").read_text()
            after = stage.with_suffix(".mlir").read_text()
            for op in ('"shader.matrix_mul"', '"shader.sample_texture_lod"'):
                if before.count(op) != 2 or after.count(op) != 1:
                    raise RuntimeError(f"Expected two uses of a shared {op} for {target}")
        if cli:
            check_tint_fixtures(cli, root)
            wgsl = subprocess.check_output([cli, root / "web.spv"], text=True, timeout=30)
            if not all(token in wgsl for token in ("@compute", "var<workgroup>", "workgroupBarrier()", "mat4x4")):
                raise RuntimeError(f"Unexpected Tint output\n{wgsl}")
            if wgsl.count("textureSampleLevel(") != 1:
                raise RuntimeError("The material graph must sample the texture exactly once")
            print("Tint preserved workgroup memory, synchronization, matrix math and one texture sample.")
        print("Verified native and Web SPIR-V targets in the imported resources.")
    check_temporary_files(editor)
    check_legacy_targets(editor)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("--tint", type=Path, help="path to the editor's wgsl_convert_cli")
    args = parser.parse_args()
    check(args.editor.resolve(), args.tint)
