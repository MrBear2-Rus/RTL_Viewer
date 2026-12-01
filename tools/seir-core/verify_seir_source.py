#!/usr/bin/env python3
"""SEIR source-layer identity tests: BOM/CRLF/UTF-8/no final newline."""
from __future__ import annotations

import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_source  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def main() -> int:
    path = HERE / "tests" / "source_roundtrip.v"
    doc = seir_source.SourceDocument.load(path)
    original = path.read_bytes()
    check(doc.emit_unchanged() == original, "no-change emit is byte-identical")
    check(doc.sha256 == __import__("hashlib").sha256(original).hexdigest(), "source hash")
    check(original.startswith(b"\xef\xbb\xbf"), "BOM preserved")
    check(b"\r\n" in original, "CRLF preserved")
    check(not original.endswith(b"\n"), "no final newline preserved")

    # One token edit: replace the second `a` in `assign y = a` only.
    marker = b"assign y = a"
    at = original.rindex(marker) + len("assign y = ")
    edited = doc.apply_edits([(at, at + 1, b"b")])
    expected = original[:at] + b"b" + original[at + 1:]
    check(edited.data == expected, "single edit leaves all other bytes unchanged")
    check(edited.data.startswith(b"\xef\xbb\xbf") and edited.data.endswith(b"newline"),
          "BOM/no-newline survive edits")

    try:
        doc.apply_edits([(0, 2, b"x"), (1, 3, b"y")])
    except seir_source.SourceEditError:
        check(True, "overlapping edits rejected")
    else:
        check(False, "overlapping edits rejected")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: source identity (no-change bytes, BOM/CRLF/UTF-8, local edit)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
