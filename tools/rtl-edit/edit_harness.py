
#!/usr/bin/env python3
"""S2 编辑提升的研究门：源码补丁 vs 图级改网表，用 miter/SAT 分别验证"目标"与"保持域"。

设计立场（与 docs/engineering/pilot 一致）：
  * 单元被 opt_merge 合并后，一个 span 可能代表多个源表达式——多候选必须显式消歧，不猜。
  * 只改共享单元、只验目标输出，会破坏未选输出——所以"保持域"必须独立证明。
  * 本工具不宣称能自动提升任意编辑；它只对受控的运算符替换做端到端检查，失败即拒绝。

用法：
  python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/edit_harness.py \
      --source tests/shared.v --netlist out/shared.json \
      --cell '$add$shared.v:2$1' --from + --to - --new-type $sub \
      --target y --frame z [--site N] [--workdir out/run1]

退出码：0 = 全部门禁符合预期；2 = 输入/补丁错误；3 = 需要消歧或无 span；
        4 = 门禁未被复现（例如图级改网表竟然保持了 frame，说明用例失效）。
"""
import argparse
import json
import re
import shutil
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
YOSYS = Path(
    __import__("os").environ.get("SIGFLOW_YOSYS")
    or (ROOT / "external" / "fpga-tools" / "runtime" / "yosys" / "bin"
        / ("yosys.exe" if sys.platform == "win32" else "yosys"))
)
ENGINE = Path(
    __import__("os").environ.get("RTL_ENGINE")
    or (ROOT / "build-local" / "rtl-engine"
        / ("rtl-engine.exe" if sys.platform == "win32" else "rtl-engine"))
)
RTL_SYNC = Path(
    __import__("os").environ.get("RTL_SYNC")
    or (ROOT / "build-local" / "rtl-sync" / ("rtl-sync.exe" if sys.platform == "win32" else "rtl-sync"))
)


def run(cmd, cwd=None):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", cwd=str(cwd or ROOT))


def yosys(script_text, workdir, tag):
    script = Path(workdir) / f"{tag}.ys"
    script.write_text(script_text, encoding="utf-8")
    # 不能用 -q：sat 的 SUCCESS/FAIL 只写在日志里，门禁要解析它。
    r = run([YOSYS, "-s", script])
    return r.returncode == 0, (r.stdout or "") + (r.stderr or "")


def flat_json(source, alias, workdir, tag, include_dir=None):
    """读源码 → 摊平 → 重命名顶层 → 写 JSON（用于 miter 的两个实现）。"""
    inc = f'verilog_defaults -add -I{include_dir}\n' if include_dir else ""
    script = (f'{inc}read_verilog "{source}"\nhierarchy -auto-top\nproc\nopt\nflatten\n'
              f'rename -top {alias}\nwrite_json "{(Path(workdir) / (tag + ".json")).as_posix()}"\n')
    ok, log = yosys(script, workdir, tag)
    return ok, Path(workdir) / f"{tag}.json", log


def flat_from_json(netlist_json, alias, workdir, tag):
    script = (f'read_json "{Path(netlist_json).as_posix()}"\nhierarchy -auto-top\n'
              f'opt\nflatten\nrename -top {alias}\n'
              f'write_json "{(Path(workdir) / (tag + ".json")).as_posix()}"\n')
    ok, log = yosys(script, workdir, tag)
    return ok, Path(workdir) / f"{tag}.json", log


def prove(a_json, a_mod, b_json, b_mod, expr, workdir, tag):
    """miter(a,b) 后证明 expr == 1（cmp_x=1 表示相等）。

    返回 (status, log)，status ∈ proved / counterexample / error。
    必须三态：Yosys 的 sat 在"证明失败"时仍返回 0；而导入失败（如 $dff 进
    组合 SAT）时也返回非零/ERROR——把 error 当成"目标变了"会放过错误补丁。
    """
    script = f"""design -reset
read_json "{Path(a_json).as_posix()}"
design -stash A
design -reset
read_json "{Path(b_json).as_posix()}"
design -stash B
design -reset
design -copy-from A {a_mod}
design -copy-from B {b_mod}
miter -equiv -flatten -make_outputs -make_outcmp {a_mod} {b_mod} miter
hierarchy -top miter
sat -timeout 20 -prove {expr} 1 -show-ports miter
"""
    ok, log = yosys(script, workdir, tag)
    if ok and "no model found: SUCCESS" in log:
        return "proved", log
    if ok and "model found: FAIL" in log:
        return "counterexample", log
    if "timeout" in log.lower() or "interrupted" in log.lower():
        return "timeout", log
    return "error", log


