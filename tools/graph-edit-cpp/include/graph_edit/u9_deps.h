#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U9.5: dependency incrementality.
//
// Reusing work is only sound when the scope can be **proved**: if an input changed and the
// dependency graph does not say which stages it reaches, the honest answer is a full
// rebuild.  Guessing a smaller scope is how an editor shows a graph that no longer matches
// the source.
//
// This module tracks ten dependency kinds and answers two separate questions, which are
// easy to conflate:
//   * **what may be reused** - parse, elaborate, synthesise, prove, layout;
//   * **whether anything was actually saved** - a decision that reuses nothing is
//     bookkeeping, not an optimisation, and it says so.
using Json = nlohmann::json;

inline constexpr const char* kDepsSchema = "sigflow.ir/dependencies/1";

// The dependency kinds the editor tracks.
Json DependencyKinds();

// A dependency record: {"files": {path: digest}, "includes": {...}, "macros": {...},
//   "params": {...}, "definitions": {...}, "instances": {...}, "expressions": {...},
//   "passes": [...], "proof": {...}, "layout": {...}}
// Refusals: `deps.bad_record`.
Json NormaliseDependencies(const Json& record);

// Compares two records and decides what can be reused.
// Refusals: `deps.bad_record`.
Json PlanIncremental(const Json& previous, const Json& current);

}  // namespace sigflow::graph_edit
