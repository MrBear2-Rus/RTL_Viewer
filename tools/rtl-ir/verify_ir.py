#!/usr/bin/env python3
"""Bit-import probe regression (NOT SEIR): repeat/alias/blackbox/dual-output/params."""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ir  # noqa: E402

ROOT = next((p for p in HERE.parents if (p / "build-local").is_dir()
             or (p / "external" / "fpga-tools").is_dir()), HERE.parents[2])
ENGINE = Path(os.environ.get("RTL_ENGINE")
              or (ROOT / "build-local" / "rtl-engine"
                  / ("rtl-engine.exe" if os.name == "nt" else "rtl-engine")))
TESTS = HERE / "tests"
FAILS: list[str] = []


def check(condition: bool, label: str, detail: str = "") -> None:
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, ("< " + detail[:300]) if detail else "")


def synthesize(name: str, top: str, work: Path) -> Path:
    source = TESTS / name
    netlist = work / (Path(name).stem + ".json")
    result = subprocess.run([str(ENGINE), str(source), top, str(netlist)],
                            capture_output=True, text=True, encoding="utf-8")
    if result.returncode:
        raise RuntimeError(f"engine failed for {name}: {(result.stderr or result.stdout)[-500:]}")
    return netlist


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="sigflow-ir-") as tmp:
        work = Path(tmp)
        net = synthesize("repeat.v", "m", work)
        design = ir.import_netlist(net.read_bytes(), "m")
        port = design.modules["m"].ports["y"]
        check(port.width == 8 and len(port.packed_bits) == 8,
              "repeat: packed port keeps 8 positions", str(port))
        conn = design.modules["m"].connections["2"]
        check([s.packed_position for s in conn.sinks] == [0, 4],
              "repeat: same bit appears at two packed positions",
              str([(s.packed_position, s.hdl_index) for s in conn.sinks]))
        check([s.hdl_index for s in conn.sinks] == [7, 3],
              "repeat: HDL indices preserve declared order",
              str([s.hdl_index for s in conn.sinks]))
        check(design.stats["modules"] == 1 and design.schema == "sigflow.bit-import/1",
              "IR schema/module count")

        net = synthesize("alias.v", "m", work)
        design = ir.import_netlist(net.read_bytes(), "m")
        conn = design.modules["m"].connections["2"]
        check(len(conn.drivers) == 1 and conn.drivers[0].object_id == "port:a",
              "alias: one driver", str(conn.drivers))
        check({s.object_id for s in conn.sinks} == {"port:y", "port:z"},
              "alias: two sinks on the same bit", str(conn.sinks))

        net = synthesize("dual.v", "top", work)
        design = ir.import_netlist(net.read_bytes(), "top")
        top = design.modules["top"]
        y0 = top.connections["3"]
        y1 = top.connections["4"]
        check(y0.drivers[0].object_id == "cell:u:y0" and y1.drivers[0].object_id == "cell:u:y1",
              "dual output: two pins keep distinct drivers", f"{y0.drivers} {y1.drivers}")
        check({s.object_id for s in y0.sinks} == {"port:y0"} and
              {s.object_id for s in y1.sinks} == {"port:y1"},
              "dual output: ports do not mix")

        net = synthesize("blackbox.v", "top", work)
        design = ir.import_netlist(net.read_bytes(), "top")
        check(design.modules["bb"].blackbox is True,
              "blackbox: attribute preserved", str(design.modules["bb"].blackbox))
        check(design.modules["top"].connections["3"].drivers[0].object_id == "cell:u:y",
              "blackbox: top cell drives the output")

        net = synthesize("const.v", "m", work)
        design = ir.import_netlist(net.read_bytes(), "m")
        conn = design.modules["m"].connections["0"]
        check(conn.resolution == "constant" and conn.constants[0]["value"] == "0",
              "constant: explicit constant driver", str(conn))

        design = ir.import_netlist((TESTS / "undriven.json").read_bytes(), "m")
        conn = design.modules["m"].connections["2"]
        check(conn.resolution == "undriven",
              "undriven: output without driver is explicit", str(conn))

        multi = json.loads((TESTS / "multi_driver.json").read_text(encoding="utf-8"))
        design = ir.import_netlist(json.dumps(multi).encode(), "m")
        conn = design.modules["m"].connections["4"]
        check(conn.resolution == "multi_driver" and len(conn.drivers) == 2,
              "multi-driver: both drivers retained", str(conn))

        net = synthesize("param.v", "top", work)
        design = ir.import_netlist(net.read_bytes(), "top")
        specialized = [m for m in design.modules.values() if m.parameterized]
        check(len(specialized) == 2 and all(m.base_module == "m" for m in specialized),
              "parameterized: two specializations keep base name",
              str([(m.name, m.base_module, m.parameters) for m in specialized]))
        check(design.stats["parameterized"] == 2,
              "parameterized: stats counted", str(design.stats))

        check(not design.relations and not design.view_contracts,
              "relation/view contracts are empty until IR3/IR4")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: bit-import probe: repeat, alias, dual output, blackbox, constant, undriven, multi-driver, params")
    return 0


if __name__ == "__main__":
    sys.exit(main())
