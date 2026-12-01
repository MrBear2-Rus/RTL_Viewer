#!/usr/bin/env python3
"""Copy the upstream source closure used by rtl-engine into a new directory.

The result is a conservative snapshot, not a claim of a minimal transitive
dependency set.  Generated Verilog parser/lexer files must already exist.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
from pathlib import Path

DIRECTORIES = ("kernel", "frontends", "passes", "backends", "libs", "techlibs")
EXCLUDED = ("*.o", "*.d", "*.a", "*.exe", "*.dll", "*.so", "__pycache__")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    source = args.source.resolve(strict=True)
    output = args.out.resolve()
    if output.exists():
        parser.error("output must be a new directory")
    if output == source or source in output.parents or output in source.parents:
        parser.error("source and output must be separate directory trees")
    for required in ("COPYING", "frontends/verilog/verilog_parser.tab.cc"):
        if not (source / required).is_file():
            parser.error(f"missing required upstream file: {required}")
    # Refuse symlinks rather than inadvertently copying files outside upstream.
    for directory in DIRECTORIES:
        for item in (source / directory).rglob("*"):
            if item.is_symlink():
                parser.error(f"symlink requires manual review: {item}")
    output.mkdir(parents=True)
    for directory in DIRECTORIES:
        shutil.copytree(source / directory, output / directory,
                        ignore=shutil.ignore_patterns(*EXCLUDED))
    for name in ("COPYING", ".gitcommit", "Makefile.conf"):
        if (source / name).is_file():
            shutil.copy2(source / name, output / name)
    hashes = {}
    for file in sorted(output.rglob("*")):
        if file.is_file():
            hashes[file.relative_to(output).as_posix()] = hashlib.sha256(file.read_bytes()).hexdigest()
    (output / "sigflow-source-manifest.json").write_text(
        json.dumps({"schema": "sigflow.rtl-engine-source/1", "files": hashes},
                   indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"Extracted {len(hashes)} files to {output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
