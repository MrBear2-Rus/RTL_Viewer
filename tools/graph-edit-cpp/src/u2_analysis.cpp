#include "graph_edit/u2_analysis.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

using StrSet = std::set<std::string>;
using StrVec = std::vector<std::string>;

const Json* FindById(const Json& table, const std::string& id) {
    for (const auto& item : table) {
        if (item.value("id", "") == id) return &item;
    }
    return nullptr;
}

const Json* FindInstance(const Json& graph, const std::string& key) {
    // Access the table by reference: `value()` would return a temporary and the
    // returned pointer would dangle.
    if (!graph.contains("instances") || !graph["instances"].is_array()) return nullptr;
    for (const auto& item : graph["instances"]) {
        if (!item.is_object()) continue;
        if (item.value("name", "") == key || item.value("id", "") == key) return &item;
    }
    return nullptr;
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("name", "") == key || item.value("id", "") == key) return &item;
    }
    return nullptr;
}

std::string Num(const Json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_number_integer()) return std::to_string(value.get<long long>());
    return std::string();
}

// `owner -> nets its output pins drive`, restricted to one definition.
std::map<std::string, StrVec> DriverNets(const Json& graph, const std::string& def_id) {
    std::map<std::string, StrVec> out;
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (conn.value("parent", "") != def_id) continue;
        if (conn.value("direction", "") != "output") continue;
        const std::string owner = conn.value("owner", "");
        for (const auto& net : conn.value("net_ids", Json::array())) {
            out[owner].push_back(Num(net));
        }
    }
    return out;
}

// `net -> owners that load it` (every connection naming that net).
std::map<std::string, StrVec> Loaders(const Json& graph, const std::string& def_id) {
    std::map<std::string, StrVec> out;
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (conn.value("parent", "") != def_id) continue;
        const std::string owner = conn.value("owner", "");
        for (const auto& net : conn.value("net_ids", Json::array())) {
            out[Num(net)].push_back(owner);
        }
    }
    return out;
}

// Transitive downstream cone of one owner, inside one definition.
StrSet DownstreamCone(const Json& graph, const std::string& def_id,
                      const std::string& start) {
    const auto drivers = DriverNets(graph, def_id);
    const auto loads = Loaders(graph, def_id);
    StrSet seen;
    std::deque<std::string> frontier;
    const auto begin = drivers.find(start);
    if (begin != drivers.end()) {
        for (const auto& net : begin->second) frontier.push_back(net);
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

StrSet OutputPortNets(const Json& graph, const std::string& def_id, Json* records) {
    StrSet nets;
    // Hold the tables in locals: FindById returns a pointer *into* the table it is
    // given, so passing a temporary view would leave a dangling pointer behind.
    const Json defs = graph.value("defs", Json::array());
    const Json ports = graph.value("ports", Json::array());
    const Json nets_table = graph.value("nets", Json::array());
    const Json* def = FindById(defs, def_id);
    if (def == nullptr) return nets;
    for (const auto& port_id : def->value("ports", Json::array())) {
        const Json* port = FindById(ports, Num(port_id));
        if (port == nullptr) continue;
        if (port->value("direction", "") != "output") continue;
        const std::string name = port->value("name", "");
        for (const auto& net : nets_table) {
            if (net.value("parent", "") != def_id) continue;
            if (net.value("name", "") != name) continue;
            nets.insert(net.value("id", ""));
            if (records != nullptr) {
                records->push_back({{"port", name}, {"net", name}});
            }
            break;
        }
    }
    return nets;
}

}  // namespace

Json ClassifyAddition(const Json& graph, const std::string& instance) {
    const Json* found = FindInstance(graph, instance);
    if (found == nullptr) {
        return {{"schema", "sigflow.ir/passive-addition/1"}, {"ok", false},
                {"refusal", {{"code", "passive.unknown_instance"},
                             {"message", "no instance named " + instance +
                                             " in the elaborated graph"},
                             {"hint", "the frozen pass list contains opt_clean, so an "
                                      "instance whose outputs nothing uses is removed "
                                      "before the graph exists: a passive addition "
                                      "does not survive elaboration"}}}};
    }
    const std::string parent = found->value("parent", "");
    const Json defs = graph.value("defs", Json::array());
    const Json* def = FindById(defs, parent);
    if (def == nullptr) {
        return {{"schema", "sigflow.ir/passive-addition/1"}, {"ok", false},
                {"refusal", {{"code", "passive.unknown_definition"},
                             {"message", "the instance has no parent definition"}}}};
    }
    const StrSet cone = DownstreamCone(graph, parent, found->value("id", ""));
    Json reached = Json::array();
    const StrSet outputs = OutputPortNets(graph, parent, &reached);
    Json hits = Json::array();
    for (const auto& item : reached) {
        // Re-check by net id: the cone holds ids, the port record holds names.
        for (const auto& net : graph.value("nets", Json::array())) {
            if (net.value("parent", "") != parent) continue;
            if (net.value("name", "") != item.value("net", "")) continue;
            if (cone.count(net.value("id", ""))) hits.push_back(item);
            break;
        }
    }
    const bool passive = hits.empty();
    Json connections = Json::array();
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (conn.value("parent", "") != parent) continue;
        if (conn.value("owner", "") != found->value("id", "")) continue;
        connections.push_back(conn.value("pin", ""));
    }
    std::sort(connections.begin(), connections.end());
    connections.erase(std::unique(connections.begin(), connections.end()),
                      connections.end());
    return {{"schema", "sigflow.ir/passive-addition/1"}, {"ok", true},
            {"passive", passive},
            {"instance", found->value("name", "")},
            {"parent", def->value("name", "")},
            {"interfaces", connections},
            {"reached_outputs", hits},
            {"cone_size", cone.size()},
            {"contract", passive
                             ? "equivalence: the new instance cannot change an existing "
                               "output, so the existing verification contract applies"
                             : "intended-change: the new instance feeds an existing "
                               "output, so equivalence is the wrong proof"},
            {"limits", {{"reachability", "the walk is transitive over nets and "
                                         "cell/instance outputs inside one definition; "
                                         "it never crosses a module boundary"},
                        {"pruning", "the frozen pass list contains opt_clean: a "
                                    "surviving placement always reaches an output and "
                                    "therefore needs the intended-change contract"}}}};
}

