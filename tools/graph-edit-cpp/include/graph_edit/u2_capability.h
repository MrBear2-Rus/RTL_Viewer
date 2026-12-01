#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U3.5 (and the capability rule behind it): which transformations the editable slice
// actually offers, and what a transformation that is *not* offered would need first.
//
// A capability here is a promise.  `open` means the product applies it to the editable
// graph and can show the evidence; `analysis_only` means it runs as a read-only report
// and deliberately does not touch the graph; `not_implemented` means it is closed **and
// names the proof that would be needed to open it**.  Nothing is "partially available":
// a request for a closed transformation is refused with the reason, not attempted.
using Json = nlohmann::json;

inline constexpr const char* kCapabilitySchema = "sigflow.ir/capabilities/1";

// The table, with each entry's state, required proof and evidence.
Json TransformationCapabilities();

// {"ok":true,...} for an open transformation; otherwise a refusal
// (`capability.not_implemented` with `required_proof`, `capability.analysis_only`,
// `capability.unknown`).
Json CheckTransformationAllowed(const std::string& transformation);

}  // namespace sigflow::graph_edit
