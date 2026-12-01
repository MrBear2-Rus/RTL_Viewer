#pragma once

// Performance U9.3 — incremental synthesis, provenance and verification reuse.
//
// `u9_deps` already answers "may this stage be reused" for the five coarse stages
// (parse / elaborate / synth / proof / layout).  This module answers the two questions
// that decision leaves open, plus the gate that makes either of them admissible:
//
//   1. **inside synthesis**, which passes may be skipped and which modules of a pass may
//      be reused.  The model is honest about what Yosys can actually do: a pass is either
//      design-global (`hierarchy`, `flatten`, `techmap`, `abc`, `opt_clean`, `share` - a
//      change anywhere reaches the result) or module-local (`proc`, `opt_expr`,
//      `memory_collect`, the `fsm_*` family - a change in one module leaves the others
//      provably untouched).  A global pass defeats reuse for itself and for every pass
//      after it, and so does any change to the *set* of modules, because module identity
//      is what the reuse argument is built on.  When locality cannot be proved the module
//      says so and the caller takes the full path;
//
//   2. **what the provenance capture costs and whether it is complete**.  The alternative
//      to per-pass events is an `inventory` scan before and after every pass, which is
//      correct but multiplies a full design walk by the pass count.  The budget check is
//      an upper bound (one event per object per pass), never a prediction, and an overflow
//      is reported as `truncated`: a relation whose event was dropped becomes Unknown.
//      It is never upgraded to precise because the capture was cheap.
//
//   3. `CompareAgainstFull` is the gate the plan asks for: an incremental result may only
//      be published while it agrees with a full build on ports, bit-level connectivity,
//      hierarchy, capability, diagnostics and the candidate/proof binding.  Cosmetic
//      differences (automatic names, layout) are ignored explicitly rather than tolerated
//      silently.

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::perf {

using Json = nlohmann::json;

inline constexpr const char* kIncrementalSchema = "sigflow.ir/perf-incremental/1";

// The synthesis passes with their reuse scope, in pipeline order.
Json SynthesisPassTable();

// The switches the plan requires to be individually controllable, and the conditions that
// force the verified full path.
Json IncrementalSwitches();

// Request:
//   {"modules": [...], "changed_modules": [...], "passes": [...],
//    "previous_modules": [...] (optional)}
// A change to the module *set* (an instance of a module that did not exist, a deleted
// module) is a hierarchy change: it defeats locality for every pass.
// Refusals: `incremental.bad_request`.
Json PlanPassReuse(const Json& request);

// Request: {"objects": n, "passes": n, "budget": n, "inventory_object_budget": n}
// Returns {mode: "events"|"inventory"|"events_truncated", expected_events_upper_bound,
//          completeness, reason}.
// Refusals: `incremental.bad_request`.
Json PlanEventCapture(const Json& request);

// Accounts what a capture actually produced.  State is created by PlanEventCapture.
// `delta` carries {"emitted": n, "dropped": n} for one pass or for the whole build.
// An overflow sets completeness to `truncated` and `unknown_relations` to true; a build
// whose events were dropped can never report precise provenance afterwards.
Json AccountEventCapture(Json state, const Json& delta);

// The差分 gate.  Both sides are summaries with the same six dimensions:
//   ports, connections (order-insensitive), hierarchy, capability, diagnostics,
//   candidate, proof
// Returns per-dimension `same`/`different`/`missing`, a list of concrete differences, and
// `agrees` - which is true only when every dimension is present and identical.
// Refusals: `incremental.bad_request`.
Json CompareAgainstFull(const Json& incremental, const Json& full);

// Whether the plan may be used at all: the master switch, the proof result, and the
// degradation report the UI shows.
Json IncrementalStatus(const Json& plan, const Json& switches);

}  // namespace sigflow::graph_edit::perf
