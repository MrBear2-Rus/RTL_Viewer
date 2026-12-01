#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U3.4: hierarchy and technology mapping.
//
// Two rules, both about not lying:
//   * hierarchy is *preserved* by the frozen pass list; `flatten` is available as an
//     explicit extra pass, and the report says which world the graph is in instead of
//     assuming one;
//   * a cell that came from a technology library has no semantic model here, so it is
//     **opaque**: it can be shown, moved and counted, but not internally edited, and
//     the refusal says exactly that.  A "precise" edit inside a mapped gate would be a
//     fiction.
using Json = nlohmann::json;

inline constexpr const char* kHierarchySchema = "sigflow.ir/hierarchy/1";

// How a cell can be treated: "editable" (a generic RTL cell with a known shape),
// "generic" (a generic cell whose lowering is allowed), "opaque" (technology mapping
// or an unknown primitive).
std::string ClassOf(const std::string& cell_type);

// The hierarchy state of one graph: instances per definition, and whether the design
// is preserved or flattened.
Json HierarchyState(const Json& graph);

// Runs `flatten` as an explicit extra pass and reports the before/after hierarchy.
Json RunFlatten(const std::string& config_path);

// Refuses an edit that would reach inside an opaque cell.
Json CheckEditable(const Json& graph, const std::string& cell_id);

// The cells of one graph with their class, so a UI can grey the opaque ones out.
Json ClassifyCells(const Json& graph);

}  // namespace sigflow::graph_edit
