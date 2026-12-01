#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U7.7: the re-parse check.
//
// After a candidate is written back it is parsed, elaborated and synthesised again.  The
// question is whether the result still **means** what the intent asked for - not whether it
// looks the same.  Optimisation renames cells, splits them and folds constants; none of
// that is a failure, and treating "the node looks different" as failure would make every
// optimisation a regression.
//
// So the check compares a **semantic projection** of the rebuilt graph against the intent:
// which operator drives the target signal, whether an instance is gone, which net feeds a
// pin.  Form metrics (cell count, names) are reported separately and never gate the answer.
// Provenance is checked the same way: every object must still say where it came from.
using Json = nlohmann::json;

inline constexpr const char* kReparseSchema = "sigflow.ir/reparse-check/1";

// The projection for one intent, so a caller can diff it across rebuilds.
Json SemanticProjection(const Json& graph, const Json& intent);

// The comparison.  `ok` requires both `semantics_ok` and `provenance_ok`; `form` is
// informational.
// Refusals: `reparse.unknown_intent`.
Json CheckReparse(const Json& before, const Json& after, const Json& intent,
                  bool require_provenance = true);

}  // namespace sigflow::graph_edit
