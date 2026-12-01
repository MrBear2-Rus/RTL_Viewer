#!/usr/bin/env python3
"""Phase-6 provenance gate: real per-pass Yosys source tracking + admission.

Real traces come from `yosys -p "read_verilog ...; hierarchy; proc; opt"` with a
`write_json` after each pass. The refusal paths (technology cell, hierarchy,
missing src, non-overlapping src) are exercised on synthetic netlists and
labelled as such: they test the classifier, not a real pass.
"""
from __future__ import annotations

import json
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(HERE))
import seir_core  # noqa: E402
import seir_provenance as provenance  # noqa: E402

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


def load(name: str):
    path = HERE / "tests" / name
    return seir_core.elaborate(seir_core.freeze(path, {"top": ""}), None)


def synthetic(cells, ports, modules=("m",)) -> list[dict]:
    body = {"ports": ports, "cells": cells}
    stages = []
    for _ in provenance.STAGES:
        dump = {"modules": {name: json.loads(json.dumps(body)) for name in modules}}
        stages.append(dump)
    return stages


def cell(cell_type, src, bits=(2,), pin="Y"):
    attributes = {} if src is None else {"src": src}
    return {"type": cell_type, "attributes": attributes,
            "port_directions": {pin: "output"},
            "connections": {pin: list(bits)}}


