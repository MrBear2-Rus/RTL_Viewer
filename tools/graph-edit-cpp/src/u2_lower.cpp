#include "graph_edit/u2_lower.h"

#include <set>
#include <string>
#include <vector>

#include "graph_edit/graph.h"
#include "graph_edit/project.h"
#include "graph_edit/u2_pipeline.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json refusal = {{"code", code}, {"message", message}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) refusal[item.key()] = item.value();
    }
    return {{"schema", kLoweringSchema}, {"ok", false}, {"refusal", refusal}};
}

int CountMemoryCells(const Json& netlist) {
    int count = 0;
    const Json modules = netlist.value("modules", Json::object());
    for (const auto& module : modules.items()) {
        if (!module.value().is_object()) continue;
        const Json cells = module.value().value("cells", Json::object());
        for (const auto& cell : cells.items()) {
            if (!cell.value().is_object()) continue;
            const std::string type = cell.value().value("type", "");
            if (type.rfind("$mem", 0) == 0) ++count;
        }
    }
    return count;
}

// Which cell kinds moved, with both counts.  Only kinds that actually changed are
// reported: a table of equal numbers reads like progress that did not happen.
Json DiffCounts(const Json& before, const Json& after) {
    Json changed = Json::object();
    std::set<std::string> kinds;
    for (const auto& item : before.items()) kinds.insert(item.key());
    for (const auto& item : after.items()) kinds.insert(item.key());
    for (const auto& kind : kinds) {
        const int first = before.contains(kind) && before[kind].is_number_integer()
                              ? before[kind].get<int>() : 0;
        const int second = after.contains(kind) && after[kind].is_number_integer()
                               ? after[kind].get<int>() : 0;
        if (first == second) continue;
        changed[kind] = {{"before", first}, {"after", second}};
    }
    return changed;
}

Json IssuesOf(const Json& graph) {
    const Json issues = GraphIssues(graph);
    int errors = 0;
    int warnings = 0;
    for (const auto& issue : issues) {
        if (!issue.is_object()) continue;
        const std::string severity = issue.value("severity", "");
        if (severity == "error") ++errors;
        else if (severity == "warning") ++warnings;
    }
    return {{"total", issues.size()}, {"errors", errors}, {"warnings", warnings},
            {"items", issues}};
}

}  // namespace

Json LoweringPasses() {
    // The reference pipeline's memory list, in the same order: collect, then the dff
    // mapping, sharing, bram mapping and finally the generic map that removes the
    // last memory cells.
    return Json::array(
        {"memory_collect", "memory_dff", "memory_share", "memory_bram", "memory_map"});
}

Json LowerMemories(const std::string& config_path, const std::string& work_directory) {
    ProjectSnapshot snapshot;
    std::string error;
    if (!FreezeProject(config_path, &snapshot, &error)) {
        return Refusal("lower.freeze_failed",
                       "the project could not be frozen: " + error);
    }
    // The frozen elaboration first: it is the design the editor currently holds.
    std::string frozen_netlist;
    std::string frozen_diagnostics;
    if (!SynthesizeSnapshot(snapshot, &frozen_netlist, &frozen_diagnostics)) {
        return Refusal("lower.engine_failed",
                       "the frozen elaboration failed: " + frozen_diagnostics);
    }
    const int memories_before = CountMemoryCells(
        Json::parse(frozen_netlist, nullptr, false));
    if (memories_before == 0) {
        return Refusal("lower.no_memory",
                       "the frozen design has no memory cell to lower, so there is "
                       "nothing to bring into the editable slice");
    }
    ProjectSnapshot lowered = snapshot;
    for (const auto& pass : LoweringPasses()) {
        lowered.passes.push_back(pass.is_string() ? pass.get<std::string>() : pass.dump());
    }
    std::string netlist;
    std::string diagnostics;
    if (!SynthesizeSnapshot(lowered, &netlist, &diagnostics)) {
        return Refusal("lower.engine_failed",
                       "the memory lowering elaboration failed: " + diagnostics,
                       {{"log_tail", diagnostics.size() > 700
                                          ? diagnostics.substr(diagnostics.size() - 700)
                                          : diagnostics}});
    }
    const Json parsed = Json::parse(netlist, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return Refusal("lower.engine_failed", "the lowered netlist is not JSON");
    }
    const int memories_after = CountMemoryCells(parsed);
    // The graph the editor would hold after the transform.
    Json graph;
    std::string graph_error;
    if (!BuildGraph(lowered, netlist, &graph, &graph_error)) {
        return Refusal("lower.graph_failed",
                       "the lowered netlist could not be projected: " + graph_error);
    }
    const Json issues = IssuesOf(graph);
    Json before = CellCountsFromText(frozen_netlist);
    Json after = CellCountsFromText(netlist);
    const Json changed = DiffCounts(before, after);
    return {{"schema", kLoweringSchema},
            {"ok", true},
            {"passes", LoweringPasses()},
            {"memories_before", memories_before},
            {"memories_after", memories_after},
            {"lowered", memories_after == 0},
            {"before", before},
            {"after", after},
            {"changed", changed},
            {"graph", graph},
            {"issues", {{"total", issues.value("total", 0)},
                        {"errors", issues.value("errors", 0)},
                        {"warnings", issues.value("warnings", 0)}}},
            {"notes", "the memory lowering is Yosys' own pass sequence "
                      "(memory_collect/dff/share/bram/map); this reports the graph the "
                      "editor holds afterwards, not a hand-written replacement"},
            {"log_tail", diagnostics.size() > 600
                             ? diagnostics.substr(diagnostics.size() - 600)
                             : diagnostics},
            {"refusal", nullptr}};
}


