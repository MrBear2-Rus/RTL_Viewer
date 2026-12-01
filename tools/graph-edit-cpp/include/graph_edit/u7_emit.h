#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U7.8: emitting a component back to RTL.
//
// Three shapes, chosen by what the component is:
//   * a **base gate** becomes an expression (`assign y = a & b;`) - the smallest honest
//     output for a cell that has a Verilog operator;
//   * a **word-level cell** becomes a semantic template (a small module), because width
//     correct arithmetic has no single V2005 operator for every case;
//   * a **subgraph** becomes a wrapper module whose ports are its boundary nets.
//
// Three things travel with the text, and none of them is optional:
//   * the declarations, ports, dependencies and new files, as one group;
//   * the **four-state** statement: which constructs the emission uses and whether X/Z
//     survive them. Claiming "4-state correct" for a 2-state construct is the failure this
//     field exists to prevent;
//   * a **form note**: after saving, synthesis may merge or fold what was emitted. That is
//     expected, and the note says so instead of pretending the netlist will look the same.
using Json = nlohmann::json;

inline constexpr const char* kEmitSchema = "sigflow.ir/component-emit/1";

// `request` kinds: "gate", "word", "subgraph".  See PlanComponentEmission.
// Refusals: `emit.unknown_kind`, `emit.unknown_cell`, `emit.missing_width`,
// `emit.no_ports`.
Json PlanComponentEmission(const Json& request);

}  // namespace sigflow::graph_edit