def main() -> int:
    assign = load("assign.v")
    report = provenance.trace(assign)
    check(report["stages"] == ["hierarchy", "proc", "opt"],
          "three passes traced", report["stages"])
    check(report["version"] == assign.id, "report is bound to the version")
    add = next((record for record in report["cells"].values() if record["type"] == "$add"),
               None)
    check(add is not None and add["first_stage"] == "hierarchy" and
          add["stages"] == ["hierarchy", "proc", "opt"],
          "cell appears in hierarchy and survives opt", add)
    check(add is not None and add["src"] == "assign.v:2.14-2.19",
          "cell keeps its src attribute", add["src"] if add else None)
    span = add["spans"][0] if add and add["spans"] else {}
    origin = assign.module.assigns[0].origin
    check(span.get("start") is not None and
          0 <= span["start"] < span["end"] <= len(assign.snapshot.bytes["assign.v"]) and
          span["start"] < origin.end and span["end"] > origin.start,
          "src span maps into the edited statement", {"span": span, "origin": origin})

    decision = provenance.admit(assign, report, assign.module.assigns[0].expr.id)
    check(decision["ok"] and decision["cells_inside_statement"] == [add["id"]],
          "provenance admits the attributed statement", decision)
    stale = dict(report, version="stale")
    check(not provenance.admit(assign, stale, assign.module.assigns[0].expr.id)["ok"],
          "stale provenance is refused")
    with tempfile.TemporaryDirectory(prefix="seir-unicode-") as tmp:
        source = Path(tmp) / "unicode.v"
        source.write_text("// 中文中文中文中文中文\n" +
                          (HERE / "tests" / "assign.v").read_text(encoding="utf-8"),
                          encoding="utf-8")
        version = seir_core.elaborate(seir_core.freeze(source, {"top": "m"}), "m")
        traced = provenance.trace(version)
        check(provenance.admit(version, traced, version.module.assigns[0].expr.id)["ok"],
              "UTF-8 comment preserves byte provenance")

    # opt merges the two shared adds into one cell; that cell is attributed to
    # statement 2 only, so the second use site has no source-backed cell.
    shared = load("shared.v")
    shared_report = provenance.trace(shared)
    counts = shared_report["cell_counts"]
    check(counts["proc"] == 2 and counts["opt"] == 1,
          "opt merges the shared expression", counts)
    merged = shared_report["cells"][shared_report["ports"]["y"]["cells"][0]]
    check(shared_report["ports"]["y"]["cells"] == shared_report["ports"]["z"]["cells"],
          "merged cell drives both outputs", shared_report["ports"])
    by_lhs = {assign.lhs: provenance.admit(shared, shared_report, assign.expr.id)
              for assign in shared.module.assigns}
    check(by_lhs["y"]["ok"] and not by_lhs["z"]["ok"],
          "merged cell admits only its attributed statement", by_lhs)
    check(any("overlaps" in reason for reason in by_lhs["z"]["reasons"]),
          "refusal names the missing source overlap", by_lhs["z"]["reasons"])
    check(merged["spans"][0]["line_start"] == 2,
          "merged cell source is the surviving statement", merged["src"])

    nested = load("nested.v")
    nested_report = provenance.trace(nested)
    outer = nested_report["cells"][nested_report["ports"]["y"]["cells"][0]]
    check(outer["src"] == "nested.v:2.14-2.21",
          "outer expression owns the port span", outer["src"])
    check(provenance.admit(nested, nested_report,
                           nested.module.assigns[0].expr.id)["ok"],
          "nested expression is admitted")

    # ---- synthetic refusal paths (classifier only, no Yosys)
    source_text = (HERE / "tests" / "assign.v").read_text(encoding="utf-8")
    ports = {"y": {"direction": "output", "bits": [2]}}
    tech = provenance.classify(
        synthetic({"$lut$assign.v:2$1": cell("$lut", "assign.v:2.14-2.19")}, ports),
        "m", "assign.v", source_text)
    check(tech["refused"] and tech["tech"] == ["$lut$assign.v:2$1"],
          "technology cell is refused", tech["tech"])
    tech["version"] = assign.id
    tech_decision = provenance.admit(assign, tech, assign.module.assigns[0].expr.id)
    check(not tech_decision["ok"] and
          any("technology cells" in reason for reason in tech_decision["reasons"]),
          "admission refuses a technology cell", tech_decision["reasons"])

    hierarchy = provenance.classify(
        synthetic({"u0": cell("sub", "assign.v:2.14-2.19")}, ports, modules=("m", "sub")),
        "m", "assign.v", source_text)
    check(hierarchy["refused"] and hierarchy["hierarchy"] == ["u0"],
          "hierarchy cell is refused", hierarchy["hierarchy"])
    hierarchy["version"] = assign.id
    hierarchy_decision = provenance.admit(assign, hierarchy,
                                          assign.module.assigns[0].expr.id)
    check(not hierarchy_decision["ok"] and
          any("hierarchy cells" in reason for reason in hierarchy_decision["reasons"]),
          "admission refuses a hierarchy cell", hierarchy_decision["reasons"])

    unknown = provenance.classify(
        synthetic({"$add$no-src": cell("$add", None)}, ports),
        "m", "assign.v", source_text)
    check(unknown["unknown"] == ["$add$no-src"] and not unknown["refused"],
          "cell without src is unknown, not refused", unknown["unknown"])
    unknown["version"] = assign.id
    unknown_decision = provenance.admit(assign, unknown, assign.module.assigns[0].expr.id)
    check(not unknown_decision["ok"] and
          any("without src" in reason for reason in unknown_decision["reasons"]),
          "admission refuses an unknown cell", unknown_decision["reasons"])

    elsewhere = provenance.classify(
        synthetic({"$add$assign.v:1$1": cell("$add", "assign.v:1.1-1.6")}, ports),
        "m", "assign.v", source_text)
    elsewhere["version"] = assign.id
    elsewhere_decision = provenance.admit(assign, elsewhere,
                                          assign.module.assigns[0].expr.id)
    check(not elsewhere_decision["ok"] and
          any("overlaps" in reason for reason in elsewhere_decision["reasons"]),
          "admission refuses a cell attributed elsewhere", elsewhere_decision["reasons"])

    mixed = provenance.classify(
        synthetic({"attributed": cell("$add", "assign.v:2.14-2.19", (2,)),
                   "elsewhere": cell("$add", "assign.v:1.1-1.6", (3,))},
                  {"y": {"direction": "output", "bits": [2, 3]}}),
        "m", "assign.v", source_text)
    mixed["version"] = assign.id
    mixed_decision = provenance.admit(assign, mixed, assign.module.assigns[0].expr.id)
    check(not mixed_decision["ok"] and mixed_decision["cells_outside_statement"],
          "mixed source attribution is refused", mixed_decision)

    external = provenance.classify(
        synthetic({"$add$other.v:1$1": cell("$add", "other.v:1.1-1.6")}, ports),
        "m", "assign.v", source_text)
    check(external["cells"]["$add$other.v:1$1"]["external_src"] is True,
          "src in another file is flagged external")

    report_out = {
        "schema": "sigflow.phase6-provenance/1",
        "overall": "passed" if not FAILS else "failed",
        "stages": list(provenance.STAGES),
        "traced_fixtures": ["assign.v", "shared.v", "nested.v"],
        "synthetic_cases": ["technology cell", "hierarchy cell", "missing src",
                            "src elsewhere", "src in another file"],
        "claim": "cells carry per-pass presence and a Yosys src span; admission "
                 "requires the driving cell to be attributed to the edited statement",
        "not_claimed": [
            "only hierarchy/proc/opt are traced; techmap/abc/flatten/memory are not",
            "src attribution of a merged cell names one surviving statement, so the "
            "other use site is refused rather than guessed",
            "the trace is structural provenance, not an equivalence proof",
        ],
        "checks": CHECKS,
        "failures": FAILS,
    }
    out = REPO / "artifacts" / "phase6_provenance_report.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report_out, indent=2, ensure_ascii=False) + "\n",
                   encoding="utf-8", newline="\n")
    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 6 provenance (per-pass src tracking, source-backed admission)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
