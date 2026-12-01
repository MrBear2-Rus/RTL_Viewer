#include "graph_edit/u2_provcheck.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_events.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// The key that makes an event comparable to a truth entry: the pass and the kind.
std::string KeyOf(const std::string& pass, const std::string& kind) {
    return pass + "|" + kind;
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kProvCheckSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

}  // namespace

Json ScenarioNames() {
    return Json::array({"opt_clean-eliminate", "opt_merge-merge",
                        "opt_dff-rewrite", "memory_map-lower"});
}

Json ScenarioTruth(const std::string& scenario) {
    // Each entry names the pass, the event kind it must produce, and the design shape
    // that forces it.  The shape is what the acceptance design has to contain.
    if (scenario == "opt_clean-eliminate") {
        return {{"scenario", scenario},
                {"design", "a design with one unused cell and one used cell"},
                {"expected", Json::array({{{"pass", "opt_clean"}, {"kind", "eliminate"}}})}};
    }
    if (scenario == "opt_merge-merge") {
        return {{"scenario", scenario},
                {"design", "a design with two identical combinational cells"},
                {"expected", Json::array({{{"pass", "opt_merge"}, {"kind", "merge"}}})}};
    }
    if (scenario == "opt_dff-rewrite") {
        return {{"scenario", scenario},
                {"design", "a flop whose D input is a mux on an enable"},
                {"expected", Json::array({{{"pass", "opt_dff"}, {"kind", "rewrite"}}})}};
    }
    if (scenario == "memory_map-lower") {
        return {{"scenario", scenario},
                {"design", "a clocked RAM"},
                {"expected", Json::array({{{"pass", "memory_map"}, {"kind", "lower"}}})}};
    }
    return Refusal("prov.unknown_scenario",
                   "'" + scenario + "' is not a known scenario");
}

Json CompareToKnownTruth(const Json& events, const Json& truth,
                         double min_coverage, double min_precision) {
    if (!truth.is_object() || !truth.contains("expected")) {
        return Refusal("prov.bad_truth", "the truth has no expected events");
    }
    std::map<std::string, int> expected;
    for (const auto& item : truth["expected"]) {
        if (!item.is_object()) continue;
        expected[KeyOf(item.value("pass", ""), item.value("kind", ""))] += 1;
    }
    std::map<std::string, int> observed;
    int unknown = 0;
    for (const auto& item : events) {
        if (!item.is_object()) continue;
        if (item.value("kind", "") == "unknown") {
            ++unknown;
            continue;
        }
        observed[KeyOf(item.value("pass", ""), item.value("kind", ""))] += 1;
    }
    int matched = 0;
    JSON:
    std::vector<std::string> missing;
    for (const auto& entry : expected) {
        const int count = observed.count(entry.first) ? observed[entry.first] : 0;
        matched += std::min(entry.second, count);
        if (count < entry.second) missing.push_back(entry.first);
    }
    int extra = 0;
    for (const auto& entry : observed) {
        const int expected_count =
            expected.count(entry.first) ? expected[entry.first] : 0;
        extra += std::max(0, entry.second - expected_count);
    }
    int expected_total = 0;
    for (const auto& entry : expected) expected_total += entry.second;
    int observed_total = 0;
    for (const auto& entry : observed) observed_total += entry.second;
    const double coverage = expected_total == 0
                                ? 0.0
                                : static_cast<double>(matched) / expected_total;
    const double precision = (observed_total + unknown) == 0
                                 ? 0.0
                                 : static_cast<double>(matched) / (observed_total + unknown);
    const double unknown_share =
        (observed_total + unknown) == 0
            ? 0.0
            : static_cast<double>(unknown) / (observed_total + unknown);
    Json missing_json = Json::array();
    for (const auto& key : missing) missing_json.push_back(key);

    std::string verdict;
    std::string reason;
    if (expected_total == 0) {
        verdict = "failed";
        reason = "the truth expects nothing, so it proves nothing";
    } else if (matched == 0) {
        verdict = "failed";
        reason = "no observed event matches the known truth";
    } else if (coverage >= min_coverage && precision >= min_precision &&
               unknown == 0) {
        verdict = "proved";
        reason = "every expected event was observed exactly, with no unknown events";
    } else {
        verdict = "degraded";
        reason = unknown > 0
                     ? std::to_string(unknown) +
                           " event(s) are unknown: an all-unknown set is never a "
                           "success"
                     : "the observed events do not cover the truth exactly";
    }
    return {{"schema", kProvCheckSchema},
            {"ok", verdict == "proved"},
            {"verdict", verdict},
            {"reason", reason},
            {"matched", matched},
            {"expected", expected_total},
            {"observed", observed_total},
            {"extra", extra},
            {"unknown", unknown},
            {"missing", missing_json},
            {"coverage", coverage},
            {"precision", precision},
            {"unknown_share", unknown_share},
            {"thresholds", {{"coverage", min_coverage}, {"precision", min_precision}}},
            {"refusal", verdict == "proved" ? Json(nullptr)
                                            : Json{{"code", "prov." + verdict},
                                                   {"message", reason}}}};
}

Json CheckEventIntegrity(const Json& events, const std::string& revision) {
    Json problems = Json::array();
    Json degraded = Json::array();
    int index = 0;
    for (const auto& item : events) {
        if (!item.is_object()) {
            problems.push_back({{"code", "prov.malformed"},
                                {"message", "an event is not an object"},
                                {"index", index}});
            ++index;
            continue;
        }
        const std::string digest = item.value("digest", "");
        if (digest.empty()) {
            degraded.push_back({{"code", "prov.no_digest"},
                                {"message", "the event carries no digest, so it cannot "
                                            "be checked against tampering"},
                                {"index", index}});
        } else {
            const std::string recomputed = EventDigest(item);
            if (recomputed != digest) {
                problems.push_back({{"code", "prov.tampered"},
                                    {"message", "the event's digest does not match its "
                                                "content"},
                                    {"index", index},
                                    {"stored", digest},
                                    {"recomputed", recomputed}});
            }
        }
        if (!revision.empty()) {
            const std::string recorded = item.value("revision_id", "");
            if (!recorded.empty() && recorded != revision) {
                problems.push_back({{"code", "prov.old_revision"},
                                    {"message", "the event comes from " + recorded +
                                                    ", not " + revision},
                                    {"index", index}});
            }
        }
        // An event placed on the wrong pass: its note/detail names another pass.
        const std::string pass = item.value("pass", "");
        const std::string detail =
            item["evidence"].is_object() ? item["evidence"].value("detail", "")
                                         : std::string();
        if (!pass.empty() && !detail.empty() &&
            detail.find(pass) == std::string::npos &&
            detail.find("replay step") != std::string::npos) {
            degraded.push_back({{"code", "prov.misplaced"},
                                {"message", "the event's evidence points at another "
                                            "replay step than its pass"},
                                {"index", index}});
        }
        if (item.value("evidence", Json::object())
                .value("tier", "unknown") == "unknown") {
            degraded.push_back({{"code", "prov.no_evidence"},
                                {"message", "the event has no usable evidence tier"},
                                {"index", index}});
        }
        ++index;
    }
    return {{"schema", kProvCheckSchema},
            {"ok", problems.empty()},
            {"checked", index},
            {"problems", problems},
            {"degraded", degraded},
            {"counts", {{"events", index},
                        {"problems", problems.size()},
                        {"degraded", degraded.size()}}}};
}

}  // namespace sigflow::graph_edit
