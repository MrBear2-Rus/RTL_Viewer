#include "graph_edit/u9p_incremental.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u9p_config.h"

namespace sigflow::graph_edit::perf {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kIncrementalSchema},
            {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

struct PassSpec {
    const char* name;
    bool design_global;
    const char* why;
};

// The pass list is a *whitelist with reasons*.  A pass that is not here is treated as
// design-global by PlanPassReuse, which is the safe direction: an unknown optimisation
// might merge two modules, and "it looked local" is not a proof.
const PassSpec kPasses[] = {
    {"read_verilog", true, "the frontend reads every file into one design"},
    {"hierarchy", true, "resolves the module tree and derives parameterised modules"},
    {"proc", false, "lowers processes of one module at a time"},
    {"opt_expr", false, "constant folds cells of one module"},
    {"opt_merge", false, "merges identical cells of one module"},
    {"opt_muxtree", false, "removes redundant mux arms of one module"},
    {"opt_reduce", false, "folds wide operators of one module"},
    {"opt_dff", false, "rewrites flip-flops of one module"},
    {"opt_share", false, "shares operators of one module"},
    {"opt_mem", false, "splits memories of one module"},
    {"opt_mem_feedback", false, "rewrites memory feedback of one module"},
    {"opt_mem_priority", false, "resolves memory priority of one module"},
    {"opt_mem_widen", false, "widens narrow memories of one module"},
    {"opt_clean", true, "removes unused objects across the whole design"},
    {"opt", true, "the umbrella pass, which ends in a design-global clean"},
    {"memory_collect", false, "collects memories of one module"},
    {"memory_dff", false, "merges write registers of one module"},
    {"memory_share", false, "shares memory ports of one module"},
    {"memory_bram", true, "maps memories against the global BRAM rule set"},
    {"fsm_detect", false, "detects state registers of one module"},
    {"fsm_extract", false, "extracts a finite state machine of one module"},
    {"fsm_opt", false, "optimises one module's finite state machine"},
    {"techmap", true, "expands cells against a global map file"},
    {"flatten", true, "dissolves the module hierarchy"},
    {"abc", true, "maps combinational logic of the whole design"},
    {"miter", true, "builds one miter over the whole design"},
    {"equiv_make", true, "equivalence checking is design-global by construction"},
    {"select", true, "changes the active selection for everything after it"},
    {"write_json", true, "serialises the whole design"},
    {"write_rtlil", true, "serialises the whole design"},
    {"rename", true, "renames objects across the design"},
    {"delete", true, "deletes objects across the design"},
};

const PassSpec* FindPass(const std::string& name) {
    for (const auto& pass : kPasses) {
        if (name == pass.name) return &pass;
    }
    return nullptr;
}

std::vector<std::string> StringsOf(const Json& value) {
    std::vector<std::string> out;
    if (!value.is_array()) return out;
    for (const auto& item : value) {
        if (item.is_string()) out.push_back(item.get<std::string>());
    }
    return out;
}

}  // namespace

Json SynthesisPassTable() {
    Json passes = Json::array();
    for (const auto& pass : kPasses) {
        passes.push_back({{"pass", pass.name},
                          {"scope", pass.design_global ? "global" : "module"},
                          {"why", pass.why}});
    }
    return {{"schema", kIncrementalSchema},
            {"ok", true},
            {"passes", passes},
            {"counts", {{"passes", passes.size()}}},
            {"note", "a pass missing from this table is treated as design-global, "
                     "because an unknown optimisation may merge modules and 'it looked "
                     "local' is not a proof"}};
}

Json IncrementalSwitches() {
    return {{"schema", kIncrementalSchema},
            {"ok", true},
            {"switches",
             {{"persistent_worker", EnvFlag("SGRAPH_PERF_PERSISTENT_WORKER", true)},
              {"direct_ir", EnvFlag("SGRAPH_PERF_DIRECT_IR", false)},
              {"incremental_parse", EnvFlag("SGRAPH_PERF_INCREMENTAL_PARSE", true)},
              {"incremental_passes", IncrementalEnabled()},
              {"pass_events", PassEventsEnabled()}}},
            {"fallbacks",
             Json::array(
                 {{{"condition", "event_budget_overflow"},
                   {"action", "fall back to the inventory diff; every relation that "
                              "needed a dropped event becomes Unknown"}},
                  {{"condition", "unknown_dependency_kind"},
                   {"action", "full rebuild, as u9_deps already decides"}},
                  {{"condition", "module_set_changed"},
                   {"action", "full rebuild: the reuse argument is built on module "
                              "identity"}},
                  {{"condition", "global_pass_invalidated"},
                   {"action", "recompute that pass and every pass after it"}},
                  {{"condition", "disable_switch"},
                   {"action", "full build with the verified pipeline; the user draft and "
                              "the save gate are unchanged"}}})},
            {"note", "every switch defaults to the value from u9p_config, so one "
                     "environment variable changes one mechanism and the A/B comparison "
                     "needs no rebuild"}};
}

