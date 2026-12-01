#include "graph_edit/u7_region.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kRegionSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json NetsOf(const Json& connection) {
    Json nets = Json::array();
    if (!connection.is_object()) return nets;
    for (const char* key : {"net_ids", "bits"}) {
        const auto found = connection.find(key);
        if (found == connection.end() || !found->is_array()) continue;
        for (const auto& item : *found) nets.push_back(item);
        if (!nets.empty()) break;
    }
    return nets;
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

bool IsOwnerKind(const Json& graph, const std::string& owner, const char* table) {
    for (const auto& item : graph.value(table, Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == owner) return true;
    }
    return false;
}

}  // namespace

Json PlanRegionRegeneration(const Json& graph, const std::string& definition,
                            const std::vector<std::string>& seeds,
                            const std::string& kind) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("region.unknown_definition",
                       "no definition named " + definition);
    }
    if (seeds.empty()) {
        return Refusal("region.empty_seeds",
                       "a region needs at least one object to regenerate");
    }
    const std::string def_id = def->value("id", "");

    // Owners of this definition, so an id from another definition cannot sneak in.
    std::set<std::string> owners;
    for (const char* table : {"instances", "cells", "ports"}) {
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            if (item.value("parent", "") != def_id) continue;
            owners.insert(item.value("id", ""));
        }
    }
    std::set<std::string> region;
    for (const auto& seed : seeds) {
        if (!owners.count(seed)) {
            return Refusal("region.unknown_seed",
                           "the object " + seed + " is not in " + definition);
        }
        region.insert(seed);
    }

    // Ports of the definition are boundaries by definition: the region never spans them.
    std::set<std::string> port_owners;
    for (const auto& id : def->value("ports", Json::array())) {
        if (id.is_string()) port_owners.insert(id.get<std::string>());
    }

    // index: net -> owners touching it (both directions), and which side.
    std::map<std::string, std::vector<std::string>> owners_of_net;
    std::map<std::string, std::vector<std::string>> drivers_of_net;
    std::map<std::string, std::vector<std::string>> loaders_of_net;
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        const std::string owner = connection.value("owner", "");
        if (!owners.count(owner)) continue;
        const bool driving = connection.value("direction", "") == "output";
        for (const auto& net : NetsOf(connection)) {
            const std::string net_id = Text(net);
            if (net_id.empty()) continue;
            owners_of_net[net_id].push_back(owner);
            if (driving) drivers_of_net[net_id].push_back(owner);
            else loaders_of_net[net_id].push_back(owner);
        }
    }

    // Grow the region through every net that connects members, until it stops growing.
    // Ports are the only hard boundary: they are never regenerated, so a net they touch is
    // recorded as a boundary net instead of pulling the port in.
    std::set<std::string> inside_nets;
    std::set<std::string> boundary_nets;
    bool shared_branch = false;
    bool grew = true;
    while (grew) {
        grew = false;
        for (const auto& item : owners_of_net) {
            const std::string& net = item.first;
            const std::vector<std::string>& touching = item.second;
            bool any_inside = false;
            for (const auto& owner : touching) {
                if (region.count(owner)) any_inside = true;
            }
            if (!any_inside) continue;
            for (const auto& owner : touching) {
                if (region.count(owner)) continue;
                if (port_owners.count(owner)) {
                    // A port is a boundary: the net stays, the port does not join.
                    boundary_nets.insert(net);
                    continue;
                }
                region.insert(owner);
                grew = true;
            }
        }
    }
    // Internal nets are the ones every owner of which is inside the region.
    for (const auto& item : owners_of_net) {
        bool all_inside = true;
        for (const auto& owner : item.second) {
            if (!region.count(owner)) all_inside = false;
        }
        if (all_inside) inside_nets.insert(item.first);
        else boundary_nets.insert(item.first);
    }

    // A shared branch is a cell whose output feeds several use sites inside the region:
    // regenerating one use site without the others would change them all.
    Json branch_report = Json::array();
    for (const auto& item : drivers_of_net) {
        const std::string& net = item.first;
        if (!inside_nets.count(net)) continue;
        const auto loaders = loaders_of_net.find(net);
        if (loaders == loaders_of_net.end()) continue;
        std::set<std::string> distinct(loaders->second.begin(), loaders->second.end());
        if (distinct.size() < 2) continue;
        shared_branch = true;
        Json siblings = Json::array();
        for (const auto& owner : distinct) siblings.push_back(owner);
        branch_report.push_back({{"cell", item.second.empty() ? std::string() : item.second.front()},
                                 {"net", net},
                                 {"use_sites", siblings}});
    }

    // External use points for each boundary net: every owner outside the region.
    Json boundary = Json::array();
    Json external = Json::array();
    for (const auto& net : boundary_nets) {
        Json outside = Json::array();
        const auto found = owners_of_net.find(net);
        if (found != owners_of_net.end()) {
            for (const auto& owner : found->second) {
                if (region.count(owner)) continue;
                outside.push_back(owner);
                external.push_back({{"net", net}, {"owner", owner}});
            }
        }
        boundary.push_back({{"net", net},
                            {"is_port", port_owners.count(net) != 0},
                            {"outside_use", outside}});
    }

    Json seed_list = Json::array();
    for (const auto& seed : seeds) seed_list.push_back(seed);
    Json region_list = Json::array();
    for (const auto& id : region) region_list.push_back(id);
    Json inside_list = Json::array();
    for (const auto& net : inside_nets) inside_list.push_back(net);
    Json boundary_list = Json::array();
    for (const auto& net : boundary_nets) boundary_list.push_back(net);

    const std::string note =
        shared_branch
            ? std::string("the region contains a shared branch; regenerating one use site "
                          "alone would change its siblings, so they are inside the region")
            : std::string("the region is the smallest closed set around the seeds");
    return {{"schema", kRegionSchema},
            {"ok", true},
            {"definition", def->value("name", "")},
            {"kind", kind},
            {"seeds", seed_list},
            {"objects", region_list},
            {"internal_nets", inside_list},
            {"boundary_nets", boundary_list},
            {"boundary", boundary},
            {"external_use", external},
            {"shared_branch", shared_branch},
            {"branches", branch_report},
            {"counts", {{"objects", region_list.size()},
                        {"internal", inside_list.size()},
                        {"boundary", boundary_list.size()},
                        {"external_use", external.size()}}},
            {"note", note}};
}

