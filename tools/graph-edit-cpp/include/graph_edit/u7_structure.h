#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U7.4: structural write-back.
//
// Adding a definition, deleting one, cloning a definition for a single instance, removing
// a port that is still bound, or changing a parameter on a shared module are all changes
// that reach further than one object.  A plan says exactly how far:
//   * which files and definitions appear or disappear, as groups (a new definition always
//     brings its file);
//   * which instances are affected, and whether a clone isolates the change to one of them;
//   * what cannot be covered by the configuration (a parameter that is not in it), so the
//     user is told instead of being surprised later;
//   * whether a single confirmation is enough (one scope) or the change must be narrowed.
using Json = nlohmann::json;

inline constexpr const char* kStructureSchema = "sigflow.ir/structure-change/1";

// `request` kinds: add_definition, delete_definition, clone_for_instance, remove_port,
// set_parameter.  See the implementation for the exact fields each one takes.
// Refusals: `structure.unknown_kind`, `structure.definition_in_use`,
// `structure.port_in_use`, `structure.missing_field`, `structure.not_a_module`.
Json PlanStructureChange(const Json& graph, const Json& config, const Json& request);

}  // namespace sigflow::graph_edit