Json PlanPassReuse(const Json& request) {
    if (!request.is_object()) {
        return Refusal("incremental.bad_request", "the request must be an object");
    }
    const std::vector<std::string> modules = StringsOf(request.value("modules", Json()));
    const std::vector<std::string> changed = StringsOf(request.value("changed_modules", Json()));
    const std::vector<std::string> passes = StringsOf(request.value("passes", Json()));
    if (passes.empty()) {
        return Refusal("incremental.bad_request", "the request names no passes");
    }

    // A module *set* change is a hierarchy change.  Comparing the two sets is the only
    // honest way to notice a module that appeared or disappeared.
    bool module_set_changed = false;
    if (request.contains("previous_modules") && request["previous_modules"].is_array()) {
        const std::vector<std::string> previous = StringsOf(request["previous_modules"]);
        module_set_changed = std::set<std::string>(previous.begin(), previous.end()) !=
                             std::set<std::string>(modules.begin(), modules.end());
    }
    const std::set<std::string> changed_set(changed.begin(), changed.end());
    const bool nothing_changed = changed_set.empty() && !module_set_changed;

    Json decisions = Json::array();
    bool after_global = false;
    int reused_passes = 0;
    int recomputed_passes = 0;
    int reused_module_runs = 0;
    int recomputed_module_runs = 0;
    bool locality_proved = true;

    for (const std::string& name : passes) {
        const PassSpec* spec = FindPass(name);
        const bool design_global = spec == nullptr || spec->design_global;
        const std::string why =
            spec == nullptr ? "the pass is not in the reuse table, so it is treated as "
                              "design-global"
                            : spec->why;
        Json decision = {{"pass", name}, {"scope", design_global ? "global" : "module"}};
        if (module_set_changed) {
            decision["decision"] = "recompute_all";
            decision["reason"] = "the module set changed, so module identity cannot be "
                                 "used as a reuse argument";
            after_global = true;
            ++recomputed_passes;
            recomputed_module_runs += static_cast<int>(modules.size());
            locality_proved = false;
        } else if (design_global) {
            if (nothing_changed) {
                decision["decision"] = "reuse";
                decision["reason"] = why + "; nothing changed, so the pass is skipped";
                ++reused_passes;
                reused_module_runs += static_cast<int>(modules.size());
            } else {
                decision["decision"] = "recompute_all";
                decision["reason"] = why;
                after_global = true;
                ++recomputed_passes;
                recomputed_module_runs += static_cast<int>(modules.size());
            }
        } else if (after_global) {
            decision["decision"] = "recompute_all";
            decision["reason"] = "an earlier pass ran over the whole design, so this pass "
                                 "can no longer be shown module-local";
            ++recomputed_passes;
            recomputed_module_runs += static_cast<int>(modules.size());
        } else if (changed_set.empty()) {
            decision["decision"] = "reuse";
            decision["reason"] = why + "; no module changed";
            ++reused_passes;
            reused_module_runs += static_cast<int>(modules.size());
        } else {
            Json reused = Json::array();
            Json recomputed = Json::array();
            for (const std::string& module : modules) {
                if (changed_set.count(module) != 0) recomputed.push_back(module);
                else reused.push_back(module);
            }
            decision["decision"] = "recompute_modules";
            decision["reused_modules"] = reused;
            decision["recomputed_modules"] = recomputed;
            decision["reason"] = why;
            ++recomputed_passes;
            reused_module_runs += static_cast<int>(reused.size());
            recomputed_module_runs += static_cast<int>(recomputed.size());
            if (recomputed.empty()) {
                // Defensive: a "changed" module that is not in the module list would
                // otherwise produce a pass that recomputes nothing.
                decision["decision"] = "reuse";
                decision["reason"] = why + "; no listed module changed";
                ++reused_passes;
                --recomputed_passes;
            }
        }
        decisions.push_back(std::move(decision));
    }

    const bool any_reuse = reused_passes > 0 || reused_module_runs > 0;
    const bool bookkeeping_only = any_reuse && recomputed_module_runs == 0 &&
                                  reused_passes == static_cast<int>(passes.size());
    return {{"schema", kIncrementalSchema},
            {"ok", true},
            {"decisions", decisions},
            {"module_set_changed", module_set_changed},
            {"nothing_changed", nothing_changed},
            {"changed_modules", changed},
            {"locality_proved", locality_proved && !module_set_changed},
            {"counts",
             {{"passes", static_cast<int>(passes.size())},
              {"reused_passes", reused_passes},
              {"recomputed_passes", recomputed_passes},
              {"reused_module_runs", reused_module_runs},
              {"recomputed_module_runs", recomputed_module_runs},
              {"modules", static_cast<int>(modules.size())}}},
            {"fallback_to_full", recomputed_passes == static_cast<int>(passes.size()) &&
                                     reused_module_runs == 0},
            {"bookkeeping_only", bookkeeping_only},
            {"note", bookkeeping_only
                         ? "every pass was reused and every module unchanged: this run "
                           "saved a full build, but it did no incremental work either, so "
                           "it is reported as 'nothing changed' rather than a speedup"
                         : locality_proved && !module_set_changed
                               ? "the decisions follow the module scope of each pass; a "
                                 "design-global pass still defeats reuse after it"
                               : "locality could not be proved, so the caller takes the "
                                 "full path"}};
}

