# Shader compiler

godot-llvm contains two compilers. The [GDScript compiler](gdscript.md) uses LLVM. The shader compiler uses [MLIR](https://mlir.llvm.org/), the Multi-Level Intermediate Representation from the LLVM project.

The shader compiler reads linked GLSL and writes SPIR-V for the GPU. It handles vertex, fragment and compute stages.
It uses the SPIR-V dialect of MLIR. It does not generate LLVM IR or CPU code.

The shader compiler is experimental. It runs only in the editor.

| Editor | Shader compiler |
|---|---|
| Source build with RenderingDevice | Included by default |
| Source build with `GODOT_LLVM_SHADER_IR=off` | Omitted |
| Source build with OpenGL only | Omitted |
| [Release ZIP](install.md) | Included |

Without the shader compiler, the editor keeps Godot's usual shader compiler, glslang.

This guide uses the name **MLIR editor** for an editor that includes the shader compiler.

For targets, renderers and baking, read [GPU support](gpu.md#mlir-stages-and-limits).
For levels, profiles and dumps, read [Shader optimization](shader-optimization.md).

## Build an MLIR editor

The [release editors](install.md) include the shader compiler and its tools. Skip this section if you use one.
For a source build, install these dependencies first.

- MLIR headers and the MLIR shared library, from the same LLVM 23.1 installation as `llvm-config`.
- `spirv-opt` and `spirv-val` from SPIRV-Tools.
- The glslang module that Godot bundles. Keep it enabled.

The build looks for `spirv-opt` and `spirv-val` on `PATH` and then in `target/spirv-tools/bin`.
Keep both tools at their build-time paths.

On Apple Silicon, build with Metal. Add the optional WebGPU baker to check both targets.

```sh
python3 scripts/build.py platform=macos arch=arm64 \
  target=editor vulkan=no metal=yes webgpu=yes
engine=$(python3 scripts/build.py --prepare | tail -1)
editor="$engine/bin/godot.macos.editor.arm64"
```

Then [test the shader compiler](development.md#test-the-shader-compiler).

## Select the compiler

`GODOT_LLVM_SHADER_IR` accepts only `on` and `off`. The default is `on`.

- Set it to `off` at build time to omit MLIR.
- Set it to `off` at launch to compare with glslang in normal mode.

On macOS, a persistent worker can run the SPIRV-Tools passes when the corresponding libraries support the optimizer C API.
Set `GODOT_LLVM_SHADER_WORKER=0` to use the command-line tools.

## From GLSL to SPIR-V

```mermaid
flowchart TD
    A["Linked GLSL · glslang TIntermediate"] --> B["MLIR · shader dialect"]
    B --> C["Graph optimizations"]
    C --> D["MLIR · SCF and MemRef"]
    D --> E["MLIR · spirv.module"]
    E --> F["SPIR-V serializer"]
    F --> G["SPIRV-Tools passes"]
    G --> H["spirv-val"]
```

### Import the stage

The editor imports glslang's linked `TIntermediate` into an MLIR module per stage.
The `shader` dialect uses SSA operands for expressions and regions for control flow,
including short-circuit evaluation. Matrices carry column and row dimensions. Texture reads,
stores, workgroup memory and synchronization remain distinct during graph rewrites.
The importer keeps linked GLSL types, decorations and source locations with the stage.

### Build the SPIR-V module

MLIR verifies the graph before and after optimization. The backend uses SCF and
MemRef alongside SPIR-V operations while it constructs shader functions. It lowers
these functions to a `spirv.module` with explicit bindings, block layouts, entry
points and execution modes.

The backend sets the Vulkan target environment and pins the module version to the
[destination](gpu.md#mlir-stages-and-limits). Inferring the minimum required version
with `spirv-update-vce` can produce a lower version than the requested target.

### Serialize the module

The editor verifies the SPIR-V dialect and serializes it directly in memory. It uses
`mlir::spirv::serialize` for standard modules. For missing LLVM 23.1 instructions
or operand combinations it uses a private extension of the same serializer in
`vendor/mlir-spirv-23.1.7`.

The extension adds image and subgroup operations, null initializers and loop control literals. It also
handles exits across structured regions and keeps block decorations on interface types.
The [LLVM 23.1.7 sources](https://github.com/llvm/llvm-project/tree/llvmorg-23.1.7/mlir/lib/Target/SPIRV/Serialization)
use Apache 2.0 with LLVM exceptions.

Both paths allocate IDs during serialization. The editor checks the version,
runs any selected SPIRV-Tools passes and validates the result with `spirv-val`.

For example, `textureGather` consumes a loaded sampled image.
`imageAtomicAdd` passes the storage image pointer directly to `spirv.ImageTexelPointer`.
The atomic operation uses the resulting pointer in the `Image` storage class.
The Web importer can validate this SPIR-V even when WGSL lacks the image atomic
operation required to run it.
