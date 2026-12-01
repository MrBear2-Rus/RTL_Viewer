#!/usr/bin/env python3
"""SEIR phase-1 store regression: immutable shards, version identity, tamper detection."""
from __future__ import annotations

import json
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import seir_core as seir  # noqa: E402
import seir_store as store  # noqa: E402

FAILS: list[str] = []


def check(condition: bool, label: str, detail: str = "") -> None:
    if condition:
        print("ok  ", label)
    else:
        FAILS.append(label)
        print("FAIL", label, ("< " + detail[:300]) if detail else "")


def snapshot(text: str):
    data = text.encode("utf-8")
    import hashlib
    digest = hashlib.sha256(data).hexdigest()
    sid = hashlib.sha256(json.dumps({"files": {"m.v": digest}, "config": {}},
                                    sort_keys=True).encode()).hexdigest()
    return seir.Snapshot(sid, {"m.v": digest}, {"m.v": data}, {})


def main() -> int:
    text = Path(HERE / "tests" / "assign.v").read_text(encoding="utf-8")
    ir = seir.elaborate(snapshot(text), "m")
    with tempfile.TemporaryDirectory(prefix="seir-store-") as tmp:
        root = Path(tmp)
        first = store.Store(root)
        version_id = first.put(ir)
        check(version_id == ir.id, "store key equals version ID")
        check(first.versions() == [ir.id], "version listed", str(first.versions()))
        loaded = first.get(ir.id)
        check(loaded["module"]["name"] == "m" and loaded["version"] == ir.id,
              "round-trip module/version")
        check(loaded["module"]["assigns"][0]["expr"]["kind"] == "binary",
              "round-trip typed expression")

        # Re-put is idempotent and must not mutate existing shards.
        again = store.Store(root)
        check(again.put(ir) == ir.id and again.get(ir.id)["module"] == loaded["module"],
              "put is idempotent")

        # Tamper a module shard: get must reject it.
        manifest = json.loads((root / "versions" / f"{ir.id}.json").read_text(encoding="utf-8"))
        shard = root / "shards" / f"{manifest['module_shard']}.json"
        original = shard.read_bytes()
        shard.write_bytes(original.replace(b'"m"', b'"tampered"'))
        try:
            first.get(ir.id)
        except store.StoreError:
            check(True, "tampered module shard rejected")
        else:
            check(False, "tampered module shard rejected", "get succeeded")
        corrupted = shard.read_bytes()
        try:
            first.put(ir)
        except store.StoreError:
            check(shard.read_bytes() == corrupted, "put refuses to overwrite a corrupt shard")
        else:
            check(False, "put refuses to overwrite a corrupt shard", "put succeeded")
        shard.write_bytes(original)
        check(first.get(ir.id)["module"]["name"] == "m", "restored shard reads")

        # Tamper the manifest's version string.
        manifest_path = root / "versions" / f"{ir.id}.json"
        bad = dict(manifest)
        bad["version"] = "0" * 64
        manifest_path.write_text(json.dumps(bad), encoding="utf-8")
        try:
            first.get(ir.id)
        except store.StoreError:
            check(True, "tampered manifest rejected")
        else:
            check(False, "tampered manifest rejected", "get succeeded")

    if FAILS:
        print("FAILED:", ", ".join(FAILS))
        return 1
    print("PASSED: SEIR phase-1 store (immutable shards, identity, tamper detection)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
