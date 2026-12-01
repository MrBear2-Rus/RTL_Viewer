#!/usr/bin/env python3
"""Phase-6 pass-level provenance from real Yosys pass dumps.

The earlier mapping only compared the `opt=false` and `opt=true` netlists and
associated cells with output-port bits. That is a bit-alias mapping: it says
nothing about *when* a cell appeared, which pass rewrote it, or where in the
source it came from.

This module runs Yosys with a `write_json` after each pass the engine actually
executes (`hierarchy`, `proc`, `opt`) and records, per cell: its type, its
`src` attribute, the stage it first appears in, the stage it disappears in, and
the output-port bits it drives. Source spans are parsed from `src` and mapped
back to byte offsets so an admission decision can require the cell to come from
the statement being edited.

Boundaries, stated as code:
  * only the three passes above are traced; `techmap`, `abc`, `flatten`,
    `memory` and user pass scripts are not;
  * a cell without `src` is reported as `unknown` and blocks admission;
  * hierarchy (any submodule cell) and technology cells (`$lut`, `$_*`,
    `$__*`) are refused, not approximated;
  * the trace is a structural record, not a proof of equivalence.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import tempfile
from pathlib import Path
from typing import Any

import seir_core

HERE = Path(__file__).resolve().parent
ROOT = next((p for p in HERE.parents if (p / "build-local").is_dir()), HERE.parents[2])

SCHEMA = "sigflow.seir-provenance/1"
STAGES = ("hierarchy", "proc", "opt")
TECH_PREFIXES = ("$_", "$__", "$lut")

ENGINE_YOSYS = ROOT / "external" / "fpga-tools" / "runtime" / "yosys" / "bin" / \
    ("yosys.exe" if os.name == "nt" else "yosys")


class ProvenanceUnsupported(RuntimeError):
    pass


def yosys_binary() -> Path:
    override = os.environ.get("SEIR_YOSYS")
    path = Path(override) if override else ENGINE_YOSYS
    if not path.exists():
        raise ProvenanceUnsupported(f"no Yosys binary at {path}")
    return path


def _line_offsets(text: str) -> list[int]:
    offsets = [0]
    for index, char in enumerate(text.encode("utf-8")):
        if char == 10:
            offsets.append(index + 1)
    return offsets


def _spans(src: str | None, source_name: str, offsets: list[int],
           text_len: int) -> list[dict[str, Any]]:
    """Parse Yosys `src` (`file:line.col-line.col`, `|`-separated) to bytes."""
    if not src:
        return []
    out: list[dict[str, Any]] = []
    for part in str(src).split("|"):
        match = re.match(r"([^:]+):(\d+)\.(\d+)-(\d+)\.(\d+)$", part.strip())
        if not match:
            continue
        name, line_a, col_a, line_b, col_b = match.groups()
        if Path(name).name != Path(source_name).name:
            out.append({"file": name, "line_start": int(line_a), "line_end": int(line_b),
                        "start": None, "end": None, "external": True})
            continue
        first, last = int(line_a), int(line_b)
        if not (1 <= first <= len(offsets)) or not (1 <= last <= len(offsets)):
            continue
        start = min(offsets[first - 1] + int(col_a) - 1, text_len)
        end = min(offsets[last - 1] + int(col_b), text_len)
        out.append({"file": name, "line_start": first, "line_end": last,
                    "start": start, "end": end, "external": False})
    return out


def _cells(stage: dict[str, Any], module: str) -> dict[str, dict[str, Any]]:
    body = stage.get("modules", {}).get(module)
    if body is None:
        raise ProvenanceUnsupported(f"module {module!r} missing from a pass dump")
    cells: dict[str, dict[str, Any]] = {}
    for cell_id, cell in body.get("cells", {}).items():
        outputs: set[int] = set()
        for pin, direction in cell.get("port_directions", {}).items():
            if direction == "output":
                outputs.update(bit for bit in cell.get("connections", {}).get(pin, [])
                               if isinstance(bit, int))
        cells[cell_id] = {"type": cell.get("type", ""),
                          "attributes": cell.get("attributes", {}),
                          "src": cell.get("attributes", {}).get("src"),
                          "output_bits": outputs}
    return cells


def _is_tech(cell_type: str) -> bool:
    return cell_type.startswith(TECH_PREFIXES)


def classify(stages: list[dict[str, Any]], module: str, source_name: str,
             text: str) -> dict[str, Any]:
    """Build the provenance report from pass dumps (no Yosys involved).

    Kept separate from :func:`trace` so the refusal logic can be exercised on
    synthetic netlists without pretending a real pass produced them.
    """
    if len(stages) != len(STAGES):
        raise ProvenanceUnsupported(f"expected {len(STAGES)} pass dumps")
    design_modules = set()
    for stage in stages:
        design_modules |= set(stage.get("modules", {}))
    offsets = _line_offsets(text)

    per_stage = [_cells(stage, module) for stage in stages]
    cell_ids: list[str] = []
    for cells in per_stage:
        for cell_id in cells:
            if cell_id not in cell_ids:
                cell_ids.append(cell_id)

    records: dict[str, dict[str, Any]] = {}
    tech: list[str] = []
    hierarchy: list[str] = []
    for cell_id in cell_ids:
        present = [index for index, cells in enumerate(per_stage) if cell_id in cells]
        first, last = present[0], present[-1]
        # Admission concerns the final netlist.  A cell may retain its name
        # while a pass changes its attributes, type, or connections.
        cell = per_stage[last][cell_id]
        spans = _spans(cell["src"], source_name, offsets, len(text.encode("utf-8")))
        record = {
            "id": cell_id,
            "type": cell["type"],
            "first_stage": STAGES[first],
            "last_stage": STAGES[last],
            "stages": [STAGES[index] for index in present],
            "stage_observations": [
                {"stage": STAGES[index], "type": per_stage[index][cell_id]["type"],
                 "src": per_stage[index][cell_id]["src"],
                 "output_bits": sorted(per_stage[index][cell_id]["output_bits"])}
                for index in present
            ],
            "src": cell["src"],
            "spans": spans,
            "external_src": any(span["external"] for span in spans),
            "output_bits": sorted(cell["output_bits"]),
            "tech": _is_tech(cell["type"]),
            "hierarchy": cell["type"] in design_modules,
            "unknown_src": not spans,
        }
        records[cell_id] = record
        if record["tech"]:
            tech.append(cell_id)
        if record["hierarchy"]:
            hierarchy.append(cell_id)

    final = per_stage[-1]
    ports: dict[str, dict[str, Any]] = {}
    body = stages[-1]["modules"][module]
    for name, port in body.get("ports", {}).items():
        if port.get("direction") != "output":
            continue
        bits = [bit for bit in port.get("bits", []) if isinstance(bit, int)]
        serving = sorted(cell_id for cell_id, cell in final.items()
                         if cell["output_bits"] & set(bits))
        ports[name] = {
            "bits": bits,
            "cells": serving,
            "unknown": [cell_id for cell_id in serving
                        if records[cell_id]["unknown_src"]],
            "tech": [cell_id for cell_id in serving if records[cell_id]["tech"]],
            "hierarchy": [cell_id for cell_id in serving
                          if records[cell_id]["hierarchy"]],
        }

    unknown = sorted(cell_id for cell_id, record in records.items()
                     if record["unknown_src"])
    return {
        "schema": SCHEMA,
        "module": module,
        "source": source_name,
        "stages": list(STAGES),
        "cells": records,
        "ports": ports,
        "unknown": unknown,
        "tech": sorted(tech),
        "hierarchy": sorted(hierarchy),
        "cell_counts": {STAGES[index]: len(cells) for index, cells in enumerate(per_stage)},
        "refused": bool(tech or hierarchy),
    }


def trace(version: seir_core.IrVersion, work: Path | None = None) -> dict[str, Any]:
    own_work = work is None
    work = Path(tempfile.mkdtemp(prefix="seir-prov-")) if work is None else work
    try:
        source_name, source_bytes = next(iter(version.snapshot.bytes.items()))
        text = source_bytes.decode("utf-8")
        (work / Path(source_name).name).write_bytes(source_bytes)
        script = (f"read_verilog {Path(source_name).name}; "
                  f"hierarchy -top {version.module.name}; write_json s0.json; "
                  "proc; write_json s1.json; opt; write_json s2.json")
        result = subprocess.run([str(yosys_binary()), "-q", "-p", script],
                                cwd=work, capture_output=True, text=True, encoding="utf-8")
        if result.returncode:
            raise ProvenanceUnsupported((result.stderr or result.stdout)[-600:])
        stages = [json.loads((work / f"s{index}.json").read_text(encoding="utf-8"))
                  for index in range(len(STAGES))]
        report = classify(stages, version.module.name, source_name, text)
        report["version"] = version.id
        return report
    finally:
        if own_work:
            import shutil
            shutil.rmtree(work, ignore_errors=True)


def admit(version: seir_core.IrVersion, report: dict[str, Any],
          expr_id: str) -> dict[str, Any]:
    """Decide whether the expression may be edited, with reasons."""
    if report.get("version") != version.id:
        return {"ok": False, "reasons": ["missing or stale provenance version"]}
    assign = next((item for item in version.module.assigns if item.expr.id == expr_id), None)
    if assign is None:
        return {"ok": False, "reasons": [f"no assign for expression {expr_id}"]}
    port = report["ports"].get(assign.lhs)
    if port is None:
        return {"ok": False, "reasons": [f"no traced output port {assign.lhs!r}"]}
    reasons: list[str] = []
    if not port["cells"]:
        reasons.append(f"no cell drives output {assign.lhs!r}")
    if port["unknown"]:
        reasons.append("cells without src: " + ", ".join(port["unknown"]))
    if port["tech"]:
        reasons.append("technology cells: " + ", ".join(port["tech"]))
    if port["hierarchy"]:
        reasons.append("hierarchy cells: " + ", ".join(port["hierarchy"]))

    origin = assign.origin
    inside: list[str] = []
    outside: list[str] = []
    for cell_id in port["cells"]:
        spans = report["cells"][cell_id]["spans"]
        if not spans:
            continue
        if any(span["start"] is not None and span["end"] is not None and
               span["start"] < origin.end and span["end"] > origin.start for span in spans):
            inside.append(cell_id)
        else:
            outside.append(cell_id)
    if port["cells"] and not inside:
        reasons.append("no cell source span overlaps the edited statement")
    if outside:
        reasons.append("some output-driving cells have no source overlap with the edited statement")
    return {"ok": not reasons, "reasons": reasons,
            "lhs": assign.lhs, "cells": port["cells"],
            "cells_inside_statement": inside, "cells_outside_statement": outside}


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
        report = trace(version)
    except (OSError, RuntimeError, seir_core.SeirError) as exc:
        print(f"FAIL provenance: {exc}", file=os.sys.stderr)
        return 2
    Path(args.out).write_text(json.dumps(report, indent=2, ensure_ascii=False),
                              encoding="utf-8", newline="\n")
    print(f"cells={len(report['cells'])} unknown={len(report['unknown'])} "
          f"tech={len(report['tech'])} hierarchy={len(report['hierarchy'])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
