#!/usr/bin/env python3
"""Bit-level import probe (NOT SEIR); see docs/architecture/rtl-editing-ir/.

This is a probe used to pin down bit-level JSON semantics before any Viewer
wiring.  It is not a semantic model and deliberately keeps more information
than the current viewer's bitOwner map:

  * SignalRef: snapshot + stage + module + object/pin + bit + packed position
    + HDL index + net positions (a repeated bit may appear at several positions)
  * BitConnection: driver refs, sink refs, constants, resolution kind
  * ModuleRecord: specialization key, blackbox flag, ports with packed bits,
    instances, connections
  * RelationRecord / ViewContract: placeholders with explicit status fields;
    they are not populated by import and are never reported as verified.

Usage:
    python -X utf8 ir.py --source design.v --top m --out ir.json
    python -X utf8 ir.py --netlist m.json --top m --out ir.json
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

ROOT = next((p for p in Path(__file__).resolve().parents if (p / "build-local").is_dir()
             or (p / "external" / "fpga-tools").is_dir()), Path(__file__).resolve().parents[2])
ENGINE = Path(os.environ.get("RTL_ENGINE")
              or (ROOT / "build-local" / "rtl-engine"
                  / ("rtl-engine.exe" if os.name == "nt" else "rtl-engine")))

STAGES = ("hir", "behavior", "generic-netlist", "tech", "view")


@dataclass(frozen=True)
class SignalRef:
    snapshot: str
    stage: str
    module: str
    instance_path: tuple[str, ...]
    object_id: str
    pin: str
    bit: int | str
    packed_position: int
    hdl_index: int | None
    net_positions: tuple[int, ...] = ()


@dataclass
class BitConnection:
    key: str
    drivers: list[SignalRef] = field(default_factory=list)
    sinks: list[SignalRef] = field(default_factory=list)
    constants: list[dict[str, Any]] = field(default_factory=list)
    resolution: str = "unknown"   # driver | multi_driver | constant | undriven | blackbox | unknown


@dataclass
class PortRecord:
    name: str
    direction: str
    width: int
    offset: int
    upto: int
    packed_bits: list[int | str]


@dataclass
class InstanceRecord:
    path: tuple[str, ...]
    type_name: str
    base_module: str
    parameterized: bool
    parameters: dict[str, str]


@dataclass
class ModuleRecord:
    name: str
    base_module: str
    parameterized: bool
    parameters: dict[str, str]
    blackbox: bool
    ports: dict[str, PortRecord]
    instances: list[InstanceRecord]
    connections: dict[str, BitConnection]


@dataclass
class RelationRecord:
    lhs_refs: list[str] = field(default_factory=list)
    rhs_refs: list[str] = field(default_factory=list)
    relation_kind: str = "unset"
    transform: str = ""
    assumptions: list[str] = field(default_factory=list)
    clock: str | None = None
    horizon: str | None = None
    check_status: str = "unknown"   # proposed | checked_bounded | proved | refuted | unknown
    evidence_ref: str | None = None


@dataclass
class ViewContract:
    snapshot: str = ""
    stage: str = ""
    query_kind: str = ""
    observed_refs: list[str] = field(default_factory=list)
    temporal_bound: int | None = None
    preserved_queries: list[str] = field(default_factory=list)
    unsupported_queries: list[str] = field(default_factory=list)
    checker_ref: str | None = None


@dataclass
class BitImport:
    schema: str
    snapshot: str
    stage: str
    top: str
    modules: dict[str, ModuleRecord]
    stats: dict[str, int]
    relations: list[RelationRecord] = field(default_factory=list)
    view_contracts: list[ViewContract] = field(default_factory=list)


def parse_module_name(name: str) -> tuple[str, dict[str, str], bool]:
    if not name.startswith("$paramod\\"):
        return name, {}, False
    parts = name[len("$paramod\\"):].split("\\")
    base = parts[0] if parts else name
    parameters: dict[str, str] = {}
    for part in parts[1:]:
        if "=" in part:
            key, value = part.split("=", 1)
            parameters[key] = value
    return base, parameters, True


def bit_key(bit: int | str) -> str:
    return str(bit)


def hdl_index_for(port: dict[str, Any], position: int) -> int:
    width = len(port.get("bits", []))
    offset = int(port.get("offset", 0))
    if port.get("upto"):
        return offset + position
    return offset + max(width - 1 - position, 0)


def import_netlist(raw: bytes, top: str | None = None, stage: str = "generic-netlist") -> BitImport:
    data = json.loads(raw.decode("utf-8"))
    modules_raw = data.get("modules", {})
    if not modules_raw:
        raise ValueError("yosys json: no modules")
    snapshot = hashlib.sha256(raw).hexdigest()
    if top is None:
        instantiated = set()
        for module in modules_raw.values():
            for cell in module.get("cells", {}).values():
                instantiated.add(parse_module_name(cell.get("type", ""))[0])
        candidates = [name for name in modules_raw if parse_module_name(name)[0] not in instantiated]
        top = candidates[0] if candidates else next(iter(modules_raw))

    modules: dict[str, ModuleRecord] = {}
    for name, raw_module in modules_raw.items():
        base, parameters, parameterized = parse_module_name(name)
        blackbox = str((raw_module.get("attributes") or {}).get("blackbox", "")).endswith("1")
        ports = {
            pname: PortRecord(pname, pdata.get("direction", "input"),
                              len(pdata.get("bits", [])), int(pdata.get("offset", 0)),
                              int(pdata.get("upto", 0)), list(pdata.get("bits", [])))
            for pname, pdata in raw_module.get("ports", {}).items()
        }
        net_positions: dict[str, list[int]] = {}
        for net in raw_module.get("netnames", {}).values():
            for position, bit in enumerate(net.get("bits", [])):
                net_positions.setdefault(bit_key(bit), []).append(position)

        connections: dict[str, BitConnection] = {}

        def connection(bit: int | str) -> BitConnection:
            key = bit_key(bit)
            return connections.setdefault(key, BitConnection(key=key))

        def add_ref(bit: int | str, ref: SignalRef, role: str) -> None:
            item = connection(bit)
            (item.drivers if role == "driver" else item.sinks).append(ref)

        for pname, pdata in raw_module.get("ports", {}).items():
            direction = pdata.get("direction", "input")
            for position, bit in enumerate(pdata.get("bits", [])):
                if isinstance(bit, str):
                    connection(bit).constants.append({"position": position, "value": bit})
                    continue
                ref = SignalRef(snapshot, stage, name, (), f"port:{pname}", pname, bit,
                                position, hdl_index_for(pdata, position),
                                tuple(net_positions.get(bit_key(bit), ())))
                if direction == "input":
                    add_ref(bit, ref, "driver")
                elif direction == "output":
                    add_ref(bit, ref, "sink")
                else:
                    add_ref(bit, ref, "driver")
                    add_ref(bit, ref, "sink")

        instances: list[InstanceRecord] = []
        for cname, cell in raw_module.get("cells", {}).items():
            cell_type = cell.get("type", "")
            cbase, cparams, cparameterized = parse_module_name(cell_type)
            instances.append(InstanceRecord((cname,), cell_type, cbase, cparameterized, cparams))
            directions = cell.get("port_directions", {})
            for pin, bits in cell.get("connections", {}).items():
                direction = directions.get(pin, "unknown")
                for position, bit in enumerate(bits):
                    if isinstance(bit, str):
                        connection(bit).constants.append(
                            {"position": position, "value": bit, "cell": cname, "pin": pin})
                        continue
                    ref = SignalRef(snapshot, stage, name, (cname,),
                                    f"cell:{cname}:{pin}", pin, bit, position, None,
                                    tuple(net_positions.get(bit_key(bit), ())))
                    if direction == "output":
                        add_ref(bit, ref, "driver")
                    elif direction == "input":
                        add_ref(bit, ref, "sink")
                    else:
                        add_ref(bit, ref, "driver")
                        add_ref(bit, ref, "sink")

        for conn in connections.values():
            if conn.drivers and len(conn.drivers) > 1:
                conn.resolution = "multi_driver"
            elif conn.drivers:
                conn.resolution = "driver"
            elif conn.constants:
                conn.resolution = "constant"
            elif blackbox and conn.sinks:
                conn.resolution = "blackbox"
            elif conn.sinks:
                conn.resolution = "undriven"
            else:
                conn.resolution = "unknown"

        modules[name] = ModuleRecord(name, base, parameterized, parameters, blackbox,
                                     ports, instances, connections)

    stats = {
        "modules": len(modules),
        "connections": sum(len(m.connections) for m in modules.values()),
        "multi_driver": sum(1 for m in modules.values()
                            for c in m.connections.values() if c.resolution == "multi_driver"),
        "constant": sum(1 for m in modules.values()
                        for c in m.connections.values() if c.resolution == "constant"),
        "undriven": sum(1 for m in modules.values()
                        for c in m.connections.values() if c.resolution == "undriven"),
        "blackbox": sum(1 for m in modules.values() if m.blackbox),
        "parameterized": sum(1 for m in modules.values() if m.parameterized),
    }
    return BitImport("sigflow.bit-import/1", snapshot, stage, top or "", modules, stats)


def import_source(source: Path, top: str | None, stage: str, workdir: Path) -> BitImport:
    workdir.mkdir(parents=True, exist_ok=True)
    netlist = workdir / "netlist.json"
    command = [str(ENGINE), str(source)]
    if top:
        command.append(top)
    command.append(str(netlist))
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8")
    if result.returncode:
        raise RuntimeError((result.stderr or result.stdout)[-1200:])
    return import_netlist(netlist.read_bytes(), top, stage)


def report(ir: BitImport) -> dict[str, Any]:
    return asdict(ir)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source")
    parser.add_argument("--netlist")
    parser.add_argument("--top")
    parser.add_argument("--stage", default="generic-netlist", choices=STAGES)
    parser.add_argument("--out", required=True)
    parser.add_argument("--workdir", default="")
    args = parser.parse_args()
    try:
        if args.source:
            ir = import_source(Path(args.source), args.top, args.stage,
                               Path(args.workdir or (Path(args.out).parent / "ir-work")))
        elif args.netlist:
            ir = import_netlist(Path(args.netlist).read_bytes(), args.top, args.stage)
        else:
            parser.error("--source or --netlist is required")
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"FAIL ir import: {exc}", file=sys.stderr)
        return 2
    Path(args.out).write_text(json.dumps(report(ir), indent=2, ensure_ascii=False),
                              encoding="utf-8")
    print(f"bit-import modules={ir.stats['modules']} connections={ir.stats['connections']} "
          f"multi={ir.stats['multi_driver']} const={ir.stats['constant']} "
          f"undriven={ir.stats['undriven']} top={ir.top}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
