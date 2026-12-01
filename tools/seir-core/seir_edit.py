#!/usr/bin/env python3
"""Phase-3 prototype: isolated SEIR edit transactions.

Scope: binary operator replacement and read rewire on the declared phase-1
subset.  It produces a local PatchPlan, reparses the candidate, and runs an
independent exhaustive/sampled reference over the declared frame.  It never
writes source files and never claims unbounded equivalence.
"""
from __future__ import annotations

import hashlib
import itertools
import json
import random
from dataclasses import dataclass, replace
from typing import Any

import seir_core


class EditError(ValueError):
    pass


class StaleVersion(EditError):
    pass


class UnsupportedEdit(EditError):
    pass


ALLOWED_OPS = {"+", "-", "&", "|", "^"}


@dataclass(frozen=True)
class EditIntent:
    base_version: str
    target_expr: str
    new_op: str = ""
    frame: tuple[str, ...] = ()
    policy: str = "operator-replace"
    kind: str = "operator"          # operator | rewire
    new_signal: str = ""


@dataclass(frozen=True)
class EditOp:
    kind: str
    target_expr: str
    old_value: str
    new_value: str


@dataclass(frozen=True)
class PatchEdit:
    source: str
    start: int
    end: int
    old: str
    new: str


@dataclass(frozen=True)
class ReferenceReport:
    mode: str
    checked: int
    frame: tuple[str, ...]
    frame_preserved: bool
    target_changed: int
    intent_match: bool
    candidate_checked: int


@dataclass(frozen=True)
class PatchPlan:
    version: str
    candidate_version: str
    source: str
    edits: tuple[PatchEdit, ...]
    old_sha256: str
    new_sha256: str
    frame: tuple[str, ...]
    reference: ReferenceReport
    check_status: str = "unchecked"


@dataclass(frozen=True)
class Transaction:
    intent: EditIntent
    op: EditOp
    plan: PatchPlan
    status: str = "validated"


def find_expr(module: seir_core.Module, expr_id: str):
    def walk(expr):
        if expr.id == expr_id:
            return expr
        for child in expr.operands:
            found = walk(child)
            if found is not None:
                return found
        return None
    for assign in module.assigns:
        found = walk(assign.expr)
        if found is not None:
            return found
    return None


def find_assign(module: seir_core.Module, expr_id: str):
    def has(expr):
        return expr.id == expr_id or any(has(child) for child in expr.operands)
    for assign in module.assigns:
        if has(assign.expr):
            return assign
    return None


def replace_expr(expr: seir_core.Expr, target: str, kind: str, value: str):
    if expr.id == target:
        if kind == "operator":
            if expr.kind != "binary":
                raise UnsupportedEdit("target is not a binary operator")
            if value not in ALLOWED_OPS:
                raise UnsupportedEdit(f"unsupported operator {value!r}")
            if "op_start" not in expr.payload or "op_end" not in expr.payload:
                raise UnsupportedEdit("target has no operator byte span")
            return replace(expr, payload={**expr.payload, "op": value})
        if kind == "rewire":
            if expr.kind != "read":
                raise UnsupportedEdit("rewire target is not a read")
            return replace(expr, payload={**expr.payload, "name": value})
        raise UnsupportedEdit(f"unsupported edit kind {kind!r}")
    children = tuple(replace_expr(child, target, kind, value) for child in expr.operands)
    if children == expr.operands:
        return expr
    return replace(expr, operands=children)


def snapshot_from_bytes(name: str, data: bytes, config: dict[str, Any]) -> seir_core.Snapshot:
    digest = hashlib.sha256(data).hexdigest()
    sid = hashlib.sha256(json.dumps({"files": {name: digest}, "config": config},
                                    sort_keys=True).encode()).hexdigest()
    return seir_core.Snapshot(sid, {name: digest}, {name: data}, config)


def evaluate_output(module: seir_core.Module, output: str, env: dict[str, int]) -> int:
    for assign in module.assigns:
        if assign.lhs == output:
            return seir_core.evaluate(assign.expr, env)
    raise EditError(f"output {output!r} is not assigned")


def reference_check(old: seir_core.Module, expected: seir_core.Module,
                    candidate: seir_core.Module, frame: tuple[str, ...],
                    target_output: str) -> ReferenceReport:
    """Compare candidate against the intended new IR and check the frame.

    `expected` is the in-memory candidate built from the EditIntent; comparing
    candidate against it is the intent check.  Comparing candidate against
    `old` on frame outputs is the preservation check.  Neither direction is a
    proof when the mode is sampled.
    """
    inputs = [p for p in old.ports.values() if p.direction == "input"]
    total = 1
    for port in inputs:
        total *= 1 << port.type.width
    if total <= 4096:
        mode = "exhaustive"
        values = itertools.product(*[range(1 << p.type.width) for p in inputs])
        limit = total
    else:
        mode = "sampled"
        limit = 256
        rng = random.Random(20261113)
        values = ([rng.randrange(1 << p.type.width) for p in inputs] for _ in range(limit))
    outputs = [assign.lhs for assign in old.assigns]
    frame_preserved = True
    intent_match = True
    target_changed = 0
    checked = 0
    for combination in values:
        env = {p.name: value for p, value in zip(inputs, combination)}
        checked += 1
        for output in outputs:
            try:
                expected_value = evaluate_output(expected, output, env)
                candidate_value = evaluate_output(candidate, output, env)
            except EditError:
                intent_match = False
                continue
            if expected_value != candidate_value:
                intent_match = False
        for output in frame:
            if output == target_output:
                raise EditError("frame must not include the edited output")
            if evaluate_output(old, output, env) != evaluate_output(candidate, output, env):
                frame_preserved = False
        if evaluate_output(old, target_output, env) != evaluate_output(candidate, target_output, env):
            target_changed += 1
    return ReferenceReport(mode, checked, frame, frame_preserved, target_changed,
                           intent_match, checked)


