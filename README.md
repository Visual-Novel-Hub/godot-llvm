# godot-llvm

godot-llvm compiles GDScript functions ahead of time (AOT) for Godot 4.8-stable. The editor module receives `GDScriptCodeGenerator` events and calls Rust synchronously through a C ABI. The compiler builds LLVM IR in memory as its only intermediate representation. LLVM emits object files directly. Godot retains the bytecode for project loading and calls through the virtual machine (VM).

The build uses **Godot 4.8 with ten patches**. AOT requires a custom editor and export template. The build applies the patches to a local copy of the engine under `target/` and leaves your system installation untouched. No GDExtension is required.

## Quick start

Install Rust with edition 2024 support, Python 3.12+ with `venv`, the `patch` utility, LLVM 23.1 with its shared library, Clang 23 and the standard Godot build tools for your platform. On macOS, use Xcode. The scripts look for Homebrew LLVM in `/opt/homebrew/opt/llvm@23`. For other installations, set `LLVM_SYS_231_PREFIX` or put the matching `llvm-config` on your `PATH`.

```sh
python3 scripts/verify.py
```

This command builds a test editor, exports the [test project](tests/project/main.gd), links two minimal templates and runs each with AOT enabled and disabled. The presets target macOS ARM64 and Linux x86-64. Set `JOBS` to control build parallelism. Binaries, packs and logs go in `target/smoke/`.

The test compares AOT and VM results. It checks native call traces, including 343 calls to `mul_add` at `int64` boundaries and one call with an argument conversion. It also checks lambdas on the same line, side effects in short-circuit expressions and two coroutine resumptions inside a loop.

[Additional cases](tests/project/features.gd) cover collections, objects, math, inheritance, autoloads and class state. [Conversion and debugging tests](tests/project/checks.gd) compare AOT and VM behavior for NaN, infinities and `int64` limits. They check error messages and line numbers, local debugger stops and resumption. Separate checks cover division by zero, project fingerprint mismatches and ELF headers for two Android API 24 ABIs. They also verify relocatable WebAssembly objects and their thread features for both debug and release. These cross-export checks require neither an Android device nor Emscripten.

To check just the Rust backend on Apple Silicon, run the following commands.

```sh
export LLVM_SYS_231_PREFIX=/opt/homebrew/opt/llvm@23
cargo test --locked --offline
cargo clippy --locked --offline --all-targets -- -D warnings
```

[Cargo.toml](Cargo.toml) selects Inkwell 0.11.0 with `llvm23-1-prefer-dynamic`. The sources for `llvm-sys 231.0.5` are in `vendor/rust`. The [build script](build.rs) locates Clang through `llvm-config --bindir`. To use a separate installation, set `GODOT_LLVM_CLANG` to the absolute path of `clang++` version 23. SCons selects the system compiler for the engine. When upgrading from an earlier ABI, rebuild the editor, export the project again and relink the template. For profile-guided optimization (PGO), collect a new profile.

In the tested Homebrew build of LLVM 23.1.7 for Apple Silicon, `libLLVM.23.1.dylib` requires macOS 26.0 or later. To run the editor on an older system, use a compatible LLVM build. The game template does not link against LLVM.

## Building your project

[scripts/build.py](scripts/build.py) verifies the source archive's SHA-256 digest, extracts Godot under `target/`, applies the [patches](patches) and loads the [module](modules/godot_llvm) through `custom_modules`. It forwards build options to SCons. Enable the modules your game needs. The test configuration in `verify.py` disables most of the engine.

This macOS ARM64 example uses the `macOS` preset from the test project.

```sh
python3 scripts/build.py platform=macos arch=arm64 target=editor
engine=$(python3 scripts/build.py --prepare | tail -1)
project="$PWD/tests/project"
mkdir -p target/game
"$engine/bin/godot.macos.editor.arm64" --headless --path "$project" \
  --export-pack macOS "$PWD/target/game/example.pck"

python3 scripts/build.py platform=macos arch=arm64 target=template_release \
  godot_llvm_generated="$project/.godot/godot-llvm/macos/arm64/release"
cp "$engine/bin/godot.macos.template_release.arm64" target/game/example
GODOT_LLVM_TRACE=1 ./target/game/example --headless
```

