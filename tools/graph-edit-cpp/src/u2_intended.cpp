#include "graph_edit/u2_intended.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

// Object id -> name for instances, cells and ports of the whole document.
std::map<std::string, std::string> OwnerNames(const Json& graph) {
    std::map<std::string, std::string> names;
    for (const char* table : {"instances", "cells", "ports"}) {
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            names[item.value("id", "")] = item.value("name", "");
        }
    }
    return names;
}

std::string OwnerName(const std::map<std::string, std::string>& names,
                      const std::string& id) {
    const auto found = names.find(id);
    return found == names.end() ? id : found->second;
}

std::vector<std::string> NetIds(const Json& connection) {
    std::vector<std::string> ids;
    if (!connection.is_object()) return ids;
    for (const char* key : {"net_ids", "bits"}) {
        const auto found = connection.find(key);
        if (found == connection.end() || !found->is_array()) continue;
        for (const auto& item : *found) ids.push_back(Text(item));
        if (!ids.empty()) break;
    }
    return ids;
}

std::map<std::string, std::string> NetNames(const Json& graph) {
    std::map<std::string, std::string> names;
    for (const auto& item : graph.value("nets", Json::array())) {
        if (!item.is_object()) continue;
        names[item.value("id", "")] = item.value("name", "");
    }
    return names;
}

// The net ids a declared name refers to: a net by name, or a port's own connection.
Json DeclaredNetIds(const Json& graph, const std::string& def_id,
                    const std::string& name) {
    Json ids = Json::array();
    for (const auto& net : graph.value("nets", Json::array())) {
        if (!net.is_object()) continue;
        if (net.value("parent", "") != def_id) continue;
        if (net.value("name", "") != name) continue;
        ids.push_back(net.value("id", ""));
    }
    if (!ids.empty()) return ids;
    // A port of the parent refers to the net its own connection carries.
    for (const auto& port : graph.value("ports", Json::array())) {
        if (!port.is_object()) continue;
        if (port.value("parent", "") != def_id) continue;
        if (port.value("name", "") != name) continue;
        for (const auto& connection : graph.value("connections", Json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("parent", "") != def_id) continue;
            if (connection.value("owner", "") != port.value("id", "")) continue;
            for (const auto& net_id : NetIds(connection)) ids.push_back(net_id);
        }
    }
    return ids;
}

Json SortedNames(const Json& ids, const std::map<std::string, std::string>& names) {
    std::set<std::string> resolved;
    for (const auto& id : ids) {
        const auto found = names.find(Text(id));
        resolved.insert(found == names.end() ? Text(id) : found->second);
    }
    Json out = Json::array();
    for (const auto& name : resolved) out.push_back(name);
    return out;
}

Json SortedSet(const std::set<std::string>& values) {
    Json out = Json::array();
    for (const auto& value : values) out.push_back(value);
    return out;
}

Json Check(const std::string& id, bool ok, const std::string& detail,
           const Json& extra = Json::object()) {
    Json check = {{"id", id}, {"ok", ok}, {"detail", detail}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) check[item.key()] = item.value();
    }
    return check;
}

}  // namespace

Json ConnectionSignature(const Json& graph, const std::string& definition) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) return Json::object();
    const std::string def_id = def->value("id", "");
    const auto owners = OwnerNames(graph);
    const auto nets = NetNames(graph);
    Json signature = Json::object();
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        const std::string key =
            OwnerName(owners, connection.value("owner", "")) + "." +
            connection.value("pin", "");
        signature[key] = SortedNames(
            [&connection]() {
                Json ids = Json::array();
                for (const auto& id : NetIds(connection)) ids.push_back(id);
                return ids;
            }(),
            nets);
    }
    return signature;
}

