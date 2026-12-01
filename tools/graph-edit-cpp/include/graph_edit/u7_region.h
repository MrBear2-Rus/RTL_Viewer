#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U7.3: region regeneration.
//
// When a change cannot be expressed as one unique local patch, the honest fallback is to
// regenerate the **smallest closed region** around it.  "Closed" has a precise meaning
// here: every net the region touches either lives entirely inside it, or is a **boundary**
// (a port of the definition, or a net with a use point outside the region) whose external
// use points are listed and preserved.
//
// Two things this module refuses to do:
//   * regenerate a region that is not closed (that would silently change an outside use);
//   * invent a name that already exists (a generated wire that collides with a user name
//     would merge two signals).
using Json = nlohmann::json;

inline constexpr const char* kRegionSchema = "sigflow.ir/region-regen/1";

// `seeds` are the objects the user's intent touches.  `kind` is a hint about why the
// regeneration is needed: "expression", "process" or "branch".
// Refusals: `region.empty_seeds`, `region.unknown_seed`, `region.not_closed`.
Json PlanRegionRegeneration(const Json& graph, const std::string& definition,
                            const std::vector<std::string>& seeds,
                            const std::string& kind = "expression");

// Fresh names for the region's generated objects, avoiding everything already used in the
// definition.  Deterministic: the same region and taken set give the same names.
Json RegionNames(const Json& region, const std::vector<std::string>& taken,
                 const std::string& prefix = "w_regen_");

// Whether every net of the region is either internal or listed as a boundary.
Json VerifyRegionClosed(const Json& graph, const Json& region);

}  // namespace sigflow::graph_edit