For debugging, use `--export-pack-debug`, `template_debug` and the `debug` directory. After changing scripts, export the pack again and relink the template. Distribute the resulting template with its matching pack. Only the editor build needs Rust and LLVM.

| Setting | Purpose |
|---|---|
| `godot_llvm/export/enabled` | Enables AOT export in the project settings. Enabled by default. |
| `godot_llvm/export/generated_directory` | Root output directory. Defaults to `res://.godot/godot-llvm`. |
| `godot_llvm/<arch>/cpu`, `godot_llvm/<arch>/features` | LLVM options in the export preset. Defaults are `generic` and an empty string. |
| `godot_llvm_cpu`, `godot_llvm_features` | Expected values when building the template. Configure C++ flags for the engine separately. |
| `GODOT_LLVM_TRACE=1` | Prints the names of completed native functions and the signatures of unbound methods. |
| `GODOT_LLVM_TRACE_BINDINGS=1` | Prints bindings when a script loads. With `GODOT_LLVM_TRACE=1`, adds the path and class to each completed function's name. |
| `GODOT_LLVM_DISABLE=1` | Runs the same pack on the VM. |

The target manager supports macOS, Linux, Windows, Android and Web. It creates a separate `TargetMachine` for each selected architecture and emits position-independent code. For Android, set `gradle_build/min_sdk` in the preset and the matching `ndk_platform=android-<API>` in SCons. The default API level is 24. The `godot_llvm.objects` manifest lists only the objects emitted for the build. SCons checks the platform, architecture, build profile, CPU, features and Android API level.

### WebAssembly

Use a desktop editor built with LLVM's WebAssembly backend. Both Web presets target `wasm32-unknown-emscripten`. Rust runs on the editor host. Emscripten is required only when building the Godot Web template. Activate the SDK in your shell before building the template (tested with Emscripten 6.0.13).

| Test preset | `variant/thread_support` | SCons | Directory under `web/wasm32/` |
|---|---|---|---|
| `Web` | Off | `threads=no` | `nothreads/release` |
| `Web Threads` | On | `threads=yes` | `threads/release` |

Using the editor and paths from the macOS example above, build the single-threaded template with these commands.

```sh
editor="$engine/bin/godot.macos.editor.arm64"
"$editor" --headless --path "$project" --export-pack Web "$PWD/target/game/web.pck"
python3 scripts/build.py platform=web arch=wasm32 target=template_release threads=no \
  godot_llvm_generated="$project/.godot/godot-llvm/web/wasm32/nothreads/release"
```

Set `custom_template/release` in the Web preset to `$engine/bin/godot.web.template_release.wasm32.nothreads.zip` using the absolute path. Run `"$editor" --headless --path "$project" --export-release Web "$PWD/target/game/index.html"` and serve the output over HTTP. Keep the Web display driver active in the browser. The `--headless` flag in these commands applies only to the desktop editor. For debug builds, use `--export-pack-debug`, `template_debug`, the `debug` directory, `custom_template/debug` and `--export-debug`.

For the threaded build, use `"Web Threads"` for both exports, the matching settings in the table and `godot.web.template_release.wasm32.zip`. Serve the game with cross-origin isolation enabled for shared memory. The exporter appends `+atomics,+bulk-memory` for threaded builds and `-atomics` otherwise. SCons checks the mode automatically. Pass only your additional CPU features in `godot_llvm_features`.

### Whole-project optimization and profiling

In release builds, you can enable link-time optimization (LTO) and profiling independently. Both are off by default. The [verification script](scripts/verify_feedback.py) performs both exports, then builds and runs both templates. On macOS ARM64, it also inspects LLVM disassembly to verify cross-script inlining and array reads.

```sh
python3 scripts/verify_feedback.py
```

For your own project, use the variables from the build example above. For LTO alone, export once with `GODOT_LLVM_LTO=1` and build the template. With LTO, Rust merges script bitcode in memory before O2 and emits one object per architecture. The `godot_llvm.objects` manifest identifies the objects in the current build. Older object files may remain in the same directory.

