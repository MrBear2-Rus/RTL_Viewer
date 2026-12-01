#!/usr/bin/env python3
"""Phase-7 prototype: whole-version cache, in memory and on disk.

Two caches live here:

* ``VersionCache``   - in-process dict keyed by (source digest, config, schema).
* ``StoreCache``     - the same key mapped to a version ID in a
  content-addressed :class:`seir_store.Store`, so a second process can reuse a
  version without re-elaborating.

Neither is incremental elaboration. A miss re-parses the whole snapshot, and
node IDs are derived from the snapshot ID, so a module body cannot be reused
across snapshots without rekeying every node. That boundary is recorded in
``PHASE_CLOSURE.md`` rather than papered over.
"""
from __future__ import annotations

import json
import os
from dataclasses import dataclass
from pathlib import Path

import seir_core
import seir_store

INDEX_SCHEMA = "sigflow.seir-cache-index/1"


class Conflict(RuntimeError):
    """The source changed between freeze and commit."""


@dataclass(frozen=True)
class CacheKey:
    source_sha: str
    config_json: str
    schema: str

    def as_text(self) -> str:
        return f"{self.source_sha}|{self.config_json}|{self.schema}"


def _snapshot_digest(snapshot: seir_core.Snapshot) -> str:
    return next(iter(snapshot.files.values()))


class VersionCache:
    def __init__(self, module_cache=None):
        self._versions: dict[CacheKey, seir_core.IrVersion] = {}
        self.module_cache = module_cache
        self.hits = 0
        self.misses = 0

    def key(self, source: str | Path, top: str = "") -> tuple[CacheKey, seir_core.Snapshot]:
        snapshot = seir_core.freeze(source, {"top": top})
        config = json.dumps({"top": top}, sort_keys=True)
        return CacheKey(_snapshot_digest(snapshot), config, seir_core.SCHEMA), snapshot

    def elaborate(self, source: str | Path, top: str = "") -> seir_core.IrVersion:
        key, snapshot = self.key(source, top)
        cached = self._versions.get(key)
        if cached is not None:
            self.hits += 1
            return cached
        # A rejected elaboration must not be counted or cached.
        version = seir_core.elaborate(snapshot, top or None, cache=self.module_cache)
        self.misses += 1
        self._versions[key] = version
        return version

    def invalidate_source(self, source: str | Path) -> None:
        digest = _snapshot_digest(seir_core.freeze(source, {}))
        self._versions = {key: value for key, value in self._versions.items()
                          if key.source_sha != digest}

    def clear(self) -> None:
        self._versions.clear()
        self.hits = self.misses = 0

    def stats(self):
        return {"entries": len(self._versions), "hits": self.hits,
                "misses": self.misses}


