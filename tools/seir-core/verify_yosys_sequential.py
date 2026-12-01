#!/usr/bin/env python3
"""Independent structural check of the sequential subset against Yosys cells."""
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
FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def synth(name: str, work: Path):
    source = HERE / "tests" / name
    request = {"sources": [{"filename": str(source),
                            "contents": source.read_text(encoding="utf-8")}],
               "top": "m", "optimize": False}
    request_path = work / (name + ".req.json")
    result_path = work / (name + ".out.json")
    request_path.write_text(json.dumps(request), encoding="utf-8")
    result = subprocess.run([str(ENGINE), "--project-json", str(request_path),
                             str(result_path)], capture_output=True, text=True,
                            encoding="utf-8")
    if result.returncode:
        raise RuntimeError((result.stderr or result.stdout)[-500:])
    return json.loads(json.loads(result_path.read_text(encoding="utf-8"))["netlist"])["modules"]["m"]


def cells(module, kind):
    return [cell for cell in module.get("cells", {}).values() if cell.get("type") == kind]


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="seir-seq-yosys-") as tmp:
        work = Path(tmp)
        sync = synth("seq_sync.v", work)
        dffs = cells(sync, "$dff")
        check(len(dffs) == 1 and len(dffs[0]["connections"]["Q"]) == 4,
              "sync reset: one 4-bit DFF", str([c.get("parameters") for c in dffs]))
        check(bool(cells(sync, "$mux")), "sync reset: reset mux present")

        multi = synth("seq_multi.v", work)
        check(len(cells(multi, "$dff")) == 2, "multi: two DFFs",
              str(len(cells(multi, "$dff"))))
        check(len(cells(multi, "$mux")) == 2, "multi: two reset muxes",
              str(len(cells(multi, "$mux"))))

        case = synth("seq_case.v", work)
        check(len(cells(case, "$dff")) == 1, "case: one DFF")
        pmux = cells(case, "$pmux")
        check(len(pmux) == 1 and
              int(pmux[0]["parameters"]["S_WIDTH"], 2) == 2,
              "case: two-select pmux", str(pmux[0].get("parameters") if pmux else None))

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 5 Yosys structure (DFF/mux/pmux counts)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
