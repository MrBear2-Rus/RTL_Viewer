#!/usr/bin/env python3
"""Phase-5 sequential subset regression."""
from __future__ import annotations

import sys
from dataclasses import replace
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_core  # noqa: E402
import seir_sequential as seq  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def load(name):
    path = HERE / "tests" / name
    return seq.elaborate(path.read_text(encoding="utf-8"), "m")


def main() -> int:
    version = load("seq_sync.v")
    check(version.schema == "sigflow.seir-seq/0.1" and version.module.name == "m",
          "sequential schema/module")
    process = version.module.process
    check(process.clock == "clk" and process.edge == "posedge" and process.reset == "rst",
          "clock/reset metadata", str(process))
    report = seq.verify(version, (3, 7, 9))
    check(report.status == "checked_bounded" and report.reset_ok and report.data_ok and
          report.trace == (0, 3, 7, 9), "reset + three data cycles", str(report))

    # Wrong reset branch: mutation must be refuted at cycle 0.
    bad = replace(version, module=replace(
        version.module, process=replace(
            process, body=replace(process.body, reset_value=1))))
    report = seq.verify(bad)
    check(report.status == "refuted" and not report.reset_ok,
          "wrong reset is refuted", str(report))

    # Wrong data branch: replace d with a constant literal.
    literal = seir_core.Expr("literal", "literal", seir_core.SeirType(4),
                             payload={"value": 0, "text": "4'd0"})
    bad_data = replace(version, module=replace(
        version.module, process=replace(
            process, body=replace(process.body, data=replace(process.body.data, expr=literal)))))
    report = seq.verify(bad_data)
    check(report.status == "refuted" and not report.data_ok,
          "wrong data branch is refuted", str(report))

    # Two cycles: a one-cycle implementation cannot fake the second.
    report = seq.verify(version, (3, 7))
    check(report.trace == (0, 3, 7), "two data cycles bounded", str(report))

    # Regression: a direction keyword starts a new declaration, so a 1-bit reg
    # declared after `input [3:0] d` stays 1 bit wide and truncates the input.
    narrow = seq.elaborate("""
module m(input clk, rst, input [3:0] d, output reg q);
  always @(posedge clk) begin
    if (rst) q <= 1'b0;
    else q <= d;
  end
endmodule
""", "m")
    widths = {name: port.width for name, port in narrow.module.ports.items()}
    check(widths["d"] == 4 and widths["q"] == 1,
          "sequential port width is not inherited across a direction keyword", str(widths))
    report = seq.verify(narrow, (2, 3))
    check(report.trace == (0, 0, 1), "1-bit sequential reg truncates the input", str(report))

    path = HERE / "tests"
    for name, error, label in (
        ("seq_async.v", seq.SeqUnsupported, "async reset rejected"),
        ("seq_latch.v", seq.SeqUnsupported, "latch rejected"),
        ("seq_case.v", seq.SeqUnsupported, "case rejected"),
        ("seq_nonzero.v", seq.SeqUnsupported, "nonzero reset rejected"),
    ):
        text = (path / name).read_text(encoding="utf-8")
        try:
            seq.elaborate(text, "m")
        except error:
            check(True, label)
        except Exception as exc:  # noqa: BLE001
            check(False, label, f"{type(exc).__name__}: {exc}")
        else:
            check(False, label, "accepted")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 5 sequential subset (sync reset, bounded reference, counterexamples)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
