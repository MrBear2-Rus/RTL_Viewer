#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Fragment boundary derivation (ported from the boundary half of sg_fragment.py).
//
// A selection inside one definition is classified from the graph, never from names:
//   * an internal net is driven by the selection and consumed only by it;
//   * a boundary input is driven outside the selection and consumed inside;
//   * a boundary output is driven inside and consumed outside;
//   * a net with no driver, or one both driven and consumed by the selection while
//     also driven outside, is reported instead of guessed.
// Cells are refused: a synthesized cell has no source statement to copy, so "copy
// this cell" is a re-emission problem (U7), not a fragment.
using Json = nlohmann::json;

// `selection` holds instance/cell names (or ids) inside `definition`.
Json ExtractFragmentBoundary(const Json& graph, const std::string& definition,
                             const std::vector<std::string>& selection);

// A stable digest of the derived fragment, so two derivations can be compared.
std::string FragmentDigest(const Json& fragment);

}  // namespace sigflow::graph_edit
