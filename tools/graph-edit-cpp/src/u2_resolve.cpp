#include "graph_edit/u2_resolve.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

// Best evidence first.  `pass_json` is a real per-pass artifact; `src_declared` and
// `src_located` are source spans; `unknown` is no evidence at all.
const char* kTiers[] = {"pass_json", "src_declared", "src_located", "unknown"};

int TierRank(const std::string& tier) {
    for (int index = 0; index < 4; ++index) {
        if (tier == kTiers[index]) return index;
    }
    return 4;
}

Json Problem(const std::string& state, const std::string& code,
             const std::string& message) {
    return {{"state", state},
            {"object", nullptr},
            {"candidates", Json::array()},
            {"reason", {{"code", code}, {"message", message}}}};
}

}  // namespace

Json EvidenceTiers() {
    Json tiers = Json::array();
    for (const auto* tier : kTiers) tiers.push_back(tier);
    return tiers;
}

Json ResolveProvenance(const Json& objects, const ResolveQuery& query) {
    if (!query.id.empty() && !query.name.empty()) {
        return Problem("unknown", "provenance.ambiguous_query",
                       "a query names an object by id or by name, not both");
    }
    if (query.id.empty() && query.name.empty()) {
        return Problem("unknown", "provenance.empty_query",
                       "a query needs an id or a name");
    }
    std::vector<Json> matches;
    for (const auto& item : objects) {
        if (!item.is_object()) continue;
        if (!query.kind.empty() && item.value("kind", "") != query.kind) continue;
        if (!query.id.empty() && item.value("id", "") != query.id) continue;
        if (!query.name.empty() && item.value("name", "") != query.name) continue;
        matches.push_back(item);
    }
    if (matches.empty()) {
        return Problem("unknown", "provenance.no_object",
                       "no object matches the query");
    }
    Json candidates = Json::array();
    for (const auto& item : matches) {
        candidates.push_back({{"id", item.value("id", "")},
                              {"kind", item.value("kind", "")},
                              {"name", item.value("name", "")}});
    }
    if (matches.size() > 1) {
        return {{"state", "multiple"},
                {"object", nullptr},
                {"candidates", candidates},
                {"reason", {{"code", "provenance.multiple_objects"},
                            {"message", std::to_string(matches.size()) +
                                            " objects match the query"}}}};
    }
    const Json& object = matches.front();
    // A recorded revision/config that disagrees with the query is stale evidence.
    if (!query.revision.empty() &&
        object.value("revision", "") != query.revision) {
        return {{"state", "stale"},
                {"object", candidates[0]},
                {"candidates", candidates},
                {"reason", {{"code", "provenance.stale_revision"},
                            {"message", "the object was recorded at revision " +
                                            object.value("revision", "")}}},
                {"recorded", {{"revision", object.value("revision", "")}}}};
    }
    if (!query.config.empty() && object.value("config", "") != query.config) {
        return {{"state", "stale"},
                {"object", candidates[0]},
                {"candidates", candidates},
                {"reason", {{"code", "provenance.stale_config"},
                            {"message", "the object was recorded under a different "
                                        "configuration"}}},
                {"recorded", {{"config", object.value("config", "")}}}};
    }
    // The best evidence tier among the object's relations, and how many relations
    // share it: a tie is a real ambiguity, not a unique answer.
    const Json relations = object.value("relations", Json::array());
    if (relations.empty()) {
        return {{"state", "unknown"},
                {"object", candidates[0]},
                {"candidates", candidates},
                {"reason", {{"code", "provenance.no_relation"},
                            {"message", "the object carries no relation"}}}};
    }
    int best = 5;
    std::vector<Json> best_relations;
    for (const auto& relation : relations) {
        if (!relation.is_object()) continue;
        const int rank = TierRank(relation.value("evidence", "unknown"));
        if (rank < best) {
            best = rank;
            best_relations.clear();
            best_relations.push_back(relation);
        } else if (rank == best) {
            best_relations.push_back(relation);
        }
    }
    // Rank 3 is the `unknown` tier itself: a relation that only ever reached it is
    // not evidence, so the answer stays unknown.
    if (best >= 3) {
        return {{"state", "unknown"},
                {"object", candidates[0]},
                {"candidates", candidates},
                {"reason", {{"code", "provenance.unknown_evidence"},
                            {"message", "no relation is more than an unknown "
                                        "evidence tier"}}}};
    }
    if (best_relations.size() > 1) {
        return {{"state", "multiple"},
                {"object", candidates[0]},
                {"candidates", candidates},
                {"reason", {{"code", "provenance.tied_evidence"},
                            {"message", std::to_string(best_relations.size()) +
                                            " relations share the best evidence tier " +
                                            kTiers[best]}}},
                {"tier", kTiers[best]}};
    }
    const Json& relation = best_relations.front();
    return {{"state", "unique"},
            {"object", candidates[0]},
            {"candidates", candidates},
            {"relation", relation},
            {"tier", kTiers[best]},
            {"reason", {{"code", ""},
                        {"message", "one relation at the " +
                                        std::string(kTiers[best]) +
                                        " evidence tier"}}}};
}

}  // namespace sigflow::graph_edit
