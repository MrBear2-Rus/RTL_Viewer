#include "graph_edit/u2_paste.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_source.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message,
             const std::string& object = "") {
    Json refusal = {{"code", code}, {"message", message}};
    if (!object.empty()) refusal["obj"] = object;
    return {{"ok", false}, {"refusal", refusal}};
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

std::string NetName(const Json& graph, const std::string& net_id) {
    for (const auto& net : graph.value("nets", Json::array())) {
        if (!net.is_object()) continue;
        if (net.value("id", "") == net_id) return net.value("name", net_id);
    }
    return net_id;
}

}  // namespace

Json PlanPaste(const Json& graph, const std::string& definition,
               const std::vector<std::string>& selection, const std::string& prefix,
               double offset_x, double offset_y) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("paste.unknown_definition", "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    if (selection.empty()) {
        return Refusal("paste.empty_selection", "the selection is empty");
    }
    // Collect the selected instances and the names already taken in the definition.
    std::map<std::string, Json> instances;
    std::vector<std::string> taken;
    for (const auto& item : graph.value("instances", Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("parent", "") != def_id) continue;
        taken.push_back(item.value("name", ""));
        instances[item.value("name", "")] = item;
        instances[item.value("id", "")] = item;
    }
    for (const auto& item : graph.value("cells", Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("parent", "") != def_id) continue;
        taken.push_back(item.value("name", ""));
    }
    std::vector<Json> chosen;
    std::set<std::string> chosen_ids;
    std::set<std::string> chosen_names;
    for (const auto& key : selection) {
        const auto found = instances.find(key);
        if (found == instances.end()) {
            // A cell is a real object with no source statement: refuse by kind.
            bool is_cell = false;
            for (const auto& cell : graph.value("cells", Json::array())) {
                if (!cell.is_object()) continue;
                if (cell.value("parent", "") != def_id) continue;
                if (cell.value("name", "") == key || cell.value("id", "") == key)
                    is_cell = true;
            }
            if (is_cell) {
                return Refusal("paste.cell_unsupported",
                               key + " is a synthesized cell: it has no source "
                                     "statement to copy, so it is not a paste unit",
                               key);
            }
            return Refusal("paste.unknown_object",
                           "no instance named " + key + " in " + definition, key);
        }
        const Json& instance = found->second;
        const std::string name = instance.value("name", "");
        if (chosen_names.count(name)) continue;
        chosen_names.insert(name);
        chosen_ids.insert(instance.value("id", ""));
        chosen.push_back(instance);
    }
    if (chosen.empty()) {
        return Refusal("paste.empty_selection", "the selection resolved to nothing");
    }

    // Deterministic order: the plan must not depend on the selection order.
    std::sort(chosen.begin(), chosen.end(), [](const Json& left, const Json& right) {
        return left.value("name", "") < right.value("name", "");
    });
    // Deterministic new names: the prefix is used only when the name is taken (a
    // copy always is, because the original owns that name).
    Json copies = Json::array();
    std::map<std::string, std::string> renamed;
    for (const auto& instance : chosen) {
        const std::string old_name = instance.value("name", "");
        std::string candidate = old_name;
        if (std::find(taken.begin(), taken.end(), candidate) != taken.end()) {
            candidate = UniqueIdentifier(prefix + old_name, taken);
        }
        taken.push_back(candidate);
        renamed[old_name] = candidate;
        copies.push_back({{"from", old_name},
                          {"to", candidate},
                          {"module", instance.value("module_ref", "")},
                          {"offset", {{"x", offset_x}, {"y", offset_y}}}});
    }

    // Classify the selection's nets by who drives and who reads them.
    std::map<std::string, std::set<std::string>> drivers;
    std::map<std::string, std::set<std::string>> loaders;
    std::set<std::string> port_ids;
    for (const auto& port : graph.value("ports", Json::array())) {
        if (port.is_object()) port_ids.insert(port.value("id", ""));
    }
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (!conn.is_object()) continue;
        if (conn.value("parent", "") != def_id) continue;
        const std::string owner = conn.value("owner", "");
        const std::string direction = conn.value("direction", "");
        const bool owner_is_port = port_ids.count(owner) != 0;
        const bool drives = owner_is_port ? direction == "input"
                                          : direction == "output";
        const bool loads = owner_is_port ? direction == "output"
                                         : direction == "input";
        for (const auto& net : conn.value("net_ids", Json::array())) {
            const std::string net_id = Text(net);
            if (drives) drivers[net_id].insert(owner);
            if (loads) loaders[net_id].insert(owner);
        }
    }

    Json shared = Json::array();
    Json boundary = Json::array();
    std::set<std::string> seen_nets;
    for (const auto& instance : chosen) {
        const std::string owner = instance.value("id", "");
        for (const auto& conn : graph.value("connections", Json::array())) {
            if (!conn.is_object()) continue;
            if (conn.value("parent", "") != def_id) continue;
            if (conn.value("owner", "") != owner) continue;
            for (const auto& net : conn.value("net_ids", Json::array())) {
                const std::string net_id = Text(net);
                if (!seen_nets.insert(net_id).second) continue;
                const auto& net_drivers = drivers[net_id];
                const auto& net_loaders = loaders[net_id];
                bool driven_inside = false;
                bool driven_outside = false;
                for (const auto& source : net_drivers) {
                    if (chosen_ids.count(source)) driven_inside = true;
                    else driven_outside = true;
                }
                bool read_inside = false;
                bool read_outside = false;
                for (const auto& reader : net_loaders) {
                    if (chosen_ids.count(reader)) read_inside = true;
                    else read_outside = true;
                }
                const std::string name = NetName(graph, net_id);
                if (driven_inside && !driven_outside && read_inside && !read_outside) {
                    // Shared between the copies: one net, not one per copy.
                    shared.push_back({{"net", name},
                                      {"copies", static_cast<int>(chosen.size())},
                                      {"shared_by_copies", chosen.size() > 1}});
                    continue;
                }
                if (!driven_inside && driven_outside) {
                    boundary.push_back({{"net", name}, {"direction", "input"},
                                        {"drivers", net_drivers.size()}});
                    continue;
                }
                if (driven_inside && read_outside) {
                    boundary.push_back({{"net", name}, {"direction", "output"},
                                        {"new", true}});
                }
            }
        }
    }
    auto by_net = [](const Json& left, const Json& right) {
        return left.value("net", "") < right.value("net", "");
    };
    std::sort(shared.begin(), shared.end(), by_net);
    std::sort(boundary.begin(), boundary.end(), by_net);
    return {{"ok", true},
            {"schema", "sigflow.ir/paste-plan/1"},
            {"definition", def->value("name", "")},
            {"copies", copies},
            {"nets", {{"shared", shared}, {"boundary", boundary}}},
            {"layout", {{"offset", {{"x", offset_x}, {"y", offset_y}}},
                        {"anchor", "graph nodes are laid out by the caller"}}},
            {"counts", {{"copies", copies.size()},
                        {"shared_nets", shared.size()},
                        {"boundary_nets", boundary.size()}}},
            {"undo_steps", 1},
            {"refusal", nullptr}};
}

}  // namespace sigflow::graph_edit
