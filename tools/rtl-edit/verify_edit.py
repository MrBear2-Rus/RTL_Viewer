
#!/usr/bin/env python3
"""P4 研究门回归：
  1) shared.v：源码补丁保持 frame、匹配图级意图；图级改网表破坏 frame（门禁被复现）。
  2) multi.v：同一 cell 有多个源候选时必须拒绝（要求 --site 消歧）。
"""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

def _repo_root(start):
    """Walk up to the repository root (build-local or external/fpga-tools)."""
    for candidate in [start, *start.parents]:
        if (candidate / "build-local").is_dir() or (candidate / "external" / "fpga-tools").is_dir():
            return candidate
    return start


ROOT = _repo_root(Path(__file__).resolve().parent)
HERE = Path(__file__).resolve().parent
YOSYS = Path(os.environ.get("SIGFLOW_YOSYS")
             or (ROOT / "external" / "fpga-tools" / "runtime" / "yosys" / "bin"
                 / ("yosys.exe" if sys.platform == "win32" else "yosys")))
RTL_SYNC = Path(os.environ.get("RTL_SYNC")
                or (ROOT / "build-local" / "rtl-sync"
                    / ("rtl-sync.exe" if sys.platform == "win32" else "rtl-sync")))
HARNESS = HERE / "edit_harness.py"

FAILS = []


def check(cond, what, detail=""):
    print(("ok   " if cond else "FAIL ") + what + ("" if cond or not detail else f"  <{detail}>"))
    if not cond:
        FAILS.append(what)


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace")


def synth_rtl(source, out_json):
    script = out_json.with_suffix(".ys")
    script.write_text(
        f'read_verilog "{source}"\nhierarchy -auto-top\nproc\nopt\n'
        f'write_json "{out_json.as_posix()}"\n', encoding="utf-8")
    r = run([YOSYS, "-q", "-s", script])
    return r.returncode == 0, (r.stderr or r.stdout)[-300:]


def main():
    if not RTL_SYNC.exists() or not HARNESS.exists():
        print("missing rtl-sync or harness")
        return 2
    work = Path(tempfile.mkdtemp(prefix="rtl-edit-"))
    print(f"workdir: {work}")

    shared = HERE / "tests" / "shared.v"
    shared_json = work / "shared.json"
    ok, log = synth_rtl(shared, shared_json)
    check(ok, "synth shared.v", log)
    if not ok:
        return 1
    design = json.loads(shared_json.read_text(encoding="utf-8"))
    cells = [n for m in design["modules"].values() for n, c in m.get("cells", {}).items()
             if c.get("type") == "$add"]
    check(len(cells) == 1, "shared.v: opt merged the two adds into one cell", str(cells))
    if not cells:
        return 1
    cell = cells[0]

    out = work / "shared_run"
    r = run([sys.executable, "-X", "utf8", HARNESS, "--source", shared,
             "--netlist", shared_json, "--cell", cell, "--from", "+", "--to", "-",
             "--new-type", "$sub", "--target", "z", "--frame", "y",
             "--workdir", out])
    text = (r.stdout or "") + (r.stderr or "")
    check(r.returncode == 0, "shared: harness accepts the source-lifted patch", text[-400:])
    result = json.loads((out / "result.json").read_text(encoding="utf-8")) if (out / "result.json").exists() else {}
    checks = result.get("checks", {})
    check(checks.get("source patch keeps frame") is True, "shared: frame preserved", str(checks))
    check(checks.get("source patch matches the intended graph edit (target)") is True,
          "shared: target matches graph intent", str(checks))
    check(checks.get("naive graph edit breaks frame (expected)") is True,
          "shared: graph-only edit is rejected by the frame gate", str(checks))

    # 歧义门：multi.v 的某个 cell 有多个源候选
    multi = HERE.parent / "rtl-sync" / "tests" / "fixtures" / "multi.v"
    multi_json = work / "multi.json"
    ok, log = synth_rtl(multi, multi_json)
    check(ok, "synth multi.v", log)
    if not ok:
        return 1
    map_json = work / "multi.map.json"
    r = run([RTL_SYNC, "index", multi_json, "--source", multi, "--out", map_json, "--strict"])
    check(r.returncode == 0, "index multi.v", (r.stderr or r.stdout)[-300:])
    doc = json.loads(map_json.read_text(encoding="utf-8"))
    counts = {}
    for entry in doc.get("entries", []):
        subject = entry["subject"]
        if subject["kind"] != "cell":
            continue
        counts.setdefault(subject["name"], 0)
        counts[subject["name"]] += 1
    ambiguous = [name for name, n in counts.items() if n > 1]
    check(bool(ambiguous), "multi.v: a cell with multiple source candidates exists",
          str(ambiguous[:3]))
    if ambiguous:
        name = ambiguous[0]
        out2 = work / "ambiguous_run"
        r = run([sys.executable, "-X", "utf8", HARNESS, "--source", multi,
                 "--netlist", multi_json, "--cell", name, "--from", "a", "--to", "b",
                 "--new-type", "$not", "--target", "y", "--frame", "z",
                 "--workdir", out2])
        text = (r.stdout or "") + (r.stderr or "")
        check(r.returncode == 3 and "AMBIGUOUS" in text,
              "multi.v: ambiguous edit is refused without --site", text[-300:])

    print()
    if FAILS:
        print(f"FAILED: {len(FAILS)} check(s)")
        for f in FAILS:
            print("  -", f)
        return 1
    print("PASSED: edit gate (R9 reproduction + ambiguity refusal)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
