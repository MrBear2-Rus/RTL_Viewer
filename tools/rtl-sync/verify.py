
#!/usr/bin/env python3
"""rtl-sync 端到端回归：用仓库自带 Yosys 生成网表，再验证 span 索引的覆盖率与双向查询。

用法：
    python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-sync/verify.py [--no-build]

退出码 0 = 全部断言通过。构建产物默认在 build-local/rtl-sync/。
"""
import json
import os
import subprocess
import sys
from pathlib import Path

def _repo_root(start):
    """Walk up to the repository root (build-local or external/fpga-tools)."""
    for candidate in [start, *start.parents]:
        if (candidate / "build-local").is_dir() or (candidate / "external" / "fpga-tools").is_dir():
            return candidate
    return start


ROOT = _repo_root(Path(__file__).resolve().parent)
HERE = Path(__file__).resolve().parent
OUT = HERE / "tests" / "out"

EXE = Path(
    os.environ.get("RTL_SYNC")
    or (ROOT / "build-local" / "rtl-sync" / ("rtl-sync.exe" if os.name == "nt" else "rtl-sync"))
)
YOSYS = Path(
    os.environ.get("SIGFLOW_YOSYS")
    or (ROOT / "external" / "fpga-tools" / "runtime" / "yosys" / "bin"
        / ("yosys.exe" if os.name == "nt" else "yosys"))
)

FAILS = []


def check(cond, what, detail=""):
    print(("ok   " if cond else "FAIL ") + what + ("" if cond or not detail else f"  <{detail}>"))
    if not cond:
        FAILS.append(what)


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", cwd=str(ROOT))


def gen(name, verilog, top):
    OUT.mkdir(parents=True, exist_ok=True)
    ys = OUT / f"{name}.ys"
    js = OUT / f"{name}.json"
    ys.write_text(
        f'read_verilog "{verilog}"\nhierarchy -top {top}\nproc\nopt\n'
        f'write_json "{js.as_posix()}"\n',
        encoding="utf-8",
    )
    r = run([YOSYS, "-q", "-s", ys])
    check(r.returncode == 0, f"yosys {name}", (r.stderr or r.stdout)[-400:])
    return js


def index(name, verilog, js, stage="rtl"):
    mp = OUT / f"{name}.map.json"
    r = run([EXE, "index", js, "--source", verilog, "--stage", stage, "--out", mp, "--strict"])
    check(r.returncode == 0, f"index {name} --strict", (r.stderr or r.stdout)[-800:])
    return mp, (json.loads(mp.read_text(encoding="utf-8")) if mp.exists() else {})


def node(mp, spec, module=""):
    cmd = [EXE, "node", mp, spec, "--json"]
    if module:
        cmd += ["--module", module]
    r = run(cmd)
    try:
        return r.returncode, json.loads(r.stdout or "[]")
    except json.JSONDecodeError:
        return r.returncode, []


def at(mp, offset):
    r = run([EXE, "at", mp, "--offset", str(offset), "--json"])
    try:
        return r.returncode, json.loads(r.stdout or "[]")
    except json.JSONDecodeError:
        return r.returncode, []


def key_of(entry):
    s = entry["subject"]
    return f'{s["module"]}|{s["kind"]}|{s["name"]}'


