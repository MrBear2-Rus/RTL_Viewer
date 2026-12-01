#!/usr/bin/env python3
"""Phase-4 automatic mapping regression (opt=false vs opt=true)."""
from __future__ import annotations

import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_core as seir  # noqa: E402
import seir_mapping as mapping  # noqa: E402
import seir_relation as relation  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def load(name):
    path = HERE / "tests" / name
    return seir.elaborate(seir.freeze(path, {"top": "m"}), "m")


def main() -> int:
    shared = load("shared.v")
    graph = mapping.derive(shared)
    check(len(graph.relations) == 1, "shared: one optimized relation", str(graph.to_json()))
    record = graph.relations[0]
    check(record.kind == "merge" and len(record.inputs) == 2,
          "shared: automatic merge relation", str(record))
    check(record.evidence == "SourceAttributed",
          "shared: evidence category recorded", record.evidence)
    # The caller can use the automatic relation to detect cell-only ambiguity.
    try:
        graph.require_unique(record.outputs[0])
    except relation.Ambiguous as exc:
        check(set(exc.candidates) == set(record.inputs),
              "shared: cell-only selection remains ambiguous", str(exc.candidates))
    else:
        check(False, "shared: cell-only selection remains ambiguous")

    assign = load("assign.v")
    graph = mapping.derive(assign)
    check(len(graph.relations) == 1 and graph.relations[0].kind == "lower",
          "assign: one-to-one lower relation", str(graph.to_json()))
    check(len(graph.relations[0].inputs) == 1, "assign: one source expression")

    two = load("two.v")
    graph = mapping.derive(two)
    check(len(graph.relations) == 2 and
          all(rel.kind == "lower" for rel in graph.relations),
          "two outputs: two independent lower relations", str(graph.to_json()))

    try:
        graph.invalidate("different-artifact")
    except relation.StaleMapping:
        check(True, "automatic mapping rejects changed artifact")
    else:
        check(False, "automatic mapping rejects changed artifact")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 4 automatic mapping (shared merge, lower, artifact freshness)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
