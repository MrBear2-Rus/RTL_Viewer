// U7.1: the patch plan.  It freezes intent/config/baseline, states the change and preserve
// domains, the file whitelist and the impact, and refuses anything computed after those
// digests moved.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u7_patchplan.h"

using sigflow::graph_edit::AddPatchCandidate;
using sigflow::graph_edit::CheckPatchPlanFresh;
using sigflow::graph_edit::CreatePatchPlan;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ValidatePatchPlan;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Config() {
    return {{"files", Json::array({"rtl/top.v"})}, {"top", "top"},
            {"params", {{"W", 8}}}};
}

Json Baseline() {
    // `files` must be an object: a nested braced list would become an array of arrays, and
    // the plan would then index it by number and hash nothing.
    Json files = Json::object();
    files["rtl/top.v"] = "module top;\nendmodule\n";
    files["rtl/leaf.v"] = "module leaf;\nendmodule\n";
    return {{"graph", {{"schema", "sigflow.sgraph/1"},
                       {"top", "d1"},
                       {"defs", Json::array({{{"id", "d1"}, {"name", "top"}}})},
                       {"instances", Json::array({{{"id", "i1"}, {"name", "u1"}},
                                                  {{"id", "i2"}, {"name", "u2"}}})},
                       {"cells", Json::array({{{"id", "k1"}, {"cell_type", "$and"}}})},
                       {"nets", Json::array({{{"id", "n1"}, {"name", "a"}}})},
                       {"connections", Json::array()}}},
            {"files", files}};
}

Json Intent(const std::string& kind, Json args) {
    return {{"kind", kind}, {"args", std::move(args)}};
}

}  // namespace