def begin(version: seir_core.IrVersion, intent: EditIntent,
          mapping=None) -> Transaction:
    if intent.base_version != version.id:
        raise StaleVersion("base version does not match the current SEIR version")
    target = find_expr(version.module, intent.target_expr)
    if target is None:
        raise UnsupportedEdit("target expression not found")
    if mapping is not None:
        # Phase-6 admission: optimized/tech/unknown mappings cannot be edited.
        try:
            mapping.require_editable(target.id)
        except Exception as exc:
            raise UnsupportedEdit("mapping refuses edit: " + str(exc)) from exc
    assign = find_assign(version.module, intent.target_expr)
    if assign is None:
        raise UnsupportedEdit("target expression is not in an assignment")
    if assign.lhs in intent.frame:
        raise UnsupportedEdit("frame must not include the edited output")
    other_outputs = tuple(item.lhs for item in version.module.assigns
                          if item.lhs != assign.lhs)
    if intent.frame:
        missing = set(other_outputs) - set(intent.frame)
        extra = set(intent.frame) - set(other_outputs)
        if missing or extra:
            raise UnsupportedEdit("frame must cover exactly the other outputs")
        frame = tuple(intent.frame)
    else:
        # No explicit frame: conservatively preserve every other output.
        frame = other_outputs

    if intent.kind == "operator":
        if target.kind != "binary":
            raise UnsupportedEdit("operator edit requires a binary target")
        old_value = target.payload.get("op", "")
        new_value = intent.new_op
        if new_value not in ALLOWED_OPS:
            raise UnsupportedEdit(f"unsupported operator {new_value!r}")
        if old_value == new_value:
            raise UnsupportedEdit("operator is already the requested value")
        start, end = target.payload.get("op_start"), target.payload.get("op_end")
        expected = old_value
    elif intent.kind == "rewire":
        if target.kind != "read":
            raise UnsupportedEdit("rewire requires a read target")
        replacement = version.module.ports.get(intent.new_signal)
        if replacement is None or replacement.direction != "input":
            raise UnsupportedEdit("rewire target must be an input port")
        if replacement.type.width != target.type.width:
            raise UnsupportedEdit("rewire width mismatch")
        old_value = target.payload.get("name", "")
        new_value = intent.new_signal
        start, end = target.origin.start, target.origin.end
        expected = old_value
    else:
        raise UnsupportedEdit(f"unsupported edit kind {intent.kind!r}")

    if not isinstance(start, int) or not isinstance(end, int):
        raise UnsupportedEdit("target has no editable byte span")
    source_name, source_bytes = next(iter(version.snapshot.bytes.items()))
    if source_bytes[start:end].decode("utf-8", errors="replace") != expected:
        raise UnsupportedEdit("target span does not match the typed expression")
    patched = source_bytes[:start] + new_value.encode() + source_bytes[end:]

    candidate_module = version.module
    for index, item in enumerate(version.module.assigns):
        new_expr = replace_expr(item.expr, target.id, intent.kind, new_value)
        if new_expr is not item.expr:
            candidate_module = replace(
                candidate_module,
                assigns=version.module.assigns[:index] +
                        (replace(item, expr=new_expr),) +
                        version.module.assigns[index + 1:])
            break
    else:
        raise UnsupportedEdit("target expression is not in an assignment")

    candidate_snapshot = snapshot_from_bytes(source_name, patched, version.snapshot.config)
    candidate_ir = seir_core.elaborate(candidate_snapshot, version.module.name)
    if set(candidate_ir.module.ports) != set(version.module.ports):
        raise EditError("candidate changes the port set")
    for name, port in version.module.ports.items():
        other = candidate_ir.module.ports[name]
        if (port.direction, port.type.width) != (other.direction, other.type.width):
            raise EditError(f"candidate changes port {name}")
    for old_assign, new_assign in zip(version.module.assigns, candidate_ir.module.assigns):
        if old_assign.expr.type.width != new_assign.expr.type.width:
            raise EditError("candidate changes expression width")

    report = reference_check(version.module, candidate_module, candidate_ir.module,
                             frame, assign.lhs)
    if not report.intent_match:
        raise EditError("candidate does not match the intended new semantics")
    if not report.frame_preserved:
        raise EditError("frame output changed")
    if report.target_changed == 0:
        raise EditError("edit did not change the target output")

    op = EditOp(intent.kind, target.id, old_value, new_value)
    plan = PatchPlan(
        version=version.id,
        candidate_version=candidate_ir.id,
        source=source_name,
        edits=(PatchEdit(source_name, start, end, old_value, new_value),),
        old_sha256=hashlib.sha256(source_bytes).hexdigest(),
        new_sha256=hashlib.sha256(patched).hexdigest(),
        frame=frame,
        reference=report,
        check_status="checked_exhaustive" if report.mode == "exhaustive" else "checked_sampled",
    )
    return Transaction(intent, op, plan,
                       status="validated" if report.mode == "exhaustive" else "sampled")


def apply_plan(version: seir_core.IrVersion, plan: PatchPlan) -> bytes:
    """Apply in memory; never touches the source file."""
    _, data = next(iter(version.snapshot.bytes.items()))
    output = bytearray(data)
    for edit in sorted(plan.edits, key=lambda item: item.start, reverse=True):
        if output[edit.start:edit.end].decode("utf-8", errors="replace") != edit.old:
            raise EditError("patch precondition no longer matches")
        output[edit.start:edit.end] = edit.new.encode()
    if hashlib.sha256(output).hexdigest() != plan.new_sha256:
        raise EditError("patched bytes do not match the planned hash")
    return bytes(output)
