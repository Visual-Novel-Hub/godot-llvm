# Architecture

godot-llvm adds two compilers to the Godot editor.

- The **GDScript compiler** uses LLVM. It turns functions into CPU instructions or WebAssembly.
- The **shader compiler** uses MLIR. It turns shader stages into SPIR-V for the GPU.

```mermaid
flowchart LR
    A["GDScript"] --> B["Rust backend · LLVM IR"]
    B --> C["Native objects or WebAssembly"]
    D["Shaders · GLSL"] --> E["C++ backend · MLIR"]
    E --> F["SPIR-V"]
    C --> G["Export template · CPU"]
    F --> H["Graphics driver · GPU"]
```

The compilers do not share an intermediate representation. The shader compiler does not generate LLVM IR.
They share the settings for [optimization level](settings.md#compiler-and-export), LTO, [math mode](math.md#math-modes) and strict mode.
Each compiler applies them in its own way.

Only the editor contains the compilers. The export template runs the results.

## GDScript compiler

The editor compiles scripts. The template runs them. Only the editor needs Rust and LLVM.
By default the game keeps Godot's bytecode for functions that lack a native binding. [Strict mode](settings.md#strict-mode) removes the interpreter from the template.

### Export and link

```mermaid
flowchart TD
    A["Game + preset"] --> B["Custom editor"]
    B --> C["GDScript events"]
    C --> D["Rust backend · LLVM IR"]
    D --> E["Target objects"]
    B --> F["Registry + manifest"]
    B --> G["PCK + fingerprint"]
    E --> H["SCons + linker"]
    F --> H
    H --> I["Custom template"]
    I --> J["Game"]
    G --> J
```

1. The [export plugin](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/export_plugin.cpp) selects a target for each architecture in the preset.
2. The [editor](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/compile.cpp) finds scripts in files and resources. It sorts their paths. Release exports first collect signatures for direct calls across scripts and the fields each method accesses.
3. [Generated methods](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/events.py) forward `GDScriptCodeGenerator` events. The [C++ generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/generator.cpp) passes types and addresses to Rust through a synchronous C interface.
4. [Rust](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/lib.rs) builds LLVM intermediate representation (IR) in memory. It verifies the modules before and after optimization. LLVM's `TargetMachine` emits position-independent objects.
5. The editor writes the binding table and [manifest](settings.md#export-files). [SCons](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/SCsub) checks the target settings and links the listed files with Godot.

An unknown generator event disqualifies one function. A failure during LLVM verification or object emission stops the export.
The exporter removes the previous manifest before compilation. It publishes the new manifest after the registry and objects succeed.

#### Linked class metadata

The [exporter](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/metadata.cpp) records the classes selected by the export preset. Each record describes inheritance, fields and their accessors, constants, signals, method signatures, lambdas and native stack slots. References to scripts and resources use paths. The editor compresses the records together with Zstandard and writes them into `bindings.gen.cpp`.

At startup the [loader](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/metadata.cpp) decompresses the archive and registers virtual script paths. The per-script records stay in memory while the game runs. On first load, the loader decodes the record and declares the class and its nested classes before resolving their references. Godot owns static storage and per-instance field values. Native initializers populate them in the usual order. All three modes load linked classes without parsing GDScript.

The default exporter captures VM instructions only for functions that require fallback. The full-bytecode exporter captures every function before static initializers can populate inline caches. The archive stores symbolic references to global slots, operators, built-in methods, accessors and constructors. The loader resolves these in the target engine before executing VM code. Strict templates omit the interpreter and the VM binding loader.

### How a function becomes native

```mermaid
flowchart TD
    A["Function events"] --> B{"Typed body?"}
    B -->|Yes| C["Typed LLVM instructions"]
    B -->|No| D{"Frame body?"}
    D -->|Yes| E["IR + runtime calls"]
    D -->|No| F{"Strict export?"}
    F -->|Yes| H["Fail export"]
    F -->|No| I["Keep VM function"]
    C --> G["Register native entry"]
    E --> G
```

Rust keeps a context for each script and a stack of temporary LLVM modules.
The typed generator processes events as they arrive.
For release targets with inline frame operations, Rust also records the events for each frame.
[Type inference](inference.md#compiler-architecture) uses these events to analyze branches, loops and calls across scripts.
The frame generator uses the results to select numeric operations and guards.

The [typed generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/function.rs) handles numbers, booleans, enums, vectors and [math structures](math.md#colors-vectors-and-transforms).
For each script, Rust interns type descriptors with the Godot type kind, built-in tag, native class, script identity and container element types. Arguments, results, local variables, temporary slots and instance field references carry these declarations. Class identity lets the compiler distinguish a typed receiver from a dynamic argument even when both have a zero built-in tag.

A [field view](frames.md#typed-field-access) gives a typed body access to selected instance and static variables.
A compact enum can also have a full-width native entry for values outside its range.

The [frame generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/native.rs) uses Godot storage for arguments, local variables and references.
It can mix LLVM arithmetic with calls to [Godot operations](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/variant.cpp).
A call into Godot can stay inside a native function.

At `await`, the engine saves the frame in `GDScriptFunctionState`. The signal resumes the function at the corresponding LLVM block.

### Runtime selection

```mermaid
flowchart TD
    A["Load the pack"] --> B{"Fingerprint matches?"}
    B -->|No| X["Stop startup"]
    B -->|Yes| S{"VM forced?"}
    S -->|Yes| C{"Full bytecode?"}
    C -->|No| X
    C -->|Yes| V["Run linked bytecode"]
    S -->|No| M{"Native entry?"}
    M -->|Yes| D["Invoke native entry"]
    M -->|No| L{"Linked VM body?"}
    L -->|Yes| V
    L -->|No| K["Fail class load"]
    D --> E{"Native result"}
    E -->|Success| F["Return to caller"]
    E -->|Suspended| G["Save frame"]
    G -->|Signal| D
    E -->|Error| H["Report error and stop the call"]
```

The fingerprint covers the ABI, profile, execution mode, forced fallback selection, sorted script paths and source text.
The [loader](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/register_types.cpp) compares it with the digest in the template.
The runtime distinguishes lambdas on the same line by compilation order. [Adapters](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/runtime.h) handle each calling convention.

A failed type check can select a general Godot operation inside native code.
Once the function starts, a script error ends that call. Replaying the bytecode could repeat side effects.

## Game libraries

The [release templates](install.md#export-a-game-with-the-downloads-only) serve every game, so they cannot contain its scripts.
For them the exporter links the script objects into one library per architecture:

1. It writes the tables that a linked template compiles from `bindings.gen.cpp` as LLVM IR, with one adapter per typed function.
2. LLD links that object with the script objects. The library imports nothing, so no target SDK is needed. A Mac can build the Windows DLL.
3. Godot's exporter copies the library next to the game, signs it on macOS or stores it in the APK.
4. At startup the template checks the ABI name and the fingerprint, then fills a table with the addresses of its runtime functions.

Calls to the engine take one more indirect jump than in a linked template. Typed calls that arrive from the VM or a `Callable`
read their argument types from a table. Loops and calls inside the compiled code do not change.

A linked template keeps its own tables and never opens a library.

## Shader compiler

The [shader compiler](shaders.md) is experimental. Source builds with RenderingDevice include it by default. Release editors include it too.
It chooses the environment for the exported game independently of the editor's graphics driver.

```mermaid
flowchart TD
    A["GLSL · linked glslang IR"] --> B["MLIR · shader dialect"]
    B --> C["Material graph and loop optimizations"]
    C --> K["MLIR · spirv.module"]
    K --> D["MLIR SPIR-V serializer"]
    D --> E["SPIR-V 1.3–1.6 · Vulkan 1.1–1.3"]
    D --> F["SPIR-V 1.3 · Vulkan 1.1"]
    E --> G["Desktop and mobile drivers"]
    F --> H["WebGPU resource adaptation"]
    E --> L["SPIRV-Cross"]
    F --> L
    L --> M["Compatibility · GLSL 330 or GLSL ES 300"]
    H --> I["Tint · WGSL"]
    I --> J["WebGPU"]
```

The [WebGPU baker](web.md#shader-conversion) packages WGSL. The browser uses
glslang and Tint for missing variants. The [Compatibility baker](gpu.md#bake-compatibility-shaders)
packages vertex and fragment GLSL together. The driver compiles and links each pair.
