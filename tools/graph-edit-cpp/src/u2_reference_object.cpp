#include "graph_edit/u2_reference_object.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_registry.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kObjectRefSchema}, {"ok", false},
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

std::string ObjectId(const std::string& kind, const std::string& parent,
                     const std::string& name) {
    const Json payload = {{"kind", kind}, {"parent", parent}, {"name", name}};
    return sigflow::sync::Sha256Hex(payload.dump()).substr(0, 32);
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

const Json* FindConnection(const Json& graph, const std::string& parent,
                           const std::string& owner, const std::string& pin) {
    // Iterate the stored array by reference: value() returns a temporary, and a pointer
    // into it dangles the moment the expression ends.
    static const Json kEmpty = Json::array();
    const Json& connections =
        graph.contains("connections") ? graph.at("connections") : kEmpty;
    for (const auto& conn : connections) {
        if (!conn.is_object()) continue;
        if (conn.value("parent", "") != parent) continue;
        if (conn.value("owner", "") != owner) continue;
        if (conn.value("pin", "") != pin) continue;
        return &conn;
    }
    return nullptr;
}

std::string OwnerType(const Json& graph, const std::string& owner) {
    for (const char* table : {"cells", "instances", "ports"}) {
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            if (item.value("id", "") != owner) continue;
            if (std::string(table) == "cells") return item.value("cell_type", "");
            if (std::string(table) == "ports") return "port";
            return "instance";
        }
    }
    return "";
}

std::string OwnerName(const Json& graph, const std::string& owner) {
    for (const char* table : {"cells", "instances", "ports"}) {
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            if (item.value("id", "") == owner) return item.value("name", owner);
        }
    }
    return owner;
}

}  // namespace

Json ObjectBitRange(const Json& graph, const std::string& kind, const std::string& name) {
    if (kind != "pin" && kind != "connection") {
        return {{"schema", kObjectRefSchema},
                {"ok", true},
                {"applies", false},
                {"note", "an " + kind + " covers no bits of its own"}};
    }
    std::string owner = name, pin = name;
    if (kind == "pin") {
        const auto dot = name.rfind('.');
        if (dot == std::string::npos) {
            return Refusal("ref.bad_pin_name", "a pin reference is '<owner>.<pin>'");
        }
        owner = name.substr(0, dot);
        pin = name.substr(dot + 1);
        // Connections name their owner by id; a caller may use the display name.
        if (OwnerType(graph, owner).empty()) {
            for (const char* table : {"instances", "cells", "ports"}) {
                for (const auto& item : graph.value(table, Json::array())) {
                    if (!item.is_object()) continue;
                    if (item.value("name", "") != owner) continue;
                    owner = item.value("id", owner);
                }
            }
        }
    }
    Json found;
    int matches = 0;
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (!conn.is_object()) continue;
        if (kind == "connection") {
            if (conn.value("id", "") != name) continue;
        } else {
            if (conn.value("owner", "") != owner || conn.value("pin", "") != pin) continue;
        }
        found = conn;
        ++matches;
    }
    if (matches == 0) return Refusal("ref.unknown_object", "no such " + kind + ": " + name);
    if (matches > 1) {
        return Refusal("ref.ambiguous_name",
                       "several objects share that name; use the connection id");
    }
    Json bits = found.value("bits", Json::array());
    // Some graphs describe the covered bits as net ids and leave `bits` empty; the range
    // is the same fact either way.
    if (bits.empty()) bits = found.value("net_ids", Json::array());
    // json_bits_fix: a bit list can hold integers (bit ids) or strings (net ids); both
    // describe one covered bit each, and an empty list means "no bits" rather than
    // "unknown".
    Json nets = Json::array();
    int width = 0;
    for (const auto& bit : bits) {
        ++width;
        nets.push_back(bit);
    }
    return {{"schema", kObjectRefSchema},
            {"ok", true},
            {"applies", true},
            {"kind", kind},
            {"name", name},
            {"pin", pin},
            {"direction", found.value("direction", "")},
            {"bit_range", {{"width", width}, {"bits", nets}}},
            {"local_bits", found.value("local_bits", Json::array())}};
}

