#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U5.9: the built-in cell registry.
//
// A netlist from the locked Yosys version contains a small, known set of `$` cells plus
// whatever techmapped cells the flow produced.  This registry says, per cell type, which
// family it belongs to and which pins carry which role - so a pin can be named in an
// intent instead of guessed, and a techmapped cell can be *correctly* treated as opaque
// instead of being edited as if its internals were known.
using Json = nlohmann::json;

inline constexpr const char* kRegistrySchema = "sigflow.ir/cell-registry/1";

// The Yosys version this registry was built against; a flow that reports a different
// version must not assume these semantics.
std::string LockedYosysVersion();

// The whole registry: version, families, entries, counts.
Json CellRegistry();

// One entry.  An unknown type is reported as `mapped` and `editable: false` - never as
// a generic cell with invented pins.
Json LookupCell(const std::string& cellType);

// Checks a concrete cell document against the declared semantics of its type.
// Refusals: `registry.unknown_cell`, `registry.pin_mismatch`,
// `registry.mapped_is_opaque`.
Json CheckCellSemantics(const Json& cell);

}  // namespace sigflow::graph_edit
