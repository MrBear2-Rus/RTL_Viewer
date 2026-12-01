#include "graph_edit/u2_candidate.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

const std::vector<std::string> kTables = {"defs", "ports", "instances", "cells",
                                          "nets", "connections"};

// Synthesis telemetry: not design content.
const std::vector<std::string> kTelemetry = {"pass_observations",
                                             "transformation_events"};

std::string KeyOf(const Json& item) {
    if (!item.is_object()) return item.dump();
    if (item.contains("id")) return item["id"].is_string() ? item["id"].get<std::string>()
                                                           : item["id"].dump();
    if (item.contains("name")) return item["name"].dump();
    return item.dump();
}

Json SortedTable(const Json& table) {
    if (table.is_null()) return Json::array();
    if (!table.is_array()) return table;
    std::vector<Json> items(table.begin(), table.end());
    std::stable_sort(items.begin(), items.end(), [](const Json& left, const Json& right) {
        return KeyOf(left) < KeyOf(right);
    });
    Json out = Json::array();
    for (const auto& item : items) out.push_back(item);
    return out;
}

Json StripTelemetry(const Json& table) {
    if (!table.is_array()) return SortedTable(table);
    std::vector<Json> items;
    items.reserve(table.size());
    for (const auto& item : table) {
        if (!item.is_object()) {
            items.push_back(item);
            continue;
        }
        Json copy = item;
        for (const auto& key : kTelemetry) {
            if (copy.contains(key)) copy.erase(key);
        }
        items.push_back(copy);
    }
    // Order independence: the tables are sets of objects keyed by id/name.
    std::stable_sort(items.begin(), items.end(), [](const Json& left, const Json& right) {
        return KeyOf(left) < KeyOf(right);
    });
    Json out = Json::array();
    for (const auto& item : items) out.push_back(item);
    return out;
}

std::string ShortDigest(const Json& payload) {
    return sigflow::sync::Sha256Hex(payload.dump());
}

}  // namespace

Json StructuralPayload(const Json& graph) {
    Json payload = Json::object();
    payload["top"] = graph.value("top", "");
    for (const auto& table : kTables) {
        if (!graph.contains(table)) {
            payload[table] = Json::array();
            continue;
        }
        payload[table] = StripTelemetry(graph[table]);
    }
    return payload;
}

std::string StructuralDigest(const Json& graph) {
    return ShortDigest(StructuralPayload(graph));
}

Json CompareCandidateIr(const Json& candidate_graph, const Json& expected_graph) {
    const Json candidate = StructuralPayload(candidate_graph);
    const Json expected = StructuralPayload(expected_graph);
    const std::string candidate_digest = ShortDigest(candidate);
    const std::string expected_digest = ShortDigest(expected);
    Json result = {{"schema", "sigflow.ir/candidate-ir-comparison/1"},
                   {"expected_digest", expected_digest},
                   {"actual_digest", candidate_digest}};
    if (candidate_digest == expected_digest) {
        result["status"] = "match";
        result["reason"] = "re-elaborated candidate matches the edited IR";
        result["differences"] = Json::array();
        return result;
    }
    Json differences = Json::array();
    for (const auto& table : kTables) {
        const Json& before = expected[table];
        const Json& after = candidate[table];
        std::map<std::string, Json> before_by_key;
        std::map<std::string, Json> after_by_key;
        for (const auto& item : before) before_by_key[KeyOf(item)] = item;
        for (const auto& item : after) after_by_key[KeyOf(item)] = item;
        for (const auto& entry : before_by_key) {
            const auto found = after_by_key.find(entry.first);
            if (found == after_by_key.end()) {
                differences.push_back({{"table", table}, {"id", entry.first},
                                       {"kind", "missing_in_candidate"}});
            } else if (found->second != entry.second) {
                differences.push_back({{"table", table}, {"id", entry.first},
                                       {"kind", "changed"}});
            }
        }
        for (const auto& entry : after_by_key) {
            if (!before_by_key.count(entry.first)) {
                differences.push_back({{"table", table}, {"id", entry.first},
                                       {"kind", "extra_in_candidate"}});
            }
        }
    }
    result["status"] = "mismatch";
    result["reason"] = "the re-elaborated candidate differs from the edited IR";
    result["differences"] = differences;
    return result;
}


