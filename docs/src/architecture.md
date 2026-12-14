# Architecture

The editor compiles scripts. The template runs them. Only the editor needs Rust and LLVM.
The game keeps Godot's bytecode so the engine can load scripts and run functions that lack a native binding.

## Export and link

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
2. The [editor](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/compile.cpp) finds scripts in files and resources. It sorts their paths. Release exports first collect signatures for direct calls across scripts.
3. [Generated methods](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/events.py) forward `GDScriptCodeGenerator` events. The [C++ generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/generator.cpp) passes types and addresses to Rust through a synchronous C interface.
4. [Rust](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/lib.rs) builds LLVM intermediate representation (IR) in memory. It verifies the modules before and after optimization. LLVM's `TargetMachine` emits position-independent objects.
5. The editor writes the binding table and [manifest](settings.md#export-files). [SCons](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/SCsub) checks the target settings and links the listed files with Godot.

An unknown generator event disqualifies one function. A failure during LLVM verification or object emission stops the export.
The exporter removes the previous manifest before compilation. It publishes the new manifest after the registry and objects succeed.

## How a function becomes native

```mermaid
flowchart TD
    A["Function events"] --> B{"Typed body?"}
    B -->|Yes| C["Typed LLVM instructions"]
    B -->|No| D{"Frame body?"}
    D -->|Yes| E["IR + runtime calls"]
    D -->|No| F["Keep VM function"]
    C --> G["Register native entry"]
    E --> G
```

The compiler builds candidate bodies as events arrive. Rust holds a context per script and a stack of temporary LLVM modules. The diagram shows the selection result.
The [typed generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/function.rs) handles numbers, booleans, enums and vectors.
A compact enum can also have a full-width native entry for values outside its range.

The [frame generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/native.rs) uses Godot storage for arguments, local variables and references.
It can mix LLVM arithmetic with calls to [Godot operations](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/variant.cpp).
A call into Godot can stay inside a native function.

At `await`, the engine saves the frame in `GDScriptFunctionState`. The signal resumes the function at the corresponding LLVM block.

## Runtime selection

```mermaid
flowchart TD
    A["Load the pack"] --> B{"AOT active and<br/>digest matches?"}
    B -->|No| V["Run bytecode"]
    B -->|Yes| C{"Key and<br/>signature match?"}
    C -->|No| V
    C -->|Yes| D["Invoke native entry"]
    D --> E{"Native result"}
    E -->|Success| F["Return to caller"]
    E -->|Suspended| G["Save frame"]
    G -->|Signal| D
    E -->|Error| H["Report error and stop the call"]
```

The fingerprint covers the ABI, profile, sorted script paths and source text.
The [loader](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/register_types.cpp) compares it with the digest in the template.
The runtime distinguishes lambdas on the same line by compilation order. [Adapters](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/runtime.h) handle each calling convention.

A failed type check can select a general Godot operation inside native code.
Once the function starts, a script error ends that call. Replaying the bytecode could repeat side effects.
