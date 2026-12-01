#!/usr/bin/env python3
"""Phase 0 experiment, not an SEIR implementation or a source writer.

Uses disposable files, slang token positions and an independent Yosys miter.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from verify_slang_probe import EXE, run_case

ROOT = Path(__file__).resolve().parents[4]
YOSYS = Path(os.environ.get("SIGFLOW_YOSYS", ROOT / "external" / "fpga-tools" /
                            "runtime" / "yosys" / "bin" /
                            ("yosys.exe" if os.name == "nt" else "yosys")))


def q(path):
    text = path.as_posix()
    if any(ch in text for ch in ('"', '\n', '\r')):
        raise ValueError("temporary path cannot be safely represented in Yosys script")
    return '"' + text + '"'


def yosys(work, tag, script):
    path = work / (tag + ".ys")
    path.write_text(script, encoding="utf-8", newline="\n")
    result = subprocess.run([str(YOSYS), "-T", "-s", str(path)], capture_output=True,
                            text=True, encoding="utf-8", errors="replace", timeout=45)
    if result.returncode != 0:
        raise RuntimeError(f"Yosys {tag} failed: {(result.stderr + result.stdout)[-1500:]}")
    return result.stdout


def prove(work, tag, candidate, reference):
    script = (f"read_verilog {q(candidate)}\nrename m candidate\n"
              f"read_verilog {q(reference)}\nrename m reference\n"
              "proc\nopt\nmiter -equiv -flatten -make_outputs candidate reference miter\n"
              "hierarchy -top miter\nsat -timeout 20 -prove trigger 0 -show-ports miter\n")
    log = yosys(work, tag, script)
    success = "no model found: SUCCESS" in log
    counterexample = "model found: FAIL" in log
    if success == counterexample:
        raise RuntimeError(f"Yosys {tag} returned an unknown proof result: {log[-1000:]}")
    return "proved" if success else "counterexample"


def main():
    if not EXE.is_file() or not YOSYS.is_file():
        raise SystemExit(f"missing local slang probe or Yosys: {EXE} / {YOSYS}")
    print("Yosys executable sha256:", hashlib.sha256(YOSYS.read_bytes()).hexdigest())
    source = ("module m(input [3:0] a,b, output [3:0] y,z);\r\n"
              "  // 中文 + is not the operator to edit\r\n"
              "  assign y = a + b;\r\n  assign z = a + b;\r\nendmodule\r\n").encode("utf-8")
    expected = (b"module m(input [3:0] a,b, output [3:0] y,z);\n"
                b"  assign y = a - b;\n  assign z = a + b;\nendmodule\n")
    with tempfile.TemporaryDirectory(prefix="seir-roundtrip-") as tmp:
        work = Path(tmp)
        result, _, _ = run_case(work, "base", source)
        if result.returncode:
            raise RuntimeError(result.stderr)
        spans = [(int(a), int(b)) for a, b in re.findall(
            r"operator byte-range: (\d+)\.\.(\d+);", result.stdout)]
        ystart, yend = source.index(b"assign y"), source.index(b";", source.index(b"assign y"))
        selected = [(a, b) for a, b in spans if ystart <= a < b <= yend]
        assert len(selected) == 1 and source[slice(*selected[0])] == b"+", selected
        start, end = selected[0]
        candidate_bytes = source[:start] + b"-" + source[end:]
        assert candidate_bytes[:start] == source[:start] and candidate_bytes[end:] == source[end:]
        candidate, reference = work / "candidate.v", work / "reference.v"
        candidate.write_bytes(candidate_bytes)
        reference.write_bytes(expected)
        result, rtl, _ = run_case(work, "reparse", candidate_bytes)
        assert result.returncode == 0 and rtl.read_bytes() == candidate_bytes, result.stderr
        print("PASS: y-only token patch preserves all other source bytes and reparses")

        net = work / "baseline.json"
        yosys(work, "baseline", f"read_verilog {q(work / 'base.sv')}\nhierarchy -top m\nproc\nopt\nwrite_json {q(net)}\n")
        data = json.loads(net.read_text(encoding="utf-8"))
        adds = [c for c in data["modules"]["m"]["cells"].values() if c["type"] == "$add"]
        assert len(adds) == 1, f"expected shared add in this fixture; got {len(adds)}"
        print("PASS: baseline synthesis merges y and z additions")

        assert prove(work, "candidate", candidate, reference) == "proved"
        print("PASS: independent combinational miter proves target y and preserved z")
        frame_bad = work / "frame_bad.v"
        frame_bad.write_bytes(candidate_bytes.replace(b"assign z = a + b", b"assign z = a - b"))
        assert prove(work, "bad_frame", frame_bad, reference) == "counterexample"
        print("PASS: miter finds counterexample when z frame is accidentally changed")
        target_bad = work / "target_bad.v"
        target_bad.write_bytes(candidate_bytes.replace(b"assign y = a - b", b"assign y = a & b"))
        assert prove(work, "bad_target", target_bad, reference) == "counterexample"
        print("PASS: miter finds counterexample when y uses wrong operator")
        assert (work / "base.sv").read_bytes() == source
    print("PASSED: isolated source-position and 2-state combinational proof probe")


if __name__ == "__main__":
    main()
