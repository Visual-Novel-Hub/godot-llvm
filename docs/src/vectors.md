# Vector math

How much time does GDScript spend on the math itself?
The [benchmark script](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/vectors/project/lanes.gd) runs a dependent loop for each vector type.
It measures the function call and the loop. It excludes process startup and printing.

## Work through one iteration

```gdscript
func three(x: Vector3, n: int) -> Vector3:
    var y := Vector3(0.5, -0.5, 1.25)
    for i in n:
        x = (x + y) * 0.99999 - y * 0.5
    return x
```

Start with `x = (1, 2, 3)`. The following values use decimal arithmetic before floating-point rounding.

| Expression | X | Y | Z |
|---|---:|---:|---:|
| `x + y` | 1.5 | 1.5 | 4.25 |
| `(x + y) * 0.99999` | 1.499985 | 1.499985 | 4.2499575 |
| `y * 0.5` | 0.25 | −0.25 | 0.625 |
| Next `x` | 1.249985 | 1.749985 | 3.6249575 |

Each step depends on the previous vector. The CPU can still update all coordinates in parallel.
The same expression works on two or four components.

## What LLVM emits

For the ARM64 release build, LLVM moves the constant term `-y * 0.5` outside the loop.
The inner loop for `Vector3` has five instructions. The listing uses a local label for the branch target.

```text
loop:
    fadd.4s  v4, v0, v2
    mov.16b  v0, v3
    subs     x2, x2, #1
    fmla.4s  v0, v1, v4
    b.ne     loop
```

`fadd` adds the vector components. The move loads the constant term into the accumulator.
`fmla` multiplies the sum by the scale and adds it to the accumulator with one rounding step.
The other two instructions decrement the counter and repeat the loop.

`Vector2` uses two single-precision lanes. `Vector3` and `Vector4` use four.
For `Vector3` the code loads and stores exactly three components.
No engine call occurs inside these loops. See [numeric operations](math.md) for floating-point limits.

## Results for 180,000 iterations

| Type | VM | AOT | AOT + LTO | VM / (AOT + LTO), 95% interval |
|---|---:|---:|---:|---:|
| `Vector2` | 1,575.5 µs | 214.5 µs | 216.0 µs | 7.25× (6.95–7.37) |
| `Vector3` | 1,815.0 µs | 214.0 µs | 220.5 µs | 8.28× (7.90–8.62) |
| `Vector4` | 1,869.5 µs | 214.0 µs | 214.5 µs | 8.68× (8.28–8.85) |

The test used an Apple M5 Pro, macOS 26.6.2 ARM64, Godot 4.8-stable, ABI 12 and LLVM 23.1.7.
Both release templates used `optimize=speed` and CPU `generic`. Neither used profile data.
The VM ran the LTO executable with `GODOT_LLVM_DISABLE=1`. All modes printed the same vector values.

### How to read the ratios

The test runs all six possible orders of the three modes.
Each block contains one warm-up and seven timed calls per type and mode.
The table reports the median of the six block medians for each mode.

For each block, divide the VM median by the AOT + LTO median.
The median of these six ratios gives the speedup.
This explains why dividing the displayed times can give a slightly different number.
The intervals use 10,000 bootstrap samples of the six blocks. A small sample limits precision.

LTO had no clear benefit on this single script. Each interval for AOT versus AOT + LTO includes 1.
For calls across scripts, [test LTO on your own project](optimization.md).

## Recalculate the table

```sh
python3 benchmarks/vectors/measure.py benchmarks/vectors/abi12.csv
```

In the [raw CSV](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/vectors/abi12.csv), `old` means AOT, `new` means AOT + LTO and `vm` means bytecode.
The script labels the second mode `SSA` in its output.
Follow the [build recipe](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/vectors/README.md#reproducing-the-results) to collect fresh samples.

## Estimate the effect on a frame

Suppose a frame takes 16 ms. A loop takes 2 ms of that time.
If the loop runs eight times faster, it takes 0.25 ms. With all other work unchanged, the frame takes 14.25 ms.

Measure the whole frame separately. In the [demo with Metal rendering](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/drednout/README.md#rendering-with-metal), the fullscreen scene used about 8.52 ms of GPU time per 9.32 ms frame.
The test found no measurable FPS improvement.
