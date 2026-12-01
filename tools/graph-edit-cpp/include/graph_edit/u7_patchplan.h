#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U7.1: the patch plan.
//
// Every write-back starts by freezing what it was planned against: the intent, the project
// configuration and the baseline (graph + source buffers).  The plan then states, in
// advance, which objects it is allowed to change (the change domain), which it promises to
// leave alone (the preserve domain), which files it may touch (the whitelist), and which
// instances and configuration it affects.
//
// A plan that is used after any of those digests moved is **expired**: submitting it would
// write a patch computed against a design that no longer exists.  Expiry is not a warning;
// it is a refusal that says which input changed.
using Json = nlohmann::json;

inline constexpr const char* kPatchPlanSchema = "sigflow.ir/patch-plan/1";

// Builds a plan.  `baseline` is {"graph": {...}, "files": {path: text}}.
// Refusals: `plan.bad_intent`, `plan.bad_baseline`, `plan.empty_domain`.
Json CreatePatchPlan(const Json& intent, const Json& config, const Json& baseline);

// Adds a candidate.  The candidate must name its files (all inside the whitelist), carry a
// content digest, and stay inside the change domain.
// Refusals: `plan.file_not_allowed`, `plan.domain_violation`,
// `plan.missing_digest`, `plan.expired`.
Json AddPatchCandidate(const Json& plan, const Json& candidate);

// Whether the plan still describes the current inputs.  Says which one moved.
Json CheckPatchPlanFresh(const Json& plan, const Json& config, const Json& baseline);

// The plan's own consistency: non-empty change domain, disjoint preserve domain, whitelist
// present, impact recorded.
Json ValidatePatchPlan(const Json& plan);

}  // namespace sigflow::graph_edit
