# Performance Tests (Evaluator vs VM)

This folder contains timing infrastructure and fixtures for comparing wall-clock execution of the tree-walking evaluator against the bytecode VM.

## Runner

- Script: `tests/performance/run_performance.py`
- Default binary: `./main`
- Default fixtures dir: `tests/performance/fixtures`

Run:

```bash
python3 tests/performance/run_performance.py
```

Optional flags (see `python3 tests/performance/run_performance.py --help`):

- `--warmup` — discarded runs per mode before timing (default: 1)
- `--iterations` — timed runs per mode per fixture (default: 10)

## Fixture format

- Use `.ad` source files.
- Keep fixtures deterministic and focused (one workload each).
- Prefer CPU-bound logic with minimal I/O so subprocess timing reflects interpreter work rather than console or disk noise.
- `integer_loop.ad`, `fib.ad`, and `list_hash.ad` are the small eval-vs-VM checks. `int_precision.ad` prints values above 2^24 so a float-rounded VM result is visible in stdout.

## Ad vs Python vs C++

Same three algorithms, same control flow, one printed result:

| Algorithm | Work |
|---|---|
| `lang/fib` | recursive `fib(28)` |
| `lang/sum_loop` | 40 passes of a 25,000-step integer loop |
| `lang/bubble` | bubble-sort a 40-element reverse array, 80 times |

```bash
python3 tests/performance/compare_languages.py
```

C++ is compiled with `g++ -O2` into `tests/performance/lang/build/` (gitignored). Times are wall-clock medians and include process startup. The script checks that evaluator, VM, Python, and C++ print the same text. `--algo fib` runs one algorithm.

## Notes

Results are **wall-clock** medians over repeated process runs; they include startup and teardown of each invocation, not in-process micro-benchmarking alone.

For stable comparisons on your machine, close heavy background load, fix CPU frequency if possible, and raise `--warmup` / `--iterations` when noise is high.
