#include "graph_edit/u6_rebase.h"

#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/draft.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kRebaseSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

std::string Digest(const Json& object) {
    return sigflow::sync::Sha256Hex(object.dump()).substr(0, 16);
}

// The identity of an object is its content *without* its id: re-synthesis keeps names and
// meaning and changes ids, so an id-sensitive digest would call every object "changed".
std::string ContentDigest(const Json& object) {
    if (!object.is_object()) return Digest(object);
    Json copy = object;
    copy.erase("id");
    return sigflow::sync::Sha256Hex(copy.dump()).substr(0, 16);
}

// Every object in a graph, by id, with the table it lives in.
struct Index {
    std::map<std::string, Json> object;
    std::map<std::string, std::string> table;
    std::map<std::string, std::string> lineage;   // digest -> id (first one wins)
};

Index BuildIndex(const Json& graph) {
    Index index;
    for (const char* table : {"instances", "cells", "nets", "connections", "ports"}) {
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            const std::string id = item.value("id", "");
            if (id.empty()) continue;
            index.object[id] = item;
            index.table[id] = table;
            const std::string digest = Digest(item);
            if (index.lineage.count(digest) == 0) index.lineage[digest] = id;
        }
    }
    return index;
}

// The ids an intent talks about.  Every one of them has to resolve before the op can run.
std::vector<std::string> ReferencedIds(const Json& intent) {
    const Json args = intent.value("args", intent);
    std::vector<std::string> ids;
    for (const char* key : {"owner", "src_owner", "instance", "cell", "parent", "port"}) {
        if (!args.contains(key) || !args[key].is_string()) continue;
        const std::string value = args[key].get<std::string>();
        if (!value.empty()) ids.push_back(value);
    }
    return ids;
}

// Rewrites the ids inside an intent according to `moved`.
Json RemapIntent(const Json& intent, const std::map<std::string, std::string>& moved) {
    Json next = intent;
    Json* args = next.contains("args") ? &next["args"] : &next;
    if (!args->is_object()) return next;
    for (const char* key : {"owner", "src_owner", "instance", "cell", "parent", "port"}) {
        if (!args->contains(key) || !(*args)[key].is_string()) continue;
        const std::string value = (*args)[key].get<std::string>();
        const auto mapped = moved.find(value);
        if (mapped != moved.end()) (*args)[key] = mapped->second;
    }
    return next;
}

// The same for a layout: node ids and edge endpoints.
Json RemapLayout(const Json& layout, const std::map<std::string, std::string>& moved) {
    if (!layout.is_object() || !layout.contains("defs")) return layout;
    Json next = layout;
    for (auto& entry : next["defs"].items()) {
        Json& definition = entry.value();
        if (!definition.is_object() || !definition.contains("nodes")) continue;
        Json nodes = Json::object();
        for (auto& node : definition["nodes"].items()) {
            const auto mapped = moved.find(node.key());
            nodes[mapped == moved.end() ? node.key() : mapped->second] = node.value();
        }
        definition["nodes"] = nodes;
        for (auto& edge : definition.value("edges", Json::array())) {
            if (!edge.is_object()) continue;
            for (const char* side : {"from", "to"}) {
                if (!edge.contains(side) || !edge[side].is_object()) continue;
                const std::string owner = edge[side].value("owner", "");
                const auto mapped = moved.find(owner);
                if (mapped != moved.end()) edge[side]["owner"] = mapped->second;
            }
        }
    }
    return next;
}

}  // namespace

