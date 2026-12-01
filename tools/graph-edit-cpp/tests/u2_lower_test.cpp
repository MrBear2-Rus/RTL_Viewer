// U3.5: memory lowering brought into the editable slice.  The graph the editor holds
// afterwards has no memory cells, and the report says which pass did it.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_lower.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::EnableResetPasses;
using sigflow::graph_edit::LoweringPasses;
using sigflow::graph_edit::RecogniseEnableReset;
using sigflow::graph_edit::LowerMemories;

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

const char* kConfig = R"json({
  "schema": "sigflow.sgraph-project/1",
  "files": ["rtl/ram.v"],
  "top": "top",
  "language": "verilog-2005",
  "device": "generic",
  "libraries": ["builtin:yosys"],
  "primitives": ["builtin:generic"],
  "includes": [],
  "defines": [],
  "params": {},
  "synth": {"id": "hier-proc-optclean"}
})json";

// A 4x8 clocked RAM: memory lowering must turn it into registers and logic.
const char* kRam = R"verilog(module top(
    input clk, input we,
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

// A design with no memory at all.
const char* kComb = R"verilog(module top(input a, input b, output y);
  assign y = a & b;
endmodule
)verilog";

int CountMemoryCells(const Json& graph) {
    int count = 0;
    for (const auto& cell : graph.value("cells", Json::array())) {
        if (!cell.is_object()) continue;
        const std::string type = cell.value("cell_type", "");
        if (type.rfind("$mem", 0) == 0) ++count;
    }
    return count;
}

}  // namespace

