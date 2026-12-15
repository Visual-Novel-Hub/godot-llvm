# Frames and the ABI

The application binary interface (ABI) defines how compiled functions exchange values with Godot. A frame stores arguments, local variables and temporary values.

## Linked frames in ABI 17

The editor records the stack size, temporary slots, argument and return types, constants and nested lambdas for each function. The [class loader](architecture.md#linked-class-metadata) reconstructs the frame layout from the executable. A native entry uses its index in the linked table. A VM body uses its own instruction stream and target-specific bindings.

## Frames and local values

[Clang](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/build.rs) precompiles [frame slot operations](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/frame.cpp) to bitcode for macOS, Linux, Android and Windows on ARM64 and x86-64, and for Web on wasm32. The [backend](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/frame.rs) selects the target module and links it before O2 even without whole-project LTO. The wrappers use integer and vector operations without platform headers. The target export profile supplies the CPU settings.

- The analyzer checks calls to built-in methods, utilities and accessors. For these calls, the editor passes the type, operation kind and name index. The template resolves pointers at load time. The runtime checks actual types before the call. Object files contain no addresses from the editor process.
- Direct stack access requires the expected `Variant` layout. The compiler records the stack size and the base of temporary storage during export. The loader restores both before the first call. Godot handles reference values and incompatible types. The 32-bit ARM and x86 targets use the general frame wrappers.
- In release builds, local scalars and vectors can stay in private LLVM slots. Scalar replacement of aggregates (SROA) and promotion to SSA eliminate memory accesses where possible, including across loop back edges. Generated code synchronizes affected slots before runtime access, flushes all pending writes before `await` and updates the line number with a direct store. Debug builds retain the standard debugger frame.
- For `Array[int]`, `Array[float]` and arrays of `Color` or `Vector2/3/4`, numeric loops without callbacks can fetch the data address and element stride once. Godot checks the element types of parameters first. If resizing or suspension is possible, the frame-based loop fetches the length and element again at each step.

## LLVM 23.1 and the Variant layout

Release builds can inline slot operations when a Godot slot occupies 24 bytes. The tag takes the first 4 bytes and the payload starts at offset 8. The [assignment code](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/frame.cpp) checks both tags and, when needed, the expected type. For `nil`, `bool`, numbers, integer and floating-point vectors, `Rect2`, `Rect2i`, `Plane`, `Quaternion` and `Color`, it writes the tag separately and copies [16 bytes using `b128`](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/payload.ll). This preserves partially initialized data such as `Vector3` payloads and skips the padding between the tag and payload. Strings, collections, objects and other types use `godot_llvm_rt_assign`. The engine manages reference counts.

The [LLVM Language Reference](https://releases.llvm.org/23.1.0/docs/LangRef.html#byte-type) recommends using a concrete type when known. Arithmetic uses `i64`, `double` and SIMD. In an experiment using `b128` to write a private slot back to the frame, `alloca b128` survived O2. With `memcpy`, LLVM splits the copy and keeps the loop value in a `phi i64`. [Regression tests](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/tests.rs) check both cases and object emission for nine OS and architecture combinations. The game tests also ran on macOS ARM64 and in Chromium with both Web threading modes.

The [C API wrappers](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/llvm.rs) use [LLVMGetOrInsertFunction and LLVMConstFPFromBits](https://releases.llvm.org/22.1.0/docs/ReleaseNotes.html#changes-to-the-c-api). Repeated requests check the signature, and scalar `double` literals retain their exact bit patterns. Inkwell loads `payload.ll` with `LLVMParseIRInContext2`. Because [LLVM 23 checks target features](https://releases.llvm.org/23.1.0/docs/ReleaseNotes.html#changes-to-the-llvm-ir), portable frame operations use the exported project's CPU settings. They must use only operations available on all target CPUs for the architecture.
