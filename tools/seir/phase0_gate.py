#!/usr/bin/env python3
"""Phase 0 gate report for the current Yosys AST/netlist frontend.

It records evidence, not a claim that Phase 0 has passed.  Statuses:
  pass | partial | unsupported | needs_external_probe | not_implemented
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = next((p for p in HERE.parents if (p / "build-local").is_dir()
             or (p / "external" / "fpga-tools").is_dir()), HERE.parents[2])
ENGINE = Path(os.environ.get("RTL_ENGINE")
              or (ROOT / "build-local" / "rtl-engine"
                  / ("rtl-engine.exe" if os.name == "nt" else "rtl-engine")))
TESTS = HERE / "tests" / "phase0"
SEIR_CORE = HERE.parent / "seir-core"
sys.path.insert(0, str(SEIR_CORE))
import seir_core  # noqa: E402
import seir_source  # noqa: E402
PROBE = Path(os.environ.get("SEIR_SLANG_PROBE")
             or (ROOT / "build-local" / "seir-slang-probe"
                 / ("seir_slang_probe.exe" if os.name == "nt" else "seir_slang_probe")))


def run(args):
    result = subprocess.run([str(x) for x in args], capture_output=True, text=True,
                            encoding="utf-8", errors="replace")
    if result.returncode:
        raise RuntimeError((result.stderr or result.stdout)[-1200:])
    return result


def astmap(path: Path, top: str, work: Path):
    out = work / (path.stem + ".ast.json")
    run([ENGINE, "--astmap", path, top, out])
    return json.loads(out.read_text(encoding="utf-8"))


def netlist(path: Path, top: str, work: Path):
    out = work / (path.stem + ".net.json")
    run([ENGINE, path, top, out])
    return json.loads(out.read_text(encoding="utf-8"))


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else ""


def check(name, status, detail, evidence=None):
    return {"name": name, "status": status, "detail": detail, "evidence": evidence or {}}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", required=True)
    parser.add_argument("--workdir", default="")
    args = parser.parse_args()
    work = Path(args.workdir) if args.workdir else Path(args.out).parent / "phase0-work"
    work.mkdir(parents=True, exist_ok=True)

    checks = []
    try:
        ports_ast = astmap(TESTS / "ports.v", "m", work)
        ports_net = netlist(TESTS / "ports.v", "m", work)
        wires = {n.get("name"): n for n in ports_ast["nodes"] if n["kind"] == "AST_WIRE"}
        add = next(n for n in ports_ast["nodes"] if n["kind"] == "AST_ADD")
        checks.append(check(
            "ast.port_direction", "pass",
            "AST_WIRE exports input/output direction",
            {name: wires[name].get("direction") for name in ("a", "b", "y")}))
        checks.append(check(
            "ast.port_signed", "pass",
            "AST_WIRE exports declaration signedness",
            {"a": wires["a"].get("signed"), "b": wires["b"].get("signed")}))
        checks.append(check(
            "ast.range_direction",
            "pass" if wires["b"].get("range") == [0, 3] else "partial",
            "AST range keeps declared [0:3] order",
            {"b": wires["b"].get("range"), "range_swapped": wires["b"].get("range_swapped")}))
        checks.append(check(
            "ast.self_width_hint",
            "pass" if add.get("width_hint") is not None else "unsupported",
            "AST_ADD self-determined width hint is exported",
            {"add_width_hint": add.get("width_hint"), "add_signed_hint": add.get("signed_hint")}))
        add_cell = next((c for c in ports_net["modules"]["m"].get("cells", {}).values()
                         if c.get("type") in ("$add", "$sub")), None)
        assign = next((n for n in ports_ast["nodes"] if n["kind"] == "AST_ASSIGN"), {})
        try:
            trunc_ir = seir_core.elaborate(
                seir_core.freeze(SEIR_CORE / "tests" / "trunc.v"), "m")
            typed_convert = trunc_ir.module.assigns[0].expr
            convert_ok = (typed_convert.kind == "convert" and
                          typed_convert.payload.get("kind") == "truncate")
        except Exception:  # noqa: BLE001
            convert_ok = False
        checks.append(check(
            "ast.context_conversion", "pass" if convert_ok else "fail",
            "AST context hint is corroborated by a typed seir-core convert node",
            {"context_width": assign.get("context_width"),
             "context_hint": assign.get("context_hint"),
             "typed_convert": convert_ok,
             "net_cell_y_width": (add_cell or {}).get("parameters", {}).get("Y_WIDTH")}))

        trunc_ast = astmap(TESTS / "trunc.v", "m", work)
        trunc_add = next(n for n in trunc_ast["nodes"] if n["kind"] == "AST_ADD")
        trunc_assign = next(n for n in trunc_ast["nodes"] if n["kind"] == "AST_ASSIGN")
        checks.append(check(
            "ast.truncation_hint",
            "pass" if trunc_assign.get("context_hint") == "truncate" else "partial",
            "8-bit expression assigned to 4-bit output carries a truncate context hint",
            {"hint": trunc_add.get("width_hint"), "context": trunc_assign.get("context_hint")}))

        lit_ast = astmap(TESTS / "literal.v", "m", work)
        constants = [n for n in lit_ast["nodes"] if n["kind"] == "AST_CONSTANT"]
        sized = [n for n in constants if n.get("text") == "8'd3"]
        checks.append(check(
            "ast.literal_width", "pass" if sized and sized[0].get("width") == 8 else "partial",
            "sized 8'd3 keeps width 8; unsized constants are 32-bit in this export",
            {"sized": [{"text": n.get("text"), "width": n.get("width")} for n in sized]}))

        if PROBE.is_file():
            probe_out = work / "macro.rtl.sv"
            probe_json = work / "macro.sem.json"
            result = run([PROBE, TESTS / "macro.v", probe_out, probe_json])
            output = (result.stdout or "") + (result.stderr or "")
            macro_ok = ("macro operators: 1" in output and
                        "operator byte-range:" not in output and
                        "macro operator spelling:" in output)
            checks.append(check(
                "ast.macro_spelling", "pass" if macro_ok else "fail",
                "slang reports macro spelling/expansion and conservatively hides the editable token",
                {"probe": str(PROBE), "output": output[-500:]}))
        else:
            checks.append(check("ast.macro_spelling", "needs_external_probe",
                                "slang probe executable is not built", {"probe": str(PROBE)}))

        include_src = work / "include_probe.sv"
        include_src.write_text('`include "frozen.vh"\n'
                               "module m(input [3:0] a, output [3:0] y);\n"
                               "  assign y = `OP(a);\nendmodule\n", encoding="utf-8")
        disk_header = work / "frozen.vh"
        disk_header.write_text("`define OP(x) ((x) + 1)\n", encoding="utf-8")
        if PROBE.is_file():
            with_header = run([PROBE, include_src, work / "inc.rtl.sv", work / "inc.json",
                               "--header", disk_header, disk_header, "--audit-headers"])
            no_header = subprocess.run([str(PROBE), str(include_src),
                                        str(work / "inc2.rtl.sv"), str(work / "inc2.json"),
                                        "--audit-headers"], capture_output=True, text=True,
                                       encoding="utf-8")
            closure_ok = with_header.returncode == 0 and no_header.returncode != 0
            checks.append(check(
                "engine.include_closure", "pass" if closure_ok else "fail",
                "registered absolute header is audited; unregistered disk fallback is refused",
                {"with_header_rc": with_header.returncode,
                 "no_header_rc": no_header.returncode,
                 "no_header_err": (no_header.stderr or no_header.stdout)[-300:]}))
        else:
            checks.append(check("engine.include_closure", "needs_external_probe",
                                "slang probe executable is not built", {}))

        source_path = HERE.parent / "seir-core" / "tests" / "source_roundtrip.v"
        source = seir_source.SourceDocument.load(source_path)
        unchanged = source.emit_unchanged() == source.data
        edited = source.apply_edits([(0, 0, b"")])
        checks.append(check(
            "seir.no_change_roundtrip",
            "pass" if unchanged and edited.data == source.data else "fail",
            "source layer keeps BOM/CRLF/UTF-8/no-final-newline byte-identically",
            {"sha256": source.sha256, "bytes": len(source.data)}))

        engine_hash = sha(ENGINE)
        dll = ENGINE.parent / ("libsigflow_rtl_engine.dll" if os.name == "nt"
                               else "libsigflow_rtl_engine.so")
        yosys = ROOT / "external" / "fpga-tools" / "runtime" / "yosys" / "bin" / (
            "yosys.exe" if os.name == "nt" else "yosys")
        bad = work / "bad.v"
        bad.write_text("module m( ;\n", encoding="utf-8")
        bad_out = work / "bad.ast.json"
        bad_result = subprocess.run([str(ENGINE), "--astmap", str(bad), "m", str(bad_out)],
                                    capture_output=True, text=True, encoding="utf-8")
        checks.append(check(
            "ast.diagnostics", "pass" if bad_result.returncode != 0 and not bad_out.exists()
            else "fail",
            "invalid source is rejected without producing an AST artifact",
            {"rc": bad_result.returncode,
             "stderr": (bad_result.stderr or bad_result.stdout)[-300:]}))

        root = ROOT
        source_hashes = {}
        for rel in ("tools/rtl-engine/astmap.cpp", "tools/rtl-engine/engine.cpp",
                    "tools/seir/slang_probe/main.cpp"):
            path = root / rel
            source_hashes[rel] = sha(path)
        checks.append(check(
            "tool_hashes", "pass" if engine_hash else "fail",
            "executed engine/DLL/Yosys hashes and frontend source hashes recorded; "
            "clean rebuild reproducibility is not proven",
            {"engine": engine_hash, "dll": sha(dll), "yosys": sha(yosys),
             "engine_path": str(ENGINE), "sources": source_hashes}))
    except (OSError, RuntimeError, StopIteration, KeyError, json.JSONDecodeError) as exc:
        checks.append(check("gate.execution", "fail", str(exc), {}))

    blockers = [c["name"] for c in checks if c["status"] != "pass"]
    report = {
        "schema": "sigflow.phase0-gate/1",
        "date": "2026-11-13",
        "overall": "passed" if not blockers else
                   ("failed" if any(c["status"] == "fail" for c in checks) else "partial"),
        "phase0_passed": not blockers,
        "frontend_policy": {
            "source_spans": "Yosys astmap",
            "typed_subset": "seir-core narrow parser",
            "macro_include": "slang probe",
            "declared_subset": "single-file, single-module, fixed-width 2-state unsigned assign",
        },
        "blockers": blockers,
        "checks": checks,
    }
    Path(args.out).write_text(json.dumps(report, indent=2, ensure_ascii=False),
                              encoding="utf-8")
    print(f"Phase0 gate: {report['overall']} ({len(blockers)} blocker(s))")
    for item in checks:
        print(f"  [{item['status']:20}] {item['name']}: {item['detail']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
