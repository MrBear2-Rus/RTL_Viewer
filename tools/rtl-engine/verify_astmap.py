
#!/usr/bin/env python3
"""AST 通道回归：assign / if-else / bit-select 三个 fixture + 与网表 cell.src 交叉验证。

验收（对应 graph-edit-lifting.md 第 1 步）：
  * AST_ASSIGN 带 lvalue 与字节区间，二元表达式区间切出来就是源码文本；
  * if/else 里赋值语句落在 AST_CASE 区间内；
  * 位选给出 [msb,lsb]；
  * 同一 `$add` 的 `src` 与 AST 的 `a + b` 区间**逐字节一致**。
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
ENGINE = Path(os.environ.get("RTL_ENGINE")
              or (ROOT / "build-local" / "rtl-engine"
                  / ("rtl-engine.exe" if sys.platform == "win32" else "rtl-engine")))

FAILS = []


def check(cond, what, detail=""):
    print(("ok   " if cond else "FAIL ") + what + ("" if cond or not detail else f"  <{detail}>"))
    if not cond:
        FAILS.append(what)


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace")


def line_starts(data: bytes):
    starts = [0]
    for i, b in enumerate(data):
        if b == 10:
            starts.append(i + 1)
    return starts


def src_to_span(src: str, data: bytes):
    m = re.match(r"^(.*):(\d+)\.(\d+)-(\d+)\.(\d+)$", src)
    if not m:
        return None
    _, l1, c1, l2, c2 = m.group(1), *map(int, m.groups()[1:])
    starts = line_starts(data)
    if l1 < 1 or l2 > len(starts):
        return None
    return starts[l1 - 1] + c1 - 1, starts[l2 - 1] + c2 - 1


def astmap(fixture: Path, top: str, work: Path):
    out = work / (fixture.stem + ".ast.json")
    r = run([ENGINE, "--astmap", fixture, top, out])
    check(r.returncode == 0 and out.exists(), f"astmap {fixture.name}", (r.stderr or "")[-300:])
    return json.loads(out.read_text(encoding="utf-8")) if out.exists() else {}


def netlist(fixture: Path, top: str, work: Path):
    out = work / (fixture.stem + ".net.json")
    r = run([ENGINE, fixture, top, out])
    check(r.returncode == 0 and out.exists(), f"netlist {fixture.name}", (r.stderr or "")[-300:])
    return json.loads(out.read_text(encoding="utf-8")) if out.exists() else {}


def nodes_of(doc, kind):
    return [n for n in doc.get("nodes", []) if n.get("kind") == kind]


def main():
    if not ENGINE.exists():
        print(f"missing engine: {ENGINE}")
        return 2
    work = Path(tempfile.mkdtemp(prefix="astmap-"))
    print(f"workdir: {work}")

    # ---- 1) assign：lvalue + 二元表达式区间 + 与 netlist src 交叉一致
    fixture = HERE / "tests" / "fixtures" / "assign.v"
    data = fixture.read_bytes()
    doc = astmap(fixture, "m", work)
    check(doc.get("schema") == "sigflow.astmap/1", "assign: schema")
    check(doc.get("truncated") is False, "assign: not truncated")
    assigns = [n for n in nodes_of(doc, "AST_ASSIGN") if n.get("lvalue") == "y"]
    check(len(assigns) == 1, "assign: one AST_ASSIGN with lvalue y", str(assigns[:1]))
    adds = nodes_of(doc, "AST_ADD")
    check(len(adds) == 1, "assign: one AST_ADD", str(adds[:1]))
    if assigns and adds:
        add = adds[0]
        check(add.get("text") == "a + b", "assign: AST_ADD span slices 'a + b'", add.get("text"))
        check(assigns[0]["start"] <= add["start"] and add["end"] <= assigns[0]["end"],
              "assign: expression nested in the assignment span",
              f'{assigns[0]["start"]}..{assigns[0]["end"]} vs {add["start"]}..{add["end"]}')
        net = netlist(fixture, "m", work)
        cells = [(name, c) for mod in net.get("modules", {}).values()
                 for name, c in mod.get("cells", {}).items() if c.get("type") == "$add"]
        check(len(cells) == 1, "assign: netlist has one $add cell", str([n for n, _ in cells]))
        if cells:
            src = (cells[0][1].get("attributes") or {}).get("src", "")
            span = src_to_span(src, data)
            check(span is not None, "assign: cell.src parses to a byte span", src)
            if span is not None:
                check(span == (add["start"], add["end"]),
                      "assign: AST span == netlist src span (byte-identical)",
                      f"{span} vs {(add['start'], add['end'])}")

    # ---- 2) if/else：赋值落在 CASE 区间内，条件文本正确
    fixture = HERE / "tests" / "ifelse.v"
    doc = astmap(fixture, "m", work)
    always = nodes_of(doc, "AST_ALWAYS")
    cases = nodes_of(doc, "AST_CASE")
    le_assigns = [n for n in nodes_of(doc, "AST_ASSIGN_LE") if n.get("lvalue") == "y"]
    check(len(always) == 1, "ifelse: one always block", str(len(always)))
    check(len(cases) >= 1, "ifelse: if is represented as AST_CASE", str(len(cases)))
    check(len(le_assigns) == 2, "ifelse: two non-blocking assignments to y", str(len(le_assigns)))
    if always and cases:
        check(always[0]["start"] <= cases[0]["start"] and cases[0]["end"] <= always[0]["end"],
              "ifelse: if/case nested in the always span")
    if cases:
        check(cases[0].get("text", "").startswith("if (a > b)"),
              "ifelse: case span starts with the condition", cases[0].get("text", "")[:40])
    gt = [n for n in nodes_of(doc, "AST_GT") if n.get("text") == "a > b"]
    check(len(gt) == 1, "ifelse: condition expression 'a > b' present", str(gt[:1]))
    if cases and le_assigns:
        for assign in le_assigns:
            check(cases[0]["start"] <= assign["start"] and assign["end"] <= cases[0]["end"],
                  "ifelse: assignment inside the case span", assign.get("text"))

    # ---- 3) bit select：lvalue 与 rvalue 的位范围
    fixture = HERE / "tests" / "bitselect.v"
    doc = astmap(fixture, "m", work)
    assigns = [n for n in nodes_of(doc, "AST_ASSIGN") if n.get("lvalue") == "y"]
    check(len(assigns) == 1, "bitselect: one assignment to y", str(assigns[:1]))
    if assigns:
        check(assigns[0].get("lvalue_range") == [1, 0],
              "bitselect: lvalue range is [1,0]", str(assigns[0].get("lvalue_range")))
        check(assigns[0].get("text") == "y[1:0] = a[2:1]",
              "bitselect: span slices the whole assignment", assigns[0].get("text"))
        rhs = [n for n in doc["nodes"]
               if n.get("kind") == "AST_IDENTIFIER" and n.get("name") == "a"
               and assigns[0]["start"] <= n.get("start", -1)]
        check(bool(rhs) and rhs[0].get("range") == [2, 1],
              "bitselect: rvalue identifier range is [2,1]",
              str(rhs[:1]))


    # ---- 4) M2 身份元数据：module / site_id / file / span_status / flow / clock
    fixture = HERE / "tests" / "ifelse.v"
    doc = astmap(fixture, "m", work)
    nodes = doc["nodes"]
    check(all(n.get("module") == "m" for n in nodes),
          "metadata: every node carries its module")
    check(all(str(n.get("site_id", "")).startswith("m#") for n in nodes),
          "metadata: every node has a stable module-scoped site_id")
    check(all(n.get("file_matches_source") is True and n.get("span_status") == "byte"
              for n in nodes if n.get("line", 0) > 0),
          "metadata: located main-file nodes are byte spans")
    check(all(n.get("span_status") == "no_span" or n.get("synthetic_span") is True
              for n in nodes if n.get("line", 0) == 0),
          "metadata: unlocated nodes are no_span or explicitly synthetic")
    always = nodes_of(doc, "AST_ALWAYS")
    if always:
        check(always[0].get("clock") == "clk" and always[0].get("edge") == "posedge",
              "metadata: always carries clock/edge", str(always[0].get("clock")))
    le = [n for n in nodes_of(doc, "AST_ASSIGN_LE") if n.get("lvalue") == "y"]
    check(bool(le) and all("AST_ALWAYS" in (n.get("flow") or []) for n in le),
          "metadata: assignments carry control-flow ancestry", str([n.get("flow") for n in le]))
    fixture = HERE / "tests" / "fixtures" / "assign.v"
    doc = astmap(fixture, "m", work)
    assigns = [n for n in nodes_of(doc, "AST_ASSIGN") if n.get("lvalue") == "y"]
    adds = nodes_of(doc, "AST_ADD")
    if assigns and adds:
        check(adds[0].get("statement") == assigns[0].get("id"),
              "metadata: expression points at its enclosing statement",
              f"{adds[0].get('statement')} vs {assigns[0].get('id')}")
    ident = [n for n in nodes_of(doc, "AST_IDENTIFIER") if n.get("name") == "a"]
    check(bool(ident) and ident[0].get("width") == 4,
          "metadata: identifier carries width", str(ident[:1]))


    # ---- 5) generate scope
    fixture = HERE / "tests" / "gen.v"
    doc = astmap(fixture, "m", work)
    scoped = [n for n in doc["nodes"]
              if "AST_GENFOR" in (n.get("scope") or "")
              and n.get("kind") == "AST_ASSIGN"]
    check(bool(scoped), "generate: assignments carry a generate scope",
          str([n.get("scope") for n in doc["nodes"] if n.get("kind") == "AST_ASSIGN"][:2]))
    if scoped:
        check(scoped[0].get("module") == "m" and scoped[0].get("span_status") == "byte",
              "generate: module and byte span preserved", str(scoped[0]))

    print()
    if FAILS:
        print(f"FAILED: {len(FAILS)} check(s)")
        for f in FAILS:
            print("  -", f)
        return 1
    print("PASSED: astmap (assign / if-else / bit-select + src cross-check)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
