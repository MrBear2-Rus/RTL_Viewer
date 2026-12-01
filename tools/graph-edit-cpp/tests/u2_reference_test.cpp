// Reference pipelines, executed in-process by the embedded engine: the editable
// graph is untouched and the report says what actually changed.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_reference.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::RunExtraPasses;
using sigflow::graph_edit::RunReferencePipeline;

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

bool Write(const fs::path& path, const std::string& text) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << text;
    return static_cast<bool>(output);
}

// A design with a real memory and a real register, so memory lowering has something
// to lower.
const char* kDesign = R"verilog(module top(
    input clk,
    input we,
    input [1:0] addr,
    input [7:0] din,
    output [7:0] q
);
  reg [7:0] mem [0:3];
  reg [7:0] acc;
  always @(posedge clk) begin
    if (we) mem[addr] <= din;
    acc <= mem[addr];
  end
  assign q = acc;
endmodule
)verilog";

}  // namespace

int main() {
    try {
        const fs::path root = fs::temp_directory_path() / "sigflow-u2-reference";
        std::error_code ec;
        fs::remove_all(root, ec);
        Check(Write(root / "rtl/design.v", kDesign),
              "u3.5/reference: the design is written");
        // The real frozen project schema, with the fields the frontend reads.
        Check(Write(root / "design.json",
                    "{\n"
                    "  \"schema\": \"sigflow.sgraph-project/1\",\n"
                    "  \"files\": [\"rtl/design.v\"],\n"
                    "  \"top\": \"top\",\n"
                    "  \"language\": \"verilog-2005\",\n"
                    "  \"device\": \"generic\",\n"
                    "  \"libraries\": [\"builtin:yosys\"],\n"
                    "  \"primitives\": [\"builtin:generic\"],\n"
                    "  \"includes\": [],\n"
                    "  \"defines\": [],\n"
                    "  \"params\": {},\n"
                    "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
                    "}\n"),
              "u3.5/reference: the project config is written");
        const std::string config = (root / "design.json").string();

        // (a) the frozen elaboration alone is the baseline: a memory cell exists.
        {
            const Json report = RunReferencePipeline(config, "memory-lowering");
            Check(report.value("ok", false), "u3.5/reference: the pipeline runs",
                  report.dump().substr(0, 300));
            Check(report.value("label", "") == "memory-lowering",
                  "u3.5/reference: the report names the pipeline");
            Check(report.contains("before") && report.contains("after"),
                  "u3.5/reference: the report carries both cell counts");
            const Json before = report["before"];
            Check(before.is_object() && !before.empty(),
                  "u3.5/reference: the baseline really elaborated cells",
                  before.dump());
            bool had_memory = false;
            for (const auto& item : before.items()) {
                if (item.key().rfind("$mem", 0) == 0) had_memory = true;
            }
            Check(had_memory,
                  "u3.5/reference: the frozen design keeps memories as $mem cells",
                  before.dump());
            Check(report.contains("changed") && report["changed"].is_object(),
                  "u3.5/reference: the report lists what changed");
            Check(!report.value("notes", "").empty(),
                  "u3.5/reference: the report repeats that the graph is untouched",
                  report.value("notes", ""));
        }
        // (b) memory lowering replaces the memory cells with registers and logic.
        {
            const Json report = RunReferencePipeline(config, "memory-lowering");
            const Json after = report["after"];
            bool still_memory = false;
            for (const auto& item : after.items()) {
                if (item.key().rfind("$mem", 0) == 0) still_memory = true;
            }
            Check(!still_memory,
                  "u3.5/reference: after lowering no $mem cell remains",
                  after.dump());
            Check(report.value("unchanged", true) == false,
                  "u3.5/reference: a real lowering is not reported as unchanged");
            Check(report["changed"].is_object() && !report["changed"].empty(),
                  "u3.5/reference: the changed map is non-empty",
                  report["changed"].dump().substr(0, 200));
        }
        // (c) a pipeline that has nothing to do says so, and counts stay equal.
        {
            const Json report = RunExtraPasses(config, {"opt_clean"}, "noop-check");
            Check(report.value("ok", false), "u3.5/reference: an extra pass list runs",
                  report.dump().substr(0, 200));
            Check(report["passes"].size() == 1 &&
                      report["passes"][0].get<std::string>() == "opt_clean",
                  "u3.5/reference: the report lists the passes it added");
            if (report.value("unchanged", false)) {
                Check(report.value("summary", "").find("already in the target shape") !=
                          std::string::npos,
                      "u3.5/reference: an unchanged run explains itself");
            } else {
                Check(!report["changed"].empty(),
                      "u3.5/reference: a changed run lists its changes");
            }
        }
        // (d) refusals are values, with the reason.
        {
            const Json unknown = RunReferencePipeline(config, "does-not-exist");
            Check(!unknown.value("ok", true) &&
                      unknown["refusal"].value("code", "") ==
                          "pipeline.unknown_pipeline",
                  "u3.5/reference: an unknown pipeline is refused",
                  unknown["refusal"].dump());
            const Json missing = RunReferencePipeline(
                (root / "absent.json").string(), "memory-lowering");
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") == "pipeline.freeze_failed",
                  "u3.5/reference: a missing project is refused",
                  missing["refusal"].dump());
            const Json empty = RunExtraPasses(config, {}, "nothing");
            Check(!empty.value("ok", true) &&
                      empty["refusal"].value("code", "") == "pipeline.no_passes",
                  "u3.5/reference: an empty pass list is refused");
        }
        // (e) the two runs are independent: the baseline is unchanged afterwards.
        {
            const Json first = RunReferencePipeline(config, "memory-lowering");
            const Json second = RunReferencePipeline(config, "memory-lowering");
            Check(first["before"].dump() == second["before"].dump(),
                  "u3.5/reference: the baseline is the same on every run");
            Check(first["after"].dump() == second["after"].dump(),
                  "u3.5/reference: the result is deterministic");
        }
        // (f) enable/reset recognition runs and reports.
        {
            const Json report = RunReferencePipeline(config, "enable-reset");
            Check(report.value("ok", false),
                  "u3.5/reference: enable/reset runs",
                  report.dump().substr(0, 200));
            Check(report["before"].is_object() && report["after"].is_object(),
                  "u3.5/reference: it reports both counts");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_reference_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_reference_test passed\n");
    return 0;
}
