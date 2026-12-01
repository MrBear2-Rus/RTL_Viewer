#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U2.3 / U3.5 analyses over the graph document.  The C++ graph is the same
// `sigflow.sgraph/1` JSON the rest of the product produces, so these read the
// published tables (`defs`/`ports`/`instances`/`cells`/`nets`/`connections`)
// instead of introducing a second object model.
using Json = nlohmann::json;

// Passive-addition verdict: can a placement be proved by equivalence?  A new
// instance is passive when none of its output nets reaches an output port of its
// parent definition.  `ok=false` carries a refusal code.
Json ClassifyAddition(const Json& graph, const std::string& instance);

// Nets driven through a child instance's output port, per definition, plus the
// cross-hierarchy multi-driver hazards.  `definition` empty means every definition.
Json CrossModuleDrivers(const Json& graph, const std::string& definition = "");

// U3.5 storage records: one entry per memory, with its ports, modes and read
// latency, plus the facts the netlist cannot express (`unproven`).
Json MemoryRecords(const Json& graph);

// U3.5 sequential summary: clock domains, registers/latches, cross-domain nets.
Json SequentialSummary(const Json& graph);

}  // namespace sigflow::graph_edit