Json DriverSignature(const Json& graph, const std::string& definition) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) return Json::object();
    const std::string def_id = def->value("id", "");
    const auto owners = OwnerNames(graph);
    const auto nets = NetNames(graph);
    // A port's direction is inverted relative to data flow, as everywhere else.
    std::set<std::string> port_ids;
    for (const auto& port : graph.value("ports", Json::array())) {
        if (port.is_object()) port_ids.insert(port.value("id", ""));
    }
    std::map<std::string, std::set<std::string>> drivers;
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        const std::string owner = connection.value("owner", "");
        const std::string direction = connection.value("direction", "");
        const bool owner_is_port = port_ids.count(owner) != 0;
        const bool drives = owner_is_port ? direction == "input"
                                          : direction == "output";
        if (!drives) continue;
        for (const auto& net_id : NetIds(connection)) {
            const auto found = nets.find(net_id);
            drivers[found == nets.end() ? net_id : found->second].insert(
                OwnerName(owners, owner));
        }
    }
    Json signature = Json::object();
    for (const auto& entry : drivers) signature[entry.first] = SortedSet(entry.second);
    return signature;
}

Json InstanceBindings(const Json& graph, const std::string& instance) {
    const auto nets = NetNames(graph);
    for (const auto& item : graph.value("instances", Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("name", "") != instance) continue;
        const std::string parent = item.value("parent", "");
        const std::string id = item.value("id", "");
        Json bindings = Json::object();
        for (const auto& connection : graph.value("connections", Json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("parent", "") != parent) continue;
            if (connection.value("owner", "") != id) continue;
            Json ids = Json::array();
            for (const auto& net_id : NetIds(connection)) ids.push_back(net_id);
            bindings[connection.value("pin", "")] = SortedNames(ids, nets);
        }
        return bindings;
    }
    return Json::object();
}

