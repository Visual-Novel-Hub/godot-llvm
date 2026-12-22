# Type inference in dynamic GDScript

A GDScript variable can hold an integer on one call and a float on the next.
During a release export, godot-llvm can predict the type of each operand.
The compiler uses these predictions to select [numeric operations](math.md) inside a native [frame](frames.md#frames-and-local-values).
The script keeps its original declarations, conversions and calling convention.

A **guard** checks a prediction at run time. A type tag identifies the current type of a Godot `Variant`.
If the check fails, the native code can use the general Godot operation.
The function continues in the same frame.
This path also works in [strict mode](settings.md#strict-mode), where the template has no bytecode interpreter.

## Follow one value

```gdscript
class Card:
    var points = 3

    func score():
        return points

func doubled(card):
    return card.score() * 2

func sample():
    var cards = [Card.new()]
    var first = doubled(cards[0])
    cards[0].set("points", 2.5)
    return [first, doubled(cards[0])]
```

1. The constructor identifies the script class `Card`.
2. The array carries that class to the argument of `doubled`.
3. The compiler finds `score` in `Card`. The method returns the field `points`.
4. The initial value of `points` suggests an integer result. The compiler can select an integer multiply with a guard.

Godot calls `score()` once for each call to `doubled`.
On the first call, the integer path gives `6`.
On the second call, the field contains `2.5`.
The guard rejects the integer path. Godot multiplies the actual value by two and returns `5.0`.

```mermaid
%%{init: {"flowchart": {"rankSpacing": 25, "padding": 8}}}%%
flowchart TD
    A["Save the result of card.score()"] --> C{"Integer tag?"}
    C -->|Yes| D["Multiply two integers"]
    C -->|No| E["Use the general Godot operator"]
    D --> F["Return the product"]
    E --> F
```

A subclass can override `score`. A getter can change other fields.
The guard checks the result after the call. A failed guard never repeats the call.

## Compiler architecture

The [editor](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/compile.cpp) visits the scripts twice for a release export.
The first pass collects information across scripts.
The second pass emits code for the target.
The Rust backend performs type inference before LLVM optimizes the code.

```mermaid
%%{init: {"flowchart": {"rankSpacing": 25, "padding": 8}}}%%
flowchart TD
    B["Record events for each function"] --> C["Collect functions and class data"]
    C --> D["Select a function and argument types"]
    D --> E["Analyze branches and loops"]
    E --> F["Update field and return types"]
    F --> G{"More work?"}
    G -->|Yes| D
    G -->|No| H["Rank candidate signatures"]
    H --> I["Analyze each final frame"]
    I --> J["Emit LLVM IR with guards and Godot calls"]
    P["Optional profile"] --> D
    P --> H
```

The [typed generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/function.rs) processes events as they arrive.
The frame generator records events when the release target supports [inline frame operations](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/frame.rs).
A function can use a frame even when the compiler knows the types of several expressions.

| Component | Responsibility |
|---|---|
| [Editor generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/editor/generator.cpp) | Sends operations, slot identifiers, declarations and class names to Rust. |
| [Program](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/inference/mod.rs) | Stores the events for one function. Selects code paths when it replays the events at export. |
| [Project](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/inference/calls.rs) | Tracks callers, field readers, argument types and return types across functions. |
| [Control flow](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/inference/flow.rs) | Connects blocks and revisits a block when its input changes. |
| [State](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/inference/transfer.rs) | Applies each operation to the current facts about slots and shared collections. |
| [Native generator](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/native.rs) | Emits numeric instructions, guards and calls to the [Godot runtime](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/modules/godot_llvm/variant.cpp). |

### Facts and predictions

A slot holds a parameter, a local variable, a temporary value or a field.
A [Fact](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/inference/types.rs) describes one slot at one point in a function.

| Information | How the compiler uses it |
|---|---|
| Possible types | A test such as `x is Vector3` restricts the types on each branch. |
| Preferred type | A prior call or a field write suggests which type to check first. |
| Script class and element type | The compiler can follow an object through a call, an array or a dictionary. |
| Integer interval | A comparison or a range loop can give bounds for an index. |
| Allocation identity | Two slots can refer to the same mutable collection. |
| Origin of a test | A Boolean result can identify the slot that the condition tested. |

A prediction alone cannot exclude a branch.
For example, a caller can pass a different type through a `Callable`.
Tests with `typeof`, literal null checks and integer cases of `match typeof(x)` can restrict the possible types.
An assignment to the original slot invalidates the link to an earlier test.

A **summary** carries type information between functions.
It can include a script class and the type of a collection element.
Allocation identities, integer intervals and the origins of tests stay in the local analysis.

### Branches and loops

A basic block contains a sequence of instructions with one entry.
The compiler keeps up to three input states per block.
Separate states preserve the relation between operands.

```gdscript
func scale(flag):
    var a
    var b
    if flag:
        a = Vector3.ONE
        b = 2.5
    else:
        a = 10
        b = 20
    return a * b + a
```

The two branches supply the pairs `(Vector3, float)` and `(int, int)`.
The compiler can keep those pairs across other blocks and loop iterations.
If another state exceeds the limit, the compiler merges it into the last state.

The compiler can also copy the code after the join for each branch.
Each branch then enters its own copy of `a * b + a`.
In each copy the operand types no longer depend on the branch, so LLVM can remove the checks.
Every copy keeps its guards. The original code remains for other edges.

The compiler records the types on each edge into the join, so this choice does not depend on the limit of three states.
An `elif` chain or a `match` sends the edges of each inner branch directly to the copies.

```mermaid
%%{init: {"flowchart": {"rankSpacing": 25, "padding": 8}}}%%
flowchart TD
    A{"flag"} -->|true| B["a = Vector3.ONE, b = 2.5"]
    A -->|false| C["a = 10, b = 20"]
    B --> D["Copy: Vector3 arithmetic"]
    C --> E["Copy: integer arithmetic"]
    D --> F["return"]
    E --> F
```

A copy starts after an `endif` or `endmatch` and ends at the next `return`, branch or loop.
If no `return` follows, the copy ends after the last operator whose operand types differ between edges, and the copies rejoin there.
The compiler skips functions with `await`, recursive frame calls or frozen tables.

A loop can change the input to its own first block.
The compiler revisits that block when the input changes.
If an integer interval grows on the return edge, the compiler discards the interval.
Arithmetic overflow also removes the interval.

For a function with `N` events, the compiler allows `48 × N` visits during flow analysis.
If the analysis exceeds that budget, it returns no hints for that pass.
The ordinary frame path remains available.

### Calls and properties

A **signature** lists the argument types for one call.
The compiler analyzes a general case and up to eight candidate signatures per function.
Each candidate can have up to eight parameters.
The compiler can use numeric parameters even when other parameters have unknown types.

The compiler keeps a list of functions that need analysis.
A change to a return type adds the callers to the list.
A change to a field type adds the functions that read that field.
If a result changes eight times for one signature, the next analysis treats the result as unknown.

The compiler keeps field predictions separate for each script class.
If callers pass objects from different script classes, the analysis discards the class prediction for that parameter.
A property with a getter uses the result of that getter.
A setter can change the input before it stores a value.
The compiler therefore skips that assignment when it estimates the stored type.

If the compiler knows the script class, it searches that class and its base classes for the method.
If the class is unknown, the compiler can use a declared return type under two conditions.

- The receiver can be an object.
- Only one method in the analysis matches the name and argument count.

A name match gives a prediction only. Godot still selects the method at run time.
A call with unknown effects clears local predictions about shared contents and fields.
At `await`, the analysis clears the local state.

### Shared arrays and dictionaries

Two variables that refer to the same collection are **aliases**.
The compiler tracks each new literal and copies its identity on assignment.
A new instance at the same place in a loop gets a separate identity from an earlier copy.

```gdscript
func read_pair():
    var values = {-7: 2, 1000: 1.5}
    var other = values
    other[-7] = "changed"
    return values.get(1000, 0.0) * 2.0
```

The write through `other` invalidates the prediction for `-7`.
The prediction for `1000` remains valid.
An unknown key can invalidate all entries in the collection.
The compiler tracks individual entries for literals with up to 32 entries.
Each state holds at most 64 such predictions.

An array read checks the current length.
For a predicted nonnegative index, one unsigned comparison rejects negative indices and indices beyond the last element.
The general operation preserves Godot's rules for negative indices.

Dictionary keys can be negative or sparse.
A numeric read checks the key type, the presence of the key and the value type.
If a check fails, the general operation uses the original arguments, including the default value for `get`.
The native code reads the numeric value immediately. It keeps no pointer to an element across a write or call.

## How the compiler selects code

The compiler can specialize an expression or a function.
The [specialization code](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/native/specialize.rs) keeps the public signature intact.

| Unit | Selection and limits | If a check fails |
|---|---|---|
| Arithmetic chain | Up to four operations and three pairs of operand types. | The general path evaluates the original operators in order. |
| Short function without branches | Up to two numeric versions. The body can contain up to 128 events and 24 numeric steps. | The next version or the original frame handles the call. |
| Function with branches or loops | Two versions of the control flow graph for up to 256 events. The signatures must change an arithmetic prediction. | The entry check can select the second version. Checks inside a loop can use the general operation in the current iteration. |
| Code after a join | Up to three copies of up to 64 events, and at most 192 copied events per join. The operand types of an arithmetic operator must differ between the incoming edges. | Each copy keeps its own guards and general operators. Edges without a copy use the original code. |

A short numeric body can use copies, scalar literals, addition, subtraction and multiplication.
An unused argument can keep its dynamic type.
Versions can share a guard when they require the same type for an argument.
An eligible static call with scalar inputs can enter a numeric body directly.

When the compiler emits two graphs, an entry guard selects one before the first side effect.
The compiler skips graph duplication for suspension, recursive frame calls and frozen tables.
The compiler also skips duplication during profile collection and operator tracing.

[Profile data](optimization.md#train-a-release-build) can change the order of the candidates.
The compiler gives less weight to small samples.
It also considers the number of call sites, possible direct calls, guard costs and body size.

A join can have more edge types than copies.
With a profile, the compiler ranks the edges by how often the training run observed their operand types at the copied operators.
Types that the training run never observed get no copy.
Without a profile, vector operations rank above scalar operations, and earlier edges rank above later ones.
Edges without numeric operators always use the original code.
The profile never removes a guard.

## Read the export report

1. Set the [desktop paths](desktop.md#macos-and-linux) for your project and preset.
2. Export a release pack with `GODOT_LLVM_REPORT_TYPES=1`.

```sh
GODOT_LLVM_REPORT_TYPES=1 "$editor" --headless --path "$project" \
  --export-pack "$preset" "$game.pck" > "$game.types.log" 2>&1
```

3. Find the function in the log. This command uses a function from the [test project](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/tests/project/main.gd).

```sh
grep '::inferred_card_value:' "$game.types.log"
```

A line with `typed` identifies a typed body.
A line with `frame` gives the first reason the compiler chose a frame.
The same line can include counts for individual optimizations.

| Field | What the compiler counts |
|---|---|
| `inferred_operands` | Type hints for dynamic operands |
| `numeric_copies` | Assignments that use a guard for a numeric copy |
| `specializations` | Extra entry paths for short numeric functions |
| `split_blocks` | Arithmetic chains with separate paths for different pairs of types |
| `split_tails` | Joins with separate copies of the following code for different incoming types |
| `frame_versions` | Complete bodies from graph duplication, either zero or two |
| `collection_reads` | Numeric reads with guards for arrays or dictionaries |
| `object_fields` | Named property reads with predictions from fields or getters |
| `method_results` | Result predictions for script methods with dynamic dispatch |
| `named_results` | Result predictions from a unique name and argument count |

The test function `inferred_card_value` reads `points`, `adjusted_score` and `reads`. It also calls `score()`.
The [release test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify.py) checks for `object_fields=3` and `method_results=1`.
The [Rust tests](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/inference/tests.rs) check how the compiler handles conflicting classes, getters and setters.

These counts describe decisions at export. They give no execution counts or timings.
Use the [operator report](optimization.md#find-remaining-variant-operators) to identify general operators that execute at run time.
