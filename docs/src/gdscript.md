# GDScript support

The GDScript compiler uses LLVM to compile functions ahead of time for the CPU. Shaders use a separate [compiler based on MLIR](shaders.md).

The compiler selects a path for each function. By default a script can contain both native and VM functions.
[Strict mode](settings.md#strict-mode) rejects VM functions at export and missing native bindings at load time.

| Category | What the compiler supports |
|---|---|
| Values | `Variant`, strings, [vectors, colors, shapes and transforms](math.md#colors-vectors-and-transforms), objects and references, `is` and `as` |
| Collections | Arrays and dictionaries, including typed collections, indexed reads and writes, iteration |
| Expressions | Arithmetic, integer division and remainder, exponentiation, shifts, comparisons and short-circuit logic |
| Control flow | `if`, `while`, `for`, `range`, `break`, `continue`, `match`, ternary expressions |
| Functions | `void`, default arguments, closures that capture variables and `self`, `await` on signals and coroutines |
| Calls | Methods on objects, built-in types and engine classes, static methods, Godot and GDScript functions, `super` and cross-script calls |
| State | [Typed access to instance fields and static variables](frames.md#typed-field-access), properties, global names and autoloads |
| Initialization | Instance fields (`@implicit_new`), `@onready` fields (`@implicit_ready`), static class fields (`@static_initializer`) |
| Conversions | Explicit constructors and `as`, mixed numeric expressions, assignments, arguments and return values |
| Debugging | `assert` with or without a message, `breakpoint` in the Godot debugger |

## Conversions and calls

The scalar code generator uses LLVM instructions for `bool`, `int` and `float`. It checks the input range before `fptosi`. Godot's constructor handles NaN, infinities and values outside the `int64` range. It also converts dynamic values, strings, vectors and collections. Debug builds check implicit assignments with `Variant::can_convert_strict`. For example, `int("17")` is valid, but assigning a `Variant` containing a string to an `int` variable raises an error.

Godot handles dispatch when the target of a cross-script call is unknown. If argument types differ, Godot checks and converts the arguments before entering the native body. When the compiler cannot emit a native body, the default export retains bytecode for that function. The loader resolves its references before execution. A missing target binding causes a load error. An error inside a native body stops execution without retrying the bytecode.

## Class initialization

A [compiler patch](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/patches/0007-native-initializers.patch) routes generated initializers through the same LLVM generator and binding mechanism as ordinary methods. Each class, including each nested class, has its own key. Godot determines the call order. Static fields receive their values before `_static_init()`, instance fields before `_init()` and `@onready` fields before `_ready()`. Instance initializers run from the base class to the derived class.

The [test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/tests/project/initializers.gd) creates two nodes of the same class. It checks initialization order, independent instance fields, shared static state and access to a child node through `@onready`. After updating the compiler, export the pack again and rebuild the matching template.

## Debugging and assert optimization

In debug builds, a failed `assert` reports the function name, source file, line number and message. For a scalar condition with a literal message or no message, Rust emits a failure branch and adds `llvm.assume` to the success block. Local LLVM passes simplify subsequent computations even at O0.

```gdscript
func positive(n: int) -> bool:
    assert(n > 0, "positive input required")
    return n > 0
```

In the [LLVM IR test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/tests.rs), two identical comparisons collapse into one and the failure branch remains. A dynamic message or a condition involving `Variant` uses a Godot frame. As in the VM, debug builds evaluate both the condition and the message expression even when the assertion succeeds.

To test `breakpoint`, run a debug template with `--debug`. In the local debugger, `lv` shows local variables and `c` continues execution. Without an attached debugger, execution continues immediately.

In release builds, the generator skips `breakpoint` and the entire `assert`, including the condition and message expressions. A removed assertion gives the optimizer no reason to assume the condition is true. In the example above, `positive(-1)` returns `false` without an error in release builds.