int main() {
    try {
        // (a) the pass list is declared and ordered.
        {
            const Json passes = LoweringPasses();
            Check(passes.size() == 5, "u3.5/lower: five memory passes",
                  passes.dump());
            Check(passes[0].get<std::string>() == "memory_collect" &&
                      passes[4].get<std::string>() == "memory_map",
                  "u3.5/lower: the list starts with collect and ends with map",
                  passes.dump());
        }
        const fs::path root = fs::temp_directory_path() / "sigflow-u2-lower";
        std::error_code ec;
        fs::remove_all(root, ec);
        Check(Write(root / "rtl/ram.v", kRam) && Write(root / "design.json", kConfig),
              "u3.5/lower: the RAM project is written");

        // (b) a real memory is lowered and the resulting graph has no memory cell.
        {
            const Json report = LowerMemories((root / "design.json").string(),
                                              (root / "work").string());
            Check(report.value("ok", false), "u3.5/lower: the lowering runs",
                  report.value("refusal", Json::object()).dump());
            Check(report.value("memories_before", 0) >= 1,
                  "u3.5/lower: the frozen design had memory cells",
                  std::to_string(report.value("memories_before", 0)));
            Check(report.value("memories_after", -1) == 0,
                  "u3.5/lower: no memory cell survives the lowering",
                  std::to_string(report.value("memories_after", -1)));
            Check(report.value("lowered", false),
                  "u3.5/lower: the report marks the design as lowered");
            const Json graph = report.value("graph", Json::object());
            Check(graph.is_object() && !graph.empty(),
                  "u3.5/lower: the lowered graph is handed back");
            Check(CountMemoryCells(graph) == 0,
                  "u3.5/lower: the editable graph holds no memory cell",
                  std::to_string(CountMemoryCells(graph)));
            Check(graph.value("cells", Json::array()).size() > 0,
                  "u3.5/lower: the lowered graph still has cells");
            Check(graph.contains("connections") && graph.contains("nets"),
                  "u3.5/lower: the lowered graph is a complete document");
        }
        // (c) the change is reported per cell kind, with both counts.
        {
            const Json report = LowerMemories((root / "design.json").string(),
                                              (root / "work2").string());
            const Json changed = report.value("changed", Json::object());
            Check(changed.is_object() && !changed.empty(),
                  "u3.5/lower: the cell-kind delta is reported", changed.dump());
            bool memory_gone = false;
            for (const auto& item : changed.items()) {
                if (item.key().rfind("$mem", 0) != 0) continue;
                memory_gone = item.value().value("after", -1) == 0;
            }
            Check(memory_gone,
                  "u3.5/lower: every memory kind is reported down to zero",
                  changed.dump());
            Check(report["issues"].value("errors", -1) == 0,
                  "u3.5/lower: the lowered graph has no new error issue",
                  report["issues"].dump());
            Check(report.value("notes", "").find("Yosys") != std::string::npos,
                  "u3.5/lower: the report says whose passes produced the graph",
                  report.value("notes", ""));
        }
        // (d) a design with no memory is refused, with a reason.
        {
            Check(Write(root / "rtl/comb.v", kComb), "u3.5/lower: the combinational design is written");
            std::string comb_config = kConfig;
            const std::string ram = "rtl/ram.v";
            const std::size_t at = comb_config.find(ram);
            if (at != std::string::npos) comb_config.replace(at, ram.size(), "rtl/comb.v");
            Check(Write(root / "comb.json", comb_config),
                  "u3.5/lower: the combinational project is written");
            const Json report = LowerMemories((root / "comb.json").string(),
                                              (root / "work3").string());
            Check(!report.value("ok", true) &&
                      report["refusal"].value("code", "") == "lower.no_memory",
                  "u3.5/lower: a design without memory is refused by name",
                  report["refusal"].dump());
        }
        // (e) a missing project is refused.
        {
            const Json report = LowerMemories((root / "absent.json").string(),
                                              (root / "work4").string());
            Check(!report.value("ok", true) &&
                      report["refusal"].value("code", "") == "lower.freeze_failed",
                  "u3.5/lower: a missing project is refused",
                  report["refusal"].dump());
        }
        // (f) the lowering is deterministic.
        {
            const Json first = LowerMemories((root / "design.json").string(),
                                             (root / "work5").string());
            const Json second = LowerMemories((root / "design.json").string(),
                                              (root / "work6").string());
            Check(first["after"].dump() == second["after"].dump(),
                  "u3.5/lower: two lowerings agree on the cell counts");
            Check(first.value("graph", Json::object())
                      .value("cells", Json::array()).size() ==
                      second.value("graph", Json::object())
                          .value("cells", Json::array()).size(),
                  "u3.5/lower: two lowerings agree on the graph size");
        }

        // (g) enable/reset recognition: a plain flop with a muxed enable is rewritten.
        {
            const fs::path flop = root / "flop";
            std::error_code ignored;
            fs::remove_all(flop, ignored);
            const std::string design =
                "module top(input clk, input en, input d, output reg q);\n"
                "  always @(posedge clk) begin\n"
                "    if (en) q <= d;\n"
                "  end\n"
                "endmodule\n";
            Check(Write(flop / "rtl/flop.v", design), "u3.5/lower: the flop design is written");
            const std::string config = kConfig;
            std::string flop_config = config;
            const std::string ram = "rtl/ram.v";
            const std::size_t at = flop_config.find(ram);
            if (at != std::string::npos) flop_config.replace(at, ram.size(), "rtl/flop.v");
            Check(Write(flop / "design.json", flop_config),
                  "u3.5/lower: the flop project is written");
            const Json report = RecogniseEnableReset((flop / "design.json").string(),
                                                     (flop / "work").string());
            Check(report.value("ok", false), "u3.5/lower: enable/reset runs",
                  report.value("refusal", Json::object()).dump());
            Check(report.value("label", "") == "enable-reset",
                  "u3.5/lower: the report names the transform");
            Check(report["passes"].size() == 1 &&
                      report["passes"][0].get<std::string>() == "opt_dff",
                  "u3.5/lower: it runs opt_dff only", report["passes"].dump());
            Check(report.value("registers_with_enable_or_reset", 0) >= 1,
                  "u3.5/lower: at least one register now carries an enable",
                  report["after"].dump());
            Check(report.value("control_recognised", false),
                  "u3.5/lower: the report marks the control as recognised");
            Check(report["issues"].value("errors", -1) == 0,
                  "u3.5/lower: the rebuilt graph has no new error issue");
            const Json graph = report.value("graph", Json::object());
            Check(graph.value("cells", Json::array()).size() > 0,
                  "u3.5/lower: the rewritten graph is handed back");
            // A plain out of the frozen pass list, an enable-carrying one afterwards.
            const Json changed = report.value("changed", Json::object());
            Check(changed.is_object() && !changed.empty(),
                  "u3.5/lower: the register-kind change is reported", changed.dump());
        }
        // (h) the pass list is declared.
        {
            const Json passes = EnableResetPasses();
            Check(passes.size() == 1 && passes[0].get<std::string>() == "opt_dff",
                  "u3.5/lower: the enable/reset pass list is opt_dff", passes.dump());
        }
        // (i) a design with no flip-flop is refused, with a reason.
        {
            const fs::path comb = root / "combflop";
            std::error_code ignored;
            fs::remove_all(comb, ignored);
            Check(Write(comb / "rtl/comb.v", kComb), "u3.5/lower: the comb design is written");
            std::string comb_config = kConfig;
            const std::string ram = "rtl/ram.v";
            const std::size_t at = comb_config.find(ram);
            if (at != std::string::npos) comb_config.replace(at, ram.size(), "rtl/comb.v");
            Check(Write(comb / "design.json", comb_config),
                  "u3.5/lower: the comb project is written");
            const Json report = RecogniseEnableReset((comb / "design.json").string(),
                                                     (comb / "work").string());
            Check(!report.value("ok", true) &&
                      report["refusal"].value("code", "") == "enable.no_register",
                  "u3.5/lower: a design without a flop is refused by name",
                  report["refusal"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_lower_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_lower_test passed\n");
    return 0;
}