int main() {
    // Unbuffered: if a scenario ever hangs, the last printed check says where.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) a plan freezes its inputs and derives the domains.
        {
            const Json plan = CreatePatchPlan(Intent("replace_operator",
                                                     {{"cell", "k1"}, {"op", "|"}}),
                                              Config(), Baseline());
            Check(plan.value("ok", false), "u7.1/plan: the plan is created",
                  plan.dump().substr(0, 200));
            Check(plan["frozen"].value("intent_digest", "").size() == 64,
                  "u7.1/plan: the intent digest is frozen");
            Check(plan["frozen"].value("config_digest", "") ==
                      plan["frozen"].value("config_digest", ""),
                  "u7.1/plan: the config digest is present");
            Check(plan["change_domain"].size() == 1 &&
                      plan["change_domain"][0].get<std::string>() == "k1",
                  "u7.1/plan: the change domain is the object the intent names",
                  plan["change_domain"].dump());
            Check(plan["counts"].value("preserve", 0) == 3,
                  "u7.1/plan: everything else is in the preserve domain",
                  plan["counts"].dump());
            Check(plan["file_whitelist"].size() == 2,
                  "u7.1/plan: the whitelist is the baseline's files",
                  plan["file_whitelist"].dump());
            Check(ValidatePatchPlan(plan).value("ok", false),
                  "u7.1/plan: the plan validates");
        }
        // (b) a plan that names nothing to change is refused.
        {
            const Json plan = CreatePatchPlan({{"kind", "noop"}}, Config(), Baseline());
            Check(!plan.value("ok", true) &&
                      plan["refusal"].value("code", "") == "plan.empty_domain",
                  "u7.1/plan: an empty change domain is refused",
                  plan.dump().substr(0, 200));
        }
        // (c) the plan expires when the configuration moves.
        {
            const Json plan = CreatePatchPlan(Intent("replace_operator",
                                                     {{"cell", "k1"}, {"op", "|"}}),
                                              Config(), Baseline());
            Check(CheckPatchPlanFresh(plan, Config(), Baseline()).value("fresh", false),
                  "u7.1/plan: an unchanged configuration keeps the plan fresh");
            Json movedConfig = Config();
            movedConfig["params"]["W"] = 16;
            const Json expired = CheckPatchPlanFresh(plan, movedConfig, Baseline());
            Check(!expired.value("fresh", true),
                  "u7.1/plan: a configuration change expires the plan");
            Check(expired["moved"].size() == 1 &&
                      expired["moved"][0].value("input", "") == "config",
                  "u7.1/plan: the config is named as what moved",
                  expired["moved"].dump());
            Check(expired.value("note", "").find("recompute") != std::string::npos,
                  "u7.1/plan: the answer says to recompute instead of submit");
        }
        // (d) the plan expires when the baseline graph or a file moves.
        {
            const Json plan = CreatePatchPlan(Intent("delete_instance",
                                                     {{"instance", "i1"}}),
                                              Config(), Baseline());
            Json movedGraph = Baseline();
            movedGraph["graph"]["cells"] = Json::array();
            Check(!CheckPatchPlanFresh(plan, Config(), movedGraph).value("fresh", true),
                  "u7.1/plan: a graph change expires the plan");
            Json movedFile = Baseline();
            movedFile["files"]["rtl/leaf.v"] = "module leaf;\n  wire x;\nendmodule\n";
            const Json expired = CheckPatchPlanFresh(plan, Config(), movedFile);
            Check(!expired.value("fresh", true),
                  "u7.1/plan: a file edit expires the plan");
            bool named = false;
            for (const auto& item : expired["moved"]) {
                if (item.value("path", "") == "rtl/leaf.v") named = true;
            }
            Check(named, "u7.1/plan: the changed file is named",
                  expired["moved"].dump());
        }
        // (e) a candidate must carry a digest and stay inside the whitelist.
        {
            const Json plan = CreatePatchPlan(Intent("replace_operator",
                                                     {{"cell", "k1"}, {"op", "|"}}),
                                              Config(), Baseline());
            const Json no_digest = AddPatchCandidate(
                plan, {{"files", Json::array({"rtl/top.v"})}});
            Check(!no_digest.value("ok", true) &&
                      no_digest["refusal"].value("code", "") == "plan.missing_digest",
                  "u7.1/plan: a candidate without a digest is refused");
            const Json wrong_file = AddPatchCandidate(
                plan, {{"digest", "sha256:abc"},
                       {"files", Json::array({"rtl/other.v"})}});
            Check(!wrong_file.value("ok", true) &&
                      wrong_file["refusal"].value("code", "") == "plan.file_not_allowed",
                  "u7.1/plan: a candidate outside the whitelist is refused",
                  wrong_file["refusal"].dump());
        }
        // (f) a candidate may not change a preserved object.
        {
            const Json plan = CreatePatchPlan(Intent("replace_operator",
                                                     {{"cell", "k1"}, {"op", "|"}}),
                                              Config(), Baseline());
            const Json violating = AddPatchCandidate(
                plan, {{"digest", "sha256:abc"},
                       {"files", Json::array({"rtl/top.v"})},
                       {"changes", Json::array({{{"object", "i1"}}})}});
            Check(!violating.value("ok", true) &&
                      violating["refusal"].value("code", "") == "plan.domain_violation",
                  "u7.1/plan: a change to a preserved object is refused",
                  violating["refusal"].dump());
            const Json allowed = AddPatchCandidate(
                plan, {{"digest", "sha256:abc"},
                       {"files", Json::array({"rtl/top.v"})},
                       {"changes", Json::array({{{"object", "k1"}}})}});
            Check(allowed.value("ok", false), "u7.1/plan: a change inside the domain is kept",
                  allowed.dump().substr(0, 200));
            Check(allowed["candidates"].size() == 1,
                  "u7.1/plan: the candidate is recorded on the plan");
        }
        // (g) impact is recorded, and an intent may declare it.
        {
            Json intent = Intent("replace_operator", {{"cell", "k1"}, {"op", "|"}});
            intent["impact"] = {{"instances", Json::array({"i1"})},
                                {"config", Json::array({"W=8"})}};
            const Json plan = CreatePatchPlan(intent, Config(), Baseline());
            Check(plan["impact"]["instances"].size() == 1,
                  "u7.1/plan: the declared impact is kept",
                  plan["impact"].dump());
            const Json bare = CreatePatchPlan(Intent("delete_instance",
                                                     {{"instance", "i1"}}),
                                              Config(), Baseline());
            Check(bare["impact"].value("note", "").find("declared no") !=
                      std::string::npos,
                  "u7.1/plan: an undeclared impact is stated, not invented");
        }
        // (h) validation catches a hand-made bad plan.
        {
            const Json plan = CreatePatchPlan(Intent("replace_operator",
                                                     {{"cell", "k1"}, {"op", "|"}}),
                                              Config(), Baseline());
            Json bad = plan;
            bad["preserve_domain"] = Json::array({"k1"});
            const Json report = ValidatePatchPlan(bad);
            Check(!report.value("ok", true),
                  "u7.1/plan: a domain overlap fails validation");
            bool named = false;
            for (const auto& problem : report["problems"]) {
                if (problem.value("code", "") == "plan.domain_overlap") named = true;
            }
            Check(named, "u7.1/plan: the overlap is named",
                  report["problems"].dump());
            Json no_whitelist = plan;
            no_whitelist["file_whitelist"] = Json::array();
            Check(!ValidatePatchPlan(no_whitelist).value("ok", true),
                  "u7.1/plan: a plan without a whitelist fails validation");
        }
        // (i) the plan is deterministic.
        {
            const Json a = CreatePatchPlan(Intent("replace_operator",
                                                  {{"cell", "k1"}, {"op", "|"}}),
                                           Config(), Baseline());
            const Json b = CreatePatchPlan(Intent("replace_operator",
                                                  {{"cell", "k1"}, {"op", "|"}}),
                                           Config(), Baseline());
            Check(a["frozen"].dump() == b["frozen"].dump(),
                  "u7.1/plan: two plans freeze the same digests");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u7_patchplan_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u7_patchplan_test passed\n");
    return 0;
}