namespace {

std::string GroupTitle(const std::string& kind, const Json& fact) {
    const auto value = [&fact](const char* key) {
        if (!fact.is_object() || !fact.contains(key)) return std::string();
        const Json& item = fact[key];
        return item.is_string() ? item.get<std::string>() : item.dump();
    };
    if (kind == "connect") {
        return "connect " + value("src_name") + "." + value("src_pin") + " -> " +
               value("owner_name") + "." + value("pin");
    }
    if (kind == "disconnect") return "disconnect " + value("owner_name") + "." + value("pin");
    if (kind == "delete_instance") return "delete instance " + value("name");
    if (kind == "add_instance") {
        return "place instance " + value("name") + " (" + value("module_ref") + ")";
    }
    if (kind == "add_module") return "add module " + value("name");
    if (kind == "author_module") return "author module " + value("name");
    if (kind == "place_component") {
        return "place " + value("name") + " as " + value("instance_name") + " in " +
               value("def_name");
    }
    if (kind == "delete_module") return "delete module " + value("name");
    if (kind == "add_port") return "add port " + value("module") + "." + value("name");
    if (kind == "delete_port") return "delete port " + value("module") + "." + value("name");
    if (kind == "set_port") {
        return "change port " + value("module") + "." + value("name") + " to " +
               value("direction") + " [" + value("width") + "]";
    }
    if (kind == "set_param") {
        return "set " + value("name") + "." + value("param") + " = " + value("value");
    }
    if (kind == "replace_operator") {
        return "replace operator in " + value("name") + " (" + value("old_op") + " -> " +
               value("new_op") + ")";
    }
    if (kind == "rewire_use_site") {
        return "rewire " + value("cell") + "." + value("operand") + " -> " + value("signal");
    }
    if (kind == "split_definition") {
        return "split " + value("instance") + " into " + value("new_name");
    }
    return kind.empty() ? std::string("operation") : kind;
}

std::string FactText(const Json& fact, const char* key) {
    if (!fact.is_object() || !fact.contains(key)) return std::string();
    const Json& item = fact[key];
    return item.is_string() ? item.get<std::string>() : item.dump();
}

}  // namespace

Json ChangeGroups(const Json& draft) {
    Json groups = Json::array();
    std::map<std::string, std::string> created;   // object id -> group id
    for (const auto& op : draft.value("ops", Json::array())) {
        if (!op.is_object()) continue;
        const Json intent = op.value("intent", Json::object());
        const Json fact = op.value("effect", Json::object());
        const std::string kind = intent.value("kind", "");
        const std::string op_id = op.value("op_id", "");
        std::string group_id = intent.value("group", "");
        if (group_id.empty()) {
            const std::string suffix = op_id.size() > 8 ? op_id.substr(0, 8) : op_id;
            group_id = kind + ":" + suffix;
        }
        Json depends = Json::array();
        if (kind == "connect") {
            const Json args = intent.value("args", Json::object());
            for (const char* role : {"owner", "src_owner"}) {
                std::string ref;
                if (args.is_object() && args.contains(role)) {
                    const Json& value = args[role];
                    ref = value.is_string() ? value.get<std::string>() : value.dump();
                }
                const auto found = created.find(ref);
                if (found != created.end() && found->second != group_id) {
                    bool seen = false;
                    for (const auto& item : depends) {
                        if (item.get<std::string>() == found->second) seen = true;
                    }
                    if (!seen) depends.push_back(found->second);
                }
            }
        }
        Json affects = Json::array();
        if (kind == "delete_instance") {
            affects.push_back(FactText(fact, "name"));
        } else if (kind == "delete_port" || kind == "add_port" || kind == "set_port") {
            const std::string affected = FactText(fact, "affected");
            std::string current;
            for (const char character : affected) {
                if (character == ',') {
                    if (!current.empty()) affects.push_back(current);
                    current.clear();
                } else {
                    current.push_back(character);
                }
            }
            if (!current.empty()) affects.push_back(current);
        }
        std::string summary = FactText(fact, "summary");
        if (summary.empty()) summary = GroupTitle(kind, fact);
        groups.push_back({{"id", group_id},
                          {"title", GroupTitle(kind, fact)},
                          {"op_ids", Json::array({op_id})},
                          {"depends_on", depends},
                          {"summary", summary},
                          {"affects", affects}});
        for (const char* key : {"instance", "def", "cell", "port"}) {
            const std::string value = FactText(fact, key);
            if (!value.empty() && !created.count(value)) created[value] = group_id;
        }
    }
    return groups;
}

Json SelectedOps(const Json& draft, const std::vector<std::string>& selected) {
    if (selected.empty()) return draft.value("ops", Json::array());
    std::set<std::string> op_ids;
    for (const auto& group : ChangeGroups(draft)) {
        const std::string group_id = group.value("id", "");
        if (!std::count(selected.begin(), selected.end(), group_id)) continue;
        for (const auto& op_id : group.value("op_ids", Json::array())) {
            op_ids.insert(op_id.dump());
        }
    }
    Json ops = Json::array();
    for (const auto& op : draft.value("ops", Json::array())) {
        if (!op.is_object()) continue;
        if (op_ids.count(op.value("op_id", "").empty()
                             ? std::string()
                             : "\"" + op.value("op_id", "") + "\"")) {
            ops.push_back(op);
        }
    }
    return ops;
}

}  // namespace sigflow::graph_edit
