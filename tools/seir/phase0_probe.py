#!/usr/bin/env python3
"""Phase 0 frontend/mapping probes; all source fixtures live in a temp directory."""
import json
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[4]
ENGINE = Path(os.environ.get("RTL_ENGINE", ROOT / "build-local" / "rtl-engine" /
                             ("rtl-engine.exe" if os.name == "nt" else "rtl-engine")))


def invoke(args):
    result = subprocess.run([str(x) for x in args], capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=60)
    if result.returncode:
        raise RuntimeError(f"engine failed ({result.returncode}): {result.stderr[-1500:]}")


def ast(engine, path, out):
    invoke([engine, "--astmap", path, "m", out])
    value = json.loads(out.read_text(encoding="utf-8"))
    assert value.get("schema") == "sigflow.astmap/1" and not value.get("truncated")
    return value


def main():
    if not ENGINE.is_file():
        raise SystemExit(f"missing engine: {ENGINE}")
    print("INFO: engine sha256:", hashlib.sha256(ENGINE.read_bytes()).hexdigest())
    dll = ENGINE.parent / "libsigflow_rtl_engine.dll"
    if dll.is_file():
        print("INFO: engine DLL sha256:", hashlib.sha256(dll.read_bytes()).hexdigest())
    with tempfile.TemporaryDirectory(prefix="seir-phase0-") as tmp:
        tmp = Path(tmp)
        source = tmp / "design.v"
        original = ("module m(input [3:0] a, b, output [3:0] y);\n"
                    "  // retain this comment\n  assign y = a + b;\nendmodule\n")
        source.write_text(original, encoding="utf-8", newline="\n")
        first = ast(ENGINE, source, tmp / "first.json")
        add1 = next(n for n in first["nodes"] if n["kind"] == "AST_ADD")
        assignment = next(n for n in first["nodes"] if n["kind"] == "AST_ASSIGN")
        assert add1["text"] == "a + b" and add1["statement"] == assignment["id"]
        assert original.encode()[add1["start"]:add1["end"]] == b"a + b"
        print("PASS: addition expression and owning assignment have matching byte spans")

        # Same file, same expression, one new unrelated declaration: traversal IDs
        # are not persistent identity and cannot be reused across IR revisions.
        source.write_text(original.replace("  // retain", "  wire unused;\n  // retain"),
                          encoding="utf-8", newline="\n")
        second = ast(ENGINE, source, tmp / "second.json")
        add2 = next(n for n in second["nodes"] if n["kind"] == "AST_ADD")
        assert add1["site_id"] != add2["site_id"], "expected traversal IDs to change"
        print(f"PASS: unrelated declaration changes AST site ID ({add1['site_id']} -> {add2['site_id']})")

        source.write_text("module m(input [3:0] a,b, output [3:0] y,z);\n"
                          "  assign y = a + b;\n  assign z = a + b;\nendmodule\n",
                          encoding="utf-8", newline="\n")
        shared_ast = ast(ENGINE, source, tmp / "shared.ast.json")
        invoke([ENGINE, source, "m", tmp / "shared.net.json"])
        net = json.loads((tmp / "shared.net.json").read_text(encoding="utf-8"))
        adds = [v for v in net["modules"]["m"]["cells"].values() if v["type"] == "$add"]
        source_adds = [n for n in shared_ast["nodes"] if n["kind"] == "AST_ADD"]
        assert len(source_adds) == 2 and len(adds) == 1
        print("PASS: two AST additions become one optimized $add (many-to-one)")
        print("INFO: optimized cell source attribute:", adds[0].get("attributes", {}).get("src", "<none>"))
        wires = [n for n in first["nodes"] if n["kind"] == "AST_WIRE"]
        print("INFO: AST_WIRE exported keys:", ", ".join(sorted(set().union(*(n.keys() for n in wires)))))
        print("INFO: AST export alone is not a lossless CST or a cross-version identity contract")

        source.write_text(
            "module m(input signed [7:0] a, input [0:3] b, output [3:0] y);\n"
            "  // 注释 + is not an operator\n  assign y = a + b + 3;\nendmodule\n",
            encoding="utf-8", newline="\n")
        typed = ast(ENGINE, source, tmp / "typed.ast.json")
        decls = {n["name"]: n for n in typed["nodes"] if n["kind"] == "AST_WIRE"}
        assert decls["a"]["width"] == 8 and decls["a"]["signed"] is True
        assert decls["b"]["range"] == [0, 3] and decls["b"]["width"] == 4
        assert decls["y"]["width"] == 4
        typed_adds = [n for n in typed["nodes"] if n["kind"] == "AST_ADD"]
        assert len(typed_adds) == 2
        data = source.read_bytes()
        assert all(data[n["start"]:n["end"]].decode("utf-8") == n["text"] for n in typed_adds)
        print("PASS: signed declaration, ascending range and UTF-8 expression byte offsets")
        print("INFO: expression width field present:", ["width" in n for n in typed_adds])
        print("INFO: wire direction field present:",
              any(any(k in n for k in ("direction", "is_input", "is_output")) for n in decls.values()))

        source.write_text(
            "`define OP(x) ((x) + 1)\n"
            "module m(input [3:0] a, output [3:0] y);\n"
            "  assign y = `OP(a);\nendmodule\n", encoding="utf-8", newline="\n")
        macro = ast(ENGINE, source, tmp / "macro.ast.json")
        macro_add = next(n for n in macro["nodes"] if n["kind"] == "AST_ADD")
        print("INFO: macro-expanded AST_ADD source text:", repr(macro_add.get("text")),
              "span_status:", macro_add.get("span_status"))
        print("INFO: macro source attribution requires separate spelling/expansion tracking")
    print("PASSED: isolated SEIR Phase 0 probes")


if __name__ == "__main__":
    main()
