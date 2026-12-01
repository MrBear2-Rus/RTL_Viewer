#!/usr/bin/env python3
"""Phase-7 cache regression: whole-version hit/miss, equality, invalidation.

The cache is content addressed by (source digest, config, schema). It caches a
finished version; it is not incremental elaboration.
"""
from __future__ import annotations

import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_cache  # noqa: E402
import seir_core  # noqa: E402

FAILS: list[str] = []


def check(condition, label, detail=""):
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, detail[:300])


def main() -> int:
    assign = HERE / "tests" / "assign.v"
    trunc = HERE / "tests" / "trunc.v"
    dual = HERE / "tests" / "dual.v"

    cache = seir_cache.VersionCache()
    first = cache.elaborate(assign, "m")
    second = cache.elaborate(assign, "m")
    fresh = seir_core.elaborate(seir_core.freeze(assign, {"top": "m"}), "m")
    stats = cache.stats()
    check(first.id == second.id and stats["hits"] == 1 and stats["misses"] == 1,
          "same source hits cache", str(stats))
    check(first.to_json() == fresh.to_json(), "cached JSON equals fresh JSON")

    changed = cache.elaborate(trunc, "m")
    check(changed.id != first.id and cache.stats()["misses"] == 2,
          "different source misses", str(cache.stats()))

    # Phase 1 accepts exactly one module, so the only other valid config for
    # this source is the empty top. It must be a distinct cache key. The version
    # ID also covers the config, so only the module content is shared.
    before = cache.stats()["misses"]
    empty_top = cache.elaborate(assign, "")
    check(cache.stats()["misses"] == before + 1,
          "config miss counted", str(cache.stats()))
    check(empty_top.module.name == first.module.name and
          empty_top.stats == first.stats,
          "empty top resolves to same module shape", empty_top.id)
    check(empty_top.id != first.id, "version ID covers the config", empty_top.id)
    check(cache.stats()["entries"] == 3, "distinct config keeps distinct entry",
          str(cache.stats()))
    check(cache.elaborate(assign, "").id == empty_top.id and
          cache.stats()["hits"] == 2, "config hit after miss", str(cache.stats()))

    # A multi-module source is outside the declared subset: it must raise and
    # must not leave a cache entry behind.
    try:
        cache.elaborate(dual, "top")
        check(False, "multi-module source rejected", "no exception raised")
    except seir_core.Unsupported as exc:
        check("one module" in str(exc), "multi-module source rejected", str(exc))

    # An unknown top is rejected before anything is cached.
    bad_before = cache.stats()
    try:
        cache.elaborate(assign, "nope")
        check(False, "unknown top rejected", "no exception raised")
    except seir_core.Invalid as exc:
        check("nope" in str(exc), "unknown top rejected", str(exc))
    check(cache.stats() == bad_before, "failed elaboration does not cache",
          str(cache.stats()))

    cache.invalidate_source(assign)
    before = cache.stats()
    cache.elaborate(assign, "m")
    check(cache.stats()["misses"] == before["misses"] + 1,
          "source invalidation forces re-elaboration", str(cache.stats()))
    check(cache.elaborate(trunc, "m").id == changed.id,
          "invalidation keeps unrelated source entries")

    cache.clear()
    check(cache.stats() == {"entries": 0, "hits": 0, "misses": 0},
          "clear resets entries and counters", str(cache.stats()))

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: Phase 7 whole-version cache (hit/miss, equality, invalidation)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
