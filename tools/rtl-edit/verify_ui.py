
#!/usr/bin/env python3
"""UI 拖拽路径的无头回归：rtlviewer --rewire-sta 走与 GUI 完全相同的流水线。

覆盖：
  seq.v    信号 y + 表达式 a-b → 候选可预览，但弱时序证明不可应用
  ifelse.v 信号 y 有两个赋值 → 歧义，退出 3（不生成候选）
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

def _repo_root(start):
    """Walk up to the repository root (build-local or external/fpga-tools)."""
    for candidate in [start, *start.parents]:
        if (candidate / "build-local").is_dir() or (candidate / "external" / "fpga-tools").is_dir():
            return candidate
    return start


ROOT = _repo_root(Path(__file__).resolve().parent)
HERE = Path(__file__).resolve().parent
VIEWER = Path(os.environ.get("RTLVIEWER")
              or (ROOT / "build-local" / ("rtlviewer.exe" if sys.platform == "win32" else "rtlviewer")))
FAILS = []


def check(cond, what, detail=""):
    print(("ok   " if cond else "FAIL ") + what + ("" if cond or not detail else f"  <{detail}>"))
    if not cond:
        FAILS.append(what)


def run_headless(source: Path, top: str, signal: str, expr: str, work: Path):
    if work.exists():
        shutil.rmtree(work)
    r = subprocess.run([str(VIEWER), "--rewire-sta", str(source), top, signal, expr, str(work)],
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
    return r.returncode, work / "headless_result.txt", (r.stdout or "") + (r.stderr or "")


def main():
    if not VIEWER.exists():
        print(f"missing viewer: {VIEWER}")
        return 2
    work = Path(tempfile.mkdtemp(prefix="ui-rewire-"))
    print(f"workdir: {work}")

    assign = HERE.parent / "rtl-engine" / "tests" / "fixtures" / "assign.v"
    rc, _, log = run_headless(assign, "m", "y", "a", work / "bus")
    report = work / "bus" / "run" / "patch_result.json"
    doc = json.loads(report.read_text(encoding="utf-8")) if report.exists() else {}
    accepted = [c for c in doc.get("candidates", []) if c.get("accepted")]
    check(rc == 0 and bool(accepted), "assign: 4-bit a to y has a proved candidate", log[-300:])
    if accepted:
        candidate = Path(accepted[0]["file"])
        check(candidate.exists() and "assign y = a;" in candidate.read_text(encoding="utf-8"),
              "assign: candidate rewires the whole output bus")

    seq = HERE / "tests" / "seq.v"
    rc, result_path, log = run_headless(seq, "top", "y", "a-b", work / "seq")
    report = work / "seq" / "run" / "patch_result.json"
    doc = json.loads(report.read_text(encoding="utf-8")) if report.exists() else {}
    candidates = doc.get("candidates", [])
    validation = (candidates[0].get("validation") or {}) if candidates else {}
    check(rc == 0, "seq: reference + induction accepts application", log[-300:])
    check(bool(candidates) and candidates[0].get("accepted") is True,
          "seq: candidate is accepted with induction")
    check((validation.get("proof") or {}).get("mode") == "induction" and
          (validation.get("proof") or {}).get("status") == "proved",
          "seq: proof record is induction/proved", str(validation.get("proof")))
    check(validation.get("frame") == ["z"], "seq: frame inferred as z")
    check(validation.get("sequential") is True, "seq: sequential proof ran")
    cand = work / "seq" / "run" / "candidate_P1.v"
    check(cand.exists(), "seq: candidate file written", str(cand))
    if cand.exists():
        patched = cand.read_text(encoding="utf-8")
        check("y <= a-b;" in patched, "seq: candidate contains the new expression", patched)

    # 歧义：ifelse 的 y 有两个赋值 → 不生成候选
    iff = HERE.parent / "rtl-engine" / "tests" / "ifelse.v"
    rc, result_path, log = run_headless(iff, "m", "y", "a-b", work / "ambiguous")
    check(rc == 3, "ifelse: ambiguous rewire is refused (exit 3)", log[-300:])
    check(not (work / "ambiguous" / "run" / "candidate_P1.v").exists(),
          "ifelse: no candidate written for ambiguous edit")

    print()
    if FAILS:
        print(f"FAILED: {len(FAILS)} check(s)")
        for f in FAILS:
            print("  -", f)
        return 1
    print("PASSED: viewer rewire pipeline (headless, same path as drag)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
