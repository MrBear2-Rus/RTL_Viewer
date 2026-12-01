#!/usr/bin/env python3
"""Read-only teaching projection of a SEIR version.

Every claim in the output is backed by a source span taken from the version
itself, or by a version-level fact (schema, ID, config). Nothing is inferred
from Yosys, from synthesis, or from a previous version: this module only
re-describes what the IR already contains, in a stable order.
"""
from __future__ import annotations

import hashlib
import json

import seir_core

SCHEMA = "sigflow.seir-edu/1"


def _span(origin: seir_core.Origin | None) -> dict | None:
    if origin is None:
        return None
    return {"source": origin.source, "start": origin.start, "end": origin.end,
            "spelling": origin.spelling}


def _shape(expr: seir_core.Expr) -> str:
    """Structural fingerprint that ignores node IDs and source offsets."""
    payload = json.dumps(expr.payload, sort_keys=True, separators=(",", ":"))
    children = ",".join(_shape(child) for child in expr.operands)
    text = f"{expr.kind}({expr.type.width},{expr.type.signed},{payload})[{children}]"
    return hashlib.sha256(text.encode("utf-8")).hexdigest()[:16]


def _walk(expr: seir_core.Expr, depth: int, out: list[dict]) -> None:
    rule = {
        "literal": "a sized literal keeps its own width; an unsized one takes the context width",
        "read": "a port read keeps its declared width, then converts to the context width",
        "binary": "operands are widened to max(own width, context width) before the operator",
        "not": "the operand is widened to the context width before the bitwise negation",
        "convert": "an explicit extension/truncation node records the width change",
    }.get(expr.kind, "no teaching rule recorded for this node kind")
    out.append({
        "kind": "expr", "depth": depth, "expr_kind": expr.kind,
        "text": f"{expr.kind} node in {expr.type.width} bit(s), "
                f"{'signed' if expr.type.signed else 'unsigned'}",
        "width": expr.type.width, "signed": expr.type.signed,
        "payload": dict(expr.payload), "rule": rule,
        "origin": _span(expr.origin), "shape": _shape(expr),
    })
    for child in expr.operands:
        _walk(child, depth + 1, out)


def explain(version: seir_core.IrVersion) -> dict:
    steps: list[dict] = [{
        "kind": "version",
        "text": f"version {version.id} is the content address of this snapshot, "
                f"its config and its module",
        "facts": {"version": version.id, "schema": version.schema,
                  "snapshot": version.snapshot.id,
                  "config": dict(version.snapshot.config),
                  "source_sha256": dict(version.snapshot.files)},
        "origin": None,
    }, {
        "kind": "module",
        "text": f"module {version.module.name} declares "
                f"{len(version.module.ports)} ports and "
                f"{len(version.module.assigns)} continuous assigns",
        "facts": {"module": version.module.name,
                  "stats": dict(version.stats)},
        "origin": _span(version.module.origin),
    }]
    for port in version.module.ports.values():
        steps.append({
            "kind": "port",
            "text": f"{port.direction} {port.name} is {port.type.width} bit(s), "
                    f"{'signed' if port.type.signed else 'unsigned'}",
            "facts": {"name": port.name, "direction": port.direction,
                      "width": port.type.width, "signed": port.type.signed},
            "origin": _span(port.origin),
        })
    for assign in version.module.assigns:
        target = version.module.ports[assign.lhs].type.width
        steps.append({
            "kind": "assign",
            "text": f"{assign.lhs} is driven by a {assign.expr.kind} expression "
                    f"in the context width {target}",
            "facts": {"lhs": assign.lhs, "context_width": target,
                      "expr_kind": assign.expr.kind,
                      "shape": _shape(assign.expr)},
            "origin": _span(assign.origin),
        })
        _walk(assign.expr, 1, steps)
    for index, step in enumerate(steps):
        step["step"] = index
    return {"schema": SCHEMA, "version": version.id,
            "module": version.module.name, "steps": steps}


def diff(left: seir_core.IrVersion, right: seir_core.IrVersion) -> dict:
    """Compare two versions by port/assign structure, not by node ID."""
    def ports(version):
        return {name: (port.direction, port.type.width, port.type.signed)
                for name, port in version.module.ports.items()}

    def assigns(version):
        return {assign.lhs: _shape(assign.expr) for assign in version.module.assigns}

    lp, rp, la, ra = ports(left), ports(right), assigns(left), assigns(right)
    return {
        "schema": SCHEMA,
        "left": left.id, "right": right.id,
        "ports_added": sorted(set(rp) - set(lp)),
        "ports_removed": sorted(set(lp) - set(rp)),
        "ports_changed": sorted(name for name in set(lp) & set(rp) if lp[name] != rp[name]),
        "assigns_added": sorted(set(ra) - set(la)),
        "assigns_removed": sorted(set(la) - set(ra)),
        "assigns_changed": sorted(name for name in set(la) & set(ra) if la[name] != ra[name]),
    }


def main() -> int:
    import argparse
    from pathlib import Path

    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--top", default="")
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    version = seir_core.elaborate(seir_core.freeze(args.source, {"top": args.top}),
                                  args.top or None)
    Path(args.out).write_text(json.dumps(explain(version), indent=2, ensure_ascii=False),
                              encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
