"""Differential + scaling fixtures for the layout engine.

Generates graph.json documents in the exact artifact schema produced by
`sigflow::graph_edit::BuildGraph` (defs/ports/instances/cells/nets/connections)
so `layout_bench` can run the reference and the optimised ComputeLayout on the
same input and their output can be compared byte for byte.

Usage:
  python gen_graphs.py random <out_dir> <count> [seed]
  python gen_graphs.py large  <out_dir> [instances] [bits]
  python gen_graphs.py hub    <out_dir> [fanout]
"""
import json
import os
import random
import sys


def _net(prefix, parent, index, width, bit_base):
    bits = list(range(bit_base, bit_base + width))
    return {
        "id": f"{prefix}@n{index}",
        "parent": parent,
        "name": f"n{index}",
        "width": width,
        "bits": bits,
        "hide_name": False,
    }


def _connection(prefix, parent, owner, pin, direction, net_ids):
    width = len(net_ids)
    return {
        "id": f"{prefix}@x{owner}.{pin}",
        "parent": parent,
        "owner": owner,
        "pin": pin,
        "direction": direction,
        "net_ids": list(net_ids),
        "bits": list(range(width)),
        "origin": {"kind": "unknown"},
        "lsb": 0,
        "width": width,
        "bit_range": {
            "msb": max(0, width - 1),
            "lsb": 0,
            "width": width,
            "direction": "single" if width == 1 else "descending",
        },
    }


def random_graph(seed):
    rnd = random.Random(seed)
    defs, ports, instances, cells, nets, connections = [], [], [], [], [], []
    definition_count = rnd.randint(1, 3)
    module_names = [f"mod{d}" for d in range(definition_count)]

    for d in range(definition_count):
        def_id = f"@def{d}"
        prefix = f"d{d}"
        input_count = rnd.randint(0, 4)
        output_count = rnd.randint(0, 4)
        def_ports = []
        for k in range(input_count + output_count):
            direction = "input" if k < input_count else "output"
            port_id = f"@port{d}_{k}"
            port = {
                "id": port_id,
                "name": f"p{k}",
                "direction": direction,
                "width": rnd.randint(1, 4),
                "parent": def_id,
            }
            # Occasionally a port referenced by the definition has no entry in
            # the ports table: the layout skips it, it must not crash.
            if rnd.random() < 0.9:
                ports.append(port)
            def_ports.append(port_id)

        def_instances, def_cells = [], []
        for k in range(rnd.randint(0, 3)):
            instance_id = f"@inst{d}_{k}"
            instances.append(
                {
                    "id": instance_id,
                    "name": f"u{k}",
                    "parent": def_id,
                    "module_ref": rnd.choice(module_names + ["missing_module"]),
                    "params": {},
                }
            )
            def_instances.append(instance_id)
        for k in range(rnd.randint(0, 3)):
            cell_id = f"@cell{d}_{k}"
            pins = []
            for j in range(rnd.randint(1, 3)):
                pins.append(
                    {
                        "pin": f"a{j}",
                        "width": rnd.randint(1, 3),
                        "direction": rnd.choice(["input", "output"]),
                    }
                )
            cells.append(
                {
                    "id": cell_id,
                    "name": f"g{k}",
                    "parent": def_id,
                    "cell_type": "$_AND_",
                    "pins": pins,
                    "params": {},
                }
            )
            def_cells.append(cell_id)

        def_nets = []
        bit_base = 0
        for k in range(rnd.randint(0, 8)):
            width = rnd.randint(1, 3)
            def_nets.append(_net(prefix, def_id, k, width, bit_base))
            bit_base += width
        nets.extend(def_nets)
        net_ids = [net["id"] for net in def_nets]

        owners = []
        for instance_id in def_instances:
            owners.append((instance_id, "output"))
        for cell_id in def_cells:
            owners.append((cell_id, "input"))
        for port in def_ports:
            port_doc = next((p for p in ports if p["id"] == port), None)
            direction = port_doc["direction"] if port_doc else "input"
            owners.append((port, direction))
        # A connection whose owner is not listed by the definition still has to
        # be ignored by the layout, not crash it.
        if rnd.random() < 0.3:
            owners.append((f"@orphan{d}", "output"))

        for owner, direction in owners:
            for pin_index in range(rnd.randint(0, 2)):
                width = rnd.randint(1, 3)
                chosen = [
                    rnd.choice(net_ids + ["@missing_net"]) for _ in range(width)
                ] if net_ids else []
                chosen = [net for net in chosen if rnd.random() < 0.9]
                if chosen and rnd.random() < 0.3:
                    chosen.append(chosen[0])
                connections.append(
                    _connection(prefix, def_id, owner, f"p{pin_index}", direction, chosen)
                )

        defs.append(
            {
                "id": def_id,
                "name": module_names[d],
                "origin": {"kind": "unknown"},
                "ports": def_ports,
                "instances": def_instances,
                "cells": def_cells,
                "attrs": {},
            }
        )

    return {
        "version": f"graph-{seed}",
        "top": module_names[0],
        "defs": defs,
        "ports": ports,
        "instances": instances,
        "cells": cells,
        "nets": nets,
        "connections": connections,
        "usesites": [],
        "relations": [],
    }


