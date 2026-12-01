
#!/usr/bin/env python3
"""Lift：把图上的编辑意图落到源码里的具体节点（不生成补丁，不写文件）。

两种意图：
  replace-op  --cell <name>   单元 → AST 运算符节点（区间与 netlist src 交叉校验）
  rewire      --signal <name> 信号 → 驱动它的赋值语句（取 rvalue 区间）

多候选（合并单元、if/else 两处赋值）默认拒绝，要求 --site N；不猜。

用法：
  python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/lift.py --intent replace-op \
      --source x.v --netlist x.json --astmap x.ast.json --map x.map.json \
      --cell '$add$…' [--site N] [--json]
  python -X utf8 Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/lift.py --intent rewire ... --signal y [--site N] [--json]

退出码：0 唯一命中；2 输入错误；3 需要消歧；4 无法落到源码（生成对象/非运算符/跨文件）。
"""
import argparse
import hashlib
import json
import os
import re
import sys
from pathlib import Path

ASSIGN_KINDS = {"AST_ASSIGN", "AST_ASSIGN_EQ", "AST_ASSIGN_LE"}
ALWAYS_RE = re.compile(r"always\s*@\s*\(\s*(posedge|negedge)\s+([A-Za-z_]\w*)")


def always_info(ast, node):
    """向上找 AST_ALWAYS，取出时钟与边沿（用于时序参考模型）。"""
    for parent in parent_chain(ast, node):
        if parent.get("kind") != "AST_ALWAYS":
            continue
        if parent.get("clock"):
            return {"clock": parent["clock"], "edge": parent.get("edge")}
        match = ALWAYS_RE.search(parent.get("text", ""))
        if match:
            return {"clock": match.group(2), "edge": match.group(1)}
        return {"clock": None, "edge": None}
    return None
OPERATOR_KINDS = {
    "AST_ADD", "AST_SUB", "AST_MUL", "AST_DIV", "AST_MOD", "AST_POW",
    "AST_AND", "AST_OR", "AST_XOR", "AST_XNOR", "AST_SHL", "AST_SHR",
    "AST_SSHL", "AST_SSHR", "AST_EQ", "AST_NE", "AST_EQX", "AST_NEX",
    "AST_LT", "AST_LE", "AST_GT", "AST_GE",
    "AST_LOGIC_AND", "AST_LOGIC_OR", "AST_LOGIC_NOT",
    "AST_NOT", "AST_NEG", "AST_POS",
    "AST_REDUCE_AND", "AST_REDUCE_OR", "AST_REDUCE_XOR", "AST_REDUCE_XNOR",
    "AST_REDUCE_BOOL",
}



def ast_module_name(name: str) -> str:
    r"""$paramod\m\W=4 -> m；普通模块原样返回。"""
    if not name:
        return name
    if name.startswith("$paramod"):
        rest = name[len("$paramod"):].lstrip("\\")
        return rest.split("\\")[0]
    return name


def netlist_top(net):
    modules = net.get("modules", {})
    used = {c.get("type", "") for m in modules.values()
            for c in m.get("cells", {}).values()}
    free = [m for m in modules if m not in used]
    return free[0] if free else next(iter(modules), "")


def instance_paths(net):
    """module -> 实例路径列表（顶层路径为空串）。"""
    modules = net.get("modules", {})
    top = netlist_top(net)
    result = {top: [""]}
    def walk(mod, path, depth):
        if depth > 32:
            return
        for name, cell in modules.get(mod, {}).get("cells", {}).items():
            ctype = cell.get("type", "")
            if ctype not in modules:
                continue
            child = (path + "/" if path else "") + name
            result.setdefault(ctype, []).append(child)
            walk(ctype, child, depth + 1)
    walk(top, "", 0)
    return result


def resolve_instance(net, path):
    modules = net.get("modules", {})
    mod = netlist_top(net)
    if path == "":
        return mod
    for segment in path.split("/"):
        cell = modules.get(mod, {}).get("cells", {}).get(segment)
        if not cell:
            return None
        mod = cell.get("type", "")
        if mod not in modules:
            return None
    return mod


def sink_bits(net, sink):
    module = net.get("modules", {}).get(netlist_top(net), {})
    if sink.startswith("port:"):
        port = module.get("ports", {}).get(sink[len("port:"):])
        return port.get("bits") if port else None
    if sink.startswith("cell:"):
        rest = sink[len("cell:"):]
        cell_name, _, pin = rest.partition(".")
        cell = module.get("cells", {}).get(cell_name)
        if not cell or not pin:
            return None
        return cell.get("connections", {}).get(pin)
    return None


