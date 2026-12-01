#!/usr/bin/env python3
"""Byte-preserving source document for the SEIR prototype.

This is the source layer only: it owns original bytes and applies explicit
byte-range edits.  It does not parse Verilog and does not claim semantic
equivalence.
"""
from __future__ import annotations

import hashlib
from dataclasses import dataclass
from pathlib import Path


class SourceEditError(ValueError):
    pass


@dataclass(frozen=True)
class SourceDocument:
    name: str
    data: bytes

    @classmethod
    def load(cls, path: str | Path) -> "SourceDocument":
        path = Path(path)
        return cls(path.name, path.read_bytes())

    @property
    def sha256(self) -> str:
        return hashlib.sha256(self.data).hexdigest()

    def emit_unchanged(self) -> bytes:
        """No-change roundtrip: identity, including BOM/CRLF/no final newline."""
        return self.data

    def apply_edits(self, edits: list[tuple[int, int, bytes]]) -> "SourceDocument":
        """Apply non-overlapping byte edits; untouched bytes are copied exactly."""
        ordered = sorted(edits, key=lambda item: item[0])
        last = -1
        for start, end, _ in ordered:
            if not (0 <= start <= end <= len(self.data)):
                raise SourceEditError(f"edit range {start}..{end} is out of bounds")
            if start < last:
                raise SourceEditError("overlapping edits")
            last = end
        output = bytearray()
        cursor = 0
        for start, end, replacement in ordered:
            output.extend(self.data[cursor:start])
            output.extend(replacement)
            cursor = end
        output.extend(self.data[cursor:])
        return SourceDocument(self.name, bytes(output))