def _net_with_id(net_id, parent, name, width, bit_base):
    return {
        "id": net_id,
        "parent": parent,
        "name": name,
        "width": width,
        "bits": list(range(bit_base, bit_base + width)),
        "hide_name": False,
    }


def dag_graph(seed):
    """Acyclic fixture: every driver feeds strictly later loads.

    The layout's column rank is the longest driver->load path, so an acyclic
    fixture is the exact equivalence case: reference and optimised layout must
    produce the same bytes. Cycles are covered separately on purpose.
    """
    rnd = random.Random(seed)
    defs, ports, instances, cells, nets, connections = [], [], [], [], [], []
    definition_count = rnd.randint(1, 2)
    module_names = [f"mod{d}" for d in range(definition_count)]
    bit_base = 0

    for d in range(definition_count):
        def_id = f"@def{d}"
        prefix = f"d{d}"
        input_count = rnd.randint(1, 3)
        def_ports = []
        for k in range(input_count):
            port_id = f"@port{d}_{k}"
            ports.append({"id": port_id, "name": f"i{k}", "direction": "input", "width": 1})
            def_ports.append(port_id)
        output_id = f"@port{d}_o"
        ports.append({"id": output_id, "name": "o", "direction": "output", "width": 1})

        # One net per stage, driven by exactly one owner and loaded by later ones.
        stage_count = rnd.randint(4, 9)
        stage_nets = []
        for s in range(stage_count):
            net_id = f"@n{d}_{s}"
            width = 1 if s % 3 else rnd.randint(2, 4)
            nets.append(_net_with_id(net_id, def_id, f"n{s}", width, bit_base))
            bit_base += width
            stage_nets.append(net_id)

        def_cells, def_instances = [], []
        for s in range(stage_count):
            is_instance = s % 2 == 0
            owner_id = f"@{'inst' if is_instance else 'cell'}{d}_{s}"
            if is_instance:
                instances.append({"id": owner_id, "name": f"u{s}", "parent": def_id,
                                  "module_ref": rnd.choice(module_names), "params": {}})
                def_instances.append(owner_id)
            else:
                cells.append({"id": owner_id, "name": f"g{s}", "parent": def_id,
                              "cell_type": "$_BUF_",
                              "pins": [{"pin": "a", "width": 1, "direction": "input"},
                                       {"pin": "y", "width": 1, "direction": "output"}],
                              "params": {}})
                def_cells.append(owner_id)
            # Loads: the top inputs or the previous stage (strictly earlier).
            sources = []
            if s == 0 or rnd.random() < 0.25:
                sources = [rnd.choice(def_ports)] if def_ports else []
            if s > 0:
                sources.append(stage_nets[rnd.randrange(0, s)])
            for index, source in enumerate(sources):
                connections.append(_connection(prefix, def_id, owner_id,
                                               "a" if not is_instance else f"p{index}",
                                               "input", [source]))
            # Drives this stage's net (or a later one, never an earlier one).
            target_stage = rnd.randrange(s, stage_count)
            net = nets[[net["id"] for net in nets].index(stage_nets[target_stage])]
            width = max(1, net["width"])
            connections.append(_connection(prefix, def_id, owner_id,
                                           "y" if not is_instance else f"p{index + len(sources)}",
                                           "output",
                                           [stage_nets[target_stage]] * width))
        connections.append(_connection(prefix, def_id, output_id, "o", "output",
                                       [stage_nets[-1]]))
        defs.append({"id": def_id, "name": module_names[d], "origin": {"kind": "unknown"},
                     "ports": def_ports + [output_id], "instances": def_instances,
                     "cells": def_cells, "attrs": {}})

    return {"version": f"dag-{seed}", "top": module_names[0], "defs": defs, "ports": ports,
            "instances": instances, "cells": cells, "nets": nets, "connections": connections,
            "usesites": [], "relations": []}


