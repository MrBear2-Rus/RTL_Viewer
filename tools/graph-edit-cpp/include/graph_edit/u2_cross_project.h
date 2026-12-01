#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U5.12: pasting across projects, with the dependency closure.
//
// Pasting an instance is not enough: the module it instantiates, and everything that
// module instantiates, has to travel with it.  Three things can happen to each
// definition on the way:
//   * **reuse** - the target already has a definition with the same name and the same
//     content, so the reference is remapped to it and nothing is copied;
//   * **copy** - the target has no definition with that name, so it is copied as-is;
//   * **rename** - the target has the name but different content, so the copy gets a new
//     name and every reference to it is remapped.
// A definition that is missing from the source makes the plan **not importable**: the
// paste would produce an instance of nothing.
using Json = nlohmann::json;

inline constexpr const char* kCrossProjectSchema = "sigflow.ir/cross-project-paste/1";

// Plans the paste of `selection` (instance names in `definition`) from `source` into
// `target`.  Both are graph documents.
Json PlanCrossProjectPaste(const Json& source, const std::string& definition,
                           const std::vector<std::string>& selection,
                           const Json& target, const std::string& suffix = "_imported");

// Applies a plan to the target graph: adds the copied definitions and the instances,
// with every `module_ref` already remapped.
Json ApplyCrossProjectPaste(const Json& target, const Json& plan);

}  // namespace sigflow::graph_edit
