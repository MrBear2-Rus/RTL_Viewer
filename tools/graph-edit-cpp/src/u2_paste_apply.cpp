#include "graph_edit/u2_paste_apply.h"

#include <algorithm>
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
    return {{"schema", kPasteApplySchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

std::string ObjectId(const std::string& kind, const std::string& def_name,
                     const std::string& name) {
    const Json payload = {{"kind", kind}, {"def", def_name}, {"name", name}};
    return sigflow::sync::Sha256Hex(payload.dump()).substr(0, 32);
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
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

}  // namespace

Json ApplyPaste(const Json& graph, const Json& plan) {
    if (!plan.is_object() || !plan.value("ok", false)) {
        return Refusal("paste.plan_invalid", "the paste plan is not a successful plan");
    }
    const std::string definition = plan.value("definition", "");
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("paste.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    const std::string def_name = def->value("name", "");
    const Json copies = plan.value("copies", Json::array());
    if (copies.empty()) {
        return Refusal("paste.plan_invalid", "the plan copies nothing");
    }

    Json next = graph;
    Json created_instances = Json::array();
    int created_conns = 0;
    std::map<std::string, std::string> new_id_of;   // old name -> new instance id
    std::set<std::string> taken_ids;
    for (const auto& instance : next.value("instances", Json::array())) {
        if (instance.is_object()) taken_ids.insert(instance.value("id", ""));
    }
    for (const auto& copy : copies) {
        const std::string from = copy.value("from", "");
        const std::string to = copy.value("to", "");
        const std::string module_ref = copy.value("module", "");
        if (from.empty() || to.empty()) {
            return Refusal("paste.plan_invalid",
                           "a copy entry needs both a source and a destination name");
        }
        const std::string id = ObjectId("instance", def_name, to);
        if (!taken_ids.insert(id).second) {
            return Refusal("paste.duplicate_identity",
                           "the copy's id " + id + " already exists");
        }
        new_id_of[from] = id;
        next["instances"].push_back({{"id", id},
                                     {"name", to},
                                     {"parent", def_id},
                                     {"module_ref", module_ref},
                                     {"copied_from", from}});
        // A definition lists its own instances; without this the layout and the pin
        // enumeration never see the copy, so it exists in the graph and nowhere on screen.
        for (auto& definition : next["defs"]) {
            if (!definition.is_object()) continue;
            if (definition.value("id", "") != def_id) continue;
            definition["instances"].push_back(id);
        }
        // The copy needs one connection per port, or it has no pins to wire: a pin only
        // exists as a connection document, and the canvas draws what it finds there.
        for (const auto& module_def : next.value("defs", Json::array())) {
            if (!module_def.is_object()) continue;
            if (module_def.value("name", "") != module_ref &&
                module_def.value("id", "") != module_ref) continue;
            for (const auto& port_id : module_def.value("ports", Json::array())) {
                if (!port_id.is_string()) continue;
                for (const auto& port : next.value("ports", Json::array())) {
                    if (!port.is_object()) continue;
                    if (port.value("id", "") != port_id.get<std::string>()) continue;
                    const std::string conn_id =
                        ObjectId("conn", def_name, to + "." + Text(port.value("name", "")));
                    if (taken_ids.count(conn_id)) continue;
                    taken_ids.insert(conn_id);
                    next["connections"].push_back(
                        {{"id", conn_id},
                         {"parent", def_id},
                         {"owner", id},
                         {"pin", port.value("name", "")},
                         {"direction", port.value("direction", "input")},
                         {"net_ids", Json::array()},
                         {"bits", Json::array()},
                         {"expr", ""},
                         {"bit_range",
                          {{"msb", 0}, {"lsb", 0}, {"width", 0}, {"direction", "single"}}}});
                    ++created_conns;
                }
            }
        }
        created_instances.push_back({{"id", id}, {"name", to}, {"from", from}});
    }

    // Internal nets are shared between the copies: the plan already decided that one
    // net covers all of them, so a single net per shared entry is created here.
    Json shared_nets = Json::array();
    std::map<std::string, std::string> new_net_of;    // old net name -> new net id
    for (const auto& shared : plan["nets"].value("shared", Json::array())) {
        const std::string net_name = shared.value("net", "");
        if (net_name.empty()) continue;
        const std::string id = ObjectId("net", def_name, net_name + "_paste");
        if (!taken_ids.insert(id).second) continue;
        next["nets"].push_back({{"id", id},
                                {"name", net_name + "_paste"},
                                {"parent", def_id},
                                {"width", 1},
                                {"hide_name", false},
                                {"paste_shared", true}});
        new_net_of[net_name] = id;
        shared_nets.push_back({{"id", id}, {"name", net_name + "_paste"},
                               {"copies", shared.value("copies", 1)}});
    }

    // Boundary pins stay unconnected: the copy must not be wired back to the original
    // design just because a net there has the same name.
    Json unconnected = Json::array();
    for (const auto& boundary : plan["nets"].value("boundary", Json::array())) {
        const std::string direction = boundary.value("direction", "");
        if (direction != "input") continue;
        for (const auto& copy : copies) {
            unconnected.push_back({{"instance", copy.value("to", "")},
                                   {"net", boundary.value("net", "")},
                                   {"reason", "boundary input: not reconnected by name"}});
        }
    }

    // The copies keep their relative layout offset as a hint the caller applies to the
    // layout document; the graph itself carries no coordinates.
    const Json offset = plan.value("layout", Json::object()).value("offset", Json::object());
    return {{"schema", kPasteApplySchema},
            {"ok", true},
            {"graph", next},
            {"created", {{"instances", created_instances}, {"nets", shared_nets}}},
            {"unconnected", unconnected},
            {"counts", {{"instances", created_instances.size()},
                        {"shared_nets", shared_nets.size()},
                        {"unconnected", unconnected.size()},
                        {"pin_connections", created_conns}}},
            {"offset", offset},
            {"undo_steps", 1},
            {"note", "the whole paste is one undo step; a copy is a new object and its "
                     "boundary pins are left for the user to wire"},
            {"refusal", nullptr}};
}

}  // namespace sigflow::graph_edit
