#include "graph_edit/u2_incremental.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json KeysOf(const Json& object) {
    std::vector<std::string> keys;
    if (object.is_object()) {
        for (const auto& item : object.items()) keys.push_back(item.key());
    }
    std::sort(keys.begin(), keys.end());
    Json out = Json::array();
    for (const auto& key : keys) out.push_back(key);
    return out;
}

Json Entry(const std::string& decision, const std::string& reason, bool layout,
           bool graph, bool verification, bool differential,
           const Json& changed = Json::array()) {
    return {{"decision", decision},
            {"reason", reason},
            {"reuse", {{"layout", layout},
                       {"graph", graph},
                       {"verification", verification}}},
            {"differential", differential},
            {"changed", changed}};
}

}  // namespace

Json BuildRecord(const IncrementalRecord& record) {
    return {{"schema", "sigflow.sgraph-incremental/1"},
            {"snapshot_id", record.snapshot_id},
            {"config_sha", record.config_sha},
            {"synth_id", record.synth_id},
            {"top", record.top},
            {"passes", record.passes},
            {"files", record.files},
            {"definitions", record.definitions},
            {"reachable", record.reachable},
            {"layout_revision", record.layout_revision},
            {"verified_candidate", record.verified_candidate},
            {"provenance", record.provenance}};
}

std::string RecordDigest(const Json& document) {
    Json payload = document;
    payload.erase("digest");
    return sigflow::sync::Sha256Hex(payload.dump());
}

Json ClassifyIncremental(const Json& previous, const Json& current) {
    if (!previous.is_object() || previous.empty()) {
        return Entry("full", "there is no previous record to compare against",
                     false, false, false, true);
    }
    // A changed snapshot, configuration, synthesis identity, pass list or top is a
    // different design: nothing may be reused.
    for (const char* key : {"snapshot_id", "config_sha", "synth_id", "top"}) {
        if (previous.value(key, "") != current.value(key, "")) {
            return Entry("full",
                         std::string("the ") + key + " changed",
                         false, false, false, true);
        }
    }
    if (previous.value("passes", Json::array()).dump() !=
        current.value("passes", Json::array()).dump()) {
        return Entry("full", "the synthesis pass list changed",
                     false, false, false, true);
    }

    const Json before_files = previous.value("files", Json::object());
    const Json after_files = current.value("files", Json::object());
    Json changed_files = Json::array();
    Json added_files = Json::array();
    Json removed_files = Json::array();
    for (const auto& item : after_files.items()) {
        if (!before_files.contains(item.key())) {
            added_files.push_back(item.key());
        } else if (before_files[item.key()] != item.value()) {
            changed_files.push_back(item.key());
        }
    }
    for (const auto& item : before_files.items()) {
        if (!after_files.contains(item.key())) removed_files.push_back(item.key());
    }
    if (!added_files.empty() || !removed_files.empty()) {
        return Entry("full",
                     "a source file was added or removed, so the snapshot changed",
                     false, false, false, true,
                     {{"added", added_files}, {"removed", removed_files}});
    }

    const Json before_defs = previous.value("definitions", Json::object());
    const Json after_defs = current.value("definitions", Json::object());
    std::set<std::string> reachable;
    for (const auto& item : previous.value("reachable", Json::array())) {
        reachable.insert(Text(item));
    }
    Json changed_definitions = Json::array();
    Json unreachable = Json::array();
    Json reachable_changed = Json::array();
    for (const auto& item : after_defs.items()) {
        const bool same = before_defs.contains(item.key()) &&
                          before_defs[item.key()] == item.value();
        if (same) continue;
        changed_definitions.push_back(item.key());
        if (reachable.count(item.key())) reachable_changed.push_back(item.key());
        else unreachable.push_back(item.key());
    }
    for (const auto& item : before_defs.items()) {
        if (after_defs.contains(item.key())) continue;
        changed_definitions.push_back(item.key());
        if (reachable.count(item.key())) reachable_changed.push_back(item.key());
        else unreachable.push_back(item.key());
    }
    if (!changed_definitions.empty()) {
        if (!reachable_changed.empty()) {
            return Entry("full",
                         "a definition reachable from the top changed",
                         false, false, false, true,
                         {{"definitions", changed_definitions},
                          {"reachable", reachable_changed}});
        }
        // Only definitions outside the reachable hierarchy changed: the layout is
        // still reusable, but the graph and the verification are not.
        return Entry("source_local",
                     "only definitions outside the hierarchy reachable from the top "
                     "changed; re-elaboration is still required and no verification "
                     "is reused",
                     true, false, false, true,
                     {{"definitions", changed_definitions},
                      {"unreachable", unreachable}});
    }

    if (previous.value("layout_revision", "") !=
        current.value("layout_revision", "")) {
        return Entry("layout_only",
                     "only the layout revision changed, so the graph and the last "
                     "verification stay valid",
                     true, true, true, false);
    }
    return Entry("noop", "nothing changed; everything is reused",
                 true, true, true, false);
}

}  // namespace sigflow::graph_edit
