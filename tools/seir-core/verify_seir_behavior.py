#!/usr/bin/env python3
"""Phase-5 multi-register/case behavior regression."""
from __future__ import annotations

import sys
from dataclasses import replace
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_behavior as behavior  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def load(name):
    return behavior.parse((HERE / "tests" / name).read_text(encoding="utf-8"), "m")


def main() -> int:
    multi = load("seq_multi.v")
    check(multi.schema == "sigflow.seir-behavior/0.1" and multi.stats["regs"] == 2,
          "multi-register schema/stats", str(multi.stats))
    report = behavior.verify(multi, [
        {"d": 3, "e": 5, "q": 3, "r": 5},
        {"d": 7, "e": 9, "q": 7, "r": 9},
    ])
    check(report["status"] == "checked_bounded" and
          report["traces"] == {"q": [0, 3, 7], "r": [0, 5, 9]},
          "multi-register reset/data trace", str(report))

    case = load("seq_case.v")
    report = behavior.verify(case, [
        {"sel": 0, "a": 3, "b": 7, "q": 3},
        {"sel": 1, "a": 3, "b": 7, "q": 7},
        {"sel": 3, "a": 3, "b": 7, "q": 0},
    ])
    check(report["status"] == "checked_bounded" and report["traces"]["q"] == [3, 7, 0],
          "case item and default trace", str(report))

    # Wrong reset on one register must be refuted.
    process = multi.module.process
    body = process.body
    bad_reset = replace(body, reset=(replace(body.reset[0], expr=seir_literal(1)),
                                     body.reset[1]))
    bad = replace(multi, module=replace(
        multi.module, process=replace(process, body=bad_reset)))
    report = behavior.verify(bad, [{"d": 3, "e": 5, "q": 3, "r": 5}])
    check(report["status"] == "refuted" and not report["reset_ok"],
          "wrong reset register is refuted", str(report))

    # Wrong case item must be refuted.
    process = case.module.process
    body = process.body
    bad_items = ((0, (replace(body.items[0][1][0], expr=seir_literal(9)),)),
                 body.items[1])
    bad = replace(case, module=replace(
        case.module, process=replace(process, body=replace(body, items=bad_items))))
    report = behavior.verify(bad, [{"sel": 0, "a": 3, "b": 7, "q": 3}])
    check(report["status"] == "refuted" and not report["data_ok"],
          "wrong case item is refuted", str(report))

    try:
        load("seq_dup_case.v")
    except behavior.BehaviorUnsupported:
        check(True, "duplicate case value rejected")
    else:
        check(False, "duplicate case value rejected")

    blocking = load("seq_blocking.v")
    report = behavior.verify(blocking, [
        {"d": 3, "q": 3, "r": 3},
        {"d": 7, "q": 7, "r": 7},
    ])
    check(report["status"] == "checked_bounded" and
          report["traces"] == {"q": [0, 3, 7], "r": [0, 3, 7]},
          "blocking chain updates same cycle", str(report))

    nba = load("seq_nba_chain.v")
    report = behavior.verify(nba, [
        {"d": 3, "q": 3, "r": 0},
        {"d": 7, "q": 7, "r": 3},
    ])
    check(report["status"] == "checked_bounded" and
          report["traces"]["r"] == [0, 0, 3],
          "NBA chain lags one cycle", str(report))

    # Regression: a nested statement inside a branch must be rejected, not
    # flattened into an unconditional assignment list. The rejected shape used
    # to yield q=0 for d=0, where RTL sets q=1.
    for name, label in (("seq_nested_if.v", "nested if inside a data branch"),
                        ("seq_nested_case.v", "nested if inside a case item")):
        try:
            load(name)
        except behavior.BehaviorUnsupported as exc:
            check("flat list of assignments" in str(exc), f"{label} rejected", str(exc))
        else:
            check(False, f"{label} rejected")

    try:
        load("seq_dup_assign.v")
    except behavior.BehaviorUnsupported as exc:
        check("multiple assignments" in str(exc),
              "duplicate assignment in one branch rejected", str(exc))
    else:
        check(False, "duplicate assignment in one branch rejected")

    # Regression: a new direction keyword starts a new declaration, so a
    # 1-bit reg declared after `input [3:0] d` must stay 1 bit wide.
    inherit = load("seq_width_inherit.v")
    widths = {name: port.width for name, port in inherit.module.ports.items()}
    check(widths["d"] == 4 and widths["q"] == 1,
          "port width is not inherited across a direction keyword", str(widths))
    report = behavior.verify(inherit, [{"d": 2, "q": 0}, {"d": 3, "q": 1}])
    check(report["status"] == "checked_bounded" and
          report["traces"]["q"] == [0, 0, 1],
          "1-bit register truncates the 4-bit input", str(report))

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 5 multi-register/case bounded behavior")
    return 0


def seir_literal(value):
    import seir_core
    return seir_core.Expr("literal", "literal", seir_core.SeirType(4),
                          payload={"value": value, "text": f"4'd{value}"})


if __name__ == "__main__":
    sys.exit(main())
