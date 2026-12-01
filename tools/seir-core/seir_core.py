#!/usr/bin/env python3
"""SEIR phase-1 prototype: single-file, single-module, fixed-width 2-state
continuous assignments only.

This is deliberately much smaller than the SEIR architecture in
docs/architecture/rtl-editing-ir/.  It provides the first executable semantic
objects and rejects everything outside the declared slice instead of guessing.

Supported:
  module m(input [3:0] a, b, output [3:0] y);
    assign y = a + b;
  endmodule

Operators: ~ + - & | ^ and parentheses; sized 2-state literals (4'd3, 8'hff).
Explicit width conversion is represented as a `convert` node.

Rejected: macros/includes, multiple modules, parameters, signed, four-state
literals, bit-selects/concat, always/if/case, multiple drivers.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import uuid
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Any

SCHEMA = "sigflow.seir/0.1"
NAMESPACE = uuid.UUID("a7f1d7d2-6dbb-4f4c-9c79-2f7f0f7f6d10")


class SeirError(ValueError):
    pass


class Unsupported(SeirError):
    pass


class Invalid(SeirError):
    pass


@dataclass(frozen=True)
class Origin:
    source: str
    start: int
    end: int
    spelling: str = "exact"

    def to_json(self) -> dict[str, Any]:
        return {"source": self.source, "start": self.start, "end": self.end,
                "spelling": self.spelling}


@dataclass(frozen=True)
class SeirType:
    width: int
    signed: bool = False
    domain: str = "2state"

    def to_json(self) -> dict[str, Any]:
        return {"width": self.width, "signed": self.signed, "domain": self.domain}


@dataclass(frozen=True)
class Expr:
    id: str
    kind: str
    type: SeirType
    operands: tuple["Expr", ...] = ()
    payload: dict[str, Any] = field(default_factory=dict)
    origin: Origin | None = None

    def to_json(self) -> dict[str, Any]:
        return {
            "id": self.id, "kind": self.kind, "type": self.type.to_json(),
            "operands": [o.to_json() for o in self.operands],
            "payload": self.payload,
            "origin": self.origin.to_json() if self.origin else None,
        }


@dataclass(frozen=True)
class Port:
    id: str
    name: str
    direction: str
    type: SeirType
    origin: Origin

    def to_json(self) -> dict[str, Any]:
        return {"id": self.id, "name": self.name, "direction": self.direction,
                "type": self.type.to_json(), "origin": self.origin.to_json()}


@dataclass(frozen=True)
class Assign:
    id: str
    lhs: str
    expr: Expr
    origin: Origin

    def to_json(self) -> dict[str, Any]:
        return {"id": self.id, "kind": "continuous-assign", "lhs": self.lhs,
                "expr": self.expr.to_json(), "origin": self.origin.to_json()}


@dataclass(frozen=True)
class Module:
    id: str
    name: str
    ports: dict[str, Port]
    assigns: tuple[Assign, ...]
    origin: Origin

    def to_json(self) -> dict[str, Any]:
        return {"id": self.id, "name": self.name,
                "ports": [p.to_json() for p in self.ports.values()],
                "assigns": [a.to_json() for a in self.assigns],
                "origin": self.origin.to_json()}


@dataclass(frozen=True)
class Snapshot:
    id: str
    files: dict[str, str]          # logical path -> sha256
    bytes: dict[str, bytes]
    config: dict[str, Any]

    def to_json(self) -> dict[str, Any]:
        return {"id": self.id, "files": self.files, "config": self.config}


@dataclass(frozen=True)
class IrVersion:
    id: str
    schema: str
    snapshot: Snapshot
    module: Module
    stats: dict[str, int]
    unsupported: tuple[str, ...] = ()

    def to_json(self) -> dict[str, Any]:
        return {"schema": self.schema, "version": self.id,
                "snapshot": self.snapshot.to_json(), "module": self.module.to_json(),
                "stats": self.stats, "unsupported": list(self.unsupported)}


# ---------------------------------------------------------------- freeze
def freeze(path: str | Path, config: dict[str, Any] | None = None) -> Snapshot:
    path = Path(path)
    data = path.read_bytes()
    logical = path.name
    digest = hashlib.sha256(data).hexdigest()
    snapshot_id = hashlib.sha256(
        json.dumps({"files": {logical: digest}, "config": config or {}},
                   sort_keys=True).encode()).hexdigest()
    return Snapshot(snapshot_id, {logical: digest}, {logical: data}, config or {})


# ---------------------------------------------------------------- lexer/parser
TOKEN = re.compile(r"\s*(?:(\d+)'([bdhBDH])([0-9a-fA-F_]+)|([A-Za-z_]\w*)|(~|\+|-|&|\||\^|\(|\)))")
IDENT = re.compile(r"^[A-Za-z_]\w*$")
SIZED = re.compile(r"^(\d+)'([bdhBDH])([0-9a-fA-F_]+)$")


def tokenize(text: str, base: int) -> list[tuple[str, str, int, int]]:
    tokens: list[tuple[str, str, int, int]] = []
    pos = 0
    while pos < len(text):
        match = TOKEN.match(text, pos)
        if not match:
            if text[pos:].strip():
                raise Unsupported(f"unsupported expression syntax near {text[pos:pos+30]!r}")
            break
        width, base_kind, digits, ident, op = match.groups()
        if width:
            start = base + match.start(1)
        elif ident:
            start = base + match.start(4)
        else:
            start = base + match.start(5)
        end = base + match.end()
        if width:
            tokens.append(("literal", f"{width}'{base_kind}{digits}", start, end))
        elif ident:
            tokens.append(("ident", ident, start, end))
        else:
            tokens.append(("op", op, start, end))
        pos = match.end()
    return tokens


class ExprParser:
    PRECEDENCE = {"|": 1, "^": 2, "&": 3, "+": 4, "-": 4}

    def __init__(self, tokens, snapshot: Snapshot, source: str, top: str,
                 site: str = "r"):
        self.tokens = tokens
        self.i = 0
        self.snapshot = snapshot
        self.source = source
        self.top = top
        # Stable site key: the enclosing assign's target. Node IDs must not
        # depend on the snapshot ID, otherwise an unrelated edit anywhere in the
        # file re-keys every node and no module can be reused across snapshots.
        self.site = site
        self.serial = 0

    def oid(self, slot: str) -> str:
        return str(uuid.uuid5(NAMESPACE, f"{self.top}|{self.site}|{slot}"))

    def peek(self, offset=0):
        j = self.i + offset
        return self.tokens[j] if j < len(self.tokens) else None

    def take(self):
        token = self.peek()
        if token is None:
            raise Invalid("unexpected end of expression")
        self.i += 1
        return token

    def parse(self, min_prec=0, slot: str = "r") -> Expr:
        token = self.take()
        kind, text, start, end = token
        if kind == "literal":
            match = SIZED.match(text)
            if not match:
                raise Unsupported(f"unsupported literal {text!r}")
            width = int(match.group(1))
            digits = match.group(3).replace("_", "")
            base = {"b": 2, "d": 10, "h": 16}[match.group(2).lower()]
            if any(ch in digits.lower() for ch in "xz"):
                raise Unsupported("four-state literal is outside phase-1 scope")
            try:
                value = int(digits, base)
            except ValueError as exc:
                raise Invalid(f"bad literal {text!r}") from exc
            expr = Expr(self.oid(slot), "literal", SeirType(width),
                        payload={"value": value, "text": text},
                        origin=Origin(self.source, start, end))
        elif kind == "ident":
            if text not in self.ports:
                raise Unsupported(f"identifier {text!r} is not a phase-1 port")
            expr = Expr(self.oid(slot), "read", self.ports[text].type,
                        payload={"name": text}, origin=Origin(self.source, start, end))
        elif kind == "op" and text == "~":
            operand = self.parse(5, slot + "0")
            expr = Expr(self.oid(slot), "not", operand.type,
                        (operand,), {"op": "~"}, Origin(self.source, start, operand.origin.end))
        elif kind == "op" and text == "(":
            expr = self.parse(0, slot)
            close = self.take()
            if close[0] != "op" or close[1] != ")":
                raise Invalid("missing closing parenthesis")
            expr = Expr(expr.id, expr.kind, expr.type, expr.operands, expr.payload, expr.origin)
        else:
            raise Invalid(f"unexpected token {text!r}")

        while True:
            nxt = self.peek()
            if nxt is None or nxt[0] != "op" or nxt[1] not in self.PRECEDENCE:
                break
            op = nxt[1]
            prec = self.PRECEDENCE[op]
            if prec < min_prec:
                break
            self.take()
            # Both children and the node itself need slots that are unique
            # within this site: `((a+b)+a)` parses `a` twice as a right operand.
            right_slot = f"{slot}r{self.serial}"
            node_slot = f"{slot}b{self.serial}"
            self.serial += 1
            right = self.parse(prec + 1, right_slot)
            width = max(expr.type.width, right.type.width)
            expr = Expr(self.oid(node_slot), "binary",
                        SeirType(width), (expr, right),
                        {"op": op, "op_start": nxt[2], "op_end": nxt[3]},
                        Origin(self.source, start, right.origin.end))
        return expr



def contextualize(expr: Expr, context_width: int) -> Expr:
    """Propagate an expression context width into nested operators."""
    if expr.kind not in ("binary", "not"):
        return expr
    width = max(expr.type.width, context_width)
    children = tuple(contextualize(child, width) for child in expr.operands)
    return replace(expr, type=SeirType(width, False, "2state"), operands=children)

def convert(expr: Expr, target: SeirType, snapshot: Snapshot, source: str, top: str) -> Expr:
    if expr.type.width == target.width and expr.type.signed == target.signed:
        return expr
    kind = "zero_extend" if expr.type.width < target.width else "truncate"
    oid = str(uuid.uuid5(NAMESPACE, f"{top}|convert:{expr.id}:{target.width}"))
    return Expr(oid, "convert", target, (expr,),
                {"kind": kind, "from": expr.type.width, "to": target.width},
                expr.origin)


def strip_comments(text: str) -> str:
    def blank(match):
        return " " * (match.end() - match.start())
    text = re.sub(r"/\*.*?\*/", blank, text, flags=re.S)
    text = re.sub(r"//[^\n]*", blank, text)
    return text


def parse_module(snapshot: Snapshot, top: str | None = None, *,
                 cache=None) -> Module:
    if len(snapshot.files) != 1:
        raise Unsupported("phase 1 accepts exactly one source file")
    logical, data = next(iter(snapshot.bytes.items()))
    try:
        data.decode("utf-8")  # validate encoding before byte-indexed parsing
        text = data.decode("latin-1")  # one character per byte for source offsets
    except UnicodeDecodeError as exc:
        raise Invalid("source is not UTF-8") from exc
    cleaned = strip_comments(text)
    if "`" in cleaned:
        raise Unsupported("macros/includes/preprocessor are outside phase-1 scope")
    modules = list(re.finditer(r"\bmodule\s+([A-Za-z_]\w*)\s*\((.*?)\)\s*;(.*?)\bendmodule\b",
                               cleaned, flags=re.S))
    if len(modules) != 1:
        raise Unsupported("phase 1 accepts exactly one module")
    match = modules[0]
    if cleaned[:match.start()].strip() or cleaned[match.end():].strip():
        raise Unsupported("text outside the module is outside phase-1 scope")
    name = match.group(1)
    if top and top != name:
        raise Invalid(f"top {top!r} does not match module {name!r}")
    header_start = match.start(2)
    header = match.group(2)
    body = match.group(3)
    if "parameter" in header or "#" in match.group(0)[:match.start(2) - match.start(0)]:
        raise Unsupported("parameters are outside phase-1 scope")

    # Module-level reuse: the key is the module text, not the file, so an edit
    # outside the module (a header comment) reuses the parsed body. Origins are
    # absolute byte offsets, so a reused module is rebased by the start delta.
    cache_key = None
    if cache is not None:
        cache_key = (SCHEMA, name, top or "",
                     hashlib.sha256(cleaned[match.start():match.end()].encode("latin-1")).hexdigest())
        cached = cache.get(cache_key)
        if cached is not None:
            cached_module, cached_start = cached
            return shift_module(cached_module, match.start() - cached_start)

    port_specs: list[tuple[str, int, str, int, int]] = []  # name,width,dir,start,end
    direction = None
    width = None
    position = 0
    for raw in header.split(","):
        segment = raw.strip()
        if not segment:
            continue
        pos_in_header = header.find(segment, position)
        if pos_in_header < 0:
            raise Invalid("cannot locate port token")
        position = pos_in_header + len(segment)
        direction_match = re.match(r"(input|output|inout)\b", segment)
        if direction_match:
            direction = direction_match.group(1)
            width = None
            rest = segment[direction_match.end():].strip()
        else:
            if direction is None:
                raise Invalid("port declaration lacks direction")
            rest = segment
        range_match = re.match(r"\[(\d+):(\d+)\]\s*(.*)$", rest)
        if range_match:
            msb, lsb = int(range_match.group(1)), int(range_match.group(2))
            if msb < lsb:
                raise Unsupported("ascending ranges are outside phase-1 scope")
            width = msb - lsb + 1
            rest = range_match.group(3).strip()
        elif rest.startswith("["):
            raise Unsupported("unparsed port range")
        if "signed" in rest:
            raise Unsupported("signed ports are outside phase-1 scope")
        name_match = re.match(r"([A-Za-z_]\w*)$", rest)
        if not name_match:
            raise Unsupported(f"unsupported port declaration {segment!r}")
        pname = name_match.group(1)
        if any(p[0] == pname for p in port_specs):
            raise Invalid(f"duplicate port {pname!r}")
        if direction == "inout":
            raise Unsupported("inout is outside phase-1 scope")
        if width is None:
            raise Invalid(f"port {pname!r} has no range; phase 1 requires fixed-width ports")
        token_start = header_start + pos_in_header + segment.rfind(pname)
        port_specs.append((pname, width, direction, token_start, token_start + len(pname)))

    if not port_specs:
        raise Invalid("module has no ports")
    ports: dict[str, Port] = {}
    for pname, pwidth, pdir, pstart, pend in port_specs:
        port_id = str(uuid.uuid5(NAMESPACE, f"{name}|port:{pname}"))
        ports[pname] = Port(port_id, pname, pdir, SeirType(pwidth, False, "2state"),
                            Origin(logical, pstart, pend))

    parser = ExprParser([], snapshot, logical, name)
    parser.ports = ports
    assigns: list[Assign] = []
    body_start = match.start(3)
    for stmt in re.finditer(r"\bassign\s+([A-Za-z_]\w*)\s*=\s*([^;]+);", body, flags=re.S):
        stmt_start = body_start + stmt.start()
        stmt_end = body_start + stmt.end()
        lhs = stmt.group(1)
        if lhs not in ports:
            raise Unsupported(f"lhs {lhs!r} is not a port; internal signals are phase 2")
        if ports[lhs].direction != "output":
            raise Invalid(f"lhs {lhs!r} is not an output")
        expr_text = stmt.group(2)
        expr_start = body_start + stmt.start(2)
        # Statement-level reuse: an unchanged `assign lhs = ...;` keeps its parse
        # when only other statements changed. The key is the statement text, so a
        # hit is byte-identical and only the origins need rebasing.
        stmt_key = None
        if cache is not None:
            stmt_key = (SCHEMA, "stmt", name, lhs,
                        hashlib.sha256(body[stmt.start():stmt.end()].encode("latin-1")).hexdigest())
            cached_stmt = cache.get(stmt_key)
            if cached_stmt is not None:
                cached_assign, cached_start = cached_stmt
                assigns.append(shift_assign(cached_assign, stmt_start - cached_start))
                continue
        parser.tokens = tokenize(expr_text, expr_start)
        parser.i = 0
        parser.site = lhs
        parser.serial = 0
        expr = parser.parse()
        if parser.i != len(parser.tokens):
            raise Unsupported("trailing tokens in expression")
        def apply_context(node, width):
            width = max(width, node.type.width)
            target = SeirType(width)
            if node.kind in ("binary", "not"):
                return replace(node, type=target,
                               operands=tuple(apply_context(child, width) for child in node.operands))
            return convert(node, target, snapshot, logical, name)
        expr = apply_context(expr, ports[lhs].type.width)
        expr = convert(expr, ports[lhs].type, snapshot, logical, name)
        assign_id = str(uuid.uuid5(NAMESPACE, f"{name}|assign:{lhs}"))
        assign = Assign(assign_id, lhs, expr, Origin(logical, stmt_start, stmt_end))
        assigns.append(assign)
        if cache is not None and stmt_key is not None:
            cache.put(stmt_key, assign, stmt_start)
    leftovers = re.sub(r"\bassign\s+[A-Za-z_]\w*\s*=\s*[^;]+;", "", body, flags=re.S)
    if leftovers.strip():
        raise Unsupported(f"unsupported statement near {leftovers.strip()[:40]!r}")
    if not assigns:
        raise Unsupported("phase 1 requires at least one continuous assign")

    seen = set()
    for assign in assigns:
        if assign.lhs in seen:
            raise Invalid(f"multiple drivers for {assign.lhs!r}")
        seen.add(assign.lhs)
    for pname, port in ports.items():
        if port.direction == "output" and pname not in seen:
            raise Invalid(f"output {pname!r} is undriven")

    module_id = str(uuid.uuid5(NAMESPACE, f"{name}|module"))
    origin = Origin(logical, match.start(), match.end())
    module = Module(module_id, name, ports, tuple(assigns), origin)
    if cache is not None and cache_key is not None:
        cache.put(cache_key, module, match.start())
    return module



def compute_version_id(snapshot_id: str, module_json: dict[str, Any], config: dict[str, Any],
                       schema: str = SCHEMA) -> str:
    payload = {"schema": schema, "snapshot": snapshot_id, "module": module_json,
               "config": config}
    return hashlib.sha256(json.dumps(payload, sort_keys=True).encode()).hexdigest()

def elaborate(snapshot: Snapshot, top: str | None = None, *,
              cache=None) -> IrVersion:
    module = parse_module(snapshot, top, cache=cache)
    stats = {
        "ports": len(module.ports),
        "inputs": sum(1 for p in module.ports.values() if p.direction == "input"),
        "outputs": sum(1 for p in module.ports.values() if p.direction == "output"),
        "assigns": len(module.assigns),
        "exprs": count_exprs(module),
    }
    version = compute_version_id(snapshot.id, module.to_json(), snapshot.config)
    ir = IrVersion(version, SCHEMA, snapshot, module, stats, ())
    errors = validate(ir)
    if errors:
        raise Invalid("; ".join(errors))
    return ir


def count_exprs(module: Module) -> int:
    def count(expr: Expr) -> int:
        return 1 + sum(count(child) for child in expr.operands)
    return sum(count(a.expr) for a in module.assigns)



def validate(version: IrVersion) -> list[str]:
    """Phase-1 invariants: types, drivers, origins and version identity."""
    errors: list[str] = []
    module = version.module
    recomputed = compute_version_id(version.snapshot.id, module.to_json(),
                                    version.snapshot.config, version.schema)
    if recomputed != version.id:
        errors.append("version ID does not match module/snapshot content")
    drivers: dict[str, int] = {}
    seen_exprs: set[str] = set()

    def check_origin(origin: Origin | None, expected: str | None, label: str) -> None:
        if origin is None:
            errors.append(f"{label}: missing origin")
            return
        if origin.source not in version.snapshot.bytes:
            errors.append(f"{label}: unknown source {origin.source!r}")
            return
        raw = version.snapshot.bytes[origin.source]
        if not (0 <= origin.start <= origin.end <= len(raw)):
            errors.append(f"{label}: origin out of range")
            return
        if expected is not None:
            try:
                actual = raw[origin.start:origin.end].decode("utf-8")
            except UnicodeDecodeError:
                errors.append(f"{label}: origin is not UTF-8")
                return
            if actual != expected:
                errors.append(f"{label}: origin text {actual!r} != {expected!r}")

    check_origin(module.origin, None, "module")
    for port in module.ports.values():
        check_origin(port.origin, port.name, f"port {port.name}")
        if port.type.width <= 0 or port.type.signed or port.type.domain != "2state":
            errors.append(f"port {port.name}: unsupported type {port.type}")
    for assign in module.assigns:
        if assign.lhs not in module.ports:
            errors.append(f"assign {assign.lhs}: lhs is not a port")
            continue
        if module.ports[assign.lhs].direction != "output":
            errors.append(f"assign {assign.lhs}: lhs is not an output")
        drivers[assign.lhs] = drivers.get(assign.lhs, 0) + 1
        if assign.expr.type.width != module.ports[assign.lhs].type.width:
            errors.append(f"assign {assign.lhs}: expression width mismatch")
        check_origin(assign.origin, None, f"assign {assign.lhs}")

        def walk(expr: Expr) -> None:
            if expr.id in seen_exprs:
                errors.append(f"duplicate object ID {expr.id}")
            seen_exprs.add(expr.id)
            if expr.type.width <= 0 or expr.type.signed or expr.type.domain != "2state":
                errors.append(f"expr {expr.id}: unsupported type")
            if expr.kind == "read":
                name = expr.payload.get("name")
                if name not in module.ports:
                    errors.append(f"read {name!r}: unknown port")
                else:
                    check_origin(expr.origin, name, f"read {name}")
            elif expr.kind == "literal":
                check_origin(expr.origin, expr.payload.get("text"), f"literal {expr.id}")
            elif expr.kind == "binary":
                if len(expr.operands) != 2:
                    errors.append(f"binary {expr.id}: operand count")
                else:
                    expected = max(o.type.width for o in expr.operands)
                    if expr.type.width != expected:
                        errors.append(f"binary {expr.id}: result width mismatch")
            elif expr.kind == "not":
                if len(expr.operands) != 1:
                    errors.append(f"not {expr.id}: operand count")
            elif expr.kind == "convert":
                if len(expr.operands) != 1:
                    errors.append(f"convert {expr.id}: operand count")
                elif expr.payload.get("to") != expr.type.width:
                    errors.append(f"convert {expr.id}: target width mismatch")
            else:
                errors.append(f"expr {expr.id}: unknown kind {expr.kind}")
            for child in expr.operands:
                walk(child)

        walk(assign.expr)
    for name, count in drivers.items():
        if count > 1:
            errors.append(f"{name}: multiple drivers")
    for port in module.ports.values():
        if port.direction == "output" and port.name not in drivers:
            errors.append(f"output {port.name}: undriven")
    return errors

# ---------------------------------------------------------------- module reuse
def _shift_origin(origin: Origin | None, delta: int) -> Origin | None:
    if origin is None or delta == 0:
        return origin
    return Origin(origin.source, origin.start + delta, origin.end + delta,
                  origin.spelling)


def _shift_expr(expr: Expr, delta: int) -> Expr:
    if delta == 0:
        return expr
    payload = dict(expr.payload)
    # Binary nodes keep the operator's absolute byte span in the payload; the
    # patch generator uses it, so a reused module must rebase it as well.
    for key in ("op_start", "op_end"):
        if isinstance(payload.get(key), int):
            payload[key] += delta
    return replace(expr, origin=_shift_origin(expr.origin, delta), payload=payload,
                   operands=tuple(_shift_expr(child, delta) for child in expr.operands))


def shift_module(module: Module, delta: int) -> Module:
    """Rebase every byte span of a cached module onto a new file position."""
    if delta == 0:
        return module
    ports = {name: replace(port, origin=_shift_origin(port.origin, delta))
             for name, port in module.ports.items()}
    assigns = tuple(replace(assign, origin=_shift_origin(assign.origin, delta),
                            expr=_shift_expr(assign.expr, delta))
                    for assign in module.assigns)
    return replace(module, ports=ports, assigns=assigns,
                   origin=_shift_origin(module.origin, delta))


def shift_assign(assign: Assign, delta: int) -> Assign:
    """Rebase one cached assignment onto a new file position."""
    if delta == 0:
        return assign
    return replace(assign, origin=_shift_origin(assign.origin, delta),
                   expr=_shift_expr(assign.expr, delta))


# ---------------------------------------------------------------- reload
def origin_from_json(obj: dict[str, Any]) -> Origin:
    return Origin(obj["source"], obj["start"], obj["end"],
                  obj.get("spelling", "exact"))


def type_from_json(obj: dict[str, Any]) -> SeirType:
    return SeirType(obj["width"], obj.get("signed", False),
                    obj.get("domain", "2state"))


def expr_from_json(obj: dict[str, Any]) -> Expr:
    origin = obj.get("origin")
    return Expr(obj["id"], obj["kind"], type_from_json(obj["type"]),
                tuple(expr_from_json(o) for o in obj.get("operands", ())),
                dict(obj.get("payload") or {}),
                origin_from_json(origin) if origin else None)


def port_from_json(obj: dict[str, Any]) -> Port:
    return Port(obj["id"], obj["name"], obj["direction"],
                type_from_json(obj["type"]), origin_from_json(obj["origin"]))


def assign_from_json(obj: dict[str, Any]) -> Assign:
    return Assign(obj["id"], obj["lhs"], expr_from_json(obj["expr"]),
                  origin_from_json(obj["origin"]))


def module_from_json(obj: dict[str, Any]) -> Module:
    ports: dict[str, Port] = {}
    for raw in obj["ports"]:
        port = port_from_json(raw)
        ports[port.name] = port
    return Module(obj["id"], obj["name"], ports,
                  tuple(assign_from_json(a) for a in obj["assigns"]),
                  origin_from_json(obj["origin"]))


def version_from_json(doc: dict[str, Any], source_bytes: dict[str, bytes] | None = None,
                      *, verify: bool = True) -> IrVersion:
    """Rebuild a live version from a stored manifest.

    ``to_json`` deliberately omits source bytes, so origins can only be
    checked when the caller supplies the source bytes it just read. Without
    them only the content ID is verified.
    """
    raw_snapshot = doc["snapshot"]
    files = dict(raw_snapshot["files"])
    config = dict(raw_snapshot.get("config") or {})
    if source_bytes is not None:
        for logical, digest in files.items():
            data = source_bytes.get(logical)
            if data is None:
                raise Invalid(f"missing source bytes for {logical!r}")
            if hashlib.sha256(data).hexdigest() != digest:
                raise Invalid(f"source {logical!r} does not match the stored digest")
    snapshot = Snapshot(raw_snapshot["id"], files, dict(source_bytes or {}), config)
    module = module_from_json(doc["module"])
    version = IrVersion(doc["version"], doc["schema"], snapshot, module,
                        dict(doc.get("stats") or {}),
                        tuple(doc.get("unsupported") or ()))
    recomputed = compute_version_id(snapshot.id, module.to_json(), config,
                                    version.schema)
    if recomputed != version.id:
        raise Invalid("stored version ID does not match stored content")
    if verify and source_bytes is not None:
        errors = validate(version)
        if errors:
            raise Invalid("; ".join(errors))
    return version


# ---------------------------------------------------------------- evaluator
OPS = {"+": lambda a, b: a + b, "-": lambda a, b: a - b,
       "&": lambda a, b: a & b, "|": lambda a, b: a | b, "^": lambda a, b: a ^ b}


def evaluate(expr: Expr, env: dict[str, int]) -> int:
    if expr.kind == "literal":
        return expr.payload["value"] & ((1 << expr.type.width) - 1)
    if expr.kind == "read":
        return env[expr.payload["name"]] & ((1 << expr.type.width) - 1)
    if expr.kind == "not":
        return (~evaluate(expr.operands[0], env)) & ((1 << expr.type.width) - 1)
    if expr.kind == "binary":
        width = expr.type.width
        mask = (1 << width) - 1
        left = evaluate(expr.operands[0], env) & mask
        right = evaluate(expr.operands[1], env) & mask
        return OPS[expr.payload["op"]](left, right) & mask
    if expr.kind == "convert":
        value = evaluate(expr.operands[0], env)
        return value & ((1 << expr.type.width) - 1)
    raise AssertionError(expr.kind)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--top", default="")
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    try:
        snapshot = freeze(args.source, {"top": args.top})
        version = elaborate(snapshot, args.top or None)
    except (SeirError, OSError, UnicodeDecodeError) as exc:
        print(f"FAIL seir: {exc}", file=sys.stderr)
        return 2
    Path(args.out).write_text(json.dumps(version.to_json(), indent=2, ensure_ascii=False),
                              encoding="utf-8")
    print(f"SEIR version={version.id[:12]} module={version.module.name} "
          f"ports={version.stats['ports']} assigns={version.stats['assigns']} "
          f"exprs={version.stats['exprs']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
