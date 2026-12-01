#include "graph_edit/u2_import.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_library.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

const Json* FindDefinition(const Json& library, const std::string& name) {
    if (!library.contains("definitions") || !library["definitions"].is_array()) {
        return nullptr;
    }
    for (const auto& item : library["definitions"]) {
        if (!item.is_object()) continue;
        if (item.value("name", "") == name) return &item;
    }
    return nullptr;
}

// The library document declares dependencies as `depends_on: ["name", ...]`; the
// component model normalises them to objects later, so the importer must read and
// write the authored form.
std::vector<std::string> Dependencies(const Json& definition) {
    std::vector<std::string> out;
    for (const char* key : {"depends_on", "dependencies"}) {
        if (!definition.contains(key)) continue;
        const Json& list = definition[key];
        if (!list.is_array()) continue;
        for (const auto& item : list) {
            if (item.is_object()) {
                const std::string name = item.value("component_id", "");
                if (!name.empty()) out.push_back(name);
                continue;
            }
            const std::string name = Text(item);
            if (!name.empty()) out.push_back(name);
        }
        if (!out.empty()) break;
    }
    return out;
}

Json ContentOf(const Json& library, const std::string& name) {
    Json content = Json::object();
    const Json* definition = FindDefinition(library, name);
    content["definition"] = definition == nullptr ? Json(nullptr) : *definition;
    if (library.contains("behaviour") && library["behaviour"].is_object() &&
        library["behaviour"].contains(name)) {
        content["behaviour"] = library["behaviour"][name];
    } else {
        content["behaviour"] = nullptr;
    }
    Json fragments = Json::array();
    if (library.contains("fragments") && library["fragments"].is_array()) {
        for (const auto& fragment : library["fragments"]) {
            if (!fragment.is_object()) continue;
            if (fragment.value("definition_name", "") == name) fragments.push_back(fragment);
        }
    }
    content["fragments"] = fragments;
    return content;
}

std::string NextFreeName(const std::string& base, const std::set<std::string>& taken) {
    if (!taken.count(base)) return base;
    for (int suffix = 2; suffix < 10000; ++suffix) {
        const std::string candidate = base + "_" + std::to_string(suffix);
        if (!taken.count(candidate)) return candidate;
    }
    return base + "_x";
}

}  // namespace

std::string LibraryContentDigest(const Json& library, const std::string& name) {
    return sigflow::sync::Sha256Hex(ContentOf(library, name).dump());
}

