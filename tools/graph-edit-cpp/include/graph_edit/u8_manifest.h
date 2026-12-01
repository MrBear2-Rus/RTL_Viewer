#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U8.6: the proof manifest.
//
// A proof is a statement about a particular (candidate, reference, baseline, config,
// semantic domain, solver, method, assumptions, budget) tuple.  Change any one of them and
// the statement is about something else - so the manifest binds all of them by digest, and
// validation recomputes those digests instead of trusting that "it was verified once".
//
// Invalidation is all-or-nothing on purpose: a manifest cannot be partially reused, because
// "the solver version changed but the method is the same" is exactly the kind of reasoning
// that produces a false Proved.
using Json = nlohmann::json;

inline constexpr const char* kManifestSchema = "sigflow.ir/proof-manifest/1";

// Builds a manifest.  Every binding is required; the result must satisfy the U8.1 status
// contract (a Refuted needs its counterexample, a Proved needs `unbounded` and a method).
// Refusals: `manifest.missing_field`, `manifest.bad_result`.
Json CreateProofManifest(const Json& request);

// Recomputes every digest from `current` (same shape as the manifest's bindings) and says
// whether the manifest still describes it.  Any difference invalidates the whole manifest.
// Refusals: `manifest.tampered` (the stored digest does not match its own content).
Json CheckManifestValid(const Json& manifest, const Json& current);

// The digest a manifest computes over its own bindings, exposed so a caller can store it
// and compare later without holding the whole document.
std::string ManifestDigest(const Json& manifest);

}  // namespace sigflow::graph_edit