```sh
editor="$engine/bin/godot.macos.editor.arm64"
gen="$project/.godot/godot-llvm/macos/arm64/release"
profile="$PWD/target/game/training.prof"
GODOT_LLVM_LTO=1 GODOT_LLVM_PROFILE_GENERATE=1 "$editor" --headless --path "$project" \
  --export-pack macOS "$PWD/target/game/train.pck"
python3 scripts/build.py platform=macos arch=arm64 target=template_release godot_llvm_generated="$gen"
cp "$engine/bin/godot.macos.template_release.arm64" target/game/train
GODOT_LLVM_PROFILE_OUT="$profile" ./target/game/train --headless --quit-after 1500

GODOT_LLVM_LTO=1 GODOT_LLVM_PROFILE_USE="$profile" "$editor" --headless --path "$project" \
  --export-pack macOS "$PWD/target/game/example.pck"
python3 scripts/build.py platform=macos arch=arm64 target=template_release godot_llvm_generated="$gen"
cp "$engine/bin/godot.macos.template_release.arm64" target/game/example
```

For training, run a representative gameplay scenario and exit normally. If the run collected data, it overwrites the profile on exit. For functions that use a Godot stack frame, the code generator instruments branches and records operand type pairs in dynamic expressions. The [profile format](src/profile.rs) starts with a fingerprint of the sources and ABI, followed by one `site value count` triple per line. Repeat training after source changes. Export fails if the profile does not match the project or if profile generation and use are both enabled.

On the second export, LLVM receives branch weights and the generated code checks the most frequent types first. All type checks and fallback paths remain in place. The instrumented build locks its counters, so measure performance with the final template.

## Architecture

- [events.py](modules/godot_llvm/editor/events.py) generates forwarding methods from a Godot header when building the editor. The [generator](modules/godot_llvm/editor/generator.cpp) passes types and addresses to Rust. An unknown operation disqualifies the entire function from AOT compilation.
- [Rust](src/lib.rs) owns the script's LLVM context and a stack of temporary modules. As events arrive, the compiler builds two versions of each function in LLVM IR. For compact enum arguments it also keeps a native version that accepts the full range of values. In other cases it emits one version per function.
- The [typed code generator](src/function.rs) specializes functions that use numbers, `bool`, enums and vectors. It represents `bool` as `i1` inside the function and `int32_t` at the C ABI boundary. Integer operations omit `nsw` and `nuw`. Division, remainder and shifts compile directly when the right operand is a safe constant. For variable operands, the frame-based generator checks the divisor or shift count in LLVM IR.
- The [Variant code generator](src/native.rs) emits branches and direct calls to [Godot wrappers](modules/godot_llvm/variant.cpp). The engine prepares arguments, stores locals and manages object lifetimes. The native body receives a frame pointer and a resume point number. At `await`, the engine saves the frame in `GDScriptFunctionState`. The signal returns control to the corresponding LLVM block.
- The compiler merges successful modules, verifies them before and after O0 or O2, and writes them through `TargetMachine`. An object file appears under its final name only after a successful write. An LLVM failure stops the export.
- The generated [bindings.gen.cpp](modules/godot_llvm/editor/compile.cpp) contains symbol declarations and the binding table. [Adapters](modules/godot_llvm/runtime.h) select the ABI for each function. The loader checks the project SHA-256 digest, signature and frame sizes. It distinguishes lambdas on the same line by compilation order.

## GDScript coverage

| Category | What the compiler supports |
|---|---|
| Values | `Variant`, strings, `Vector2/3/4`, `Transform2D/3D`, objects and references, `is` and `as` |
| Collections | Arrays and dictionaries, including typed collections, indexed reads and writes, iteration |
| Expressions | Arithmetic, integer division and remainder, exponentiation, shifts, comparisons and short-circuit logic |
| Control flow | `if`, `while`, `for`, `range`, `break`, `continue`, `match`, ternary expressions |
| Functions | `void`, default arguments, closures that capture variables and `self`, `await` on signals and coroutines |
| Calls | Methods on objects, built-in types and engine classes, static methods, Godot and GDScript functions, `super` and cross-script calls |
| State | Instance fields, properties, static variables, global names and autoloads |
| Initialization | Instance fields (`@implicit_new`), `@onready` fields (`@implicit_ready`), static class fields (`@static_initializer`) |
| Conversions | Explicit constructors and `as`, mixed numeric expressions, assignments, arguments and return values |
| Debugging | `assert` with or without a message, `breakpoint` in the Godot debugger |

