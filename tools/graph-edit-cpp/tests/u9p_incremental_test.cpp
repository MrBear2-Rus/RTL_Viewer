// Performance U9.3: incremental synthesis, provenance capture and the differential gate.
// The checks that matter are the conservative ones: an unproved scope must fall back to a
// full rebuild, a dropped event must never be upgraded to precise, and an incremental
// result that disagrees with the full build must not be published.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u9p_incremental.h"

using sigflow::graph_edit::perf::AccountEventCapture;
using sigflow::graph_edit::perf::CompareAgainstFull;
using sigflow::graph_edit::perf::IncrementalStatus;
using sigflow::graph_edit::perf::IncrementalSwitches;
using sigflow::graph_edit::perf::Json;
using sigflow::graph_edit::perf::PlanEventCapture;
using sigflow::graph_edit::perf::PlanPassReuse;
using sigflow::graph_edit::perf::SynthesisPassTable;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

const Json& DecisionOf(const Json& plan, const std::string& pass) {
    static const Json missing = Json::object();
    for (const auto& decision : plan["decisions"]) {
        if (decision.value("pass", std::string()) == pass) return decision;
    }
    return missing;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the pass table is a whitelist with scopes, and the pipeline's global passes
        // are the ones that really do reach the whole design.
        {
            const Json table = SynthesisPassTable();
            Check(table.value("ok", false) && table["passes"].size() > 20,
                  "u9.3/pass: the reuse table lists the pipeline",
                  table["counts"].dump());
            bool flatten_global = false;
            bool proc_module = false;
            bool unknown_absent = true;
            for (const auto& pass : table["passes"]) {
                const std::string name = pass.value("pass", std::string());
                if (name == "flatten") {
                    flatten_global = pass.value("scope", std::string()) == "global";
                }
                if (name == "proc") proc_module = pass.value("scope", std::string()) == "module";
                if (name == "abc2") unknown_absent = false;
            }
            Check(flatten_global, "u9.3/pass: flatten is design-global");
            Check(proc_module, "u9.3/pass: proc is module-local");
            Check(unknown_absent, "u9.3/pass: the table is a whitelist, not a guess");
        }

        // (b) a module-local pass recomputes only the changed module, and a global pass
        // before a local one defeats reuse for everything downstream.
        {
            const Json plan =
                PlanPassReuse({{"modules", {"top", "alu", "reg"}},
                               {"changed_modules", {"alu"}},
                               {"passes", {"proc", "flatten", "opt_dff"}}});
            Check(plan.value("ok", false), "u9.3/pass: the plan is produced", plan.dump());
            const Json& proc = DecisionOf(plan, "proc");
            Check(proc.value("decision", std::string()) == "recompute_modules",
                  "u9.3/pass: proc recomputes only the modules that changed", proc.dump());
            const Json& recomputed = proc["recomputed_modules"];
            const Json& reused = proc["reused_modules"];
            Check(recomputed.size() == 1 && recomputed[0] == "alu",
                  "u9.3/pass: the changed module is the one recomputed",
                  recomputed.dump());
            Check(reused.size() == 2, "u9.3/pass: the unchanged modules are reused",
                  reused.dump());
            Check(DecisionOf(plan, "flatten").value("decision", std::string()) ==
                      "recompute_all",
                  "u9.3/pass: a global pass recomputes the whole design");
            Check(DecisionOf(plan, "opt_dff")
                          .value("reason", std::string())
                          .find("earlier pass") != std::string::npos,
                  "u9.3/pass: a local pass after a global one falls back too, with a reason",
                  DecisionOf(plan, "opt_dff").dump());
            Check(plan.value("locality_proved", false),
                  "u9.3/pass: locality is proved for the module-local prefix");
            Check(plan["counts"].value("reused_module_runs", 0) == 2,
                  "u9.3/pass: the reused runs are counted", plan["counts"].dump());
        }

        // (c) a pass outside the table is treated as design-global: "it looked local" is
        // not a proof.
        {
            const Json plan = PlanPassReuse({{"modules", {"top", "alu"}},
                                             {"changed_modules", {"alu"}},
                                             {"passes", {"some_new_optimisation"}}});
            Check(DecisionOf(plan, "some_new_optimisation").value("scope", std::string()) ==
                      "global",
                  "u9.3/pass: an unknown pass is design-global",
                  DecisionOf(plan, "some_new_optimisation").dump());
            Check(DecisionOf(plan, "some_new_optimisation")
                          .value("decision", std::string()) == "recompute_all",
                  "u9.3/pass: so it recomputes everything");
        }

        // (d) a change to the module *set* is a hierarchy change: no locality at all.
        {
            const Json plan =
                PlanPassReuse({{"modules", {"top", "alu", "div"}},
                               {"previous_modules", {"top", "alu"}},
                               {"changed_modules", {}},
                               {"passes", {"proc", "opt"}}});
            Check(plan.value("module_set_changed", false),
                  "u9.3/pass: a new module is noticed as a hierarchy change");
            Check(!plan.value("locality_proved", true),
                  "u9.3/pass: and it defeats the reuse argument");
            Check(DecisionOf(plan, "proc").value("decision", std::string()) ==
                      "recompute_all",
                  "u9.3/pass: the first pass already recomputes everything");
        }

        // (e) nothing changed is not a speedup claim: every pass is reused, but the run did
        // no work either, and the plan says so.
        {
            const Json plan = PlanPassReuse({{"modules", {"top", "alu"}},
                                             {"changed_modules", {}},
                                             {"passes", {"proc", "flatten"}}});
            Check(plan.value("nothing_changed", false), "u9.3/pass: the no-change case is named");
            Check(plan.value("bookkeeping_only", false),
                  "u9.3/pass: a decision that recomputes nothing is not called an "
                  "optimisation",
                  plan.dump().substr(0, 200));
            Check(plan["counts"].value("recomputed_passes", -1) == 0,
                  "u9.3/pass: no pass runs", plan["counts"].dump());
        }

        // (f) a request that names no pass is a refusal, not an empty plan.
        {
            const Json plan = PlanPassReuse({{"modules", {"top"}}, {"passes", Json::array()}});
            Check(!plan.value("ok", true) &&
                      plan["refusal"].value("code", std::string()) ==
                          "incremental.bad_request",
                  "u9.3/pass: a plan without passes is refused");
        }

        // (g) the event budget is an upper bound, and the mode follows from it.
        {
            const Json small = PlanEventCapture({{"objects", 100}, {"passes", 10}});
            Check(small.value("mode", std::string()) == "events",
                  "u9.3/events: a small design is captured with per-pass events",
                  small.dump().substr(0, 200));
            Check(small.value("expected_events_upper_bound", -1) == 1000,
                  "u9.3/events: the bound is objects x passes, not a prediction");
            Check(small.value("completeness", std::string()) == "complete",
                  "u9.3/events: the capture is declared complete");

            const Json mid =
                PlanEventCapture({{"objects", 1000}, {"passes", 1}, {"budget", 500}});
            Check(mid.value("mode", std::string()) == "inventory",
                  "u9.3/events: over the event budget, the inventory diff is chosen",
                  mid.dump().substr(0, 200));

            const Json huge = PlanEventCapture(
                {{"objects", 1000000}, {"passes", 10}, {"budget", 100000},
                 {"inventory_object_budget", 1000}});
            Check(huge.value("mode", std::string()) == "events_truncated",
                  "u9.3/events: when neither fits, truncation is declared", huge.dump());
            Check(huge.value("unknown_relations", false),
                  "u9.3/events: a truncated capture cannot report precise provenance");
            Check(huge.value("completeness", std::string()) == "truncated",
                  "u9.3/events: the completeness flag says truncated");
        }

        // (h) a dropped event keeps the whole capture truncated: an overflow is never
        // recovered into precision.
        {
            Json state = PlanEventCapture({{"objects", 100}, {"passes", 10}});
            state = AccountEventCapture(state, {{"emitted", 800}, {"dropped", 0}});
            Check(state.value("completeness", std::string()) == "complete",
                  "u9.3/events: a capture inside the budget stays complete");
            state = AccountEventCapture(state, {{"emitted", 200}, {"dropped", 5}});
            Check(state.value("completeness", std::string()) == "truncated" &&
                      state.value("unknown_relations", false),
                  "u9.3/events: five dropped events truncate the whole capture",
                  state.dump().substr(0, 240));
            Check(state["counts"].value("dropped", 0) == 5,
                  "u9.3/events: the drop count is kept");
        }

        // (i) the differential gate: same content in a different order is the same result,
        // a cosmetic name is ignored, and a real difference blocks publication.
        {
            const Json left = {{"ports", {{"clk", "input"}, {"q", "output"}}},
                               {"connections", Json::array({"a->b", "c->d"})},
                               {"diagnostics", Json::array({"w1", "w2"})},
                               {"names", {{"cell_1", "auto_17"}}}};
            const Json right = {{"ports", {{"clk", "input"}, {"q", "output"}}},
                                {"connections", Json::array({"c->d", "a->b"})},
                                {"diagnostics", Json::array({"w2", "w1"})},
                                {"names", {{"cell_1", "auto_93"}}}};
            const Json same = CompareAgainstFull(left, right);
            Check(same.value("agrees", false),
                  "u9.3/diff: a different order and a different automatic name agree",
                  same.dump().substr(0, 240));
            Check(same["differences"].empty(),
                  "u9.3/diff: no difference is invented");

            Json broken = right;
            broken["connections"] = Json::array({"c->d"});
            const Json differs = CompareAgainstFull(left, broken);
            Check(!differs.value("agrees", true),
                  "u9.3/diff: a missing connection blocks publication");
            Check(differs.value("counts", Json::object()).value("different", 0) == 1,
                  "u9.3/diff: the dimension that differs is counted",
                  differs["counts"].dump());
            Check(differs["differences"][0].value("dimension", std::string()) ==
                      "connections",
                  "u9.3/diff: and it is named", differs["differences"][0].dump());

            Json missing = right;
            missing.erase("ports");
            const Json incomplete = CompareAgainstFull(left, missing);
            Check(!incomplete.value("agrees", true) &&
                      incomplete["counts"].value("missing", 0) == 1,
                  "u9.3/diff: a dimension the caller forgot is refused, not ignored",
                  incomplete["counts"].dump());
        }

        // (j) the switches are individually controllable and the status says which path
        // runs.
        {
            const Json switches = IncrementalSwitches();
            Check(switches.contains("switches") && switches.contains("fallbacks"),
                  "u9.3/switch: the switches and their fallbacks are declared",
                  switches.dump().substr(0, 200));
            const Json disabled =
                IncrementalStatus(Json::object(),
                                  {{"switches", {{"incremental_passes", false}}}});
            Check(disabled.value("status", std::string()) == "disabled",
                  "u9.3/switch: a disabled switch reports the full path",
                  disabled.dump());

            const Json plan = PlanPassReuse({{"modules", {"top", "alu"}},
                                             {"changed_modules", {"alu"}},
                                             {"passes", {"proc"}}});
            const Json status =
                IncrementalStatus(plan, {{"switches", {{"incremental_passes", true}}}});
            Check(status.value("status", std::string()) == "incremental",
                  "u9.3/switch: a proved plan reports the incremental path", status.dump());
            Check(status.value("incremental_used", false),
                  "u9.3/switch: and says incremental work was actually used");

            const Json full_plan = PlanPassReuse({{"modules", {"top"}},
                                                  {"changed_modules", {"top"}},
                                                  {"passes", {"flatten"}}});
            const Json full_status =
                IncrementalStatus(full_plan, {{"switches", {{"incremental_passes", true}}}});
            Check(full_status.value("status", std::string()) == "full_rebuild",
                  "u9.3/switch: a plan with no reuse reports the full rebuild",
                  full_status.dump());
        }
    } catch (const std::exception& error) {
        std::printf("FAIL u9.3: unexpected exception: %s\n", error.what());
        ++g_failures;
    }

    std::printf("SUMMARY u9.3-incremental: %s\n",
                g_failures == 0 ? "all checks passed" : "failures");
    return g_failures == 0 ? 0 : 1;
}
