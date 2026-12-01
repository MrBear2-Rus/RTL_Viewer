#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U4.5: candidate resolution with a deterministic order.
//
// `u2_resolve` answers unique/multiple/unknown/stale from the evidence tier alone.
// This module adds the two things U4.5 also demands:
//   * filtering by scope (definition/instance/specialisation) and by the event chain,
//     so a semantically impossible candidate is dropped rather than ranked;
//   * a **deterministic rank** over the survivors, so two runs of the same query give
//     the same order and the save page shows a stable list.
// An ambiguity is not resolved by picking the first entry: it returns the ranked list
// with `requires_selection`, and each entry carries why it is there.
using Json = nlohmann::json;

inline constexpr const char* kSelectionSchema = "sigflow.ir/candidate-selection/1";

struct SelectionQuery {
    std::string kind;
    std::string id;
    std::string name;
    std::string definition;
    std::string instance;
    std::string specialization;
    std::string revision;
    std::string config;
    // Objects the event chain touched; a candidate referenced by one ranks first.
    Json event_objects = Json::array();
};

// The ranked answer: {state, chosen, selection:[{id, rank, score, reasons}],
// requires_selection}.
Json ResolveWithSelection(const Json& objects, const SelectionQuery& query);

// The rank key of one candidate, exposed so a caller can explain the order.
Json RankCandidate(const Json& object, const SelectionQuery& query);

}  // namespace sigflow::graph_edit
