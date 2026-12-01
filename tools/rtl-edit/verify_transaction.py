#!/usr/bin/env python3
"""M5 事务/恢复回归：日志恢复、外部改动冲突、多文件中途失败、锁定文件、候选改写。"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def _repo_root(start):
    for candidate in [start, *start.parents]:
        if (candidate / "build-local").is_dir() or (candidate / "external" / "fpga-tools").is_dir():
            return candidate
    return start


ROOT = _repo_root(Path(__file__).resolve().parent)
VIEWER = Path(os.environ.get("RTLVIEWER")
              or (ROOT / "build-local" / ("rtlviewer.exe" if sys.platform == "win32" else "rtlviewer")))

CASES = [
    ("--txn-selftest", "PASS transaction journal/recovery"),
    ("--txn-multifile-selftest", "PASS multi-file transaction recovery"),
    ("--txn-failure-selftest", "PASS locked-file replace refusal"),
    ("--txn-candidate-selftest", "PASS tampered candidate refusal"),
]


def main():
    failures = []
    with tempfile.TemporaryDirectory(prefix="sigflow-txn-") as tmp:
        for index, (mode, expected) in enumerate(CASES):
            case_dir = Path(tmp) / str(index)
            result = subprocess.run([str(VIEWER), mode, str(case_dir)],
                                    capture_output=True, text=True, encoding="utf-8")
            text = (result.stdout or "") + (result.stderr or "")
            if result.returncode != 0 or expected not in text:
                failures.append(f"{mode}: rc={result.returncode}, {text[-300:]}")
    if failures:
        print("FAILED: transaction")
        for item in failures:
            print("  -", item)
        return 1
    print("PASSED: transaction journal/recovery, multi-file, locked file, tampered candidate")
    return 0


if __name__ == "__main__":
    sys.exit(main())
