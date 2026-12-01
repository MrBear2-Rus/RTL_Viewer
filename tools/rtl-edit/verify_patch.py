
#!/usr/bin/env python3
"""补丁生成回归：P0/P1 候选、共享单元只改一处、坏表达式被 check 拒绝。"""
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
sys.path.insert(0, str(HERE))
import edit_harness as harness  # noqa: E402
import patch as patch_impl  # noqa: E402
ENGINE_TESTS = HERE.parent / "rtl-engine" / "tests"
ENGINE = Path(os.environ.get("RTL_ENGINE")
              or (ROOT / "build-local" / "rtl-engine"
                  / ("rtl-engine.exe" if sys.platform == "win32" else "rtl-engine")))
RTL_SYNC = Path(os.environ.get("RTL_SYNC")
                or (ROOT / "build-local" / "rtl-sync"
                    / ("rtl-sync.exe" if sys.platform == "win32" else "rtl-sync")))
PATCH = HERE / "patch.py"
FAILS = []


def check(cond, what, detail=""):
    print(("ok   " if cond else "FAIL ") + what + ("" if cond or not detail else f"  <{detail}>"))
    if not cond:
        FAILS.append(what)


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace")


def prepare(fixture: Path, top: str, work: Path):
    net, ast, mp = work / (fixture.stem + ".net.json"), work / (fixture.stem + ".ast.json"), \
        work / (fixture.stem + ".map.json")
    for cmd, label in (
        ([ENGINE, fixture, top, net], "netlist"),
        ([ENGINE, "--astmap", fixture, top, ast], "astmap"),
        ([RTL_SYNC, "index", net, "--source", fixture, "--out", mp, "--strict"], "index"),
    ):
        r = run(cmd)
        check(r.returncode == 0, f"{fixture.name}: {label}", (r.stderr or r.stdout)[-200:])
    return net, ast, mp


def cell_of(net_path, type_name):
    doc = json.loads(Path(net_path).read_text(encoding="utf-8"))
    names = [n for mod in doc.get("modules", {}).values()
             for n, c in mod.get("cells", {}).items() if c.get("type") == type_name]
    return names[0] if names else None


def patch(fixture, net, ast, mp, work, extra, tag):
    out = work / tag
    cmd = [sys.executable, "-X", "utf8", PATCH, "--source", fixture,
           "--netlist", net, "--astmap", ast, "--map", mp, "--workdir", out] + extra
    r = run(cmd)
    doc = json.loads((out / "patch_result.json").read_text(encoding="utf-8")) \
        if (out / "patch_result.json").exists() else {}
    return r.returncode, doc, (r.stdout or "") + (r.stderr or "")


