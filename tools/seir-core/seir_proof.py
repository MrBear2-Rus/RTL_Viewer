#!/usr/bin/env python3
"""Phase-5 unbounded check: sequential equivalence against an emitted model.

The bounded reference in `seir_behavior.verify` only checks the traces it is
given. This module emits a reference model from the same IR and asks Yosys for
sequential equivalence over all states and cycles:

    read_verilog gold.v; read_verilog ref.v; proc;
    equiv_make <top> <top>_ref equiv; hierarchy -top equiv;
    equiv_simple; equiv_induct; equiv_status -assert

`equiv_induct` is temporal induction, so a `proven` result is not a bounded
trace check. What it still does not cover, stated as code: four-state/X
semantics, timing, and any difference between the emitted reference and the
IR's intended meaning (the reference is generated from the IR, so this proves
RTL == IR, not IR == a human's intent).
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Any

import seir_behavior
import seir_provenance

SCHEMA = "sigflow.seir-proof/1"
TIMEOUT_SECONDS = 120


class ProofUnsupported(RuntimeError):
    pass


def _expr_text(expr) -> str:
    if expr.kind == "literal":
        value = int(expr.payload.get("value", 0))
        return f"{expr.type.width}'d{value}"
    if expr.kind == "read":
        return str(expr.payload["name"])
    if expr.kind == "not":
        return f"(~{_expr_text(expr.operands[0])})"
    if expr.kind == "binary":
        return f"({_expr_text(expr.operands[0])} {expr.payload['op']} " \
               f"{_expr_text(expr.operands[1])})"
    if expr.kind == "convert":
        # Verilog applies the same extension/truncation on assignment.
        return _expr_text(expr.operands[0])
    raise ProofUnsupported(f"cannot print expression kind {expr.kind!r}")


def _assign_line(assign: seir_behavior.BAssign) -> str:
    # Blocking vs non-blocking changes the meaning of a read-after-write chain,
    # so the emitted reference must keep the operator the IR recorded.
    operator = "=" if assign.blocking else "<="
    return f"{assign.target} {operator} {_expr_text(assign.expr)};"


def emit_reference(version: seir_behavior.BehaviorVersion) -> str:
    module = version.module
    ref_name = module.name + "_ref"
    lines = [f"module {ref_name}("]
    ports = []
    for port in module.ports.values():
        width = "" if port.width == 1 else f"[{port.width - 1}:0] "
        kind = "reg " if port.is_reg else ""
        ports.append(f"  {port.direction} {kind}{width}{port.name}")
    lines.append(",\n".join(ports))
    lines.append(");")
    process = module.process
    lines.append(f"  always @({process.edge} {process.clock}) begin")
    body = process.body
    if isinstance(body, seir_behavior.BIf):
        lines.append(f"    if ({body.condition}) begin")
        for assign in body.reset:
            lines.append("      " + _assign_line(assign))
        lines.append("    end else begin")
        for assign in body.data:
            lines.append("      " + _assign_line(assign))
        lines.append("    end")
    else:
        lines.append(f"    case ({body.selector})")
        for value, assigns in body.items:
            lines.append(f"      {value}: begin")
            for assign in assigns:
                lines.append("        " + _assign_line(assign))
            lines.append("      end")
        lines.append("      default: begin")
        for assign in body.default:
            lines.append("        " + _assign_line(assign))
        lines.append("      end")
        lines.append("    endcase")
    lines.append("  end")
    lines.append("endmodule")
    return "\n".join(lines) + "\n"


def _parse_status(text: str) -> dict[str, Any]:
    counts = re.search(r"Of those cells (\d+) are proven and (\d+) are unproven", text)
    proven = int(counts.group(1)) if counts else None
    unproven = int(counts.group(2)) if counts else None
    success = "Equivalence successfully proven" in text
    if success and unproven == 0:
        status = "proven"
    elif counts is not None:
        status = "unknown"
    else:
        status = "unsupported"
    return {"status": status, "proven_cells": proven, "unproven_cells": unproven}


def prove(version: seir_behavior.BehaviorVersion, source_text: str,
          reference: str | None = None, work: Path | None = None,
          inductive: bool = True) -> dict[str, Any]:
    own_work = work is None
    work = Path(tempfile.mkdtemp(prefix="seir-proof-")) if work is None else work
    try:
        gold_name = "gold.v"
        ref_name = "ref.v"
        (work / gold_name).write_text(source_text, encoding="utf-8", newline="\n")
        text = reference if reference is not None else emit_reference(version)
        (work / ref_name).write_text(text, encoding="utf-8", newline="\n")
        top = version.module.name
        ref_top = top + "_ref"
        steps = [f"read_verilog {gold_name}", f"read_verilog {ref_name}", "proc",
                 f"equiv_make {top} {ref_top} equiv", "hierarchy -top equiv",
                 "equiv_simple"]
        if inductive:
            steps.append("equiv_induct")
        steps.append("equiv_status -assert")
        script = "; ".join(steps)
        try:
            result = subprocess.run([str(seir_provenance.yosys_binary()), "-p", script],
                                    cwd=work, capture_output=True, text=True,
                                    encoding="utf-8", timeout=TIMEOUT_SECONDS)
        except subprocess.TimeoutExpired:
            return {"schema": SCHEMA, "status": "timeout", "reason": "yosys timeout",
                    "inductive": inductive, "script": script}
        output = (result.stdout or "") + (result.stderr or "")
        parsed = _parse_status(output)
        return {"schema": SCHEMA, "inductive": inductive, "script": script,
                "exit": result.returncode, **parsed,
                "reason": "" if parsed["status"] == "proven" else _last_error(output)}
    finally:
        if own_work:
            shutil.rmtree(work, ignore_errors=True)


def _last_error(output: str) -> str:
    for line in reversed(output.splitlines()):
        if "ERROR" in line or "Warning" in line:
            return line.strip()[:300]
    return output.strip().splitlines()[-1][:300] if output.strip() else "no output"


def from_sequential(version) -> seir_behavior.BehaviorVersion:
    """Adapt the single-register `seir_sequential` model to the behaviour shape."""
    import seir_core
    module = version.module
    process = module.process
    body = process.body
    width = module.ports[body.data.target].width
    reset_expr = seir_core.Expr("reset", "literal", seir_core.SeirType(width),
                                payload={"value": body.reset_value,
                                         "text": f"{width}'d{body.reset_value}"})
    ports = {name: seir_behavior.BPort(name, port.direction, port.width, port.is_reg)
             for name, port in module.ports.items()}
    reset_assign = seir_behavior.BAssign(body.data.target, reset_expr,
                                         dict(body.reset_origin))
    data_assign = seir_behavior.BAssign(body.data.target, body.data.expr,
                                        dict(body.data.origin))
    if_body = seir_behavior.BIf(process.reset, (reset_assign,), (data_assign,))
    bprocess = seir_behavior.BProcess(process.clock, process.edge, process.reset,
                                      "if", if_body, dict(process.origin))
    bmodule = seir_behavior.BehaviorModule(module.id, module.name, ports, bprocess)
    return seir_behavior.BehaviorVersion(version.id, seir_behavior.SCHEMA,
                                         version.snapshot_sha, bmodule,
                                         dict(version.stats))


def load(source: Path, top: str = "m") -> tuple[seir_behavior.BehaviorVersion, str]:
    """Parse the IR, preferring the multi-register model, and keep the gold text."""
    import seir_sequential
    text = source.read_text(encoding="utf-8")
    try:
        return seir_behavior.parse(text, top), text
    except seir_behavior.BehaviorError:
        return from_sequential(seir_sequential.elaborate(text, top)), text


def main() -> int:
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--top", default="m")
    parser.add_argument("--out", required=True)
    parser.add_argument("--bounded-only", action="store_true")
    args = parser.parse_args()
    try:
        version, text = load(Path(args.source), args.top)
        report = prove(version, text, inductive=not args.bounded_only)
    except (OSError, RuntimeError, seir_behavior.BehaviorError) as exc:
        print(f"FAIL proof: {exc}", file=os.sys.stderr)
        return 2
    Path(args.out).write_text(json.dumps(report, indent=2, ensure_ascii=False),
                              encoding="utf-8", newline="\n")
    print(f"{report['status']} proven={report['proven_cells']} "
          f"unproven={report['unproven_cells']}")
    return 0 if report["status"] == "proven" else 1


if __name__ == "__main__":
    raise SystemExit(main())
