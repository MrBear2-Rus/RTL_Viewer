#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U8.2: an independent reference.
//
// The trap this module exists to avoid is circular verification: read the candidate's text
// back, synthesise it, and declare success because the result equals itself.  Anything
// passes that test.
//
// So the reference is built from **(original design, intent)** only, by applying the
// operation family's **postcondition** - a predicate that says what must become true,
// independent of how the candidate happens to be written.  `BuildExpectedDesign` does not
// take the candidate as an input, and that is a structural guarantee, not a promise.
//
// Independence is never perfect: the reference and the candidate usually share a
// front-end, an elaborator or a solver.  Those shared components are **declared**, with the
// risk they carry, instead of being left implicit.
using Json = nlohmann::json;

inline constexpr const char* kReferenceSchema = "sigflow.ir/verify-reference/1";

// The postcondition of one operation family, as text plus the predicate it will be checked
// against.
// Refusals: `reference.unknown_family`.
Json PostconditionOf(const std::string& intent_kind);

// The expected design, from the original graph and the intent only.
// Refusals: `reference.unknown_family`, `reference.missing_field`.
Json BuildExpectedDesign(const Json& original, const Json& intent);

// Compares a candidate graph against the expected design.
// Refusals: `reference.bad_expected`.
Json CheckAgainstReference(const Json& candidate, const Json& expected, const Json& intent);

// Which components the two paths share, and what that costs in confidence.
// `options` = {"shared": ["yosys","elaborator"], "reference": "...", "candidate": "..."}
// Refusals: `reference.shared_not_declared` (the list may be empty, but it must be given).
Json SharedComponentReport(const Json& options);

}  // namespace sigflow::graph_edit
