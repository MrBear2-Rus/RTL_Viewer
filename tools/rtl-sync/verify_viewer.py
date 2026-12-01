
#!/usr/bin/env python3
"""P2 回归：rtlviewer 的图码同步接线（源码面板 + 双向选中）与三种渲染。

用法：python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync/verify_viewer.py

断言：
  1) --verify-sync 对每个样本输出 PASS，且 mapped + no_src == nodes；
  2) probe/multi/utf8 必须 0 个 no_src；uart_fsm 的 opt_dff 生成单元允许 6 个；
  3) --render 的 rtl / fsm / techmap 三视图都能产出非空 PNG。
"""
import json
import os
import re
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
EXE = ROOT / "build-local" / ("rtlviewer.exe" if os.name == "nt" else "rtlviewer")

SAMPLES = [
    # name, verilog, expected nodes, expected no_src, expected generated
    ("probe", "Lab_Bear2/samples/probe/probe.v", 10, 0, 0),
    ("multi", (HERE / "tests" / "fixtures" / "multi.v").as_posix(), 9, 0, 0),
    ("utf8", (HERE / "tests" / "fixtures" / "utf8.v").as_posix(), 4, 0, 0),
    ("uart_fsm", "Lab_Bear2/samples/uart_fsm/uart_fsm.v", 24, 0, 6),
]

RENDERS = [
    ("rtl", "Lab_Bear2/samples/probe/probe.v", []),
    ("fsm", "Lab_Bear2/samples/uart_fsm/uart_fsm.v", ["--view", "fsm"]),
    ("techmap", "Lab_Bear2/samples/probe/probe.v", ["--view", "techmap"]),
]

FAILS = []


def check(cond, what, detail=""):
    print(("ok   " if cond else "FAIL ") + what + ("" if cond or not detail else f"  <{detail}>"))
    if not cond:
        FAILS.append(what)


def run(args):
    return subprocess.run([str(a) for a in args], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=300)


def main():
    if not EXE.exists():
        print(f"missing binary: {EXE}")
        return 2
    tmp = Path(tempfile.mkdtemp(prefix="rtlviewer-p2-"))
    print(f"tmp: {tmp}")

    for name, rel, expected_nodes, expected_no_src, expected_generated in SAMPLES:
        src = ROOT / rel
        report = tmp / f"{name}.txt"
        r = run([EXE, "--verify-sync", src, report])
        text = report.read_text(encoding="utf-8", errors="replace") if report.exists() else ""
        check(r.returncode == 0 and "PASS" in text, f"{name}: verify-sync PASS",
              (text or r.stderr)[-300:])
        m = re.search(r"nodes (\d+) mapped (\d+).*no_src (\d+)(?: generated (\d+))?", text)
        check(m is not None, f"{name}: report parsed", text[-200:])
        if m:
            nodes, mapped, no_src = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
            generated = int(m.group(4)) if m.group(4) is not None else 0
            check(nodes == expected_nodes, f"{name}: node count == {expected_nodes}", nodes)
            check(mapped + no_src + generated == nodes, f"{name}: every node accounted for",
                  f"{mapped}+{no_src}+{generated} vs {nodes}")
            check(no_src == expected_no_src, f"{name}: no_src == {expected_no_src}", no_src)
            check(generated == expected_generated,
                  f"{name}: generated == {expected_generated}", generated)
        check("unmapped " not in text, f"{name}: no unexplained nodes")
        e = re.search(r"edges (\d+) with_driver (\d+) unresolved (\d+)", text)
        check(e is not None, f"{name}: edge coverage reported", text[-200:])
        if e:
            edges, with_driver, unresolved = (int(e.group(1)), int(e.group(2)), int(e.group(3)))
            check(edges > 0 and unresolved == 0,
                  f"{name}: every edge resolves to a driver ({with_driver}/{edges})",
                  f"unresolved {unresolved}")

    # 多文件：主文件 + --source 附加文件（独立模块文件，不靠 include）
    mf_src = HERE / "tests" / "fixtures" / "mf_top.v"
    mf_extra = HERE / "tests" / "fixtures" / "mf_leaf.v"
    mf_report = tmp / "multifile.txt"
    r = run([EXE, "--verify-sync", mf_src, mf_report, "--source", mf_extra])
    mf_text = mf_report.read_text(encoding="utf-8", errors="replace") if mf_report.exists() else ""
    check(r.returncode == 0 and "PASS" in mf_text, "multifile: verify-sync PASS",
          (mf_text or r.stderr)[-300:])
    check("files 2" in mf_text, "multifile: two source files collected", mf_text[:120])
    check("unresolved 0" in mf_text, "multifile: every edge resolves", mf_text[-200:])

    # Project options travel through the same viewer-to-engine command path.
    opt_src = tmp / "project.v"
    (tmp / "constants.vh").write_text("`define LOCAL_VALUE `VALUE\n", encoding="utf-8")
    opt_src.write_text('`include "constants.vh"\nmodule chosen(input a, output y); '
                       'assign y = `LOCAL_VALUE; endmodule\n', encoding="utf-8")
    opt_report = tmp / "project.txt"
    r = run([EXE, "--verify-sync", opt_src, opt_report, "--top", "chosen", "--define", "VALUE=~a"])
    opt_text = opt_report.read_text(encoding="utf-8", errors="replace") if opt_report.exists() else ""
    check(r.returncode == 0 and "PASS" in opt_text, "project: explicit top and define", opt_text[-300:])
    check("files 2" in opt_text, "project: include is tracked even when only defining macros", opt_text[:120])
    worker_result = tmp / "worker.json"
    r = run([EXE, "--build-worker", opt_src, worker_result,
             "--top", "chosen", "--define", "VALUE=~a"])
    worker = json.loads(worker_result.read_text(encoding="utf-8")) if worker_result.exists() else {}
    check(r.returncode == 0 and worker.get("ok") is True and
          "chosen" in json.loads(worker.get("netlist", "{}" )).get("modules", {}),
          "worker: result contains netlist", r.stderr[-300:])
    check(any(Path(item.get("path", "")).name == "constants.vh"
              for item in worker.get("includes", [])), "worker: include snapshot retained")
    bad_result = tmp / "worker-bad.json"
    r = run([EXE, "--build-worker", opt_src, bad_result, "--top", "missing", "--define", "VALUE=~a"])
    bad = json.loads(bad_result.read_text(encoding="utf-8")) if bad_result.exists() else {}
    check(r.returncode == 0 and bad.get("ok") is False and bool(bad.get("diagnostics")),
          "worker: build error reported without netlist", r.stderr[-300:])

    for name, rel, extra in RENDERS:
        out = tmp / f"{name}.png"
        args = [EXE, "--render", ROOT / rel, out] + extra
        r = run(args)
        size = out.stat().st_size if out.exists() else 0
        check(r.returncode == 0 and size > 2000, f"render {name} -> {size} bytes",
              (r.stderr or "")[-300:])

    print()
    if FAILS:
        print(f"FAILED: {len(FAILS)} check(s)")
        for f in FAILS:
            print("  -", f)
        return 1
    print("PASSED: viewer sync + render")
    return 0


if __name__ == "__main__":
    sys.exit(main())
