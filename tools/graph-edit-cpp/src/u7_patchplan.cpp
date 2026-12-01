#include "graph_edit/u7_patchplan.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kPatchPlanSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Digest(const Json& value) {
    return sigflow::sync::Sha256Hex(value.dump());
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

std::set<std::string> IdsOf(const Json& list) {
    std::set<std::string> ids;
    if (!list.is_array()) return ids;
    for (const auto& item : list) {
        if (item.is_string()) ids.insert(item.get<std::string>());
    }
    return ids;
}

// The objects an intent names, which is what a plan can allow to change by default.
std::set<std::string> IntentTargets(const Json& intent) {
    std::set<std::string> ids;
    const Json args = intent.value("args", intent);
    if (!args.is_object()) return ids;
    for (const char* key : {"owner", "src_owner", "instance", "cell", "port", "net"}) {
        if (!args.contains(key) || !args[key].is_string()) continue;
        const std::string value = args[key].get<std::string>();
        if (!value.empty()) ids.insert(value);
    }
    return ids;
}

}  // namespace

Json CreatePatchPlan(const Json& intent, const Json& config, const Json& baseline) {
    if (!intent.is_object() || !intent.contains("kind") ||
        intent.value("kind", "").empty()) {
        return Refusal("plan.bad_intent", "the intent needs a kind");
    }
    if (!config.is_object()) {
        return Refusal("plan.bad_config", "the configuration must be an object");
    }
    if (!baseline.is_object() || !baseline.contains("graph") ||
        !baseline["graph"].is_object()) {
        return Refusal("plan.bad_baseline", "the baseline needs a graph");
    }
    // The change domain defaults to the objects the intent names; a caller may widen it,
    // but it can never be empty - a patch that changes nothing is not a patch.
    std::set<std::string> change = IntentTargets(intent);
    if (intent.contains("change_domain")) {
        for (const auto& id : IdsOf(intent["change_domain"])) change.insert(id);
    }
    if (change.empty()) {
        return Refusal("plan.empty_domain",
                       "the plan names no object to change, so it cannot describe a patch");
    }
    Json change_list = Json::array();
    for (const auto& id : change) change_list.push_back(id);

    // The preserve domain is everything else that exists: it is recorded so "I did not
    // touch it" is checked rather than promised.
    std::set<std::string> preserve;
    for (const char* table : {"instances", "cells", "nets", "connections", "ports"}) {
        for (const auto& item : baseline["graph"].value(table, Json::array())) {
            if (!item.is_object()) continue;
            const std::string id = item.value("id", "");
            if (id.empty() || change.count(id)) continue;
            preserve.insert(id);
        }
    }
    Json preserve_list = Json::array();
    for (const auto& id : preserve) preserve_list.push_back(id);

    // The file whitelist: the files the baseline carries, unless the intent narrows it.
    std::set<std::string> files;
    const Json whitelist_source = baseline.value("files", Json::object());
    for (const auto& item : whitelist_source.items()) files.insert(item.key());
    if (intent.contains("file_whitelist")) {
        const std::set<std::string> requested = IdsOf(intent["file_whitelist"]);
        std::set<std::string> narrowed;
        for (const auto& path : requested) {
            if (files.count(path)) narrowed.insert(path);
        }
        if (!narrowed.empty()) files = narrowed;
    }
    Json file_list = Json::array();
    for (const auto& path : files) file_list.push_back(path);

    Json baseline_files = Json::object();
    // `.value()` returns a temporary; iterating its items() would use iterators into a
    // destroyed object.  Bind it to a local first.
    const Json baseline_file_texts = baseline.value("files", Json::object());
    for (const auto& item : baseline_file_texts.items()) {
        baseline_files[item.key()] = Digest(item.value());
    }

    Json impact = Json::object();
    if (intent.contains("impact") && intent["impact"].is_object()) {
        impact = intent["impact"];
    } else {
        impact = {{"instances", Json::array()},
                  {"config", Json::array()},
                  {"note", "the intent declared no instance or configuration impact"}};
    }

    return {{"schema", kPatchPlanSchema},
            {"ok", true},
            {"intent", intent},
            {"frozen", {{"intent_digest", Digest(intent)},
                        {"config_digest", Digest(config)},
                        {"baseline_graph_digest", Digest(baseline["graph"])},
                        {"baseline_file_digests", baseline_files}}},
            {"change_domain", change_list},
            {"preserve_domain", preserve_list},
            {"file_whitelist", file_list},
            {"impact", impact},
            {"candidates", Json::array()},
            {"counts", {{"change", change_list.size()},
                        {"preserve", preserve_list.size()},
                        {"files", file_list.size()}}},
            {"note", "the plan is frozen against these digests; a candidate computed "
                     "after any of them moves must be recomputed, not submitted"}};
}

