#!/usr/bin/env python3
"""Read-only structural projection of the SEIR phase-1 subset.

Phase-2 prototype: typed Module -> ViewNodes/Edges with derivedFrom IDs.
It does not edit, prove behavior, or touch the wx Canvas.
"""
from __future__ import annotations

import argparse
import json
import sys
import uuid
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from seir_core import Expr, IrVersion, Module, elaborate, freeze

VIEW_SCHEMA = "sigflow.seir-view/0.1"
NAMESPACE = uuid.UUID("c2f3e5a1-8d4b-4f6e-9a70-3b1c9d2e4f60")


@dataclass(frozen=True)
class ViewNode:
    id: str
    kind: str
    name: str
    width: int
    derived_from: tuple[str, ...]
    origin: dict[str, Any] | None
    completeness: str = "complete_for_query"

    def to_json(self):
        return {"id": self.id, "kind": self.kind, "name": self.name,
                "width": self.width, "derivedFrom": list(self.derived_from),
                "origin": self.origin, "completeness": self.completeness}


@dataclass(frozen=True)
class ViewEdge:
    id: str
    src: str
    src_pin: str
    dst: str
    dst_pin: str
    width: int
    derived_from: tuple[str, ...]

    def to_json(self):
        return {"id": self.id, "src": self.src, "srcPin": self.src_pin,
                "dst": self.dst, "dstPin": self.dst_pin, "width": self.width,
                "derivedFrom": list(self.derived_from)}


@dataclass(frozen=True)
class ViewGraph:
    schema: str
    version: str
    contract: dict[str, Any]
    nodes: tuple[ViewNode, ...]
    edges: tuple[ViewEdge, ...]

    def to_json(self):
        return {"schema": self.schema, "version": self.version,
                "module": self.contract.get("module", "SEIR"),
                "contract": self.contract,
                "nodes": [n.to_json() for n in self.nodes],
                "edges": [e.to_json() for e in self.edges]}


def oid(version, semantic, kind):
    return str(uuid.uuid5(NAMESPACE, f"{version}|view|{kind}|{semantic}"))


def project(ir: IrVersion) -> ViewGraph:
    module: Module = ir.module
    nodes = {}
    edges = []
    port_node = {}
    for name, port in module.ports.items():
        node_id = oid(ir.id, port.id, f"port:{port.direction}")
        port_node[name] = node_id
        nodes[node_id] = ViewNode(node_id, "input" if port.direction == "input" else "output",
                                  name, port.type.width, (port.id,), port.origin.to_json())
    expr_node = {}

    def edge(src, src_pin, dst, dst_pin, width, derived):
        edge_id = oid(ir.id, f"{derived}:{src_pin}->{dst_pin}", "edge")
        edges.append(ViewEdge(edge_id, src, src_pin, dst, dst_pin, width, (derived,)))

    def visit(expr: Expr):
        if expr.id in expr_node:
            return expr_node[expr.id]
        if expr.kind == "read":
            node = port_node[expr.payload["name"]]
            expr_node[expr.id] = node
            return node
        if expr.kind == "literal":
            node_id = oid(ir.id, expr.id, "constant")
            nodes[node_id] = ViewNode(node_id, "constant", str(expr.payload["value"]),
                                      expr.type.width, (expr.id,),
                                      expr.origin.to_json() if expr.origin else None)
            expr_node[expr.id] = node_id
            return node_id
        kind = "convert" if expr.kind == "convert" else "operator"
        node_id = oid(ir.id, expr.id, kind)
        nodes[node_id] = ViewNode(node_id, kind,
                                  expr.payload.get("op", expr.payload.get("kind", expr.kind)),
                                  expr.type.width, (expr.id,),
                                  expr.origin.to_json() if expr.origin else None)
        expr_node[expr.id] = node_id
        for index, child in enumerate(expr.operands):
            child_id = visit(child)
            pin = {0: "lhs", 1: "rhs"}.get(index, f"in{index}") if expr.kind == "binary" else "in"
            edge(child_id, "out", node_id, pin, child.type.width, expr.id)
        return node_id

    for assign in module.assigns:
        source = visit(assign.expr)
        edge(source, "out", port_node[assign.lhs], "in", assign.expr.type.width, assign.id)

    contract = {
        "snapshot": ir.snapshot.id, "version": ir.id, "stage": "seir-view",
        "module": module.name,
        "query_kind": "structural", "observed_refs": [p.id for p in module.ports.values()],
        "preserved_queries": ["port connectivity", "bit width", "source origin"],
        "unsupported_queries": ["four-state", "timing", "hierarchy", "optimized netlist"],
        "temporal_bound": None, "checker_ref": None,
    }
    return ViewGraph(VIEW_SCHEMA, ir.id, contract, tuple(nodes.values()), tuple(edges))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--top", default="")
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    try:
        ir = elaborate(freeze(args.source, {"top": args.top}), args.top or None)
        view = project(ir)
    except Exception as exc:
        print(f"FAIL seir-view: {exc}", file=sys.stderr)
        return 2
    Path(args.out).write_text(json.dumps(view.to_json(), indent=2, ensure_ascii=False),
                              encoding="utf-8")
    print(f"SEIR view {view.schema} version={ir.id[:12]} nodes={len(view.nodes)} edges={len(view.edges)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())