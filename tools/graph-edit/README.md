# graph-edit — C++ is the only implementation

This directory used to hold the Python implementation of the editing layer
(`sg_*.py`, the `test_*.py` suite and the `verify_t*` gates). That implementation is
**retired**: it is archived at

    tools/acceptance/legacy-python-2026-11-18.zip

and is not built, imported or executed by anything in this repository.

## What lives here now

* `tests/fixtures/` — Verilog + project fixtures. The C++ drivers use them too, so
  they stay.
* `tests/expectations.json` — the fixture expectations, kept as data.

## Where the implementation went

`Lab_Bear2/RTL_Viewer_Bear2/tools/graph-edit-cpp/` — the layered IR, the draft and
transaction engine, the source scanner, expressions, analyses (memory, sequential,
FSM, cross-module drivers), fragments, paste plans, import plans, emission, the
fragment library, incremental classification, provenance (classification, resolution,
per-pass replay), reference pipelines, FSM export, equivalence (miter + SAT) and the
verification façade. The mapping from each retired Python module to its C++
counterpart is in

    docs/architecture/rtl-editing-ir/upgrade/CXX_PORT_MAP.md

## Acceptance

Acceptance is the C++ driver set, run by

    pwsh -File tools/acceptance/run-acceptance.ps1 -Build <build-dir>

It prints one line per driver plus a total and a verdict, and exits non-zero when any
driver fails. No Python is involved.

## Why the archive is kept

Deleting 42,992 lines of the code that built this feature would have destroyed the
only record of how each behaviour was decided. The archive is a record, not a
dependency: nothing references it at build time or run time.
