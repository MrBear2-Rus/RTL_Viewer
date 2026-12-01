#!/usr/bin/env python3
"""Automatic Phase-4 relation derivation from two Yosys stages.

`opt=false` gives per-expression cells; `opt=true` gives optimized cells.  A
cell is associated with output ports by its output bit sets.  Port aliases in
the optimized netlist (e.g. z sharing y bits) therefore produce many-to-one
merge relations without reading private pass state.

This is a bit/port-alias mapping, not a proof and not complete for internal
nets or pass-rewritten structures.
"""
from __future__ import annotations

import hashlib
import json
import os
import subprocess
import tempfile
from pathlib import Path
from typing import Any

import seir_core
import seir_relation

HERE = Path(__file__).resolve().parent
ROOT = next((p for p in HERE.parents if (p / "build-local").is_dir()), HERE.parents[2])
class MappingUnsupported(RuntimeError):
    pass


ENGINE = Path(os.environ.get("RTL_ENGINE")
              or (ROOT / "build-local" / "rtl-engine"
                  / ("rtl-engine.exe" if os.name == "nt" else "rtl-engine")))


def run_netlist(version: seir_core.IrVersion, optimize: bool, work: Path) -> tuple[dict, str]:
    source_name, source_bytes = next(iter(version.snapshot.bytes.items()))
    request = {
        "sources": [{"filename": source_name,
                     "contents": source_bytes.decode("utf-8")}],
        "top": version.module.name,
        "optimize": optimize,
    }
    request_path = work / f"request-{int(optimize)}.json"
    result_path = work / f"result-{int(optimize)}.json"
    request_path.write_text(json.dumps(request), encoding="utf-8")
    result = subprocess.run([str(ENGINE), "--project-json", str(request_path),
                             str(result_path)], capture_output=True, text=True,
                            encoding="utf-8")
    if result.returncode:
        raise RuntimeError((result.stderr or result.stdout)[-800:])
    payload = json.loads(result_path.read_text(encoding="utf-8"))
    text = payload["netlist"]
    return json.loads(text), text


def assert_flat(pre: dict, post: dict) -> None:
    hierarchy = set(pre.get("modules", {})) | set(post.get("modules", {}))
    for netlist in (pre, post):
        for module in netlist.get("modules", {}).values():
            for cell in module.get("cells", {}).values():
                if cell.get("type") in hierarchy:
                    raise MappingUnsupported("hierarchy/flatten mapping is not supported")


def output_ports(module: dict[str, Any]) -> dict[str, set[int | str]]:
    return {name: set(port.get("bits", []))
            for name, port in module.get("ports", {}).items()
            if port.get("direction") == "output"}


def served_ports(cell: dict[str, Any], ports: dict[str, set[int | str]]) -> set[str]:
    directions = cell.get("port_directions", {})
    bits: set[int | str] = set()
    for pin, direction in directions.items():
        if direction == "output":
            bits.update(cell.get("connections", {}).get(pin, []))
    return {name for name, port_bits in ports.items() if bits & port_bits}


def derive(version: seir_core.IrVersion, work: Path | None = None) -> seir_relation.RelationGraph:
    own_work = work is None
    if work is None:
        work = Path(tempfile.mkdtemp(prefix="seir-map-"))
    pre, _ = run_netlist(version, False, work)
    post, post_text = run_netlist(version, True, work)
    assert_flat(pre, post)
    pre_module = pre["modules"][version.module.name]
    post_module = post["modules"][version.module.name]
    pre_ports = output_ports(pre_module)
    post_ports = output_ports(post_module)
    expr_by_output = {assign.lhs: assign.expr.id for assign in version.module.assigns}

    pre_served: dict[str, set[str]] = {}
    for cell_id, cell in pre_module.get("cells", {}).items():
        pre_served[cell_id] = served_ports(cell, pre_ports)
    post_served: dict[str, set[str]] = {
        cell_id: served_ports(cell, post_ports)
        for cell_id, cell in post_module.get("cells", {}).items()
    }

    artifact = hashlib.sha256(post_text.encode("utf-8")).hexdigest()
    graph = seir_relation.RelationGraph(artifact)
    for post_id, ports in post_served.items():
        inputs: list[str] = []
        for pre_id, pre_ports_set in pre_served.items():
            if ports & pre_ports_set:
                for output in pre_ports_set:
                    expr = expr_by_output.get(output)
                    if expr and expr not in inputs:
                        inputs.append(expr)
        if not inputs:
            graph.mark_unknown(post_id, "optimized cell has no output-port relation")
            continue
        kind = "merge" if len(inputs) > 1 else "lower"
        graph.add(seir_relation.RelationRecord(
            "auto:" + post_id, artifact, tuple(inputs), (post_id,), kind,
            "SourceAttributed", "complete_for_ports",
            cell_types=(post_module["cells"][post_id].get("type", ""),)))
    return graph


def main() -> int:
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--top", required=True)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    try:
        version = seir_core.elaborate(seir_core.freeze(args.source, {"top": args.top}),
                                      args.top)
        graph = derive(version)
        Path(args.out).write_text(json.dumps(graph.to_json(), indent=2, ensure_ascii=False),
                                  encoding="utf-8")
        print(f"relations={len(graph.relations)} artifact={graph.artifact[:12]}")
    except (OSError, RuntimeError, seir_core.SeirError) as exc:
        print(f"FAIL mapping: {exc}", file=os.sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
