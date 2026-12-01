#!/usr/bin/env python3
"""Content-addressed, immutable JSON shard store for the SEIR prototype.

Layout (store schema ``sigflow.seir-store/2``)::

    <root>/store.json          schema marker + provenance
    <root>/shards/<sha>.json   module and snapshot bodies
    <root>/versions/<id>.json  version manifests

This is a prototype persistence format. It is not a WAL, it does not give
multi-writer concurrency, and it makes no atomicity promise across volumes.
A write goes to ``<name>.tmp`` and is then renamed, so a torn write leaves an
unreferenced temp file and never a half-written shard under its final name.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import time
from pathlib import Path
from typing import Any

from seir_core import (IrVersion, Invalid, compute_version_id,
                       version_from_json)

STORE_SCHEMA = "sigflow.seir-store/2"


class StoreError(RuntimeError):
    pass


def canonical(value: Any) -> bytes:
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")


def sha256(value: bytes) -> str:
    return hashlib.sha256(value).hexdigest()


def _marker_path(root: Path) -> Path:
    return root / "store.json"


def read_marker(root: str | Path) -> dict[str, Any] | None:
    path = _marker_path(Path(root))
    if not path.exists():
        return None
    try:
        return json.loads(path.read_bytes())
    except (OSError, ValueError) as exc:
        raise StoreError(f"unreadable store marker at {path}: {exc}") from exc


def _sync_directory(path: Path) -> None:
    """Best-effort directory metadata flush; Windows has no directory handle."""
    if os.name == "nt":
        return
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError:
        return
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


class Store:
    """Versions are manifests; module bodies are content-addressed shards."""

    def __init__(self, root: str | Path, *, create: bool = True):
        self.root = Path(root)
        if create:
            (self.root / "shards").mkdir(parents=True, exist_ok=True)
            (self.root / "versions").mkdir(parents=True, exist_ok=True)
            self._ensure_marker()

    # ------------------------------------------------------------ marker
    def _ensure_marker(self) -> None:
        marker = read_marker(self.root)
        if marker is not None:
            if marker.get("store_schema") != STORE_SCHEMA:
                raise StoreError(
                    f"store at {self.root} uses {marker.get('store_schema')!r}; "
                    f"run migrate_store() before writing with {STORE_SCHEMA!r}")
            return
        versions = list((self.root / "versions").glob("*.json"))
        payload = {"store_schema": STORE_SCHEMA,
                   "migrated_from": "sigflow.seir-store/1" if versions else None,
                   "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
        self._write_once(_marker_path(self.root), canonical(payload))

    def schema(self) -> str:
        marker = read_marker(self.root) or {}
        return marker.get("store_schema", "sigflow.seir-store/1")

    # ------------------------------------------------------------ io
    def _path(self, kind: str, digest: str) -> Path:
        return self.root / kind / f"{digest}.json"

    def _write_once(self, path: Path, data: bytes) -> None:
        if path.exists():
            existing = path.read_bytes()
            if existing == data:
                return
            # Preserve existing bytes for diagnosis and recovery. In particular,
            # never silently replace a corrupt content-addressed shard on put.
            if sha256(existing) == path.stem:
                raise StoreError(f"content hash collision at {path}")
            raise StoreError(f"existing immutable store entry differs or is corrupt at {path}")
        temp = path.with_suffix(".tmp")
        # Durability order: write, flush the bytes, then rename, then flush the
        # directory entry. A power loss can therefore leave an unreferenced temp
        # file, never a published name whose contents are not on disk.
        with open(temp, "wb") as handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temp, path)
        _sync_directory(path.parent)

    def put(self, version: IrVersion) -> str:
        module_bytes = canonical(version.module.to_json())
        module_digest = sha256(module_bytes)
        self._write_once(self._path("shards", module_digest), module_bytes)

        snapshot_bytes = canonical(version.snapshot.to_json())
        snapshot_digest = sha256(snapshot_bytes)
        self._write_once(self._path("shards", snapshot_digest), snapshot_bytes)

        manifest = {
            "schema": version.schema,
            "version": version.id,
            "snapshot_shard": snapshot_digest,
            "module_shard": module_digest,
            "stats": version.stats,
            "unsupported": list(version.unsupported),
        }
        self._write_once(self._path("versions", version.id), canonical(manifest))
        return version.id

    def _read(self, kind: str, digest: str) -> bytes:
        path = self._path(kind, digest)
        if not path.exists():
            raise StoreError(f"missing {kind} shard {digest}")
        data = path.read_bytes()
        if sha256(data) != digest:
            raise StoreError(f"tampered {kind} shard {digest}")
        return data

    def get(self, version_id: str) -> dict[str, Any]:
        manifest_path = self._path("versions", version_id)
        if not manifest_path.exists():
            raise StoreError(f"missing version {version_id}")
        manifest = json.loads(manifest_path.read_bytes())
        if manifest.get("version") != version_id:
            raise StoreError("manifest version mismatch")
        module = json.loads(self._read("shards", manifest["module_shard"]))
        snapshot = json.loads(self._read("shards", manifest["snapshot_shard"]))
        # Recompute the version ID from the stored module/snapshot.
        recomputed = version_id_for(snapshot, module, manifest["schema"])
        if recomputed != version_id:
            raise StoreError("version ID does not match stored content")
        return {"schema": manifest["schema"], "version": version_id,
                "snapshot": snapshot, "module": module,
                "stats": manifest["stats"], "unsupported": manifest["unsupported"]}

    def load(self, version_id: str,
             source_bytes: dict[str, bytes] | None = None) -> IrVersion:
        """Rebuild a live version; origins are only checked with source bytes."""
        try:
            return version_from_json(self.get(version_id), source_bytes)
        except Invalid as exc:
            raise StoreError(str(exc)) from exc

    def versions(self) -> list[str]:
        return sorted(path.stem for path in (self.root / "versions").glob("*.json"))

    def verify(self) -> list[str]:
        """Every manifest must reload and reproduce its own content ID."""
        problems: list[str] = []
        for version_id in self.versions():
            try:
                self.get(version_id)
            except (StoreError, ValueError) as exc:
                problems.append(f"{version_id}: {exc}")
        for path in (self.root / "shards").glob("*.json"):
            data = path.read_bytes()
            if sha256(data) != path.stem:
                problems.append(f"shard {path.stem}: content does not match its name")
        return problems

    def temp_files(self) -> list[str]:
        return sorted(str(p) for p in self.root.rglob("*.tmp"))


def version_id_for(snapshot: dict[str, Any], module: dict[str, Any], schema: str) -> str:
    return compute_version_id(snapshot.get("id", ""), module,
                               snapshot.get("config", {}), schema)


def migrate_store(root: str | Path) -> dict[str, Any]:
    """Copy a v1 store into a fresh v2 store, verify it, then swap.

    The old directory is kept as ``<root>.v1-backup-<utc>``. Nothing is deleted
    and the swap only happens after every version in the new store verifies.
    """
    root = Path(root)
    if not root.exists():
        raise StoreError(f"no store at {root}")
    marker = read_marker(root)
    if marker is not None:
        if marker.get("store_schema") == STORE_SCHEMA:
            return {"status": "already-current", "schema": STORE_SCHEMA,
                    "versions": len(Store(root, create=False).versions())}
        raise StoreError(f"unsupported source schema {marker.get('store_schema')!r}")

    staging = root.with_name(root.name + ".migrating")
    if staging.exists():
        shutil.rmtree(staging)
    (staging / "shards").mkdir(parents=True)
    (staging / "versions").mkdir(parents=True)
    for folder in ("shards", "versions"):
        for path in (root / folder).glob("*.json"):
            shutil.copy2(path, staging / folder / path.name)
    _marker_path(staging).write_bytes(canonical({
        "store_schema": STORE_SCHEMA,
        "migrated_from": "sigflow.seir-store/1",
        "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }))
    problems = Store(staging, create=False).verify()
    if problems:
        shutil.rmtree(staging)
        raise StoreError("migration verification failed: " + "; ".join(problems))

    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    backup = root.with_name(root.name + ".v1-backup-" + stamp)
    root.rename(backup)
    staging.rename(root)
    return {"status": "migrated", "schema": STORE_SCHEMA,
            "versions": len(Store(root, create=False).versions()),
            "backup": str(backup)}
