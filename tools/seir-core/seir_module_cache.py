#!/usr/bin/env python3
"""Module-level parse cache (Phase 7, incremental reuse).

Node IDs are content/site derived, not snapshot derived, so a parsed module can
be reused across snapshots as long as its *text* is unchanged. The cache key is
(schema, module name, top, module text digest); a hit rebases every byte span
(origins and the binary operator spans) by the new module start.

This is the only incremental path in the prototype. It reuses a whole module
body; it does not reuse individual expressions, passes or synthesis results.
"""
from __future__ import annotations

from collections import OrderedDict

import seir_core

SCHEMA = seir_core.SCHEMA


class ModuleCache:
    def __init__(self, limit: int = 8192):
        self.limit = max(1, limit)
        self._entries: OrderedDict[tuple, tuple[seir_core.Module, int]] = OrderedDict()
        self.hits = 0
        self.misses = 0
        self.evictions = 0

    def get(self, key):
        entry = self._entries.get(key)
        if entry is None:
            self.misses += 1
            return None
        self._entries.move_to_end(key)
        self.hits += 1
        return entry

    def put(self, key, module: seir_core.Module, start: int) -> None:
        self._entries[key] = (module, start)
        self._entries.move_to_end(key)
        while len(self._entries) > self.limit:
            self._entries.popitem(last=False)
            self.evictions += 1

    def clear(self) -> None:
        self._entries.clear()
        self.hits = self.misses = self.evictions = 0

    def stats(self) -> dict:
        return {"entries": len(self._entries), "hits": self.hits,
                "misses": self.misses, "evictions": self.evictions,
                "limit": self.limit}
