#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U7.5: protecting what the current configuration does not compile.
//
// A file contains more than the branch this configuration selects: the other `ifdef`
// branches, `translate_off` blocks, attributes and vendor blobs.  A write-back that edits
// or drops them is wrong even though the current build would still pass - it silently
// deletes the user's other configurations.
//
// Three answers are possible, and the third is what this module refuses to skip:
//   * the change is safe: every protected region survives byte-identically;
//   * a **smaller candidate** exists: the change can be narrowed to the selected branch;
//   * an **explicit choice** is required: the change genuinely affects a protected region,
//     and the user has to say which configuration it is for.
using Json = nlohmann::json;

inline constexpr const char* kMultiConfigSchema = "sigflow.ir/multi-config/1";

// The regions the current configuration does not compile, with their byte spans and the
// exact text, so a later check can compare rather than trust.
// Refusals: none - an unbalanced file still returns what it found, plus a diagnostic.
Json ExtractProtectedRegions(const std::string& text);

// Whether every protected region of `before` still appears byte-identically in `after`.
Json CheckProtectedPreserved(const std::string& before, const std::string& after);

// The decision.  `request` = {"configs": ["a","b"], "change_span": [start, end],
//                              "reason": "..."}.
// Refusals: `multiconfig.change_in_protected` (with a smaller candidate),
// `multiconfig.protected_lost`, `multiconfig.no_configs`.
Json PlanMultiConfigChange(const std::string& text, const Json& request);

}  // namespace sigflow::graph_edit
