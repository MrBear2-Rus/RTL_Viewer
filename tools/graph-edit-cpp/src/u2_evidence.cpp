#include "graph_edit/u2_evidence.h"

#include <algorithm>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

const std::vector<std::string>& Ladder() {
    static const std::vector<std::string> ladder = {"site_event", "pass_json",
                                                    "final_src", "similarity",
                                                    "unknown"};
    return ladder;
}

int Rank(const std::string& tier) {
    for (std::size_t index = 0; index < Ladder().size(); ++index) {
        if (Ladder()[index] == tier) return static_cast<int>(index);
    }
    return static_cast<int>(Ladder().size());
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"ok", false}, {"refusal", {{"code", code}, {"message", message}}}};
}

}  // namespace

Json EvidenceLadder() {
    Json ladder = Json::array();
    for (const auto& tier : Ladder()) ladder.push_back(tier);
    return ladder;
}

std::string TierOf(const Json& record) {
    if (!record.is_object()) return "unknown";
    // A record names its own origin; anything unrecognised is `unknown`, never the
    // tier we hoped for.
    for (const char* key : {"tier", "evidence_tier", "source_tier"}) {
        if (record.contains(key) && record[key].is_string()) {
            const std::string tier = record[key].get<std::string>();
            if (Rank(tier) < static_cast<int>(Ladder().size())) return tier;
        }
    }
    if (record.contains("evidence") && record["evidence"].is_object() &&
        record["evidence"].contains("tier") && record["evidence"]["tier"].is_string()) {
        const std::string tier = record["evidence"]["tier"].get<std::string>();
        if (Rank(tier) < static_cast<int>(Ladder().size())) return tier;
    }
    return "unknown";
}

Json CanUpgrade(const std::string& from, const std::string& to) {
    if (Rank(from) >= static_cast<int>(Ladder().size())) {
        return Refusal("evidence.unknown_tier", "'" + from + "' is not a declared tier");
    }
    if (Rank(to) >= static_cast<int>(Ladder().size())) {
        return Refusal("evidence.unknown_tier", "'" + to + "' is not a declared tier");
    }
    if (from == "unknown") {
        return Refusal("evidence.no_evidence",
                       "evidence recorded as unknown cannot back any claim");
    }
    if (Rank(to) < Rank(from)) {
        // Upgrading means claiming a stronger tier than the evidence supports.
        return Refusal("evidence.cannot_upgrade",
                       "evidence at '" + from + "' cannot be upgraded to '" + to +
                       "': only an event emitted at the transformation site is "
                       "complete, and a diff, a final source map or a similarity is "
                       "auxiliary");
    }
    return {{"ok", true}, {"from", from}, {"to", to}};
}

Json AssembleRecord(const Json& claim, const Json& evidence) {
    const std::string tier = TierOf(evidence);
    if (tier == "unknown") {
        return Refusal("evidence.no_evidence",
                       "the record carries no usable evidence, so it cannot be "
                       "assembled as a transformation event");
    }
    // A caller may not *declare* completeness; it follows from the tier.
    if (claim.is_object() && claim.value("complete", false) && tier != "site_event") {
        return Refusal("evidence.cannot_upgrade",
                       "a claim of a complete event needs evidence from the "
                       "transformation site; '" + tier + "' is auxiliary");
    }
    Json record = claim.is_object() ? claim : Json::object();
    // `ok` is present on success as well as on failure, like every other report here.
    record["ok"] = true;
    record["tier"] = tier;
    record["complete"] = tier == "site_event";
    record["inferred"] = !record["complete"].get<bool>();
    record["evidence"] = evidence;
    if (record["inferred"].get<bool>()) {
        record["note"] = "inferred from '" + tier +
                         "' evidence; this record does not claim to be the complete "
                         "event a transformation site would emit";
    }
    return record;
}

Json MergeEvidence(const Json& records) {
    std::string best = "unknown";
    Json kept = Json::array();
    for (const auto& record : records) {
        const std::string tier = TierOf(record);
        if (Rank(tier) < Rank(best)) best = tier;
        kept.push_back({{"tier", tier}, {"record", record}});
    }
    return {{"ok", best != "unknown"},
            {"tier", best},
            {"complete", best == "site_event"},
            {"records", kept},
            {"counts", {{"records", kept.size()}}}};
}

}  // namespace sigflow::graph_edit