Json PlanEventCapture(const Json& request) {
    if (!request.is_object()) {
        return Refusal("incremental.bad_request", "the request must be an object");
    }
    const int objects = request.value("objects", 0);
    const int passes = request.value("passes", 0);
    if (objects < 0 || passes < 0) {
        return Refusal("incremental.bad_request", "object and pass counts cannot be negative");
    }
    const int budget = request.value("budget", EventBudget());
    const int inventory_budget = request.value("inventory_object_budget", 200000);
    // Upper bound, not a prediction: at most one event per object per pass.  A prediction
    // would be an invented number dressed as a measurement.
    const long long upper_bound = static_cast<long long>(objects) * passes;

    std::string mode;
    std::string completeness;
    std::string reason;
    if (!PassEventsEnabled()) {
        mode = "inventory";
        completeness = "complete_if_inventory_fits";
        reason = "pass events are switched off, so provenance comes from the inventory "
                 "diff before and after each pass";
    } else if (upper_bound <= static_cast<long long>(budget)) {
        mode = "events";
        completeness = "complete";
        reason = "the upper bound of one event per object per pass fits the budget";
    } else if (upper_bound <= static_cast<long long>(inventory_budget) * passes) {
        mode = "inventory";
        completeness = "complete_if_inventory_fits";
        reason = "the event upper bound exceeds the budget, so the inventory diff is the "
                 "affordable complete path";
    } else {
        mode = "events_truncated";
        completeness = "truncated";
        reason = "neither events nor the inventory diff fit their budgets: the capture "
                 "will overflow, and every relation that needed a dropped event is "
                 "Unknown";
    }
    return {{"schema", kIncrementalSchema},
            {"ok", true},
            {"mode", mode},
            {"expected_events_upper_bound", upper_bound},
            {"budget", budget},
            {"inventory_object_budget", inventory_budget},
            {"completeness", completeness},
            {"unknown_relations", mode == "events_truncated"},
            {"reason", reason},
            {"counts", {{"emitted", 0}, {"dropped", 0}}}};
}

Json AccountEventCapture(Json state, const Json& delta) {
    if (!state.is_object() || !state.contains("mode")) {
        return Refusal("incremental.bad_request",
                       "the state must come from PlanEventCapture");
    }
    if (!delta.is_object()) {
        return Refusal("incremental.bad_request", "the delta must be an object");
    }
    int emitted = state["counts"].value("emitted", 0) + delta.value("emitted", 0);
    int dropped = state["counts"].value("dropped", 0) + delta.value("dropped", 0);
    state["counts"]["emitted"] = emitted;
    state["counts"]["dropped"] = dropped;
    if (dropped > 0) {
        // The one rule that matters here: a dropped event can never be recovered into a
        // precise relation.  Whatever needed it stays Unknown.
        state["completeness"] = "truncated";
        state["unknown_relations"] = true;
        state["overflow"] = true;
    }
    return state;
}

