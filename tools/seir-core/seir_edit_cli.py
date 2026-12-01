#!/usr/bin/env python3
"""CLI bridge for the wx Viewer: produce a SEIR PatchPlan as JSON."""
from __future__ import annotations

import argparse
import json
import sys
from dataclasses import asdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_cache  # noqa: E402
import seir_core  # noqa: E402
import seir_edit  # noqa: E402
import seir_mapping  # noqa: E402
import seir_provenance  # noqa: E402


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True)
    parser.add_argument("--top", required=True)
    parser.add_argument("--target-expr", default="",
                        help="expression id to edit; required unless --target-signal is used")
    parser.add_argument("--target-signal", default="",
                        help="rewire by signal name: the read of this port must be unique")
    parser.add_argument("--kind", default="operator", choices=("operator", "rewire"))
    parser.add_argument("--new-op", default="")
    parser.add_argument("--new-signal", default="")
    parser.add_argument("--frame", action="append", default=[])
    parser.add_argument("--out", required=True)
    parser.add_argument("--cache-dir", default="",
                        help="persistent whole-version cache directory (Phase 7)")
    parser.add_argument("--cache-keep", type=int, default=64,
                        help="versions to keep when the cache is trimmed")
    args = parser.parse_args()
    cache = None
    try:
        if args.cache_dir:
            cache = seir_cache.StoreCache(args.cache_dir)
            version = cache.elaborate(args.source, args.top)
        else:
            version = seir_core.elaborate(seir_core.freeze(args.source, {"top": args.top}),
                                          args.top)
        target = args.target_expr
        if not target and args.target_signal:
            # A wire in the graph is derived from the operator, not from the
            # read; resolve the read by name and refuse an ambiguous one.
            matches: list[str] = []

            def walk(expr):
                if expr.kind == "read" and expr.payload.get("name") == args.target_signal:
                    matches.append(expr.id)
                for child in expr.operands:
                    walk(child)

            for assign in version.module.assigns:
                walk(assign.expr)
            if len(matches) != 1:
                raise seir_edit.EditError(
                    f"target signal {args.target_signal!r} matches {len(matches)} reads")
            target = matches[0]
        if not target:
            raise seir_edit.EditError("no --target-expr or --target-signal given")
        intent = seir_edit.EditIntent(version.id, target, args.new_op,
                                      tuple(args.frame), kind=args.kind,
                                      new_signal=args.new_signal)
        # Operator replacement changes a cell, so it needs the cell mapping.
        # A rewire substitutes an operand net; it is gated by the frame reference
        # instead, because no optimized cell corresponds to a read.
        graph = seir_mapping.derive(version) if args.kind != "rewire" else None
        if args.kind != "rewire":
            decision = seir_provenance.admit(version, seir_provenance.trace(version), target)
            if not decision["ok"]:
                raise seir_edit.EditError("provenance refuses edit: " + "; ".join(decision["reasons"]))
        tx = seir_edit.begin(version, intent, mapping=graph)
        patched = seir_edit.apply_plan(version, tx.plan)
        payload = {
            "ok": True,
            "transaction": tx.status,
            "plan": asdict(tx.plan),
            "reference": asdict(tx.plan.reference),
            "old_source": next(iter(version.snapshot.bytes.values())).decode("utf-8"),
            "new_source": patched.decode("utf-8"),
            "version": version.id,
        }
        if cache is not None:
            payload["cache"] = cache.stats()
            payload["gc"] = cache.gc(keep=args.cache_keep)
            payload["cache_after_gc"] = cache.stats()
    except (seir_core.SeirError, seir_edit.EditError, OSError, UnicodeDecodeError,
            seir_cache.Conflict, seir_provenance.ProvenanceUnsupported) as exc:
        payload = {"ok": False, "error": str(exc)}
    Path(args.out).write_text(json.dumps(payload, indent=2, ensure_ascii=False),
                              encoding="utf-8")
    return 0 if payload.get("ok") else 2


if __name__ == "__main__":
    sys.exit(main())
