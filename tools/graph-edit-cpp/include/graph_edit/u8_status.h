#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U8.1: the verification status contract.
//
// Every proof path in the editor ends in one of seven statuses, and each one carries an
// obligation:
//   * Proved       - an unbounded argument; `unbounded: true` and a method are required;
//   * Refuted      - a counterexample is required. "I could not prove it" is not a refutation;
//   * Unknown      - neither proved nor refuted (inconclusive inductive step, missing lemma);
//   * Timeout      - the budget ran out; carries the budget;
//   * Unsupported  - the check does not apply to this design or model;
//   * Error        - the tool failed; carries the message;
//   * Sampled      - a bounded/sampled exploration found no counterexample. This is **not**
//                    a proof and never claims to be: `bounded: true` and the sample size.
//
// The contract is a function, not a convention: a result that does not satisfy its status
// is refused, so "Sampled with no counterexample" can never be reported as Proved.
using Json = nlohmann::json;

inline constexpr const char* kStatusSchema = "sigflow.ir/verify-status/1";

// The seven statuses, worst-to-best order for folding.
Json VerificationStatuses();

// Checks one result against its status obligations.
// Refusals: `status.unknown`, `status.refuted_without_counterexample`,
// `status.proved_bounded`, `status.missing_reason`, `status.missing_budget`.
Json CheckStatusContract(const Json& result);

// Folds several results into one: the worst status wins, and the answer says which result
// decided it. A fold can never produce Proved from a Sampled or Unknown member.
Json FoldStatuses(const Json& results);

}  // namespace sigflow::graph_edit
