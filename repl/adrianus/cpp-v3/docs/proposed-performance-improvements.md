# Proposed performance improvements for Ad

The biggest wins come from three things: stop allocating a new heap object for every integer and every function call, stop looking up variables by string name, and make the VM dispatch loop tighter. Ad runs on the tree-walking evaluator by default; the VM only runs with `-vm` (`main.cpp:80-85`). The VM has the higher performance ceiling, so long-term effort pays off most there. Below are the hotspots, roughly in order of payoff.

## Tree-walking evaluator (the default path)

**1. Variable lookup does a lot of work per identifier.** Every `EvalIdentifier` call goes through `Environment::Get`:

```cpp
// environment.cpp:47-61
Ad_Object* Environment::Get(std::string key) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    if (store.find(key) == store.end() ) {
        if (outer && outer->Check(key)) {
            return outer->Get(key);
        }
        if (bootstrap && bootstrap->Check(key)) {
            return bootstrap->Get(key);
        }
        return NULL;
    } else {
        return store[key];
    }
}
```

Each lookup does all of this:
- copies the `std::string` key at every level;
- takes a recursive mutex at every level;
- hashes the key repeatedly: `find` and then `store[key]` hash it twice, and `Check(key)` walks the whole chain before `Get` walks it again. That makes lookup quadratic in scope depth.

Cheap fixes:
- Take `const std::string&`.
- Do one `find` and reuse the iterator.
- Drop the `Check` + `Get` double walk and just loop `for (e = this; e; e = e->outer)`.

The bigger fix is a resolver pass after parsing. It would annotate each `Ad_AST_Identifier` with a (depth, slot) pair so locals become array indexing. That's essentially what the VM's symbol table already does.

**2. Every integer result is a fresh heap object.** `ST_INTEGER` literals and every `+ - * / %` call `new Ad_Integer_Object` plus `garbageCollector->addObject` (`evaluator.cpp:103-108`, `428-452`). A loop like `i = i + 1` therefore allocates twice per iteration. Options, from easiest to hardest:
- Cache small integers, say -128 to 1024, as permanent objects, the same way `TRUE` and `FALSE` are already handled.
- Cache the literal's object on the AST node.
- Use a pool or free-list allocator for `Ad_Integer_Object`, `Ad_Float_Object` and `Ad_Boolean_Object`.
- Longer term, use a tagged value type (a small struct or NaN-boxing) so ints never touch the heap.

**3. Operators are dispatched by string comparison.** `EvalInfixExpression(std::string _operator, ...)` copies the operator string and then runs a chain of `_operator == "+"` comparisons. Parse operators into an enum once, store it on `Ad_AST_InfixExpression`, and `switch` on it. Also check `left->type` directly instead of calling the virtual `Type()` up to 16 times.

**4. Function calls copy their arguments.** `ApplyFunction` takes `std::vector<Ad_Object*> args` and `std::unordered_map<...> kw_args` by value (`evaluator.cpp:797`). On every call it also:
- re-evaluates all default parameter expressions, even when every argument was supplied;
- allocates a new `Environment`, which contains an `unordered_map`, a mutex and a second map for `siblings`;
- allocates an `Ad_ReturnValue_Object` for every `return`.

Arguments could be passed by `const&` or moved, defaults evaluated only for the missing parameters, and `store` pre-sized. The return value could be a reusable per-evaluator slot or a flag instead of a heap object.

**5. `ad_task_checkpoint()` runs on every `Eval` node.** It's cheap when there's no task context: a TLS read plus a branch. Even so, it's a TLS access per AST node. It could be called only at loop back-edges and function entry, which is where preemption actually matters.

## Garbage collector

