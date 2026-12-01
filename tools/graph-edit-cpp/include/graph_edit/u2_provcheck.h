#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U4.6: the provenance acceptance set.
//
// Two things make this a *test* rather than a demo:
//   * every scenario has a **known truth** - what the pass is expected to do to a
//     design built for it - and the observed events are compared against it, so
//     precision and coverage are measured instead of asserted;
//   * a record can be wrong in ways the product must catch: a missing event, an event
//     attached to the wrong pass, a record from another revision, a tampered digest.
//     Each is degraded or refused, and "every event is Unknown" is a failure, never a
//     quiet success.
using Json = nlohmann::json;

inline constexpr const char* kProvCheckSchema = "sigflow.ir/provenance-check/1";

// The known truth of one pass on one design: the events it must produce.
Json ScenarioTruth(const std::string& scenario);

// The scenarios this set knows.
Json ScenarioNames();

// Compares observed events against a truth.  Returns matched/missing/extra plus
// coverage, precision and an `unknown_share`; `verdict` is "proved", "degraded" or
// "failed".
Json CompareToKnownTruth(const Json& events, const Json& truth,
                         double min_coverage = 1.0, double min_precision = 1.0);

// Structural tamper checks: a bad digest, an event placed on the wrong pass, or a
// record from another revision.  Returns {"ok", "problems":[...], "degraded":[...]}.
Json CheckEventIntegrity(const Json& events, const std::string& revision = "");

}  // namespace sigflow::graph_edit
