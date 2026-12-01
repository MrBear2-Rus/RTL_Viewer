#!/usr/bin/env python3
"""Phase 3 subset gate: SEIR edit intent -> checked plan -> GUI candidate wiring."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = next((p for p in HERE.parents if (p / "build-local").is_dir()), HERE.parents[2])
MAIN = ROOT / "Lab_Bear2" / "RTL_Viewer_Bear2" / "src" / "main.cpp"
CLI = HERE / "seir_edit_cli.py"
VIEWER = ROOT / "build-local" / ("rtlviewer.exe" if sys.platform == "win32" else "rtlviewer")
sys.path.insert(0, str(HERE))
import seir_core  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def main() -> int:
    core = subprocess.run([sys.executable, "-X", "utf8", str(HERE / "verify_seir_edit.py")],
                          capture_output=True, text=True, encoding="utf-8")
    check(core.returncode == 0 and "PASSED: Phase 3 prototype" in core.stdout,
          "core edit/reference regression", core.stdout[-400:] + core.stderr[-400:])

    source = HERE / "tests" / "assign.v"
    version = seir_core.elaborate(seir_core.freeze(source, {"top": "m"}), "m")
    expr = version.module.assigns[0].expr.id
    with tempfile.TemporaryDirectory(prefix="seir-phase3-") as tmp:
        plan_path = Path(tmp) / "plan.json"
        result = subprocess.run([sys.executable, "-X", "utf8", str(CLI),
                                 "--source", str(source), "--top", "m",
                                 "--target-expr", expr, "--new-op", "-",
                                 "--out", str(plan_path)],
                                capture_output=True, text=True, encoding="utf-8")
        data = json.loads(plan_path.read_text(encoding="utf-8"))
        check(result.returncode == 0 and data.get("ok") is True,
              "CLI plan accepted", result.stderr)
        check(data["plan"]["check_status"] == "checked_exhaustive" and
              data["reference"]["checked"] == 256,
              "exhaustive reference recorded", str(data.get("reference")))
        check("assign y = a - b;" in data["new_source"] and
              "assign y = a + b;" in data["old_source"],
              "candidate source changes only the operator")

        # Sampled reference must be labeled sampled, not exhaustive.
        wide = HERE / "tests" / "wide.v"
        wide_version = seir_core.elaborate(seir_core.freeze(wide, {"top": "m"}), "m")
        wide_plan = Path(tmp) / "wide-plan.json"
        subprocess.run([sys.executable, "-X", "utf8", str(CLI),
                        "--source", str(wide), "--top", "m",
                        "--target-expr", wide_version.module.assigns[0].expr.id,
                        "--new-op", "-", "--out", str(wide_plan)],
                       capture_output=True, text=True, encoding="utf-8")
        wide_data = json.loads(wide_plan.read_text(encoding="utf-8"))
        check(wide_data["plan"]["check_status"] == "checked_sampled" and
              wide_data["transaction"] == "sampled" and
              wide_data["reference"]["mode"] == "sampled",
              "8-bit sampled plan is labeled sampled", str(wide_data.get("reference")))
        check(wide_data["reference"]["intent_match"] is True,
              "candidate matches expected new semantics (sampled)")

        # Real frame: select -> apply -> rebuild -> undo, not just source strings.
        gui_file = Path(tmp) / "edit_gui.v"
        gui_file.write_text(source.read_text(encoding="utf-8"), encoding="utf-8", newline="\n")
        gui_report = Path(tmp) / "edit_gui_report.txt"
        gui = subprocess.run([str(VIEWER), "--seir-gui-selftest", str(gui_file),
                              str(gui_report)], capture_output=True, text=True,
                             encoding="utf-8")
        gui_text = gui_report.read_text(encoding="utf-8") if gui_report.exists() else ""
        check(gui.returncode == 0 and
              "PASS seir projection, external/stale, select/apply/rebuild/undo" in gui_text,
              "real-frame select/apply/rebuild/undo", gui_text + gui.stderr[-400:])

        # Wire drag: the SEIR canvas now shares the RTL page's press/drag/release
        # gesture; the self-test fires the drop callback the release would fire.
        drag_file = Path(tmp) / "drag_gui.v"
        drag_file.write_text(source.read_text(encoding="utf-8"), encoding="utf-8",
                             newline="\n")
        drag_report = Path(tmp) / "drag_report.txt"
        drag = subprocess.run([str(VIEWER), "--seir-gui-drag-selftest", str(drag_file),
                               str(drag_report)], capture_output=True, text=True,
                              encoding="utf-8")
        drag_text = drag_report.read_text(encoding="utf-8") if drag_report.exists() else ""
        check(drag.returncode == 0 and
              "PASS seir wire drag: drop -> checked plan -> apply -> undo" in drag_text,
              "real-frame wire drag drop/apply/undo", drag_text + drag.stderr[-400:])

    text = MAIN.read_text(encoding="utf-8")
    for token, label in (
        ("OnSeirReplaceOp", "SEIR edit menu handler"),
        ("CandidateDialog", "reuses candidate preview dialog"),
        ("AtomicReplace", "conditional source replacement"),
        ("pendingEditBackup_", "backup/history wiring"),
        ("MarkSeirStale", "post-edit stale marker"),
        ("ApplySeirPlanDoc", "programmatic apply path"),
        ("sampled reference cannot be applied", "sampled GUI apply refusal"),
        ("OnSeirEdgeDrop", "wire drop handler"),
        ("--kind rewire", "drop builds a rewire plan"),
    ):
        check(token in text, label)

    report = {
        "schema": "sigflow.phase3-gate/1",
        "date": "2026-11-13",
        "overall": "passed" if not FAILS else "failed",
        "phase3_passed": not FAILS,
        "subset": "operator replace and read rewire on the phase-1 combinational subset",
        "acceptance_gap": [
            "the SEIR canvas now accepts a wire drag (press an edge, drop on an input port) that builds a rewire plan; arbitrary free-form rewiring of any node is still not supported",
            "the self-test fires the canvas drop callback directly; the press/move/release gesture is the same shared canvas code as the RTL page but is not injected as OS-level mouse events",
        ],
        "boundaries": [
            "real frame select/apply/rebuild/undo is exercised; physical mouse events are not injected",
            "file apply writes a txn-seir journal and uses existing AtomicReplace/backup history; no new production WAL",
            "no ProofManifest; sampled references are labeled and GUI refuses them",
            "graph-to-source editing is operator/read-scoped, not free-form rewiring of the synthesized graph",
        ],
        "failures": FAILS,
    }
    out = HERE.parent.parent / "artifacts" / "phase3_report.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 3 subset gate (intent/plan/reference, sampled refusal, GUI apply/undo)")
    print(f"report: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
