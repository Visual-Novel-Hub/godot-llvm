# Calls and collections

## Names and branches

ABI `godot-llvm/17` stores class, field, method and function names in a shared project table. The editor passes numeric indices to LLVM. The template creates each `StringName` once at load time. **Export the project again and relink the template after upgrading.** SCons rejects the old manifest format.

The default and full-bytecode templates include Godot’s VM (`gdscript_vm.cpp`), which uses a jump table for opcode dispatch. [Strict mode](settings.md#strict-mode) removes this interpreter loop. AOT emits LLVM blocks and branches directly. [Structured match events](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/patches/0008-match-hooks.patch) let the compiler optimize branches on integers and enums.

For four or more consecutive keys, [Rust](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/native.rs) checks the index bounds and generates a table of block addresses with `indirectbr`. Multiple keys can share a branch. Short or sparse sets use `switch i64`. For patterns with `when`, bindings, duplicate keys or other types, native code preserves the original sequence of checks.

The [runtime](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/variant.cpp) checks actual operand types before taking fast paths for numbers and vectors. It uses Godot's data layout and `real_t` type. `Variant::evaluate` handles other combinations.

Release builds use Godot's string operations directly for concatenation, equality, inequality and substring tests. A string key can also use the container's own membership test for `Array`, `PackedStringArray` or `Dictionary`. String comparisons can feed a branch without a temporary Boolean `Variant`. Mixed `String` and `StringName` operands retain the general comparison.

## Calls

When the target depends on the receiver, [dynamic dispatch](dynamic-dispatch.md) resolves the method against the object's current script. The compiler can bypass that lookup in the following cases.

- Release builds can skip recursive calls that just return their argument. The compiler checks three conditions. The entire function consists of a single `match typeof(value)`. The only parameter and the result accept any `Variant`. The final wildcard branch contains only `return value`. Each recursive call tests the argument type against the explicit integer cases. Explicit matches and traced calls retain normal dispatch. Instance calls also check that the receiver still has the exact declaring script so a subclass can override the method. Guards, duplicate labels and additional statements disable this shortcut.
- For a release export the editor builds a graph of calls with exact argument and return types. The editor groups mutually recursive functions and checks callees before their callers. Unresolved calls, mutable state, recursion that needs a continuation and operations that require runtime checks stop propagation. Direct calls support `bool`, `int` and `float`. Single-precision builds also support `Vector2`, `Vector3`, `Vector4`, `Color`, `Rect2`, `Plane`, `Quaternion`, `AABB`, `Basis`, `Transform2D` and `Transform3D`.
- Static calls and explicit `super` calls can target a known implementation directly. In [strict mode](settings.md#strict-mode) a function in the graph can also call a method on `self` directly if no exported subclass overrides it. Instance calls outside the [tail loops](#tail-recursion) below retain a receiver check when the target can change. They use Godot dispatch when the check fails or tracing is enabled. Calls that bypass the dispatcher produce no separate trace events.
- For calls that Godot has already bound to an engine method, the editor selects a specialization by class, name and argument count. The runtime checks the receiver and actual types. Direct calls cover `CanvasItem.queue_redraw`, `Node.set_process`, single-argument `Control.get_theme_font` and `Control.get_theme_font_size`, `Node3D.rotate_y`, `Node3D.look_at` with a single target, `CharacterBody3D.move_and_slide`, `Camera3D.project_ray_normal`, `ShaderMaterial.set_shader_parameter`, `Input.is_action_pressed` and `Input.get_vector` with default options. Godot handles explicit optional arguments, conversions and dynamic calls.
- For other core methods, the runtime caches `MethodBind` per thread. For calls that pass the analyzer checks, the runtime checks argument count and types. Eligible signatures involving `bool`, `float` and `Vector2/3/4` use `ptrcall`. Other exact matches can use `validated_call`. Godot's standard call path handles conversions, variadic calls and omitted arguments.
- With [`GODOT_LLVM_ENGINE_CALLS=on`](settings.md#compiler-and-export) the exporter writes C++ wrappers for the engine methods and properties that scripts use. The template compiles them with the engine headers.
  - A call or property whose values are all numbers, vectors or colors passes them in registers, without a `Variant` or `MethodBind`. A wrapped property runs the script's `_get` and `_set` first, as usual.
  - Other values stay in their `Variant` slots, and the wrapper passes their payloads to the method. This covers strings, objects, containers, omitted arguments, static methods and properties such as `Label.text`. The result goes directly to its slot.
  - The wrapper checks that the receiver is alive and has the right class, and that arguments need no conversion. If a check fails, nothing has run yet and the call takes the usual path.
  - Methods that Godot registers in `core`, `scene` and `servers` qualify. Variadic, private and overloaded methods, methods of other modules and extension classes keep their `MethodBind`. Calls on untyped variables look up the name at run time. See the [benchmark](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/engine_calls/README.md).

When the engine calls a script function, for example `_process` or a signal handler, Godot prepares a stack frame. A linked template skips the frame if the function reads and writes only numeric arguments and numeric members of its own instance and calls nothing.

## Tail recursion

A tail call returns the callee’s result immediately. For example, the following function keeps the partial sum in an argument.

```gdscript
static func sum_tail(n: int, acc: int) -> int:
    if n <= 0:
        return acc
    return sum_tail(n - 1, acc + n)
```

In release exports, the compiler turns an eligible self-call into a loop. It evaluates all new arguments before replacing any parameter, so a call can swap two values. Functions that call each other can share a loop when their signatures match and every call within the group is in tail position.

Static functions can span multiple scripts, with or without LTO. Instance methods can share a loop when they call each other on the same script. Each iteration selects the next function and reuses the same storage. Neither case requires native tail-call support on the target CPU.

A recursive instance method can use a loop even when subclasses can override it. The entry point checks the receiver once and keeps normal dispatch for other scripts, including a subclass entering the method through `super`. A strict export can omit that check when none of the methods in the loop have overrides. Traces count completed invocations of the loop, without a separate return event for each iteration.

## Recursion with work after the call

For static functions with an exact `int` result, the editor tries LLVM's accumulator transformation during discovery. For example, the multiplication below normally runs after each recursive call returns.

```gdscript
static func factorial(n: int) -> int:
    if n <= 1:
        return 1
    return n * factorial(n - 1)
```

LLVM can carry the partial product around a loop. The editor accepts the typed version only if every recursive call disappears. The same check applies to integer addition and bitwise AND, OR and XOR.

Release builds also support recursive calls between methods of the same script class through the [frame backend](frames.md). A loop runs each method until it returns or requests a recursive call. In a depth-first traversal the loop saves the caller's slots and the point where it should resume. It visits the child, then resumes the parent with the child's result. These saved frames use heap space proportional to the active depth. The transformation preserves the order of effects and does not cache results.

A final self-call can reuse its frame. The runtime copies arguments before replacing any slots, so a call can swap arguments or forward a shared `Array` or `Dictionary`. Frame tracing preserves logical return events. The generated registry identifies these functions with `invoke_recursive`.

The runtime checks whether releasing the caller's slots could destroy an object early. A reference to a scene node carries no ownership. The runtime checks the reference-count flag in the object ID without dereferencing a potentially freed node. A temporary array of native nodes such as `Array[Marker2D]` or `Array[Marker3D]` can also be released. A local `RefCounted`, a callable or an array that may own script objects keeps the caller alive. The [2D and 3D traversal test](development.md#run-the-pathfinding-test) exercises both frame reuse and returning to a saved neighbor iterator.

The frame loop requires a known call on the declaring class or on `self`. It checks the receiver and argument types at the call site. Overrides and conversions that need Godot dispatch keep the ordinary call path. The loop excludes coroutines, lambdas, optional parameters and variadic functions. Debug exports and the GDScript VM still use the native stack for recursion. Use an explicit loop if deep inputs must also work in those modes.

## Object IDs and weak references

- For a bound `Object.get_instance_id()` call, the runtime reads the full ID held by the receiver's `Variant`. A reference-counted receiver already has a live reference. For other objects the runtime checks that the instance still exists before returning the ID.
- A single-argument `weakref()` call uses Godot's utility implementation directly and moves the result into the destination slot. Each call creates a distinct weak reference. A dictionary assignment still uses `Dictionary.set` to enforce key and value types and read-only state.

## Theme fonts and text

- The compiler interns literal keys for single-argument calls to `Control.get_theme_font` and `Control.get_theme_font_size`. The runtime looks up the current theme on every call, so changes to overrides take effect immediately. Dynamic keys and explicit theme types keep their existing call paths.
- For bound calls to `Font.get_string_size` with one to four arguments, the runtime can call the virtual C++ method directly. It checks the font, text, alignment, width and font size before calling. Other signatures and conversions use the method binding. Godot still measures the text on every call.
- Object method calls skip builtin value dispatch and use Godot's normal call mechanism. The runtime can transfer ownership of a fresh result into its destination slot. Casts between temporary slots can use the reference held by a reference-counted source. Borrowed objects keep their lifetime checks.

## Autoloads and static variables

- ABI 15 adds runtime calls for autoload singletons. Godot registers their global slots after module activation, so the first read resolves the name in the running game. Subsequent reads use the cached index and fetch the current value from Godot's global array. The cache stores one atomic 32-bit entry per project name. Other globals keep their usual lookup.
- In release builds, the compiler can combine an autoload read and an immediate property read when the receiver temporary dies at that point. For a live autoload node and an empty temporary, the runtime calls the normal object getter without copying the receiver into a temporary `Variant`. Every read still invokes the getter. Other receivers and occupied temporaries use the ordinary load and property operations.
- Static variables declared by the current script use the function's declaring script, even when a subclass inherits the method. A script constant keeps its reference alive during access. The frame path reacquires the variable slot for each operation. Eligible [typed methods](frames.md#typed-field-access) borrow the slot once per call.
- On targets that support inline operations, a boolean negation can feed a branch directly. The runtime type check keeps the general operator available for other values.
- Release frame code specializes `== null` and `!= null` with the literal on either side. An object uses Godot's `get_validated_object()` so a freed instance compares equal to null. A nil slot also compares equal. Other operand types retain Godot's general comparison.

## Properties

For a named read such as `target.score` on a scripted object, see [how the script resolves a property](dynamic-dispatch.md#reading-a-member).

- Specialized property access covers `position`, `rotation`, `scale`, `basis`, `transform` and their global counterparts on `Node3D`, plus `velocity` on `CharacterBody3D`. The cache holds checked getters and setters for each concrete class. Reads of `Basis` and `Transform3D` can reuse result storage of the same type. Setters call the standard engine methods, including change notifications.
- Native code reads instance fields directly from the frame. An [engine patch](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/patches/0010-member-lifetime.patch) updates a generation counter when Godot destroys an instance or replaces its field storage. The active frame then rechecks the owner, instance and storage before accessing a field.
- `GET_MEMBER` and `SET_MEMBER` use `ClassDB` for built-in properties of `self`, as in the VM. For ordinary non-indexed core properties, the runtime checks accessor signatures and caches the getter and setter. A GDScript object uses these accessors only when its [dispatch index](dynamic-dispatch.md#names-on-self-and-engine-properties) proves that the script cannot claim the name. Other scripted objects preserve custom handlers.
- The runtime reuses the checked receiver for ordinary object property access. On nodes without a script, and on scripted nodes that decline the name, cached getters can read `CanvasItem.material`, `Control.size`, `Label.text` and `Label.horizontal_alignment` directly.
- For literal shader parameter names, the editor records the interned name. A call that discards the result can set the parameter directly on a validated, reference-counted `ShaderMaterial`. Dynamic names use the general method binding.
- For core `CanvasItem` and `Control` properties, the runtime caches compatible accessors for visibility, modulation, stacking order, scale, rotation and position. A script instance receives the read or write first. If it declines the operation, the runtime checks that the receiver is still alive before using the native accessor.

## Calls on built-in values

For a known receiver the compiler records the method name and receiver type. If the receiver is dynamic, the template can resolve a method by its actual type and name. At startup it builds a read-only table for math structures, arrays and dictionaries using names in the project. The runtime verifies argument types and arity, fills in omitted defaults and calls Godot's validated C++ method. Calls that need conversions or a variable argument list retain Godot's general dispatch.

For example, `Array.map` calls the engine's array implementation. Whether the supplied `Callable` runs natively depends on how that function was compiled.

## Arrays and expressions

- For reads from an `Array` at a constant index from 0 to 65535, the compiler can pass the index directly. The runtime checks the receiver and current bounds on each read. A failed check uses the original indexing operation and its error handling.
- In release builds, expressions such as `x in [1, 2, 3]` can compile to LLVM comparisons without allocating an array. This requires an integer `x` and a temporary list of 1–16 integer constants. If the actual type differs, the runtime constructs the array and invokes Godot's operator.
- The runtime specializes `size()`, `is_empty()`, `duplicate()`, `append()`, `push_back()` and minimum and maximum searches on `Array[int]` and `Array[float]`. A fast path formats a single integer with `%d` in a stack buffer for widths up to 64 characters. Godot handles more complex formats.
- In functions with a Godot frame, numeric and vector locals can stay in static single assignment (SSA) form across assignments. After `if/else`, `phi` nodes merge values and their availability flags. The fallback path reproduces operations and line numbers in source order. Short dynamic chains of 2–4 operations using `+`, `-`, `*` or `/` get extra branches based on pairs of numeric and vector type tags. Other combinations use Godot's general operator.
- Typed loops over `PackedByteArray`, `PackedInt32Array`, `PackedInt64Array`, `PackedFloat32Array`, `PackedFloat64Array`, `PackedColorArray` and `PackedVector2/3/4Array` can read the buffer directly without boxing each element in a `Variant`. Frame-based functions specialize iteration, indexing, writes, appends, size and emptiness checks for all ten packed array types, including `PackedStringArray`. Negative indices count from the end. For `PackedByteArray.encode_s16` and `encode_u16`, the runtime checks the integer offset and writes two bytes directly when both fit. Writes use Godot's vector methods to preserve shared ownership and copy-on-write.
- In release builds, typed numeric, color and vector packed arrays in local variables or parameters can feed LLVM expressions directly. The runtime checks the type and index and obtains writable storage through Godot's copy-on-write API. A single access can cover a read and write at the same stable index. An immediate read after the write can reuse the stored value, including any rounding to float32 or narrowing to byte or int32. A call or control-flow boundary ends this reuse.
- On supported release targets, the compiler inlines the step after the first iteration of a statically typed integer or `range()` loop. It checks the slot types, bounds and integer overflow before updating the counter. The hidden counter survives reassignment of the loop variable. Array iterators reacquire the length and element after each loop body when mutation or suspension is possible.

Compiled code can call runtime functions without executing bytecode. The [integration tests](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/tests/project/features.gd) exercise these paths.

## Typed dictionaries

The compiler propagates the key and value types of `Dictionary[K, V]` to indexing, `get`, `has`, `size` and `is_empty`. Reads of numbers and vectors can feed the next SSA expression directly. The compiler uses a slot pointer only until the next load. Mutable dictionaries use a single Godot backing store. Writes go through `Dictionary::set` and iteration uses `Dictionary::next`, preserving insertion order, shared references and class type checks.

For read-only constants available at export time with 16–65,536 integer key-value pairs, [Rust](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/dictionary.rs) builds a SwissTable-style index. In release builds with frame bitcode, a lookup compares 16 seven-bit tags at once, checks the full key and probes the next group on collisions. Incompatible types and shared references use the standard path. The index increases object file size and serves only reads. The [dictionary benchmarks and separate hashbrown bitcode test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/dictionaries/README.md) describe these constraints.

The [script dispatch index](dynamic-dispatch.md#probing-the-index) shares the same group lookup routine. It uses interned names as keys and builds the table when the script loads.
