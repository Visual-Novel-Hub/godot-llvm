# Dynamic dispatch

For `receiver.offset_leaf(1)`, the compiler knows the name when it exports the game. If `receiver` is a `Variant`, the object and its script can change between calls. The runtime first finds the method on the current receiver. The selected function then determines whether the call runs native code or bytecode.

## What survives a script change?

In the [dispatch test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/tests/project/features.gd), [`Other`](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/tests/project/fallback.gd) extends `RefCounted` and its `offset_leaf(x)` returns `x + 7`. The subclass `OverrideLeaf` overrides the method to return `x + 19`.

```gdscript
var receiver: Variant = RefCounted.new()
receiver.set_script(Other)
var saved: Callable = receiver.offset_leaf

for implementation in [Other, OverrideLeaf, Other]:
    if receiver.get_script() != implementation:
        receiver.set_script(implementation)
    print(receiver.offset_leaf(1), " ", saved.call(1))
```

The three lines print `8 8`, `20 20`, then `8 8`. Reading the method creates a standard `Callable` with the object's identity and the method name. Each invocation checks the object's current script. All instances of the same script share one index, so the runtime needs no extra dispatch pointer in each `Variant`.

## Calling a method

The [loader](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/register_types.cpp) interns project names as `StringName` values and classifies common operations by name. The [runtime entry](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/variant.cpp) `godot_llvm_rt_call` checks the receiver type. For example, `size()` on an array can use a [built-in operation](runtime.md#calls-on-built-in-values), while a script can define its own `size()`.

For calls on objects, callables and signals with up to two arguments, the runtime uses a small stack array. The array holds pointers to the existing argument slots. Longer calls use the general argument buffer. The short paths for `Callable.call`, `Callable.call_deferred` and `Signal.emit` use Godot's own APIs, so deferred calls still go through the message queue.

In release builds a short call on a non-null object can go straight to its virtual `callp`. Debug builds keep the lifetime checks in `Variant::callp`. The diagram follows an ordinary object method call.

```mermaid
flowchart TD
    A["Object.callp"] --> B{"Script instance?"}
    B -->|Yes| C["Start at the current script"]
    C --> D["Look up the method in this class"]
    D -->|Method found| E["GDScriptFunction.call"]
    D -->|No method| F{"Base script?"}
    F -->|Yes| G["Move to the base script"]
    G --> D
    B -->|No| H["Look up the engine MethodBind"]
    F -->|No| H
```

[GDScriptInstance::callp](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/patches/0043-script-dispatch.patch) checks each valid script in order. For `_ready`, Godot runs the implicit initialization chain first. A class with an index has an entry for every method it declares. If the name is absent or identifies a field or signal, the search continues in the base class. A class without an index uses its usual `member_functions` map.

The first matching method wins. If the script reports `CALL_ERROR_INVALID_METHOD`, Godot can try an engine method. An argument error ends the call. Godot does not retry it on a base class or engine method.

### Signals, callables and native classes

A few calls skip `Variant::callp` and its builtin method lookup because the receiver type fixes the target. `Signal.connect` with a `Callable` and optional integer flags, `Signal.disconnect` and `Callable.bind` call the engine's own methods. `Node.new()` and other native class constants without arguments call `GDScriptNativeClass::_new`, which instantiates the class through `ClassDB`. Other argument types and counts keep Godot's dispatch.

Calls on `self`, static calls through a script class and `Script.new()` keep the path above.

### Choosing the function body

The index returns a `GDScriptFunction *`. [GDScriptFunction::call](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/patches/0044-native-call-entry.patch) selects `call_impl<true>` for a native body. In a mixed build the same lookup can find a bytecode function and select `call_impl<false>`. Both paths share the thread's recursion counter and preserve argument checks, defaults and typed container validation.

[Strict mode](settings.md#strict-mode) removes the VM path. Running a [full-bytecode build](settings.md#full-bytecode) with `GODOT_LLVM_DISABLE=1` skips construction of the dispatch index and uses the VM. See [runtime selection](architecture.md#runtime-selection) for load failures and suspended calls.

## Reading a member

For a named read, `GDScriptInstance::get` uses the same index. The entry determines what the caller receives.

| Expression | Result |
|---|---|
| `receiver.offset_leaf` | A `Callable` bound to the owner and name. The method runs when called. |
| `receiver.advanced` | A `Signal` bound to the owner and name. |
| `receiver.score` for a plain field | The current value in `members[index]` on this instance. |
| `receiver.score` with an indexed getter | The result of calling the getter once with zero arguments. |

Only the receiver's own member layout supplies field offsets. It includes inherited fields. If the search reaches a field in a base table, Godot resumes ordinary property lookup. Writes keep their existing setter and type checks.

A missing entry can still name a constant, static variable, nested class or field whose getter needs ordinary lookup. Each such name sets bit `hash & 63` in the class's 64-bit `aot_slow_names` mask. A custom `_get` sets every bit because it can handle arbitrary names.

On a miss, a set bit sends the read through ordinary GDScript lookup. A collision in this mask only adds a lookup. A clear bit lets the search continue to the base script. If all indexed classes decline the read, Godot can try an engine property. Encountering a class without a usable index also restores ordinary GDScript lookup.

### Names on self and engine properties

GDScript reads a method or signal named on `self`, such as `pressed.connect(_on_pressed)`, like a property. In a native frame the runtime walks the same index from the instance's current script and builds the `Callable` or `Signal` without going through `Object::get`. A miss with a set bit, a field entry or a class without an index sends the read through the ordinary path. So a subclass with `_get` still receives the name first, as it does in Godot.

The same walk tells the runtime when a script cannot claim a name at all. If every class in the chain has an index, no entry for the name and a clear bit, the script instance would decline the read. A write also requires that no class declares `_set`. The runtime then uses the [cached engine accessor](runtime.md#properties) for the receiver's class, as it does for an object without a script.

## Probing the index

After loading the class members and functions, [bind_dispatch](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/metadata.cpp) builds two parallel arrays. Each byte in `aot_tags` describes one slot in `aot_dispatch`. A slot holds the interned key, an optional function pointer and an integer. Nonnegative integers identify field offsets in the member array. The values `-1` and `-2` identify methods and signals respectively.

The script owns the names and functions, so the index can use their addresses without storing pointers in the exported pack. If construction fails or a method name conflicts with another member, the class uses its ordinary maps. Clearing or recompiling a script discards the index.

The [shared SwissTable-style lookup](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/swiss.h) also serves [constant integer dictionaries](runtime.md#typed-dictionaries). The dispatch table uses the cached `StringName` hash and a power-of-two capacity of at least 16 slots, sized for at most 7/8 occupancy.

1. Check slot `(hash >> 3) & (capacity - 1)`. An exact key pointer match succeeds. An empty slot proves absence because insertion always tries this slot first and the table never removes entries.
2. If another key occupies the slot, compare `hash & 127` against all 16 tags in its group. Check the full interned key pointer for every candidate. Even identical 32-bit hashes can name different members.
3. After checking candidates, an empty tag (`128`) ends the search. Otherwise advance by one group, then two, then three, wrapping around the table. The search visits at most the number of groups in the table.

The dispatch test pairs the method `dispatch_aZ` with the field `dispatch_b9`. Their complete hashes match, so only the key check distinguishes them. The [probe test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/tests/swiss.cpp) forces identical hashes across four groups and checks the wraparound order `3 → 0 → 2 → 1` and a miss in a full table.