Json CheckPatchPlanFresh(const Json& plan, const Json& config, const Json& baseline) {
    if (!plan.is_object() || !plan.contains("frozen")) {
        return Refusal("plan.bad_plan", "the plan has no frozen block");
    }
    const Json frozen = plan["frozen"];
    Json moved = Json::array();
    if (frozen.value("config_digest", "") != Digest(config)) {
        moved.push_back({{"input", "config"},
                         {"frozen", frozen.value("config_digest", "")},
                         {"current", Digest(config)}});
    }
    if (baseline.is_object() && baseline.contains("graph") &&
        frozen.value("baseline_graph_digest", "") != Digest(baseline["graph"])) {
        moved.push_back({{"input", "baseline_graph"},
                         {"frozen", frozen.value("baseline_graph_digest", "")},
                         {"current", Digest(baseline["graph"])}});
    }
    if (baseline.is_object() && baseline.contains("files")) {
        for (const auto& item : baseline["files"].items()) {
            const std::string frozen_digest =
                frozen.value("baseline_file_digests", Json::object()).value(item.key(), "");
            if (frozen_digest != Digest(item.value())) {
                moved.push_back({{"input", "file"}, {"path", item.key()},
                                 {"frozen", frozen_digest},
                                 {"current", Digest(item.value())}});
            }
        }
        // A file that vanished from the baseline is a movement too.
        const Json frozen_files = frozen.value("baseline_file_digests", Json::object());
        for (const auto& item : frozen_files.items()) {
            if (!baseline["files"].contains(item.key())) {
                moved.push_back({{"input", "file_removed"}, {"path", item.key()}});
            }
        }
    }
    const bool fresh = moved.empty();
    return {{"schema", kPatchPlanSchema},
            {"ok", fresh},
            {"fresh", fresh},
            {"moved", moved},
            {"note", fresh ? "the plan still describes the current inputs"
                           : "the plan is expired: recompute the candidate, do not submit "
                             "this one"}};
}

Json AddPatchCandidate(const Json& plan, const Json& candidate) {
    if (!plan.is_object() || !plan.contains("frozen")) {
        return Refusal("plan.bad_plan", "the plan has no frozen block");
    }
    if (!candidate.is_object()) {
        return Refusal("plan.bad_candidate", "the candidate must be an object");
    }
    const std::string digest = candidate.value("digest", "");
    if (digest.empty()) {
        return Refusal("plan.missing_digest",
                       "a candidate carries the digest of its content; without it the plan "
                       "cannot say what would be written");
    }
    const std::set<std::string> allowed = IdsOf(plan.value("file_whitelist", Json::array()));
    std::set<std::string> touched;
    for (const auto& item : candidate.value("files", Json::array())) {
        if (item.is_string()) touched.insert(item.get<std::string>());
        else if (item.is_object()) touched.insert(item.value("path", ""));
    }
    if (touched.empty()) {
        return Refusal("plan.bad_candidate", "the candidate names no file");
    }
    for (const auto& path : touched) {
        if (!allowed.count(path)) {
            return Refusal("plan.file_not_allowed",
                           "the candidate touches " + path +
                               ", which is not on the plan's file whitelist",
                           {{"path", path}});
        }
    }
    const std::set<std::string> change = IdsOf(plan.value("change_domain", Json::array()));
    const std::set<std::string> preserve = IdsOf(plan.value("preserve_domain", Json::array()));
    for (const auto& item : candidate.value("changes", Json::array())) {
        const std::string id = item.is_object() ? item.value("object", "") : Text(item);
        if (id.empty()) continue;
        if (preserve.count(id)) {
            return Refusal("plan.domain_violation",
                           "the candidate changes " + id +
                               ", which the plan promised to preserve",
                           {{"object", id}});
        }
        if (!change.count(id) && !change.empty()) {
            return Refusal("plan.domain_violation",
                           "the candidate changes " + id +
                               ", which is outside the plan's change domain",
                           {{"object", id}});
        }
    }
    Json next = plan;
    Json stored = candidate;
    stored["added_at_index"] = next["candidates"].size();
    next["candidates"].push_back(stored);
    next["counts"]["candidates"] = next["candidates"].size();
    next["ok"] = true;
    return next;
}

Json ValidatePatchPlan(const Json& plan) {
    if (!plan.is_object()) {
        return Refusal("plan.bad_plan", "the plan must be an object");
    }
    Json problems = Json::array();
    const auto problem = [&problems](const std::string& code, const std::string& message) {
        problems.push_back({{"code", code}, {"message", message}});
    };
    if (!plan.contains("frozen") || !plan["frozen"].is_object()) {
        problem("plan.bad_plan", "the plan has no frozen block");
    }
    const Json change = plan.value("change_domain", Json::array());
    const Json preserve = plan.value("preserve_domain", Json::array());
    if (change.empty()) {
        problem("plan.empty_domain", "the change domain is empty");
    }
    const std::set<std::string> change_ids = IdsOf(change);
    const std::set<std::string> preserve_ids = IdsOf(preserve);
    for (const auto& id : change_ids) {
        if (preserve_ids.count(id)) {
            problem("plan.domain_overlap",
                    "object " + id + " is both changed and preserved");
        }
    }
    if (plan.value("file_whitelist", Json::array()).empty()) {
        problem("plan.no_whitelist", "the plan lists no file it may touch");
    }
    if (!plan.contains("impact") || !plan["impact"].is_object()) {
        problem("plan.no_impact", "the plan does not say which instances or configuration "
                                  "it affects");
    }
    if (!problems.empty()) {
        return {{"schema", kPatchPlanSchema},
                {"ok", false},
                {"problems", problems},
                {"refusal", {{"code", "plan.invalid"},
                             {"message", "the plan does not validate"},
                             {"problems", problems}}}};
    }
    return {{"schema", kPatchPlanSchema},
            {"ok", true},
            {"counts", plan.value("counts", Json::object())},
            {"note", "the change domain is non-empty, disjoint from the preserve domain, "
                     "the whitelist is set and the impact is recorded"}};
}

}  // namespace sigflow::graph_edit
