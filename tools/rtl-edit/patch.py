
#!/usr/bin/env python3
"""补丁生成（第 3 步）：把 Lift 的落点变成候选源码补丁，并验证语法/结构。

候选策略：
  P0  expression  只替换运算符 token（最小 diff；共享单元仍可能影响多处）
  P1  statement   替换整条 rvalue（"只改这一处 use"的拆分策略；可用 --new-expr 覆盖）

每个候选都写盘并跑 `read_verilog → hierarchy → proc → check -assert`；
任何一个失败就标记 rejected，不写"最终补丁"。多候选未给 --site 仍然拒绝。

用法：
  python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/patch.py --intent replace-op \
      --source x.v --netlist x.json --astmap x.ast.json --map x.map.json \
      --cell '$add$…' --new-op - [--site N] --workdir out
  python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/patch.py --intent rewire ... --signal y \
      --new-expr "a - b" [--site N] --workdir out

退出码：0 至少一个候选可接受；2 输入/补丁错误；3 需要消歧；4 无法落点；5 全部候选被拒。
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
def _repo_root(start):
    """Walk up to the repository root (build-local or external/fpga-tools)."""
    for candidate in [start, *start.parents]:
        if (candidate / "build-local").is_dir() or (candidate / "external" / "fpga-tools").is_dir():
            return candidate
    return start


ROOT = _repo_root(HERE)
sys.path.insert(0, str(HERE))
import lift as lift_mod  # noqa: E402
import edit_harness as harness  # noqa: E402

YOSYS = Path(os.environ.get("SIGFLOW_YOSYS")
             or (ROOT / "external" / "fpga-tools" / "runtime" / "yosys" / "bin"
                 / ("yosys.exe" if sys.platform == "win32" else "yosys")))

# AST 运算符种类 → 源码 token（多字符优先）
OP_TOKENS = {
    "AST_ADD": "+", "AST_SUB": "-", "AST_MUL": "*", "AST_DIV": "/", "AST_MOD": "%",
    "AST_AND": "&", "AST_OR": "|", "AST_XOR": "^", "AST_XNOR": "~^",
    "AST_SHL": "<<", "AST_SHR": ">>", "AST_SSHL": "<<<", "AST_SSHR": ">>>",
    "AST_EQ": "==", "AST_NE": "!=", "AST_EQX": "===", "AST_NEX": "!==",
    "AST_LT": "<", "AST_LE": "<=", "AST_GT": ">", "AST_GE": ">=",
    "AST_LOGIC_AND": "&&", "AST_LOGIC_OR": "||",
    "AST_NOT": "~", "AST_NEG": "-", "AST_POS": "+",
    "AST_REDUCE_AND": "&", "AST_REDUCE_OR": "|", "AST_REDUCE_XOR": "^",
    "AST_REDUCE_XNOR": "~^", "AST_REDUCE_BOOL": "|",
}


TOKEN_TO_TYPE = {
    "+": "$add", "-": "$sub", "*": "$mul", "/": "$div", "%": "$mod",
    "&": "$and", "|": "$or", "^": "$xor", "~^": "$xnor",
    "==": "$eq", "!=": "$ne", "===": "$eqx", "!==": "$nex",
    "<": "$lt", "<=": "$le", ">": "$gt", ">=": "$ge",
    "&&": "$logic_and", "||": "$logic_or", "<<": "$shl", ">>": "$shr",
    "<<<": "$sshl", ">>>": "$sshr",
}


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace")


def scan_operator(text, old_token):
    """在表达式文本里找 depth=0 的运算符 token（返回相对区间）。"""
    i, depth = 0, 0
    while i < len(text):
        c = text[i]
        if text.startswith("//", i):
            end = text.find("\n", i + 2)
            i = len(text) if end < 0 else end + 1
            continue
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                return None
            i = end + 2
            continue
        if c == '"':  # 跳过字符串
            i += 1
            while i < len(text) and text[i] != '"':
                i += 2 if text[i] == "\\" else 1
            i += 1
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif depth == 0:
            matched = False
            for token in sorted(set(OP_TOKENS.values()), key=len, reverse=True):
                if text.startswith(token, i):
                    if token == old_token:
                        return i, i + len(token)
                    i += len(token)
                    matched = True
                    break
            if matched:
                continue
            # `=` 不是运算符（已排除）；数字/标识符继续走
        i += 1
    return None


def apply_edits(data: bytes, edits):
    out = data
    for start, end, replacement in sorted(edits, key=lambda e: e[0], reverse=True):
        out = out[:start] + replacement.encode("utf-8") + out[end:]
    return out


def check_source(patched: Path, work: Path, tag: str):
    script = work / f"check_{tag}.ys"
    script.write_text(
        f'read_verilog "{patched.as_posix()}"\n'
        f'hierarchy -check -auto-top\nproc\ncheck -assert\n', encoding="utf-8")
    r = run([YOSYS, "-s", script])
    log = (r.stdout or "") + (r.stderr or "")
    ok = r.returncode == 0 and "ERROR" not in log
    return ok, log[-800:]


def structural_check(patched, top, workdir, signal, expected_expr):
    """对补丁重新建 AST/索引，再 lift 目标信号，读回表达式做结构比对。

    适用于顺序/控制流里的 rewire：模块级语义参考模型不可靠，这一档明确标为
    matches-structure（能抓错位/没改到位，但不证明功能等价）。
    """
    work = Path(workdir)
    work.mkdir(parents=True, exist_ok=True)
    net, ast, mp = work / "struct.net.json", work / "struct.ast.json", work / "struct.map.json"
    steps = [
        ([harness.ENGINE, patched, top, net], "netlist"),
        ([harness.ENGINE, "--astmap", patched, top, ast], "astmap"),
        ([harness.RTL_SYNC, "index", net, "--source", patched, "--out", mp, "--strict"], "index"),
    ]
    for cmd, label in steps:
        r = run(cmd)
        if r.returncode != 0:
            return {"ok": False,
                    "detail": f"{label} failed: {(r.stderr or r.stdout)[-200:]}"}
    targets, err, _ = lift_mod.lift_rewire(lift_mod.load(ast), signal)
    if err:
        return {"ok": False, "detail": err}
    texts = [t["text"] for t in targets]
    return {"ok": expected_expr in texts,
            "detail": f"expressions after patch: {texts}"}



def operator_signature(cell):
    """二元算子的端口/位宽/signed 参数快照。"""
    connections = cell.get("connections", {})
    parameters = cell.get("parameters", {})
    ports = {name: len(bits) for name, bits in connections.items()}
    signed = {name: parameters.get(name) for name in parameters if "SIGNED" in name}
    widths = {name: parameters.get(name) for name in parameters if "WIDTH" in name}
    def bit_bool(value):
        if value in (0, 1, True, False):
            return True
        return isinstance(value, str) and bool(value) and set(value) <= {"0", "1"}
    ok = (set(ports) >= {"A", "B", "Y"} and ports.get("A") == ports.get("B") and
          ports.get("Y", 0) >= max(ports.get("A", 0), ports.get("B", 0)) and
          all(bit_bool(value) for value in signed.values()))
    return {"ok": bool(ok), "ports": ports, "signed": signed, "widths": widths}


def scope_within(edits, span):
    """候选编辑是否全部落在目标语句字节区间内。"""
    if not span or span[0] is None or span[1] is None:
        return False
    return all(span[0] <= s and e <= span[1] for s, e, _ in edits)

def remap_check(patched_path, top, work, target_signal, frames, require_target, tag):
    """同一配置重建网表/map，检查目标与保持域仍可定位、viewer 可消费。"""
    net = work / f"remap_{tag}.net.json"
    mp = work / f"remap_{tag}.map.json"
    steps = [
        ([harness.ENGINE, patched_path, top, net], "netlist"),
        ([harness.RTL_SYNC, "index", net, "--source", patched_path,
          "--out", mp, "--strict"], "index"),
    ]
    for cmd, label in steps:
        r = harness.run(cmd)
        if r.returncode != 0:
            return {"ok": False, "reason": f"remap {label} failed: {(r.stderr or r.stdout)[-200:]}"}
    try:
        net_doc = json.loads(Path(net).read_text(encoding="utf-8"))
        map_doc = json.loads(Path(mp).read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return {"ok": False, "reason": f"remap parse failed: {exc}"}
    outputs = harness.module_outputs(net_doc, top)
    missing = [name for name in frames if name not in outputs]
    if require_target and target_signal not in outputs:
        missing.append(target_signal)
    digest = hashlib.sha256(Path(net).read_bytes()).hexdigest()
    if map_doc.get("netlist_sha256") != digest:
        return {"ok": False, "reason": "remap map/netlist hash mismatch"}
    if missing:
        return {"ok": False, "reason": "remap lost outputs: " + ", ".join(missing)}
    return {"ok": True, "outputs": outputs}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--intent", required=True, choices=["replace-op", "rewire"])
    ap.add_argument("--source", required=True)
    ap.add_argument("--netlist", required=True)
    ap.add_argument("--astmap", required=True)
    ap.add_argument("--map", required=True)
    ap.add_argument("--cell", default="")
    ap.add_argument("--signal", default="")
    ap.add_argument("--new-op", default="")
    ap.add_argument("--new-expr", default="")
    ap.add_argument("--new-type", default="", help="图级改模型的单元类型（默认由 --new-op 推导）")
    ap.add_argument("--top", default="")
    ap.add_argument("--no-validate", dest="validate", action="store_false", default=True,
                    help="只做语法/结构检查，不跑 intent/frame miter")
    ap.add_argument("--module", default="")
    ap.add_argument("--instance", default="")
    ap.add_argument("--sink", default="")
    ap.add_argument("--bits", default="")
    ap.add_argument("--observable", default="")
    ap.add_argument("--bit-range", default="")
    ap.add_argument("--site", type=int, default=None)
    ap.add_argument("--json", action="store_true", help="把 patch_result.json 打到 stdout")
    ap.add_argument("--workdir", required=True)
    args = ap.parse_args()

    work = Path(args.workdir)
    work.mkdir(parents=True, exist_ok=True)
    source = Path(args.source).resolve()
    data = source.read_bytes()
    ast = lift_mod.load(args.astmap)
    map_doc = lift_mod.load(args.map)

    if (not lift_mod.same_file(ast.get("file", ""), str(source)) or
            ast.get("source_sha1") != hashlib.sha1(data).hexdigest()):
        print("NO PATCH: AST map does not match source snapshot")
        return 4

    sources = map_doc.get("sources") or [map_doc.get("source", {})]
    if len(sources) != 1 or b"`" in data:
        print("NO PATCH: multi-source or preprocessed input is not yet supported")
        return 4
    matched = [s for s in sources if lift_mod.same_file(s.get("path", ""), str(source))]
    if len(matched) != 1 or matched[0].get("sha256") != hashlib.sha256(data).hexdigest():
        print("NO PATCH: source does not match map snapshot")
        return 4
    if map_doc.get("netlist_sha256") != hashlib.sha256(Path(args.netlist).read_bytes()).hexdigest():
        print("NO PATCH: netlist does not match map snapshot")
        return 4

    if ast.get("truncated"):
        print("NO PATCH: AST map is truncated")
        return 4

    definition = lift_mod.ast_module_name(args.module) if args.module else None
    net_doc = lift_mod.load(args.netlist)
    if args.instance:
        resolved = lift_mod.resolve_instance(net_doc, args.instance)
        if resolved is None:
            print(f"FAIL patch: instance path not found: {args.instance}")
            return 2
        if definition is not None and lift_mod.ast_module_name(resolved) != definition:
            print(f"FAIL patch: instance {args.instance} is {resolved}, not {args.module}")
            return 2
        paths = lift_mod.instance_paths(net_doc)
        shared = [p for m, ps in paths.items()
                  if lift_mod.ast_module_name(m) == lift_mod.ast_module_name(resolved)
                  for p in ps]
        if len(shared) > 1:
            print("INSTANCE_SHARED: definition-level edit affects " +
                  f"{len(shared)} instance(s): {', '.join(shared)}; "
                  "per-instance specialization/clone is not supported")
            return 4
    if args.sink:
        wanted = lift_mod.sink_bits(net_doc, args.sink)
        target = lift_mod.signal_bits(net_doc, args.signal) if args.signal else None
        if wanted is None:
            print(f"FAIL patch: sink not found: {args.sink}")
            return 2
        if target is None:
            print(f"FAIL patch: signal not found in netlist: {args.signal}")
            return 2
        if not set(wanted) <= set(target):
            print("SINK_MISMATCH: " + args.sink + " is not driven by " + args.signal)
            return 4
    if args.intent == "replace-op":
        if not args.cell:
            print("--cell is required for replace-op")
            return 2
        targets, err, _ = lift_mod.lift_replace_op(ast, map_doc, args.cell, definition)
    else:
        if not args.signal:
            print("--signal is required for rewire")
            return 2
        bit_range = None
        if args.bit_range:
            try:
                msb, lsb = (int(part) for part in args.bit_range.split(":", 1))
            except ValueError:
                print("FAIL patch: --bit-range must be MSB:LSB")
                return 2
            bit_range = (msb, lsb)
        targets, err, _ = lift_mod.lift_rewire(ast, args.signal, definition, bit_range)
    if err:
        print(f"FAIL lift: {err}")
        return 2
    if not targets:
        print("NO TARGET: nothing to patch")
        return 4
    if len(targets) > 1 and args.site is None:
        print(f"AMBIGUOUS: {len(targets)} candidate(s); pass --site N")
        return 3
    if args.site is not None and not 0 <= args.site < len(targets):
        print("NO TARGET: site index out of range")
        return 2
    target = targets[args.site if args.site is not None else 0]

    if target.get("reset_branch"):
        print("NO PATCH: rewiring a reset branch is not supported "
              "(reset behavior must be preserved)")
        return 4
    start, end = target["start"], target["end"]
    if not 0 <= start < end <= len(data):
        print("NO PATCH: invalid source range")
        return 4
    try:
        old_text = data[start:end].decode("utf-8")
    except UnicodeDecodeError:
        print("NO PATCH: source range is not valid UTF-8")
        return 4
    statement = target.get("statement") or {}
    candidates = []

    if args.intent == "replace-op":
        old_token = OP_TOKENS.get(target.get("kind", ""))
        if old_token is None:
            print(f"NO PATCH: {target.get('kind')} has no known operator token")
            return 4
        if not args.new_op:
            print("--new-op is required for replace-op (e.g. --new-op -)")
            return 2
        span = scan_operator(old_text, old_token)
        if span is None:
            print(f"NO PATCH: operator {old_token!r} not found at depth 0 in {old_text!r}")
            return 4
        op_start = target["start"] + len(old_text[:span[0]].encode("utf-8"))
        op_end = target["start"] + len(old_text[:span[1]].encode("utf-8"))
        candidates.append({
            "id": "P0", "strategy": "expression",
            "edits": [(op_start, op_end, args.new_op)],
            "note": f"operator {old_token!r} -> {args.new_op!r}",
        })
        # P1：整条 rvalue 替换（把 old_text 中的运算符换掉）
        new_expr = args.new_expr or (old_text[:span[0]] + args.new_op + old_text[span[1]:])
        if statement.get("start") is not None:
            candidates.append({
                "id": "P1", "strategy": "statement",
                "edits": [(target["start"], target["end"], new_expr)],
                "note": f"replace rvalue with {new_expr!r}",
            })
    else:
        if not args.new_expr:
            print("--new-expr is required for rewire")
            return 2
        candidates.append({
            "id": "P1", "strategy": "statement",
            "edits": [(target["start"], target["end"], args.new_expr)],
            "note": f"replace rvalue with {args.new_expr!r}",
        })

    target_bits = None
    if args.intent == "rewire":
        if args.bits:
            try:
                msb, lsb = (int(part) for part in args.bits.split(":", 1))
            except ValueError:
                print("FAIL patch: --bits must be MSB:LSB")
                return 2
            target_bits = (msb, lsb)
        elif statement.get("lvalue_range"):
            target_bits = tuple(statement["lvalue_range"])

    netlist_doc = json.loads(Path(args.netlist).read_text(encoding="utf-8"))
    top = args.top or harness.top_module(netlist_doc)
    outputs = harness.module_outputs(netlist_doc, top)
    target_signal = statement.get("lvalue") if args.intent == "replace-op" else args.signal
    observable = None
    if target_signal in outputs:
        frames = [name for name in outputs if name != target_signal]
    else:
        observable = [name for name in args.observable.split(",") if name]
        if not observable:
            print("NO PATCH: target is not a top-level output; "
                  "pass --observable OUT[,OUT...] to define the observable domain")
            return 4
        missing = [name for name in observable if name not in outputs]
        if missing:
            print("NO PATCH: unknown observable output(s): " + ", ".join(missing))
            return 4
        frames = [name for name in outputs if name not in observable]
    naive_path = None
    if args.intent == "replace-op":
        new_type = args.new_type or TOKEN_TO_TYPE.get(args.new_op, "")
        cell_types = [cell.get("type") for module in netlist_doc.get("modules", {}).values()
                      for name, cell in module.get("cells", {}).items() if name == args.cell]
        compatible = ({"$add", "$sub"}, {"$and", "$or", "$xor", "$xnor"})
        if (len(cell_types) != 1 or new_type != TOKEN_TO_TYPE.get(args.new_op) or
                not any(cell_types[0] in family and new_type in family for family in compatible)):
            print("NO PATCH: unsupported or ambiguous operator conversion")
            return 4
        operator = operator_signature(next(cell for module in netlist_doc.get("modules", {}).values()
                                           for name, cell in module.get("cells", {}).items()
                                           if name == args.cell))
        if not operator["ok"]:
            print("NO PATCH: operator ports/widths/signed are not a supported binary shape")
            return 4
        if new_type:
            naive_doc = json.loads(json.dumps(netlist_doc))
            changed = 0
            for module in naive_doc.get("modules", {}).values():
                for name, cell in module.get("cells", {}).items():
                    if name == args.cell:
                        cell["type"] = new_type
                        changed += 1
            if changed:
                naive_path = work / "naive_graph_edit.json"
                naive_path.write_text(json.dumps(naive_doc), encoding="utf-8")

    results = []
    for cand in candidates:
        patched = apply_edits(data, cand["edits"])
        if patched == data:
            results.append({**{k: cand[k] for k in ("id", "strategy", "note")},
                            "accepted": False, "reason": "patch does not change the file"})
            continue
        path = work / f"candidate_{cand['id']}.v"
        path.write_bytes(patched)
        statement_span = (statement.get("start"), statement.get("end"))
        scope = {
            "files": [str(source)],
            "statement_span": statement_span,
            "edits": [{"start": s, "end": e} for s, e, _ in cand["edits"]],
        }
        scope_ok = scope_within(cand["edits"], statement_span)
        remap = {"ok": False, "reason": "not rebuilt"}
        ok, log = check_source(path, work, cand["id"])
        validation = None
        if ok and args.validate:
            structure_check = None
            reference_expr = None
            reference_span = None
            if args.intent == "rewire":
                # 参考 = 在 AST 选中的 site 上做同一处替换；保留分支、复位与优先级。
                reference_expr = args.new_expr
                reference_span = (target["start"], target["end"])
            validation = harness.validate_patch(
                source, path, args.netlist, top, target_signal, frames, naive_path,
                work / f"val_{cand['id']}",
                reference_expr=reference_expr,
                sequential=target.get("sequential"),
                structure_check=structure_check,
                target_bits=target_bits,
                reference_span=reference_span,
                observable=observable)
            if args.intent == "replace-op":
                validation["operator"] = operator
            seq = validation.get("sequential")
            proof = validation.get("proof") or {}
            seq_ok = (not seq) or (proof.get("mode") == "induction"
                                   and proof.get("status") == "proved")
            if ok:
                remap = remap_check(path, top, work, target_signal, frames, target_signal in outputs, cand["id"])
            ok = (validation.get("checked") is True
                  and validation.get("intent_ok") is True
                  and validation.get("frame_ok") is True
                  and validation.get("intent_mode") in ("matches-reference", "matches-graph-edit")
                  and seq_ok and scope_ok and remap.get("ok") is True
                  and (validation.get("operator", {}).get("ok", True) is True))
            if not ok:
                reason = ("scope violation" if not scope_ok else
                          "remap failed: " + str(remap.get("reason")) if not remap.get("ok") else
                          "gate rejected or insufficient proof: " +
                          json.dumps(validation, ensure_ascii=False)[:800])
                log = reason
        elif ok:
            ok = False
            log = "validation disabled; candidate is for preview only"
        results.append({
            "id": cand["id"],
            "strategy": cand["strategy"],
            "note": cand["note"],
            "file": str(path),
            "sha256": hashlib.sha256(patched).hexdigest(),
            "edits": [{"start": s, "end": e, "replacement": r} for s, e, r in cand["edits"]],
            "accepted": ok,
            "reason": "" if ok else log,
            "scope": scope,
            "scope_ok": scope_ok,
            "remap": remap,
            "validation": validation,
        })

    report = {"source": str(source), "target": target, "candidates": results}
    (work / "patch_result.json").write_text(json.dumps(report, indent=2, ensure_ascii=False),
                                            encoding="utf-8")
    if args.json:
        print(json.dumps(report, ensure_ascii=False))
    for item in results:
        print(f"  [{'PASS' if item['accepted'] else 'FAIL'}] {item['id']} "
              f"{item['strategy']}: {item['note']}")
        val = item.get("validation") or {}
        if val.get("checked"):
            print(f"        gate: intent_ok={val.get('intent_ok')} "
                  f"frame_ok={val.get('frame_ok')} "
                  f"(target={val.get('target')}, frame={val.get('frame')}, "
                  f"mode={val.get('intent_mode', 'matches-graph-edit')})")
        elif val:
            print(f"        gate: not checked — {val.get('reason')}")
        if not item["accepted"]:
            print("        " + item["reason"].replace("\n", "\n        ")[-400:])
    accepted = [c for c in results if c["accepted"]]
    print(f"\ncandidates: {len(results)}  accepted: {len(accepted)}  ({work})")
    if not accepted:
        return 5
    return 0


if __name__ == "__main__":
    sys.exit(main())
