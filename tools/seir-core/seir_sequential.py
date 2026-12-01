#!/usr/bin/env python3
"""Phase-5 prototype: a small sequential SEIR subset.

Supported:
  - one always block, one clock edge (posedge/negedge);
  - synchronous reset if/else, reset branch assigns constant zero;
  - nonblocking assignment to one output reg;
  - RHS uses the phase-1 combinational expression subset.

Rejected explicitly: async reset, latch (missing else), initial/nonzero init,
case/loops, multiple always blocks, multiple clocks.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import seir_core

SCHEMA = "sigflow.seir-seq/0.1"
NAMESPACE = uuid.UUID("d4a9f1e2-7b3c-4e5d-8a6f-1c2b3d4e5f70")


class SeqError(ValueError):
    pass


class SeqUnsupported(SeqError):
    pass


@dataclass(frozen=True)
class SeqPort:
    name: str
    direction: str
    width: int
    is_reg: bool
    origin: dict[str, Any]


@dataclass(frozen=True)
class NBA:
    target: str
    expr: seir_core.Expr
    origin: dict[str, Any]


@dataclass(frozen=True)
class IfStmt:
    condition: str
    reset_value: int
    reset_width: int
    reset_origin: dict[str, Any]
    data: NBA
    reset_origin_stmt: dict[str, Any]
    data_origin_stmt: dict[str, Any]


@dataclass(frozen=True)
class Process:
    clock: str
    edge: str
    reset: str
    body: IfStmt
    origin: dict[str, Any]


@dataclass(frozen=True)
class SequentialModule:
    id: str
    name: str
    ports: dict[str, SeqPort]
    process: Process
    origin: dict[str, Any]


@dataclass(frozen=True)
class SequentialVersion:
    id: str
    schema: str
    snapshot_sha: str
    module: SequentialModule
    stats: dict[str, int]

    def to_json(self):
        return {"schema": self.schema, "version": self.id,
                "snapshot": self.snapshot_sha,
                "module": {
                    "id": self.module.id, "name": self.module.name,
                    "origin": self.module.origin,
                    "ports": [{"name": p.name, "direction": p.direction,
                               "width": p.width, "reg": p.is_reg,
                               "origin": p.origin}
                              for p in self.module.ports.values()],
                    "process": {
                        "clock": self.module.process.clock,
                        "edge": self.module.process.edge,
                        "reset": self.module.process.reset,
                        "origin": self.module.process.origin,
                        "body": {
                            "condition": self.module.process.body.condition,
                            "reset_value": self.module.process.body.reset_value,
                            "reset_width": self.module.process.body.reset_width,
                            "reset_origin": self.module.process.body.reset_origin,
                            "data": {"target": self.module.process.body.data.target,
                                     "origin": self.module.process.body.data.origin,
                                     "expr": self.module.process.body.data.expr.to_json()},
                        },
                    },
                },
                "stats": self.stats}


def oid(snapshot_sha: str, path: str) -> str:
    return str(uuid.uuid5(NAMESPACE, f"{snapshot_sha}|{path}"))


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", lambda m: " " * len(m.group(0)), text, flags=re.S)
    return re.sub(r"//[^\n]*", lambda m: " " * len(m.group(0)), text)


def parse_module(source: str, top: str | None = None) -> tuple[str, dict[str, SeqPort],
                                                               Process, dict[str, Any]]:
    clean = strip_comments(source)
    if "`" in clean:
        raise SeqUnsupported("macros/includes are outside phase-5 scope")
    if re.search(r"\binitial\b", clean):
        raise SeqUnsupported("initial/nonzero init is outside phase-5 scope")
    if re.search(r"\balways\s*@\s*\([^)]*(?:or|,)[^)]*\)", clean):
        raise SeqUnsupported("async reset/multiple clock edges are outside phase-5 scope")
    if re.search(r"\bcase\b|\bfor\b|\bwhile\b", clean):
        raise SeqUnsupported("case/loops are outside phase-5 scope")
    modules = list(re.finditer(r"\bmodule\s+([A-Za-z_]\w*)\s*\((.*?)\)\s*;(.*?)\bendmodule\b",
                               clean, flags=re.S))
    if len(modules) != 1:
        raise SeqUnsupported("phase 5 accepts exactly one module")
    match = modules[0]
    name = match.group(1)
    if top and top != name:
        raise SeqError(f"top {top!r} does not match {name!r}")
    header, body = match.group(2), match.group(3)
    if "signed" in header or "parameter" in match.group(0)[:match.start(2) - match.start(0)]:
        raise SeqUnsupported("signed/parameters are outside phase-5 scope")

    ports: dict[str, SeqPort] = {}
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
        direction_match = re.match(r"(input|output)\b", segment)
        if direction_match:
            direction = direction_match.group(1)
            # A direction keyword starts a new declaration: the previous range
            # and `reg` do not carry over (`input [3:0] d, output reg q` makes
            # q one bit wide).
            width = None
            reg_state = False
            rest = segment[direction_match.end():].strip()
        elif direction is None:
            raise SeqError("port lacks direction")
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
                raise SeqUnsupported("ascending ranges are outside phase-5 scope")
            width = msb - lsb + 1
            rest = range_match.group(3).strip()
        if "signed" in rest:
            raise SeqUnsupported("signed is outside phase-5 scope")
        name_match = re.match(r"([A-Za-z_]\w*)$", rest)
        if not name_match:
            raise SeqUnsupported(f"unsupported port declaration {segment!r}")
        pname = name_match.group(1)
        if width is None:
            width = 1
        if pname in ports:
            raise SeqError(f"duplicate port {pname!r}")
        start = match.start(2) + at + segment.rfind(pname)
        ports[pname] = SeqPort(pname, direction or "input", width, is_reg,
                               {"source": "seq.v", "start": start, "end": start + len(pname)})

    always = list(re.finditer(
        r"\balways\s*@\s*\(\s*(posedge|negedge)\s+([A-Za-z_]\w*)\s*\)\s*"
        r"(?:begin\s*)?(.*?)(?:end)?\s*;?\s*$", body, flags=re.S))
    if len(always) != 1:
        raise SeqUnsupported("phase 5 accepts exactly one edge-triggered always block")
    edge, clock, inner = always[0].group(1), always[0].group(2), always[0].group(3).strip()
    if clock not in ports or ports[clock].direction != "input":
        raise SeqError("clock is not an input port")

    if_match = re.match(
        r"if\s*\(\s*([A-Za-z_]\w*)\s*\)\s*"
        r"([A-Za-z_]\w*)\s*<=\s*([^;]+);\s*"
        r"else\s+([A-Za-z_]\w*)\s*<=\s*([^;]+);\s*$", inner, flags=re.S)
    if not if_match:
        if "else" not in inner:
            raise SeqUnsupported("latch (if without else) is outside phase-5 scope")
        raise SeqUnsupported("only `if (reset) q <= 0; else q <= expr;` is supported")
    reset, target_reset, reset_text, target_data, data_text = if_match.groups()
    if reset not in ports or ports[reset].direction != "input":
        raise SeqError("reset is not an input")
    if target_reset != target_data:
        raise SeqUnsupported("reset/data must assign the same register")
    target = target_reset
    if target not in ports or ports[target].direction != "output" or not ports[target].is_reg:
        raise SeqUnsupported("target must be an output reg")
    reset_literal = re.fullmatch(r"(\d+)'([bdh])([0-9a-fA-F_]+)|0", reset_text.strip())
    if not reset_literal:
        raise SeqUnsupported("reset branch must assign a constant")
    if reset_text.strip() == "0":
        reset_value = 0
    else:
        width_text, base_kind, digits = reset_literal.groups()
        value = int(digits.replace("_", ""), {"b": 2, "d": 10, "h": 16}[base_kind.lower()])
        reset_value = value
        if int(width_text) != ports[target].width:
            raise SeqError("reset constant width mismatch")
    if reset_value != 0:
        raise SeqUnsupported("only zero synchronous reset is supported")

    # Reuse the phase-1 expression parser over the sequential ports.
    class Ports:
        pass
    fake_ports = {pname: seir_core.Port(oid("ports", pname), p.name, p.direction,
                                       seir_core.SeirType(p.width), seir_core.Origin("seq.v", 0, 0))
                  for pname, p in ports.items()}
    parser = seir_core.ExprParser([], seir_core.Snapshot("seq", {}, {}, {}), "seq.v", name)
    parser.ports = fake_ports
    data_start = match.start(3) + inner.find(data_text)
    parser.tokens = seir_core.tokenize(data_text, data_start)
    parser.i = 0
    data_expr = parser.parse()
    if parser.i != len(parser.tokens):
        raise SeqUnsupported("trailing tokens in data expression")
    data_expr = seir_core.contextualize(data_expr, ports[target].width)
    data_expr = seir_core.convert(data_expr, seir_core.SeirType(ports[target].width),
                                  parser.snapshot, "seq.v", name)

    reset_pos = match.start(3) + inner.find(reset_text)
    data_pos = match.start(3) + inner.find(data_text)
    stmt_origin = {"source": "seq.v", "start": match.start(3), "end": match.end(3)}
    nba = NBA(target, data_expr,
              {"source": "seq.v", "start": data_pos, "end": data_pos + len(data_text)})
    body_stmt = IfStmt(reset, reset_value, ports[target].width,
                       {"source": "seq.v", "start": reset_pos,
                        "end": reset_pos + len(reset_text)},
                       nba, stmt_origin, stmt_origin)
    process = Process(clock, edge, reset, body_stmt,
                      {"source": "seq.v", "start": match.start(3), "end": match.end(3)})
    return name, ports, process, {"source": "seq.v", "start": match.start(), "end": match.end()}


def elaborate(source: str, top: str | None = None) -> SequentialVersion:
    name, ports, process, origin = parse_module(source, top)
    snap = hashlib.sha256(source.encode("utf-8")).hexdigest()
    module = SequentialModule(oid(snap, name), name, ports, process, origin)
    version = SequentialVersion("", SCHEMA, snap, module, {
        "ports": len(ports), "regs": sum(1 for p in ports.values() if p.is_reg),
        "clock_edges": 1, "nba": 1})
    payload = {"schema": SCHEMA, "snapshot": snap, "module": version.to_json()["module"]}
    version = SequentialVersion(
        hashlib.sha256(json.dumps(payload, sort_keys=True).encode()).hexdigest(),
        SCHEMA, snap, module, version.stats)
    return version


def simulate(version: SequentialVersion, cycles: int,
             data: list[int], reset_first: bool = True) -> list[int]:
    width = version.module.ports[version.module.process.body.data.target].width
    state = 0
    trace = []
    for cycle in range(cycles):
        if cycle == 0 and reset_first:
            state = version.module.process.body.reset_value & ((1 << width) - 1)
        else:
            env = {p.name: 0 for p in version.module.ports.values() if p.direction == "input"}
            env["clk"] = 0
            env["rst"] = 0
            value = data[cycle - 1] if cycle - 1 < len(data) else 0
            for p in version.module.ports.values():
                if p.direction == "input" and p.name not in ("clk", "rst"):
                    env[p.name] = value
            state = seir_core.evaluate(version.module.process.body.data.expr, env)
        trace.append(state)
    return trace



@dataclass(frozen=True)
class SeqReport:
    mode: str
    cycles: int
    reset_ok: bool
    data_ok: bool
    status: str          # checked_bounded | refuted
    trace: tuple[int, ...]


def verify(version: SequentialVersion, data: tuple[int, ...] = (3, 7, 9),
           cycles: int = 4) -> SeqReport:
    """Bounded reference: one reset cycle followed by data cycles."""
    width = version.module.ports[version.module.process.body.data.target].width
    mask = (1 << width) - 1
    inputs = [int(value) & mask for value in data][:max(1, cycles - 1)]
    trace = simulate(version, len(inputs) + 1, inputs)
    reset_ok = trace[0] == 0
    expected = [0] + inputs
    data_ok = list(trace) == expected
    return SeqReport("bounded", len(trace), reset_ok, data_ok,
                     "checked_bounded" if reset_ok and data_ok else "refuted",
                     tuple(trace))

def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--top", default="")
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    try:
        version = elaborate(Path(args.source).read_text(encoding="utf-8"), args.top or None)
    except (SeqError, OSError) as exc:
        print(f"FAIL sequential: {exc}", file=sys.stderr)
        return 2
    Path(args.out).write_text(json.dumps(version.to_json(), indent=2, ensure_ascii=False),
                              encoding="utf-8")
    print(f"SEIR-seq version={version.id[:12]} module={version.module.name} "
          f"ports={version.stats['ports']} nba={version.stats['nba']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
