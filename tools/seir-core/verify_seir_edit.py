#!/usr/bin/env python3
"""Phase 3 prototype regression: EditIntent -> PatchPlan, no disk writes."""
from __future__ import annotations

import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_core as seir  # noqa: E402
import seir_edit as edit  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def load(name):
    path = HERE / "tests" / name
    version = seir.elaborate(seir.freeze(path, {"top": "m"}), "m")
    return path, version


def main() -> int:
    path, version = load("assign.v")
    original = path.read_bytes()
    root = version.module.assigns[0].expr
    tx = edit.begin(version, edit.EditIntent(version.id, root.id, "-"))
    check(tx.status == "validated" and tx.plan.check_status == "checked_exhaustive",
          "transaction validated with bounded reference")
    check(len(tx.plan.edits) == 1 and tx.plan.edits[0].old == "+" and
          tx.plan.edits[0].new == "-", "one operator edit", str(tx.plan.edits))
    patched = edit.apply_plan(version, tx.plan)
    check(patched == original[:tx.plan.edits[0].start] + b"-" +
          original[tx.plan.edits[0].end:], "patch changes only the operator byte")
    check(path.read_bytes() == original, "source file is untouched")
    candidate = seir.elaborate(
        edit.snapshot_from_bytes("assign.v", patched, version.snapshot.config), "m")
    check(candidate.module.assigns[0].expr.payload["op"] == "-",
          "candidate reparses to the requested operator")

    _, nested = load("nested.v")
    inner = nested.module.assigns[0].expr.operands[0]
    tx = edit.begin(nested, edit.EditIntent(nested.id, inner.id, "-"))
    patched = edit.apply_plan(nested, tx.plan)
    check(b"(a-b)+c" in patched, "nested inner operator patched only", patched.decode())

    try:
        edit.begin(version, edit.EditIntent("stale", root.id, "-"))
    except edit.StaleVersion:
        check(True, "stale base rejected")
    else:
        check(False, "stale base rejected")

    read = root.operands[0]
    try:
        edit.begin(version, edit.EditIntent(version.id, read.id, "-"))
    except edit.UnsupportedEdit:
        check(True, "non-operator target rejected")
    else:
        check(False, "non-operator target rejected")

    try:
        edit.begin(version, edit.EditIntent(version.id, root.id, "?"))
    except edit.UnsupportedEdit:
        check(True, "unsupported operator rejected")
    else:
        check(False, "unsupported operator rejected")

    tx = edit.begin(version, edit.EditIntent(version.id, root.id, "-"))
    tampered = bytearray(original)
    tampered[tx.plan.edits[0].start] = ord("&")
    try:
        class Stale:
            snapshot = type("S", (), {"bytes": {"assign.v": bytes(tampered)}})()
        edit.apply_plan(Stale(), tx.plan)  # type: ignore[arg-type]
    except edit.EditError:
        check(True, "patch precondition checked before apply")
    else:
        check(False, "patch precondition checked before apply")

    # Use-site rewire: a -> c, only the read token changes.
    _, rewire = load("rewire.v")
    read = rewire.module.assigns[0].expr.operands[0]
    tx = edit.begin(rewire, edit.EditIntent(rewire.id, read.id, frame=(), kind="rewire",
                                            new_signal="c"))
    patched = edit.apply_plan(rewire, tx.plan)
    check(b"assign y = c + b;" in patched, "use-site rewire patches only the read token",
          patched.decode())
    check(tx.plan.reference.mode == "exhaustive" and
          tx.plan.reference.target_changed > 0, "rewire reference is exhaustive",
          str(tx.plan.reference))

    # Frame: edit y, preserve z.
    _, two = load("two.v")
    y_expr = two.module.assigns[0].expr
    tx = edit.begin(two, edit.EditIntent(two.id, y_expr.id, "-", ("z",)))
    check(tx.plan.reference.mode == "exhaustive" and tx.plan.reference.checked == 256,
          "two-output reference checks all 256 inputs", str(tx.plan.reference))
    check(tx.plan.reference.frame_preserved and tx.plan.frame == ("z",),
          "frame z is preserved")

    # Sampled mode must not present itself as exhaustive.
    _, wide = load("wide.v")
    root = wide.module.assigns[0].expr
    tx = edit.begin(wide, edit.EditIntent(wide.id, root.id, "-"))
    check(tx.status == "sampled" and tx.plan.check_status == "checked_sampled" and
          tx.plan.reference.mode == "sampled" and tx.plan.reference.intent_match,
          "8-bit inputs are sampled and labeled sampled", str(tx.plan.reference))

    # Empty frame conservatively includes every other output.
    _, two = load("two.v")
    y_expr = two.module.assigns[0].expr
    tx = edit.begin(two, edit.EditIntent(two.id, y_expr.id, "-"))
    check(tx.plan.frame == ("z",) and tx.plan.reference.frame == ("z",),
          "empty frame is inferred as all other outputs", str(tx.plan.frame))

    # Width mismatch on rewire.
    _, rewire = load("rewire.v")
    read = rewire.module.assigns[0].expr.operands[0]
    try:
        edit.begin(rewire, edit.EditIntent(rewire.id, read.id, kind="rewire",
                                           new_signal="d"))
    except edit.UnsupportedEdit:
        check(True, "rewire width mismatch rejected")
    else:
        check(False, "rewire width mismatch rejected")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 3 prototype (intent/plan/apply, operator + rewire, reference/frame, no disk write)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
