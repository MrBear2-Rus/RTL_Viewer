#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U2.7: the component contract, in the two places where it can be violated.
//
// 1. **Provenance honesty.** A record is either `source` (it came from a file, and then
//    it must carry the file and span) or `extracted` (it was produced by extraction or
//    copying, and then it must **not** claim a source span).  An extracted record that
//    carries a file/span is masquerading as a source mapping, and it is refused.
// 2. **Identity on copy.** A copied instance mints a new id and records `copied_from`;
//    it never keeps the original's id and never inherits the original's source mapping.
using Json = nlohmann::json;

inline constexpr const char* kContractSchema = "sigflow.ir/component-contract/1";

// The provenance trap: extracted claiming a source location, or source without one.
Json CheckProvenance(const Json& record);

// A copy of `instance` with a new id, a `copied_from` link and extracted provenance.
// Refusals: `contract.bad_instance`, `contract.bad_provenance`.
Json CloneInstance(const Json& instance, const std::string& new_id);

// The contract fields an instance must carry: library lock, port bindings, capability
// flags and a provenance record that passes `CheckProvenance`.
Json CheckInstanceContract(const Json& instance);

}  // namespace sigflow::graph_edit
