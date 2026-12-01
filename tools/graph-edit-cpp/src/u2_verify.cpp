#include "graph_edit/u2_verify.h"

#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

using StrVec = std::vector<std::string>;

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

const Json* FindDef(const Json& graph, const std::string& key) {
    // Iterate the stored table by reference: `value()` would return a temporary and
    // the returned pointer would outlive it.
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

// owner -> net ids its output connections drive, inside one definition.
std::map<std::string, StrVec> DriverNets(const Json& graph, const std::string& def_id) {
    std::map<std::string, StrVec> out;
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (!conn.is_object()) continue;
        if (conn.value("parent", "") != def_id) continue;
        if (conn.value("direction", "") != "output") continue;
        const std::string owner = conn.value("owner", "");
        for (const auto& net : conn.value("net_ids", Json::array())) {
            out[owner].push_back(Text(net));
        }
    }
    return out;
}

// net id -> owners that load it.
std::map<std::string, StrVec> Loaders(const Json& graph, const std::string& def_id) {
    std::map<std::string, StrVec> out;
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (!conn.is_object()) continue;
        if (conn.value("parent", "") != def_id) continue;
        const std::string owner = conn.value("owner", "");
        for (const auto& net : conn.value("net_ids", Json::array())) {
            out[Text(net)].push_back(owner);
        }
    }
    return out;
}

std::set<std::string> Cone(const Json& graph, const std::string& def_id,
                           const std::string& start) {
    const auto drivers = DriverNets(graph, def_id);
    const auto loads = Loaders(graph, def_id);
    std::set<std::string> seen;
    std::deque<std::string> frontier;
    if (!start.empty()) {
        const auto found = drivers.find(start);
        if (found != drivers.end()) {
            for (const auto& net : found->second) frontier.push_back(net);
        }
    }
    while (!frontier.empty()) {
        const std::string net = frontier.front();
        frontier.pop_front();
        if (!seen.insert(net).second) continue;
        const auto loaded = loads.find(net);
        if (loaded == loads.end()) continue;
        for (const auto& owner : loaded->second) {
            const auto driven = drivers.find(owner);
            if (driven == drivers.end()) continue;
            for (const auto& next : driven->second) {
                if (!seen.count(next)) frontier.push_back(next);
            }
        }
    }
    return seen;
}

}  // namespace

Json DownstreamNets(const Json& graph, const std::string& definition,
                    const std::string& owner) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return {{"ok", false},
                {"refusal", {{"code", "verify.unknown_definition"},
                             {"message", "no definition named " + definition}}}};
    }
    // Resolve the owner name to its id so a name works at the call site.
    std::string owner_id = owner;
    for (const auto& table : {std::string("instances"), std::string("cells"),
                              std::string("ports")}) {
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            if (item.value("parent", "") != def->value("id", "")) continue;
            if (item.value("name", "") == owner) owner_id = item.value("id", "");
        }
    }
    const std::set<std::string> cone = Cone(graph, def->value("id", ""), owner_id);
    Json nets = Json::array();
    for (const auto& net : cone) nets.push_back(net);
    return {{"ok", true}, {"owner", owner}, {"nets", nets},
            {"count", cone.size()}};
}

Json ObservationPoints(const Json& graph, const std::string& definition) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return {{"ok", false},
                {"refusal", {{"code", "verify.unknown_definition"},
                             {"message", "no definition named " + definition}}}};
    }
    const std::string def_id = def->value("id", "");
    std::set<std::string> points;
    StrVec order;
    // Output ports are observations by name (their net carries the value).
    for (const auto& port_id : def->value("ports", Json::array())) {
        for (const auto& port : graph.value("ports", Json::array())) {
            if (!port.is_object()) continue;
            if (port.value("id", "") != Text(port_id)) continue;
            if (port.value("direction", "") != "output") continue;
            const std::string point = "port:" + port.value("name", "");
            if (points.insert(point).second) order.push_back(point);
        }
    }
    // Every driving connection that is not a port's own connection.
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (!conn.is_object()) continue;
        if (conn.value("parent", "") != def_id) continue;
        if (conn.value("direction", "") != "output") continue;
        const std::string owner = conn.value("owner", "");
        bool is_port = false;
        for (const auto& port : graph.value("ports", Json::array())) {
            if (port.is_object() && port.value("id", "") == owner) is_port = true;
        }
        if (is_port) continue;
        const std::string point = "conn:" + conn.value("id", "");
        if (points.insert(point).second) order.push_back(point);
    }
    Json result = Json::array();
    for (const auto& item : order) result.push_back(item);
    return {{"ok", true}, {"definition", def->value("name", "")},
            {"points", result}, {"count", result.size()}};
}

Json PreserveAfterEdit(const Json& graph, const std::string& definition,
                       const std::string& edited_owner) {
    const Json points = ObservationPoints(graph, definition);
    if (!points.value("ok", false)) return points;
    const Json* def = FindDef(graph, definition);
    const std::string def_id = def->value("id", "");
    const std::set<std::string> cone =
        edited_owner.empty() ? std::set<std::string>()
                             : Cone(graph, def_id, [&]() {
                                   std::string id = edited_owner;
                                   for (const auto& table : {std::string("instances"),
                                                             std::string("cells"),
                                                             std::string("ports")}) {
                                       for (const auto& item :
                                            graph.value(table, Json::array())) {
                                           if (!item.is_object()) continue;
                                           if (item.value("parent", "") != def_id) continue;
                                           if (item.value("name", "") == edited_owner)
                                               id = item.value("id", "");
                                       }
                                   }
                                   return id;
                               }());
    Json kept = Json::array();
    for (const auto& raw : points["points"]) {
        const std::string point = raw.get<std::string>();
        if (point.rfind("port:", 0) == 0) {
            const std::string name = point.substr(5);
            std::string net_id;
            for (const auto& net : graph.value("nets", Json::array())) {
                if (!net.is_object()) continue;
                if (net.value("parent", "") != def_id) continue;
                if (net.value("name", "") != name) continue;
                net_id = net.value("id", "");
                break;
            }
            if (!net_id.empty() && cone.count(net_id)) continue;
            kept.push_back(point);
            continue;
        }
        const std::string conn_id = point.substr(5);
        bool touched = false;
        for (const auto& conn : graph.value("connections", Json::array())) {
            if (!conn.is_object()) continue;
            if (conn.value("id", "") != conn_id) continue;
            for (const auto& net : conn.value("net_ids", Json::array())) {
                if (cone.count(Text(net))) touched = true;
            }
        }
        if (touched) continue;
        kept.push_back(point);
    }
    return {{"ok", true}, {"definition", def->value("name", "")},
            {"edited_owner", edited_owner}, {"points", kept},
            {"count", kept.size()}, {"cone", cone.size()}};
}

}  // namespace sigflow::graph_edit
