#include "graph_edit/u2_cross_project.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kCrossProjectSchema}, {"ok", false},
            {"importable", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

// What a definition *is*, independent of the ids a project happened to assign: port
// names, directions and widths, the instances it holds and the cell types it holds.  Two
// definitions with the same structure can be reused; anything else must be renamed.
std::string StructuralDigest(const Json& graph, const Json& def) {
    Json ports = Json::array();
    for (const auto& id : def.value("ports", Json::array())) {
        if (!id.is_string()) continue;
        for (const auto& port : graph.value("ports", Json::array())) {
            if (!port.is_object()) continue;
            if (port.value("id", "") != id.get<std::string>()) continue;
            ports.push_back({{"name", port.value("name", "")},
                             {"direction", port.value("direction", "")},
                             {"width", port.value("width", 1)}});
        }
    }
    Json instances = Json::array();
    for (const auto& id : def.value("instances", Json::array())) {
        if (!id.is_string()) continue;
        for (const auto& instance : graph.value("instances", Json::array())) {
            if (!instance.is_object()) continue;
            if (instance.value("id", "") != id.get<std::string>()) continue;
            instances.push_back({{"name", instance.value("name", "")},
                                 {"module_ref", instance.value("module_ref", "")}});
        }
    }
    Json cells = Json::array();
    for (const auto& id : def.value("cells", Json::array())) {
        if (!id.is_string()) continue;
        for (const auto& cell : graph.value("cells", Json::array())) {
            if (!cell.is_object()) continue;
            if (cell.value("id", "") != id.get<std::string>()) continue;
            cells.push_back({{"name", cell.value("name", "")},
                             {"cell_type", cell.value("cell_type", "")}});
        }
    }
    const Json view = {{"ports", ports}, {"instances", instances}, {"cells", cells}};
    return sigflow::sync::Sha256Hex(view.dump()).substr(0, 16);
}

std::vector<std::string> ModulesOf(const Json& graph, const Json& def) {
    std::vector<std::string> modules;
    for (const auto& instance : graph.value("instances", Json::array())) {
        if (!instance.is_object()) continue;
        const std::string parent = instance.value("parent", "");
        const std::string def_id = def.value("id", "");
        if (parent != def_id && graph.value("defs", Json::array()).size() > 1) {
            // The instance table is global in this document; only those listed in the
            // definition belong to it.
            bool listed = false;
            for (const auto& id : def.value("instances", Json::array())) {
                if (id.is_string() && id.get<std::string>() == instance.value("id", "")) {
                    listed = true;
                }
            }
            if (!listed) continue;
        }
        const std::string module = instance.value("module_ref", "");
        if (!module.empty()) modules.push_back(module);
    }
    return modules;
}

}  // namespace