def main():
    if not EXE.exists():
        print(f"missing binary: {EXE}（先构建 build-local/rtl-sync）")
        return 2
    if not YOSYS.exists():
        print(f"missing yosys: {YOSYS}")
        return 2

    selftest = EXE.with_name("rtl-sync-selftest" + EXE.suffix)
    if selftest.exists():
        r = run([selftest])
        check(r.returncode == 0, "selftest", r.stdout[-400:])

    fixtures = [
        ("probe", "Lab_Bear2/samples/probe/probe.v", "probe"),
        ("multi", (HERE / "tests" / "fixtures" / "multi.v").as_posix(), "m"),
        ("utf8", (HERE / "tests" / "fixtures" / "utf8.v").as_posix(), "u"),
        ("uart_fsm", "Lab_Bear2/samples/uart_fsm/uart_fsm.v", "uart_fsm"),
        ("multidrive", (HERE / "tests" / "fixtures" / "multidrive.v").as_posix(), "md"),
    ]
    maps = {}
    for name, verilog, top in fixtures:
        js = gen(name, verilog, top)
        mp, doc = index(name, verilog, js)
        maps[name] = (mp, doc, json.loads(js.read_text(encoding="utf-8")))
        stats = doc.get("stats", {})
        check(stats.get("entries", 0) > 0, f"{name}: has spans", str(stats))
        check(stats.get("bad_format", 0) == 0 and stats.get("out_of_bounds", 0) == 0
              and stats.get("path_mismatch", 0) == 0,
              f"{name}: no structural span errors", str(stats))
        size = doc.get("source", {}).get("bytes", 0)
        bad = [e for e in doc.get("entries", []) if e["end"] > size or e["start"] > e["end"]]
        check(not bad, f"{name}: spans inside file", str(bad[:2]))

    # 参数化子模块名（$paramod\counter\W=…），多处复用
    counter = next((k for k in maps["probe"][2]["modules"] if k.startswith("$paramod")), None)

    # probe：覆盖层次/参数化/寄存器块级
    mp, doc, netlist = maps["probe"]
    total_cells = sum(len(m.get("cells", {})) for m in netlist["modules"].values())
    check(doc["stats"]["cells"] == total_cells, "probe: every cell counted",
          f'{doc["stats"]["cells"]} vs {total_cells}')
    check(doc["stats"]["coarse"] >= 2, "probe: sequential cells marked coarse",
          str(doc["stats"]["coarse"]))
    rc, hits = node(mp, "cell:u_cnt_a")
    # 实例 cell 的 span 从实例名开始（不含模块类型名），实测 probe.v:24.22 起。
    check(rc == 0 and hits and "u_cnt_a" in hits[0]["slice"] and ".cnt(" in hits[0]["slice"],
          "probe: instance u_cnt_a resolves to its instantiation", str(hits[:1]))

    # multi：$procmux 的多值 strpool → 候选集
    mp, doc, _ = maps["multi"]
    check(doc["stats"]["ambiguous"] >= 1, "multi: multi-span subject marked ambiguous",
          str(doc["stats"]))
    check(all(e["end"] > e["start"] for e in doc["entries"]), "multi: no zero-length spans")

    # utf8：字节列号（中文注释后仍精确切到表达式）
    mp, doc, netlist = maps["utf8"]
    and_cells = [n for n, c in netlist["modules"]["u"]["cells"].items() if c["type"] == "$and"]
    check(len(and_cells) == 1, "utf8: one $and cell", str(and_cells))
    if and_cells:
        rc, hits = node(mp, f"cell:{and_cells[0]}")
        check(rc == 0 and hits and hits[0]["slice"] == "a & b",
              "utf8: byte columns slice exactly 'a & b'", str(hits[:1]))

    # P3-1：位级归属（module#bit 命名空间、常量、未驱动、多驱动）
    mp, doc, _ = maps["probe"]
    st = doc["stats"]
    check(st.get("bits", 0) > 0, "probe: bits indexed", str(st.get("bits")))
    check(st.get("multi_driver_bits", 0) == 0, "probe: no false multi-driver",
          str(st.get("multi_driver_bits")))
    check(st.get("const_bits", 0) >= 1, "probe: constant bits indexed",
          str(st.get("const_bits")))
    check(st.get("undriven_bits", 0) == 0, "probe: no undriven bits",
          str(st.get("undriven_bits")))
    r = run([EXE, "net", mp, "cnt_a", "--module", "probe", "--json"])
    try:
        net = json.loads(r.stdout or "[]")
    except json.JSONDecodeError:
        net = []
    check(r.returncode == 0 and net and all(len(b.get("owners", [])) == 1 for b in net[0]["bits"]),
          "probe: cnt_a bits each have exactly one driver", (r.stdout or r.stderr)[-300:])

    mp, doc, _ = maps["multidrive"]
    check(doc["stats"].get("multi_driver_bits", 0) == 1,
          "multidrive: one multi-driver bit", str(doc["stats"]))
    r = run([EXE, "net", mp, "w", "--json"])
    try:
        net = json.loads(r.stdout or "[]")
    except json.JSONDecodeError:
        net = []
    drivers = sum(len(b.get("owners", [])) for b in net[0]["bits"]) if net else 0
    check(drivers == 2, "multidrive: both drivers kept (no overwrite)", str(drivers))

    # P3-2：生成单元（opt_dff）显式归因，而不是混进 no_src
    mp, doc, _ = maps["uart_fsm"]
    check(doc["stats"].get("generated", 0) >= 19, "uart_fsm: generated cells+nets attributed",
          str(doc["stats"].get("generated")))
    check(doc["stats"].get("no_src", 0) == 0, "uart_fsm: no plain no_src left",
          str(doc["stats"].get("no_src")))
    gen_diags = [d for d in doc.get("diagnostics", []) if d["reason"] == "generated"]
    check(any("opt_dff" in d["detail"] for d in gen_diags),
          "uart_fsm: generated detail names opt_dff", str(gen_diags[:2]))

    # P3-3：flatten 检查点的 $scopeinfo（cell_src / module_src）
    flat_ys = OUT / "probe_flat.ys"
    flat_js = OUT / "probe_flat.json"
    flat_ys.write_text(
        'read_verilog "Lab_Bear2/samples/probe/probe.v"\nhierarchy -auto-top\nproc\nopt\n'
        f'flatten\nwrite_json "{flat_js.as_posix()}"\n', encoding="utf-8")
    r = run([YOSYS, "-q", "-s", flat_ys])
    check(r.returncode == 0, "yosys probe (flatten)", (r.stderr or r.stdout)[-300:])
    if r.returncode == 0:
        mp_flat, doc_flat = index("probe_flat", "Lab_Bear2/samples/probe/probe.v", flat_js,
                                  stage="flat")
        kinds = {e["kind"] for e in doc_flat.get("entries", [])}
        check("ScopeinfoCell" in kinds and "ScopeinfoModule" in kinds,
              "flatten: scopeinfo cell_src / module_src imported", str(sorted(kinds)))
        scope_entries = [e for e in doc_flat.get("entries", []) if e["kind"] == "ScopeinfoCell"]
        check(any("u_cnt_a" in (e["subject"]["name"] + e["subject"]["hdlname"])
                  for e in scope_entries),
              "flatten: instance identity preserved", str(scope_entries[:1]))
        if counter:
            r = run([EXE, "module", mp_flat, counter, "--json"])
            try:
                mod_flat = json.loads(r.stdout or "{}")
            except json.JSONDecodeError:
                mod_flat = {}
            check(sorted(mod_flat.get("paths", [])) == ["probe/u_cnt_a", "probe/u_cnt_b"],
                  "flatten: $scopeinfo yields instance paths", str(mod_flat))

    # P3-4：模块实例路径（同一模块两次实例化 → 两条路径并存）
    mp_probe = maps["probe"][0]
    r = run([EXE, "module", mp_probe, "probe", "--json"])
    try:
        mod = json.loads(r.stdout or "{}")
    except json.JSONDecodeError:
        mod = {}
    check(r.returncode == 0 and mod.get("paths") == ["probe"], "module: root path", str(mod))
    if counter:
        r = run([EXE, "module", mp_probe, counter, "--json"])
        try:
            mod = json.loads(r.stdout or "{}")
        except json.JSONDecodeError:
            mod = {}
        check(r.returncode == 0
              and sorted(mod.get("paths", [])) == ["probe/u_cnt_a", "probe/u_cnt_b"]
              and mod.get("ambiguous") is True,
              "module: both instantiation paths kept (ambiguous)", str(mod))
        check(mod.get("hdlname") == "counter", "module: hdlname exposes 'counter'", str(mod.get("hdlname")))

    # P3-5：--no-bits 关闭位级索引，span 表不受影响
    r = run([EXE, "index", OUT / "probe.json", "--source",
             "Lab_Bear2/samples/probe/probe.v", "--no-bits", "--json"])
    try:
        d = json.loads(r.stdout or "{}")
    except json.JSONDecodeError:
        d = {}
    check(r.returncode == 0 and not d.get("bits") and not d.get("nets")
          and d.get("emit_bits") is False and len(d.get("entries", [])) > 0,
          "index --no-bits drops bit index but keeps spans", str(d.get("stats")))

    # P1：多文件工程（两个源文件，span 各自落在正确文件里）
    leaf = (HERE / "tests" / "fixtures" / "mf_leaf.v").as_posix()
    host = (HERE / "tests" / "fixtures" / "mf_top.v").as_posix()
    mf_ys = OUT / "multifile.ys"
    mf_js = OUT / "multifile.json"
    mf_ys.write_text(
        f'read_verilog "{leaf}"\nread_verilog "{host}"\nhierarchy -auto-top\nproc\nopt\n'
        f'write_json "{mf_js.as_posix()}"\n', encoding="utf-8")
    r = run([YOSYS, "-q", "-s", mf_ys])
    check(r.returncode == 0, "yosys multifile", (r.stderr or r.stdout)[-300:])
    if r.returncode == 0:
        mp_mf = OUT / "multifile.map.json"
        r = run([EXE, "index", mf_js, "--source", leaf, "--source", host,
                 "--out", mp_mf, "--strict"])
        check(r.returncode == 0, "index multifile --strict", (r.stderr or r.stdout)[-400:])
        doc = json.loads(mp_mf.read_text(encoding="utf-8"))
        files = {e.get("file") for e in doc["entries"]}
        check(len(files) == 2, "multifile: spans from both files", str(sorted(files)))
        check(doc["stats"]["path_mismatch"] == 0, "multifile: no path mismatch",
              str(doc["stats"]))
        check(len(doc.get("sources", [])) == 2, "multifile: both sources recorded",
              str(doc.get("sources"))[:120])
        rc, hits = node(mp_mf, "cell:u_leaf")
        check(rc == 0 and hits and "u_leaf" in hits[0]["slice"],
              "multifile: instance slice from host file", str(hits[:1]))
        target = next((e for e in doc["entries"]
                       if e["subject"]["name"] == "leaf" and e["kind"] == "ModuleHeader"), None)
        check(target is not None, "multifile: leaf module header entry")
        if target:
            r = run([EXE, "at", mp_mf, "--offset", str(target["start"]),
                     "--file", target["file"], "--json"])
            try:
                hits = json.loads(r.stdout or "[]")
            except json.JSONDecodeError:
                hits = []
            check(r.returncode == 0 and any(h["name"] == "leaf" for h in hits),
                  "multifile: at --file resolves inside that file", (r.stdout or "")[:160])
            other = next(f for f in files if f != target["file"])
            r = run([EXE, "at", mp_mf, "--offset", str(target["start"]),
                     "--file", other, "--json"])
            try:
                hits = json.loads(r.stdout or "[]")
            except json.JSONDecodeError:
                hits = []
            check(all(h.get("file") == other for h in hits),
                  "multifile: at --file never returns spans from another file",
                  str(hits[:1]))

    # P1：MappingId 版本化（同输入稳定、换 pipeline 必变）
    def mapping_id(extra):
        r = run([EXE, "index", OUT / "probe.json", "--source",
                 "Lab_Bear2/samples/probe/probe.v", "--json"] + extra)
        try:
            return r.returncode, json.loads(r.stdout or "{}").get("mapping_id")
        except json.JSONDecodeError:
            return r.returncode, None

    rc1, id1 = mapping_id(["--passes", "proc,opt"])
    rc2, id2 = mapping_id(["--passes", "proc,opt"])
    rc3, id3 = mapping_id(["--passes", "proc,opt,flatten"])
    check(rc1 == 0 and id1 and id1 == id2, "mapping id: stable for identical inputs",
          f"{id1} vs {id2}")
    check(rc3 == 0 and id1 and id3 and id1 != id3, "mapping id: changes with pipeline",
          f"{id1} vs {id3}")

    # P1：bit 预算自动降级
    r = run([EXE, "index", OUT / "probe.json", "--source",
             "Lab_Bear2/samples/probe/probe.v", "--bit-budget", "1", "--json"])
    try:
        d = json.loads(r.stdout or "{}")
    except json.JSONDecodeError:
        d = {}
    check(r.returncode == 0 and d.get("bits_auto_skipped") is True and not d.get("bits"),
          "bit budget: auto-skips bit index and records the reason",
          str(d.get("stats")))

    # 反向查询往返：每个 span 起点都能找回自己
    mp_probe = maps["probe"][0]
    r = run([EXE, "at", mp_probe, "--line", "27", "--col", "25", "--json"])
    try:
        line_hits = json.loads(r.stdout or "[]")
    except json.JSONDecodeError:
        line_hits = []
    check(r.returncode == 0 and line_hits, "at --line/--col resolves (map has no source bytes)",
          (r.stderr or "")[-200:])

    for name in ("probe", "multi", "utf8"):
        mp, doc, _ = maps[name]
        starts = sorted({e["start"] for e in doc["entries"]})[:200]
        misses = []
        for off in starts:
            rc, hits = at(mp, off)
            want = {key_of(e) for e in doc["entries"] if e["start"] == off}
            got = {f'{h["module"]}|{h["object_kind"]}|{h["name"]}' for h in hits}
            if not want & got:
                misses.append((off, sorted(want)[:2], sorted(got)[:2]))
        check(not misses, f"{name}: offset roundtrip ({len(starts)} starts)", str(misses[:3]))

    # BOM：前端拒收，索引也必须显式拒绝而不是算错偏移
    bom_src = OUT / "bom.v"
    body = (HERE / "tests" / "fixtures" / "utf8.v").read_bytes()
    bom_src.write_bytes(b"\xef\xbb\xbf" + body)
    r = run([EXE, "index", OUT / "utf8.json", "--source", bom_src.as_posix()])
    check(r.returncode == 2 and "BOM" in (r.stderr + r.stdout),
          "bom: rejected with explicit diagnostic", (r.stderr or r.stdout)[-200:])

    print()
    if FAILS:
        print(f"FAILED: {len(FAILS)} check(s)")
        for f in FAILS:
            print("  -", f)
        return 1
    print("PASSED: all rtl-sync checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())