ImportPlan PlanImport(const Json& source, const Json& target,
                      const std::vector<std::string>& names,
                      const std::string& prefix) {
    ImportPlan plan;
    if (!source.is_object() || !source.contains("definitions")) {
        plan.refusal_code = "import.invalid_source";
        plan.refusal_message = "the source library has no definitions";
        return plan;
    }
    if (!target.is_object()) {
        plan.refusal_code = "import.invalid_target";
        plan.refusal_message = "the target library is not an object";
        return plan;
    }
    if (names.empty()) {
        plan.refusal_code = "import.empty_selection";
        plan.refusal_message = "nothing was requested";
        return plan;
    }
    // Resolve the requested entries.
    std::vector<std::string> wanted;
    for (const auto& name : names) {
        if (FindDefinition(source, name) == nullptr) {
            plan.refusal_code = "import.unknown_name";
            plan.refusal_message = "the source library has no definition named " + name;
            return plan;
        }
        if (std::find(wanted.begin(), wanted.end(), name) == wanted.end()) {
            wanted.push_back(name);
        }
    }
    // Dependency closure, depth first, dependencies before dependents.
    std::vector<std::string> order;
    std::set<std::string> visiting;
    std::set<std::string> done;
    std::function<bool(const std::string&)> visit = [&](const std::string& name) {
        if (done.count(name)) return true;
        if (visiting.count(name)) {
            plan.refusal_code = "import.dependency_cycle";
            plan.refusal_message = "the dependency graph cycles at " + name;
            return false;
        }
        const Json* definition = FindDefinition(source, name);
        if (definition == nullptr) {
            plan.refusal_code = "import.unknown_dependency";
            plan.refusal_message = "the dependency " + name + " is missing from the source";
            return false;
        }
        visiting.insert(name);
        for (const auto& dependency : Dependencies(*definition)) {
            if (!visit(dependency)) return false;
        }
        visiting.erase(name);
        done.insert(name);
        order.push_back(name);
        return true;
    };
    for (const auto& name : wanted) {
        if (!visit(name)) return plan;
    }

    // Decide each entry against the target.
    Json target_definitions = target.value("definitions", Json::array());
    std::set<std::string> taken;
    for (const auto& item : target_definitions) {
        if (item.is_object()) taken.insert(item.value("name", ""));
    }
    std::map<std::string, std::string> final_name;
    Json entries = Json::array();
    for (const auto& name : order) {
        const Json* definition = FindDefinition(source, name);
        const std::string digest_source = LibraryContentDigest(source, name);
        const std::string digest_target = LibraryContentDigest(target, name);
        std::string action = "added";
        std::string final = name;
        if (taken.count(name) && digest_source == digest_target) {
            action = "reused";
            final = name;
        } else if (taken.count(name) || final_name.count(name)) {
            action = "renamed";
            final = NextFreeName(prefix + name, taken);
        }
        if (action != "reused") taken.insert(final);
        final_name[name] = final;
        entries.push_back({{"name", name}, {"to", final}, {"action", action},
                           {"digest", digest_source}});
    }

    // Assemble the merged library: copy the imported definitions (renaming them and
    // their references), their behaviour blocks and their fragments.
    Json definitions = target_definitions;
    Json behaviour = target.value("behaviour", Json::object());
    Json fragments = target.value("fragments", Json::array());
    for (const auto& entry : entries) {
        const std::string from = entry.value("name", "");
        const std::string to = entry.value("to", "");
        if (entry.value("action", "") == "reused") continue;
        const Json* definition = FindDefinition(source, from);
        if (definition == nullptr) continue;
        Json copy = *definition;
        copy["name"] = to;
        Json dependencies = Json::array();
        for (const auto& dependency : Dependencies(*definition)) {
            const auto mapped = final_name.find(dependency);
            dependencies.push_back(mapped == final_name.end() ? dependency
                                                             : mapped->second);
        }
        copy["depends_on"] = dependencies;
        copy.erase("dependencies");
        definitions.push_back(copy);
        if (source.contains("behaviour") && source["behaviour"].is_object() &&
            source["behaviour"].contains(from)) {
            behaviour[to] = source["behaviour"][from];
        }
        if (source.contains("fragments") && source["fragments"].is_array()) {
            for (const auto& fragment : source["fragments"]) {
                if (!fragment.is_object()) continue;
                if (fragment.value("definition_name", "") != from) continue;
                Json copy_fragment = fragment;
                copy_fragment["definition_name"] = to;
                // A fragment id is a library-wide identity: rename it when the target
                // already owns it, and drop the definition id that pointed at the
                // original definition (the parser recomputes it from the new name).
                std::string fragment_id = copy_fragment.value("id", "");
                if (!fragment_id.empty()) {
                    std::set<std::string> fragment_ids;
                    for (const auto& existing : fragments) {
                        if (existing.is_object()) {
                            fragment_ids.insert(existing.value("id", ""));
                        }
                    }
                    if (fragment_ids.count(fragment_id)) {
                        fragment_id = NextFreeName(fragment_id, fragment_ids);
                    }
                    copy_fragment["id"] = fragment_id;
                }
                copy_fragment.erase("definition_id");
                fragments.push_back(copy_fragment);
            }
        }
    }
    Json merged = target;
    merged["definitions"] = definitions;
    merged["behaviour"] = behaviour;
    merged["fragments"] = fragments;
    // The merged library must parse and validate before anything is written.
    sigflow::graph_edit::u2::ComponentLibrary library;
    std::string error;
    if (!sigflow::graph_edit::u2::ParseComponentLibrary(merged, &library, &error)) {
        plan.refusal_code = "import.result_invalid";
        plan.refusal_message = "the merged library does not validate: " + error;
        return plan;
    }
    plan.ok = true;
    plan.document = merged;
    plan.entries = entries;
    return plan;
}

}  // namespace sigflow::graph_edit
