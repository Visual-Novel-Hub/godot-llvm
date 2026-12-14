# Calls and collections

## Names and branches

ABI `godot-llvm/12` stores class, field, method and function names in a shared project table. The editor passes numeric indices to LLVM. The template creates each `StringName` once at load time. **Export the project again and relink the template after upgrading.** SCons rejects the old manifest format.

Godot's VM (`gdscript_vm.cpp`) uses a jump table for opcode dispatch. AOT emits LLVM blocks and branches directly. [Structured match events](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/patches/0008-match-hooks.patch) let the compiler optimize branches on integers and enums. For four or more consecutive keys, [Rust](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/native.rs) checks the index bounds and generates a table of block addresses with `indirectbr`. Multiple keys can share a branch. Short or sparse sets use `switch i64`. For patterns with `when`, bindings, duplicate keys or other types, native code preserves the original sequence of checks.

The [runtime](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/variant.cpp) checks actual operand types before taking fast paths for numbers and vectors. It uses Godot's data layout and `real_t` type. `Variant::evaluate` handles other combinations.

## Calls

- Before a release export, the editor collects signatures of simple functions with `int` or `float` arguments and return values. An exact match lets a static call go directly to the LLVM function, even across files. For `self` and typed instances, the runtime checks the actual script. Godot dispatches instance calls if a script overrides the method, the receiver differs or you enable tracing. Inlined static calls produce no separate trace events.
- For calls that Godot has already bound to an engine method, the editor selects a specialization by class, name and argument count. The runtime checks the receiver and actual types. Direct calls cover `Node3D.rotate_y`, `Node3D.look_at` with a single target, `CharacterBody3D.move_and_slide`, `Camera3D.project_ray_normal`, `ShaderMaterial.set_shader_parameter`, `Input.is_action_pressed` and `Input.get_vector` with default options. Godot handles explicit optional arguments, conversions and dynamic calls.
- For other core methods, the runtime caches `MethodBind` per thread. For calls that pass the analyzer checks, the runtime checks argument count and types. Eligible signatures involving `bool`, `float` and `Vector2/3/4` use `ptrcall`. Other exact matches can use `validated_call`. Godot's standard call path handles conversions, variadic calls and omitted arguments.

## Properties

- Specialized property access covers `position`, `rotation`, `scale`, `basis`, `transform` and their global counterparts on `Node3D`, plus `velocity` on `CharacterBody3D`. The cache holds verified getters and setters for each concrete class. Reads of `Basis` and `Transform3D` can reuse result storage of the same type. Setters call the standard engine methods, including change notifications.
- Native code reads instance fields directly from the frame. An [engine patch](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/patches/0010-member-lifetime.patch) updates a generation counter when Godot destroys an instance or replaces its field storage. The active frame then rechecks the owner, instance and storage before accessing a field.
- `GET_MEMBER` and `SET_MEMBER` use `ClassDB` for built-in properties of `self`, as in the VM. For ordinary non-indexed core properties, the runtime checks accessor signatures and caches the getter and setter. Named access on arbitrary scripted objects preserves custom handlers.

## Arrays and expressions

- In release builds, expressions such as `x in [1, 2, 3]` can compile to LLVM comparisons without allocating an array. This requires an integer `x` and a temporary list of 1–16 integer constants. If the actual type differs, the runtime constructs the array and invokes Godot's operator.
- The runtime specializes `size()`, `is_empty()`, `duplicate()`, scalar appends and minimum and maximum searches on `Array[int]` and `Array[float]`. A fast path formats a single integer with `%d` in a stack buffer for widths up to 64 characters. Godot handles more complex formats.
- In functions with a Godot frame, numeric and vector locals can stay in static single assignment (SSA) form across assignments. After `if/else`, `phi` nodes merge values and their availability flags. The fallback path reproduces operations and line numbers in source order. Short dynamic chains of 2–4 operations using `+`, `-`, `*` or `/` get extra branches based on pairs of numeric and vector type tags. Other combinations use Godot's general operator.
- Typed loops over `PackedByteArray`, `PackedInt32Array`, `PackedInt64Array`, `PackedFloat32Array`, `PackedFloat64Array` and `PackedVector2/3/4Array` can read the buffer directly without boxing each element in a `Variant`. Frame-based functions specialize iteration and integer indexing, including negative indices. Godot manages writes, shared ownership and copying.

Compiled code can call runtime functions without executing bytecode. The [integration tests](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/tests/project/features.gd) exercise these paths.

## Typed dictionaries

The compiler propagates the key and value types of `Dictionary[K, V]` to indexing, `get`, `has`, `size` and `is_empty`. Reads of numbers and vectors can feed the next SSA expression directly. The compiler uses a slot pointer only until the next load. Mutable dictionaries use a single Godot backing store. Writes go through `Dictionary::set` and iteration uses `Dictionary::next`, preserving insertion order, shared references and class type checks.

For read-only constants available at export time with 16–65,536 integer key-value pairs, [Rust](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/dictionary.rs) builds a SwissTable-style index. In release builds with frame bitcode, a lookup compares 16 seven-bit tags at once, checks the full key and probes the next group on collisions. Incompatible types and shared references use the standard path. The index increases object file size and serves only reads. The [dictionary benchmarks and separate hashbrown bitcode test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/dictionaries/README.md) describe these constraints.
