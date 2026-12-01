#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U8.5: four-state and library-model capabilities.
//
// A 2-state proof and a 4-state design are different objects.  A solver that only knows 0
// and 1 cannot see an X, so it cannot show that an edit preserves what an X would do - and
// a check that never modelled X must not be reported as "4-state correct".
//
// The capabilities are therefore kept apart, not summed into one "verified" flag:
//   * two_state        - 0/1 only;
//   * x_aware          - X propagation modelled;
//   * z_aware          - Z / inout modelled;
//   * primitive_model  - the library declares a model for this cell.
// An edit states what it **requires**; a proof states what it **covers**; the check refuses
// any claim where the coverage is smaller than the requirement.
using Json = nlohmann::json;

inline constexpr const char* kFourStateSchema = "sigflow.ir/state-capability/1";

// The capability vocabulary and what each one can and cannot see.
Json StateCapabilities();

// What an edit of this kind requires: "2-state", "x", "z" or "primitive".
// Refusals: `state.unknown_requirement`.
Json RequirementOf(const std::string& requirement);

// `request` = {"required": ["x","z"], "proof": {"capabilities": ["two_state"], "model": ...}}
// Refusals: `state.coverage_missing` (with what is missing), `state.bad_request`.
Json CheckStateCoverage(const Json& request);

}  // namespace sigflow::graph_edit
