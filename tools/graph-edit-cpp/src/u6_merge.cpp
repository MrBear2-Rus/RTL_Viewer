#include "graph_edit/u6_merge.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kMergeSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

// One table of objects: id -> content digest, plus the object itself.
struct Table {
    std::map<std::string, std::string> digest;
    std::map<std::string, Json> object;
};

Table Collect(const Json& graph, const char* table) {
    Table result;
    for (const auto& item : graph.value(table, Json::array())) {
        if (!item.is_object()) continue;
        const std::string id = item.value("id", "");
        if (id.empty()) continue;
        result.object[id] = item;
        result.digest[id] = sigflow::sync::Sha256Hex(item.dump()).substr(0, 16);
    }
    return result;
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// A use site is (owner, pin): two changes to the same pin of the same owner collide even
// when they look unrelated in the text, because the second one overwrites the first.
std::string UseSiteOf(const Json& connection) {
    return connection.value("owner", "") + "." + connection.value("pin", "");
}

}  // namespace

Json PlanMerge(const Json& base, const Json& ours, const Json& theirs) {
    for (const char* name : {"base", "ours", "theirs"}) {
        const Json* graph = name == std::string("base") ? &base
                            : name == std::string("ours") ? &ours
                                                          : &theirs;
        if (!graph->is_object() || !graph->contains("defs")) {
            return Refusal("merge.bad_graph",
                           std::string("the ") + name + " graph has no definitions");
        }
    }
    if (base.value("top", "") != ours.value("top", "") &&
        base.value("top", "") != theirs.value("top", "")) {
        return Refusal("merge.no_common_base",
                       "the three documents do not share a top definition");
    }

    Json auto_merged = Json::array();
    Json conflicts = Json::array();
    Json merged_tables = Json::object();
    for (const char* table : {"instances", "cells", "nets", "connections"}) {
        const Table in_base = Collect(base, table);
        const Table in_ours = Collect(ours, table);
        const Table in_theirs = Collect(theirs, table);

        std::set<std::string> ids;
        for (const auto& item : in_base.object) ids.insert(item.first);
        for (const auto& item : in_ours.object) ids.insert(item.first);
        for (const auto& item : in_theirs.object) ids.insert(item.first);

        Json merged = Json::array();
        for (const auto& id : ids) {
            const bool in_b = in_base.object.count(id) != 0;
            const bool in_o = in_ours.object.count(id) != 0;
            const bool in_t = in_theirs.object.count(id) != 0;
            const std::string digest_b = in_b ? in_base.digest.at(id) : std::string();
            const std::string digest_o = in_o ? in_ours.digest.at(id) : std::string();
            const std::string digest_t = in_t ? in_theirs.digest.at(id) : std::string();
            const auto take = [&](const Json& object) {
                merged.push_back(object);
            };
            const auto conflict = [&](const std::string& kind) {
                Json entry = {{"table", table}, {"id", id}, {"kind", kind},
                              {"base", in_b ? in_base.object.at(id) : Json(nullptr)},
                              {"ours", in_o ? in_ours.object.at(id) : Json(nullptr)},
                              {"theirs", in_t ? in_theirs.object.at(id) : Json(nullptr)}};
                if (table == std::string("connections")) {
                    const Json& side = in_o ? in_ours.object.at(id)
                                            : in_theirs.object.at(id);
                    entry["use_site"] = UseSiteOf(side);
                }
                conflicts.push_back(entry);
            };
            const auto note = [&](const std::string& side) {
                auto_merged.push_back({{"table", table}, {"id", id}, {"side", side}});
            };

            if (!in_b) {
                // Both sides added it.
                if (in_o && in_t) {
                    if (digest_o == digest_t) {
                        take(in_ours.object.at(id));
                        note("both");
                    } else {
                        conflict("add/add");
                    }
                } else if (in_o) {
                    take(in_ours.object.at(id));       // added by us only
                    note("ours");
                } else if (in_t) {
                    take(in_theirs.object.at(id));     // added by them only
                    note("theirs");
                }
                continue;
            }
            if (!in_o && !in_t) continue;              // deleted on both sides
            if (!in_o || !in_t) {
                // Deleted on one side.  If the surviving side changed it, that is a
                // delete/modify conflict; an unchanged survivor accepts the deletion.
                const std::string surviving = in_o ? digest_o : digest_t;
                if (surviving == digest_b) continue;   // deletion wins
                conflict(in_o ? "delete/theirs-modified" : "delete/ours-modified");
                continue;
            }
            const bool ours_changed = digest_o != digest_b;
            const bool theirs_changed = digest_t != digest_b;
            if (!ours_changed && !theirs_changed) {
                take(in_base.object.at(id));           // untouched
            } else if (ours_changed && !theirs_changed) {
                take(in_ours.object.at(id));
                note("ours");
            } else if (!ours_changed && theirs_changed) {
                take(in_theirs.object.at(id));
                note("theirs");
            } else if (digest_o == digest_t) {
                take(in_ours.object.at(id));           // the same change twice
                note("both");
            } else {
                conflict("modify/modify");
            }
        }
        merged_tables[table] = merged;
    }

    // Definitions travel with their objects: a definition present on both sides with a
    // different body is a conflict at that level too.
    const Table defs_base = Collect(base, "defs");
    const Table defs_ours = Collect(ours, "defs");
    const Table defs_theirs = Collect(theirs, "defs");
    Json merged_defs = Json::array();
    std::set<std::string> def_ids;
    for (const auto& item : defs_base.object) def_ids.insert(item.first);
    for (const auto& item : defs_ours.object) def_ids.insert(item.first);
    for (const auto& item : defs_theirs.object) def_ids.insert(item.first);
    for (const auto& id : def_ids) {
        const bool in_b = defs_base.object.count(id) != 0;
        const bool in_o = defs_ours.object.count(id) != 0;
        const bool in_t = defs_theirs.object.count(id) != 0;
        const std::string digest_o = in_o ? defs_ours.digest.at(id) : std::string();
        const std::string digest_t = in_t ? defs_theirs.digest.at(id) : std::string();
        const std::string digest_b = in_b ? defs_base.digest.at(id) : std::string();
        if (!in_b && in_o && in_t && digest_o != digest_t) {
            conflicts.push_back({{"table", "defs"}, {"id", id}, {"kind", "add/add"}});
            continue;
        }
        if (in_b && in_o && in_t && digest_o != digest_b && digest_t != digest_b &&
            digest_o != digest_t) {
            conflicts.push_back({{"table", "defs"}, {"id", id},
                                 {"kind", "modify/modify"}});
            continue;
        }
        if (in_o) merged_defs.push_back(defs_ours.object.at(id));
        else if (in_t) {
            if (digest_t != digest_b) merged_defs.push_back(defs_theirs.object.at(id));
        }
    }
    merged_tables["defs"] = merged_defs;
    if (merged_tables["defs"].empty()) {
        return Refusal("merge.bad_graph", "the merged document has no definitions");
    }

    Json merged = {{"schema", ours.value("schema", base.value("schema", ""))},
                   {"version", ours.value("version", base.value("version", ""))},
                   {"top", ours.value("top", base.value("top", ""))},
                   {"defs", merged_tables["defs"]},
                   {"ports", ours.value("ports", Json::array())},
                   {"instances", merged_tables["instances"]},
                   {"cells", merged_tables["cells"]},
                   {"nets", merged_tables["nets"]},
                   {"connections", merged_tables["connections"]}};

    return {{"schema", kMergeSchema},
            {"ok", true},
            {"clean", conflicts.empty()},
            {"merged", merged},
            {"auto_merged", auto_merged},
            {"conflicts", conflicts},
            {"counts", {{"auto_merged", auto_merged.size()},
                        {"conflicts", conflicts.size()}}},
            {"rule", "independence is decided per object (instance/cell/net/connection) "
                     "and per use site (owner+pin), never by byte ranges in the text"}};
}

