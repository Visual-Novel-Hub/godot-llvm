# Numeric operations

The compiler can keep intermediate results in registers. Static single assignment (SSA) gives each result a distinct name.
LLVM can then combine operations across an expression or a loop.

[Type inference](inference.md) can select numeric operations for dynamic operands. A guard checks the actual type before the operation.

## Math in LLVM SSA

The [shared code generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/math.rs) takes unboxed values and emits LLVM IR. It handles fully typed functions and individual expressions in functions with a Godot frame. In this example, `dt` can be a dynamic argument.

```gdscript
if clampf(x + dt * rate, 0.0, 100.0) >= 50.0:
    update_display()
```

When the types match, LLVM multiplies, adds, clamps and compares the values without intermediate `Variant` values. The condition controls the branch directly.
If subsequent code needs the result, the generator writes it to the final slot. Typed assignments to locals let the computation continue on the next line.

Release builds can also combine adjacent branches of a typed expression. In `int(a * b + float(n) * d)`, with three floats and an integer `n`, both products feed the sum directly. The conversions stay in the same expression. If the sum is nonfinite or outside the signed 64-bit range, Godot handles the conversion to `int`.

In release builds, the frame generator also lowers single numeric operations with a known result type. A typed assignment can write the result directly to a parameter, local or member. For a return without conversion, the generator checks the function's declared result type and writes into the return slot. The original temporary must be empty or contain a value of the expected trivial type.

A plain script field can participate in the same expression. A property with an accessor, arbitrary call, branch or `await` ends the chain.

Release builds also specialize individual binary operations with dynamic inputs. For example, in `var drift: Vector2 = p["drift"] * t`, the destination suggests that the dictionary value is a vector. A subsequent vector sum can give the same hint for a sequence of multiplications. The compiler checks the actual types before reading any payload. Integer masks and Boolean comparisons in `match` use the same checks.

The native function uses standard Godot operations in three cases.

- An operand has an unexpected type.
- A temporary slot might release a reference.
- An integer operation could fail.

All checks precede the result store. Calls with side effects run only once. Both paths are part of the native function.

| Operation | Supported features |
|---|---|
| Numbers | Arithmetic, comparisons, unary and bitwise operations, shifts, remainder and `**`. Integer exponentiation checks the range of the `pow` result before converting it to `int64`. |
| Bounds and signs | `absi`, `absf`, `signi`, `signf`, `mini`, `minf`, `maxi`, `maxf`, `clampi`, `clampf`. Generic `min`, `max` and `clamp` require arguments of the same numeric type. |
| Rounding | `floori`, `floorf`, `ceili`, `ceilf`, `roundi`, `roundf` and numeric versions of `abs`, `sign`, `floor`, `ceil`, `round` |
| Interpolation | `lerpf`, `inverse_lerp`, `move_toward` |
| Hyperbolic | `sinh`, `cosh`, `tanh` |
| Angles | `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `deg_to_rad`, `rad_to_deg` |
| Other functions | `sqrt`, `pow`, `exp`, `log`, `fmod`, `is_nan`, `is_inf`, `is_finite` |

LLVM 23 has intrinsics for the three hyperbolic functions above. The target may implement them using a system library. GDScript calls to `asinh`, `acosh` and `atanh` still use Godot utilities.

## Math modes

Set `GODOT_LLVM_FAST_MATH` before starting the editor. The default is `balanced`.
The editor reads the setting once and uses it for both compilers. It applies to LLVM code for release scripts and to MLIR code for shaders.
For example, to test faster math on an Android export, run

```sh
GODOT_LLVM_FAST_MATH=fast GODOT_LLVM_SHADER_IR=on \
  "$editor" --path "$project" --export-pack Android "$PWD/game.zip"