def large_graph(instances_count, bus_width):
    """A wide design: 400 instances chained through 8-bit buses, no cycles."""
    defs, ports, instances, nets, connections = [], [], [], [], []
    def_id = "@def0"
    top_in = "@port_in"
    top_out = "@port_out"
    ports.append({"id": top_in, "name": "clk", "direction": "input", "width": 1})
    ports.append({"id": top_out, "name": "q", "direction": "output", "width": bus_width})
    connections.append(_connection("d0", def_id, top_in, "clk", "input", ["@s_in"]))
    connections.append(
        _connection("d0", def_id, top_out, "q", "output", [f"@s{instances_count - 1}_1"])
    )
    nets.append(_net_with_id("@s_in", def_id, "in", 1, 0))
    bit_base = 1
    def_instances = []
    for index in range(instances_count):
        instance_id = f"@inst{index}"
        instances.append(
            {
                "id": instance_id,
                "name": f"u{index:04d}",
                "parent": def_id,
                "module_ref": "leaf",
                "params": {},
            }
        )
        def_instances.append(instance_id)
        for stage in range(2):
            width = 1 if stage == 0 else bus_width
            # Stage 0 is fed by the previous stage of the previous instance (or
            # by the top input), stage 1 feeds the next instance: one long chain.
            source = "@s_in" if index == 0 else f"@s{index - 1}_1"
            net_id = f"@s{index}_{stage}"
            nets.append(_net_with_id(net_id, def_id, f"s{index}_{stage}", width, bit_base))
            bit_base += width
            direction = "input" if stage == 0 else "output"
            connections.append(
                _connection("d0", def_id, instance_id, f"p{stage}", direction,
                            [source] + [net_id] * (width - 1))
            )
    defs.append(
        {
            "id": def_id,
            "name": "top",
            "origin": {"kind": "unknown"},
            "ports": [top_in, top_out],
            "instances": def_instances,
            "cells": [],
            "attrs": {},
        }
    )
    return {
        "version": "graph-large",
        "top": "top",
        "defs": defs,
        "ports": ports,
        "instances": instances,
        "cells": [],
        "nets": nets,
        "connections": connections,
        "usesites": [],
        "relations": [],
    }


def hub_graph(fanout):
    """One net driven by `fanout` owners and loaded by `fanout` owners.

    This is the worst case of the edge derivation: every load/bit pair has to
    meet every driver on the shared net.
    """
    defs, ports, instances, cells, nets, connections = [], [], [], [], [], []
    def_id = "@def0"
    ports.append({"id": "@port0", "name": "in", "direction": "input", "width": 1})
    connections.append(_connection("d0", def_id, "@port0", "in", "input", ["@hubnet"]))
    nets.append(_net("hub", def_id, 0, 1, 0))
    for index in range(fanout):
        cell_id = f"@cell{index}"
        cells.append(
            {
                "id": cell_id,
                "name": f"g{index:04d}",
                "parent": def_id,
                "cell_type": "$_BUF_",
                "pins": [{"pin": "a", "width": 1, "direction": "input"},
                         {"pin": "y", "width": 1, "direction": "output"}],
                "params": {},
            }
        )
        connections.append(_connection("d0", def_id, cell_id, "y", "output", ["@hubnet"]))
        connections.append(_connection("d0", def_id, cell_id, "a", "input", ["@hubnet"]))
    defs.append(
        {
            "id": def_id,
            "name": "top",
            "origin": {"kind": "unknown"},
            "ports": ["@port0"],
            "instances": [],
            "cells": [cell["id"] for cell in cells],
            "attrs": {},
        }
    )
    return {
        "version": "graph-hub",
        "top": "top",
        "defs": defs,
        "ports": ports,
        "instances": instances,
        "cells": cells,
        "nets": nets,
        "connections": connections,
        "usesites": [],
        "relations": [],
    }


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    mode = argv[1]
    out_dir = argv[2]
    os.makedirs(out_dir, exist_ok=True)
    if mode == "random":
        count = int(argv[3]) if len(argv) > 3 else 100
        seed = int(argv[4]) if len(argv) > 4 else 1
        for index in range(count):
            document = random_graph(seed + index)
            path = os.path.join(out_dir, f"random-{seed + index:04d}.json")
            with open(path, "w", encoding="utf-8") as stream:
                json.dump(document, stream, indent=1)
        print(f"wrote {count} random graphs to {out_dir}")
    elif mode == "dag":
        count = int(argv[3]) if len(argv) > 3 else 40
        seed = int(argv[4]) if len(argv) > 4 else 500
        for index in range(count):
            document = dag_graph(seed + index)
            path = os.path.join(out_dir, f"dag-{seed + index:04d}.json")
            with open(path, "w", encoding="utf-8") as stream:
                json.dump(document, stream, indent=1)
        print(f"wrote {count} acyclic graphs to {out_dir}")
    elif mode == "large":
        instances_count = int(argv[3]) if len(argv) > 3 else 400
        bus_width = int(argv[4]) if len(argv) > 4 else 8
        document = large_graph(instances_count, bus_width)
        path = os.path.join(out_dir, f"large-{instances_count}x{bus_width}.json")
        with open(path, "w", encoding="utf-8") as stream:
            json.dump(document, stream, indent=1)
        print(f"wrote {path}")
    elif mode == "hub":
        fanout = int(argv[3]) if len(argv) > 3 else 200
        document = hub_graph(fanout)
        path = os.path.join(out_dir, f"hub-{fanout}.json")
        with open(path, "w", encoding="utf-8") as stream:
            json.dump(document, stream, indent=1)
        print(f"wrote {path}")
    else:
        print(f"unknown mode {mode}")
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