Json ApplyMerge(const Json& plan, const Json& choices) {
    if (!plan.is_object() || !plan.value("ok", false)) {
        return Refusal("merge.bad_plan", "the plan is not a successful merge");
    }
    if (!plan.value("conflicts", Json::array()).empty() &&
        (!choices.is_object() || choices.empty())) {
        return {{"schema", kMergeSchema},
                {"ok", false},
                {"merged", plan["merged"]},
                {"unresolved", plan["conflicts"]},
                {"refusal", {{"code", "merge.unresolved_conflicts"},
                             {"message", std::to_string(plan["conflicts"].size()) +
                                             " conflict(s) need a choice"}}}};
    }
    Json merged = plan["merged"];
    Json applied = Json::array();
    Json kept_both = Json::array();
    for (const auto& conflict : plan["conflicts"]) {
        const std::string id = conflict.value("id", "");
        const std::string table = conflict.value("table", "");
        const std::string choice = choices.value(id, std::string());
        if (choice.empty()) {
            // No choice yet: the object stays out of the merged document and both sides
            // remain listed, so nothing is lost and nothing is guessed.
            kept_both.push_back(conflict);
            continue;
        }
        const Json side = conflict.value(choice, Json(nullptr));
        if (side.is_null()) {
            kept_both.push_back(conflict);
            continue;
        }
        // Replace or append the chosen object in its table.
        Json& rows = merged[table];
        bool replaced = false;
        for (auto& row : rows) {
            if (!row.is_object()) continue;
            if (row.value("id", "") != id) continue;
            row = side;
            replaced = true;
        }
        if (!replaced) rows.push_back(side);
        applied.push_back({{"id", id}, {"table", table}, {"choice", choice}});
    }
    return {{"schema", kMergeSchema},
            {"ok", true},
            {"merged", merged},
            {"applied", applied},
            {"unresolved", kept_both},
            {"counts", {{"applied", applied.size()},
                        {"unresolved", kept_both.size()}}}};
}

}  // namespace sigflow::graph_edit
