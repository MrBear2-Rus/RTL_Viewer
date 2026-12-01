#!/usr/bin/env python3
"""Phase 0 subset gate regression: metadata, macro/include, source identity, diagnostics."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
GATE = HERE / "phase0_gate.py"


def main() -> int:
    failures = []
    with tempfile.TemporaryDirectory(prefix="seir-phase0-gate-") as tmp:
        report = Path(tmp) / "report.json"
        result = subprocess.run([sys.executable, "-X", "utf8", str(GATE),
                                 "--out", str(report)],
                                capture_output=True, text=True, encoding="utf-8")
        if result.returncode != 0:
            print("FAILED: gate execution", result.stderr[-800:])
            return 1
        data = json.loads(report.read_text(encoding="utf-8"))
        if data.get("schema") != "sigflow.phase0-gate/1":
            failures.append("schema")
        if data.get("phase0_passed") is not True or data.get("overall") != "passed":
            failures.append("phase0 subset gate must pass")
        if data.get("blockers"):
            failures.append("blockers remain: " + ", ".join(data["blockers"]))
        checks = {item["name"]: item for item in data.get("checks", [])}
        required = ("ast.port_direction", "ast.port_signed", "ast.range_direction",
                    "ast.self_width_hint", "ast.context_conversion", "ast.truncation_hint",
                    "ast.literal_width", "ast.macro_spelling", "engine.include_closure",
                    "seir.no_change_roundtrip", "ast.diagnostics", "tool_hashes")
        for name in required:
            if checks.get(name, {}).get("status") != "pass":
                failures.append(name)
        policy = data.get("frontend_policy", {})
        if "single-module" not in policy.get("declared_subset", ""):
            failures.append("declared subset missing")
        if not checks.get("tool_hashes", {}).get("evidence", {}).get("engine"):
            failures.append("engine hash missing")
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    print("PASSED: Phase 0 subset gate (metadata, macro/include audit, source identity, diagnostics)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
