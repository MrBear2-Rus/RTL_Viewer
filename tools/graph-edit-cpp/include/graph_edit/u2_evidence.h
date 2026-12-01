#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U4.2: where a transformation record came from, and what it may therefore claim.
//
// The task book is explicit: an event is preferred *at the transformation site*, and
// per-pass snapshot diffs, the final source map and name/structure similarity are
// auxiliary / inferred evidence that **may not be upgraded to a complete event**.
// This module is that rule, as data plus a check, so no caller can quietly promote a
// diff into a statement about what a pass did.
using Json = nlohmann::json;

// Best tier first: site_event > pass_json > final_src > similarity > unknown.
Json EvidenceLadder();

// The tier of a record, derived from what the record says about itself.
std::string TierOf(const Json& record);

// Whether a claim at `to` may be made from evidence at `from`.  Only `site_event`
// backs a complete event; every other tier stays inferred, and `unknown` backs
// nothing.
Json CanUpgrade(const std::string& from, const std::string& to);

// Assembles one transformation record from its evidence.  Returns
// {"ok":true,"complete":bool,"inferred":bool,"tier":...} or
// {"ok":false,"refusal":{"code","message"}} when the evidence cannot back the claim.
Json AssembleRecord(const Json& claim, const Json& evidence);

// The best tier among several evidence records, with all of them kept.
Json MergeEvidence(const Json& records);

}  // namespace sigflow::graph_edit
