#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// The additive-edit proof (ported from sg_delta.py): the product may only commit an
// edit it can prove, and for "append a module and optionally instantiate it" the
// proof is a *delta*, not generation equivalence.
//
// Four checks, and each proves what is true at its own level:
//   1. every definition the frozen design already had re-projects byte-identically
//      (telemetry excluded, because a pass observation is not design content);
//   2. the new module is declared in the candidate text;
//   3. the candidate text declares it exactly once and nothing else new appeared;
//   4. when it is instantiated, the candidate graph really contains the instance.
//
// Check 2 exists because `hierarchy -check -top {top}` prunes a module nothing
// instantiates, so demanding a graph node for a plain addition would be false.
using Json = nlohmann::json;

inline constexpr const char* kAdditiveProofSchema = "sigflow.ir/additive-edit-proof/1";

// Module names declared in Verilog text, in order, duplicates preserved (so a
// duplicate declaration can be *reported* rather than silently deduplicated).
// Comments and string literals are masked first: a `module` word in a comment is not
// a declaration.
Json ModuleDeclarations(const std::string& text);

// A definition's canonical payload with synthesis telemetry removed.
Json DefinitionPayload(const Json& definition);

// The proof.  `candidate_text` is the RTL after the addition; `instantiated` says
// whether the intent also instantiates the new module.
Json VerifyAdditiveProof(const Json& base_graph, const Json& candidate_graph,
                         const std::string& candidate_text,
                         const std::string& module, bool instantiated);

}  // namespace sigflow::graph_edit
