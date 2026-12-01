#include "graph_edit/u7_groups.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kGroupSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// The digest of the *selection*: which groups are enabled, in a stable order.
std::string SelectionDigest(const Json& groups) {
    Json enabled = Json::array();
    for (const auto& group : groups) {
        if (!group.is_object()) continue;
        if (!group.value("enabled", true)) continue;
        enabled.push_back(group.value("id", ""));
    }
    return sigflow::sync::Sha256Hex(enabled.dump());
}

}  // namespace

Json CreateGroupSet(const Json& plan, const Json& ops) {
    if (!plan.is_object()) {
        return Refusal("groups.bad_plan", "the plan must be an object");
    }
    if (!ops.is_array()) {
        return Refusal("groups.bad_ops", "the operations must be an array");
    }
    // One group per candidate change: the objects of a candidate travel together, because
    // committing half of one candidate would leave the design inconsistent.
    std::map<std::string, Json> groups;
    for (const auto& candidate : plan.value("candidates", Json::array())) {
        if (!candidate.is_object()) continue;
        for (const auto& change : candidate.value("changes", Json::array())) {
            const std::string object =
                change.is_object() ? change.value("object", "") : Text(change);
            if (object.empty()) continue;
            Json& group = groups[object];
            if (group.is_null() || group.empty()) {
                group = {{"id", "group:" + object},
                         {"enabled", true},
                         {"objects", Json::array()},
                         {"files", Json::array()},
                         {"ops", Json::array()},
                         {"dependencies", Json::array()}};
            }
            group["objects"].push_back(object);
            for (const auto& file : candidate.value("files", Json::array())) {
                const std::string path = file.is_string() ? file.get<std::string>()
                                                          : file.value("path", "");
                if (path.empty()) continue;
                bool present = false;
                for (const auto& existing : group["files"]) {
                    if (existing.get<std::string>() == path) present = true;
                }
                if (!present) group["files"].push_back(path);
            }
        }
    }
    for (const auto& op : ops) {
        if (!op.is_object()) continue;
        const std::string intent_kind = op.value("intent", Json::object()).value("kind", "");
        const Json args = op.value("intent", Json::object()).value("args", Json::object());
        const std::string object = args.is_object()
                                       ? args.value("cell", args.value("instance", ""))
                                       : std::string();
        if (object.empty()) continue;
        const auto found = groups.find(object);
        if (found == groups.end()) continue;
        found->second["ops"].push_back(op.value("op_id", ""));
    }
    if (groups.empty()) {
        return Refusal("groups.no_groups",
                       "the plan has no candidate changes, so there is nothing to group");
    }
    Json list = Json::array();
    for (const auto& item : groups) list.push_back(item.second);
    return {{"schema", kGroupSchema},
            {"ok", true},
            {"groups", list},
            {"selection_digest", SelectionDigest(list)},
            {"counts", {{"groups", list.size()}}},
            {"note", "each group is one user action: its objects, files and dependencies "
                     "travel together, and the selection is frozen into a digest"}};
}

Json ToggleGroup(const Json& set, const std::string& group_id, bool enabled) {
    if (!set.is_object() || !set.contains("groups")) {
        return Refusal("groups.bad_set", "the set has no groups");
    }
    Json next = set;
    bool found = false;
    for (auto& group : next["groups"]) {
        if (!group.is_object()) continue;
        if (group.value("id", "") != group_id) continue;
        group["enabled"] = enabled;
        found = true;
    }
    if (!found) {
        return Refusal("groups.unknown_group", "no group with id " + group_id);
    }
    const std::string digest = SelectionDigest(next["groups"]);
    const bool changed = digest != set.value("selection_digest", "");
    next["selection_digest"] = digest;
    next["ok"] = true;
    next["regenerate_required"] = changed;
    next["note"] = changed
                       ? "the selection changed, so any candidate computed for the old "
                         "selection is invalid: regenerate before applying"
                       : "the selection did not change";
    return next;
}

Json RecordCandidate(const Json& set, const Json& candidate) {
    if (!set.is_object() || !set.contains("groups")) {
        return Refusal("groups.bad_set", "the set has no groups");
    }
    if (!candidate.is_object()) {
        return Refusal("groups.bad_candidate", "the candidate must be an object");
    }
    Json stored = candidate;
    stored["selection_digest"] = set.value("selection_digest", "");
    const std::string digest = candidate.value("digest", "");
    if (digest.empty()) {
        return Refusal("groups.bad_candidate",
                       "the candidate carries no content digest, so it cannot be tied to a "
                       "selection");
    }
    return {{"schema", kGroupSchema},
            {"ok", true},
            {"candidate", stored},
            {"note", "the candidate is tied to the selection it was computed for"}};
}

Json CheckCandidateValid(const Json& set, const Json& candidate) {
    const std::string current = set.value("selection_digest", "");
    const std::string recorded = candidate.value("selection_digest", "");
    if (current.empty() || recorded.empty()) {
        return Refusal("groups.candidate_untied",
                       "the candidate is not tied to a selection; regenerate it");
    }
    if (current != recorded) {
        return {{"schema", kGroupSchema},
                {"ok", false},
                {"valid", false},
                {"current_selection", current},
                {"candidate_selection", recorded},
                {"refusal", {{"code", "groups.candidate_stale"},
                             {"message", "the group selection changed after this candidate "
                                         "was computed; regenerate instead of applying it"}}}};
    }
    return {{"schema", kGroupSchema},
            {"ok", true},
            {"valid", true},
            {"selection_digest", current},
            {"note", "the candidate matches the current selection"}};
}

Json PlanGroupApply(const Json& set, const Json& candidate, const std::string& mode) {
    if (mode != "apply" && mode != "cancel") {
        return Refusal("groups.bad_mode", "mode must be 'apply' or 'cancel'");
    }
    if (mode == "cancel") {
        // Cancelling is not "apply with nothing selected": it must not produce steps at
        // all, so a caller cannot mistake it for a partial write.
        return {{"schema", kGroupSchema},
                {"ok", true},
                {"mode", "cancel"},
                {"steps", Json::array()},
                {"writes", 0},
                {"vcs", {{"index_touched", false}, {"commit", false}}},
                {"note", "cancelled: no source file is written and no candidate is applied"}};
    }
    const Json valid = CheckCandidateValid(set, candidate);
    if (!valid.value("valid", false)) return valid;
    Json steps = Json::array();
    for (const auto& file : candidate.value("files", Json::array())) {
        const std::string path = file.is_string() ? file.get<std::string>()
                                                  : file.value("path", "");
        if (path.empty()) continue;
        steps.push_back({{"path", path},
                         {"digest", candidate.value("digest", "")},
                         {"group", candidate.value("group", "")}});
    }
    if (steps.empty()) {
        return Refusal("groups.no_files", "the candidate names no file to write");
    }
    Json enabled = Json::array();
    for (const auto& group : set.value("groups", Json::array())) {
        if (group.is_object() && group.value("enabled", true)) {
            enabled.push_back(group.value("id", ""));
        }
    }
    return {{"schema", kGroupSchema},
            {"ok", true},
            {"mode", "apply"},
            {"steps", steps},
            {"writes", steps.size()},
            {"groups", enabled},
            {"selection_digest", set.value("selection_digest", "")},
            {"vcs", {{"index_touched", false}, {"commit", false}}},
            {"note", "the user's Git index is not touched and nothing is committed; the "
                     "write is the editor's own transaction"}};
}

}  // namespace sigflow::graph_edit
