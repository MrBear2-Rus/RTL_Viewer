#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U2.3: the behaviour guard.
//
// The graph is built from a netlist, so an `always` block is already muxes and
// registers by the time an edit sees it.  Editing that structure as if it were plain
// combinational logic is exactly how a blocking/NBA distinction, a priority chain or a
// latch gets silently changed - so the guard refuses it and says which rule it would
// break.
//
// The guard is deliberately conservative: it refuses when it cannot prove the target is
// outside every sequential cone, and it lists the sequential cells it found.
using Json = nlohmann::json;

inline constexpr const char* kBehaviourSchema = "sigflow.ir/behaviour-guard/1";

// Whether an edit may touch `target` (a cell id) in this definition.
// Refusals: `behaviour.unknown_target`, `behaviour.sequential_cone`,
// `behaviour.latch_in_path`, `behaviour.cross_domain`, `behaviour.memory_target`.
Json CheckEditAllowed(const Json& graph, const std::string& definition,
                      const std::string& target);

// The sequential facts of a definition that the guard uses, exposed so a UI can warn
// before the user commits to an edit.
Json BehaviourFacts(const Json& graph, const std::string& definition);

}  // namespace sigflow::graph_edit
