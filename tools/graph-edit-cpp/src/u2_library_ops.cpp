#include "graph_edit/u2_library_ops.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_template.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kTemplateSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

const char* kEntries = kTemplateEntriesKey;

Json Lookup(const Json& library, const std::string& name) {
    if (!library.contains(kEntries) || !library[kEntries].is_array()) return Json::array();
    Json matches = Json::array();
    for (const auto& entry : library[kEntries]) {
        if (!entry.is_object()) continue;
        if (entry.value("name", "") == name) matches.push_back(entry);
    }
    return matches;
}

int NewestVersion(const Json& matches) {
    int newest = 0;
    for (const auto& entry : matches) {
        newest = std::max(newest, entry.value("version", 0));
    }
    return newest;
}

}  // namespace

Json LibraryScopes() {
    return Json::array({"builtin-custom", "project", "user"});
}

bool IsLibraryScope(const std::string& scope) {
    return scope == "builtin-custom" || scope == "project" || scope == "user";
}

Json EmptyLibrary(const std::string& scope, const std::string& name) {
    if (!IsLibraryScope(scope)) {
        return Refusal("library.unknown_scope",
                       "'" + scope + "' is not a declared scope (builtin-custom, project, "
                                     "user)");
    }
    return {{"schema", kTemplateSchema},
            {"name", name},
            {"scope", scope},
            {kEntries, Json::array()},
            {"locked", true}};
}

Json Publish(const Json& library, const Json& entry, const std::string& scope) {
    if (!library.is_object() || !library.contains(kEntries) ||
        !library[kEntries].is_array()) {
        return Refusal("library.invalid_schema", "the library has no entries array");
    }
    if (!entry.is_object()) {
        return Refusal("library.invalid_entry", "the entry is not an object");
    }
    if (!IsLibraryScope(scope)) {
        return Refusal("library.unknown_scope",
                       "'" + scope + "' is not a declared scope");
    }
    const std::string name = entry.value("name", "");
    const int version = entry.value("version", 0);
    if (name.empty() || version <= 0) {
        return Refusal("library.invalid_entry", "an entry needs a name and a version");
    }
    const std::string digest = entry.value("digest", "");
    if (digest.empty()) {
        return Refusal("library.invalid_entry", "an entry needs its digest");
    }
    const Json matches = Lookup(library, name);
    for (const auto& existing : matches) {
        if (existing.value("version", 0) != version) continue;
        // The same (name, version) must be the same entry: republishing different
        // content under an existing version would silently rewrite history.
        if (existing.value("digest", "") != digest) {
            return Refusal("library.version_conflict",
                           "version " + std::to_string(version) + " of '" + name +
                               "' already exists with different content; publish a new "
                               "version instead");
        }
        return {{"schema", kTemplateSchema},
                {"ok", true},
                {"published", false},
                {"reason", "the identical entry is already stored"},
                {"library", library},
                {"entry", existing}};
    }
    Json next = library;
    Json stored = entry;
    stored["scope"] = scope;
    // The scope is part of the stored document, so the digest covers it too: a library
    // whose digests ignore the scope would accept the same entry in two scopes and then
    // fail its own verification.
    stored["digest"] = EntryDigest(stored);
    next[kEntries].push_back(stored);
    next["locked"] = true;
    return {{"schema", kTemplateSchema},
            {"ok", true},
            {"published", true},
            {"scope", scope},
            {"library", next},
            {"entry", stored},
            {"counts", {{"entries", next[kEntries].size()},
                        {"versions_of_name", Lookup(next, name).size()}}}};
}

Json Resolve(const Json& library, const std::string& name, int version) {
    const Json matches = Lookup(library, name);
    if (matches.empty()) {
        return Refusal("library.unknown_entry", "no entry named '" + name + "'");
    }
    if (version > 0) {
        for (const auto& entry : matches) {
            if (entry.value("version", 0) == version) {
                return {{"schema", kTemplateSchema},
                        {"ok", true},
                        {"entry", entry},
                        {"requested", version}};
            }
        }
        return Refusal("library.unknown_version",
                       "'" + name + "' has no version " + std::to_string(version));
    }
    const int newest = NewestVersion(matches);
    for (const auto& entry : matches) {
        if (entry.value("version", 0) != newest) continue;
        return {{"schema", kTemplateSchema},
                {"ok", true},
                {"entry", entry},
                {"requested", 0},
                {"resolved", newest},
                {"available", static_cast<int>(matches.size())}};
    }
    return Refusal("library.unknown_entry", "no entry named '" + name + "'");
}

Json UpgradeInstances(const Json& instances, const Json& library,
                      const std::string& name, const std::string& instance) {
    if (!instances.is_array()) {
        return Refusal("library.invalid_instances", "the instances must be an array");
    }
    const Json resolved = Resolve(library, name);
    if (!resolved.value("ok", false)) return resolved;
    const Json target = resolved["entry"];
    const int target_version = target.value("version", 0);
    const std::string target_digest = target.value("digest", "");
    Json updated = instances;
    Json changed = Json::array();
    Json already = Json::array();
    for (auto& item : updated) {
        if (!item.is_object()) continue;
        const Json lock = item.value("library", Json::object());
        if (!lock.is_object()) continue;
        if (lock.value("name", "") != name) continue;
        const std::string id = item.value("id", "");
        if (!instance.empty() && id != instance) continue;
        if (lock.value("version", 0) == target_version &&
            lock.value("digest", "") == target_digest) {
            already.push_back(id);
            continue;
        }
        Json next_lock = lock;
        next_lock["version"] = target_version;
        next_lock["digest"] = target_digest;
        next_lock["upgraded_from"] = lock.value("version", 0);
        item["library"] = next_lock;
        changed.push_back({{"instance", id},
                           {"from", lock.value("version", 0)},
                           {"to", target_version}});
    }
    if (changed.empty()) {
        return {{"schema", kTemplateSchema},
                {"ok", false},
                {"refusal", {{"code", "library.already_current"},
                             {"message", "no instance of '" + name + "' needed an upgrade"},
                             {"already_current", already}}}};
    }
    return {{"schema", kTemplateSchema},
            {"ok", true},
            {"instances", updated},
            {"changed", changed},
            {"already_current", already},
            {"counts", {{"changed", changed.size()},
                        {"already_current", already.size()}}},
            {"to_version", target_version}};
}

Json CheckLibraryEdit(const std::string& aspect) {
    if (aspect == "symbol") {
        return {{"ok", true},
                {"aspect", aspect},
                {"state", "open"},
                {"note", "a symbol is a view of the entry's ports; editing it does not "
                         "change behaviour"}};
    }
    if (aspect == "ports") {
        return {{"ok", true},
                {"aspect", aspect},
                {"state", "open"},
                {"requires", "a new version"},
                {"note", "changing ports changes the interface, so the entry must be "
                         "published under a new version instead of edited in place"}};
    }
    if (aspect == "behaviour") {
        return {{"ok", false},
                {"aspect", aspect},
                {"state", "refused_by_design"},
                {"refusal", {{"code", "library.behaviour_not_modelled"},
                             {"message", "a fragment records no behaviour model, so its "
                                         "behaviour cannot be edited here - only a "
                                         "reference to the original definition can"}}}};
    }
    return {{"ok", false},
            {"aspect", aspect},
            {"state", "unknown"},
            {"refusal", {{"code", "library.unknown_aspect"},
                         {"message", "'" + aspect + "' is not a known aspect"}}}};
}

}  // namespace sigflow::graph_edit
