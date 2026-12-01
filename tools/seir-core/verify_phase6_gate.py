#!/usr/bin/env python3
"""Phase-6 prototype gate: optimization-aware edit admission."""
from __future__ import annotations

import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_core as seir  # noqa: E402
import seir_edit as edit  # noqa: E402
import seir_mapping as mapping  # noqa: E402
import seir_relation as relation  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def main() -> int:
    source = HERE / "tests" / "shared.v"
    version = seir.elaborate(seir.freeze(source, {"top": "m"}), "m")
    y_expr = version.module.assigns[0].expr
    z_expr = version.module.assigns[1].expr
    graph = mapping.derive(version)

    record = graph.require_editable(y_expr.id)
    check(record.kind == "merge" and set(record.inputs) == {y_expr.id, z_expr.id},
          "automatic merge admits the selected y expression", str(record))
    tx = edit.begin(version, edit.EditIntent(version.id, y_expr.id, "-", ("z",)),
                    mapping=graph)
    check(tx.status == "validated", "mapped edit is admitted", str(tx.status))

    # Cell-only selection remains ambiguous.
    try:
        graph.require_unique(record.outputs[0])
    except relation.Ambiguous:
        check(True, "cell-only selection remains ambiguous")
    else:
        check(False, "cell-only selection remains ambiguous")

    # Incomplete/unknown/tech mappings must be refused.
    for label, record in (
        ("incomplete", relation.RelationRecord("incomplete", graph.artifact,
                                                (y_expr.id,), ("cell",), "lower",
                                                "SourceAttributed", "incomplete")),
        ("unknown", relation.RelationRecord("unknown", graph.artifact,
                                             (y_expr.id,), ("cell",), "unknown",
                                             "Missing", "unknown")),
        ("eliminated", relation.RelationRecord("elim", graph.artifact,
                                                (y_expr.id,), (), "eliminate",
                                                "SourceAttributed", "incomplete")),
        ("tech", relation.RelationRecord("tech", graph.artifact,
                                          (y_expr.id,), ("lut",), "lower",
                                          "SourceAttributed", "complete_for_ports",
                                          cell_types=("$lut",))),
    ):
        test_graph = relation.RelationGraph(graph.artifact)
        test_graph.add(record)
        try:
            test_graph.require_editable(y_expr.id)
        except relation.RelationError:
            check(True, f"{label} mapping refuses edit")
        else:
            check(False, f"{label} mapping refuses edit")

    # Hierarchy/flatten is explicitly unsupported, not silently flattened.
    try:
        mapping.assert_flat(
            {"modules": {"m": {"cells": {"u": {"type": "child"}}}, "child": {}}},
            {"modules": {"m": {"cells": {}}}})
    except mapping.MappingUnsupported:
        check(True, "hierarchy/flatten mapping refused")
    else:
        check(False, "hierarchy/flatten mapping refused")

    # CLI/GUI bridge derives the mapping before creating a plan.
    cli = HERE / "seir_edit_cli.py"
    import subprocess, tempfile
    with tempfile.TemporaryDirectory(prefix="seir-p6-cli-") as tmp:
        out = Path(tmp) / "plan.json"
        result = subprocess.run([sys.executable, "-X", "utf8", str(cli),
                                 "--source", str(source), "--top", "m",
                                 "--target-expr", y_expr.id, "--new-op", "-",
                                 "--out", str(out)], capture_output=True, text=True,
                                encoding="utf-8")
        data = json.loads(out.read_text(encoding="utf-8"))
        check(result.returncode == 0 and data.get("ok") and
              data["plan"]["check_status"] == "checked_exhaustive",
              "CLI edit is gated by automatic mapping", str(data.get("error", "")))
        rejected = Path(tmp) / "rejected.json"
        result = subprocess.run([sys.executable, "-X", "utf8", str(cli),
                                 "--source", str(source), "--top", "m",
                                 "--target-expr", z_expr.id, "--new-op", "-",
                                 "--out", str(rejected)], capture_output=True, text=True,
                                encoding="utf-8")
        data = json.loads(rejected.read_text(encoding="utf-8"))
        check(result.returncode != 0 and not data.get("ok") and
              "provenance refuses edit" in data.get("error", ""),
              "CLI rejects the shared use site without source attribution",
              str(data))

    # Pass-level provenance: real Yosys dumps after hierarchy/proc/opt.
    provenance_gate = HERE / "verify_phase6_provenance.py"
    prov = subprocess.run([sys.executable, "-X", "utf8", str(provenance_gate)],
                          capture_output=True, text=True, encoding="utf-8")
    check(prov.returncode == 0 and "PASSED: Phase 6 provenance" in prov.stdout,
          "per-pass provenance and source-backed admission",
          prov.stdout[-500:] + prov.stderr[-500:])

    report = {
        "schema": "sigflow.phase6-gate/1",
        "date": "2026-11-13",
        "overall": "passed" if not FAILS else "failed",
        "phase6_passed": not FAILS,
        "subset": "flat phase-1 combinational mapping admission gate; NOT full synthesis-result editing",
        "claim": "editing is admitted or refused from (a) opt=false/opt=true output-port bit aliases and "
                 "(b) per-pass cell provenance with a Yosys src span that must overlap the edited statement",
        "not_claimed": [
            "only hierarchy/proc/opt are traced; techmap/abc/flatten/memory are not",
            "no hierarchy/flatten provenance, no internal-net provenance, no technology-mapping editing",
            "hierarchy and technology cells only appear on the refusal path in these tests",
            "a cell merged by opt is attributed to one surviving statement, so the other use site is refused rather than guessed",
        ],
        "boundaries": [
            "automatic mapping is output-port bit aliasing plus per-pass src provenance, not a full pass database",
            "no flatten/hierarchy/tech-map editing",
            "no transaction/ProofManifest beyond the existing edit plan",
        ],
        "failures": FAILS,
    }
    out = HERE.parent.parent / "artifacts" / "phase6_report.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 6 subset gate (automatic mapping admission, incomplete/unknown/tech/hierarchy refusal)")
    print(f"report: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
