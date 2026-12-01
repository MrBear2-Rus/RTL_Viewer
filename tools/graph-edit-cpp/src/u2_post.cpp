#include "graph_edit/u2_post.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// Resolve a name or id to the object's id, honouring the definition when given.
std::string Resolve(const Json& graph, const std::string& table,
                    const std::string& key, const std::string& parent = "") {
    if (!graph.contains(table) || !graph[table].is_array()) return std::string();
    for (const auto& item : graph[table]) {
        if (!item.is_object()) continue;
        if (!parent.empty() && item.value("parent", "") != parent) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) {
            return item.value("id", "");
        }
    }
    return std::string();
}

const Json* FindConnection(const Json& graph, const std::string& owner_id,
                           const std::string& pin) {
    if (!graph.contains("connections") || !graph["connections"].is_array()) {
        return nullptr;
    }
    for (const auto& conn : graph["connections"]) {
        if (!conn.is_object()) continue;
        if (conn.value("owner", "") != owner_id) continue;
        if (conn.value("pin", "") != pin) continue;
        return &conn;
    }
    return nullptr;
}

Json Failure(const std::string& code, const std::string& detail) {
    return {{"ok", false}, {"code", code}, {"detail", detail}};
}

// The C++ graph document names connection endpoints `net_ids`; the Python model
// calls the same thing `bits`.  Both are accepted so one check serves both dialects.
const Json& ConnectionBits(const Json& connection) {
    static const Json empty = Json::array();
    if (!connection.is_object()) return empty;
    for (const char* key : {"net_ids", "bits"}) {
        const auto found = connection.find(key);
        if (found != connection.end() && found->is_array() && !found->empty()) {
            return *found;
        }
    }
    return empty;
}

std::set<std::string> BitsOf(const Json& connection) {
    std::set<std::string> bits;
    for (const auto& bit : ConnectionBits(connection)) bits.insert(Text(bit));
    return bits;
}

}  // namespace

Json PinBits(const Json& graph, const std::string& owner, const std::string& pin) {
    const std::string owner_id = Resolve(graph, "instances", owner);
    const std::string resolved =
        owner_id.empty() ? Resolve(graph, "ports", owner) : owner_id;
    const std::string final_id = resolved.empty() ? Resolve(graph, "cells", owner)
                                                  : resolved;
    if (final_id.empty()) return Json::array();
    const Json* conn = FindConnection(graph, final_id, pin);
    if (conn == nullptr) return Json::array();
    Json bits = Json::array();
    for (const auto& bit : ConnectionBits(*conn)) bits.push_back(bit);
    return bits;
}

Json CheckConnectApplied(const Json& graph, const std::string& owner,
                         const std::string& pin, const std::string& src_owner,
                         const std::string& src_pin) {
    const std::string src_bits_raw = PinBits(graph, src_owner, src_pin).dump();
    const Json src_bits = PinBits(graph, src_owner, src_pin);
    const Json dst_bits = PinBits(graph, owner, pin);
    if (dst_bits.empty()) {
        return Failure("post.connect_unapplied",
                       owner + "." + pin + " carries no bits in the candidate");
    }
    if (src_bits.empty()) {
        return Failure("post.source_missing",
                       src_owner + "." + src_pin + " carries no bits in the candidate");
    }
    std::set<std::string> source;
    for (const auto& bit : src_bits) source.insert(Text(bit));
    std::set<std::string> target;
    for (const auto& bit : dst_bits) target.insert(Text(bit));
    if (source != target) {
        (void)src_bits_raw;
        return Failure("post.connect_bits_differ",
                       owner + "." + pin + " does not carry the bits of " + src_owner +
                       "." + src_pin);
    }
    return {{"ok", true},
            {"detail", "the pin carries exactly the source bits"},
            {"bits", dst_bits}};
}

Json CheckDisconnectApplied(const Json& graph, const std::string& owner,
                            const std::string& pin) {
    const Json bits = PinBits(graph, owner, pin);
    if (!bits.empty()) {
        return Failure("post.disconnect_unapplied",
                       owner + "." + pin + " still carries bits");
    }
    return {{"ok", true}, {"detail", "the pin carries no bits"}};
}

Json CheckInstanceApplied(const Json& graph, const std::string& definition,
                          const std::string& instance, const std::string& module) {
    const std::string def_id = Resolve(graph, "defs", definition);
    if (def_id.empty()) {
        return Failure("post.unknown_definition", "no definition named " + definition);
    }
    if (!graph.contains("instances") || !graph["instances"].is_array()) {
        return Failure("post.instance_missing", "the graph has no instances table");
    }
    for (const auto& item : graph["instances"]) {
        if (!item.is_object()) continue;
        if (item.value("parent", "") != def_id) continue;
        if (item.value("name", "") != instance) continue;
        if (!module.empty() && item.value("module_ref", "") != module) {
            return Failure("post.instance_module_differs",
                           instance + " instantiates " +
                               item.value("module_ref", "") + ", not " + module);
        }
        return {{"ok", true},
                {"detail", instance + " exists in " + definition},
                {"module", item.value("module_ref", "")}};
    }
    return Failure("post.instance_missing",
                   "no instance named " + instance + " in " + definition);
}

Json CheckPortApplied(const Json& graph, const std::string& definition,
                      const std::string& port, bool present,
                      const std::string& direction, int width) {
    const std::string def_id = Resolve(graph, "defs", definition);
    if (def_id.empty()) {
        return Failure("post.unknown_definition", "no definition named " + definition);
    }
    const Json* def = nullptr;
    for (const auto& item : graph["defs"]) {
        if (item.is_object() && item.value("id", "") == def_id) {
            def = &item;
            break;
        }
    }
    if (def == nullptr) return Failure("post.unknown_definition", definition);
    bool found = false;
    Json record = Json::object();
    for (const auto& port_id : def->value("ports", Json::array())) {
        for (const auto& item : graph.value("ports", Json::array())) {
            if (!item.is_object()) continue;
            if (item.value("id", "") != Text(port_id)) continue;
            if (item.value("name", "") != port) continue;
            found = true;
            record = item;
        }
    }
    if (present && !found) {
        return Failure("post.port_missing",
                       "port " + definition + "." + port + " is not declared");
    }
    if (!present && found) {
        return Failure("post.port_still_present",
                       "port " + definition + "." + port + " is still declared");
    }
    if (present && found) {
        if (!direction.empty() && record.value("direction", "") != direction) {
            return Failure("post.port_direction_differs",
                           port + " is " + record.value("direction", "") + ", not " +
                               direction);
        }
        if (width > 0 && record.value("width", 0) != width) {
            return Failure("post.port_width_differs",
                           port + " has width " + std::to_string(record.value("width", 0)) +
                               ", not " + std::to_string(width));
        }
        return {{"ok", true},
                {"detail", "the port exists with the declared shape"},
                {"direction", record.value("direction", "")},
                {"width", record.value("width", 0)}};
    }
    return {{"ok", true}, {"detail", "the port is absent as required"}};
}

}  // namespace sigflow::graph_edit