def signal_bits(net, signal):
    module = net.get("modules", {}).get(netlist_top(net), {})
    netname = module.get("netnames", {}).get(signal)
    if netname:
        return netname.get("bits")
    port = module.get("ports", {}).get(signal)
    return port.get("bits") if port else None

def load(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


def same_file(a: str, b: str) -> bool:
    try:
        return Path(a).resolve() == Path(b).resolve()
    except OSError:
        return Path(a).name == Path(b).name


def has_span(node):
    return isinstance(node.get("start"), int) and isinstance(node.get("end"), int) \
        and node["end"] > node["start"]


def by_id(ast):
    return {n["id"]: n for n in ast.get("nodes", [])}


def parent_chain(ast, node):
    index = by_id(ast)
    cur = node
    while cur.get("parent", -1) != -1:
        cur = index.get(cur["parent"])
        if cur is None:
            return
        yield cur


def nearest_statement(ast, node):
    for parent in parent_chain(ast, node):
        if parent.get("kind") in ASSIGN_KINDS:
            return parent
    return None


def match_operator(ast, entry, module=None):
    """单元 span → AST 运算符节点：优先完全相等，其次互相包含（取最小）。"""
    if not has_span(entry):
        return []
    s, e = entry["start"], entry["end"]
    exact, contains, inside = [], [], []
    for node in ast.get("nodes", []):
        if node.get("kind") not in OPERATOR_KINDS or not has_span(node):
            continue
        if module is not None and node.get("module") != module:
            continue
        ns, ne = node["start"], node["end"]
        if ns == s and ne == e:
            exact.append(node)
        elif ns <= s and e <= ne:
            contains.append(node)
        elif s <= ns and ne <= e:
            inside.append(node)
    for bucket in (exact, contains, inside):
        if bucket:
            return sorted(bucket, key=lambda n: (n["end"] - n["start"], n["start"]))
    return []


def children_of(ast, parent_id):
    return sorted((n for n in ast.get("nodes", []) if n.get("parent") == parent_id),
                  key=lambda n: n["id"])



def is_reset_branch(ast, statement):
    """分支条件含 rst/reset 且赋值右侧为常量 → 视为复位赋值。"""
    for parent in parent_chain(ast, statement):
        if parent.get("kind") != "AST_CASE":
            continue
        condition = parent.get("text", "").split(")", 1)[0]
        if re.search(r"\b(n?rst|reset|arst|srst)\b", condition, re.IGNORECASE):
            kids = children_of(ast, statement["id"])
            rvalue = kids[-1] if kids else None
            if rvalue is not None and rvalue.get("kind") == "AST_CONSTANT":
                return True
    return False

def lift_replace_op(ast, map_doc, cell, module=None):
    entries = [e for e in map_doc.get("entries", [])
               if e.get("subject", {}).get("kind") == "cell"
               and e["subject"].get("name") == cell]
    if not entries:
        return None, "cell not found in map", []
    modules = sorted({ast_module_name(e.get("subject", {}).get("module", ""))
                      for e in entries})
    if module is None and len(modules) > 1:
        return None, "MODULES:" + ",".join(modules), []
    if module is not None:
        entries = [e for e in entries
                   if ast_module_name(e.get("subject", {}).get("module", "")) == module]
        if not entries:
            return None, f"cell not found in module {module}", []
    targets = []
    for entry in entries:
        entry_module = ast_module_name(entry.get("subject", {}).get("module", ""))
        if not same_file(entry.get("file", ""), ast.get("file", "")):
            continue
        for node in match_operator(ast, entry, module or entry_module):
            statement = nearest_statement(ast, node)
            targets.append({
                "module": entry_module,
                "site_id": node.get("site_id"),
                "file": entry.get("file"),
                "span_status": node.get("span_status"),
                "flow": node.get("flow", []),
                "start": node["start"], "end": node["end"],
                "kind": node["kind"], "text": node.get("text", ""),
                "cell_span": {"start": entry["start"], "end": entry["end"]},
                "sequential": always_info(ast, node),
                "statement": None if statement is None else {
                    "module": statement.get("module"),
                    "site_id": statement.get("site_id"),
                    "start": statement["start"], "end": statement["end"],
                    "kind": statement["kind"],
                    "lvalue": statement.get("lvalue"),
                    "lvalue_range": statement.get("lvalue_range"),
                    "text": statement.get("text", ""),
                },
            })
    unique = {(t["start"], t["end"]): t for t in targets}
    return list(unique.values()), "", modules


def range_matches(requested, lvalue_range):
    """请求的位段是否落在该赋值的目标位段内；无 lvalue_range 表示整信号。"""
    if requested is None:
        return True
    if lvalue_range is None:
        return True
    lo, hi = sorted(requested)
    l_lo, l_hi = sorted(lvalue_range)
    return l_lo <= lo and hi <= l_hi


def lift_rewire(ast, signal, module=None, bit_range=None):
    statements = [n for n in ast.get("nodes", [])
                  if n.get("kind") in ASSIGN_KINDS and n.get("lvalue") == signal]
    if not statements:
        return None, "signal has no assignment in AST", []
    modules = sorted({n.get("module", "") for n in statements})
    if module is None and len(modules) > 1:
        return None, "MODULES:" + ",".join(modules), []
    if module is not None:
        statements = [n for n in statements if n.get("module") == module]
        if not statements:
            return None, f"signal has no assignment in module {module}", []
    statements = [n for n in statements if range_matches(bit_range, n.get("lvalue_range"))]
    if not statements:
        return [], "", modules
    targets = []
    for statement in statements:
        kids = [k for k in children_of(ast, statement["id"])]
        rvalue = None
        for kid in reversed(kids):
            if kid.get("kind") == "AST_IDENTIFIER" and kid.get("name") == signal \
                    and kid.get("start") == statement.get("start"):
                continue  # 这是 lvalue
            rvalue = kid
            break
        if rvalue is None:
            continue
        if not has_span(rvalue):
            if rvalue.get("span_status") == "external_file":
                return None, ("EXTERNAL_FILE:" + str(rvalue.get("file", ""))), []
            if rvalue.get("span_status") == "no_span":
                return None, ("UNRESOLVED_SOURCE:" + str(rvalue.get("kind", ""))), []
            continue
        targets.append({
            "module": statement.get("module"),
            "site_id": statement.get("site_id"),
            "file": statement.get("file", ast.get("file")),
            "span_status": rvalue.get("span_status"),
            "flow": statement.get("flow", []),
            "start": rvalue["start"], "end": rvalue["end"],
            "kind": rvalue["kind"], "text": rvalue.get("text", ""),
            "sequential": always_info(ast, statement),
            "reset_branch": is_reset_branch(ast, statement),
            "statement": {
                "module": statement.get("module"),
                "site_id": statement.get("site_id"),
                "start": statement["start"], "end": statement["end"],
                "kind": statement["kind"],
                "lvalue": statement.get("lvalue"),
                "lvalue_range": statement.get("lvalue_range"),
                "text": statement.get("text", ""),
            },
        })
    unique = {(t["module"], t["start"], t["end"]): t for t in targets}
    return list(unique.values()), "", modules


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--intent", required=True, choices=["replace-op", "rewire"])
    ap.add_argument("--source", required=True)
    ap.add_argument("--netlist", required=True)
    ap.add_argument("--astmap", required=True)
    ap.add_argument("--map", required=True)
    ap.add_argument("--cell", default="")
    ap.add_argument("--signal", default="")
    ap.add_argument("--module", default="")
    ap.add_argument("--instance", default="")
    ap.add_argument("--sink", default="")
    ap.add_argument("--bit-range", default="")
    ap.add_argument("--site", type=int, default=None)
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()

    ast = load(args.astmap)
    map_doc = load(args.map)
    net_doc_early = load(args.netlist)
    try:
        source_data = Path(args.source).read_bytes()
        net_data = Path(args.netlist).read_bytes()
    except OSError as exc:
        print(f"FAIL input: {exc}")
        return 2
    sources = map_doc.get("sources") or [map_doc.get("source", {})]
    if len(sources) != 1:
        print("FAIL lift: multi-source or preprocessed input is not yet supported")
        return 4
    matches = [s for s in sources if same_file(s.get("path", ""), args.source)]
    if (ast.get("truncated") or not same_file(ast.get("file", ""), args.source) or
            ast.get("source_sha1") != hashlib.sha1(source_data).hexdigest() or
            len(matches) != 1 or matches[0].get("sha256") != hashlib.sha256(source_data).hexdigest() or
            map_doc.get("netlist_sha256") != hashlib.sha256(net_data).hexdigest()):
        print("FAIL lift: input snapshots differ or AST is truncated")
        return 4
    module = args.module or None
    definition = ast_module_name(module) if module else None
    instance = args.instance or None
    if instance is not None:
        resolved = resolve_instance(net_doc_early, instance)
        if resolved is None:
            print(f"FAIL lift: instance path not found: {instance}")
            return 2
        if definition is not None and ast_module_name(resolved) != definition:
            print(f"FAIL lift: instance {instance} is {resolved}, not {module}")
            return 2
        all_paths = instance_paths(net_doc_early)
        shared = [p for m, paths in all_paths.items()
                  if ast_module_name(m) == ast_module_name(resolved) for p in paths]
        if len(shared) > 1:
            print("INSTANCE_SHARED: definition-level edit affects " +
                  f"{len(shared)} instance(s): {', '.join(shared)}; "
                  "per-instance specialization/clone is not supported")
            return 4
    bit_range = None
    if args.bit_range:
        try:
            msb, lsb = (int(part) for part in args.bit_range.split(":", 1))
        except ValueError:
            print("FAIL lift: --bit-range must be MSB:LSB")
            return 2
        bit_range = (msb, lsb)
    if args.intent == "replace-op":
        if not args.cell:
            print("--cell is required for replace-op")
            return 2
        targets, err, _ = lift_replace_op(ast, map_doc, args.cell, definition)
    else:
        if not args.signal:
            print("--signal is required for rewire")
            return 2
        targets, err, _ = lift_rewire(ast, args.signal, definition, bit_range)
    if err and err.startswith("MODULES:"):
        print("AMBIGUOUS MODULE: " + err[len("MODULES:"):] +
              "  (pass --module to choose; refused to guess)")
        return 3
    if err and err.startswith("UNRESOLVED_SOURCE:"):
        print("UNSUPPORTED SOURCE: " + err[len("UNRESOLVED_SOURCE:"):] +
              " has no byte span (macro-generated or otherwise unresolved); refusing")
        return 4
    if err and err.startswith("EXTERNAL_FILE:"):
        print("UNSUPPORTED FILE: target span lives in " + err[len("EXTERNAL_FILE:"):] +
              "  (included-file editing is not supported; refusing)")
        return 4
    if err:
        print(f"FAIL lift: {err}")
        return 2
    if not targets:
        print("NO TARGET: intent could not be mapped to a source node "
              "(generated object, non-operator cell, or cross-file)")
        return 4
    if len(targets) > 1 and args.site is None:
        print(f"AMBIGUOUS: {len(targets)} candidate(s); pass --site N")
        for i, t in enumerate(targets):
            stmt = t.get("statement") or {}
            print(f"  [{i}] {t['kind']} {t['text']!r}  in {stmt.get('kind')} "
                  f"{stmt.get('lvalue')!r}  @ {t['start']}..{t['end']}")
        return 3
    if args.site is not None and not 0 <= args.site < len(targets):
        print("FAIL lift: site index out of range")
        return 2
    chosen = targets[args.site if args.site is not None else 0]
    net_doc = net_doc_early
    affected = sorted({t.get("module", "") for t in targets if t.get("module")})
    all_paths = instance_paths(net_doc)
    instances = {name: len([p for m, paths in all_paths.items()
                            if ast_module_name(m) == name for p in paths])
                 for name in affected}
    if args.sink:
        wanted = sink_bits(net_doc, args.sink)
        target = signal_bits(net_doc, args.signal) if args.signal else None
        if wanted is None:
            print(f"FAIL lift: sink not found: {args.sink}")
            return 2
        if target is None:
            print(f"FAIL lift: signal not found in netlist: {args.signal}")
            return 2
        if not set(wanted) <= set(target):
            print("SINK_MISMATCH: " + args.sink + " is not driven by " + args.signal)
            return 4
    result = {
        "intent": args.intent,
        "cell": args.cell or None,
        "signal": args.signal or None,
        "module": module,
        "definition_module": definition,
        "parameterized": bool(module and definition and module != definition),
        "instance": instance,
        "sink": args.sink or None,
        "bit_range": list(bit_range) if bit_range else None,
        "candidates": len(targets),
        "ambiguous": len(targets) > 1,
        "sites": [{
            "site_id": t.get("site_id"),
            "module": t.get("module"),
            "kind": t.get("kind"),
            "text": t.get("text"),
            "start": t.get("start"),
            "end": t.get("end"),
            "lvalue": (t.get("statement") or {}).get("lvalue"),
            "lvalue_range": (t.get("statement") or {}).get("lvalue_range"),
        } for t in targets],
        "impact": {
            "modules": affected,
            "instances": instances,
            "note": "definition-level change affects every instance of the module; "
                    "per-instance specialization/clone is not supported",
        },
        "target": chosen,
    }
    if args.json:
        print(json.dumps(result, indent=2, ensure_ascii=False))
    else:
        stmt = chosen.get("statement") or {}
        print(f"intent    {args.intent}")
        print(f"target    {chosen['kind']} {chosen['text']!r}  "
              f"@ {chosen['start']}..{chosen['end']}")
        print(f"statement {stmt.get('kind')} lvalue={stmt.get('lvalue')!r} "
              f"{stmt.get('text')!r}")
        if stmt.get("lvalue_range"):
            print(f"range     {stmt['lvalue_range']}")
        if len(targets) > 1:
            print(f"note      {len(targets)} candidates; chose site {args.site}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