def prove_seq(a_json, a_mod, b_json, b_mod, expr, workdir, tag, cycles=2):
    """有界时序等价：miter + sat -seq N -set-init-zero（从全零初态比较 N 拍）。"""
    script = f"""design -reset
read_json "{Path(a_json).as_posix()}"
design -stash A
design -reset
read_json "{Path(b_json).as_posix()}"
design -stash B
design -reset
design -copy-from A {a_mod}
design -copy-from B {b_mod}
miter -equiv -flatten -make_outputs -make_outcmp {a_mod} {b_mod} miter
hierarchy -top miter
sat -timeout 20 -seq {cycles} -set-init-zero -prove {expr} 1 -show-ports miter
"""
    ok, log = yosys(script, workdir, tag)
    if ok and "no model found: SUCCESS" in log:
        return "proved", log
    if ok and "model found: FAIL" in log:
        return "counterexample", log
    return "error", log


SEQUENTIAL_TYPES = {
    "$dff", "$adff", "$sdff", "$dffe", "$adffe", "$sdffe",
    "$dlatch", "$adlatch", "$sr", "$ff",
}


def is_sequential(json_path):
    doc = json.loads(Path(json_path).read_text(encoding="utf-8"))
    return any(cell.get("type") in SEQUENTIAL_TYPES
               for module in doc.get("modules", {}).values()
               for cell in module.get("cells", {}).values())


def top_module(netlist):
    """没有被任何单元实例化的模块 = 顶层；多顶层时取第一个。"""
    modules = netlist.get("modules", {})
    used = {c.get("type") for m in modules.values() for c in m.get("cells", {}).values()}
    candidates = [name for name in modules if name not in used]
    return candidates[0] if candidates else next(iter(modules), "")



def prove_induct(a_json, a_mod, b_json, b_mod, expr, workdir, tag):
    """单时钟子集的无界归纳证明；不收敛/超时返回 error，不当作证明。"""
    script = f"""design -reset
read_json "{Path(a_json).as_posix()}"
design -stash A
design -reset
read_json "{Path(b_json).as_posix()}"
design -stash B
design -reset
design -copy-from A {a_mod}
design -copy-from B {b_mod}
miter -equiv -flatten -make_outputs -make_outcmp {a_mod} {b_mod} miter
hierarchy -top miter
sat -tempinduct -prove {expr} 1 -set-init-zero -show-ports miter
"""
    ok, log = yosys(script, workdir, tag)
    if "Induction step proven" in log and "SUCCESS" in log:
        return "proved", log
    if "model found" in log or "FAIL" in log:
        return "counterexample", log
    return "error", log


def has_nonzero_init(netlist):
    """检测设计中的非零初值；当前归纳模型只声明零初态，必须拒绝而不是误证。"""
    for module in netlist.get("modules", {}).values():
        for net in module.get("netnames", {}).values():
            init = str((net.get("attributes") or {}).get("init", ""))
            if "1" in init:
                return True
        for cell in module.get("cells", {}).values():
            params = cell.get("parameters") or {}
            for name, value in params.items():
                if "INIT" in name.upper() and "1" in str(value):
                    return True
    return False


def unsupported_sequential_cell(netlist):
    """SAT 模型不支持的时序单元（异步复位/置位、锁存器等）。"""
    unsupported = {"$adff", "$aldff", "$adffe", "$dffsr", "$dffsre", "$dlatch", "$dlatchsr"}
    for module in netlist.get("modules", {}).values():
        for cell in module.get("cells", {}).values():
            if cell.get("type") in unsupported:
                return cell.get("type")
    return ""

def module_outputs(netlist, top):
    ports = netlist.get("modules", {}).get(top, {}).get("ports", {})
    return [name for name, spec in ports.items() if spec.get("direction") == "output"]


def flat_json_inputs(sources, alias, workdir, tag):
    """多文件输入（用于 reference：原文件 + 引用它的包装模块）。"""
    lines = "".join(f'read_verilog "{Path(s).as_posix()}"\n' for s in sources)
    script = (f'{lines}hierarchy -auto-top\nproc\nopt\nflatten\nrename -top {alias}\n'
              f'write_json "{(Path(workdir) / (tag + ".json")).as_posix()}"\n')
    ok, log = yosys(script, workdir, tag)
    return ok, Path(workdir) / f"{tag}.json", log


