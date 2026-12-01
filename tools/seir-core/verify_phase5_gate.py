#!/usr/bin/env python3
"""Phase-5 prototype gate: bounded synchronous sequential subset."""
from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def main() -> int:
    result = subprocess.run([sys.executable, "-X", "utf8",
                             str(HERE / "verify_seir_sequential.py")],
                            capture_output=True, text=True, encoding="utf-8")
    check(result.returncode == 0 and "PASSED: Phase 5" in result.stdout,
          "sequential regression", result.stdout[-500:] + result.stderr[-500:])
    behavior = subprocess.run([sys.executable, "-X", "utf8",
                               str(HERE / "verify_seir_behavior.py")],
                              capture_output=True, text=True, encoding="utf-8")
    check(behavior.returncode == 0 and "PASSED: Phase 5 multi-register" in behavior.stdout,
          "multi-register/case regression", behavior.stdout[-500:] + behavior.stderr[-500:])
    yosys = subprocess.run([sys.executable, "-X", "utf8",
                            str(HERE / "verify_yosys_sequential.py")],
                           capture_output=True, text=True, encoding="utf-8")
    check(yosys.returncode == 0 and "PASSED: Phase 5 Yosys structure" in yosys.stdout,
          "Yosys DFF/mux structure", yosys.stdout[-500:] + yosys.stderr[-500:])
    proof = subprocess.run([sys.executable, "-X", "utf8",
                            str(HERE / "verify_phase5_proof.py")],
                           capture_output=True, text=True, encoding="utf-8")
    check(proof.returncode == 0 and "PASSED: Phase 5 proof" in proof.stdout,
          "unbounded sequential proof", proof.stdout[-500:] + proof.stderr[-500:])
    viewer = (HERE.parents[1] / "src" / "main.cpp")
    text = viewer.read_text(encoding="utf-8") if viewer.exists() else ""
    check("seir_sequential" not in text,
          "Viewer does not import the sequential prototype")
    report = {
        "schema": "sigflow.phase5-gate/1",
        "date": "2026-11-13",
        "overall": "passed" if not FAILS else "failed",
        "phase5_passed": not FAILS,
        "subset": "one clock, synchronous zero reset, if/else or case, multiple regs, blocking/NBA, bounded reference",
        "claim": "the declared shapes parse, simulate, refuse the enumerated unsupported "
                 "shapes, and are sequentially equivalent to an IR-emitted model by "
                 "temporal induction (equiv_induct), not just by a longer trace",
        "not_claimed": [
            "the proof covers RTL == IR (the reference is emitted from the IR), not IR == intent",
            "two-state semantics only: X/Z and four-state equivalence are not covered",
            "no physical mouse or GUI path imports this prototype",
        ],
        "regressions": [
            {
                "defect": "nested if inside a branch was accepted and flattened into unconditional assignments",
                "symptom": "q <= 1'b1; if (d) q <= 1'b0; produced q=0 for d=0 instead of 1",
                "fix": "seir_behavior._assigns rejects any residual statement, duplicate target or comparison token",
                "fixtures": ["seq_nested_if.v", "seq_nested_case.v", "seq_dup_assign.v"],
            },
            {
                "defect": "a new port direction inherited the previous port width",
                "symptom": "input [3:0] d, output reg q parsed q as 4 bit instead of 1 bit",
                "fix": "a direction keyword resets width and reg state in seir_behavior._ports and seir_sequential.parse_module",
                "fixtures": ["seq_width_inherit.v"],
            },
        ],
        "boundaries": [
            "only one always block; branch bodies must be a flat assignment list (nested statements are rejected)",
            "Yosys check verifies structure (DFF/mux/pmux), not equivalence",
            "no loops/multiple clocks/async reset/latch/nonzero init; case is one level with a required default",
            "no sequential edit/transaction; read-only prototype",
            "bounded reference is not an unbounded inductive proof; the separate proof "
            "gate (verify_phase5_proof.py) is what establishes the unbounded result",
        ],
        "failures": FAILS,
    }
    out = HERE.parent.parent / "artifacts" / "phase5_report.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 5 prototype gate (sync reset, bounded reference, explicit unsupported)")
    print(f"report: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
