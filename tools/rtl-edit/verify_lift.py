
#!/usr/bin/env python3
"""Lift 回归：replace-op / rewire 两条路径 + 歧义拒绝 + 不可落点拒绝。

覆盖：
  assign.v    replace-op → AST_ADD，语句 y
  shared.v    replace-op（opt_merge 后唯一单元）→ 只有一条候选
  multi.v     replace-op 落在 $mux 上 → 无运算符节点，退出 4
  ifelse.v    rewire y → 两条候选，未给 --site 退出 3；--site 0 得到 a
  bitselect.v rewire y → 一条候选，rvalue 为 a[2:1]，lvalue_range [1,0]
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
ENGINE_TESTS = HERE.parent / "rtl-engine" / "tests"
ENGINE = Path(os.environ.get("RTL_ENGINE")
              or (ROOT / "build-local" / "rtl-engine"
                  / ("rtl-engine.exe" if sys.platform == "win32" else "rtl-engine")))
RTL_SYNC = Path(os.environ.get("RTL_SYNC")
                or (ROOT / "build-local" / "rtl-sync"
                    / ("rtl-sync.exe" if sys.platform == "win32" else "rtl-sync")))
LIFT = HERE / "lift.py"

FAILS = []


def check(cond, what, detail=""):
    print(("ok   " if cond else "FAIL ") + what + ("" if cond or not detail else f"  <{detail}>"))
    if not cond:
        FAILS.append(what)


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace")


def prepare(fixture: Path, top: str, work: Path, ast_top=None):
    net = work / (fixture.stem + ".net.json")
    ast = work / (fixture.stem + ".ast.json")
    mp = work / (fixture.stem + ".map.json")
    r = run([ENGINE, fixture, top, net])
    check(r.returncode == 0, f"{fixture.name}: netlist", (r.stderr or "")[-200:])
    r = run([ENGINE, "--astmap", fixture, ast_top or top, ast])
    check(r.returncode == 0, f"{fixture.name}: astmap", (r.stderr or "")[-200:])
    r = run([RTL_SYNC, "index", net, "--source", fixture, "--out", mp, "--strict"])
    check(r.returncode == 0, f"{fixture.name}: index", (r.stderr or r.stdout)[-200:])
    return net, ast, mp


def lift(intent, fixture, ast, mp, work, extra):
    cmd = [sys.executable, "-X", "utf8", LIFT, "--intent", intent,
           "--source", fixture, "--netlist", work / (fixture.stem + ".net.json"),
           "--astmap", ast, "--map", mp, "--json"] + extra
    r = run(cmd)
    try:
        doc = json.loads(r.stdout or "{}")
    except json.JSONDecodeError:
        doc = {}
    return r.returncode, doc, (r.stdout or "") + (r.stderr or "")


def cell_of(net_path, type_name):
    doc = json.loads(Path(net_path).read_text(encoding="utf-8"))
    names = [n for mod in doc.get("modules", {}).values()
             for n, c in mod.get("cells", {}).items() if c.get("type") == type_name]
    return names[0] if names else None


def main():
    if not ENGINE.exists() or not RTL_SYNC.exists() or not LIFT.exists():
        print("missing engine / rtl-sync / lift")
        return 2
    work = Path(tempfile.mkdtemp(prefix="lift-"))
    print(f"workdir: {work}")

    # ---- assign.v: replace-op → AST_ADD
    fixture = ENGINE_TESTS / "fixtures" / "assign.v"
    net, ast, mp = prepare(fixture, "m", work)
    cell = cell_of(net, "$add")
    check(bool(cell), "assign: $add cell exists", str(cell))
    if cell:
        rc, doc, text = lift("replace-op", fixture, ast, mp, work, ["--cell", cell])
        check(rc == 0, "assign: replace-op lifts", text[-300:])
        target = doc.get("target") or {}
        check(target.get("kind") == "AST_ADD", "assign: target is AST_ADD", str(target.get("kind")))
        check(target.get("text") == "a + b", "assign: target text 'a + b'", target.get("text"))
        check((target.get("statement") or {}).get("lvalue") == "y",
              "assign: statement lvalue y", str(target.get("statement")))

    # ---- shared.v: 合并后的唯一单元 → 单条候选（不要把两条 assign 混在一起）
    fixture = HERE / "tests" / "shared.v"
    net, ast, mp = prepare(fixture, "top", work)
    cell = cell_of(net, "$add")
    check(bool(cell), "shared: $add cell exists", str(cell))
    if cell:
        rc, doc, text = lift("replace-op", fixture, ast, mp, work, ["--cell", cell])
        check(rc == 0 and doc.get("candidates") == 1, "shared: exactly one candidate", text[-300:])
        target = doc.get("target") or {}
        check(target.get("text") == "a + b", "shared: candidate text 'a + b'", target.get("text"))
        check((target.get("statement") or {}).get("lvalue") == "z",
              "shared: surviving span belongs to z", str(target.get("statement")))

    # ---- multi.v: $mux 不是运算符 → 明确拒绝
    fixture = HERE.parent / "rtl-sync" / "tests" / "fixtures" / "multi.v"
    net, ast, mp = prepare(fixture, "m", work)
    mux = cell_of(net, "$mux")
    check(bool(mux), "multi: $mux cell exists", str(mux))
    if mux:
        rc, doc, text = lift("replace-op", fixture, ast, mp, work, ["--cell", mux])
        check(rc == 4, "multi: $mux refused as non-operator", text[-300:])

    # ---- ifelse.v: rewire y 有两个赋值 → 先拒绝，再按 --site 选择
    fixture = ENGINE_TESTS / "ifelse.v"
    net, ast, mp = prepare(fixture, "m", work)
    rc, doc, text = lift("rewire", fixture, ast, mp, work, ["--signal", "y"])
    check(rc == 3 and "AMBIGUOUS" in text, "ifelse: rewire y is ambiguous without --site",
          text[-300:])
    rc, doc, text = lift("rewire", fixture, ast, mp, work, ["--signal", "y", "--site", "0"])
    check(rc == 0, "ifelse: --site 0 lifts", text[-300:])
    target = doc.get("target") or {}
    check(target.get("text") == "a", "ifelse: site 0 rvalue is a", target.get("text"))
    check((target.get("statement") or {}).get("kind") == "AST_ASSIGN_LE",
          "ifelse: statement is non-blocking", str(target.get("statement")))

    # ---- bitselect.v: rewire y → a[2:1]
    fixture = ENGINE_TESTS / "bitselect.v"
    net, ast, mp = prepare(fixture, "m", work)
    rc, doc, text = lift("rewire", fixture, ast, mp, work, ["--signal", "y"])
    check(rc == 0 and doc.get("candidates") == 1, "bitselect: one candidate", text[-300:])
    target = doc.get("target") or {}
    check(target.get("text") == "a[2:1]", "bitselect: rvalue is a[2:1]", target.get("text"))
    check((target.get("statement") or {}).get("lvalue_range") == [1, 0],
          "bitselect: lvalue range [1,0]", str(target.get("statement")))


    # ---- crossmod.v: 同名信号跨模块 → 未指定 module 必须歧义，指定后唯一
    fixture = HERE / "tests" / "crossmod.v"
    net, ast, mp = prepare(fixture, "top", work, ast_top="-")
    rc, doc, text = lift("rewire", fixture, ast, mp, work, ["--signal", "y"])
    check(rc == 3 and "AMBIGUOUS MODULE" in text,
          "crossmod: same-name y requires --module", text[-300:])
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "a"])
    check(rc == 0 and (doc.get("target") or {}).get("text") == "x & 1'b1",
          "crossmod: module a resolves to its own assignment", text[-300:])
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "b"])
    check(rc == 0 and (doc.get("target") or {}).get("text") == "~x",
          "crossmod: module b resolves to its own assignment", text[-300:])
    check((doc.get("target") or {}).get("module") == "b",
          "crossmod: target carries module", str(doc.get("target")))

    # ---- bitselect.v: 位段过滤
    fixture = ENGINE_TESTS / "bitselect.v"
    net, ast, mp = prepare(fixture, "m", work)
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "m", "--bit-range", "3:2"])
    check(rc == 4, "bitselect: range 3:2 has no target", text[-300:])
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "m", "--bit-range", "1:0"])
    check(rc == 0 and (doc.get("target") or {}).get("text") == "a[2:1]",
          "bitselect: range 1:0 matches", text[-300:])


    # ---- 稳定 site ID / 完整候选列表 / 定义级影响面
    fixture = HERE / "tests" / "crossmod.v"
    net, ast, mp = prepare(fixture, "top", work, ast_top="-")
    rc, doc_a, _ = lift("rewire", fixture, ast, mp, work,
                        ["--signal", "y", "--module", "a"])
    rc2, doc_a2, _ = lift("rewire", fixture, ast, mp, work,
                          ["--signal", "y", "--module", "a"])
    site_a = (doc_a.get("target") or {}).get("site_id")
    check(rc == 0 and rc2 == 0 and site_a == (doc_a2.get("target") or {}).get("site_id"),
          "crossmod: site_id is stable for the same version", f"{site_a} vs {(doc_a2.get('target') or {}).get('site_id')}")
    check(doc_a.get("sites") and len(doc_a["sites"]) == doc_a.get("candidates"),
          "crossmod: full candidate list returned", str(doc_a.get("sites")))
    impact = doc_a.get("impact") or {}
    check((impact.get("instances") or {}).get("a") == 1,
          "crossmod: module a has one instance", str(impact))

    # ---- include 节点：外部文件，结构化拒绝
    fixture = HERE / "tests" / "include_target.v"
    net, ast, mp = prepare(fixture, "m", work)
    ast_doc = json.loads(Path(ast).read_text(encoding="utf-8"))
    ext = [n for n in ast_doc["nodes"]
           if n.get("kind") == "AST_ASSIGN" and n.get("span_status") == "external_file"]
    check(bool(ext), "include: assignment is marked external_file", str(len(ext)))
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "m"])
    check(rc == 4 and "UNSUPPORTED FILE" in text,
          "include: editing an included file is refused with a reason", text[-300:])


    # ---- 双实例：定义级修改影响 2 个实例，拒绝单实例声明
    fixture = HERE / "tests" / "dual_inst.v"
    net, ast, mp = prepare(fixture, "top", work, ast_top="-")
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "child"])
    check(rc == 0 and (doc.get("impact") or {}).get("instances", {}).get("child") == 2,
          "dual_inst: child has two instances", text[-300:])
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "child", "--instance", "u0"])
    check(rc == 4 and "INSTANCE_SHARED" in text,
          "dual_inst: per-instance claim is refused", text[-300:])

    # ---- 参数化：$paramod 归一到定义模块，影响所有特化
    fixture = HERE / "tests" / "param.v"
    net, ast, mp = prepare(fixture, "top", work, ast_top="-")
    paramods = [m for m in json.loads(Path(net).read_text(encoding="utf-8"))["modules"]
                if m.startswith("$paramod")]
    check(len(paramods) == 2, "param: two specializations", str(paramods))
    if paramods:
        rc, doc, text = lift("rewire", fixture, ast, mp, work,
                             ["--signal", "y", "--module", paramods[0]])
        check(rc == 0 and (doc.get("parameterized") is True and
                           (doc.get("definition_module") == "m")),
              "param: $paramod resolves to definition module m", text[-300:])
        check((doc.get("impact") or {}).get("instances", {}).get("m") == 2,
              "param: impact covers both specializations", text[-300:])
        rc, doc, text = lift("rewire", fixture, ast, mp, work,
                             ["--signal", "y", "--module", paramods[0],
                              "--instance", "u0"])
        check(rc == 4 and "INSTANCE_SHARED" in text,
              "param: per-instance claim is refused", text[-300:])

    # ---- sink pin：目标输出与 sink 位段必须一致
    fixture = ENGINE_TESTS / "bitselect.v"
    net, ast, mp = prepare(fixture, "m", work)
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "m", "--sink", "port:y"])
    check(rc == 0 and (doc.get("target") or {}).get("text") == "a[2:1]",
          "sink: port:y matches the target", text[-300:])
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "m", "--sink", "port:a"])
    check(rc == 4 and "SINK_MISMATCH" in text,
          "sink: unrelated port is refused", text[-300:])


    # ---- 拼接：rvalue 是 AST_CONCAT，整段文本可作为合法表达式
    fixture = ENGINE_TESTS / "concat.v"
    net, ast, mp = prepare(fixture, "m", work)
    rc, doc, text = lift("rewire", fixture, ast, mp, work,
                         ["--signal", "y", "--module", "m"])
    check(rc == 0 and (doc.get("target") or {}).get("kind") == "AST_CONCAT",
          "concat: rvalue is AST_CONCAT", text[-300:])
    check((doc.get("target") or {}).get("text") == "{a, b}",
          "concat: span slices {a, b}", str(doc.get("target")))

    print()
    if FAILS:
        print(f"FAILED: {len(FAILS)} check(s)")
        for f in FAILS:
            print("  -", f)
        return 1
    print("PASSED: lift (replace-op / rewire / ambiguity refusal)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