class StoreCache:
    """Whole-version cache persisted through ``seir_store.Store``."""

    def __init__(self, root: str | Path, module_cache=None):
        self.store = seir_store.Store(root)
        self.module_cache = module_cache
        self._index: dict[str, str] = {}
        self.hits = 0
        self.misses = 0
        self.heals = 0
        self.conflicts = 0
        self._load_index()

    # ------------------------------------------------------------ index
    @property
    def index_path(self) -> Path:
        return self.store.root / "index.json"

    def _load_index(self) -> None:
        path = self.index_path
        if not path.exists():
            return
        try:
            doc = json.loads(path.read_bytes())
        except (OSError, ValueError):
            # A damaged index is not trusted; versions stay reachable by ID.
            self.heals += 1
            return
        if doc.get("schema") != INDEX_SCHEMA:
            self.heals += 1
            return
        entries = doc.get("entries")
        if isinstance(entries, dict):
            self._index = {k: v for k, v in entries.items() if isinstance(v, str)}

    def _flush_index(self) -> None:
        payload = json.dumps({"schema": INDEX_SCHEMA, "entries": self._index},
                             sort_keys=True, separators=(",", ":")).encode("utf-8")
        temp = self.index_path.with_suffix(".tmp")
        with open(temp, "wb") as handle:
            handle.write(payload)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temp, self.index_path)

    # ------------------------------------------------------------ lookup
    def key(self, source: str | Path, top: str = "") -> tuple[CacheKey, seir_core.Snapshot]:
        snapshot = seir_core.freeze(source, {"top": top})
        config = json.dumps({"top": top}, sort_keys=True)
        return CacheKey(_snapshot_digest(snapshot), config, seir_core.SCHEMA), snapshot

    def elaborate(self, source: str | Path, top: str = "",
                  expect_sha: str | None = None) -> seir_core.IrVersion:
        key, snapshot = self.key(source, top)
        if expect_sha is not None and _snapshot_digest(snapshot) != expect_sha:
            self.conflicts += 1
            raise Conflict("source changed before the version was committed")

        version_id = self._index.get(key.as_text())
        if version_id is not None:
            try:
                version = self.store.load(version_id, snapshot.bytes)
            except seir_store.StoreError:
                # Tampered or missing shard: drop the pointer and rebuild.
                self.heals += 1
                self._index.pop(key.as_text(), None)
            else:
                self.hits += 1
                return version

        version = seir_core.elaborate(snapshot, top or None, cache=self.module_cache)
        # A concurrent external write invalidates the result we just built.
        if expect_sha is not None:
            current = seir_core.freeze(source, {"top": top})
            if _snapshot_digest(current) != expect_sha:
                self.conflicts += 1
                raise Conflict("source changed while the version was elaborated")
        self.store.put(version)
        self._index[key.as_text()] = version.id
        self._flush_index()
        self.misses += 1
        return version

    def invalidate_source(self, source: str | Path) -> None:
        digest = _snapshot_digest(seir_core.freeze(source, {}))
        stale = [key for key in self._index if key.startswith(digest + "|")]
        for key in stale:
            self._index.pop(key, None)
        if stale:
            self._flush_index()

    def gc(self, keep: int = 64) -> dict:
        """Drop the oldest index entries and any shard they alone referenced.

        Retention is insertion order, not LRU: an entry that is read often but
        was written early can still be dropped. Callers that need LRU must
        record access order themselves; this prototype does not pretend to.
        """
        if keep < 0:
            raise ValueError("keep must be non-negative")
        entries = list(self._index.items())
        drop = entries[:max(0, len(entries) - keep)]
        dropped_keys: list[str] = []
        dropped_versions: list[str] = []
        for key, version_id in drop:
            self._index.pop(key, None)
            dropped_keys.append(key)
            if version_id in self._index.values():
                continue
            manifest = self.store.root / "versions" / f"{version_id}.json"
            if manifest.exists():
                manifest.unlink()
                dropped_versions.append(version_id)
        referenced: set[str] = set()
        for manifest_path in (self.store.root / "versions").glob("*.json"):
            try:
                manifest = json.loads(manifest_path.read_bytes())
            except (OSError, ValueError):
                continue
            for field in ("module_shard", "snapshot_shard"):
                if manifest.get(field):
                    referenced.add(manifest[field])
        removed_shards = 0
        for shard in (self.store.root / "shards").glob("*.json"):
            if shard.stem not in referenced:
                shard.unlink()
                removed_shards += 1
        if dropped_keys:
            self._flush_index()
        return {"dropped_keys": len(dropped_keys),
                "dropped_versions": dropped_versions,
                "removed_shards": removed_shards,
                "kept": len(self._index)}

    def verify(self) -> list[str]:
        problems = self.store.verify()
        for key, version_id in sorted(self._index.items()):
            if not (self.store.root / "versions" / f"{version_id}.json").exists():
                problems.append(f"index {key}: dangling version {version_id}")
        return problems

    def clear(self) -> None:
        self._index.clear()
        if self.index_path.exists():
            self.index_path.unlink()
        self.hits = self.misses = self.heals = self.conflicts = 0

    def stats(self):
        return {"entries": len(self._index), "hits": self.hits,
                "misses": self.misses, "heals": self.heals,
                "conflicts": self.conflicts,
                "versions": len(self.store.versions())}