Json PlanRebase(const Json& old_base, const Json& new_base, const Json& ops,
                const Json& layout) {
    if (!old_base.is_object() || !new_base.is_object()) {
        return Refusal("rebase.bad_graph", "both bases must be graph documents");
    }
    if (!ops.is_array()) {
        return Refusal("rebase.bad_ops", "the draft operations must be an array");
    }
    const Index old_index = BuildIndex(old_base);
    const Index new_index = BuildIndex(new_base);

    // Where each old id ended up, with the evidence that justifies it.  This is computed
    // for every object, not only for the ones an operation names: the layout and any later
    // lookup should already speak the new ids.
    std::map<std::string, std::string> moved;     // old id -> new id
    Json relocations = Json::array();
    for (const auto& item : old_index.object) {
        const std::string id = item.first;
        if (new_index.object.count(id) != 0) continue;
        const std::string name = item.second.value("name", "");
        const std::string digest = ContentDigest(item.second);
        for (const auto& candidate : new_index.object) {
            if (candidate.second.value("name", "") != name) continue;
            if (ContentDigest(candidate.second) != digest) continue;
            moved[id] = candidate.first;
            relocations.push_back({{"ok", true}, {"id", candidate.first},
                                   {"evidence", "name+content"}, {"old", id}});
            break;
        }
    }
    const auto relocate = [&](const std::string& id) -> Json {
        if (new_index.object.count(id) != 0) {
            return {{"ok", true}, {"id", id}, {"evidence", "id"}};
        }
        const auto known_move = moved.find(id);
        if (known_move != moved.end()) {
            return {{"ok", true}, {"id", known_move->second},
                    {"evidence", "name+content"}, {"old", id}};
        }
        // `parent` and friends name a definition, which is not an object to relocate: a
        // definition that still exists under the same name is evidence enough.
        for (const auto& def : new_base.value("defs", Json::array())) {
            if (!def.is_object()) continue;
            if (def.value("id", "") == id || def.value("name", "") == id) {
                return {{"ok", true},
                        {"id", def.value("id", "")},
                        {"evidence", "definition"}};
            }
        }
        const auto known = old_index.object.find(id);
        if (known == old_index.object.end()) {
            // The old base never had it either: the operation refers to something that
            // only existed in the draft, which a rebase cannot invent.
            return {{"ok", false},
                    {"code", "rebase.unresolved_reference"},
                    {"message", "object " + id + " is in neither base"}};
        }
        const std::string name = known->second.value("name", "");
        const std::string digest = ContentDigest(known->second);
        for (const auto& item : new_index.object) {
            if (item.second.value("name", "") != name) continue;
            if (ContentDigest(item.second) != digest) continue;
            return {{"ok", true}, {"id", item.first}, {"evidence", "name+content"},
                    {"old", id}};
        }
        // The name is there but the content is not: this is "it changed", not "it moved".
        for (const auto& item : new_index.object) {
            if (item.second.value("name", "") != name) continue;
            return {{"ok", false},
                    {"code", "rebase.object_changed"},
                    {"message", "object " + name + " exists in the new base with different "
                                                    "content, so re-using it would change "
                                                    "what the draft meant"}};
        }
        return {{"ok", false},
                {"code", "rebase.missing_object"},
                {"message", "object " + name + " (" + id + ") is gone from the new base"}};
    };

    Json graph = new_base;
    Json results = Json::array();
    Json conflicts = Json::array();
    Json history = Json::array();
    for (const auto& op : ops) {
        if (!op.is_object()) continue;
        const std::string op_id = op.value("op_id", "");
        const Json intent = op.value("intent", Json::object());
        history.push_back({{"op_id", op_id}, {"intent", intent}});
        if (!intent.is_object() || intent.empty()) {
            conflicts.push_back({{"op_id", op_id},
                                 {"code", "rebase.bad_op"},
                                 {"message", "the operation has no intent"}});
            results.push_back({{"op_id", op_id}, {"status", "conflict"}});
            continue;
        }
        bool resolved = true;
        Json evidence = Json::array();
        for (const auto& id : ReferencedIds(intent)) {
            const Json where = relocate(id);
            if (!where.value("ok", false)) {
                resolved = false;
                conflicts.push_back({{"op_id", op_id},
                                     {"code", where.value("code", "rebase.missing_object")},
                                     {"message", where.value("message", "")},
                                     {"object", id}});
                break;
            }
            evidence.push_back(where);
        }
        if (!resolved) {
            results.push_back({{"op_id", op_id}, {"status", "conflict"}});
            continue;
        }
        // Replay through the same engine the draft uses, so a rebase cannot accept an
        // operation the draft itself would refuse.
        DraftModel draft;
        InitDraft(&draft, graph);
        const Json remapped = RemapIntent(intent, moved);
        std::string error;
        if (!ApplyIntent(&draft, remapped, &error)) {
            conflicts.push_back({{"op_id", op_id},
                                 {"code", "rebase.replay_refused"},
                                 {"message", error},
                                 {"intent", remapped}});
            results.push_back({{"op_id", op_id}, {"status", "refused"}});
            continue;
        }
        graph = draft.graph;
        results.push_back({{"op_id", op_id}, {"status", "replayed"},
                           {"evidence", evidence}});
    }

    Json relocations_out = Json::array();
    for (const auto& item : relocations) relocations_out.push_back(item);
    Json new_layout = RemapLayout(layout, moved);
    // Layout entries for objects that vanished are dropped, and that is reported.
    Json dropped_layout = Json::array();
    if (new_layout.is_object() && new_layout.contains("defs")) {
        for (auto& entry : new_layout["defs"].items()) {
            Json& definition = entry.value();
            if (!definition.is_object() || !definition.contains("nodes")) continue;
            const Index live = BuildIndex(graph);
            Json kept = Json::object();
            for (auto& node : definition["nodes"].items()) {
                if (live.object.count(node.key()) != 0) {
                    kept[node.key()] = node.value();
                } else {
                    dropped_layout.push_back({{"definition", entry.key()},
                                              {"node", node.key()}});
                }
            }
            definition["nodes"] = kept;
        }
    }

    std::size_t replayed = 0, refused = 0;
    for (const auto& item : results) {
        const std::string status = item.value("status", "");
        if (status == "replayed") ++replayed;
        if (status == "refused" || status == "conflict") ++refused;
    }

    return {{"schema", kRebaseSchema},
            {"ok", true},
            {"clean", conflicts.empty()},
            {"graph", graph},
            {"results", results},
            {"history", history},
            {"relocations", relocations_out},
            {"conflicts", conflicts},
            {"layout", new_layout},
            {"dropped_layout", dropped_layout},
            {"counts", {{"ops", history.size()},
                        {"replayed", replayed},
                        {"refused_or_conflicted", refused},
                        {"relocated", relocations_out.size()},
                        {"conflicts", conflicts.size()}}},
            {"rule", "an object is relocated only with evidence: the same id, or the same "
                     "name with the same content; a name with different content is a "
                     "conflict, not a move"}};
}

}  // namespace sigflow::graph_edit