The scalar code generator uses LLVM instructions for `bool`, `int` and `float`. It checks the input range before `fptosi`. Godot's constructor handles NaN, infinities and values outside the `int64` range. It also converts dynamic values, strings, vectors and collections. Debug builds check implicit assignments with `Variant::can_convert_strict`. For example, `int("17")` is valid, but assigning a `Variant` containing a string to an `int` variable raises an error.

Godot handles dispatch when the target of a cross-script call is unknown. If argument types differ, Godot checks and converts the arguments before entering the native body. A function runs on the VM if the generator encounters an unknown event, cannot resolve a global variable or finds no suitable binding. An error inside a native body stops execution without retrying the bytecode.

### AOT fast paths

ABI `godot-llvm/12` stores class, field, method and function names in a shared project table. The editor passes numeric indices to LLVM. The template creates each `StringName` once at load time. **Export the project again and relink the template after upgrading.** SCons rejects the old manifest format.

Godot's VM (`gdscript_vm.cpp`) uses a jump table for opcode dispatch. AOT emits LLVM blocks and branches directly. [Structured match events](patches/0008-match-hooks.patch) let the compiler optimize branches on integers and enums. For four or more consecutive keys, [Rust](src/native.rs) checks the index bounds and generates a table of block addresses with `indirectbr`. Multiple keys can share a branch. Short or sparse sets use `switch i64`. For patterns with `when`, bindings, duplicate keys or other types, native code preserves the original sequence of checks.

The [runtime](modules/godot_llvm/variant.cpp) checks actual operand types before taking fast paths for numbers and vectors. It uses Godot's data layout and `real_t` type. `Variant::evaluate` handles other combinations.

### Calls, properties and collections

When upgrading to ABI 12, rebuild the editor, export the project again and rebuild the template. Repeat training if you use PGO.

- Before a release export, the editor collects signatures of simple functions with `int` or `float` arguments and return values. An exact match lets a static call go directly to the LLVM function, even across files. For `self` and typed instances, the runtime checks the actual script. Godot dispatches instance calls when a method is overridden, the receiver differs or tracing is enabled. Inlined static calls produce no separate trace events.
- For calls that Godot has already bound to an engine method, the editor selects a specialization by class, name and argument count. The runtime checks the receiver and actual types. Direct calls cover `Node3D.rotate_y`, `Node3D.look_at` with a single target, `CharacterBody3D.move_and_slide`, `Camera3D.project_ray_normal`, `ShaderMaterial.set_shader_parameter`, `Input.is_action_pressed` and `Input.get_vector` with default options. Godot handles explicit optional arguments, conversions and dynamic calls.
- Specialized property access covers `position`, `rotation`, `scale`, `basis`, `transform` and their global counterparts on `Node3D`, plus `velocity` on `CharacterBody3D`. The cache holds verified getters and setters for each concrete class. Reads of `Basis` and `Transform3D` can reuse result storage of the same type. Setters call the standard engine methods, including change notifications.
- For other core methods, the runtime caches `MethodBind` per thread. If the analyzer has validated a call, the runtime checks argument count and types. Eligible signatures involving `bool`, `float` and `Vector2/3/4` use `ptrcall`. Other exact matches can use `validated_call`. Godot's standard call path handles conversions, variadic calls and omitted arguments.
- Native code reads instance fields directly from the frame. An [engine patch](patches/0010-member-lifetime.patch) updates a generation counter when an instance is destroyed or its field storage is replaced. The active frame then rechecks the owner, instance and storage before accessing a field.
- `GET_MEMBER` and `SET_MEMBER` use `ClassDB` for built-in properties of `self`, as in the VM. For ordinary non-indexed core properties, the runtime checks accessor signatures and caches the getter and setter. Named access on arbitrary scripted objects preserves custom handlers.
- In release builds, expressions such as `x in [1, 2, 3]` can compile to LLVM comparisons without allocating an array. This requires an integer `x` and a temporary list of 1–16 integer constants. If the actual type differs, the runtime constructs the array and invokes Godot's operator.
- The runtime specializes `size()`, `is_empty()`, `duplicate()`, scalar appends and minimum and maximum searches on `Array[int]` and `Array[float]`. A fast path formats a single integer with `%d` in a stack buffer for widths up to 64 characters. Godot handles more complex formats.
- In functions with a Godot frame, numeric and vector locals can stay in static single assignment (SSA) form across assignments. After `if/else`, `phi` nodes merge values and their availability flags. The fallback path reproduces operations and line numbers in source order. Short dynamic chains of 2–4 operations using `+`, `-`, `*` or `/` get extra branches based on pairs of numeric and vector type tags. Other combinations use Godot's general operator.
- Typed loops over `PackedByteArray`, `PackedInt32Array`, `PackedInt64Array`, `PackedFloat32Array`, `PackedFloat64Array` and `PackedVector2/3/4Array` can read the buffer directly without boxing each element in a `Variant`. Frame-based functions specialize iteration and integer indexing, including negative indices. Godot manages writes, shared ownership and copying.

