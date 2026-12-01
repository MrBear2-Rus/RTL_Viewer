#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Per-pass provenance by replay (the C++ replacement for pytest-driven
// sg_provenance replay).
//
// The frozen snapshot carries its pass list, so a replay is the same elaboration run
// **once per prefix of that list**: after each pass the cell set is compared by
// `module.cell` name, which turns "this pass merged/removed/created something" from a
// claim into evidence.  A pass whose family the product does not instrument is
// reported as `unknown` - the replay never promotes it to an event.
using Json = nlohmann::json;

inline constexpr const char* kReplaySchema = "sigflow.ir/pass-replay/1";

// The cell identity set of a Yosys JSON netlist ("module.cell").
Json CellIdentities(const Json& netlist);
Json CellIdentitiesFromText(const std::string& netlist_text);

// Runs the project's frozen pass list one pass at a time and reports, for each pass,
// its family/support, its event class, and the cells it added and removed.
Json ReplayPasses(const std::string& config_path);

}  // namespace sigflow::graph_edit