def reference_source(netlist, top, target, expr, sequential=None, target_bits=None):
    """生成参考模块：实例化原顶层，目标输出改由 expr 驱动，其余输出保持原样。

    target_bits=(msb,lsb) 时只替换这些位，其余位取自原顶层输出（逐位保持域）。
    sequential={clock, edge} 时用同边沿的 always 块驱动目标（保持时序语义）。
    """
    seq_target = bool(sequential and sequential.get("clock"))
    ports = netlist.get("modules", {}).get(top, {}).get("ports", {})
    if target_bits is not None:
        spec = ports.get(target, {})
        width = len(spec.get("bits", []))
        if tuple(target_bits) == (width - 1, 0):
            target_bits = None   # 整段替换走原来的整信号路径
    decls, conns, extra = [], [], []
    for name, spec in ports.items():
        direction = spec.get("direction", "input")
        width = len(spec.get("bits", []))
        offset = spec.get("offset", 0)
        upto = spec.get("upto", 0)
        rng = ""
        if width > 1:
            msb = offset if upto else offset + width - 1
            lsb = offset + width - 1 if upto else offset
            rng = f"[{msb}:{lsb}] "
        signed = "signed " if spec.get("signed", 0) else ""
        if direction == "output" and name == target:
            partial = target_bits is not None and tuple(target_bits) != (width - 1, 0)
            if partial and seq_target:
                raise ValueError("partial sequential replacement is not supported")
            kind = "output reg" if seq_target and not partial else "output"
            decls.append(f"{kind} {signed}{rng}{name}")
            if partial:
                extra.append(f"wire {signed}{rng}{name}_orig;")
                conns.append(f".{name}({name}_orig)")
                msb_b, lsb_b = target_bits
                extra.append(f"assign {name}[{msb_b}:{lsb_b}] = {expr};")
                if msb_b < width - 1:
                    extra.append(f"assign {name}[{width - 1}:{msb_b + 1}] = "
                                 f"{name}_orig[{width - 1}:{msb_b + 1}];")
                if lsb_b > 0:
                    extra.append(f"assign {name}[{lsb_b - 1}:0] = {name}_orig[{lsb_b - 1}:0];")
            else:
                conns.append(f".{name}()")
        else:
            decls.append(f"{direction} {signed}{rng}{name}")
            conns.append(f".{name}({name})")
    if seq_target and target_bits is None:
        body = (f"always @({sequential.get('edge', 'posedge')} {sequential['clock']}) "
                f"{target} <= {expr};")
    elif target_bits is None:
        body = f"assign {target} = {expr};"
    else:
        body = "\n  ".join(extra)
    prefix = "\n  ".join(d for d in decls if d.startswith("wire "))
    module_ports = [d for d in decls if not d.startswith("wire ")]
    return (f"module sigflow_ref({', '.join(module_ports)});\n"
            f"  {prefix + chr(10) + '  ' if prefix else ''}{top} u_orig({', '.join(conns)});\n"
            f"  {body}\n"
            f"endmodule\n")


