// Reference pipelines: the script, the cell counts before/after, and an honest
// "nothing changed" when nothing changed.
#include <cstdio>
#include <string>

#include "graph_edit/u2_pipeline.h"

using sigflow::graph_edit::CellCountsFromText;
using sigflow::graph_edit::DffPortCounts;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PipelineNames;
using sigflow::graph_edit::PipelinePasses;
using sigflow::graph_edit::PipelineReport;
using sigflow::graph_edit::PipelineScript;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

// A tiny Yosys-shaped netlist: one $dff, one $mem, one logic cell.
const char* kNetlist = R"json({
  "modules": {
    "top": {
      "cells": {
        "c1": {"type": "$dff", "connections": {"D": "d", "Q": "q", "CLK": "clk"}},
        "c2": {"type": "$mem_v2", "connections": {"CLK": "clk"}},
        "c3": {"type": "$and", "connections": {"A": "a", "B": "b", "Y": "y"}}
      }
    },
    "leaf": {
      "cells": {
        "c4": {"type": "$dff", "connections": {"D": "x", "Q": "z", "CLK": "clk"}}
      }
    }
  }
})json";

}  // namespace

int main() {
    try {
        // (a) the three pipelines are declared with their own passes.
        {
            const Json names = PipelineNames();
            Check(names.size() == 3, "u3.5/pipeline: three reference pipelines",
                  names.dump());
            const Json memory = PipelinePasses("memory-lowering");
            Check(memory.value("ok", false) && memory["passes"].size() == 5,
                  "u3.5/pipeline: memory lowering has five passes",
                  memory["passes"].dump());
            Check(memory["passes"][0].get<std::string>() == "memory_collect" &&
                      memory["passes"][4].get<std::string>() == "memory_map",
                  "u3.5/pipeline: the memory passes keep their order");
            const Json dff = PipelinePasses("enable-reset");
            Check(dff["passes"].size() == 1 &&
                      dff["passes"][0].get<std::string>() == "opt_dff",
                  "u3.5/pipeline: enable/reset is opt_dff alone");
            const Json fsm = PipelinePasses("fsm-recoding");
            Check(fsm["passes"].size() == 4 &&
                      fsm["passes"][3].get<std::string>() == "fsm_recode",
                  "u3.5/pipeline: FSM recoding ends with fsm_recode",
                  fsm["passes"].dump());
            Check(memory["all_passes"][0].get<std::string>() == "hierarchy" &&
                      memory["all_passes"][1].get<std::string>() == "proc",
                  "u3.5/pipeline: the prologue is hierarchy plus proc",
                  memory["all_passes"].dump());
        }
        // (b) an unknown pipeline is refused by name.
        {
            const Json unknown = PipelinePasses("recode-everything");
            Check(!unknown.value("ok", true) &&
                      unknown["refusal"].value("code", "") ==
                          "pipeline.unknown_pipeline",
                  "u3.5/pipeline: an unknown pipeline is refused",
                  unknown["refusal"].dump());
        }
        // (c) the script is the documented shape, with -D and -I carried through.
        {
            const std::string script = PipelineScript(
                {"a.v", "sub/b.v"}, "top", {"SYNTH", "WIDTH=8"}, {"inc"}, {"opt_dff"},
                "after.json");
            Check(script.find("read_verilog -D SYNTH -D WIDTH=8 -I inc a.v") !=
                      std::string::npos,
                  "u3.5/pipeline: macros and include dirs come first on the read line",
                  script);
            Check(script.find("read_verilog -D SYNTH -D WIDTH=8 -I inc sub/b.v") !=
                      std::string::npos,
                  "u3.5/pipeline: every source file is read with the same flags");
            Check(script.find("hierarchy -check -top top") != std::string::npos,
                  "u3.5/pipeline: the hierarchy pass names the top");
            Check(script.find("\nproc\n") != std::string::npos,
                  "u3.5/pipeline: the proc prologue is included");
            Check(script.find("\nopt_dff\n") != std::string::npos,
                  "u3.5/pipeline: the pipeline pass is included");
            const std::string tail = "write_json after.json\n";
            Check(script.size() >= tail.size() &&
                      script.compare(script.size() - tail.size(), tail.size(), tail) == 0,
                  "u3.5/pipeline: the script ends by writing the netlist",
                  script.substr(script.size() > 40 ? script.size() - 40 : 0));
        }
        // (d) cell counts are per type across modules.
        {
            const Json counts = CellCountsFromText(kNetlist);
            Check(counts.value("$dff", 0) == 2,
                  "u3.5/pipeline: equal cells in different modules are counted together",
                  counts.dump());
            Check(counts.value("$mem_v2", 0) == 1 && counts.value("$and", 0) == 1,
                  "u3.5/pipeline: every cell type is counted", counts.dump());
            Check(CellCountsFromText("not json").empty(),
                  "u3.5/pipeline: malformed netlist text yields no counts");
        }
        // (e) sequential pin counts only look at $d* cells.
        {
            const Json ports = DffPortCounts(kNetlist);
            Check(ports.value("$dff.D", 0) == 2 && ports.value("$dff.Q", 0) == 2,
                  "u3.5/pipeline: D and Q are counted per pin",
                  ports.dump());
            Check(ports.value("$dff.CLK", 0) == 2,
                  "u3.5/pipeline: CLK is counted");
            Check(!ports.contains("$and.A"),
                  "u3.5/pipeline: a combinational cell contributes no sequential pin",
                  ports.dump());
            Check(!ports.contains("$mem_v2.CLK"),
                  "u3.5/pipeline: a memory cell is not a sequential cell here",
                  ports.dump());
        }
        // (f) the report separates what changed from what did not.
        {
            const Json before = {{"$dff", 4}, {"$mem_v2", 1}, {"$and", 2}};
            const Json after = {{"$dff", 4}, {"$and", 2}, {"$adff", 4}};
            const Json report = PipelineReport("memory-lowering", before, after, "log");
            Check(report.value("ok", false), "u3.5/pipeline: the report is ok");
            Check(report["changed"].size() == 2 &&
                      report["changed"].contains("$mem_v2") &&
                      report["changed"].contains("$adff"),
                  "u3.5/pipeline: only the kinds that moved are reported",
                  report["changed"].dump());
            Check(!report["changed"].contains("$dff") &&
                      !report["changed"].contains("$and"),
                  "u3.5/pipeline: unchanged kinds are not listed as changes");
            Check(report["changed"]["$mem_v2"].value("before", -1) == 1 &&
                      report["changed"]["$mem_v2"].value("after", -1) == 0,
                  "u3.5/pipeline: the change carries both counts",
                  report["changed"]["$mem_v2"].dump());
            Check(report.value("unchanged", true) == false,
                  "u3.5/pipeline: a report with changes is not marked unchanged");
            Check(report.value("notes", "").find("unchanged") != std::string::npos,
                  "u3.5/pipeline: the note says the frozen pass list is untouched",
                  report.value("notes", ""));
        }
        // (g) nothing changed is reported as unchanged, not as a win.
        {
            const Json counts = {{"$dff", 3}};
            const Json report = PipelineReport("enable-reset", counts, counts, "");
            Check(report.value("unchanged", false),
                  "u3.5/pipeline: an unchanged pipeline is marked unchanged");
            Check(report["changed"].empty(),
                  "u3.5/pipeline: an unchanged pipeline has no changes");
            Check(report.value("summary", "").find("already in the target shape") !=
                      std::string::npos,
                  "u3.5/pipeline: the summary says the design was already in shape",
                  report.value("summary", ""));
            Check(report["counts"].value("kinds_changed", -1) == 0,
                  "u3.5/pipeline: the counts agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_pipeline_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_pipeline_test passed\n");
    return 0;
}
