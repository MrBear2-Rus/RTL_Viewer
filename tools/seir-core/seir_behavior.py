#!/usr/bin/env python3
"""Phase-5 prototype: multi-register synchronous subset with if or case.

Supported:
  - one clock edge, synchronous zero reset;
  - one `if (reset) begin ... end else begin ... end`, or one `case (sel)`;
  - multiple output regs, nonblocking assignments only;
  - RHS uses the phase-1 combinational subset.

Explicitly rejected: async reset, latch, blocking assignment, nested statements,
multiple always blocks, nonzero init.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import uuid
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import seir_core

SCHEMA = "sigflow.seir-behavior/0.1"
NAMESPACE = uuid.UUID("e5b0f2a3-8c4d-4f6e-9b70-2d3c4e5f6071")


class BehaviorError(ValueError):
    pass


class BehaviorUnsupported(BehaviorError):
    pass


@dataclass(frozen=True)
class BPort:
    name: str
    direction: str
    width: int
    is_reg: bool


@dataclass(frozen=True)
class BAssign:
    target: str
    expr: seir_core.Expr
    origin: dict[str, Any]
    blocking: bool = False


@dataclass(frozen=True)
class BIf:
    condition: str
    reset: tuple[BAssign, ...]
    data: tuple[BAssign, ...]


@dataclass(frozen=True)
class BCase:
    selector: str
    items: tuple[tuple[int, tuple[BAssign, ...]], ...]
    default: tuple[BAssign, ...]


@dataclass(frozen=True)
class BProcess:
    clock: str
    edge: str
    reset: str
    kind: str                 # if | case
    body: BIf | BCase
    origin: dict[str, Any]


@dataclass(frozen=True)
class BehaviorModule:
    id: str
    name: str
    ports: dict[str, BPort]
    process: BProcess


@dataclass(frozen=True)
class BehaviorVersion:
    id: str
    schema: str
    snapshot_sha: str
    module: BehaviorModule
    stats: dict[str, int]

    def to_json(self):
        body = self.module.process.body
        if isinstance(body, BIf):
            body_json = {"kind": "if", "condition": body.condition,
                         "reset": [_assign_json(a) for a in body.reset],
                         "data": [_assign_json(a) for a in body.data]}
        else:
            body_json = {"kind": "case", "selector": body.selector,
                         "items": [{"value": value, "assigns": [_assign_json(a) for a in assigns]}
                                   for value, assigns in body.items],
                         "default": [_assign_json(a) for a in body.default]}
        return {"schema": self.schema, "version": self.id, "snapshot": self.snapshot_sha,
                "module": {"id": self.module.id, "name": self.module.name,
                           "ports": [{"name": p.name, "direction": p.direction,
                                      "width": p.width, "reg": p.is_reg}
                                     for p in self.module.ports.values()],
                           "process": {"clock": self.module.process.clock,
                                       "edge": self.module.process.edge,
                                       "reset": self.module.process.reset,
                                       "origin": self.module.process.origin,
                                       "body": body_json}},
                "stats": self.stats}


def _assign_json(assign: BAssign):
    return {"target": assign.target, "origin": assign.origin,
            "blocking": assign.blocking, "expr": assign.expr.to_json()}


def oid(snapshot: str, path: str):
    return str(uuid.uuid5(NAMESPACE, f"{snapshot}|{path}"))


def _strip(text: str):
    text = re.sub(r"/\*.*?\*/", lambda m: " " * len(m.group(0)), text, flags=re.S)
    return re.sub(r"//[^\n]*", lambda m: " " * len(m.group(0)), text)


def _ports(header: str):
    out: dict[str, BPort] = {}
    direction = None
    width = None
    reg_state = False
    position = 0
    for raw in header.split(","):
        segment = raw.strip()
        if not segment:
            continue
        at = header.find(segment, position)
        position = at + len(segment)
        match = re.match(r"(input|output)\b", segment)
        if match:
            direction = match.group(1)
            # A direction keyword starts a new declaration. Verilog does not
            # carry the previous range or `reg` into it: `input [3:0] d,
            # output reg q` declares a 1-bit q, not a 4-bit one.
            width = None
            reg_state = False
            rest = segment[match.end():].strip()
        elif direction is None:
            raise BehaviorError("port lacks direction")
        else:
            rest = segment
        is_reg = bool(re.match(r"reg\b", rest))
        if is_reg:
            reg_state = True
            rest = rest[3:].strip()
        else:
            is_reg = reg_state and direction == "output"
        range_match = re.match(r"\[(\d+):(\d+)\]\s*(.*)$", rest)
        if range_match:
            msb, lsb = int(range_match.group(1)), int(range_match.group(2))
            if msb < lsb:
                raise BehaviorUnsupported("ascending ranges are unsupported")
            width = msb - lsb + 1
            rest = range_match.group(3).strip()
        if "signed" in rest:
            raise BehaviorUnsupported("signed is unsupported")
        name_match = re.match(r"([A-Za-z_]\w*)$", rest)
        if not name_match:
            raise BehaviorUnsupported(f"unsupported port {segment!r}")
        name = name_match.group(1)
        if name in out:
            raise BehaviorError(f"duplicate port {name}")
        out[name] = BPort(name, direction or "input", width or 1, is_reg)
    return out


def _expr(text: str, ports: dict[str, BPort], width: int, offset: int,
          snapshot: str, module: str):
    fake = {name: seir_core.Port(oid(snapshot, "p:" + name), p.name, p.direction,
                                 seir_core.SeirType(p.width), seir_core.Origin("b.v", 0, 0))
            for name, p in ports.items()}
    parser = seir_core.ExprParser([], seir_core.Snapshot(snapshot, {}, {}, {}), "b.v", module)
    parser.ports = fake
    parser.tokens = seir_core.tokenize(text, offset)
    parser.i = 0
    expr = parser.parse()
    if parser.i != len(parser.tokens):
        raise BehaviorUnsupported("trailing tokens in expression")
    expr = seir_core.contextualize(expr, width)
    return seir_core.convert(expr, seir_core.SeirType(width), parser.snapshot, "b.v", module)


_ASSIGN_STMT = re.compile(r"([A-Za-z_]\w*)\s*(<=|=)\s*([^;]+);")
# Tokens that would mean the branch is not a flat assignment list, or that the
# phase-1 expression subset does not implement.
_FOREIGN_TOKENS = re.compile(r"==|!=|>=|&&|\|\||\?")


def _assigns(text: str, ports: dict[str, BPort], snapshot: str, module: str):
    """Parse one branch body, which must be a flat list of assignments.

    A regex over the whole branch used to accept nested `if`/`case` statements
    and then execute their assignments unconditionally, silently producing the
    wrong next state. Anything that is not an assignment (or a `begin`/`end`
    wrapper) is now rejected instead of mis-simulated.
    """
    if _FOREIGN_TOKENS.search(text):
        raise BehaviorUnsupported(
            "comparison/ternary operators are outside the phase-1 expression subset")
    residual = _ASSIGN_STMT.sub("", text)
    residual = re.sub(r"\b(?:begin|end)\b", "", residual)
    if residual.strip():
        raise BehaviorUnsupported(
            "only a flat list of assignments is supported; unsupported statement near "
            f"{residual.strip()[:40]!r}")
    found = []
    seen: set[str] = set()
    for match in _ASSIGN_STMT.finditer(text):
        target = match.group(1)
        if target not in ports or ports[target].direction != "output" or not ports[target].is_reg:
            raise BehaviorUnsupported("assignment target must be an output reg")
        if match.group(2) == "=" and match.group(3).lstrip().startswith("="):
            raise BehaviorUnsupported("comparison is not an assignment")
        if target in seen:
            raise BehaviorUnsupported(
                f"multiple assignments to {target!r} in one branch are unsupported")
        seen.add(target)
        expr = _expr(match.group(3).strip(), ports, ports[target].width,
                     match.start(3), snapshot, module)
        found.append(BAssign(target, expr, {"source": "b.v", "start": match.start(),
                                            "end": match.end()},
                             match.group(2) == "="))
    return tuple(found)


def _constant_value(expr: seir_core.Expr) -> int | None:
    """Value of a literal, or of a literal wrapped in width conversions."""
    if expr.kind == "literal":
        return int(expr.payload["value"])
    if expr.kind == "convert":
        return _constant_value(expr.operands[0])
    return None


def parse(source: str, top: str | None = None) -> BehaviorVersion:
    clean = _strip(source)
    if "`" in clean:
        raise BehaviorUnsupported("macros/includes are unsupported")
    if re.search(r"\binitial\b", clean):
        raise BehaviorUnsupported("initial/nonzero init is unsupported")
    if re.search(r"\balways\s*@\s*\([^)]*(?:or|,)[^)]*\)", clean):
        raise BehaviorUnsupported("async reset/multiple edges are unsupported")
    modules = list(re.finditer(r"\bmodule\s+([A-Za-z_]\w*)\s*\((.*?)\)\s*;(.*?)\bendmodule\b",
                               clean, flags=re.S))
    if len(modules) != 1:
        raise BehaviorUnsupported("exactly one module is required")
    match = modules[0]
    name = match.group(1)
    if top and top != name:
        raise BehaviorError("top mismatch")
    ports = _ports(match.group(2))
    body = match.group(3)
    always = list(re.finditer(r"\balways\s*@\s*\(\s*(posedge|negedge)\s+(\w+)\s*\)\s*begin(.*)\bend\b",
                              body, flags=re.S))
    if len(always) != 1:
        raise BehaviorUnsupported("exactly one edge-triggered always block is required")
    edge, clock, inner = always[0].group(1), always[0].group(2), always[0].group(3).strip()
    if clock not in ports or ports[clock].direction != "input":
        raise BehaviorError("clock is not an input")
    snapshot = hashlib.sha256(source.encode()).hexdigest()

    if_match = re.match(r"if\s*\(\s*(\w+)\s*\)\s*begin(.*?)\bend\s*else\s*begin(.*?)\bend\s*$",
                        inner, flags=re.S)
    if if_match:
        reset, reset_text, data_text = if_match.groups()
        if reset not in ports or ports[reset].direction != "input":
            raise BehaviorError("reset is not an input")
        reset_assigns = _assigns(reset_text, ports, snapshot, name)
        data_assigns = _assigns(data_text, ports, snapshot, name)
        if not reset_assigns or not data_assigns:
            raise BehaviorUnsupported("empty reset/data branch")
        if {a.target for a in reset_assigns} != {a.target for a in data_assigns}:
            raise BehaviorUnsupported("reset/data must assign the same registers")
        for assign in reset_assigns:
            value = _constant_value(assign.expr)
            mask = (1 << ports[assign.target].width) - 1
            if value is None or value & mask:
                raise BehaviorUnsupported("only zero synchronous reset is supported")
        process = BProcess(clock, edge, reset, "if", BIf(reset, reset_assigns, data_assigns),
                           {"source": "b.v", "start": always[0].start(),
                            "end": always[0].end()})
    else:
        case_match = re.match(r"case\s*\(\s*(\w+)\s*\)(.*?)\bendcase\b", inner, flags=re.S)
        if not case_match:
            if "else" not in inner:
                raise BehaviorUnsupported("latch (if without else) is unsupported")
            raise BehaviorUnsupported("only one if or case statement is supported")
        selector, case_body = case_match.groups()
        if selector not in ports or ports[selector].direction != "input":
            raise BehaviorError("case selector is not an input")
        items = []
        default = ()
        labels = list(re.finditer(r"(?m)^\s*(default|\d+'[bdhBDH][0-9a-fA-F_]+|\d+)\s*:",
                                  case_body))
        for index, item in enumerate(labels):
            label = item.group(1)
            end = labels[index + 1].start() if index + 1 < len(labels) else len(case_body)
            text = case_body[item.end():end]
            assigns = _assigns(text, ports, snapshot, name)
            if label == "default":
                default = assigns
            else:
                if "'" in label:
                    _width, _base, _digits = re.match(r"(\d+)'([bdhBDH])([0-9a-fA-F_]+)",
                                                      label).groups()
                    value = int(_digits.replace("_", ""),
                                {"b": 2, "d": 10, "h": 16}[_base.lower()])
                else:
                    value = int(label)
                items.append((value, assigns))
        if not items or not default:
            raise BehaviorUnsupported("case requires items and default")
        values = [value for value, _ in items]
        if len(set(values)) != len(values):
            raise BehaviorUnsupported("duplicate case value would make priority ambiguous")
        targets = {a.target for _, assigns in items for a in assigns}
        if any({a.target for a in assigns} != targets for _, assigns in items) or \
           {a.target for a in default} != targets:
            raise BehaviorUnsupported("case branches must assign the same registers")
        process = BProcess(clock, edge, "", "case", BCase(selector, tuple(items), default),
                           {"source": "b.v", "start": always[0].start(),
                            "end": always[0].end()})
    module = BehaviorModule(oid(snapshot, name), name, ports, process)
    version = BehaviorVersion("", SCHEMA, snapshot, module,
                              {"ports": len(ports), "regs": sum(1 for p in ports.values() if p.is_reg)})
    payload = {"schema": SCHEMA, "snapshot": snapshot, "module": version.to_json()["module"]}
    version = BehaviorVersion(hashlib.sha256(json.dumps(payload, sort_keys=True).encode()).hexdigest(),
                              SCHEMA, snapshot, module, version.stats)
    return version


def _exec(assigns, env, state, nba):
    for assign in assigns:
        value = seir_core.evaluate(assign.expr, {**env, **state})
        if assign.blocking:
            state[assign.target] = value
            env[assign.target] = value
        else:
            nba[assign.target] = value


def simulate(version: BehaviorVersion, cycles: int, data: list[dict[str, int]]) -> dict[str, list[int]]:
    """One reset cycle, then data cycles; returns per-register traces."""
    process = version.module.process
    regs = [p.name for p in version.module.ports.values() if p.is_reg and p.direction == "output"]
    state = {name: 0 for name in regs}
    traces = {name: [] for name in regs}
    for cycle in range(cycles):
        env = {p.name: 0 for p in version.module.ports.values() if p.direction == "input"}
        env["clk"] = 0
        nba = {}
        if process.kind == "if":
            if cycle == 0:
                env[process.reset] = 1
            else:
                env[process.reset] = 0
                values = data[cycle - 1] if cycle - 1 < len(data) else {}
                env.update(values)
        else:
            values = data[cycle] if cycle < len(data) else {}
            env.update(values)
        if isinstance(process.body, BIf):
            if env.get(process.body.condition, 0):
                _exec(process.body.reset, env, state, nba)
            else:
                _exec(process.body.data, env, state, nba)
        else:
            selected = env.get(process.body.selector, 0)
            branch = process.body.default
            for value, assigns in process.body.items:
                if value == selected:
                    branch = assigns
                    break
            _exec(branch, env, state, nba)
        state.update(nba)
        for name in regs:
            traces[name].append(state[name])
    return traces


def verify(version: BehaviorVersion, data: list[dict[str, int]]) -> dict[str, Any]:
    has_reset = version.module.process.kind == "if"
    cycles = len(data) + (1 if has_reset else 0)
    traces = simulate(version, cycles, data)
    reset_ok = (all(trace[0] == 0 for trace in traces.values()) if has_reset else True)
    data_ok = True
    for name, trace in traces.items():
        width = version.module.ports[name].width
        mask = (1 << width) - 1
        source = data if not has_reset else [{"__reset": 0}] + data
        expected = []
        for item in source:
            if "__reset" in item:
                expected.append(0)
            else:
                expected.append(int(item.get(name, 0)) & mask)
        if trace != expected:
            data_ok = False
    return {"mode": "bounded", "cycles": cycles, "reset_ok": reset_ok,
            "data_ok": data_ok, "status": "checked_bounded" if reset_ok and data_ok else "refuted",
            "traces": traces}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--top", default="")
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    try:
        version = parse(Path(args.source).read_text(encoding="utf-8"), args.top or None)
    except (BehaviorError, OSError) as exc:
        print(f"FAIL behavior: {exc}", file=sys.stderr)
        return 2
    Path(args.out).write_text(json.dumps(version.to_json(), indent=2, ensure_ascii=False),
                              encoding="utf-8")
    print(f"SEIR-behavior version={version.id[:12]} module={version.module.name} "
          f"regs={version.stats['regs']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
