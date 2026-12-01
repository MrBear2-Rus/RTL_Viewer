#!/usr/bin/env python3
"""Independent width differential against Yosys for nested combinational expressions.

For each case: synthesize with optimize=false, read all $add/$sub/$and/$or/$xor/
$not Y_WIDTH values, and compare the sorted multiset with the seir-core typed
tree's operator result widths.  This is a width test, not a full equivalence
proof.
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = next((p for p in HERE.parents if (p / "build-local").is_dir()), HERE.parents[2])
ENGINE = Path(os.environ.get("RTL_ENGINE")
              or (ROOT / "build-local" / "rtl-engine"
                  / ("rtl-engine.exe" if os.name == "nt" else "rtl-engine")))
sys.path.insert(0, str(HERE))
import seir_core  # noqa: E402

FAILS: list[str] = []
OPS = ("$add", "$sub", "$and", "$or", "$xor", "$not")


def width_tree(expr):
    widths = []
    if expr.kind in ("binary", "not"):
        widths.append(expr.type.width)
    for child in expr.operands:
        widths.extend(width_tree(child))
    return widths


def synth_widths(source: Path, work: Path):
    request = {"sources": [{"filename": str(source),
                            "contents": source.read_text(encoding="utf-8")}],
               "top": "m", "optimize": False}
    request_path = work / "request.json"
    result_path = work / "result.json"
    request_path.write_text(json.dumps(request), encoding="utf-8")
    result = subprocess.run([str(ENGINE), "--project-json", str(request_path),
                             str(result_path)], capture_output=True, text=True,
                            encoding="utf-8")
    if result.returncode:
        raise RuntimeError((result.stderr or result.stdout)[-500:])
    payload = json.loads(result_path.read_text(encoding="utf-8"))
    netlist = json.loads(payload["netlist"])
    widths = []
    for cell in netlist["modules"]["m"].get("cells", {}).values():
        if cell.get("type") not in OPS:
            continue
        param = cell.get("parameters", {}).get("Y_WIDTH", "0")
        widths.append(int(param, 2))
    return sorted(widths)


def main() -> int:
    cases = []
    for wa, wb, wc, wy in [(8, 8, 4, 4), (4, 4, 8, 8), (4, 8, 4, 8),
                           (2, 7, 5, 3), (8, 4, 8, 4), (1, 6, 3, 6)]:
        cases.append((f"(a+b)+c", wa, wb, wc, 1, wy, f"(a+b)+c"))
    for wa, wb, wc, wd, wy in [(4, 4, 8, 8, 8), (2, 9, 5, 3, 6),
                               (7, 3, 2, 8, 4), (1, 1, 8, 8, 2)]:
        cases.append((f"(a+b)+(c+d)", wa, wb, wc, wd, wy,
                      "(a+b)+(c+d)"))
    for wa, wb, wc, wy in [(5, 8, 6, 6), (3, 4, 7, 3), (8, 2, 4, 5)]:
        cases.append((f"~((a+b)&c)", wa, wb, wc, 1, wy, "~((a+b)&c)"))
    for wa, wb, wc, wd, wy in [(4, 4, 8, 8, 8), (2, 7, 3, 6, 4)]:
        cases.append((f"((a&b)|(c^d))", wa, wb, wc, wd, wy,
                      "((a&b)|(c^d))"))

    with tempfile.TemporaryDirectory(prefix="seir-width-") as tmp:
        work = Path(tmp)
        for index, (label, wa, wb, wc, wd, wy, expr) in enumerate(cases):
            # The 3-operand cases use d=None captured as wd; normalize.
            if "d" not in expr:
                wd = 1
                decl = (f"module m(input [{wa-1}:0] a, input [{wb-1}:0] b, "
                        f"input [{wc-1}:0] c, output [{wy-1}:0] y);\n")
            else:
                decl = (f"module m(input [{wa-1}:0] a, input [{wb-1}:0] b, "
                        f"input [{wc-1}:0] c, input [{wd-1}:0] d, "
                        f"output [{wy-1}:0] y);\n")
            source_text = decl + f"  assign y = {expr};\nendmodule\n"
            source = work / f"case{index}.v"
            source.write_text(source_text, encoding="utf-8", newline="\n")
            ir = seir_core.elaborate(seir_core.freeze(source, {"top": "m"}), "m")
            expected = sorted(width_tree(ir.module.assigns[0].expr))
            actual = synth_widths(source, work)
            if expected != actual:
                FAILS.append(f"{label} {wa}/{wb}/{wc}/{wd}->{wy}: "
                             f"seir={expected} yosys={actual}")
            else:
                print(f"ok   {label} {wa}/{wb}/{wc}/{wd}->{wy}: {expected}")
    if FAILS:
        print("FAILED:")
        for item in FAILS:
            print(" ", item)
        return 1
    print(f"PASSED: width differential ({len(cases)} nested cases vs Yosys Y_WIDTH)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