namespace {

// The shared shape of a "transform then rebuild the editable graph" pass: the frozen
// elaboration is the before, the same snapshot plus extra passes is the after, and the
// graph is rebuilt from the after netlist.
Json TransformAndRebuild(const std::string& config_path,
                         const std::vector<std::string>& extra,
                         const std::string& label, const std::string& refusal_prefix,
                         int required_cells(const Json& netlist),
                         const std::string& nothing_message) {
    ProjectSnapshot snapshot;
    std::string error;
    if (!FreezeProject(config_path, &snapshot, &error)) {
        return Refusal(refusal_prefix + ".freeze_failed",
                       "the project could not be frozen: " + error);
    }
    std::string frozen_netlist;
    std::string frozen_diagnostics;
    if (!SynthesizeSnapshot(snapshot, &frozen_netlist, &frozen_diagnostics)) {
        return Refusal(refusal_prefix + ".engine_failed",
                       "the frozen elaboration failed: " + frozen_diagnostics);
    }
    const Json frozen = Json::parse(frozen_netlist, nullptr, false);
    if (frozen.is_discarded() || !frozen.is_object()) {
        return Refusal(refusal_prefix + ".engine_failed",
                       "the frozen netlist is not JSON");
    }
    if (required_cells(frozen) == 0) {
        return Refusal(refusal_prefix + ".no_" + label, nothing_message);
    }
    ProjectSnapshot transformed = snapshot;
    for (const auto& pass : extra) transformed.passes.push_back(pass);
    std::string netlist;
    std::string diagnostics;
    if (!SynthesizeSnapshot(transformed, &netlist, &diagnostics)) {
        return Refusal(refusal_prefix + ".engine_failed",
                       "the " + label + " elaboration failed: " + diagnostics,
                       {{"log_tail", diagnostics.size() > 700
                                          ? diagnostics.substr(diagnostics.size() - 700)
                                          : diagnostics}});
    }
    const Json parsed = Json::parse(netlist, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return Refusal(refusal_prefix + ".engine_failed",
                       "the transformed netlist is not JSON");
    }
    Json graph;
    std::string graph_error;
    if (!BuildGraph(transformed, netlist, &graph, &graph_error)) {
        return Refusal(refusal_prefix + ".graph_failed",
                       "the transformed netlist could not be projected: " + graph_error);
    }
    Json before = CellCountsFromText(frozen_netlist);
    Json after = CellCountsFromText(netlist);
    return {{"schema", kLoweringSchema},
            {"ok", true},
            {"label", label},
            {"passes", Json(extra)},
            {"before", before},
            {"after", after},
            {"changed", DiffCounts(before, after)},
            {"graph", graph},
            {"issues", {{"total", IssuesOf(graph).value("total", 0)},
                        {"errors", IssuesOf(graph).value("errors", 0)},
                        {"warnings", IssuesOf(graph).value("warnings", 0)}}},
            {"log_tail", diagnostics.size() > 600
                             ? diagnostics.substr(diagnostics.size() - 600)
                             : diagnostics},
            {"refusal", nullptr}};
}

int CountSequentialCells(const Json& netlist) {
    int count = 0;
    const Json modules = netlist.value("modules", Json::object());
    for (const auto& module : modules.items()) {
        if (!module.value().is_object()) continue;
        const Json cells = module.value().value("cells", Json::object());
        for (const auto& cell : cells.items()) {
            if (!cell.value().is_object()) continue;
            if (cell.value().value("type", "").rfind("$d", 0) == 0) ++count;
        }
    }
    return count;
}

}  // namespace

Json EnableResetPasses() { return Json::array({"opt_dff"}); }

Json RecogniseEnableReset(const std::string& config_path,
                          const std::string& work_directory) {
    const Json report = TransformAndRebuild(
        config_path, {"opt_dff"}, "register", "enable", CountSequentialCells,
        "the frozen design has no flip-flop, so there is no enable or reset to "
        "recognise");
    if (!report.value("ok", false)) return report;
    Json result = report;
    result["label"] = "enable-reset";
    // The interesting number: how many registers now carry an enable or a reset.
    int with_control = 0;
    int total = 0;
    for (const auto& item : report["after"].items()) {
        if (item.key().rfind("$d", 0) != 0) continue;
        const int count = item.value().is_number_integer() ? item.value().get<int>() : 0;
        total += count;
        if (item.key() != "$dff" && item.key() != "$dffsr") with_control += count;
    }
    result["registers_total"] = total;
    result["registers_with_enable_or_reset"] = with_control;
    result["control_recognised"] = with_control > 0;
    result["notes"] = "Yosys' opt_dff rewrites a plain flip-flop whose D input is a mux "
                      "on an enable or reset into $dffe/$adffe/$sdff*, so the graph the "
                      "editor holds afterwards names the enable and the reset instead of "
                      "a mux cloud";
    result["work"] = work_directory;
    return result;
}

}  // namespace sigflow::graph_edit
