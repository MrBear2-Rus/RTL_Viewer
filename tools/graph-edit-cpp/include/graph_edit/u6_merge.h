#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U6.3: three-way merge at the level of graph objects.
//
// The merge compares a common base with "ours" and "theirs" **by object identity**
// (instance, cell, net, connection), not by byte ranges in the text.  That distinction is
// the whole point: two edits can sit in the same line of source and still be independent
// (they touch different pins), and two edits can be far apart in the text and still
// collide (both change the same use site).
//
// Rules:
//   * changed on one side only            -> auto-merged;
//   * changed identically on both sides   -> auto-merged (nothing to decide);
//   * changed differently on both sides   -> conflict, both sides kept for a choice;
//   * deleted on one side, modified on the other -> conflict (delete/modify);
//   * added on both sides with the same id but different content -> conflict.
// A conflict is never resolved silently, and the merge never "does its best" by dropping
// one side.
using Json = nlohmann::json;

inline constexpr const char* kMergeSchema = "sigflow.ir/three-way-merge/1";

// The merge.  `base`, `ours` and `theirs` are graph documents.
// Refusals: `merge.bad_graph`, `merge.no_common_base`.
Json PlanMerge(const Json& base, const Json& ours, const Json& theirs);

// Applies the auto-merged part and, for each conflict, the side named in `choices`
// ({"<object_id>": "ours" | "theirs"}).  A conflict without a choice keeps both sides
// listed and leaves the object at its base value.
Json ApplyMerge(const Json& plan, const Json& choices = Json::object());

}  // namespace sigflow::graph_edit