Json RegionNames(const Json& region, const std::vector<std::string>& taken,
                 const std::string& prefix) {
    if (!region.is_object() || !region.contains("objects")) {
        return Refusal("region.bad_region", "the region has no objects list");
    }
    std::set<std::string> used(taken.begin(), taken.end());
    // Names already inside the region count as taken too.
    for (const auto& item : region.value("objects", Json::array())) {
        if (item.is_string()) used.insert(item.get<std::string>());
    }
    Json names = Json::array();
    const int wanted = static_cast<int>(region["objects"].size());
    int counter = 1;
    while (static_cast<int>(names.size()) < wanted) {
        const std::string candidate = prefix + std::to_string(counter++);
        if (used.count(candidate)) continue;
        used.insert(candidate);
        names.push_back(candidate);
    }
    return {{"schema", kRegionSchema},
            {"ok", true},
            {"prefix", prefix},
            {"names", names},
            {"counts", {{"names", names.size()}, {"taken", taken.size()}}},
            {"note", "every generated name avoids the taken set, so a regeneration cannot "
                     "merge two signals by accident"}};
}

Json VerifyRegionClosed(const Json& graph, const Json& region) {
    if (!region.is_object() || !region.contains("objects")) {
        return Refusal("region.bad_region", "the region has no objects list");
    }
    std::set<std::string> inside;
    for (const auto& item : region["objects"]) {
        if (item.is_string()) inside.insert(item.get<std::string>());
    }
    std::set<std::string> boundary;
    for (const auto& item : region.value("boundary_nets", Json::array())) {
        if (item.is_string()) boundary.insert(item.get<std::string>());
    }
    const Json* def = FindDef(graph, region.value("definition", ""));
    const std::string def_id = def == nullptr ? std::string() : def->value("id", "");

    Json leaks = Json::array();
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (def_id.empty() || connection.value("parent", "") != def_id) continue;
        const std::string owner = connection.value("owner", "");
        if (!inside.count(owner)) continue;
        for (const auto& net : NetsOf(connection)) {
            const std::string net_id = Text(net);
            if (net_id.empty() || boundary.count(net_id)) continue;
            // The net is not a boundary: every other owner on it must be inside.
            for (const auto& other : graph.value("connections", Json::array())) {
                if (!other.is_object()) continue;
                if (other.value("parent", "") != def_id) continue;
                bool shares = false;
                for (const auto& other_net : NetsOf(other)) {
                    if (Text(other_net) == net_id) shares = true;
                }
                if (!shares) continue;
                const std::string other_owner = other.value("owner", "");
                if (inside.count(other_owner)) continue;
                leaks.push_back({{"net", net_id}, {"inside", owner},
                                 {"outside", other_owner}});
            }
        }
    }
    return {{"schema", kRegionSchema},
            {"ok", leaks.empty()},
            {"closed", leaks.empty()},
            {"leaks", leaks},
            {"note", leaks.empty()
                         ? "every net either stays inside the region or is a declared boundary"
                         : "a net leaves the region without being declared a boundary"}};
}

}  // namespace sigflow::graph_edit