def main():
    work = Path(tempfile.mkdtemp(prefix="patch-"))
    print(f"workdir: {work}")

    # ---- shared.v：P0/P1 都只动 z 那一行，y 原样
    shared = HERE / "tests" / "shared.v"
    net, ast, mp = prepare(shared, "top", work)
    cell = cell_of(net, "$add")
    check(bool(cell), "shared: $add exists", str(cell))
    if cell:
        shared_before = shared.read_bytes()
        rc, doc, text = patch(shared, net, ast, mp, work,
                              ["--intent", "replace-op", "--cell", cell, "--new-op", "-"], "shared")
        shared_doc = doc
        check(shared.read_bytes() == shared_before,
              "shared: source file untouched by candidate generation")
        check(rc == 0, "shared: patch accepted", text[-400:])
        ids = {c["id"]: c for c in doc.get("candidates", [])}
        check(ids.get("P0", {}).get("accepted") is True, "shared: P0 accepted", str(ids.get("P0")))
        check(ids.get("P1", {}).get("accepted") is True, "shared: P1 accepted", str(ids.get("P1")))
        p0_val = (ids.get("P0") or {}).get("validation") or {}
        check(p0_val.get("checked") is True, "shared: P0 gate ran", str(p0_val.get("reason")))
        check(p0_val.get("intent_ok") is True, "shared: P0 matches graph intent", str(p0_val))
        check(p0_val.get("frame_ok") is True, "shared: P0 keeps y (frame)", str(p0_val))
        check(p0_val.get("frame") == ["y"], "shared: frame inferred as [y]", str(p0_val.get("frame")))
        patched = Path(ids.get("P0", {}).get("file", "")).read_text(encoding="utf-8") \
            if ids.get("P0", {}).get("file") else ""
        check("z = a - b" in patched, "shared: z became a - b", patched)
        check("y = a + b" in patched, "shared: y untouched", patched)
        # diff 必须落在目标语句内
        statement = (doc.get("target") or {}).get("statement") or {}
        original = shared.read_bytes()
        new = Path(ids["P0"]["file"]).read_bytes() if ids.get("P0", {}).get("file") else b""
        first = next((i for i, (a, b) in enumerate(zip(original, new)) if a != b), None)
        check(first is not None and statement.get("start", 0) <= first < statement.get("end", 0),
              "shared: P0 diff lies inside the target statement",
              f"diff@{first} stmt={statement.get('start')}..{statement.get('end')}")

    # ---- 反例：语法合法但把 y 也改掉 → frame 门必须拒绝
    if cell:
        greedy = work / "greedy.v"
        text = shared.read_text(encoding="utf-8")
        greedy.write_text(text.replace("y = a + b", "y = a - b"), encoding="utf-8")
        val = harness.validate_patch(shared, greedy, net, "top", "z", ["y"], None,
                                     work / "greedy_val")
        check(val.get("checked") is True and val.get("frame_ok") is False,
              "shared: gate rejects a patch that also changes y",
              str({k: val.get(k) for k in ("checked", "intent_ok", "frame_ok")}))

    # The operator token follows a long multibyte comment containing a decoy '+'.
    long_expr = work / "long_expr.v"
    comment = "中文 + " + "x" * 260
    long_expr.write_text(f"module m(input [3:0] a, b, output [3:0] y); "
                         f"assign y = a /* {comment} */ + b; endmodule\n", encoding="utf-8")
    lnet, last, lmap = prepare(long_expr, "m", work)
    long_cell = cell_of(lnet, "$add")
    if long_cell:
        rc, doc, text = patch(long_expr, lnet, last, lmap, work,
                              ["--intent", "replace-op", "--cell", long_cell, "--new-op", "-"],
                              "long_utf8")
        p0 = next((c for c in doc.get("candidates", []) if c.get("id") == "P0"), {})
        patched = Path(p0["file"]).read_text(encoding="utf-8") if p0.get("file") else ""
        check(rc == 0 and f"a /* {comment} */ - b" in patched,
              "long UTF-8 comment: only real operator changed", text[-300:])
    else:
        check(False, "long UTF-8 comment: add cell exists")

    # A signed shifted value and nonzero indices expose reversed or unsigned references.
    for name, bounds in (("descending", "8:5"), ("ascending", "5:8")):
        vector = work / (name + ".v")
        vector.write_text(f"module m(input signed [{bounds}] a, output signed [{bounds}] y); "
                          "assign y = a; endmodule\n", encoding="utf-8")
        vnet, vast, vmap = prepare(vector, "m", work)
        rc, doc, text = patch(vector, vnet, vast, vmap, work,
                              ["--intent", "rewire", "--signal", "y", "--new-expr", "a >>> 1"],
                              name + "_signed")
        check(rc == 0 and any(c.get("accepted") for c in doc.get("candidates", [])),
              f"{name}: signed offset reference proves arithmetic shift", text[-400:])

    # ---- bitselect.v：rewire 的 rvalue 替换
    bit = ENGINE_TESTS / "bitselect.v"
    net, ast, mp = prepare(bit, "m", work)
    stale_ast = work / "stale.ast.json"
    stale_doc = json.loads(ast.read_text(encoding="utf-8"))
    stale_doc["source_sha1"] = "0" * 40
    stale_ast.write_text(json.dumps(stale_doc), encoding="utf-8")
    rc, doc, text = patch(bit, net, stale_ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a[2:1]"],
                          "stale_ast")
    check(rc == 4 and not doc, "stale AST is rejected before patch generation", text[-300:])
    wrong_net = work / "wrong.net.json"
    wrong_net.write_bytes(net.read_bytes() + b" ")
    rc, doc, text = patch(bit, wrong_net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a[2:1]"],
                          "stale_net")
    check(rc == 4 and not doc, "stale netlist is rejected before patch generation", text[-300:])
    rc, doc, text = patch(bit, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a[2:1]",
                           "--site", "-1"], "bad_site")
    check(rc == 2 and not doc, "negative site is rejected", text[-300:])
    rc, doc, text = patch(bit, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a[2:1]",
                           "--no-validate"], "preview_only")
    check(rc == 5 and not any(c.get("accepted") for c in doc.get("candidates", [])),
          "disabled validation cannot authorize a candidate", text[-300:])
    rc, doc, text = patch(bit, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a[2:1]"],
                          "bitselect")
    check(rc == 0, "bitselect: patch accepted", text[-300:])
    cands = doc.get("candidates", [])
    if cands and cands[0].get("file"):
        patched = Path(cands[0]["file"]).read_text(encoding="utf-8")
        check("assign y[1:0] = ~a[2:1];" in patched,
              "bitselect: selector preserved in patch", patched)
        val = cands[0].get("validation") or {}
        check(val.get("checked") is True and val.get("intent_ok") is True,
              "bitselect: gate sees the target changed",
              f"checked={val.get('checked')} intent_ok={val.get('intent_ok')} mode={val.get('intent_mode')}")
        check(str(val.get("intent_mode", "")).startswith("matches-reference"),
              "bitselect: rewire now uses the strong reference model",
              str(val.get("intent_mode")))
        # 反向：把参考表达式写成原文 a[2:1]，补丁是 ~a[2:1] → 必须判不一致
        val2 = harness.validate_patch(bit, Path(cands[0]["file"]), net, "m", "y", [], None,
                                      work / "wrong_expr", reference_expr="a[2:1]")
        check(val2.get("checked") is True and val2.get("intent_ok") is False,
              "bitselect: wrong reference expression is rejected",
              str({k: val2.get(k) for k in ("checked", "intent_ok")}))

    # ---- ifelse.v：--site 选择后替换
    iff = ENGINE_TESTS / "ifelse.v"
    net, ast, mp = prepare(iff, "m", work)
    rc, doc, text = patch(iff, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--site", "0",
                           "--new-expr", "a ^ b"], "ifelse")
    check(rc == 0 and any(c.get("accepted") for c in doc.get("candidates", [])),
          "ifelse: branch-preserving reference authorizes patch", text[-300:])
    cands = doc.get("candidates", [])
    if cands and cands[0].get("file"):
        patched = Path(cands[0]["file"]).read_text(encoding="utf-8")
        check("y <= a ^ b;" in patched, "ifelse: statement rewritten", patched)
        val = cands[0].get("validation") or {}
        check(val.get("checked") is True and val.get("intent_ok") is True,
              "ifelse: structural check confirms the patched expression", str(val)[:300])
        check(val.get("intent_mode") == "matches-reference",
              "ifelse: edit is proven against the branch-preserving reference",
              str(val.get("intent_mode")))
        check((val.get("proof") or {}).get("mode") == "induction",
              "ifelse: induction is the accepting proof", str(val.get("proof")))

    # ---- multi.v：$mux 落不到运算符 → 4
    multi = HERE.parent / "rtl-sync" / "tests" / "fixtures" / "multi.v"
    net, ast, mp = prepare(multi, "m", work)
    mux = cell_of(net, "$mux")
    if mux:
        rc, doc, text = patch(multi, net, ast, mp, work,
                              ["--intent", "replace-op", "--cell", mux, "--new-op", "|"], "multi")
        check(rc == 4, "multi: $mux refused before patching", text[-200:])

    # ---- seq.v：时序双输出，只改 y，frame=z 必须由有界时序等价证明
    seq = HERE / "tests" / "seq.v"
    net, ast, mp = prepare(seq, "top", work)
    rc, doc, text = patch(seq, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--site", "0",
                           "--new-expr", "a ^ b"], "seq")
    check(rc == 0 and any(c.get("accepted") for c in doc.get("candidates", [])),
          "seq: reference + induction authorizes the clocked patch", text[-300:])
    seq_cands = doc.get("candidates", [])
    if seq_cands and seq_cands[0].get("file"):
        val = seq_cands[0].get("validation") or {}
        check(val.get("checked") is True and val.get("sequential") is True,
              "seq: sequential equivalence ran", str(val)[:300])
        check(val.get("frame") == ["z"], "seq: frame inferred as [z]", str(val.get("frame")))
        check(val.get("frame_ok") is True, "seq: frame z preserved",
              str(val.get("frame_ok")))
        check(val.get("intent_mode") == "matches-reference",
              "seq: clocked edit uses the reference model", str(val.get("intent_mode")))
        proof = val.get("proof") or {}
        check(proof.get("mode") == "induction" and proof.get("status") == "proved",
              "seq: induction is the accepting proof", str(proof))
        # 反例：把 z 也改掉 → 时序 frame 必须拒绝
        greedy = work / "seq_greedy.v"
        text_src = seq.read_text(encoding="utf-8")
        greedy.write_text(text_src.replace("z <= a - b", "z <= a ^ b"), encoding="utf-8")
        val2 = harness.validate_patch(seq, greedy, net, "top", "y", ["z"], None,
                                      work / "seq_greedy_val")
        check(val2.get("checked") is True and val2.get("frame_ok") is False,
              "seq: gate rejects a patch that also changes z",
              str({k: val2.get(k) for k in ("checked", "sequential", "frame_ok")}))

    # ---- 坏表达式：语法错误必须被 check 拒绝（rc 5）
    if cands is not None:
        net, ast, mp = prepare(bit, "m", work)
        bit_before = bit.read_bytes()
        rc, doc, text = patch(bit, net, ast, mp, work,
                              ["--intent", "rewire", "--signal", "y",
                               "--new-expr", "a +"], "bad")
        check(bit.read_bytes() == bit_before,
              "bad expr: rejected candidate leaves the source untouched")
        check(rc == 5, "bad expr: all candidates rejected", text[-300:])


    # ---- M3：部分位保持域
    fixture = HERE / "tests" / "partial.v"
    net, ast, mp = prepare(fixture, "m", work)
    rc, doc, text = patch(fixture, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--bit-range", "1:0",
                           "--bits", "1:0", "--new-expr", "~a[1:0]", "--module", "m",
                           "--top", "m"], "partial")
    check(rc == 0 and any(c.get("accepted") for c in doc.get("candidates", [])),
          "partial: selected bits patch accepted", text[-300:])
    cand = next((c for c in doc.get("candidates", []) if c.get("accepted")), {})
    check(cand.get("scope_ok") is True and (cand.get("remap") or {}).get("ok") is True,
          "partial: scope and remap checks passed", str(cand.get("scope")))
    check((cand.get("validation") or {}).get("proof", {}).get("mode") == "combinational",
          "partial: proof record marks combinational", str(cand.get("validation")))

    malicious = work / "partial_both_bits.v"
    original = fixture.read_text(encoding="utf-8")
    malicious.write_text(original.replace("assign y[1:0] = a[1:0];", "assign y[1:0] = ~a[1:0];")
                         .replace("assign y[3:2] = b[3:2];", "assign y[3:2] = ~b[3:2];"),
                         encoding="utf-8")
    v = harness.validate_patch(fixture, malicious, net, "m", "y", [], None,
                               work / "partial_bad_val",
                               reference_expr="~a[1:0]", target_bits=(1, 0))
    check(v.get("checked") is True and v.get("intent_ok") is False,
          "partial: unselected bits are protected by the reference", str(v)[:400])

    # ---- M3：第三拍以后才出现的差异必须被归纳拒绝
    fixture = HERE / "tests" / "seq3.v"
    net, ast, mp = prepare(fixture, "top", work)
    rc, doc, text = patch(fixture, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "x2",
                           "--module", "top", "--top", "top"], "seq3")
    check(rc == 0 and any(c.get("accepted") for c in doc.get("candidates", [])),
          "seq3: explicit intent is accepted with induction", text[-300:])
    val = (doc.get("candidates") or [{}])[0].get("validation") or {}
    check((val.get("proof") or {}).get("mode") == "induction" and
          (val.get("proof") or {}).get("status") == "proved",
          "seq3: induction proves the declared intent", str(val.get("proof")))

    # 第三拍反例：候选改 x2，但意图参考是 x3 → 归纳必须给出反例
    src = fixture.read_text(encoding="utf-8")
    candidate = work / "seq3_wrong.v"
    candidate.write_text(src.replace("y <= x3", "y <= x2"), encoding="utf-8")
    src_bytes = fixture.read_bytes()
    x3_at = src_bytes.index(b"x3", src_bytes.index(b"y <= x3"))
    ref_span = (x3_at, x3_at + 2)
    v = harness.validate_patch(fixture, candidate, net, "top", "y", [], None,
                               work / "seq3_wrong_val",
                               reference_expr="x3", reference_span=ref_span,
                               sequential={"clock": "clk", "edge": "posedge"})
    check(v.get("checked") is True and v.get("intent_ok") is False,
          "seq3: third-cycle difference is rejected by induction", str(v)[:400])

    # 错分支反例：参考改第一分支，候选改第二分支
    iff_path = ENGINE_TESTS / "ifelse.v"
    iff_src = iff_path.read_text(encoding="utf-8")
    wrong_branch = work / "ifelse_wrong_branch.v"
    wrong_branch.write_text(iff_src.replace("y <= b;", "y <= a ^ b;"), encoding="utf-8")
    iff_bytes = iff_path.read_bytes()
    first_a = iff_bytes.index(b"y <= a;") + len(b"y <= ")
    ref_span2 = (first_a, first_a + 1)
    v2 = harness.validate_patch(ENGINE_TESTS / "ifelse.v", wrong_branch,
                                prepare(ENGINE_TESTS / "ifelse.v", "m", work)[0],
                                "m", "y", [], None, work / "ifelse_branch_val",
                                reference_expr="a ^ b", reference_span=ref_span2,
                                sequential={"clock": "clk", "edge": "posedge"})
    check(v2.get("checked") is True and v2.get("intent_ok") is False,
          "ifelse: wrong branch is rejected by the reference", str(v2)[:400])


    # ---- M3：内部信号的可观察域
    fixture = HERE / "tests" / "internal.v"
    net, ast, mp = prepare(fixture, "m", work)
    rc, doc, text = patch(fixture, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "t", "--new-expr", "a | b",
                           "--module", "m", "--observable", "y", "--top", "m"], "internal")
    check(rc == 0 and any(c.get("accepted") for c in doc.get("candidates", [])),
          "internal: observable domain authorizes the edit", text[-300:])
    rc, doc, text = patch(fixture, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "t", "--new-expr", "a | b",
                           "--module", "m", "--top", "m"], "internal_noobs")
    check(rc == 4 and not doc,
          "internal: edit without observable domain is refused", text[-200:])

    # ---- M3：scope 越界与 remap 失败（直接调用门禁辅助）
    check(patch_impl.scope_within([(10, 12, "x")], (10, 12)) is True,
          "scope: edit inside the statement is allowed")
    check(patch_impl.scope_within([(9, 12, "x")], (10, 12)) is False,
          "scope: edit crossing the statement boundary is rejected")
    bad_source = work / "remap_bad.v"
    bad_source.write_text("module broken( ;\n", encoding="utf-8")
    remap = patch_impl.remap_check(bad_source, "m", work, "y", [], True, "bad")
    check(remap.get("ok") is False,
          "remap: invalid rebuilt source is rejected", str(remap))

    # ---- M3：参考模型构建失败
    fixture = ENGINE_TESTS / "fixtures" / "assign.v"
    net, ast, mp = prepare(fixture, "m", work)
    v = harness.validate_patch(fixture, fixture, net, "m", "y", [], None,
                               work / "ref_build_bad", reference_expr="a +")
    check(v.get("checked") is False and "reference model build failed" in v.get("reason", ""),
          "reference: build failure is recorded, not accepted", str(v)[:300])

    # ---- M3：反例 witness 落盘
    check(bool((v2.get("proof") or {}).get("witness")),
          "witness: wrong-branch counterexample is retained",
          str((v2.get("proof") or {}).get("witness"))[:200])


    # ---- M3：复位分支、异步复位、非零初态
    fixture = HERE / "tests" / "sync_reset.v"
    net, ast, mp = prepare(fixture, "top", work)
    rc, doc, text = patch(fixture, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a",
                           "--site", "0"], "sync_reset_branch")
    check(rc == 4 and "reset branch" in text,
          "sync reset: reset branch cannot be rewired", text[-200:])
    rc, doc, text = patch(fixture, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a",
                           "--site", "1"], "sync_reset_else")
    check(rc == 0 and any(c.get("accepted") for c in doc.get("candidates", [])),
          "sync reset: else branch is accepted with induction", text[-300:])
    val = (doc.get("candidates") or [{}])[0].get("validation") or {}
    check((val.get("proof") or {}).get("mode") == "induction" and
          (val.get("proof") or {}).get("status") == "proved",
          "sync reset: reset behavior is preserved in the reference", str(val.get("proof")))

    fixture = HERE / "tests" / "reset.v"
    net, ast, mp = prepare(fixture, "top", work)
    rc, doc, text = patch(fixture, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a",
                           "--site", "1"], "async_reset")
    val = (doc.get("candidates") or [{}])[0].get("validation") or {}
    check(rc == 5 and val.get("checked") is False and "$adff" in val.get("reason", ""),
          "async reset: unsupported FF is reported, not accepted", str(val)[:300])

    fixture = HERE / "tests" / "init_nonzero.v"
    net, ast, mp = prepare(fixture, "top", work)
    rc, doc, text = patch(fixture, net, ast, mp, work,
                          ["--intent", "rewire", "--signal", "y", "--new-expr", "~a",
                           "--site", "1"], "nonzero_init")
    val = (doc.get("candidates") or [{}])[0].get("validation") or {}
    check(rc == 5 and "non-zero initial state" in val.get("reason", ""),
          "non-zero init: induction model refuses the design", str(val)[:300])

    # 只改复位行为的候选：参考固定在 else 分支 → 必须给反例
    src = fixture.read_text(encoding="utf-8")
    sync_path = HERE / "tests" / "sync_reset.v"
    sync_src = sync_path.read_text(encoding="utf-8")
    wrong_reset = work / "wrong_reset.v"
    wrong_reset.write_text(sync_src.replace("y <= 1'b0;", "y <= 1'b1;"), encoding="utf-8")
    sync_bytes = sync_path.read_bytes()
    else_pos = sync_bytes.index(b"y <= a;") + len(b"y <= ")
    v = harness.validate_patch(HERE / "tests" / "sync_reset.v", wrong_reset,
                               prepare(HERE / "tests" / "sync_reset.v", "top", work)[0],
                               "top", "y", [], None, work / "wrong_reset_val",
                               reference_expr="a",
                               reference_span=(else_pos, else_pos + 1),
                               sequential={"clock": "clk", "edge": "posedge"})
    check(v.get("checked") is True and v.get("intent_ok") is False,
          "reset: only-reset-change candidate is rejected", str(v)[:400])

    # 算子签名记录
    shared_vals = [c.get("validation") or {} for c in (shared_doc.get("candidates", [])
                   if "shared_doc" in locals() else []) if c.get("accepted")]
    check(any((val.get("operator") or {}).get("ok") is True for val in shared_vals),
          "operator: ports/widths/signed are recorded", str(shared_vals[:1])[:300])

    print()
    if FAILS:
        print(f"FAILED: {len(FAILS)} check(s)")
        for f in FAILS:
            print("  -", f)
        return 1
    print("PASSED: patch (P0/P1, shared-unit isolation, bad-expr rejection)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
