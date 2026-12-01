#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Observation points and preserve domains (ported from sg_draft.py).  These decide
// which outputs a verification must hold fixed after an edit: everything that is an
// observation of the design *except* what flows out of the edited object.
using Json = nlohmann::json;

// Every observation point of one definition: its output ports plus every driven
// connection that is not a port (a port's own connection is the port itself).
Json ObservationPoints(const Json& graph, const std::string& definition);

// The subset of `ObservationPoints` that does not depend on `edited_owner`'s
// downstream cone, so an edit is verified against the outputs it cannot change.
// An empty `edited_owner` keeps every point.
Json PreserveAfterEdit(const Json& graph, const std::string& definition,
                       const std::string& edited_owner);

// The transitive downstream nets of `owner` inside one definition (exposed because
// both the analysis path and the verification path need exactly this walk).
Json DownstreamNets(const Json& graph, const std::string& definition,
                    const std::string& owner);

}  // namespace sigflow::graph_edit
