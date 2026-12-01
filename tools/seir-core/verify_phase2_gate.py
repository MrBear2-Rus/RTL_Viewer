#!/usr/bin/env python3
"""Phase 2 subset gate: typed IR -> structural projection -> read-only Canvas.

Boundaries are explicit: no graph writes, no transactions, no real mouse capture
in this gate; Phase 3 owns editing.
"""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = next((p for p in HERE.parents if (p / "build-local").is_dir()), HERE.parents[2])
VIEW = HERE / "seir_view.py"
VIEWER = ROOT / "build-local" / ("rtlviewer.exe" if sys.platform == "win32" else "rtlviewer")
MAIN = ROOT / "Lab_Bear2" / "RTL_Viewer_Bear2" / "src" / "main.cpp"
sys.path.insert(0, str(HERE))
import seir_core  # noqa: E402
import seir_source  # noqa: E402

FAILS: list[str] = []


def check(condition: bool, label: str, detail: str = "") -> None:
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def make_view(source: Path, top: str, out: Path):
    result = subprocess.run([sys.executable, "-X", "utf8", str(VIEW),
                             "--source", str(source), "--top", top, "--out", str(out)],
                            capture_output=True, text=True, encoding="utf-8")
    if result.returncode:
        raise RuntimeError(result.stderr or result.stdout)
    return json.loads(out.read_text(encoding="utf-8"))


def semantic_ids(module):
    ids = {p.id for p in module.ports.values()} | {a.id for a in module.assigns}

    def walk(expr):
        ids.add(expr.id)
        for child in expr.operands:
            walk(child)
    for assign in module.assigns:
        walk(assign.expr)
    return ids


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="seir-phase2-") as tmp:
        tmp = Path(tmp)
        assign = make_view(HERE / "tests" / "assign.v", "m", tmp / "assign.json")
        check(assign.get("module") == "m", "view carries module name")
        check(len(assign["nodes"]) == 4 and len(assign["edges"]) == 3,
              "view nodes/edges", str((len(assign["nodes"]), len(assign["edges"]))))
        check(assign["contract"]["checker_ref"] is None, "view does not claim proof")

        # Width/direction cases.
        trunc = make_view(HERE / "tests" / "trunc.v", "m", tmp / "trunc.json")
        extend = make_view(HERE / "tests" / "extend.v", "m", tmp / "extend.json")
        check(any(n["kind"] == "convert" for n in trunc["nodes"]),
              "truncation has a convert node")
        check(any(n["kind"] == "convert" and n["width"] == 8 for n in extend["nodes"]),
              "zero-extension has a convert node")

        # source -> IR -> graph coverage.
        for name in ("assign.v", "trunc.v", "extend.v", "literal.v"):
            snap = seir_core.freeze(HERE / "tests" / name, {"top": "m"})
            ir = seir_core.elaborate(snap, "m")
            graph = json.loads((tmp / (name.replace(".v", ".json"))).read_text(encoding="utf-8")) \
                if (tmp / (name.replace(".v", ".json"))).exists() else \
                make_view(HERE / "tests" / name, "m", tmp / (name.replace(".v", ".json")))
            semantic = semantic_ids(ir.module)
            node_refs = {ref for n in graph["nodes"] for ref in n["derivedFrom"]}
            edge_refs = {ref for e in graph["edges"] for ref in e["derivedFrom"]}
            check({p.id for p in ir.module.ports.values()} <= node_refs,
                  f"{name}: all ports project to view nodes")
            check({a.id for a in ir.module.assigns} <= edge_refs,
                  f"{name}: all assigns project to view edges")
            expr_nodes = {ref for n in graph["nodes"] if n["kind"] in
                          ("operator", "constant", "convert") for ref in n["derivedFrom"]}
            expr_ids = set()

            def collect(expr):
                if expr.kind in ("binary", "not", "literal", "convert"):
                    expr_ids.add(expr.id)
                for child in expr.operands:
                    collect(child)
            for assign in ir.module.assigns:
                collect(assign.expr)
            check(expr_ids <= expr_nodes,
                  f"{name}: expression nodes cite semantic IDs",
                  str(sorted(expr_ids - expr_nodes)[:5]))

        # No-change source identity.
        source = seir_source.SourceDocument.load(HERE / "tests" / "source_roundtrip.v")
        check(source.emit_unchanged() == source.data, "source no-change roundtrip")

        # C++ Canvas adapter.
        result = subprocess.run([str(VIEWER), "--seir-design", str(tmp / "assign.json")],
                                capture_output=True, text=True, encoding="utf-8")
        check(result.returncode == 0 and "SEIR design nodes=4 edges=3" in result.stdout,
              "C++ adapter builds the Canvas model", result.stdout + result.stderr)

        # Independent width differential.
        width = subprocess.run([sys.executable, "-X", "utf8",
                                str(HERE / "verify_width_diff.py")],
                               capture_output=True, text=True, encoding="utf-8")
        check(width.returncode == 0 and "PASSED: width differential" in width.stdout,
              "nested width differential vs Yosys", width.stdout[-500:] + width.stderr[-500:])

        # Real frame: projection -> external edit -> stale locate refusal.
        gui_file = tmp / "seir_gui.v"
        gui_file.write_text((HERE / "tests" / "assign.v").read_text(encoding="utf-8"),
                            encoding="utf-8", newline="\n")
        gui_report = tmp / "seir_gui_report.txt"
        gui = subprocess.run([str(VIEWER), "--seir-gui-selftest", str(gui_file),
                              str(gui_report)], capture_output=True, text=True,
                             encoding="utf-8")
        gui_text = gui_report.read_text(encoding="utf-8") if gui_report.exists() else ""
        check(gui.returncode == 0 and "PASS seir projection, external/stale, select/apply/rebuild/undo"
              in gui_text, "real-frame external edit/stale GUI selftest",
              gui_text + gui.stdout[-400:] + gui.stderr[-400:])

        # Read-only/stale wiring (static evidence; mouse capture is Phase 3).
        text = MAIN.read_text(encoding="utf-8")
        check('"SEIR (read-only)"' in text and "OnSeirView" in text and
              "SyncSeirSource" in text, "SEIR read-only tab and source sync exist")
        check("MarkSeirStale(\"source buffer changed\")" in text and
              "SEIR (stale)" in text and
              "MarkSeirStale(\"projection failed; previous graph retained\")" in text,
              "draft/failure marks stale without clearing the old graph")
        check("seir_core" not in text and "seir_store" not in text,
              "Viewer does not import the Python semantic authority")

    report = {
        "schema": "sigflow.phase2-gate/1",
        "date": "2026-11-13",
        "overall": "passed" if not FAILS else "failed",
        "phase2_passed": not FAILS,
        "subset": "single-file, single-module, fixed-width 2-state unsigned continuous assign",
        "boundaries": [
            "read-only projection only; no graph writes",
            "stale/external-edit transition is exercised in a real wxFrame selftest",
            "no transaction/EditIntent/PatchPlan; Phase 3 owns them",
            "no production WAL/recovery",
        ],
        "failures": FAILS,
    }
    out = HERE.parent.parent / "artifacts" / "phase2_report.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 2 subset gate (IR->view coverage, widths, Canvas adapter, stale/read-only)")
    print(f"report: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
