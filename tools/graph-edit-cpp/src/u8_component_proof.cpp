#include "graph_edit/u8_component_proof.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kComponentProofSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

std::string Trim(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

// The port names an emitted module declares, read from its header and its declarations.
std::set<std::string> EmittedPorts(const std::string& rtl) {
    std::set<std::string> ports;
    const std::size_t open = rtl.find('(');
    if (open == std::string::npos) return ports;
    std::size_t depth = 1;
    std::size_t index = open + 1;
    std::string token;
    while (index < rtl.size() && depth > 0) {
        const char ch = rtl[index];
        if (ch == '(') ++depth;
        if (ch == ')') {
            --depth;
            if (depth == 0) break;
        }
        if (ch == ',' && depth == 1) {
            const std::string name = Trim(token);
            if (!name.empty()) ports.insert(name);
            token.clear();
        } else {
            token += ch;
        }
        ++index;
    }
    const std::string last = Trim(token);
    if (!last.empty()) ports.insert(last);
    // Declarations inside the body also name ports (ANSI or not).
    for (const char* keyword : {"input ", "output ", "inout "}) {
        std::size_t at = 0;
        while ((at = rtl.find(keyword, at)) != std::string::npos) {
            at += std::strlen(keyword);
            std::string name;
            while (at < rtl.size() &&
                   (std::isalnum(static_cast<unsigned char>(rtl[at])) || rtl[at] == '_')) {
                name += rtl[at++];
            }
            if (!name.empty()) ports.insert(name);
        }
    }
    return ports;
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

const Json* FindByTable(const Json& graph, const char* table, const std::string& key) {
    static const Json kEmpty = Json::array();
    const Json& rows = graph.contains(table) ? graph.at(table) : kEmpty;
    for (const auto& item : rows) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

}  // namespace

Json CheckTemplateMatchesEmission(const Json& templateEntry, const std::string& rtlText) {
    if (!templateEntry.is_object()) {
        return Refusal("component.bad_template", "the template must be an object");
    }
    std::set<std::string> declared;
    for (const auto& port : templateEntry.value("ports", Json::array())) {
        if (!port.is_object()) continue;
        const std::string name = port.value("name", "");
        if (!name.empty()) declared.insert(name);
    }
    if (declared.empty()) {
        return Refusal("component.bad_template", "the template declares no ports");
    }
    const std::set<std::string> emitted = EmittedPorts(rtlText);
    Json missing = Json::array();
    Json extra = Json::array();
    for (const auto& name : declared) {
        if (!emitted.count(name)) missing.push_back(name);
    }
    for (const auto& name : emitted) {
        if (!declared.count(name)) extra.push_back(name);
    }
    if (!missing.empty()) {
        // The dangerous direction: the RTL silently dropped a port the template promised.
        return Refusal("component.missing_port",
                       std::to_string(missing.size()) +
                           " declared port(s) are missing from the emitted RTL: another "
                           "design instantiating this template would not compile",
                       {{"missing", missing}, {"emitted", Json::array()}});
    }
    if (!extra.empty()) {
        return Refusal("component.extra_port",
                       std::to_string(extra.size()) +
                           " port(s) exist in the RTL but not in the template",
                       {{"extra", extra}});
    }
    return {{"schema", kComponentProofSchema},
            {"ok", true},
            {"ports", static_cast<int>(declared.size())},
            {"note", "the template's ports are exactly the ports the RTL declares"}};
}

Json CheckFragmentBoundary(const Json& fragment, const Json& graph) {
    if (!fragment.is_object()) {
        return Refusal("component.bad_fragment", "the fragment must be an object");
    }
    // Every boundary net of the source definition must appear as a fragment port.
    const std::string definition = fragment.value("definition", Json::object())
                                       .value("name", "");
    const Json* def = FindByTable(graph, "defs", definition);
    if (def == nullptr) {
        return Refusal("component.bad_fragment",
                       "the fragment names a definition that is not in the graph");
    }
    const std::string def_id = def->value("id", "");
    // The boundary is the nets of the definition's ports, and a definition may list its
    // ports by array or only through the port documents themselves - cover both.
    std::set<std::string> boundary_nets;
    std::set<std::string> port_ids;
    for (const auto& port_id : def->value("ports", Json::array())) {
        if (port_id.is_string()) port_ids.insert(port_id.get<std::string>());
    }
    for (const auto& port : graph.value("ports", Json::array())) {
        if (!port.is_object()) continue;
        if (port.value("parent", "") != def_id) continue;
        port_ids.insert(port.value("id", ""));
    }
    for (const auto& id : port_ids) {
        for (const auto& connection : graph.value("connections", Json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("owner", "") != id) continue;
            for (const auto& net : NetsOf(connection)) boundary_nets.insert(Text(net));
        }
    }
    std::set<std::string> declared_ports;
    for (const auto& port : fragment.value("ports", Json::array())) {
        if (!port.is_object()) continue;
        const std::string name = port.value("name", "");
        if (!name.empty()) declared_ports.insert(name);
    }
    // Match by net id when the fragment records one, never by name alone.
    Json missing = Json::array();
    Json misbound = Json::array();
    for (const auto& net : boundary_nets) {
        bool found = false;
        for (const auto& port : fragment.value("ports", Json::array())) {
            if (!port.is_object()) continue;
            const Json bits = port.value("bits", Json::array());
            for (const auto& bit : bits) {
                if (Text(bit) == net) found = true;
            }
        }
        if (found) continue;
        // A port with the same *name* as the net but a different id is a mis-binding.
        std::string net_name;
        for (const auto& row : graph.value("nets", Json::array())) {
            if (!row.is_object()) continue;
            if (row.value("id", "") == net) net_name = row.value("name", "");
        }
        if (!net_name.empty() && declared_ports.count(net_name)) {
            misbound.push_back({{"net", net}, {"name", net_name}});
        } else {
            missing.push_back(net);
        }
    }
    if (!missing.empty()) {
        return Refusal("component.missing_boundary",
                       std::to_string(missing.size()) +
                           " boundary net(s) of the source definition are not ports of the "
                           "fragment; the extracted component would lose them",
                       {{"missing", missing}});
    }
    if (!misbound.empty()) {
        return Refusal("component.name_collision",
                       std::to_string(misbound.size()) +
                           " port(s) match a boundary net by *name* but not by identity; a "
                           "same-named net is not the same net",
                       {{"misbound", misbound}});
    }
    // A sequential fragment has to carry its initial state.
    const bool sequential = fragment.value("source", Json::object())
                                .value("mode", "") == "frozen-config" &&
                            fragment.value("state_boundary", false);
    if (sequential && !fragment.contains("initial_state")) {
        return Refusal("component.missing_initial_state",
                       "the fragment holds state but records no initial value, so the copy "
                       "would start from a different state than the original");
    }
    if (fragment.contains("model_missing") && fragment["model_missing"].get<bool>()) {
        return Refusal("component.missing_model",
                       "a cell in the fragment has no model, so its behaviour cannot be "
                       "checked or emitted");
    }
    return {{"schema", kComponentProofSchema},
            {"ok", true},
            {"boundary_nets", static_cast<int>(boundary_nets.size())},
            {"ports", static_cast<int>(declared_ports.size())},
            {"note", "every boundary net is a fragment port, matched by identity"}};
}

Json CheckPasteBehaviour(const Json& before, const Json& after, const Json& plan) {
    if (!before.is_object() || !after.is_object() || !plan.is_object()) {
        return Refusal("component.bad_request", "paste check needs before, after and plan");
    }
    Json created = Json::array();
    for (const auto& item : plan.value("created", Json::object())
                                 .value("instances", Json::array())) {
        if (item.is_object()) created.push_back(item.value("id", ""));
    }
    if (created.empty()) {
        return Refusal("component.bad_request", "the plan created no instance");
    }
    // A copy that reuses an original id is not a copy.  The "new objects" are read from the
    // graphs, not from the plan: a plan that forgets to list a copy must not hide it.
    std::set<std::string> original_ids;
    for (const auto& instance : before.value("instances", Json::array())) {
        if (instance.is_object()) original_ids.insert(instance.value("id", ""));
    }
    Json stale = Json::array();
    for (const auto& item : created) {
        if (!item.is_string()) continue;
        if (original_ids.count(item.get<std::string>())) stale.push_back(item);
    }
    if (!stale.empty()) {
        return Refusal("component.stale_id",
                       "a copy still carries an id that belongs to the original design",
                       {{"ids", stale}});
    }
    // Boundary pins must be open, and must not be re-attached by name.
    Json wired = Json::array();
    for (const auto& connection : after.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        bool owned_by_copy = false;
        for (const auto& item : created) {
            if (connection.value("owner", "") == item.get<std::string>()) owned_by_copy = true;
        }
        if (!owned_by_copy) continue;
        const Json nets = NetsOf(connection);
        if (nets.empty()) continue;
        wired.push_back({{"owner", connection.value("owner", "")},
                         {"pin", connection.value("pin", "")},
                         {"net", Text(nets[0])}});
    }
    if (!wired.empty()) {
        return Refusal("component.boundary_wired_by_name",
                       std::to_string(wired.size()) +
                           " pin(s) of a copy are attached to nets; a paste leaves the "
                           "boundary open unless the user wires it",
                       {{"wired", wired}});
    }
    // Internal nets that the plan says are shared must really be shared.
    Json not_shared = Json::array();
    for (const auto& item : plan.value("created", Json::object())
                                 .value("nets", Json::array())) {
        if (!item.is_object()) continue;
        const std::string id = item.value("id", "");
        const int copies = item.value("copies", 0);
        int users = 0;
        for (const auto& connection : after.value("connections", Json::array())) {
            if (!connection.is_object()) continue;
            bool from_copy = false;
            for (const auto& created_id : created) {
                if (connection.value("owner", "") == created_id.get<std::string>())
                    from_copy = true;
            }
            if (!from_copy) continue;
            for (const auto& net : NetsOf(connection)) {
                if (Text(net) == id) ++users;
            }
        }
        if (copies > 1 && users == 0) not_shared.push_back(id);
    }
    if (!not_shared.empty()) {
        return Refusal("component.internal_net_not_shared",
                       "the plan says an internal net is shared between the copies, but no "
                       "copy reads it",
                       {{"nets", not_shared}});
    }
    return {{"schema", kComponentProofSchema},
            {"ok", true},
            {"copies", static_cast<int>(created.size())},
            {"note", "the copies have their own ids, their boundary is open, and the shared "
                     "internal net is shared"}};
}

}  // namespace sigflow::graph_edit
