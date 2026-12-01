#include "graph_edit/u2_select.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

int TierRank(const std::string& tier) {
    if (tier == "site_event") return 0;
    if (tier == "pass_json") return 1;
    if (tier == "final_src") return 2;
    if (tier == "similarity") return 3;
    return 4;
}

// The best tier among an object's relations.
int BestTier(const Json& object) {
    int best = 4;
    for (const auto& relation : object.value("relations", Json::array())) {
        if (!relation.is_object()) continue;
        best = std::min(best, TierRank(relation.value("evidence", "unknown")));
    }
    return best;
}

bool InEventChain(const Json& object, const SelectionQuery& query) {
    const std::string id = object.value("id", "");
    for (const auto& item : query.event_objects) {
        if (Text(item) == id) return true;
    }
    return false;
}

int ScopeMatches(const Json& object, const SelectionQuery& query) {
    int score = 0;
    if (!query.definition.empty() &&
        (object.value("parent", "") == query.definition ||
         object.value("definition", "") == query.definition)) {
        score += 2;
    }
    if (!query.instance.empty() &&
        (object.value("instance", "") == query.instance ||
         object.value("parent_instance", "") == query.instance)) {
        score += 2;
    }
    if (!query.specialization.empty() &&
        object.value("specialization", "") == query.specialization) {
        score += 2;
    }
    return score;
}

Json Refusal(const std::string& state, const std::string& code,
             const std::string& message) {
    return {{"schema", kSelectionSchema},
            {"state", state},
            {"chosen", nullptr},
            {"selection", Json::array()},
            {"requires_selection", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

}  // namespace

Json RankCandidate(const Json& object, const SelectionQuery& query) {
    const int scope = ScopeMatches(object, query);
    const bool chained = InEventChain(object, query);
    const int tier = BestTier(object);
    Json reasons = Json::array();
    if (scope > 0) reasons.push_back("scope.match");
    if (chained) reasons.push_back("event_chain");
    if (tier < 4) reasons.push_back("evidence:" +
                                    std::string(tier == 0 ? "site_event"
                                                : tier == 1 ? "pass_json"
                                                : tier == 2 ? "final_src"
                                                            : "similarity"));
    if (reasons.empty()) reasons.push_back("no_evidence");
    // The score is the *only* ranking input besides the id, and it is an integer so
    // two runs cannot disagree through floating point.
    const int score = scope * 100 + (chained ? 10 : 0) + (4 - tier);
    return {{"id", object.value("id", "")},
            {"kind", object.value("kind", "")},
            {"name", object.value("name", "")},
            {"scope_score", scope},
            {"event_chain", chained},
            {"tier_rank", tier},
            {"score", score},
            {"reasons", reasons}};
}

Json ResolveWithSelection(const Json& objects, const SelectionQuery& query) {
    if (query.id.empty() && query.name.empty()) {
        return Refusal("unknown", "selection.empty_query",
                       "a selection needs an id or a name");
    }
    std::vector<Json> survivors;
    for (const auto& item : objects) {
        if (!item.is_object()) continue;
        if (!query.kind.empty() && item.value("kind", "") != query.kind) continue;
        if (!query.id.empty() && item.value("id", "") != query.id) continue;
        if (!query.name.empty() && item.value("name", "") != query.name) continue;
        // A scope that is stated must match, otherwise the candidate is impossible for
        // this query and is dropped instead of ranked.
        if (!query.definition.empty() && item.value("parent", "") != query.definition &&
            item.value("definition", "") != query.definition) {
            continue;
        }
        if (!query.specialization.empty() &&
            item.value("specialization", "") != query.specialization) {
            continue;
        }
        survivors.push_back(item);
    }
    if (survivors.empty()) {
        return Refusal("unknown", "selection.not_found",
                       "no candidate matches the query and its scope");
    }
    // A recorded revision that disagrees is stale, whatever the tier says.
    if (!query.revision.empty()) {
        for (const auto& item : survivors) {
            const std::string revision = item.value("revision", "");
            if (revision.empty() || revision == query.revision) continue;
            return {{"schema", kSelectionSchema},
                    {"state", "stale"},
                    {"chosen", nullptr},
                    {"selection", Json::array()},
                    {"requires_selection", false},
                    {"recorded", {{"revision", revision}}},
                    {"refusal", {{"code", "selection.stale_revision"},
                                 {"message", "the candidate was recorded at revision " +
                                                 revision}}}};
        }
    }
    std::vector<Json> ranked;
    for (const auto& item : survivors) ranked.push_back(RankCandidate(item, query));
    std::sort(ranked.begin(), ranked.end(), [](const Json& left, const Json& right) {
        const int left_score = left.value("score", 0);
        const int right_score = right.value("score", 0);
        if (left_score != right_score) return left_score > right_score;
        // Equal scores fall back to the id, so the order is total and stable.
        return left.value("id", "") < right.value("id", "");
    });
    for (std::size_t index = 0; index < ranked.size(); ++index) {
        ranked[index]["rank"] = static_cast<int>(index) + 1;
    }
    Json selection = Json::array();
    for (const auto& entry : ranked) selection.push_back(entry);
    const bool clear_winner =
        ranked.size() == 1 ||
        (ranked.size() > 1 && ranked[0].value("score", 0) >
                                  ranked[1].value("score", 0) &&
         ranked[0].value("scope_score", 0) > 0);
    Json result = {{"schema", kSelectionSchema},
                   {"selection", selection},
                   {"counts", {{"candidates", ranked.size()}}}};
    if (clear_winner) {
        result["state"] = "unique";
        result["chosen"] = ranked[0];
        result["requires_selection"] = false;
        result["reason"] = {{"code", ""},
                            {"message", "one candidate ranks strictly above the rest"}};
    } else {
        result["state"] = "multiple";
        result["chosen"] = nullptr;
        result["requires_selection"] = true;
        result["reason"] = {{"code", "selection.requires_selection"},
                            {"message", "the save page must ask: the candidates are "
                                        "not separated by scope or evidence"}};
    }
    result["refusal"] = nullptr;
    return result;
}

}  // namespace sigflow::graph_edit
