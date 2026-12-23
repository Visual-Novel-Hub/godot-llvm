# Engine calls

This benchmark compares three ways to call an engine method from GDScript:

- **VM** runs the bytecode of the wrapper template with `GODOT_LLVM_DISABLE=1`.
- **MethodBind** is the default release export. Calls go through `godot_llvm_rt_bound`.
- **Wrapper** is an export with the experimental `GODOT_LLVM_ENGINE_CALLS=on`. Calls go through C++ functions compiled into the template. See [the runtime](../../docs/src/runtime.md#calls).

The [December 23, 2026 samples](abi17-macos-arm64.csv) used an Apple M5 Pro, macOS 26.6.2 ARM64, Godot 4.8, ABI 17, LLVM 23.1 at O3 without LTO or PGO, and `template_release optimize=speed`. The compiler was revision `451de4b` with the wrapper prototype applied. Times are per loop iteration and include the loop and its arithmetic.

| Workload | VM | MethodBind | Wrapper | MethodBind / wrapper, 95% CI | VM / wrapper, 95% CI |
|---|---:|---:|---:|---:|---:|
| `read_vector` | 9.4 ns | 16.7 ns | 8.6 ns | 1.95× [1.92 … 1.99] | 1.09× [1.08 … 1.10] |
| `read_integer` | 6.8 ns | 16.4 ns | 4.2 ns | 4.05× [3.87 … 4.08] | 1.66× [1.63 … 1.69] |
| `read_flag` | 9.2 ns | 16.5 ns | 4.0 ns | 4.20× [4.05 … 4.28] | 2.32× [2.23 … 2.37] |
| `write_vector` | 13.6 ns | 23.3 ns | 6.8 ns | 3.49× [3.41 … 3.59] | 2.01× [1.98 … 2.10] |
| `turn` | 15.5 ns | 19.2 ns | 13.7 ns | 1.40× [1.39 … 1.41] | 1.13× [1.11 … 1.16] |
| `shift` | 15.6 ns | 31.2 ns | 15.2 ns | 2.07× [1.84 … 2.11] | 1.03× [0.91 … 1.07] |
| `steer` | 49.3 ns | 85.0 ns | 36.3 ns | 2.33× [2.16 … 2.41] | 1.37× [1.27 … 1.39] |
| `read_property` | 18.6 ns | 10.1 ns | 8.6 ns | 1.18× [1.15 … 1.22] | 2.17× [2.13 … 2.18] |
| `write_property` | 15.9 ns | 10.3 ns | 8.4 ns | 1.24× [1.22 … 1.27] | 1.94× [1.78 … 1.99] |
| `name_argument` | 10.8 ns | 24.3 ns | 7.1 ns | 3.45× [3.39 … 3.49] | 1.53× [1.52 … 1.55] |
| `object_argument` | 9.8 ns | 22.5 ns | 6.5 ns | 3.47× [3.42 … 3.61] | 1.52× [1.49 … 1.58] |
| `object_result` | 23.9 ns | 28.1 ns | 14.2 ns | 1.98× [1.95 … 2.00] | 1.67× [1.65 … 1.72] |
| `name_property` | 23.4 ns | 23.2 ns | 13.9 ns | 1.68× [1.66 … 1.71] | 1.68× [1.66 … 1.71] |
| `object_property` | 24.7 ns | 26.2 ns | 16.7 ns | 1.56× [1.53 … 1.58] | 1.46× [1.43 … 1.50] |
| `text_property` | 13.4 ns | 9.3 ns | 6.8 ns | 1.36× [1.30 … 1.44] | 1.97× [1.95 … 2.03] |
| `static_method` | 9.7 ns | 12.2 ns | 4.2 ns | 2.87× [2.77 … 2.95] | 2.30× [2.17 … 2.37] |
| `untyped` | 16.0 ns | 9.9 ns | 10.3 ns | 0.97× [0.96 … 0.98] | 1.57× [1.53 … 1.59] |
| `untyped_script` | 38.0 ns | 16.7 ns | 16.7 ns | 1.00× [0.99 … 1.00] | 2.28× [2.24 … 2.31] |
| `engine_callback` | 79.8 ns | 58.8 ns | 57.2 ns | 1.04× [0.99 … 1.04] | 1.41× [1.36 … 1.42] |
| `control` | 6.7 ns | 1.2 ns | 1.2 ns | 1.00× [0.99 … 1.02] | 5.58× [5.44 … 5.63] |

The first nine rows pass numbers and vectors in registers. `steer` makes three calls per iteration. `turn` calls `rotate_y`, which already had a handwritten path in the runtime. `read_property` and `write_property` use `node.position` and `node.z_index`.

The next seven rows read their operands from `Variant` slots:

- `name_argument` calls `has_meta` with a name and `object_argument` calls `is_ancestor_of` with a node.
- `object_result` calls `get_child` with an omitted argument.
- `name_property`, `object_property` and `text_property` use `name`, `owner` and `editor_description`.
- `static_method` calls `Thread.is_main_thread`.

`untyped` and `untyped_script` call an engine method and a script method on an untyped variable, so both exports look up the name. `engine_callback` emits a signal to a script handler. Both exports enter the handler without a stack frame. `control` makes no engine calls.

All modes printed the same values. Each of the six blocks uses one permutation of the modes, with seven timed trials of 200,000 iterations after a warm-up. Ratios are medians of paired block ratios. Intervals use 10,000 bootstrap samples with seed 731.

These loops do little except call the engine. They do not predict frame time in a game. Other CPUs and platforms were not measured.

## Reproduce

The first command builds the editor and both templates, then measures them. The second repeats only the measurement. Use Python 3.12 or later.

```sh
python3 benchmarks/engine_calls/measure.py target/bench/calls.csv --build target/bench/engine_calls
python3 benchmarks/engine_calls/measure.py target/bench/calls.csv --binaries target/bench/engine_calls
python3 benchmarks/engine_calls/measure.py benchmarks/engine_calls/abi17-macos-arm64.csv
```
