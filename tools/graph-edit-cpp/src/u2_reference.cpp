#include "graph_edit/u2_reference.h"

#include <string>
#include <vector>

#include "graph_edit/graph.h"
#include "graph_edit/project.h"
#include "graph_edit/u2_pipeline.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"ok", false}, {"refusal", {{"code", code}, {"message", message}}}};
}

// The frozen snapshot with extra passes appended: the same elaboration, asked to do a
// little more, and nothing published back into the session.
Json RunWithPasses(const std::string& config_path,
                   const std::vector<std::string>& extra, const std::string& label) {
    ProjectSnapshot snapshot;
    std::string error;
    if (!FreezeProject(config_path, &snapshot, &error)) {
        return Refusal("pipeline.freeze_failed",
                       "the project could not be frozen: " + error);
    }
    std::string baseline_netlist;
    std::string baseline_diagnostics;
    if (!SynthesizeSnapshot(snapshot, &baseline_netlist, &baseline_diagnostics)) {
        return Refusal("pipeline.baseline_failed",
                       "the frozen elaboration failed: " + baseline_diagnostics);
    }
    const Json before = CellCountsFromText(baseline_netlist);

    ProjectSnapshot extended = snapshot;
    for (const auto& pass : extra) extended.passes.push_back(pass);
    std::string netlist;
    std::string diagnostics;
    if (!SynthesizeSnapshot(extended, &netlist, &diagnostics)) {
        return Refusal("pipeline.run_failed",
                       "the pipeline elaboration failed: " + diagnostics);
    }
    const Json after = CellCountsFromText(netlist);
    // The engine's own log is evidence: a pipeline that changed nothing and a
    // pipeline that refused to look are different answers, and only the log tells
    // them apart.
    std::string tail = diagnostics;
    if (tail.size() > 600) tail = tail.substr(tail.size() - 600);
    Json report = PipelineReport(label, before, after, tail);
    report["passes"] = Json::array();
    for (const auto& pass : extra) report["passes"].push_back(pass);
    report["ok"] = true;
    // The rebuilt graph is part of the answer: a caller that wants to look at the
    // transformed design must not have to re-elaborate it.  A projection failure is
    // reported as such instead of leaving the key out (a missing key reads as "empty
    // graph" and that is how this was missed the first time).
    Json graph;
    std::string graph_error;
    if (BuildGraph(extended, netlist, &graph, &graph_error)) {
        report["graph"] = graph;
    } else {
        report["graph_error"] = graph_error;
    }
    return report;
}

}  // namespace

Json RunExtraPasses(const std::string& config_path,
                    const std::vector<std::string>& passes,
                    const std::string& label) {
    if (passes.empty()) {
        return Refusal("pipeline.no_passes", "no extra pass was requested");
    }
    return RunWithPasses(config_path, passes, label);
}

Json RunReferencePipeline(const std::string& config_path,
                          const std::string& pipeline) {
    const Json declared = PipelinePasses(pipeline);
    if (!declared.value("ok", false)) return declared;
    std::vector<std::string> passes;
    for (const auto& pass : declared["passes"]) {
        passes.push_back(pass.is_string() ? pass.get<std::string>() : pass.dump());
    }
    return RunWithPasses(config_path, passes, pipeline);
}

}  // namespace sigflow::graph_edit