Json PlanCrossProjectPaste(const Json& source, const std::string& definition,
                           const std::vector<std::string>& selection,
                           const Json& target, const std::string& suffix) {
    const Json* def = FindDef(source, definition);
    if (def == nullptr) {
        return Refusal("paste.unknown_definition",
                       "no definition named " + definition + " in the source project");
    }
    if (selection.empty()) {
        return Refusal("paste.empty_selection", "nothing is selected to paste");
    }
    const std::string def_id = def->value("id", "");

    // The instances being pasted, by name.
    Json instances = Json::array();
    std::deque<std::string> pending_modules;
    for (const auto& name : selection) {
        bool found = false;
        for (const auto& instance : source.value("instances", Json::array())) {
            if (!instance.is_object()) continue;
            if (instance.value("parent", "") != def_id) continue;
            if (instance.value("name", "") != name && instance.value("id", "") != name)
                continue;
            instances.push_back(instance);
            if (!instance.value("module_ref", "").empty())
                pending_modules.push_back(instance.value("module_ref", ""));
            found = true;
            break;
        }
        if (!found) {
            return Refusal("paste.unknown_instance",
                           "no instance named " + name + " in " + definition);
        }
    }

    // The dependency closure: every module the selection instantiates, transitively.
    std::map<std::string, std::string> action_of;    // source name -> reuse|copy|rename
    std::map<std::string, std::string> name_of;      // source name -> target name
    std::set<std::string> visited;
    Json definitions = Json::array();
    Json missing = Json::array();
    while (!pending_modules.empty()) {
        const std::string module = pending_modules.front();
        pending_modules.pop_front();
        if (!visited.insert(module).second) continue;
        const Json* source_def = FindDef(source, module);
        if (source_def == nullptr) {
            missing.push_back(module);
            continue;
        }
        std::string target_name = module;
        std::string action = "copy";
        if (const Json* target_def = FindDef(target, module)) {
            const std::string source_content = StructuralDigest(source, *source_def);
            const std::string target_content = StructuralDigest(target, *target_def);
            if (source_content == target_content) {
                action = "reuse";
            } else {
                // Same name, different content: the copy needs its own name, and every
                // reference to it is remapped.
                action = "rename";
                int index = 1;
                const auto taken = [&](const std::string& candidate) {
                    if (FindDef(target, candidate) != nullptr) return true;
                    for (const auto& item : name_of) {
                        if (item.second == candidate) return true;
                    }
                    return false;
                };
                do {
                    target_name = module + suffix + "_" + std::to_string(index++);
                } while (taken(target_name));
            }
        }
        action_of[module] = action;
        name_of[module] = target_name;
        // The ports travel with the definition: a module copied without its interface
        // would be an empty box.
        Json ports = Json::array();
        for (const auto& id : source_def->value("ports", Json::array())) {
            if (!id.is_string()) continue;
            for (const auto& port : source.value("ports", Json::array())) {
                if (!port.is_object()) continue;
                if (port.value("id", "") != id.get<std::string>()) continue;
                ports.push_back({{"name", port.value("name", "")},
                                 {"direction", port.value("direction", "")},
                                 {"width", port.value("width", 1)}});
            }
        }
        definitions.push_back({{"from", module},
                               {"to", target_name},
                               {"action", action},
                               {"def_id", source_def->value("id", "")},
                               {"ports", ports}});
        for (const auto& nested : ModulesOf(source, *source_def)) {
            pending_modules.push_back(nested);
        }
    }

    // Every instance's module reference is rewritten from source name to target name.
    for (auto& instance : instances) {
        const std::string module = instance.value("module_ref", "");
        const auto mapped = name_of.find(module);
        if (mapped != name_of.end()) instance["module_ref"] = mapped->second;
    }

    Json remap = Json::object();
    for (const auto& item : name_of) remap[item.first] = item.second;

    const bool importable = missing.empty();
    Json plan = {{"schema", kCrossProjectSchema},
                 {"ok", importable},
                 {"importable", importable},
                 {"source_definition", def->value("name", "")},
                 {"selection", Json::array()},
                 {"definitions", definitions},
                 {"instances", instances},
                 {"remap", remap},
                 {"missing", missing},
                 {"counts", {{"definitions", definitions.size()},
                             {"instances", instances.size()},
                             {"missing", missing.size()},
                             {"reused", 0},
                             {"copied", 0},
                             {"renamed", 0}}}};
    for (const auto& item : action_of) {
        if (item.second == "reuse") plan["counts"]["reused"] = plan["counts"]["reused"].get<int>() + 1;
        if (item.second == "copy") plan["counts"]["copied"] = plan["counts"]["copied"].get<int>() + 1;
        if (item.second == "rename") plan["counts"]["renamed"] = plan["counts"]["renamed"].get<int>() + 1;
    }
    for (const auto& name : selection) plan["selection"].push_back(name);
    if (!importable) {
        plan["refusal"] = {{"code", "paste.missing_dependency"},
                           {"message", std::to_string(missing.size()) +
                                           " module(s) are not defined in the source "
                                           "project, so the paste would create an "
                                           "instance of nothing"},
                           {"missing", missing}};
    }
    return plan;
}

Json ApplyCrossProjectPaste(const Json& target, const Json& plan) {
    if (!plan.is_object() || !plan.value("importable", false)) {
        return Refusal("paste.plan_not_importable",
                       "the plan is not importable; nothing was applied");
    }
    Json next = target;
    Json added = Json::array();
    for (const auto& item : plan.value("definitions", Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("action", "") == "reuse") continue;
        // The copied definition keeps its ports (they are separate documents) and gets a
        // new id derived from the target name, so two projects never share an id.
        Json copied = {{"id", sigflow::sync::Sha256Hex("def:" + Text(item.value("to", "")))
                                   .substr(0, 32)},
                       {"name", item.value("to", "")},
                       {"ports", Json::array()},
                       {"instances", Json::array()},
                       {"cells", Json::array()},
                       {"attrs", Json::object()},
                       {"file", ""},
                       {"imported_from", item.value("from", "")}};
        next["defs"].push_back(copied);
        // The ports the source definition declared travel with it.
        const Json source_ports = item.value("ports", Json::array());
        for (const auto& port : source_ports) {
            if (!port.is_object()) continue;
            Json clone = port;
            clone["parent"] = copied["id"];
            clone["id"] = sigflow::sync::Sha256Hex(
                              "port:" + Text(item.value("to", "")) + ":" +
                                  Text(port.value("name", "")))
                              .substr(0, 32);
            next["ports"].push_back(clone);
            copied["ports"].push_back(clone["id"]);
        }
        next["defs"].back() = copied;
        added.push_back(copied);
    }
    for (const auto& instance : plan.value("instances", Json::array())) {
        if (!instance.is_object()) continue;
        Json clone = instance;
        const std::string name = clone.value("name", "");
        clone["id"] = sigflow::sync::Sha256Hex("inst:" + name).substr(0, 32);
        clone["parent"] = next.value("top", "");
        clone["imported"] = true;
        next["instances"].push_back(clone);
    }
    return {{"schema", kCrossProjectSchema},
            {"ok", true},
            {"graph", next},
            {"added_definitions", added},
            {"counts", {{"definitions", added.size()},
                        {"instances", plan.value("instances", Json::array()).size()}}},
            {"note", "instances were added with their module references already "
                     "remapped; their pins start unconnected"}};
}

}  // namespace sigflow::graph_edit
