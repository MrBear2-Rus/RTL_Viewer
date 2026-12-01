#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U5.12: a library that can actually be edited, and instances that can be upgraded.
//
// Three promises live here:
//   * **version lock**: an entry is stored under (name, version); publishing a new
//     version of the same name keeps the old one, and re-using a version with different
//     content is refused instead of silently overwriting;
//   * **scope**: a custom entry belongs to a scope (builtin-custom, project, user) and
//     carries that scope, so the same name in two scopes is not a collision;
//   * **upgrade**: an instance pins (name, version, digest); upgrading rewrites the pin
//     to the newest compatible version and records what it came from, one instance or
//     all of them.
using Json = nlohmann::json;

// The library document is the template module's own schema: one shape, one validator.
inline constexpr const char* kLibrarySchema = "sigflow.ir/component-template/1";

Json LibraryScopes();
bool IsLibraryScope(const std::string& scope);

// An empty library document for a scope.
Json EmptyLibrary(const std::string& scope, const std::string& name = "library");

// Publishes `entry` into `library`.  A new version of a known name appends; the same
// version with different content is `library.version_conflict`.
Json Publish(const Json& library, const Json& entry, const std::string& scope);

// Resolves an entry by name (newest version) or by an exact version.
Json Resolve(const Json& library, const std::string& name, int version = 0);

// Rewrites library pins of instances that use `name`: `instance` empty upgrades all.
// Refusals: `library.unknown_entry`, `library.no_instances`, `library.already_current`.
Json UpgradeInstances(const Json& instances, const Json& library,
                      const std::string& name, const std::string& instance = "");

// What may be edited on a stored entry, and what may not.
Json CheckLibraryEdit(const std::string& aspect);

}  // namespace sigflow::graph_edit