- **`markObject` does a hash lookup per object.** It calls `is_known_object_type`, which does `object_type_map.find(type)` on an `unordered_map` (`gc.cpp:27-29`). A range check (`type <= OBJ_RUNTIME_BOUND_METHOD`) does the same job.
- **Marking is recursive**, which costs time and risks stack overflow on deep lists. An explicit worklist (`std::vector<Ad_Object*>`) is faster and safer.
- **The object list is an intrusive doubly-linked list** with an unmark pass over everything. Flipping the meaning of the mark bit each cycle makes the unmark pass disappear.
- **Collection runs on fixed counters** (`maxCycle2 = 100` statements, `maxCycleVM = 10000` instructions), regardless of how much was allocated. Triggering on bytes or objects allocated since the last collection, for example when the heap doubles, is more stable. It avoids wasted collections in tight loops and memory blowup in allocation-heavy code.
- **`sweepEnvironments` rebuilds the whole vector** every time. Compacting in place (swap and pop) avoids the reallocation.

## VM (`-vm`)

**1. Dispatch is an `if`/`else if` chain.** `execute_instruction` compares the opcode against a long chain of opcodes (`vm/vm.cpp:420+`), so later opcodes pay for every comparison before them. Use a `switch`, which compiles to a jump table. Better still, use computed goto (`&&label`), which GCC and Clang support and which usually gives another 15–30%.

**2. Per-instruction overhead.** Each instruction currently:
- calls `current_frame()` and re-checks `ip` against `bytes.size()`, and `run()` checks it again in its loop condition;
- calls `maybe_garbage_collect()`;
- bounds-checks every `push` and `pop`.

Cache `ip`, the bytecode pointer and `sp` in local variables inside one hot `run` loop, and only write them back on calls and returns. Check for GC at allocation sites or back-edges, not on every instruction. Stack-overflow checks can be done once on frame entry, using the function's maximum stack depth.

**3. Integer arithmetic goes through `float`, which is a correctness bug as well as slow.** `execute_binary_operation` converts both operands to `float` and back:

```cpp
// vm/vm.cpp:1286-1299
if ((left_is_int || left_is_float) && (right_is_int || right_is_float)) {
    bool use_float = left_is_float || right_is_float;
    float left_val = left_is_float ? static_cast<Ad_Float_Object*>(left)->value
                                   : static_cast<float>(static_cast<Ad_Integer_Object*>(left)->value);
    float right_val = right_is_float ? static_cast<Ad_Float_Object*>(right)->value
                                     : static_cast<float>(static_cast<Ad_Integer_Object*>(right)->value);

    switch (opcode) {
        case OP_ADD:
            if (use_float) {
                result = new Ad_Float_Object(left_val + right_val);
            } else {
                result = new Ad_Integer_Object(static_cast<int>(left_val + right_val));
```

A `float` holds only 24 bits of integer precision, so any int above 16,777,216 gives wrong results; for example, `16777217 + 0` returns `16777216`. Add an int + int fast path first, and like the evaluator, reuse cached small integers.

**4. Add specialised opcodes.** Common candidates are `OP_ADD_INT`, `OP_INC_LOCAL`, `OP_GET_LOCAL_0`, and a compare fused with a jump (`OP_LESS_JUMP`). Much of the gain from bytecode VMs comes from cutting the instruction count in hot loops.

## Build

The `Makefile` already uses `-O3` and builds everything as one translation unit, which is good. Further options:
- **`-march=native`** for local builds.
- **Profile-guided optimisation:** build with `-fprofile-generate`, run `test_all_examples.sh` or a benchmark, then rebuild with `-fprofile-use`. Interpreters often gain 10–30% from this alone.
- **Plain `-O2` instead of `-funroll-loops`:** unrolling can hurt interpreter loops through instruction-cache pressure, so benchmark both.

## Suggested order

1. Write two or three small benchmarks (a tight integer loop, recursive `fib`, a list or hash workload) and profile them in Instruments or with `sample <pid>`. That confirms where the time actually goes before changing anything.
2. Fix the VM int-via-float path; it's a bug as well as a slowdown.
3. Cache small integers, take strings by reference in `Environment`, and do a single lookup pass. These are easy changes with large effect.
4. Switch the operator strings to an enum, and convert VM dispatch to a `switch` or computed goto.
5. Change GC triggers to be allocation-based, and drop the per-object hash lookup in `markObject`.
6. Longer term: a resolver pass with slot-indexed locals in the evaluator, or tagged values that remove heap ints entirely.
