#!/usr/bin/env python3
"""SEIR phase-2 structural projection regression (read-only ViewGraph)."""
from __future__ import annotations

import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_core as seir  # noqa: E402
import seir_view as view  # noqa: E402

FAILS: list[str] = []


def check(condition: bool, label: str, detail: str = "") -> None:
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, ("< " + detail[:300]) if detail else "")


def snapshot(text: str):
    data = text.encode("utf-8")
    import hashlib
    digest = hashlib.sha256(data).hexdigest()
    sid = hashlib.sha256(json.dumps({"files": {"m.v": digest}, "config": {}},
                                    sort_keys=True).encode()).hexdigest()
    return seir.Snapshot(sid, {"m.v": digest}, {"m.v": data}, {})


def semantic_ids(module) -> set[str]:
    ids = {p.id for p in module.ports.values()} | {a.id for a in module.assigns}

    def walk(expr):
        ids.add(expr.id)
        for child in expr.operands:
            walk(child)
    for assign in module.assigns:
        walk(assign.expr)
    return ids


def load(name: str):
    text = (HERE / "tests" / name).read_text(encoding="utf-8")
    ir = seir.elaborate(snapshot(text), "m")
    return ir, view.project(ir)


def main() -> int:
    ir, graph = load("assign.v")
    check(graph.schema == "sigflow.seir-view/0.1" and graph.version == ir.id,
          "view schema/version")
    kinds = sorted(n.kind for n in graph.nodes)
    check(kinds == ["input", "input", "operator", "output"], "view node kinds", str(kinds))
    check(len(graph.edges) == 3, "three expression edges", str(len(graph.edges)))
    edge_pins = sorted((e.src_pin, e.dst_pin) for e in graph.edges)
    check(edge_pins == [("out", "in"), ("out", "lhs"), ("out", "rhs")],
          "operand/output pins", str(edge_pins))
    check(all(e.width == 4 for e in graph.edges), "edge widths")
    ids = semantic_ids(ir.module)
    check(all(set(n.derived_from) <= ids for n in graph.nodes),
          "nodes cite semantic IDs")
    check(all(set(e.derived_from) <= ids for e in graph.edges),
          "edges cite semantic IDs")
    check(graph.contract["checker_ref"] is None and
          "four-state" in graph.contract["unsupported_queries"],
          "contract does not claim proof")
    check(view.project(ir).to_json() == graph.to_json(), "projection is deterministic")

    ir, graph = load("trunc.v")
    conversions = [n for n in graph.nodes if n.kind == "convert"]
    check(len(conversions) == 1 and conversions[0].width == 4,
          "truncation becomes an explicit convert node", str(conversions))
    ir, graph = load("literal.v")
    constants = [n for n in graph.nodes if n.kind == "constant"]
    check(len(constants) == 1 and constants[0].width == 8,
          "literal becomes a constant node", str(constants))

    # Every view node must have an origin in this prototype.
    check(all(n.origin and 0 <= n.origin["start"] <= n.origin["end"] for n in graph.nodes),
          "all view nodes carry source origins")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: SEIR phase-2 projection (nodes/edges/pins/derivedFrom/contract)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
