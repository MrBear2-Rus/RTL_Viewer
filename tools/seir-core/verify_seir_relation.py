#!/usr/bin/env python3
"""Phase-4 prototype regression: shared merge, ambiguity, stale mapping, split."""
from __future__ import annotations

import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_core as seir  # noqa: E402
import seir_edit as edit  # noqa: E402
import seir_relation as rel  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def main() -> int:
    path = HERE / "tests" / "shared.v"
    version = seir.elaborate(seir.freeze(path, {"top": "m"}), "m")
    y_expr = version.module.assigns[0].expr
    z_expr = version.module.assigns[1].expr
    artifact = "artifact-sha-1"

    graph = rel.shared_merge(artifact, "$add$1", (y_expr.id, z_expr.id))
    check(graph.resolve_cell("$add$1") == [y_expr.id, z_expr.id],
          "merge: one cell resolves to both expressions")
    try:
        graph.require_unique("$add$1")
    except rel.Ambiguous as exc:
        check(exc.candidates == [y_expr.id, z_expr.id], "merge: cell-only selection is ambiguous")
    else:
        check(False, "merge: cell-only selection is ambiguous")

    # The user selects the y expression explicitly; the edit must not touch z.
    tx = edit.begin(version, edit.EditIntent(version.id, y_expr.id, "-", ("z",)))
    patched = edit.apply_plan(version, tx.plan)
    check(b"assign y = a - b;" in patched and b"assign z = a + b;" in patched,
          "shared y/z: only y expression patched", patched.decode())
    check(tx.plan.reference.mode == "exhaustive" and
          tx.plan.reference.frame_preserved, "shared y/z: frame z preserved",
          str(tx.plan.reference))

    # Split: one expression can be duplicated into multiple cells.
    split = rel.RelationGraph(artifact)
    split.add(rel.RelationRecord("split", artifact, (y_expr.id,), ("cellA", "cellB"),
                                 "split", "ExactRecorded", "complete"))
    check(split.resolve_cell("cellA") == [y_expr.id] and
          split.resolve_cell("cellB") == [y_expr.id], "split: both outputs point to one expression")

    # Instance path/parameter metadata is preserved verbatim.
    graph2 = rel.shared_merge(artifact, "$add$u0", (y_expr.id,),
                              instance_path=("u0",), parameters={"W": "8"})
    record2 = graph2.relations[0]
    check(record2.instance_path == ("u0",) and dict(record2.parameters) == {"W": "8"},
          "relation keeps instance path/parameters", record2.to_json())
    graph2.mark_unknown("internal-cell", "internal net not in phase-1 subset")
    check(graph2.unknown_cells() == ["internal-cell"] and
          graph2.resolve_cell("internal-cell") == [],
          "unknown cell is explicit, not a silent omission")

    # Stale artifact must invalidate the mapping.
    try:
        graph.invalidate("artifact-sha-2")
    except rel.StaleMapping:
        check(True, "mapping invalidated by artifact hash")
    else:
        check(False, "mapping invalidated by artifact hash")

    # Missing relation is unknown, not silently accepted.
    try:
        graph.require_unique("missing-cell")
    except rel.RelationError:
        check(True, "missing cell relation rejected")
    else:
        check(False, "missing cell relation rejected")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 4 prototype (shared merge/ambiguity, split, stale mapping, frame z)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
