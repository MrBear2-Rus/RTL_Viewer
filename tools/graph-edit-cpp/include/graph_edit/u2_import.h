#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Cross-project library import for the C++ path (ported from sg_import.py).
//
// The plan is a value: it computes the dependency closure, decides each entry
// (added / reused / renamed), rewrites the references to renamed entries, and
// validates the *merged* library before anything is written.  A name that already
// exists with different content is renamed deterministically (`imported_<name>`,
// then `_2`, `_3`, ...), never overwritten.
using Json = nlohmann::json;

struct ImportPlan {
    bool ok = false;
    Json document;            // the merged target library
    Json entries = Json::array();
    std::string refusal_code;
    std::string refusal_message;
};

// Imports `names` from `source` into `target` (both library documents).
ImportPlan PlanImport(const Json& source, const Json& target,
                      const std::vector<std::string>& names,
                      const std::string& prefix = "imported_");

// A stable digest of a library document's definitions/behaviour, so "reused" can be
// decided by content rather than by name.
std::string LibraryContentDigest(const Json& library, const std::string& name);

}  // namespace sigflow::graph_edit
