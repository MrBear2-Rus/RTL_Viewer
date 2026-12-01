#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Paste planning for the C++ path (ported from the plan half of sg_subgraph.py).
//
// A multi-object paste is derived from the graph, not from names:
//   * every selected instance gets a **deterministic new identity** (unique within
//     the definition, prefix applied only when the name is taken);
//   * a net driven by the selection and consumed only by the selection is *shared*
//     between the copies (one new net, not one per copy);
//   * a net driven outside the selection stays the same net for every copy (the
//     boundary is reused, never duplicated);
//   * a cell selection is refused: a cell has no source statement, so it is not a
//     paste unit.
using Json = nlohmann::json;

// `selection` holds instance names/ids inside `definition`.
// `offset_x`/`offset_y` are the requested relative layout shift of the copies.
Json PlanPaste(const Json& graph, const std::string& definition,
               const std::vector<std::string>& selection,
               const std::string& prefix = "p_", double offset_x = 40.0,
               double offset_y = 40.0);

}  // namespace sigflow::graph_edit