Json CrossModuleDrivers(const Json& graph, const std::string& definition) {
    // Hold the lookup tables: FindById returns a pointer into the table it is given.
    const Json ports_table = graph.value("ports", Json::array());
    const Json nets_table = graph.value("nets", Json::array());
    Json report = Json::array();
    Json refused = Json::array();
    struct Counts {
        int cross_drivers = 0;
        int hazards = 0;
        int refused = 0;
    } counts;
    for (const auto& def : graph.value("defs", Json::array())) {
        const std::string def_name = def.value("name", "");
        if (!definition.empty() && def_name != definition) continue;
        const std::string def_id = def.value("id", "");
        const auto drivers = DriverNets(graph, def_id);
        Json records = Json::array();
        // A "local driver" is a *cell*: ports and instances are not cells, and
        // counting them would report a hazard for every instance-fed net.
        std::set<std::string> cell_ids;
        for (const auto& cell : graph.value("cells", Json::array())) {
            if (!cell.is_object()) continue;
            if (cell.value("parent", "") != def_id) continue;
            cell_ids.insert(cell.value("id", ""));
        }
        std::map<std::string, std::vector<std::string>> local;
        for (const auto& entry : drivers) {
            if (!cell_ids.count(entry.first)) continue;
            for (const auto& net : entry.second) local[net].push_back(entry.first);
        }
        Json nets = Json::array();
        std::map<std::string, std::vector<std::string>> instances_per_net;
        for (const auto& instance : graph.value("instances", Json::array())) {
            if (instance.value("parent", "") != def_id) continue;
            const Json* child = FindDef(graph, instance.value("module_ref", ""));
            if (child == nullptr) {
                refused.push_back({{"code", "drivers.unknown_definition"},
                                   {"instance", instance.value("name", "")},
                                   {"child", instance.value("module_ref", "")},
                                   {"definition", def_name}});
                continue;
            }
            for (const auto& port_id : child->value("ports", Json::array())) {
                const Json* port = FindById(ports_table, Num(port_id));
                if (port == nullptr) continue;
                const std::string direction = port->value("direction", "");
                if (direction != "output" && direction != "inout") continue;
                const std::string port_name = port->value("name", "");
                Json nets_of_port = Json::array();
                for (const auto& conn : graph.value("connections", Json::array())) {
                    if (conn.value("parent", "") != def_id) continue;
                    if (conn.value("owner", "") != instance.value("id", "")) continue;
                    if (conn.value("pin", "") != port_name) continue;
                    for (const auto& net : conn.value("net_ids", Json::array())) {
                        const Json* net_obj = FindById(nets_table, Num(net));
                        if (net_obj != nullptr) nets_of_port.push_back(net_obj->value("name", ""));
                    }
                }
                if (nets_of_port.empty()) continue;
                records.push_back({{"instance", instance.value("name", "")},
                                   {"child", child->value("name", "")},
                                   {"port", port_name}, {"direction", direction},
                                   {"nets", nets_of_port}});
                if (direction == "output") {
                    for (const auto& net_name : nets_of_port) {
                        instances_per_net[net_name.get<std::string>()].push_back(
                            instance.value("name", ""));
                    }
                }
            }
        }
        Json hazards = Json::array();
        for (const auto& entry : instances_per_net) {
            const auto local_hit = local.find(std::string());
            (void)local_hit;
            // Hazards are matched by net name; the local driver table is keyed by id,
            // so translate once through the nets table.
            std::string net_id;
            for (const auto& net : nets_table) {
                if (net.value("parent", "") != def_id) continue;
                if (net.value("name", "") != entry.first) continue;
                net_id = net.value("id", "");
                break;
            }
            const auto hit = net_id.empty() ? local.end() : local.find(net_id);
            if (hit == local.end() || hit->second.empty()) continue;
            hazards.push_back({{"net", entry.first},
                               {"detail", "the net is driven by a submodule output and "
                                          "by a local cell: a cross-hierarchy "
                                          "multi-driver"},
                               {"instances", entry.second}, {"cells", hit->second}});
        }
        for (const auto& entry : instances_per_net) {
            nets.push_back({{"net", entry.first}, {"instances", entry.second}});
        }
        counts.cross_drivers += records.size();
        counts.hazards += hazards.size();
        report.push_back({{"definition", def_name}, {"cross_drivers", records},
                          {"nets", nets}, {"hazards", hazards}});
    }
    counts.refused = refused.size();
    return {{"schema", "sigflow.ir/cross-drivers/1"},
            {"ok", refused.empty()}, {"definitions", report},
            {"counts", {{"cross_drivers", counts.cross_drivers},
                        {"hazards", counts.hazards},
                        {"refused_instances", counts.refused}}},
            {"refused", refused},
            {"limits", {{"names", "a net belongs to one definition: names are never "
                                  "compared across definitions"},
                        {"inout", "inout ports are reported but not counted as drivers"},
                        {"blackbox", "an instance of a module missing from the graph "
                                     "is refused, not guessed"}}}};
}

}  // namespace sigflow::graph_edit
