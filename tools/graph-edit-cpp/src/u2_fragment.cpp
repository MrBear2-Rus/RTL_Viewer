#include "graph_edit/u2_fragment.h"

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

struct Object {
    std::string id;
    std::string name;
    std::string kind;      // instance | cell
    std::string type;      // module_ref or cell_type
};

std::string ResolveObject(const Json& graph, const std::string& def_id,
                          const std::string& key, Object* out) {
    for (const auto& table : {std::string("instances"), std::string("cells")}) {
        if (!graph.contains(table) || !graph[table].is_array()) continue;
        for (const auto& item : graph[table]) {
            if (!item.is_object()) continue;
            if (item.value("parent", "") != def_id) continue;
            if (item.value("name", "") != key && item.value("id", "") != key) continue;
            out->id = item.value("id", "");
            out->name = item.value("name", "");
            out->kind = table == "instances" ? "instance" : "cell";
            out->type = table == "instances" ? item.value("module_ref", "")
                                            : item.value("cell_type", "");
            return out->kind;
        }
    }
    return std::string();
}

std::string NetName(const Json& graph, const std::string& net_id) {
    if (!graph.contains("nets") || !graph["nets"].is_array()) return net_id;
    for (const auto& net : graph["nets"]) {
        if (!net.is_object()) continue;
        if (net.value("id", "") == net_id) return net.value("name", net_id);
    }
    return net_id;
}

}  // namespace

Json ExtractFragmentBoundary(const Json& graph, const std::string& definition,
                             const std::vector<std::string>& selection) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("fragment.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    if (selection.empty()) {
        return Refusal("fragment.empty_selection", "the selection is empty");
    }
    std::vector<Object> objects;
    std::set<std::string> selected_ids;
    for (const auto& key : selection) {
        Object object;
        const std::string kind = ResolveObject(graph, def_id, key, &object);
        if (kind.empty()) {
            return Refusal("fragment.unknown_object",
                           "no instance or cell named " + key + " in " + definition,
                           key);
        }
        if (kind == "cell") {
            return Refusal("fragment.cell_unsupported",
                           object.name + " is a synthesized cell: it has no source "
                           "statement to copy, so a cell is not a fragment unit",
                           object.name);
        }
        objects.push_back(object);
        selected_ids.insert(object.id);
    }

    // Per-net drivers and loaders, restricted to this definition.
    std::map<std::string, std::set<std::string>> drivers;
    std::map<std::string, std::set<std::string>> loaders;
    std::map<std::string, int> directions;
    // A *port's* direction is its declared direction, which is inverted relative to
    // data flow: an `input` port carries the value into the module (it drives the
    // net), and an `output` port reads the net.  A cell/instance pin follows the
    // usual convention (`output` drives, `input` loads).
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
            directions[net_id] = 1;
        }
    }

    Json internal = Json::array();
    Json boundary_inputs = Json::array();
    Json boundary_outputs = Json::array();
    Json undriven = Json::array();
    Json unknown = Json::array();
    std::set<std::string> seen;
    for (const auto& entry : directions) {
        const std::string net_id = entry.first;
        const auto& net_drivers = drivers[net_id];
        const auto& net_loaders = loaders[net_id];
        bool driven_inside = false;
        bool driven_outside = false;
        for (const auto& owner : net_drivers) {
            if (selected_ids.count(owner)) driven_inside = true;
            else driven_outside = true;
        }
        bool read_inside = false;
        bool read_outside = false;
        for (const auto& owner : net_loaders) {
            if (selected_ids.count(owner)) read_inside = true;
            else read_outside = true;
        }
        const std::string name = NetName(graph, net_id);
        if (!driven_inside && !driven_outside) {
            if (read_inside || read_outside) {
                undriven.push_back({{"net", name}, {"id", net_id}});
            }
            continue;
        }
        if (driven_inside && !driven_outside && read_inside && !read_outside) {
            internal.push_back({{"net", name}, {"id", net_id}});
            continue;
        }
        if (!driven_inside && driven_outside && read_inside) {
            std::vector<std::string> sources;
            for (const auto& owner : net_drivers) {
                if (!selected_ids.count(owner)) sources.push_back(owner);
            }
            boundary_inputs.push_back({{"net", name}, {"id", net_id},
                                       {"drivers", sources}});
            continue;
        }
        if (driven_inside && read_outside) {
            std::vector<std::string> consumers;
            for (const auto& owner : net_loaders) {
                if (!selected_ids.count(owner)) consumers.push_back(owner);
            }
            boundary_outputs.push_back({{"net", name}, {"id", net_id},
                                        {"consumers", consumers}});
            continue;
        }
        unknown.push_back({{"net", name}, {"id", net_id},
                           {"driven_inside", driven_inside},
                           {"driven_outside", driven_outside},
                           {"read_inside", read_inside},
                           {"read_outside", read_outside}});
    }
    auto by_name = [](const Json& left, const Json& right) {
        return left.value("net", "") < right.value("net", "");
    };
    std::sort(internal.begin(), internal.end(), by_name);
    std::sort(boundary_inputs.begin(), boundary_inputs.end(), by_name);
    std::sort(boundary_outputs.begin(), boundary_outputs.end(), by_name);
    std::sort(undriven.begin(), undriven.end(), by_name);
    std::sort(unknown.begin(), unknown.end(), by_name);

    std::sort(objects.begin(), objects.end(),
              [](const Object& left, const Object& right) {
                  return left.name < right.name;
              });
    Json members = Json::array();
    for (const auto& object : objects) {
        members.push_back({{"kind", object.kind}, {"name", object.name},
                           {"type", object.type}, {"id", object.id}});
    }
    Json ports = Json::array();
    for (const auto& item : boundary_inputs) {
        ports.push_back({{"name", item.value("net", "")}, {"direction", "input"}});
    }
    for (const auto& item : boundary_outputs) {
        ports.push_back({{"name", item.value("net", "")}, {"direction", "output"}});
    }
    return {{"ok", true},
            {"schema", "sigflow.ir/fragment-boundary/1"},
            {"definition", def->value("name", "")},
            {"members", members},
            {"internal", internal},
            {"boundary_inputs", boundary_inputs},
            {"boundary_outputs", boundary_outputs},
            {"ports", ports},
            {"undriven", undriven},
            {"unknown", unknown},
            {"counts", {{"members", members.size()},
                        {"internal", internal.size()},
                        {"inputs", boundary_inputs.size()},
                        {"outputs", boundary_outputs.size()},
                        {"undriven", undriven.size()},
                        {"unknown", unknown.size()}}}};
}

std::string FragmentDigest(const Json& fragment) {
    Json payload = fragment;
    payload.erase("digest");
    return sigflow::sync::Sha256Hex(payload.dump());
}

}  // namespace sigflow::graph_edit
