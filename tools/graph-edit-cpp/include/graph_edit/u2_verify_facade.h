#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// The verification façade for the C++ path: one request in, one verdict out, with
// every check named and the ones that were *not* run listed as skipped.
//
// The product's rule is that a verdict may only claim what was actually proved, so
// this façade never says "verified" for a check nobody asked for.  A request with
// nothing to check is refused rather than passed.
using Json = nlohmann::json;

inline constexpr const char* kVerificationSchema = "sigflow.ir/verification/1";

struct VerifyRequest {
    // Structure: the edited IR and the re-elaborated candidate.
    Json base_graph;
    Json candidate_graph;
    // Preserve domain: which definition, and which object was edited.
    std::string preserve_definition;
    std::string edited_owner;
    bool preserve_requested = false;
    // Intent postcondition: a connect declaration.
    Json intent;                       // {"owner","pin","src_owner","src_pin"} or {}
    // Equivalence: the project and the candidate sources.
    std::string equivalence_config;
    std::vector<Json> candidate_sources;   // [{"name","text"}]
};

Json VerifyCandidate(const VerifyRequest& request);

}  // namespace sigflow::graph_edit