Json CompareAgainstFull(const Json& incremental, const Json& full) {
    if (!incremental.is_object() || !full.is_object()) {
        return Refusal("incremental.bad_request", "both summaries must be objects");
    }
    // Dimensions whose order carries no meaning.  Connections and diagnostics are sorted
    // before comparison so a different traversal order is not reported as a difference.
    static const std::set<std::string> unordered = {"connections", "diagnostics"};
    // Automatic names and view state are genuinely cosmetic: the plan says a different
    // auto-generated name must not be reported as an inconsistency.  They are listed
    // explicitly so nothing is ignored by accident.
    static const std::set<std::string> cosmetic = {"auto_names", "names", "layout",
                                                   "appearance", "positions"};

    Json dimensions = Json::array();
    Json differences = Json::array();
    int same = 0, different = 0, missing = 0;
    std::set<std::string> keys;
    for (const auto& item : incremental.items()) keys.insert(item.key());
    for (const auto& item : full.items()) keys.insert(item.key());

    for (const std::string& key : keys) {
        if (cosmetic.count(key) != 0) {
            dimensions.push_back({{"dimension", key}, {"verdict", "ignored"}});
            continue;
        }
        const bool in_old = incremental.contains(key);
        const bool in_new = full.contains(key);
        if (!in_old || !in_new) {
            ++missing;
            dimensions.push_back({{"dimension", key},
                                  {"verdict", "missing"},
                                  {"incremental", in_old},
                                  {"full", in_new}});
            differences.push_back({{"dimension", key},
                                   {"kind", "missing"},
                                   {"detail", !in_old ? "the incremental side has no " + key
                                                      : "the full side has no " + key}});
            continue;
        }
        Json left = incremental[key];
        Json right = full[key];
        if (unordered.count(key) != 0) {
            if (left.is_array()) std::sort(left.begin(), left.end());
            if (right.is_array()) std::sort(right.begin(), right.end());
        }
        if (left == right) {
            ++same;
            dimensions.push_back({{"dimension", key}, {"verdict", "same"}});
            continue;
        }
        ++different;
        dimensions.push_back({{"dimension", key}, {"verdict", "different"}});
        // One concrete difference is more useful than a dump of both sides.
        if (left.is_array() && right.is_array()) {
            Json only_left = Json::array();
            Json only_right = Json::array();
            for (const auto& item : left) {
                if (std::find(right.begin(), right.end(), item) == right.end()) {
                    only_left.push_back(item);
                }
            }
            for (const auto& item : right) {
                if (std::find(left.begin(), left.end(), item) == left.end()) {
                    only_right.push_back(item);
                }
            }
            differences.push_back({{"dimension", key},
                                   {"kind", "entries"},
                                   {"only_incremental", only_left},
                                   {"only_full", only_right}});
        } else {
            differences.push_back({{"dimension", key}, {"kind", "value"}});
        }
    }

    const bool agrees = different == 0 && missing == 0;
    return {{"schema", kIncrementalSchema},
            {"ok", true},
            {"dimensions", dimensions},
            {"differences", differences},
            {"agrees", agrees},
            {"counts", {{"same", same}, {"different", different}, {"missing", missing}}},
            {"note", agrees
                         ? "the incremental result agrees with the full build on every "
                           "checked dimension; automatic names and layout are ignored on "
                           "purpose"
                         : "the incremental result does not agree with the full build, so "
                           "it must not be published: the full result replaces it"}};
}

Json IncrementalStatus(const Json& plan, const Json& switches) {
    if (!plan.is_object()) {
        return Refusal("incremental.bad_request", "the plan must be an object");
    }
    Json resolved = switches;
    if (!resolved.is_object() || !resolved.contains("switches")) {
        resolved = IncrementalSwitches();
    }
    const bool incremental_on =
        resolved["switches"].value("incremental_passes", IncrementalEnabled());
    const bool locality = plan.value("locality_proved", false);
    const bool full = plan.value("fallback_to_full", true);
    std::string status;
    std::string reason;
    if (!incremental_on) {
        status = "disabled";
        reason = "the incremental switch is off, so the verified full pipeline runs";
    } else if (full) {
        status = "full_rebuild";
        reason = "the plan found no pass it could reuse, so the full path runs";
    } else if (!locality) {
        status = "partial";
        reason = "some passes are reused and others are not; locality is not proved for "
                 "the whole pipeline";
    } else {
        status = "incremental";
        reason = "every decision follows a proved module scope";
    }
    return {{"schema", kIncrementalSchema},
            {"ok", true},
            {"status", status},
            {"reason", reason},
            {"incremental_used", status == "incremental" || status == "partial"},
            {"switches", resolved["switches"]},
            {"counts", plan.value("counts", Json::object())}};
}

}  // namespace sigflow::graph_edit::perf
