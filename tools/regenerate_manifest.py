#!/usr/bin/env python3
"""Regenerate MANIFEST.sha256 for this component.

Format: ``<sha256>  <posix relative path>``, sorted by digest, LF endings,
UTF-8 without BOM. The manifest itself is excluded, and so is ``__pycache__``:
byte-compiled files embed source mtimes, so recording them would make the
manifest churn on every run without adding evidence. Run the gates first, then
regenerate, so the recorded state matches what was actually verified.
"""
from __future__ import annotations

import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "MANIFEST.sha256"


def included(path: Path) -> bool:
    if not path.is_file() or path == MANIFEST:
        return False
    return "__pycache__" not in path.parts and path.suffix != ".pyc"


def main() -> int:
    rows: list[tuple[str, str]] = []
    for path in ROOT.rglob("*"):
        if not included(path):
            continue
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        rows.append((digest, path.relative_to(ROOT).as_posix()))
    rows.sort()
    text = "".join(f"{digest}  {name}\n" for digest, name in rows)
    MANIFEST.write_text(text, encoding="utf-8", newline="\n")
    print(f"wrote {len(rows)} entries to {MANIFEST}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
