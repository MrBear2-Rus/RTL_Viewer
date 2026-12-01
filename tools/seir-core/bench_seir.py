#!/usr/bin/env python3
"""Repeatable SEIR baseline: cold parse, cache hit, and memory, on this machine.

These numbers are a baseline, not an SLA: they are one machine's wall clock and
one process' working set. Run this before and after a change to see the delta.

    python -X utf8 tools/seir-core/bench_seir.py [--iterations N] [--json PATH]
"""
from __future__ import annotations

import argparse
import json
import statistics
import sys
import tempfile
import time
import tracemalloc
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_cache  # noqa: E402
import seir_core  # noqa: E402


def generated(count: int) -> bytes:
    header = ("module m(input [7:0] a, b, c, d, output [7:0] " +
              ", ".join(f"y{i}" for i in range(count)) + ");")
    body = [f"  assign y{i} = a {['+', '^', '&', '|'][i % 4]} {'abcd'[i % 4]};"
            for i in range(count)]
    return ("\n".join([header] + body + ["endmodule", ""])).encode("utf-8")


def rss_mib() -> float | None:
    try:
        import ctypes
        from ctypes import wintypes

        class Counters(ctypes.Structure):
            _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
                        ("PeakWorkingSetSize", ctypes.c_size_t),
                        ("WorkingSetSize", ctypes.c_size_t),
                        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                        ("PagefileUsage", ctypes.c_size_t),
                        ("PeakPagefileUsage", ctypes.c_size_t)]

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.GetCurrentProcess.restype = wintypes.HANDLE
        psapi = ctypes.WinDLL("psapi", use_last_error=True)
        psapi.GetProcessMemoryInfo.argtypes = [wintypes.HANDLE,
                                               ctypes.POINTER(Counters),
                                               wintypes.DWORD]
        psapi.GetProcessMemoryInfo.restype = wintypes.BOOL
        counters = Counters()
        counters.cb = ctypes.sizeof(Counters)
        if not psapi.GetProcessMemoryInfo(kernel32.GetCurrentProcess(),
                                          ctypes.byref(counters), counters.cb):
            return None
        return round(counters.PeakWorkingSetSize / (1024 * 1024), 1)
    except (AttributeError, OSError, ImportError, ValueError):
        try:
            import resource
            return round(resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024, 1)
        except (ImportError, OSError):
            return None


def percentile(values: list[float], fraction: float) -> float:
    ordered = sorted(values)
    index = min(len(ordered) - 1, int(round(fraction * (len(ordered) - 1))))
    return round(ordered[index], 3)


def measure(path: Path, iterations: int, work: Path) -> dict:
    cold = []
    for _ in range(iterations):
        cache = seir_cache.VersionCache()
        start = time.perf_counter()
        cache.elaborate(path)
        cold.append((time.perf_counter() - start) * 1000.0)

    cache = seir_cache.StoreCache(work / ("store-" + path.stem))
    cache.elaborate(path)
    warm = []
    for _ in range(max(iterations * 2, 20)):
        start = time.perf_counter()
        cache.elaborate(path)
        warm.append((time.perf_counter() - start) * 1000.0)

    tracemalloc.start()
    seir_cache.VersionCache().elaborate(path)
    _, peak = tracemalloc.get_traced_memory()
    tracemalloc.stop()
    return {"bytes": path.stat().st_size,
            "cold_ms": {"p50": percentile(cold, 0.5), "p95": percentile(cold, 0.95),
                        "min": round(min(cold), 3)},
            "warm_ms": {"p50": percentile(warm, 0.5), "p95": percentile(warm, 0.95),
                        "min": round(min(warm), 3)},
            "python_heap_peak_kib": round(peak / 1024.0, 1),
            "peak_working_set_mib": rss_mib()}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--iterations", type=int, default=20)
    parser.add_argument("--json", default="")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="seir-bench-") as tmp:
        work = Path(tmp)
        cases = {"small": HERE / "tests" / "assign.v",
                 "medium": work / "medium.v",
                 "large": work / "large.v"}
        cases["medium"].write_bytes(generated(128))
        cases["large"].write_bytes(generated(2000))
        report = {name: measure(path, args.iterations, work)
                  for name, path in cases.items()}
    text = json.dumps(report, indent=2, ensure_ascii=False)
    if args.json:
        Path(args.json).write_text(text + "\n", encoding="utf-8", newline="\n")
    print(text)
    print("baseline only: one machine, one process; not an SLA")
    return 0


if __name__ == "__main__":
    sys.exit(main())
