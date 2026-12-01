#!/usr/bin/env python3
"""SEIR phase-1 prototype regression (single-module fixed-width combinational)."""
from __future__ import annotations

import json
import random
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_core as seir  # noqa: E402

FAILS: list[str] = []


def check(condition: bool, label: str, detail: str = "") -> None:
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, ("< " + detail[:300]) if detail else "")


def snapshot(text: str, name: str = "m.v"):
    data = text.encode("utf-8")
    import hashlib
    import uuid
    digest = hashlib.sha256(data).hexdigest()
    sid = hashlib.sha256(json.dumps({"files": {name: digest}, "config": {}},
                                    sort_keys=True).encode()).hexdigest()
    return seir.Snapshot(sid, {name: digest}, {name: data}, {})


def expect_error(text: str, error: type[BaseException], label: str) -> None:
    try:
        seir.elaborate(snapshot(text), "m")
    except error as exc:
        check(True, label, str(exc))
    except Exception as exc:  # noqa: BLE001
        check(False, label, f"wrong exception {type(exc).__name__}: {exc}")
    else:
        check(False, label, "expected rejection")


def main() -> int:
    text = Path(HERE / "tests" / "assign.v").read_text(encoding="utf-8")
    ir = seir.elaborate(snapshot(text), "m")
    check(ir.schema == "sigflow.seir/0.1" and ir.module.name == "m", "schema/module")
    check([p.direction for p in ir.module.ports.values()] == ["input", "input", "output"],
          "port directions", str([(p.name, p.direction) for p in ir.module.ports.values()]))
    check({p.name: p.type.width for p in ir.module.ports.values()} ==
          {"a": 4, "b": 4, "y": 4}, "port widths")
    expr = ir.module.assigns[0].expr
    check(expr.kind == "binary" and expr.payload["op"] == "+" and expr.type.width == 4,
          "expression type/op", str(expr.to_json())[:300])
    check(all(o.origin and o.origin.spelling == "exact" for o in expr.operands),
          "identifier origins are exact")
    ids = [o.id for o in expr.operands]
    check(len(set(ids)) == len(ids), "distinct object IDs", str(ids))
    check(all(seir.evaluate(expr, {"a": 3, "b": 4}) == 7 for _ in [0]), "evaluation")
    check(ir.id == seir.elaborate(snapshot(text), "m").id,
          "version is deterministic for the same snapshot/config")

    trunc_text = Path(HERE / "tests" / "trunc.v").read_text(encoding="utf-8")
    trunc = seir.elaborate(snapshot(trunc_text), "m")
    check(trunc.module.assigns[0].expr.kind == "convert" and
          trunc.module.assigns[0].expr.payload["kind"] == "truncate",
          "truncation is explicit", str(trunc.module.assigns[0].expr.payload))
    extend_text = Path(HERE / "tests" / "extend.v").read_text(encoding="utf-8")
    extend = seir.elaborate(snapshot(extend_text), "m")
    ext_expr = extend.module.assigns[0].expr
    check(any(child.kind == "convert" and child.payload.get("kind") == "zero_extend"
              for child in ext_expr.operands), "zero extension is explicit")
    carry = seir.elaborate(snapshot("module m(input [3:0] a,b, output [7:0] y); assign y=a+b; endmodule"), "m")
    check(seir.evaluate(carry.module.assigns[0].expr, {"a": 15, "b": 1}) == 16,
          "assignment context preserves carry")
    expect_error("module m(input [3:0] a, output y); assign y=a; endmodule",
                 seir.Invalid, "scalar output is not inherited as a vector")
    unicode_ir = seir.elaborate(snapshot("// 中文\nmodule m(input [3:0] a, output [3:0] y); assign y=a; endmodule"), "m")
    check(not seir.validate(unicode_ir), "UTF-8 comment preserves byte origins")
    lit_text = Path(HERE / "tests" / "literal.v").read_text(encoding="utf-8")
    lit = seir.elaborate(snapshot(lit_text), "m")
    check(lit.module.assigns[0].expr.operands[1].kind == "literal" and
          lit.module.assigns[0].expr.operands[1].type.width == 8,
          "sized literal width preserved")

    expect_error("module m(input [3:0] a, output [3:0] y);\n"
                 "  always @* y = a;\nendmodule\n", seir.Unsupported,
                 "always is explicitly unsupported")
    expect_error("module m(input signed [3:0] a, output [3:0] y);\n"
                 "  assign y = a;\nendmodule\n", seir.Unsupported,
                 "signed is explicitly unsupported")
    expect_error("`define X 1\nmodule m(input [3:0] a, output [3:0] y);\n"
                 "  assign y = a;\nendmodule\n", seir.Unsupported,
                 "macros are explicitly unsupported")
    expect_error("module a(input x, output y); assign y=x; endmodule\n"
                 "module m(input x, output y); assign y=x; endmodule\n",
                 seir.Unsupported, "multiple modules are explicitly unsupported")
    expect_error("module m(input [3:0] a, output [3:0] y);\n"
                 "  assign y = 4'bxx01;\nendmodule\n", seir.Unsupported,
                 "four-state literal is explicitly unsupported")
    expect_error("module m(input [3:0] a, output [3:0] y);\n"
                 "  assign y = a[0];\nendmodule\n", seir.Unsupported,
                 "bit-select is explicitly unsupported")
    expect_error("module m(input [3:0] a, output [3:0] y);\nendmodule\n",
                 seir.Unsupported, "empty module is explicitly unsupported")
    expect_error("module m(input [3:0] a, b, output [3:0] y);\n"
                 "  assign y = a;\n  assign y = b;\nendmodule\n",
                 seir.Invalid, "multiple drivers rejected")

    # 1000 random expressions, independent generator/evaluator.
    random.seed(20261112)
    ops = ["+", "-", "&", "|", "^"]

    def gen(depth: int, width: int):
        if depth == 0 or random.random() < 0.35:
            if random.random() < 0.5:
                name = random.choice(["a", "b"])
                return name, (lambda env, n=name: env[n]), width
            value = random.randrange(1 << width)
            text = f"{width}'d{value}"
            return text, (lambda env, v=value: v), width
        left_text, left_fn, left_width = gen(depth - 1, width)
        right_text, right_fn, right_width = gen(depth - 1, width)
        out_width = max(left_width, right_width)
        op = random.choice(ops)
        text = f"({left_text} {op} {right_text})"
        mask = (1 << out_width) - 1
        fn = lambda env, l=left_fn, r=right_fn, o=op, m=mask: seir.OPS[o](l(env), r(env)) & m
        return text, fn, out_width

    for index in range(1000):
        width = random.randint(1, 8)
        expr_text, expected, _ = gen(random.randint(1, 3), width)
        source = (f"module m(input [{width-1}:0] a, input [{width-1}:0] b,\n"
                  f"  output [{width-1}:0] y);\n  assign y = {expr_text};\nendmodule\n")
        ir = seir.elaborate(snapshot(source), "m")
        env = {"a": random.randrange(1 << width), "b": random.randrange(1 << width)}
        got = seir.evaluate(ir.module.assigns[0].expr, env)
        want = expected(env) & ((1 << width) - 1)
        if got != want:
            check(False, f"random #{index}", f"{expr_text} env={env} got={got} want={want}")
            break
    else:
        check(True, "1000 random expressions match independent evaluator")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: SEIR phase-1 typed module, conversions, explicit rejects, 1000 random")
    return 0


if __name__ == "__main__":
    sys.exit(main())
