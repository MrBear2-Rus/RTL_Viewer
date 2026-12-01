#!/usr/bin/env python3
"""Phase-4 prototype gate: relation graph + automatic opt-stage mapping + shared frame."""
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


def run(script):
    result = subprocess.run([sys.executable, "-X", "utf8", str(HERE / script)],
                            capture_output=True, text=True, encoding="utf-8")
    check(result.returncode == 0 and "PASSED:" in result.stdout, script,
          result.stdout[-400:] + result.stderr[-400:])


def main() -> int:
    run("verify_seir_relation.py")
    run("verify_seir_mapping.py")
    report = {
        "schema": "sigflow.phase4-gate/1",
        "date": "2026-11-13",
        "overall": "passed" if not FAILS else "failed",
        "phase4_passed": not FAILS,
        "subset": "automatic opt-stage relation mapping for the phase-1 combinational subset",
        "boundaries": [
            "relations are derived from output-port bit aliases between opt=false/true, not full pass instrumentation",
            "internal nets, hierarchy/parameters and cross-pass rewrites are not covered",
            "cell-only ambiguity is surfaced in the core API, not yet a full GUI picker",
            "no ProofManifest or unbounded equivalence",
        ],
        "failures": FAILS,
    }
    out = HERE.parent.parent / "artifacts" / "phase4_report.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 4 subset gate (automatic mapping, metadata/unknown, ambiguity, shared frame)")
    print(f"report: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
