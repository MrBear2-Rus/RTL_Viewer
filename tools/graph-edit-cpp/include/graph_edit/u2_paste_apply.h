#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U5.10: applying a paste plan to a graph.
//
// The plan (`PlanPaste`) decides identities, the one shared internal net and which
// boundary nets are reused.  Applying it produces the new graph, and the two rules that
// make a paste trustworthy are enforced here:
//   * a copy is a **new object**: new id, new name, and the original is untouched;
//   * a boundary net is **not** reconnected because it happens to share a name - the
//     copy's boundary pins are left unconnected and reported, so the user decides.
// The whole paste is one undo step.
using Json = nlohmann::json;

inline constexpr const char* kPasteApplySchema = "sigflow.ir/paste-apply/1";

// Applies `plan` (as produced by PlanPaste) to `graph`.
// Refusals: `paste.plan_invalid`, `paste.duplicate_identity`, `paste.unknown_definition`.
Json ApplyPaste(const Json& graph, const Json& plan);

}  // namespace sigflow::graph_edit