Compiled code can call runtime functions without executing bytecode. The [integration tests](tests/project/features.gd) exercise these paths.

### Frames and local values in ABI 12

[Clang](build.rs) precompiles [frame slot operations](src/frame.cpp) to bitcode for macOS, Linux, Android and Windows on ARM64 and x86-64, and for Web on wasm32. The [backend](src/frame.rs) selects the target module and links it before O2 even when whole-project LTO is disabled. The wrappers use integer and vector operations without platform headers. The target export profile supplies the CPU settings.

- For validated calls to built-in methods, utilities and accessors, the editor passes the type, operation kind and name index. The template resolves pointers at load time. The runtime checks actual types before the call. Object files contain no addresses from the editor process.
- Direct stack access requires the expected `Variant` layout. The compiler and loader check stack sizes and the base of the temporary storage area at export and binding time. Godot handles reference values and incompatible types. The 32-bit ARM and x86 targets use the general frame wrappers.
- In release builds, local scalars and vectors can stay in private LLVM slots. Scalar replacement of aggregates (SROA) and promotion to SSA eliminate memory accesses where possible, including across loop back edges. Generated code synchronizes affected slots before runtime access, flushes all pending writes before `await` and updates the line number with a direct store. Debug builds retain the standard debugger frame.
- For `Array[int]`, `Array[float]` and arrays of `Vector2/3/4`, numeric loops without callbacks can fetch the data address and element stride once. Godot checks the element types of parameters first. If resizing or suspension is possible, the frame-based loop fetches the length and element again at each step.

### Typed dictionaries

The compiler propagates the key and value types of `Dictionary[K, V]` to indexing, `get`, `has`, `size` and `is_empty`. Reads of numbers and vectors can feed the next SSA expression directly. A slot pointer is used only up to the next load. Mutable dictionaries use a single Godot backing store. Writes go through `Dictionary::set` and iteration uses `Dictionary::next`, preserving insertion order, shared references and class type checks.

For read-only constants available at export time with 16–65,536 integer key-value pairs, [Rust](src/dictionary.rs) builds a SwissTable-style index. In release builds with frame bitcode, a lookup compares 16 seven-bit tags at once, checks the full key and probes the next group on collisions. Incompatible types and shared references use the standard path. The index increases object file size and serves only reads. The [dictionary benchmarks and separate hashbrown bitcode test](benchmarks/dictionaries/README.md) describe these constraints.

### LLVM 23.1 and the Variant layout

Release builds can inline slot operations when a Godot slot occupies 24 bytes. The tag takes the first 4 bytes and the payload starts at offset 8. The [assignment code](src/frame.cpp) checks both tags and, when needed, the expected type. For `nil`, `bool`, numbers and `Vector2/3/4`, it writes the tag separately and copies [16 bytes using `b128`](src/payload.ll). This preserves partially initialized data such as `Vector3` payloads and skips the padding between the tag and payload. Strings, collections, objects and other types use `godot_llvm_rt_assign`. The engine manages reference counts.

