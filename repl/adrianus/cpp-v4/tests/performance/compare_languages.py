#!/usr/bin/env python3
"""
Wall-clock comparison of the same small algorithms in Ad (evaluator and VM),
CPython, and C++ (-O2).

Each algorithm prints one result. The harness checks that all four runtimes
print the same text, then reports median time and ratios against C++.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import statistics
import subprocess
import sys
import time
from typing import Dict, List, Sequence, Tuple


HERE = pathlib.Path(__file__).resolve().parent
LANG = HERE / "lang"
BUILD = LANG / "build"

ALGOS = ("fib", "sum_loop", "bubble")


def fmt_ms(seconds: float) -> str:
    return f"{seconds * 1000.0:.1f} ms"


def summarize(samples: Sequence[float]) -> Tuple[float, float, float]:
    if not samples:
        return (0.0, 0.0, 0.0)
    return (
        float(statistics.median(samples)),
        float(min(samples)),
        float(max(samples)),
    )


def run_once(cmd: List[str]) -> Tuple[int, float, str, str]:
    t0 = time.perf_counter()
    completed = subprocess.run(cmd, capture_output=True, text=True, check=False)
    elapsed = time.perf_counter() - t0
    return completed.returncode, elapsed, completed.stdout, completed.stderr


def bench(cmd: List[str], warmup: int, iterations: int) -> Tuple[List[int], List[float], List[str]]:
    for _ in range(max(0, warmup)):
        run_once(cmd)
    codes: List[int] = []
    times: List[float] = []
    outs: List[str] = []
    for _ in range(max(1, iterations)):
        code, elapsed, stdout, _stderr = run_once(cmd)
        codes.append(code)
        times.append(elapsed)
        outs.append(stdout)
    return codes, times, outs


def compile_cpp(name: str) -> pathlib.Path:
    BUILD.mkdir(parents=True, exist_ok=True)
    src = LANG / f"{name}.cpp"
    out = BUILD / name
    if out.is_file() and out.stat().st_mtime >= src.stat().st_mtime:
        return out
    completed = subprocess.run(
        ["g++", "-O2", "-std=c++17", str(src), "-o", str(out)],
        capture_output=True,
        text=True,
        check=False,
    )
    if completed.returncode != 0:
        sys.stderr.write(completed.stderr)
        raise RuntimeError(f"failed to compile {src}")
    return out


def normalized(stdout: str) -> str:
    lines = [line.rstrip() for line in stdout.splitlines() if line.strip()]
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Compare Ad evaluator, Ad VM, Python, and C++ on simple algorithms."
    )
    parser.add_argument("--binary", default="./main", help="Ad interpreter (default: ./main)")
    parser.add_argument("--warmup", type=int, default=1)
    parser.add_argument("--iterations", type=int, default=5)
    parser.add_argument(
        "--algo",
        action="append",
        choices=ALGOS,
        help="run only this algorithm (repeatable). Default: all",
    )
    args = parser.parse_args()

    binary = pathlib.Path(args.binary).expanduser()
    try:
        binary_exe = binary.resolve(strict=True)
    except (OSError, RuntimeError):
        print(f"[error] binary not found: {binary}", file=sys.stderr)
        return 2
    if not binary_exe.is_file() or not os.access(binary_exe, os.X_OK):
        print(f"[error] not executable: {binary_exe}", file=sys.stderr)
        return 2

    selected = args.algo if args.algo else list(ALGOS)
    print(
        f"[info] warmup={args.warmup}, iterations={args.iterations}, "
        f"binary={binary_exe}"
    )
    print("[info] C++ built with g++ -O2 -std=c++17. Times include process startup.")

    any_failure = False
    for name in selected:
        ad = LANG / f"{name}.ad"
        py = LANG / f"{name}.py"
        if not ad.is_file() or not py.is_file():
            print(f"[error] missing sources for {name}", file=sys.stderr)
            return 2
        try:
            cpp_bin = compile_cpp(name)
        except RuntimeError as exc:
            print(f"[error] {exc}", file=sys.stderr)
            return 2

        modes = [
            ("ad-eval", [str(binary_exe), str(ad.resolve())]),
            ("ad-vm", [str(binary_exe), "-vm", str(ad.resolve())]),
            ("python", [sys.executable, str(py.resolve())]),
            ("cpp", [str(cpp_bin)]),
        ]
        print(f"\n[algo] {name}")
        outputs: Dict[str, str] = {}
        medians: Dict[str, float] = {}
        for label, cmd in modes:
            codes, times, outs = bench(cmd, args.warmup, args.iterations)
            if not all(c == 0 for c in codes):
                any_failure = True
                print(f"  {label:8} ERROR return code(s): {codes}")
                continue
            text = normalized(outs[-1])
            if any(normalized(item) != text for item in outs):
                any_failure = True
                print(f"  {label:8} ERROR stdout changed between runs")
            outputs[label] = text
            med, lo, hi = summarize(times)
            medians[label] = med
            print(f"  {label:8} median {fmt_ms(med):>10}  (min {fmt_ms(lo)} .. max {fmt_ms(hi)})")

        if len(outputs) == 4:
            reference = outputs["cpp"]
            for label, text in outputs.items():
                if text != reference:
                    any_failure = True
                    print(f"  [error] {label} output differs from cpp")
                    print(f"    cpp:    {reference!r}")
                    print(f"    {label}: {text!r}")
            if all(text == reference for text in outputs.values()):
                print(f"  result   {reference!r}")

        cpp_med = medians.get("cpp", 0.0)
        if cpp_med > 0:
            print("  ratios vs cpp (higher is slower)")
            for label in ("ad-eval", "ad-vm", "python", "cpp"):
                med = medians.get(label)
                if med is None:
                    continue
                print(f"    {label:8} {med / cpp_med:8.2f}x")

    if any_failure:
        print("\n[summary] completed with errors")
        return 1
    print("\n[summary] outputs match across ad-eval, ad-vm, python, and cpp")
    return 0


if __name__ == "__main__":
    sys.exit(main())
