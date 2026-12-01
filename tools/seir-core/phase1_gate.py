#!/usr/bin/env python3
"""Phase 1 gate for the declared SEIR subset.

Checks the executable Phase-1 prototype, not full SEIR: single-file,
single-module, fixed-width 2-state unsigned continuous assignments.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
CORE = HERE / "seir_core.py"
STORE = HERE / "seir_store.py"
SOURCE = HERE / "seir_source.py"
VERIFY = HERE / "verify_seir_core.py"
VERIFY_STORE = HERE / "verify_seir_store.py"
VERIFY_SOURCE = HERE / "verify_seir_source.py"
MAIN = ROOT / "Lab_Bear2" / "RTL_Viewer_Bear2" / "src" / "main.cpp"


def check(name, status, detail, evidence=None):
    return {"name": name, "status": status, "detail": detail, "evidence": evidence or {}}


def run(script):
    return subprocess.run([sys.executable, "-X", "utf8", str(script)],
                          capture_output=True, text=True, encoding="utf-8")


def main() -> int:
    checks = []
    for name, script in (("core", VERIFY), ("store", VERIFY_STORE),
                         ("source", VERIFY_SOURCE)):
        result = run(script)
        output = (result.stdout or "") + (result.stderr or "")
        checks.append(check(
            name, "pass" if result.returncode == 0 and "PASSED:" in output else "fail",
            f"{script.name} regression", {"rc": result.returncode,
                                          "tail": output[-500:]}))

    # The Viewer must not import or write the SEIR prototype in Phase 1.
    main_text = MAIN.read_text(encoding="utf-8") if MAIN.exists() else ""
    checks.append(check(
        "no_gui_write", "pass" if "seir_core" not in main_text and "seir_store" not in main_text
        else "fail",
        "Viewer does not consume or write the Phase-1 prototype",
        {"main": str(MAIN)}))
    checks.append(check(
        "subset", "pass" if CORE.exists() and STORE.exists() and SOURCE.exists() else "fail",
        "seir-core modules exist", {"core": str(CORE), "store": str(STORE),
                                    "source": str(SOURCE)}))

    blockers = [c["name"] for c in checks if c["status"] != "pass"]
    report = {
        "schema": "sigflow.phase1-gate/1",
        "date": "2026-11-13",
        "overall": "passed" if not blockers else "failed",
        "phase1_passed": not blockers,
        "subset": "single-file, single-module, fixed-width 2-state unsigned continuous assign",
        "boundaries": [
            "IDs are content/site derived (module|site|slot), so they are stable across snapshots and not persisted independently of the module text",
            "no transaction/EditIntent/PatchPlan/ProofManifest",
            "no RelationGraph/Mapping",
            "no production WAL or multi-user store",
            "no GUI wiring",
        ],
        "checks": checks,
        "blockers": blockers,
    }
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", default=str(HERE.parent.parent / "artifacts" / "phase1_report.json"))
    args = parser.parse_args()
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"Phase1 gate: {report['overall']} ({len(blockers)} blocker(s)) -> {out.name}")
    for item in checks:
        print(f"  [{item['status']:6}] {item['name']}: {item['detail']}")
    return 0 if report["phase1_passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
