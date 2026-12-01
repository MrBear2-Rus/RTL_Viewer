// U3.2: process lowering, proven on the structures it must preserve.
//
// `proc` turns an `always` block into muxes and registers.  What must survive is
// asserted here: the replay attributes the change to the `proc` step, the register
// keeps its width, an asynchronous reset with an enable keeps both (as `$adffe`, which
// is how "reset has priority over enable" is encoded), and a synchronous reset lowers
// to a mux in front of a plain flop instead.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_reference.h"
#include "graph_edit/u2_replay.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ReplayPasses;
using sigflow::graph_edit::RunExtraPasses;
using u2_test::Check;

namespace {

bool Write(const fs::path& path, const std::string& text) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << text;
    return static_cast<bool>(output);
}

std::string Config(const std::string& top, const std::string& file) {
    return "{\n  \"schema\": \"sigflow.sgraph-project/1\",\n"
           "  \"files\": [\"" + file + "\"],\n  \"top\": \"" + top + "\",\n"
           "  \"language\": \"verilog-2005\",\n  \"device\": \"generic\",\n"
           "  \"libraries\": [\"builtin:yosys\"],\n"
           "  \"primitives\": [\"builtin:generic\"],\n  \"includes\": [],\n"
           "  \"defines\": [],\n  \"params\": {},\n"
           "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n}\n";
}

std::string Project(const fs::path& root, const std::string& design) {
    if (!Write(root / "rtl/design.v", design)) return std::string();
    if (!Write(root / "design.json", Config("top", "rtl/design.v"))) return std::string();
    return (root / "design.json").string();
}

// Counts of cells whose type starts with `prefix`.
int CellsStartingWith(const Json& graph, const std::string& prefix) {
    int count = 0;
    for (const auto& cell : graph.value("cells", Json::array())) {
        if (!cell.is_object()) continue;
        if (cell.value("cell_type", "").rfind(prefix, 0) == 0) ++count;
    }
    return count;
}

int CellsOfType(const Json& graph, const std::string& type) {
    int count = 0;
    for (const auto& cell : graph.value("cells", Json::array())) {
        if (!cell.is_object()) continue;
        if (cell.value("cell_type", "") == type) ++count;
    }
    return count;
}

// The declared width of a net by name.
int NetWidth(const Json& graph, const std::string& name) {
    for (const auto& net : graph.value("nets", Json::array())) {
        if (!net.is_object()) continue;
        if (net.value("name", "") != name) continue;
        return net.value("width", 0);
    }
    return -1;
}

// The graph of the frozen elaboration (plus a no-op clean so the call is uniform).
Json FrozenGraph(const std::string& config) {
    const Json report = RunExtraPasses(config, {"opt_clean"}, "frozen-snapshot");
    return report.value("graph", Json::object());
}

const char* kAsyncReset = R"verilog(module top(input clk, input rst, input en, input [3:0] d,
                     output reg [3:0] q);
  always @(posedge clk or posedge rst) begin
    if (rst) q <= 4'd0;
    else if (en) q <= d;
  end
endmodule
)verilog";

const char* kSyncReset = R"verilog(module top(input clk, input rst, input [3:0] d,
                     output reg [3:0] q);
  always @(posedge clk) begin
    if (rst) q <= 4'd0;
    else q <= d;
  end
