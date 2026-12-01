#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U6.4: rebasing a draft onto a new base.
//
// A partial commit moves the baseline; the operations that were not committed have to run
// again on the new base.  The dangerous part is deciding whether an object the operation
// names still *is* the same object after the rebuild.  This module relocates an id only
// with evidence, in this order:
//   1. the id still exists in the new base            -> evidence "id";
//   2. an object with the same **name** and the same **content digest** exists
//      (re-synthesis keeps names, forgets ids)        -> evidence "name+content";
//   otherwise it is a conflict.  A name that matches while the content changed is
//   "the object changed", not "the object moved", and it is a conflict too.
//
// History, layout and UI state travel through the rebase untouched: an operation keeps its
// id and order, and a layout entry moves with its object when the object was relocated.
using Json = nlohmann::json;

inline constexpr const char* kRebaseSchema = "sigflow.ir/draft-rebase/1";

// Replays `ops` (draft operation records: {"op_id", "intent", ...}) from `old_base` onto
// `new_base`.  `layout` is optional and is remapped the same way.
Json PlanRebase(const Json& old_base, const Json& new_base, const Json& ops,
                const Json& layout = Json::object());

}  // namespace sigflow::graph_edit