def validate_patch(source, patched, netlist_json, top, target, frames, naive_json, workdir,
                   reference_expr=None, sequential=None, structure_check=None, target_bits=None,
                   reference_span=None, observable=None):
    """对一个源码补丁跑 intent + frame 两道 miter。

    naive_json 给了 → 目标必须等于"图级改"模型；
    没给（如 rewire）→ 只证明"目标确实变了"，并把模式标为 changed。
    """
    workdir = Path(workdir)
    workdir.mkdir(parents=True, exist_ok=True)
    netlist = json.loads(Path(netlist_json).read_text(encoding="utf-8"))
    outputs = module_outputs(netlist, top)
    if target not in outputs and not observable:
        return {"checked": False,
                "reason": f"target {target!r} is not a top-level output; "
                          "internal edits need an explicit observable domain (--observable)"}
    include_dir = str(Path(source).parent)
    ok_gold, gold, log_gold = flat_json(source, "impl_gold", workdir, "gold", include_dir)
    ok_gate, gate, log_gate = flat_json(patched, "impl_src", workdir, "src", include_dir)
    if not (ok_gold and ok_gate):
        return {"checked": False, "reason": "flatten failed",
                "logs": {"gold": log_gold[-400:], "gate": log_gate[-400:]}}
    seq = is_sequential(gold) or is_sequential(gate)
    if seq and has_nonzero_init(netlist):
        return {"checked": False,
                "reason": "non-zero initial state is not supported by the induction model"}
    bad_cell = unsupported_sequential_cell(netlist)
    if seq and bad_cell:
        return {"checked": False,
                "reason": f"sequential cell {bad_cell} is not supported by the SAT model"}
    if seq and target_bits is not None:
        return {"checked": False,
                "reason": "partial-bit replacement is not supported for sequential logic"}
    if seq and reference_expr and not (sequential and sequential.get("clock")):
        return {"checked": False,
                "reason": "sequential reference needs a recognized clock "
                          "(always @(posedge clk) was not found)"}
    prover = prove_seq if seq else prove

    result = {"checked": True, "target": target, "frame": frames,
              "sequential": seq, "intent_ok": False, "frame_ok": True, "logs": {}}
    for name in frames:
        status, log = prover(gold, "impl_gold", gate, "impl_src", f"cmp_{name}",
                             workdir, f"frame_{name}")
        if status in ("error", "timeout"):
            return {"checked": False, "reason": f"frame proof {status} on {name}",
                    "logs": {"frame": log[-600:]}}
        if status == "counterexample":
            result["frame_ok"] = False
            result["logs"][f"frame_{name}"] = log[-600:]
        if seq:
            istatus, ilog = prove_induct(gold, "impl_gold", gate, "impl_src",
                                         f"cmp_{name}", workdir, f"induct_{name}")
            result["logs"][f"induct_{name}"] = ilog[-400:]
            if istatus != "proved":
                result["frame_ok"] = False
                result["logs"][f"frame_{name}"] = (
                    result["logs"].get(f"frame_{name}", "") +
                    f"\ninduction: {istatus}").strip()
    if structure_check is not None:
        # 顺序/控制流里的 rewire：没有可靠的模块级参考模型，
        # 改成"重跑 lift 读回补丁里的表达式"的结构检查（明确标注这一档）。
        result["intent_ok"] = bool(structure_check.get("ok"))
        result["intent_mode"] = "matches-structure"
        result["logs"]["structure"] = str(structure_check.get("detail", ""))[-600:]
    elif naive_json:
        ok_naive, naive, log_naive = flat_from_json(naive_json, "impl_naive", workdir, "naive")
        if not ok_naive:
            return {"checked": False, "reason": "naive flatten failed",
                    "logs": {"naive": log_naive[-400:]}}
        status, log = prover(naive, "impl_naive", gate, "impl_src", f"cmp_{target}",
                            workdir, "intent")
        if status == "error":
            return {"checked": False, "reason": "intent proof error",
                    "logs": {"intent": log[-600:]}}
        result["intent_ok"] = (status == "proved")
        result["intent_mode"] = "matches-graph-edit"
        if status == "counterexample":
            result["logs"]["intent"] = log[-600:]
        if seq:
            istatus, ilog = prove_induct(naive, "impl_naive", gate, "impl_src",
                                         f"cmp_{target}", workdir, "induct_intent")
            result["logs"]["induct_intent"] = ilog[-400:]
            result["intent_ok"] = result["intent_ok"] and istatus == "proved"
            result["proof_status"] = istatus
    elif reference_expr:
        intent_signals = [target] if target in outputs else list(observable or [])
        if reference_span is not None:
            data = Path(source).read_bytes()
            s, e = reference_span
            if not (0 <= s < e <= len(data)):
                return {"checked": False, "reason": "reference span is out of range"}
            ref = workdir / "reference_site.v"
            ref.write_bytes(data[:s] + reference_expr.encode("utf-8") + data[e:])
            ok_ref, ref_json, log_ref = flat_json(ref, "impl_ref", workdir, "ref", include_dir)
        else:
            ref = workdir / "reference.v"
            ref.write_text(reference_source(netlist, top, target, reference_expr, sequential,
                                            target_bits), encoding="utf-8")
            ok_ref, ref_json, log_ref = flat_json_inputs([source, ref], "impl_ref", workdir, "ref")
        if ok_ref:
            proven = True
            details = {}
            for sig in intent_signals:
                status, log = prover(ref_json, "impl_ref", gate, "impl_src",
                                     f"cmp_{sig}", workdir, f"intent_ref_{sig}")
                if status in ("error", "timeout"):
                    return {"checked": False, "reason": f"reference proof {status} on {sig}",
                            "logs": {"intent": log[-600:]}}
                sig_ok = (status == "proved")
                if seq:
                    istatus, ilog = prove_induct(ref_json, "impl_ref", gate, "impl_src",
                                                 f"cmp_{sig}", workdir, f"induct_intent_{sig}")
                    details[sig] = {"bounded": status, "induction": istatus}
                    sig_ok = sig_ok and istatus == "proved"
                else:
                    details[sig] = {"combinational": status}
                if not sig_ok:
                    proven = False
                    details[sig]["log"] = log[-400:]
            result["intent_ok"] = proven
            result["intent_mode"] = "matches-reference"
            result["intent_signals"] = intent_signals
            if not proven:
                result["logs"]["intent"] = json.dumps(details, ensure_ascii=False)[:800]
        else:
            return {"checked": False, "reason": "reference model build failed",
                    "logs": {"reference": log_ref[-600:]}}
    else:
        # 没有参考模型：只有拿到反例才算"目标确实变了"。
        status, log = prover(gold, "impl_gold", gate, "impl_src", f"cmp_{target}",
                            workdir, "intent")
        if status == "error":
            return {"checked": False, "reason": "intent proof error",
                    "logs": {"intent": log[-600:]}}
        result["intent_ok"] = (status == "counterexample")
        result["intent_mode"] = "changed"
        if status == "proved":
            result["logs"]["intent"] = "target unchanged (equality still holds)"
    result["proof"] = {
        "mode": "induction" if seq else "combinational",
        "cycles": 2 if seq else None,
        "assumptions": ([f"clock={(sequential or {}).get('clock')}",
                         f"edge={(sequential or {}).get('edge')}",
                         "initial-state=zero", "bounded-depth=2", "induction=tempinduct"]
                        if seq else []),
        "status": ("proved" if result.get("intent_ok") and result.get("frame_ok")
                   else "counterexample" if not result.get("intent_ok")
                   else "frame-failed"),
        "witness": (result["logs"].get("intent") or result["logs"].get("induct_intent") or "")[-400:],
    }
    return result


