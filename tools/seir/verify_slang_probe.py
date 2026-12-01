#!/usr/bin/env python3
"""Repeatable, isolated checks for the local slang Phase 0 experiment."""
import hashlib
import json
import os
import re
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[4]
EXE = Path(os.environ.get("SEIR_SLANG_PROBE", ROOT / "build-local" /
                         "seir-slang-probe" / ("seir_slang_probe.exe" if os.name == "nt" else "seir_slang_probe")))


def nodes(value):
    if isinstance(value, dict):
        yield value
        for child in value.values():
            yield from nodes(child)
    elif isinstance(value, list):
        for child in value:
            yield from nodes(child)


def run_case(work, name, data, extra_sources=()):
    src, rtl, sem = (work / (name + suffix) for suffix in (".sv", ".roundtrip", ".json"))
    src.write_bytes(data)
    result = subprocess.run([str(EXE), str(src), str(rtl), str(sem), *(str(p) for p in extra_sources)],
                            capture_output=True, text=True, encoding="utf-8",
                            errors="replace", timeout=60)
    return result, rtl, sem


def main():
    if not EXE.is_file():
        raise SystemExit(f"missing probe: {EXE}; build slang_probe first")
    print("probe sha256:", hashlib.sha256(EXE.read_bytes()).hexdigest())
    lib = ROOT / "external" / "slang-gcc" / "lib" / "libsvlang.a"
    if lib.is_file():
        print("local static library sha256:", hashlib.sha256(lib.read_bytes()).hexdigest())
    with tempfile.TemporaryDirectory(prefix="seir-slang-") as tmp:
        work = Path(tmp)
        data = ("module m(input signed [7:0] a, input [0:3] b, output [3:0] y);\r\n"
                "  // 注释与空格\r\n  assign y = a + b + 3;\r\nendmodule\r\n").encode("utf-8")
        result, rtl, sem = run_case(work, "typed", data)
        assert result.returncode == 0, result.stderr
        assert rtl.read_bytes() == data, "CRLF, UTF-8 comment or whitespace changed"
        document = json.loads(sem.read_text(encoding="utf-8"))
        items = list(nodes(document))
        ports = {n["name"]: n for n in items if n.get("kind") == "Port" and n.get("name") in {"a", "b", "y"}}
        assert set(ports) == {"a", "b", "y"}
        assert (ports["a"]["direction"], ports["y"]["direction"]) == ("In", "Out")
        assert ports["a"]["type"]["range"] == "[7:0]"
        assert ports["a"]["type"]["elementType"]["isSigned"] is True
        assert ports["b"]["type"]["range"] == "[0:3]"
        adds = [n for n in items if n.get("kind") == "BinaryOp" and n.get("op") == "Add"]
        assert len(adds) == 2 and all(n["type"]["range"] == "[31:0]" for n in adds)
        assert any(n.get("kind") == "Conversion" and n.get("type", {}).get("range") == "[3:0]" for n in items)
        print("PASS: exact UTF-8/CRLF roundtrip, port directions, types and contextual conversion")
        print(result.stdout.strip())

        ranges = [(int(a), int(b)) for a, b in re.findall(r"operator byte-range: (\d+)\.\.(\d+);", result.stdout)]
        expected = [m.start() + 1 for m in re.finditer(rb" \+ ", data)]
        assert len(ranges) == 2 and sorted(a for a, _ in ranges) == expected, (ranges, expected)
        assert all(data[a:b] == b"+" for a, b in ranges)
        start, end = min(ranges)
        changed = data[:start] + b"-" + data[end:]
        result, rtl, sem = run_case(work, "token_patch", changed)
        assert result.returncode == 0, result.stderr
        assert rtl.read_bytes() == changed and changed[:start] == data[:start] and changed[end:] == data[end:]
        edited_nodes = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        edited_ops = [n.get("op") for n in edited_nodes if n.get("kind") == "BinaryOp"]
        assert edited_ops.count("Add") == 1 and edited_ops.count("Subtract") == 1, edited_ops
        print("PASS: exact non-macro operator byte spans allow an isolated, reparsed token patch")

        macro = (b"`define OP(x) ((x) + 1)\n"
                 b"module m(input [3:0] a, output [3:0] y);\n"
                 b"  assign y = `OP(a);\nendmodule\n")
        result, rtl, sem = run_case(work, "macro", macro)
        assert result.returncode == 0, result.stderr
        assert rtl.read_bytes() == macro
        assert "macro operator spelling: 1:20; expansion: 3:14" in result.stdout, result.stdout
        assert "macro operators: 1" in result.stdout, result.stdout
        assert "operator byte-range:" not in result.stdout, "macro operator exposed as a directly editable token"
        macro_ast = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        macro_add = next(n for n in macro_ast if n.get("kind") == "BinaryOp" and n.get("op") == "Add")
        print("PASS: macro roundtrip, elaborated Add, operator spelling and expansion locations")
        print("INFO: serialized macro Add source location:",
              macro_add.get("source_line_start"), macro_add.get("source_column_start"),
              "to", macro_add.get("source_line_end"), macro_add.get("source_column_end"))

        macro_argument = (b"`define PASS(x) (x)\nmodule m(input [3:0] a,b, output [3:0] y);\n"
                          b"  assign y = `PASS(a + b);\nendmodule\n")
        result, _, _ = run_case(work, "macro_argument", macro_argument)
        assert result.returncode == 0, result.stderr
        assert "operator byte-range:" not in result.stdout and "macro operators: 1" in result.stdout
        print("PASS: operator inside macro argument is conservatively not exposed as direct edit")

        header = work / "ops.vh"
        header.write_bytes(b"`define PLUS(x) ((x) + 1)\n`define INNER(x) `PLUS(x)\n")
        include = (b'`include "ops.vh"\nmodule m(input [3:0] a, output [3:0] y);\n'
                   b'  assign y = `INNER(a);\nendmodule\n')
        result, rtl, sem = run_case(work, "include", include)
        assert result.returncode == 0, result.stderr
        assert rtl.read_bytes() == include
        assert f"macro spelling file: {header}" in result.stdout, result.stdout
        assert f"expansion file: {work / 'include.sv'}" in result.stdout, result.stdout
        assert "macro operators: 1" in result.stdout
        print("PASS: included nested macro reports definition and top-level expansion files")

        logical_header = work / "frozen.vh"
        snapshot = work / "snapshot.txt"
        snapshot.write_bytes(b"`define OP(x) ((x) + 1)\n")
        frozen_source = (b'`include "frozen.vh"\nmodule m(input [3:0] a, output [3:0] y);\n'
                         b'  assign y = `OP(a);\nendmodule\n')
        result, _, sem = run_case(work, "frozen_absent", frozen_source,
                                  ["--header", logical_header, snapshot, "--audit-headers"])
        assert result.returncode == 0, result.stderr
        semantic = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        assert any(n.get("kind") == "BinaryOp" and n.get("op") == "Add" for n in semantic)
        print("PASS: registered in-memory include works when its disk path is absent")

        logical_header.write_bytes(b"`define OP(x) ((x) - 1)\n")
        result, _, sem = run_case(work, "frozen_conflict", frozen_source,
                                  ["--header", logical_header, snapshot, "--audit-headers"])
        assert result.returncode == 0, result.stderr
        semantic = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        ops = [n.get("op") for n in semantic if n.get("kind") == "BinaryOp"]
        assert "Add" in ops and "Subtract" not in ops, ops
        print("PASS: in-memory include takes precedence over conflicting disk content")

        result, _, sem = run_case(work, "unregistered", frozen_source)
        assert result.returncode == 0, result.stderr
        semantic = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        ops = [n.get("op") for n in semantic if n.get("kind") == "BinaryOp"]
        assert "Subtract" in ops, ops
        print("PASS: unregistered header falls back to disk; strict snapshot mode is not implemented")

        result, rtl, sem = run_case(work, "unregistered_audited", frozen_source, ["--audit-headers"])
        assert result.returncode == 8 and not rtl.exists() and not sem.exists(), (result.returncode, result.stderr)
        print("PASS: post-parse audit rejects unregistered disk include before producing output")

        outer_path, inner_path = work / "outer.vh", work / "inner.vh"
        outer_snapshot, inner_snapshot = work / "outer.snapshot", work / "inner.snapshot"
        outer_snapshot.write_bytes(b'`include "inner.vh"\n')
        inner_snapshot.write_bytes(b"`define OP(x) ((x) + 1)\n")
        inner_path.write_bytes(b"`define OP(x) ((x) - 1)\n")
        nested_source = frozen_source.replace(b'"frozen.vh"', b'"outer.vh"')
        result, rtl, sem = run_case(work, "nested_unregistered", nested_source,
                                    ["--header", outer_path, outer_snapshot, "--audit-headers"])
        assert result.returncode == 8 and not rtl.exists() and not sem.exists(), (result.returncode, result.stderr)
        result, _, sem = run_case(work, "nested_registered", nested_source,
                                  ["--header", outer_path, outer_snapshot,
                                   "--header", inner_path, inner_snapshot, "--audit-headers"])
        assert result.returncode == 0, result.stderr
        semantic = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        ops = [n.get("op") for n in semantic if n.get("kind") == "BinaryOp"]
        assert "Add" in ops and "Subtract" not in ops, ops
        print("PASS: audit detects an unregistered nested include; two snapshots override disk")

        guard_path, guard_snapshot = work / "guarded.vh", work / "guarded.snapshot"
        guard_snapshot.write_bytes(b"`ifndef ONCE_TEST\n`define ONCE_TEST\n"
                                   b"`define OP(x) ((x) + 1)\n`endif\n")
        guard_source = (b'`include "guarded.vh"\n`include "guarded.vh"\n'
                        b'module m(input [3:0] a, output [3:0] y); assign y = `OP(a); endmodule\n')
        result, _, _ = run_case(work, "guarded", guard_source,
                                ["--header", guard_path, guard_snapshot, "--audit-headers"])
        assert result.returncode == 0 and "include events: 2; skipped: 1" in result.stdout, result.stderr + result.stdout
        print("PASS: preprocessor callback observes the skipped guarded include")

        inactive = (b'`ifdef OPTIONAL_FEATURE\n`include "absent_inactive.vh"\n`endif\n'
                    b'module m(input a, output y); assign y = a; endmodule\n')
        result, _, _ = run_case(work, "inactive", inactive, ["--audit-headers"])
        assert result.returncode == 0 and "include events: 0; skipped: 0" in result.stdout, result.stderr + result.stdout
        result, rtl, sem = run_case(work, "active_missing", b'`define OPTIONAL_FEATURE\n' + inactive,
                                    ["--audit-headers"])
        assert result.returncode == 4 and not rtl.exists() and not sem.exists()
        print("PASS: inactive conditional include is ignored; enabling it rejects a missing header")

        (work / "subdir").mkdir()
        alias_source = frozen_source.replace(b'"frozen.vh"', b'"subdir/../frozen.vh"')
        result, _, sem = run_case(work, "lexical_alias", alias_source,
                                  ["--header", logical_header, snapshot, "--audit-headers"])
        assert result.returncode == 0, result.stderr
        alias_ops = [n.get("op") for n in nodes(json.loads(sem.read_text(encoding="utf-8")))
                     if n.get("kind") == "BinaryOp"]
        assert "Add" in alias_ops and "Subtract" not in alias_ops, alias_ops
        print("PASS: parent-directory include alias resolves to registered content in this fixture")

        absolute_source = frozen_source.replace(b'frozen.vh', logical_header.as_posix().encode("utf-8"))
        result, _, sem = run_case(work, "absolute_include", absolute_source,
                                  ["--header", logical_header, snapshot, "--audit-headers"])
        assert result.returncode == 0, result.stderr
        ops = [n.get("op") for n in nodes(json.loads(sem.read_text(encoding="utf-8")))
               if n.get("kind") == "BinaryOp"]
        assert "Add" in ops and "Subtract" not in ops
        print("PASS: registered absolute include uses snapshot in this fixture")

        if os.name == "nt":
            case_source = frozen_source.replace(b'frozen.vh', b'FROZEN.VH')
            result, rtl, sem = run_case(work, "case_alias", case_source,
                                        ["--header", logical_header, snapshot, "--audit-headers"])
            assert result.returncode == 8 and not rtl.exists() and not sem.exists(), (result.returncode, result.stderr)
            print("PASS: Windows case alias falls back to disk and is conservatively rejected")

        result, rtl, sem = run_case(work, "duplicate_header", frozen_source,
                                    ["--header", logical_header, snapshot,
                                     "--header", logical_header, snapshot])
        assert result.returncode == 7 and not rtl.exists() and not sem.exists()
        print("PASS: duplicate in-memory header registration is refused")

        child = work / "child.sv"
        child.write_bytes(b"module child #(parameter W=4)(input [W-1:0] a, output [W-1:0] y);\n"
                          b"  assign y = a ^ {W{1'b1}};\nendmodule\n")
        top = (b"module top(input [3:0] a4, input [7:0] a8, output [3:0] y4, output [7:0] y8);\n"
               b"  child #(.W(4)) u4(.a(a4), .y(y4));\n"
               b"  child #(.W(8)) u8(.a(a8), .y(y8));\nendmodule\n")
        result, rtl, sem = run_case(work, "top", top, [child])
        assert result.returncode == 0, result.stderr
        assert rtl.read_bytes() == top
        instance_nodes = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        instances = {n["name"]: n for n in instance_nodes if n.get("kind") == "Instance" and n.get("name") in ("u4", "u8")}
        assert set(instances) == {"u4", "u8"}
        for instance, expected in (("u4", "[3:0]"), ("u8", "[7:0]")):
            local_ports = [n for n in nodes(instances[instance]["body"]) if n.get("kind") == "Port" and n.get("name") == "a"]
            assert local_ports and all(n["type"]["range"] == expected for n in local_ports)
            assert all(Path(n["source_file"]) == child for n in local_ports)
        print("PASS: two files, hierarchy and per-instance parameterized port widths")
        origins = re.findall(r"operator byte-range: (\d+)\.\.(\d+); source file: ([^\r\n]+)", result.stdout)
        child_origins = [(int(start), int(end)) for start, end, path in origins if Path(path) == child]
        assert child_origins and all(child.read_bytes()[start:end] == b"^" for start, end in child_origins), origins
        print("PASS: multi-file operator offset refers to child bytes, not primary source bytes")

        macro_defs = work / "other_unit.sv"
        macro_defs.write_bytes(b"`define SHARED_WIDTH 4\nmodule helper; endmodule\n")
        macro_user = b"module top(input [`SHARED_WIDTH-1:0] a); endmodule\n"
        result, rtl, sem = run_case(work, "separate_units", macro_user, [macro_defs])
        assert result.returncode == 4 and not rtl.exists() and not sem.exists()
        print("PASS: independently parsed compilation units do not silently share macros")

        unit_user = work / "unit_user.sv"
        unit_user.write_bytes(macro_user)
        result, rtl, sem = run_case(work, "single_unit", macro_defs.read_bytes(),
                                    ["--single-unit", unit_user])
        assert result.returncode == 0, result.stderr
        unit_nodes = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        unit_ports = [n for n in unit_nodes if n.get("kind") == "Port" and n.get("name") == "a"]
        assert unit_ports and unit_ports[0]["type"]["range"] == "[3:0]"
        print("PASS: explicit ordered single compilation unit shares preprocessor macro")
        print("INFO: multi-buffer printFile equals first source:", rtl.read_bytes() == macro_defs.read_bytes())
        result, rtl, sem = run_case(work, "single_unit_reversed", macro_user,
                                    ["--single-unit", macro_defs])
        assert result.returncode == 4 and not rtl.exists() and not sem.exists()
        print("PASS: macro definition after use is rejected in the ordered single unit")

        seq = (b"module m(input logic clk,rst, input logic [3:0] d, output logic [3:0] q);\n"
               b"  always_ff @(posedge clk) if (rst) q <= 0; else q <= d;\nendmodule\n")
        result, rtl, sem = run_case(work, "sequential", seq)
        assert result.returncode == 0, result.stderr
        assert rtl.read_bytes() == seq
        seq_nodes = list(nodes(json.loads(sem.read_text(encoding="utf-8"))))
        assert any(n.get("kind") == "ProceduralBlock" and n.get("procedureKind") == "AlwaysFF" for n in seq_nodes)
        assert any(n.get("kind") == "SignalEvent" and n.get("edge") == "PosEdge" for n in seq_nodes)
        assert any(n.get("kind") == "Conditional" and "ifTrue" in n and "ifFalse" in n for n in seq_nodes)
        assignments = [n for n in seq_nodes if n.get("kind") == "Assignment"]
        assert len(assignments) == 2 and all(n.get("isNonBlocking") is True for n in assignments)
        print("PASS: always_ff, posedge, if/else and nonblocking assignment structure")

        missing_include = b'`include "definitely_missing_seir_probe.vh"\nmodule m; endmodule\n'
        result, rtl, sem = run_case(work, "missing_include", missing_include)
        assert result.returncode == 4 and not rtl.exists() and not sem.exists()
        result, rtl, sem = run_case(work, "missing_child", b"module top; missing_child u(); endmodule\n")
        assert result.returncode == 4 and not rtl.exists() and not sem.exists()
        print("PASS: missing include and unresolved module refuse to publish output")

        result, rtl, sem = run_case(work, "invalid", b"module m(input a, output y); assign y = ; endmodule\n")
        assert result.returncode == 4 and not rtl.exists() and not sem.exists()
        print("PASS: invalid RTL produces error and no published probe outputs")
    print("PASSED: local slang Phase 0 probe (not a production frontend)")


if __name__ == "__main__":
    main()
