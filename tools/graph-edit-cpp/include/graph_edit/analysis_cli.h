#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// The analysis command layer: one JSON step in, one JSON result out, no session.
//
// This is what lets the C++ binary answer the questions the Python CLI used to
// answer - memory records, clock crossings, cross-module drivers, fragment
// boundaries, paste plans, emission, import plans, incremental classification,
// provenance resolution, source scanning and expression parsing - without a
// Python process.  `graph`/`text` inputs may be inline JSON/strings or paths, and a
// refusal is a normal result with `ok:false` and a `refusal` block, never an
// exception.
using Json = nlohmann::json;

// Handles the step when its `cmd` belongs to the analysis family.  Returns true
// when handled (and fills `out`), false when the command belongs elsewhere.
bool RunAnalysisStep(const Json& step, Json* out);

// True when `cmd` is an analysis command.
bool IsAnalysisCommand(const std::string& cmd);

// The commands this layer answers, sorted - used by `support` and by the docs.
Json AnalysisCommands();

}  // namespace sigflow::graph_edit