Json BuildObjectReference(const Json& graph, const std::string& definition,
                          const std::string& kind, const std::string& name,
                          int revision) {
    static const std::set<std::string> kinds = {"instance", "pin", "connection", "port"};
    if (!kinds.count(kind)) {
        return Refusal("ref.bad_kind",
                       "kind must be one of instance, pin, connection, port");
    }
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("ref.unknown_definition", "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    std::string parent = def_id;
    std::string object;
    Json capability = Json::object();
    if (kind == "instance") {
        bool found = false;
        for (const auto& item : graph.value("instances", Json::array())) {
            if (item.value("id", "") == name || item.value("name", "") == name) {
                object = item.value("id", "");
                found = true;
            }
        }
        if (!found) return Refusal("ref.unknown_object", "no instance named " + name);
        capability = {{"editable", true},
                      {"note", "an instance is edited as a whole, not cell by cell"}};
    } else if (kind == "pin") {
        const auto dot = name.rfind('.');
        if (dot == std::string::npos) {
            return Refusal("ref.bad_pin_name", "a pin reference is '<owner>.<pin>'");
        }
        std::string owner = name.substr(0, dot);
        const std::string pin = name.substr(dot + 1);
        // The caller may name the owner by its display name; connections carry ids.
        if (OwnerType(graph, owner).empty()) {
            for (const char* table : {"instances", "cells", "ports"}) {
                for (const auto& item : graph.value(table, Json::array())) {
                    if (!item.is_object()) continue;
                    if (item.value("name", "") != owner) continue;
                    owner = item.value("id", owner);
                    break;
                }
            }
        }
        object = ObjectId("pin", parent, name);
        // The capability comes from the registry, which is the only place that knows
        // whether this owner's cells may be edited at all.
        const std::string type = OwnerType(graph, owner);
        if (type == "instance" || type == "port") {
            // An instance pin belongs to an instance, which is edited as a whole; the
            // registry only speaks about cells.
            capability = {{"owner_kind", type},
                          {"editable", true},
                          {"opaque", false},
                          {"note", "the owner is edited as a whole, not pin by pin"}};
        } else {
            const Json entry = LookupCell(type);
            capability = {{"cell_type", type},
                          {"family", entry.value("family", "")},
                          {"editable", entry.value("editable", false)},
                          {"opaque", entry.value("opaque", false)}};
        }
        if (const Json* conn = FindConnection(graph, parent, owner, pin)) {
            capability["direction"] = conn->value("direction", "");
        }
    } else if (kind == "connection") {
        bool found = false;
        for (const auto& item : graph.value("connections", Json::array())) {
            if (item.value("id", "") == name) {
                object = name;
                parent = item.value("parent", parent);
                found = true;
            }
        }
        if (!found) return Refusal("ref.unknown_object", "no connection with id " + name);
        capability = {{"editable", true}, {"note", "a connection is rewired, not edited"}};
    } else {
        bool found = false;
        for (const auto& item : graph.value("ports", Json::array())) {
            if (item.value("name", "") == name || item.value("id", "") == name) {
                object = item.value("id", "");
                found = true;
            }
        }
        if (!found) return Refusal("ref.unknown_object", "no port named " + name);
        capability = {{"editable", true}, {"note", "a port edit changes the interface"}};
    }
    const Json range = ObjectBitRange(graph, kind, name);
    Json reference = {{"schema", kObjectRefSchema},
                      {"ok", true},
                      {"kind", kind},
                      {"parent", parent},
                      {"definition", parent},
                      {"object_id", object},
                      {"name", name},
                      {"owner_name",
                       kind == "pin"
                           ? OwnerName(graph, name.substr(0, name.rfind('.')))
                           : name},
                      {"draft_revision", revision},
                      {"capability", capability},
                      {"identity", {{"stable", true},
                                    {"note", "the id is derived from kind, parent and "
                                             "name, so it survives a re-synthesis that "
                                             "keeps the same objects"}}}};
    if (range.value("applies", false)) reference["bit_range"] = range["bit_range"];
    return reference;
}

}  // namespace sigflow::graph_edit