Json VerifyIntendedChange(const Json& base_graph, const Json& candidate_graph,
                          const IntendedDeclaration& declaration,
                          const std::string& parent) {
    if (declaration.added_modules.empty() || declaration.instance.empty() ||
        declaration.module.empty()) {
        return {{"schema", kIntendedSchema},
                {"ok", false},
                {"checks", Json::array()},
                {"refusal", {{"code", "intended.incomplete_declaration"},
                             {"message", "an intended-change proof needs the added "
                                         "module(s) and the instance name/module it "
                                         "declares"}}}};
    }
    const std::string parent_name =
        parent.empty() ? base_graph.value("top", "") : parent;
    const Json* base_parent = FindDef(base_graph, parent_name);
    const Json* candidate_parent = FindDef(candidate_graph, parent_name);
    if (base_parent == nullptr || candidate_parent == nullptr) {
        return {{"schema", kIntendedSchema},
                {"ok", false},
                {"checks", Json::array({Check("parent-present", false,
                                              "the parent definition '" +
                                                  parent_name +
                                                  "' is missing on one side")})},
                {"refusal", {{"code", "intended.parent_missing"},
                             {"message", parent_name}}}};
    }
    Json checks = Json::array();

    // 1. The declared instance, with exactly the declared bindings, compared by the
    //    nets each declared name resolves to.
    // Both sides are compared by the *net names* the declared pins resolve to: the
    // declared side arrives as net ids, and comparing ids with names was a real bug
    // (["nspare"] vs ["spare"] looked like a mismatch on a correct placement).
    const auto nets = NetNames(candidate_graph);
    Json expected = Json::object();
    for (const auto& item : declaration.bindings.items()) {
        expected[item.key()] = SortedNames(
            DeclaredNetIds(candidate_graph, candidate_parent->value("id", ""),
                           Text(item.value())),
            nets);
    }
    Json actual = Json::object();
    for (const auto& instance : candidate_graph.value("instances", Json::array())) {
        if (!instance.is_object()) continue;
        if (instance.value("name", "") != declaration.instance) continue;
        for (const auto& connection : candidate_graph.value("connections", Json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("parent", "") != instance.value("parent", "")) continue;
            if (connection.value("owner", "") != instance.value("id", "")) continue;
            Json ids = Json::array();
            for (const auto& net_id : NetIds(connection)) ids.push_back(net_id);
            actual[connection.value("pin", "")] = SortedNames(ids, nets);
        }
    }
    Json normalised_expected = Json::object();
    for (const auto& item : expected.items()) {
        Json sorted = item.value();
        std::vector<std::string> values;
        for (const auto& value : sorted) values.push_back(Text(value));
        std::sort(values.begin(), values.end());
        Json list = Json::array();
        for (const auto& value : values) list.push_back(value);
        normalised_expected[item.key()] = list;
    }
    Json mismatch = Json::object();
    std::set<std::string> ports;
    for (const auto& item : normalised_expected.items()) ports.insert(item.key());
    for (const auto& item : actual.items()) ports.insert(item.key());
    for (const auto& port : ports) {
        const Json wanted = normalised_expected.contains(port)
                                ? normalised_expected[port] : Json(nullptr);
        const Json got = actual.contains(port) ? actual[port] : Json(nullptr);
        if (wanted == got) continue;
        mismatch[port] = {{"declared", declaration.bindings.value(port, "")},
                          {"declared_bits", wanted},
                          {"actual_bits", got}};
    }
    checks.push_back(Check(
        "declared-instance", !actual.empty() && mismatch.empty(),
        "the declared instance exists with exactly the declared port bindings "
        "(compared by the nets each declared name refers to)",
        {{"instance", declaration.instance},
         {"module", declaration.module},
         {"declared", declaration.bindings},
         {"mismatch", mismatch}}));

    // 2. Nothing that existed was rewired.
    const Json before = ConnectionSignature(base_graph, parent_name);
    const Json after = ConnectionSignature(candidate_graph, parent_name);
    Json rewired = Json::object();
    for (const auto& item : before.items()) {
        const Json current = after.contains(item.key()) ? after[item.key()]
                                                        : Json(nullptr);
        if (current == item.value()) continue;
        rewired[item.key()] = {{"before", item.value()}, {"after", current}};
    }
    checks.push_back(Check("existing-connections-unchanged", rewired.empty(),
                           "every pre-existing connection keeps the same nets",
                           {{"rewired", rewired}, {"compared", before.size()}}));

    // 3. No pre-existing net gained a driver.
    const Json drivers_before = DriverSignature(base_graph, parent_name);
    const Json drivers_after = DriverSignature(candidate_graph, parent_name);
    Json gained = Json::object();
    for (const auto& item : drivers_before.items()) {
        std::set<std::string> previous;
        for (const auto& name : item.value()) previous.insert(Text(name));
        std::set<std::string> now;
        const Json current = drivers_after.contains(item.key())
                                 ? drivers_after[item.key()] : Json::array();
        for (const auto& name : current) now.insert(Text(name));
        std::set<std::string> added;
        for (const auto& name : now) {
            if (!previous.count(name)) added.insert(name);
        }
        if (added.empty()) continue;
        gained[item.key()] = {{"before", SortedSet(previous)},
                              {"after", SortedSet(now)}};
    }
    checks.push_back(Check("no-net-gained-a-driver", gained.empty(),
                           "no pre-existing net gained a driver",
                           {{"gained", gained}}));

    // 4. Every new connection belongs to the declared instance.
    std::vector<std::string> foreign;
    for (const auto& item : after.items()) {
        if (before.contains(item.key())) continue;
        const std::string owner = item.key().substr(0, item.key().rfind('.'));
        if (owner != declaration.instance) foreign.push_back(item.key());
    }
    Json foreign_list = Json::array();
    for (const auto& name : foreign) foreign_list.push_back(name);
    checks.push_back(Check("new-connections-belong-to-instance", foreign.empty(),
                           "every new connection belongs to the declared instance",
                           {{"foreign", foreign_list}}));

    bool ok = true;
    Json failed = Json::array();
    for (const auto& check : checks) {
        if (check.value("ok", false)) continue;
        ok = false;
        failed.push_back(check.value("id", ""));
    }
    Json result = {{"schema", kIntendedSchema},
                   {"declaration",
                    {{"instance", declaration.instance},
                     {"module", declaration.module},
                     {"bindings", declaration.bindings},
                     {"added_modules", declaration.added_modules}}},
                   {"ok", ok},
                   {"checks", checks},
                   {"counts", {{"checks", checks.size()},
                               {"failed", failed.size()}}},
                   {"note", "the proof is structural, not behavioural: that the "
                            "resulting behaviour is the intended one is the user's "
                            "declaration, not something this proof establishes"}};
    if (!ok) {
        result["refusal"] = {{"code", "intended.checks_failed"},
                             {"message", "the candidate is not the frozen design plus "
                                         "exactly the declaration"},
                             {"failed", failed}};
    } else {
        result["refusal"] = nullptr;
    }
    return result;
}

}  // namespace sigflow::graph_edit
