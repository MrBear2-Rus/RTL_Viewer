#include "graph_edit/u2_query.h"

#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json refusal = {{"code", code}, {"message", message}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) refusal[item.key()] = item.value();
    }
    return {{"schema", kQuerySchema}, {"ok", false}, {"refusal", refusal}};
}

const std::vector<std::string>& Tables() {
    static const std::vector<std::string> tables = {"defs", "ports", "instances",
                                                    "cells", "nets"};
    return tables;
}

bool KindMatches(const std::string& requested, const std::string& table) {
    if (requested.empty()) return true;
    if (requested == "def") return table == "defs";
    if (requested == "port") return table == "ports";
    if (requested == "instance") return table == "instances";
    if (requested == "cell") return table == "cells";
    if (requested == "net") return table == "nets";
    return false;
}

std::string DefIdOf(const Json& graph, const std::string& definition) {
    for (const auto& item : graph.value("defs", Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == definition ||
            item.value("name", "") == definition) {
            return item.value("id", "");
        }
    }
    return std::string();
}

std::string DefNameOf(const Json& graph, const std::string& def_id) {
    for (const auto& item : graph.value("defs", Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == def_id) return item.value("name", "");
    }
    return std::string();
}

const Json* FindObject(const Json& graph, const std::string& table,
                       const std::string& id) {
    for (const auto& item : graph.value(table, Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == id) return &item;
    }
    return nullptr;
}

// An object's parent definition id (definitions are their own parent).
std::string ParentOf(const Json& graph, const std::string& table,
                     const Json& object) {
    if (table == "defs") return object.value("id", "");
    return object.value("parent", "");
}

}  // namespace

Json QueryObject(const Json& graph, const ObjectQuery& query) {
    if (query.id.empty() && query.name.empty()) {
        return Refusal("query.empty_query", "a query needs an id or a name");
    }
    if (query.id.empty() && !query.kind.empty() && !KindMatches(query.kind, "") &&
        query.kind != "def" && query.kind != "port" && query.kind != "instance" &&
        query.kind != "cell" && query.kind != "net") {
        return Refusal("query.unknown_kind", "'" + query.kind + "' is not a kind");
    }
    std::vector<Json> matches;
    for (const auto& table : Tables()) {
        if (!KindMatches(query.kind, table)) continue;
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            if (!query.id.empty()) {
                if (item.value("id", "") != query.id) continue;
            } else if (item.value("name", "") != query.name) {
                continue;
            }
            if (!query.definition.empty()) {
                const std::string def_id = DefIdOf(graph, query.definition);
                if (def_id.empty()) {
                    return Refusal("query.unknown_definition",
                                   "no definition named " + query.definition);
                }
                if (ParentOf(graph, table, item) != def_id) continue;
            }
            if (!query.instance.empty()) {
                // The object must belong to that instance: for a child object, its
                // module instance is its `parent`; for an instance, its own name.
                const std::string owner = item.value("name", "");
                const std::string instance = item.value("instance", "");
                if (table == "instances") {
                    if (owner != query.instance) continue;
                } else if (!instance.empty()) {
                    if (instance != query.instance) continue;
                }
            }
            if (!query.specialization.empty()) {
                const std::string spec = item.value("specialization", "");
                if (spec != query.specialization) continue;
            }
            matches.push_back(item);
        }
    }
    if (matches.empty()) {
        return Refusal("query.not_found",
                       "no object matches the query in the requested scope",
                       {{"scope", {{"kind", query.kind},
                                   {"name", query.name},
                                   {"id", query.id},
                                   {"definition", query.definition},
                                   {"instance", query.instance},
                                   {"specialization", query.specialization}}}});
    }
    if (matches.size() > 1) {
        // The candidates are returned so the caller can ask the user, not so a caller
        // can pick the first one.
        Json candidates = Json::array();
        for (const auto& item : matches) {
            candidates.push_back({{"id", item.value("id", "")},
                                  {"kind", item.value("kind", "")},
                                  {"name", item.value("name", "")},
                                  {"parent", item.value("parent", "")},
                                  {"specialization", item.value("specialization", "")}});
        }
        return Refusal("query.ambiguous",
                       std::to_string(matches.size()) +
                           " objects match; add a definition, instance or "
                           "specialisation to the query",
                       {{"candidates", candidates}});
    }
    const Json& object = matches.front();
    Json scope = ObjectScope(graph, object.value("id", ""));
    return {{"schema", kQuerySchema},
            {"ok", true},
            {"object", object},
            {"scope", scope},
            {"refusal", nullptr}};
}

Json ObjectScope(const Json& graph, const std::string& object_id) {
    for (const auto& table : Tables()) {
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            if (item.value("id", "") != object_id) continue;
            const std::string parent = ParentOf(graph, table, item);
            Json scope = {{"id", object_id},
                          {"kind", table == "defs" ? "def" : table.substr(0, table.size() - 1)},
                          {"name", item.value("name", "")},
                          {"parent", parent},
                          {"definition", parent},
                          {"definition_name", DefNameOf(graph, parent)},
                          {"specialization", item.value("specialization", "")},
                          {"layer", table == "defs" ? "definition" : "elaborated"}};
            if (table == "instances") {
                // Which definitions does this instance elaborate?
                Json children = Json::array();
                for (const auto& def : graph.value("defs", Json::array())) {
                    if (!def.is_object()) continue;
                    if (def.value("name", "") != item.value("module_ref", "")) continue;
                    children.push_back(def.value("id", ""));
                }
                scope["elaborates"] = children;
            }
            return scope;
        }
    }
    return {{"ok", false},
            {"refusal", {{"code", "query.not_found"},
                         {"message", "no object with id " + object_id}}}};
}

Json CrossLayerChain(const Json& graph, const std::string& object_id) {
    const Json scope = ObjectScope(graph, object_id);
    if (scope.contains("ok") && scope["ok"].is_boolean() && !scope["ok"].get<bool>()) {
        return scope;
    }
    const std::string parent = scope.value("parent", "");
    Json instances = Json::array();
    if (!parent.empty()) {
        const std::string parent_name = DefNameOf(graph, parent);
        for (const auto& instance : graph.value("instances", Json::array())) {
            if (!instance.is_object()) continue;
            if (instance.value("module_ref", "") != parent_name) continue;
            instances.push_back({{"id", instance.value("id", "")},
                                 {"name", instance.value("name", "")},
                                 {"parent", instance.value("parent", "")},
                                 {"specialization", instance.value("specialization", "")}});
        }
    }
    return {{"schema", kQuerySchema},
            {"ok", true},
            {"object", object_id},
            {"scope", scope},
            {"definition", parent},
            {"definition_name", DefNameOf(graph, parent)},
            {"instances", instances},
            {"counts", {{"instances", instances.size()}}},
            {"note", "an unambiguous query carries the definition, the instance and, "
                     "for a parameterised instance, the specialisation"}};
}

}  // namespace sigflow::graph_edit