The [LLVM Language Reference](https://releases.llvm.org/23.1.0/docs/LangRef.html#byte-type) recommends using a concrete type when known. Arithmetic uses `i64`, `double` and SIMD. In an experiment using `b128` to write a private slot back to the frame, `alloca b128` survived O2. With `memcpy`, LLVM splits the copy and keeps the loop value in a `phi i64`. [Regression tests](src/tests.rs) check both cases and object emission for nine OS and architecture combinations. Game execution was tested on macOS ARM64 and in Chromium with both Web threading modes.

The [C API wrappers](src/llvm.rs) use [LLVMGetOrInsertFunction and LLVMConstFPFromBits](https://releases.llvm.org/22.1.0/docs/ReleaseNotes.html#changes-to-the-c-api). Repeated requests check the signature, and scalar `double` literals retain their exact bit patterns. Inkwell loads `payload.ll` with `LLVMParseIRInContext2`. Because [LLVM 23 checks target features](https://releases.llvm.org/23.1.0/docs/ReleaseNotes.html#changes-to-the-llvm-ir), portable frame operations use the exported project's CPU settings. They must use only operations available on all target CPUs for the architecture.

### Enums and Variant

An [engine hook](patches/0009-enum-abi.patch) passes the analyzer's types to the [generator](modules/godot_llvm/editor/generator.cpp) before enums become `Variant::INT`. The generator selects an 8-, 16-, 32- or 64-bit representation based on the range of values. It uses zero extension for nonnegative values up to `UINT32_MAX` and sign extension for negative values. GDScript allows other integers in enum arguments. A pre-call check prevents truncation. If a value does not fit, Godot prepares the arguments and selects the full-width native body before executing the first script instruction.

```gdscript
enum Hue { RED, GREEN, BLUE }

func hue_number(x: Hue) -> int:
    return int(x)
```

After O2, LLVM returns the original byte for this function. The simplified IR below omits ABI attributes.

```llvm
define i8 @hue_number(i8 %x) {
    ret i8 %x
}
```

The compiler narrows a return value only when the function forwards an argument through safe conversions. For `return x + 1`, the result stays 64 bits wide. The compiler supports direct conversions between enums and `Variant`, including `return x as Hue`, and can return `typeof(x)` for a `Variant` argument. The adapter extracts the tag or integer value and boxes the result for Godot. The size of `Variant` stays the same. An enum accessed as an object still exposes its values as a dictionary.

### Math in LLVM SSA

The [shared code generator](src/math.rs) takes unboxed values and emits LLVM IR. It handles fully typed functions and individual expressions in functions with a Godot frame. In this example, `dt` can be a dynamic argument.

```gdscript
if clampf(x + dt * rate, 0.0, 100.0) >= 50.0:
    update_display()
```

When the types match, LLVM performs the multiplication, addition, clamping and comparison without intermediate `Variant` values. The condition controls the branch directly. If subsequent code needs the result, the generator writes it to the final slot. Operations can consume the previous result in sequence. Typed assignments to locals let the computation continue on the next line. A property access, arbitrary call, branch or `await` ends the chain. In frame-based functions, a single inexpensive operation may still use a direct runtime call.

Control passes to a block of standard Godot operations if an actual type differs from the expected type, a temporary slot might release a reference or an integer operand is unsafe. All checks precede the result store. Calls with side effects run only once. Both paths are part of the native function.

| Operation | Supported features |
|---|---|
| Numbers | Arithmetic, comparisons, unary and bitwise operations, shifts, remainder and `**`. Integer exponentiation checks the range of the `pow` result before converting it to `int64`. |
| Bounds and signs | `absi`, `absf`, `signi`, `signf`, `mini`, `minf`, `maxi`, `maxf`, `clampi`, `clampf`. Generic `min`, `max` and `clamp` require arguments of the same numeric type. |
| Rounding | `floori`, `floorf`, `ceili`, `ceilf`, `roundi`, `roundf` and numeric versions of `abs`, `sign`, `floor`, `ceil`, `round` |
| Interpolation | `lerpf`, `inverse_lerp`, `move_toward` |
| Angles | `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `deg_to_rad`, `rad_to_deg` |
| Other functions | `sqrt`, `pow`, `exp`, `log`, `fmod`, `is_nan`, `is_inf`, `is_finite` |

Release builds set LLVM's `contract` flag on `fadd`, `fsub` and `fmul`. On supported CPUs this allows fused multiply-add (FMA) with a single rounding step. The low bits of a result can differ from the VM's result, including near a comparison threshold. Reassociation of sums and assumptions that inputs exclude NaN or infinity remain disabled. Debug builds omit `contract`. LLVM may implement a math function by calling a system library.

### Vectors and transforms

In builds with `real_t = float`, typed `Vector2`, `Vector3` and `Vector4` values use `<2 x float>`, `<3 x float>` and `<4 x float>`. The compiler supports constants, constructors from coordinates, component reads and writes, negation, component-wise arithmetic, and scalar multiplication and division. The external C ABI passes vectors by address. The compiler uses 4-byte alignment and loads exactly three coordinates for `Vector3`. In a typed `for i in n` loop with an integer bound, LLVM can keep the counter and vectors in registers.

The compiler emits SSA for `Vector2` and `Vector3` calls to `move_toward` with a `float` step. The step may be negative. The operation returns the target itself when the distance is below `0.00001` or the step reaches the target. For methods with a dynamically typed second vector, the compiler checks that its type matches the receiver's type. A mismatch sends the original arguments to Godot.

The generator supports `dot`, `length`, `length_squared`, `distance_to`, `distance_squared_to`, `normalized` and `direction_to`. Normalizing a zero vector or a vector whose squared length is NaN or infinite returns a zero vector. This path omits the engine warning for nonnumeric input.

In frame-based functions, `Transform2D * Vector2`, `Basis * Vector3` and `Transform3D * Vector3` use Godot's matrix components. The generator accounts for column storage in `Transform2D` and row storage in `Basis`. Double-precision vectors and matrices use the engine implementation. The editor and template must use the same precision.

The [vector loop benchmarks](benchmarks/vectors/README.md) measure pure computation. Workloads that call the engine also incur dispatch and object access costs.

### Class initialization

A [compiler patch](patches/0007-native-initializers.patch) routes generated initializers through the same LLVM generator and binding mechanism as ordinary methods. Each class, including each nested class, has its own key. Godot determines the call order. Static fields receive their values before `_static_init()`, instance fields before `_init()` and `@onready` fields before `_ready()`. Instance initializers run from the base class to the derived class.

The [test](tests/project/initializers.gd) creates two nodes of the same class. It checks initialization order, independent instance fields, shared static state and access to a child node through `@onready`. Bytecode remains available for project loading and fallback execution. After updating the compiler, export the pack again and rebuild the matching template.

## Debugging and assert optimization

In debug builds, a failed `assert` reports the function name, source file, line number and message. For a scalar condition with a literal message or no message, Rust emits a failure branch and adds `llvm.assume` to the success block. Local LLVM passes simplify subsequent computations even at O0.

```gdscript
func positive(n: int) -> bool:
    assert(n > 0, "positive input required")
    return n > 0
```

In the [LLVM IR test](src/tests.rs), two identical comparisons collapse into one and the failure branch remains. A dynamic message or a condition involving `Variant` uses a Godot frame. As in the VM, debug builds evaluate both the condition and the message expression even when the assertion succeeds.

To test `breakpoint`, run a debug template with `--debug`. In the local debugger, `lv` shows local variables and `c` continues execution. Without an attached debugger, execution continues immediately.

In release builds, the generator skips `breakpoint` and the entire `assert`, including the condition and message expressions. A removed assertion gives the optimizer no reason to assume the condition is true. In the example above, `positive(-1)` returns `false` without an error in release builds.

## Sources and dependencies

The `vendor/` directory contains a tar.gz archive of [Godot 4.8-stable](https://github.com/godotengine/godot/tree/4.8-stable) sources and licenses, the [SCons 4.11.1](https://pypi.org/project/SCons/4.11.1/) Python package and the sources of all Cargo dependencies, including Inkwell 0.11.0. The [Cargo configuration](.cargo/config.toml) directs Cargo to the vendored sources instead of the registry. The `vendor/hashbrown-0.17.2.crate` archive contains hashbrown sources and licenses for a separate compatibility test. The standard build does not depend on it. Install the build tools, LLVM and platform SDKs on your system.