endmodule
)verilog";

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    const fs::path root = fs::temp_directory_path() / "sigflow-u2-proclower";
    std::error_code ec;
    fs::remove_all(root, ec);

    // ---- 1. `proc` is where the structure appears, and the replay says why it
    //         cannot attribute the creation to a step: a JSON netlist cannot be
    //         written while processes remain, so the replay's base is after `proc`.
    {
        const std::string config = Project(root / "async", kAsyncReset);
        Check(!config.empty(), "u3.2/proc: the async-reset project is written");
        const Json replay = ReplayPasses(config);
        Check(replay.value("ok", false), "u3.2/proc: the replay runs");
        const Json unsnapshottable = replay.value("unsnapshottable", Json::array());
        std::string detail;
        for (const auto& pass : unsnapshottable) {
            if (pass.is_string() && pass.get<std::string>().rfind("proc", 0) == 0) {
                detail = pass.get<std::string>();
            }
        }
        Check(!detail.empty(),
              "u3.2/proc: the replay reports `proc` as the un-snapshottable prologue (" +
                  detail + ")");
    }

    // ---- 2. after `proc`: an asynchronous reset flop plus a mux for the enable,
    //         and the width survives.  The enable is fused into the cell only by
    //         `opt_dff`, which section 2b proves separately.
    {
        const std::string config = (root / "async/design.json").string();
        const Json graph = FrozenGraph(config);
        Check(!graph.empty(), "u3.2/proc: the elaborated graph is available");
        Check(CellsOfType(graph, "$adff") == 1,
              "u3.2/proc: the reset flop is one $adff adff=" +
                  std::to_string(CellsOfType(graph, "$adff")));
        Check(CellsOfType(graph, "$dff") == 0,
              "u3.2/proc: no plain $dff is left for this flop");
        Check(CellsStartingWith(graph, "$mux") >= 1,
              "u3.2/proc: the enable lowers to a mux in front of the flop muxes=" +
                  std::to_string(CellsStartingWith(graph, "$mux")));
        Check(NetWidth(graph, "q") == 4,
              "u3.2/proc: the four-bit register keeps its width (" +
                  std::to_string(NetWidth(graph, "q")) + ")");
        Check(NetWidth(graph, "d") == 4,
              "u3.2/proc: the four-bit data input keeps its width");

        // 2b. `opt_dff` then fuses the enable into the cell: $adff + $mux -> $adffe.
        const Json enabled = sigflow::graph_edit::RunReferencePipeline(
            config, "enable-reset");
        Check(enabled.value("ok", false),
              "u3.2/proc: the enable/reset pipeline runs " +
                  enabled.value("refusal", Json::object()).dump());
        const Json fused = enabled.value("graph", Json::object());
        Check(CellsOfType(fused, "$adffe") == 1,
              "u3.2/proc: opt_dff fuses the enable into one $adffe adffe=" +
                  std::to_string(CellsOfType(fused, "$adffe")));
        // `opt_dff` alone fuses the enable but leaves the mux it replaced as dead
        // logic; only a clean pass removes it.  Both halves are asserted, because
        // "the enable is fused" and "the design is clean" are different claims.
        Check(CellsStartingWith(fused, "$mux") ==
                  CellsStartingWith(graph, "$mux"),
              "u3.2/proc: opt_dff fuses the enable but leaves the old mux as dead "
              "logic (muxes " +
                  std::to_string(CellsStartingWith(fused, "$mux")) + ")");
        const Json cleaned = sigflow::graph_edit::RunExtraPasses(
            config, {"opt_dff", "opt_clean"}, "fuse-then-clean");
        Check(cleaned.value("ok", false), "u3.2/proc: the fuse+clean run succeeds");
        const Json clean_graph = cleaned.value("graph", Json::object());
        Check(CellsStartingWith(clean_graph, "$mux") == 0,
              "u3.2/proc: opt_clean then removes the dead mux muxes=" +
                  std::to_string(CellsStartingWith(clean_graph, "$mux")));
        Check(CellsOfType(clean_graph, "$adffe") == 1,
              "u3.2/proc: the fused cell survives the clean");
        Check(NetWidth(fused, "q") == 4,
              "u3.2/proc: the width survives the fusion");
    }

    // ---- 3. sync reset lowers to a mux in front of a plain flop ---------------
    {
        const std::string config = Project(root / "sync", kSyncReset);
        Check(!config.empty(), "u3.2/proc: the sync-reset project is written");
        const Json graph = FrozenGraph(config);
        Check(!graph.empty(), "u3.2/proc: the sync-reset graph is available");
        Check(CellsOfType(graph, "$adffe") == 0 && CellsOfType(graph, "$adff") == 0,
              "u3.2/proc: a synchronous reset creates no asynchronous cell");
        Check(CellsOfType(graph, "$dff") == 1,
              "u3.2/proc: the flop itself is a plain $dff dff=" +
                  std::to_string(CellsOfType(graph, "$dff")));
        Check(CellsStartingWith(graph, "$mux") >= 1,
              "u3.2/proc: the synchronous reset becomes a mux in front of the flop "
              "muxes=" + std::to_string(CellsStartingWith(graph, "$mux")));
        Check(NetWidth(graph, "q") == 4,
              "u3.2/proc: the width survives the synchronous lowering");
    }

    // ---- 4. a combinational process lowers to logic, not a register ----------
    {
        const std::string config = Project(
            root / "comb",
            "module top(input a, input b, input sel, output reg y);\n"
            "  always @* begin\n"
            "    if (sel) y = a;\n"
            "    else y = b;\n"
            "  end\n"
            "endmodule\n");
        Check(!config.empty(), "u3.2/proc: the combinational project is written");
        const Json graph = FrozenGraph(config);
        Check(!graph.empty(), "u3.2/proc: the combinational graph is available");
        Check(CellsStartingWith(graph, "$d") == 0,
              "u3.2/proc: a combinational always creates no register d-cells=" +
                  std::to_string(CellsStartingWith(graph, "$d")));
        Check(CellsStartingWith(graph, "$mux") >= 1,
              "u3.2/proc: the branch becomes a mux muxes=" +
                  std::to_string(CellsStartingWith(graph, "$mux")));
    }

    return u2_test::Summary("u2_proclower_test");
}
