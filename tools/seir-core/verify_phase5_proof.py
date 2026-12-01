#!/usr/bin/env python3
"""Phase-5 proof gate: unbounded sequential equivalence, not a longer trace.

Every positive case must come from `equiv_induct` (temporal induction), and the
gate also records what the bounded reference cannot see: a mutant that differs
only on an input the sampled trace never drives remains unproven.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(HERE))
import seir_behavior  # noqa: E402
import seir_proof  # noqa: E402

FAILS: list[str] = []
CHECKS: list[dict] = []


def check(condition, label, detail=""):
    ok = bool(condition)
    CHECKS.append({"check": label, "ok": ok, "detail": str(detail)[:400]})
    if ok:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, str(detail)[:300])


def fixture(name: str):
    return seir_proof.load(HERE / "tests" / name)


def main() -> int:
    check(seir_proof._parse_status("Of those cells 0 are proven and 1 are unproven")["status"] == "unknown",
          "unproven cells are unknown, not refuted")
    proven = {}
    for name in ("seq_sync.v", "seq_multi.v", "seq_case.v", "seq_blocking.v",
                 "seq_nba_chain.v"):
        version, text = fixture(name)
        report = seir_proof.prove(version, text)
        proven[name] = report
        check(report["status"] == "proven" and report["unproven_cells"] == 0 and
              report["proven_cells"] and report["proven_cells"] > 0,
              f"unbounded proof: {name}", report)
        check("equiv_induct" in report["script"],
              f"proof used temporal induction: {name}", report["script"])

    # The emitted reference must keep blocking vs non-blocking semantics.
    blocking_version, _ = fixture("seq_blocking.v")
    blocking_ref = seir_proof.emit_reference(blocking_version)
    check("q = d;" in blocking_ref and "r = q;" in blocking_ref,
          "reference keeps blocking assignments", blocking_ref)
    nba_version, _ = fixture("seq_nba_chain.v")
    nba_ref = seir_proof.emit_reference(nba_version)
    check("q <= d;" in nba_ref and "r <= q;" in nba_ref,
          "reference keeps non-blocking assignments", nba_ref)

    # Mutants must be refuted, never reported as proven.
    version, text = fixture("seq_sync.v")
    reference = seir_proof.emit_reference(version)
    mutants = {
        "operator mutant": reference.replace("q <= d;", "q <= d + 1'b1;"),
        "reset mutant": reference.replace("q <= 4'd0;", "q <= 4'd1;"),
        "input-specific mutant": reference.replace(
            "q <= d;", "q <= (d == 4'd5) ? 4'd0 : d;"),
    }
    mutant_reports = {}
    for label, mutant in mutants.items():
        report = seir_proof.prove(version, text, reference=mutant)
        mutant_reports[label] = report
        check(report["status"] == "unknown" and report["unproven_cells"] > 0,
              f"{label} remains unproven", report)
    check(all(mutants[label] != reference for label in mutants),
          "mutants actually differ from the reference")

    # A reference whose ports do not match is unsupported, not proven.
    mismatch = seir_proof.prove(version, text,
                                reference=reference.replace("input [3:0] d",
                                                            "input [3:0] e"))
    check(mismatch["status"] == "unsupported" and mismatch["proven_cells"] is None,
          "port mismatch is unsupported, not proven", mismatch)

    # Bounded blindness: the sampled trace accepts the design the proof refutes.
    bounded = seir_behavior.verify(version, [{"d": 3, "q": 3}, {"d": 7, "q": 7},
                                             {"d": 9, "q": 9}])
    check(bounded["status"] == "checked_bounded",
          "sampled bounded reference passes the correct design", bounded)
    check(mutant_reports["input-specific mutant"]["status"] == "unknown",
          "a difference outside the sampled inputs remains unproven")

    report_out = {
        "schema": "sigflow.phase5-proof/1",
        "overall": "passed" if not FAILS else "failed",
        "flow": "equiv_make -> equiv_simple -> equiv_induct -> equiv_status -assert",
        "proven": {name: {"cells": item["proven_cells"], "status": item["status"]}
                   for name, item in proven.items()},
        "mutants": {label: {"status": item["status"],
                            "unproven": item["unproven_cells"]}
                    for label, item in mutant_reports.items()},
        "claim": "the RTL and the model emitted from the behaviour IR are sequentially "
                 "equivalent for the declared shapes, by temporal induction rather than "
                 "by a longer trace",
        "not_claimed": [
            "the reference is emitted from the same IR, so this proves RTL == IR, "
            "not IR == a human's intent",
            "two-state semantics only: X/Z behaviour and four-state equivalence are not covered",
            "no timing, delay or multi-clock reasoning",
            "proofs cover the five fixtures listed above, not the whole language",
        ],
        "checks": CHECKS,
        "failures": FAILS,
    }
    out = REPO / "artifacts" / "phase5_proof_report.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report_out, indent=2, ensure_ascii=False) + "\n",
                   encoding="utf-8", newline="\n")
    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 5 proof (unbounded sequential equivalence, mutants refuted)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
