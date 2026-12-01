#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Source text patches for the C++ candidate path (the core of sg_candidate.plan_op).
//
// Deliberately narrow: a patch replaces or inserts **one pin expression** in an
// instance statement, keeping every other byte. The expression itself comes from
// the graph through `VisibleNetExpression`, which refuses when the bits have no
// single visible net name - a hierarchical reference (`u.y`) is not elaborated by the
// frozen configuration, so writing one would be wrong RTL rather than a fix.
using Json = nlohmann::json;

struct TextPatch {
    std::string file;
    size_t start = 0;
    size_t end = 0;
    std::string old_text;
    std::string new_text;
    std::string note;
};

// The expression that names `pin` of `owner` (instance or port name) inside the
// graph, or a refusal: {"ok":false,"refusal":{"code","message"}}.
Json VisibleNetExpression(const Json& graph, const std::string& owner,
                          const std::string& pin);

// Rewrites `.pin(<expr>)` of `instance` in `module`, or inserts the binding when it
// is absent. Returns {"ok":true,"patches":[...]} or {"ok":false,"refusal":{...}}.
Json PlanPinExpression(const std::string& text, const std::string& module,
                       const std::string& instance, const std::string& pin,
                       const std::string& expression);

// Applies non-overlapping patches to the text (highest offset first).
std::string ApplyPatches(const std::string& text, const std::vector<TextPatch>& patches);

}  // namespace sigflow::graph_edit