```

| Mode | GDScript release (LLVM) | Shaders (MLIR) |
|---|---|---|
| `strict` | Omit optional fast-math flags. | Mark eligible floating-point arithmetic with `NoContraction`. Explicit `fma` calls remain fused. |
| `balanced` | Permit multiply-add contraction for single-precision vector math. Round GDScript double multiplication and addition separately. | Preserve source precision and contraction controls. |
| `fast` | Permit reassociation and contraction including doubles, reciprocal division and approximations for selected LLVM math intrinsics. | At O2 and O3, fuse eligible single-use float32 products and sums. Narrow eligible medium or low precision chains in Vulkan stages that already require Float16. |

Debug script exports omit fast-math flags in all modes. The compiler never assumes all values are finite.
Even a small rounding difference can change a branch, a pixel or an animation at a `fposmod` boundary.
Compare outputs and frame times on your target before shipping `fast`.
Math mode is independent of `godot_llvm/export/strict`, which controls compiler fallback.

Changing the mode invalidates the shader cache key. Restart the editor, export again and relink the template.
Regenerate training profiles after a mode change. The [shader compiler](shaders.md) requires a source build.

## Integers and booleans

The typed generator uses `i1` for booleans and `int32_t` at the C interface.
Integer operations omit the LLVM flags `nsw` and `nuw`. These flags would let LLVM assume that signed or unsigned overflow cannot occur.

Division, remainder and shifts can use direct instructions for safe constant operands.
For variable operands, the frame generator checks the divisor or shift count in LLVM IR.

## Colors, vectors and transforms

In builds with `real_t = float`, typed `Vector2`, `Vector3` and `Vector4` values use `<2 x float>`, `<3 x float>` and `<4 x float>`. The compiler supports constants, constructors from coordinates, component reads and writes, negation, component-wise arithmetic, and scalar multiplication and division. The external C ABI passes vectors by address. The compiler uses 4-byte alignment and loads exactly three coordinates for `Vector3`. In a typed `for i in n` loop with an integer bound, LLVM can keep the counter and vectors in registers.

A typed `Color` uses four single-precision lanes in RGBA order. The generator supports channel access, arithmetic, `lerp`, `clamp`, `lightened`, `darkened`, `inverted` and `get_luminance`. A three-channel constructor defaults to opaque alpha. Unary minus computes one minus each channel, including alpha. The `inverted()` method preserves alpha.

For floating-point vectors, the generator also supports `lerp`, component-wise `min`, `max`, `clamp`, their scalar forms, and `abs`, `ceil`, `floor` and `round`. The two-dimensional cross product returns a scalar and the three-dimensional version returns a vector.

The compiler emits SSA for `Vector2` and `Vector3` calls to `move_toward` with a `float` step. The step may be negative. The operation returns the target itself when the distance is below `0.00001` or the step reaches the target. For methods with a dynamically typed second vector, the compiler checks that its type matches the receiver's type. A mismatch sends the original arguments to Godot.

The generator supports `dot`, `length`, `length_squared`, `distance_to`, `distance_squared_to`, `normalized` and `direction_to`. Normalizing a zero vector or a vector whose squared length is NaN or infinite returns a zero vector. This path omits the engine warning for nonnumeric input.

Typed functions can read and write the position and size of `Rect2` and `AABB`, the normal and distance of `Plane`, and the four components of `Quaternion`. They can use transform axes, origins and the basis of a `Transform3D`. Constructors that assemble components, such as `Rect2(position, size)` and `Transform3D(basis, origin)`, can use the typed path. The compiler embeds constant components directly in LLVM IR. Other operations, such as quaternion multiplication, keep Godot's semantics through the frame path.

In both typed and frame-based functions, `Transform2D * Vector2`, `Basis * Vector3` and `Transform3D * Vector3` use Godot's matrix components. The generator accounts for column storage in `Transform2D` and row storage in `Basis`. Double-precision vectors and matrices use the engine implementation. The editor and template must use the same precision.

The [vector loop benchmarks](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/vectors/README.md) measure pure computation. Workloads that call the engine also incur dispatch and object access costs.

## Enums and Variant

An [engine hook](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/patches/0009-enum-abi.patch) passes the analyzer's types to the [generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/generator.cpp) before enums become `Variant::INT`. The generator selects an 8-, 16-, 32- or 64-bit representation based on the range of values. It uses zero extension for nonnegative values up to `UINT32_MAX` and sign extension for negative values. GDScript allows other integers in enum arguments. A pre-call check prevents truncation. If a value does not fit, Godot prepares the arguments and selects the full-width native body before executing the first script instruction.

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