def resolve_sites(netlist, source, cell):
    """用 rtl-sync 把 cell 解析成源区间候选（span）。"""
    work = Path(netlist).parent
    map_path = work / (Path(netlist).stem + ".map.json")
    r = run([RTL_SYNC, "index", netlist, "--source", source, "--out", map_path, "--strict"])
    if r.returncode != 0:
        return None, f"index failed: {(r.stderr or r.stdout)[-300:]}"
    r = run([RTL_SYNC, "node", map_path, f"cell:{cell}", "--json"])
    try:
        entries = json.loads(r.stdout or "[]")
    except json.JSONDecodeError:
        entries = []
    return entries, ""


def apply_patch(source_bytes, entry, old, new):
    start, end = entry["start"], entry["end"]
    text = source_bytes[start:end].decode("utf-8", errors="replace")
    count = text.count(old)
    if count != 1:
        return None, f"span text contains {count} occurrence(s) of {old!r}: {text!r}"
    patched = source_bytes[:start] + text.replace(old, new, 1).encode("utf-8") + source_bytes[end:]
    return patched, ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", required=True)
    ap.add_argument("--netlist", required=True)
    ap.add_argument("--cell", required=True)
    ap.add_argument("--from", dest="old", required=True)
    ap.add_argument("--to", dest="new", required=True)
    ap.add_argument("--new-type", required=True, help="图级改网表时把 cell type 换成它，例如 $sub")
    ap.add_argument("--target", required=True, help="意图目标输出")
    ap.add_argument("--frame", required=True, help="必须保持的输出，逗号分隔")
    ap.add_argument("--site", type=int, default=None, help="多候选时必须显式指定")
    ap.add_argument("--workdir", required=True)
    args = ap.parse_args()

    work = Path(args.workdir)
    work.mkdir(parents=True, exist_ok=True)
    source = Path(args.source).resolve()
    netlist = Path(args.netlist).resolve()
    frames = [x for x in args.frame.split(",") if x]

    entries, err = resolve_sites(netlist, str(source), args.cell)
    if entries is None:
        print(f"FAIL resolve: {err}")
        return 2
    entries = [e for e in entries if e.get("kind") != "ScopeinfoModule"]
    if not entries:
        print(f"FAIL: cell {args.cell} has no source span (generated or missing?)")
        return 3
    if len(entries) > 1 and args.site is None:
        print(f"AMBIGUOUS: {len(entries)} candidate spans for {args.cell}; pass --site N")
        for i, e in enumerate(entries):
            print(f"  [{i}] {e.get('line')} {e.get('kind')} {e.get('slice')!r}")
        return 3
    site = entries[args.site if args.site is not None else 0]

    patched, err = apply_patch(source.read_bytes(), site, args.old, args.new)
    if patched is None:
        print(f"FAIL patch: {err}")
        return 2
    patched_path = work / source.name
    patched_path.write_bytes(patched)

    # 图级改网表：只改 cell type（先导 R9 的 naive_graph_edit）
    design = json.loads(netlist.read_text(encoding="utf-8"))
    changed = 0
    for module in design.get("modules", {}).values():
        for name, cell in module.get("cells", {}).items():
            if name == args.cell:
                cell["type"] = args.new_type
                changed += 1
    if changed == 0:
        print(f"FAIL: cell {args.cell} not found in netlist")
        return 2
    naive_path = work / "naive_graph_edit.json"
    naive_path.write_text(json.dumps(design), encoding="utf-8")

    include_dir = source.parent
    ok, gold_json, log = flat_json(source, "impl_gold", work, "gold", include_dir)
    if not ok:
        print("FAIL synth gold:\n" + log[-600:])
        return 2
    ok, gate_json, log = flat_json(patched_path, "impl_src", work, "src",
                                   include_dir)
    if not ok:
        print("FAIL synth patched:\n" + log[-600:])
        return 2
    ok, naive_json, log = flat_from_json(naive_path, "impl_naive", work, "naive")
    if not ok:
        print("FAIL flatten naive:\n" + log[-600:])
        return 2

    checks = []
    frame_ok, frame_log, proof_error = True, "", ""
    for frame in frames:
        status, log = prove(gold_json, "impl_gold", gate_json, "impl_src", f"cmp_{frame}",
                            work, f"frame_{frame}")
        if status == "error":
            proof_error = log
        frame_ok &= (status == "proved")
        if status != "proved":
            frame_log = log
    checks.append(("source patch keeps frame", frame_ok))

    target_status, target_log = prove(naive_json, "impl_naive", gate_json, "impl_src",
                                      f"cmp_{args.target}", work, "target")
    if target_status == "error":
        proof_error = proof_error or target_log
    checks.append(("source patch matches the intended graph edit (target)",
                   target_status == "proved"))

    # 门禁复现：图级改网表必须给出反例（error 不算"复现"）
    broke, naive_frame_log = False, ""
    for frame in frames:
        status, log = prove(gold_json, "impl_gold", naive_json, "impl_naive", f"cmp_{frame}",
                            work, f"naive_frame_{frame}")
        if status == "error":
            proof_error = proof_error or log
        if status == "counterexample":
            broke = True
            naive_frame_log = log
    checks.append(("naive graph edit breaks frame (expected)", broke))

    print(f"source    {source}")
    print(f"cell      {args.cell}  site={args.site if args.site is not None else 0}  "
          f"span={site.get('line')} {site.get('slice')!r}")
    print(f"patch     {args.old!r} -> {args.new!r}   graph type -> {args.new_type}")
    print(f"target    {args.target}    frame {','.join(frames)}")
    print()
    for label, ok in checks:
        print(f"  [{'PASS' if ok else 'FAIL'}] {label}")
    if proof_error:
        print("\nproof error (not a counterexample):\n" + proof_error[-800:])
    if not frame_ok and frame_log:
        print("\nframe counterexample:\n" + frame_log[-800:])
    if not broke:
        print("\nNOTE: naive graph edit did NOT yield a counterexample — the fixture no "
              "longer demonstrates the gate")
    target_ok = (target_status == "proved")
    result = {"source": str(source), "cell": args.cell, "target": args.target,
              "frame": frames, "site": site.get("line"),
              "checks": {label: ok for label, ok in checks},
              "proof_error": bool(proof_error)}
    (work / "result.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
    (work / "frame_fail.log").write_text(naive_frame_log, encoding="utf-8")
    if proof_error:
        return 2
    return 0 if all(ok for _, ok in checks) else (2 if not frame_ok or not target_ok else 4)


if __name__ == "__main__":
    sys.exit(main())
