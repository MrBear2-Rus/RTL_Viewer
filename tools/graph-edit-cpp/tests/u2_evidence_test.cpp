// U4.2: the evidence ladder.  A diff, a final source map or a similarity is auxiliary
// evidence and may not be upgraded to a complete transformation event.
#include <cstdio>
#include <string>

#include "graph_edit/u2_evidence.h"

using sigflow::graph_edit::AssembleRecord;
using sigflow::graph_edit::CanUpgrade;
using sigflow::graph_edit::EvidenceLadder;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::MergeEvidence;
using sigflow::graph_edit::TierOf;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Evidence(const std::string& tier) {
    return {{"tier", tier}, {"detail", "recorded by " + tier}};
}

}  // namespace

int main() {
    try {
        // (a) the ladder is declared, best first.
        {
            const Json ladder = EvidenceLadder();
            Check(ladder.size() == 5, "u4.2/evidence: five tiers", ladder.dump());
            Check(ladder[0].get<std::string>() == "site_event" &&
                      ladder[1].get<std::string>() == "pass_json" &&
                      ladder[2].get<std::string>() == "final_src" &&
                      ladder[3].get<std::string>() == "similarity" &&
                      ladder[4].get<std::string>() == "unknown",
                  "u4.2/evidence: site event ranks above every inference",
                  ladder.dump());
        }
        // (b) a record names its tier, and an unrecognised one is unknown.
        {
            Check(TierOf(Evidence("pass_json")) == "pass_json",
                  "u4.2/evidence: the tier is read from the record");
            Check(TierOf(Json{{"evidence", {{"tier", "final_src"}}}}) == "final_src",
                  "u4.2/evidence: a nested evidence block is read too");
            Check(TierOf(Json{{"tier", "hopeful"}}) == "unknown",
                  "u4.2/evidence: an undeclared tier becomes unknown, not hoped for");
            Check(TierOf(Json::array()) == "unknown",
                  "u4.2/evidence: a non-object has no tier");
        }
        // (c) the upgrade rule: only a site event backs a complete event.
        {
            Check(CanUpgrade("site_event", "site_event").value("ok", false),
                  "u4.2/evidence: a site event may back itself");
            const Json refused = CanUpgrade("pass_json", "site_event");
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") ==
                          "evidence.cannot_upgrade",
                  "u4.2/evidence: a per-pass diff cannot become a site event",
                  refused.dump());
            const Json src = CanUpgrade("final_src", "site_event");
            Check(!src.value("ok", true),
                  "u4.2/evidence: a final source map cannot become a site event");
            const Json similarity = CanUpgrade("similarity", "pass_json");
            Check(!similarity.value("ok", true),
                  "u4.2/evidence: a similarity cannot even become a diff");
            const Json none = CanUpgrade("unknown", "pass_json");
            Check(!none.value("ok", true) &&
                      none["refusal"].value("code", "") == "evidence.no_evidence",
                  "u4.2/evidence: unknown evidence backs nothing", none["refusal"].dump());
            Check(!CanUpgrade("hopeful", "site_event").value("ok", true),
                  "u4.2/evidence: an undeclared tier is refused");
        }
        // (d) assembling a record: completeness follows the tier, not the caller.
        {
            const Json site = AssembleRecord(Json{{"kind", "rewrite"}},
                                             Evidence("site_event"));
            Check(site.value("complete", false) &&
                      !site.value("inferred", true),
                  "u4.2/evidence: site evidence assembles a complete record",
                  site.dump().substr(0, 160));
            const Json diff = AssembleRecord(Json{{"kind", "eliminate"}},
                                             Evidence("pass_json"));
            Check(diff.value("ok", false) &&
                      !diff.value("complete", true) &&
                      diff.value("inferred", false),
                  "u4.2/evidence: a diff assembles an inferred record",
                  diff.dump().substr(0, 200));
            Check(diff.value("note", "").find("inferred") != std::string::npos,
                  "u4.2/evidence: the inferred record says so",
                  diff.value("note", ""));
            const Json lying = AssembleRecord(Json{{"kind", "rewrite"}, {"complete", true}},
                                              Evidence("similarity"));
            Check(!lying.value("ok", true) &&
                      lying["refusal"].value("code", "") ==
                          "evidence.cannot_upgrade",
                  "u4.2/evidence: a caller cannot declare completeness it lacks",
                  lying["refusal"].dump());
            const Json nothing = AssembleRecord(Json{{"kind", "create"}},
                                                Evidence("unknown"));
            Check(!nothing.value("ok", true),
                  "u4.2/evidence: no evidence cannot assemble a record");
        }
        // (e) merging keeps every record and reports the best tier.
        {
            Json records = Json::array();
            records.push_back(Evidence("similarity"));
            records.push_back(Evidence("pass_json"));
            records.push_back(Evidence("final_src"));
            const Json merged = MergeEvidence(records);
            Check(merged.value("tier", "") == "pass_json",
                  "u4.2/evidence: the merge reports the best tier",
                  merged.dump().substr(0, 160));
            Check(merged["records"].size() == 3,
                  "u4.2/evidence: every record is kept", merged["records"].dump());
            Check(!merged.value("complete", true),
                  "u4.2/evidence: a merge of inferences is still not complete");
            Json with_site = records;
            with_site.push_back(Evidence("site_event"));
            Check(MergeEvidence(with_site).value("complete", false),
                  "u4.2/evidence: a merge that includes a site event is complete");
            Check(!MergeEvidence(Json::array()).value("ok", true),
                  "u4.2/evidence: an empty merge claims nothing");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_evidence_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_evidence_test passed\n");
    return 0;
}
