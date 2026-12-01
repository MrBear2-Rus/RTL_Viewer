// FSM records: parse the KISS2 export, keep original encodings and don't-cares, and
// report what was rejected instead of guessing a machine into existence.
#include <cstdio>
#include <string>

#include <filesystem>
#include <fstream>

#include "graph_edit/u2_fsm.h"

using sigflow::graph_edit::FsmExportRecord;
using sigflow::graph_edit::ExportFsms;
using sigflow::graph_edit::FsmReport;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ParseFsmExtractions;
using sigflow::graph_edit::ParseFsmRejections;
using sigflow::graph_edit::ParseKiss2;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

// A three-state Moore machine with original encodings and one don't-care input bit.
const char* kKiss = R"kiss(.i 2
.o 1
.p 5
.s 3
.r 00
# a comment line is ignored
00 00 01 0
01 00 10 0
10 01 01 1
11 10 00 1
-1 10 10 1
)kiss";

}  // namespace

int main() {
    try {
        // (a) the header counts and the state list are read.
        {
            const Json parsed = ParseKiss2(kKiss);
            Check(parsed.value("ok", false), "u3.5/fsm: the KISS2 file parses",
                  parsed.dump().substr(0, 160));
            Check(parsed.value("inputs", 0) == 2 && parsed.value("outputs", 0) == 1,
                  "u3.5/fsm: the declared input/output counts are read",
                  parsed.dump().substr(0, 80));
            Check(parsed.value("states_declared", 0) == 3 &&
                      parsed.value("transitions_declared", 0) == 5,
                  "u3.5/fsm: the declared state and transition counts are read");
            Check(parsed.value("reset", "") == "00",
                  "u3.5/fsm: the reset state is read", parsed.value("reset", ""));
            Check(parsed["states"].size() == 3,
                  "u3.5/fsm: every state is listed once",
                  parsed["states"].dump());
            Check(parsed["states"][0].get<std::string>() == "00",
                  "u3.5/fsm: the encodings are the original ones, not s0/s1 labels",
                  parsed["states"].dump());
        }
        // (b) transitions keep their don't-care inputs and their outputs.
        {
            const Json parsed = ParseKiss2(kKiss);
            Check(parsed["transitions"].size() == 5,
                  "u3.5/fsm: every transition line becomes a record",
                  std::to_string(parsed["transitions"].size()));
            const Json& first = parsed["transitions"][0];
            Check(first.value("input", "") == "00" && first.value("from", "") == "00" &&
                      first.value("to", "") == "01" && first.value("output", "") == "0",
                  "u3.5/fsm: a transition keeps input, from, to and output",
                  first.dump());
            const Json& care = parsed["transitions"][4];
            Check(care.value("input", "") == "-1",
                  "u3.5/fsm: a don't-care input bit stays '-', not an invented value",
                  care.dump());
        }
        // (c) a Moore state output line is recorded separately.
        {
            // `.s <state> <output>` lines carry the Moore outputs; a 4-part line is a
            // Mealy transition (input, from, to, output), which is what the parser
            // treats as a transition.
            const std::string moore = ".i 1\n.o 1\n.p 2\n.s 2\n.s s0 0\n.s s1 1\n"
                                      "0 s0 s1 0\n1 s1 s0 1\n";
            const Json parsed = ParseKiss2(moore);
            Check(parsed["state_outputs"].size() == 2,
                  "u3.5/fsm: Moore state outputs are recorded",
                  parsed["state_outputs"].dump());
            Check(parsed["states"].size() == 2 &&
                      parsed["states"][0].get<std::string>() == "s0",
                  "u3.5/fsm: Moore states come from the output lines");
        }
        // (d) the log yields the extracted FSM names and modules.
        {
            const std::string log =
                "5.1. Extracting FSM `\\top.fsm` from module `\\top'.\n"
                "5.2. Extracting FSM `\\other.fsm2` from module `\\other'.\n";
            const Json extracted = ParseFsmExtractions(log);
            Check(extracted.size() == 2, "u3.5/fsm: both extractions are read",
                  extracted.dump());
            Check(extracted[0].value("fsm", "") == "\\top.fsm" &&
                      extracted[0].value("module", "") == "\\top",
                  "u3.5/fsm: the extraction keeps Yosys' qualified names",
                  extracted[0].dump());
        }
        // (e) a rejected candidate keeps its reason and its split name.
        {
            const std::string log =
                "Warning: Not marking \\top.selfreset as FSM state register: "
                "no reset found.\n";
            const Json rejected = ParseFsmRejections(log);
            Check(rejected.size() == 1, "u3.5/fsm: the rejection is read",
                  rejected.dump());
            Check(rejected[0].value("module", "") == "top" &&
                      rejected[0].value("state", "") == "selfreset",
                  "u3.5/fsm: the qualified name is split into module and state",
                  rejected[0].dump());
            Check(rejected[0].value("reason", "").find("no reset") != std::string::npos,
                  "u3.5/fsm: the rejection keeps its reason",
                  rejected[0].value("reason", ""));
        }
        // (f) the record reports its own consistency.
        {
            const Json record = FsmExportRecord("fsm", "top", "fsm.kiss2", kKiss);
            Check(record.value("name", "") == "fsm" &&
                      record.value("module", "") == "top" &&
                      record.value("file", "") == "fsm.kiss2",
                  "u3.5/fsm: the record carries its identity");
            Check(record.value("consistent", false) &&
                      record.value("transitions_consistent", false),
                  "u3.5/fsm: a file whose counts agree is consistent",
                  record.dump().substr(0, 160));
            const std::string wrong = ".i 1\n.o 1\n.p 9\n.s 5\n00 a b 0\n";
            const Json inconsistent = FsmExportRecord("x", "m", "x.kiss2", wrong);
            Check(!inconsistent.value("consistent", true) &&
                      !inconsistent.value("transitions_consistent", true),
                  "u3.5/fsm: disagreeing declared counts are reported, not hidden",
                  inconsistent.dump().substr(0, 200));
        }
        // (g) an empty report says why, and never claims a machine.
        {
            const Json report = FsmReport(Json::array(), Json::array(), "log tail");
            Check(report.value("ok", false) && report["fsms"].empty(),
                  "u3.5/fsm: an empty report is ok with no machines");
            Check(report.value("note", "").find("not guessed at") != std::string::npos,
                  "u3.5/fsm: the empty report explains the refusal",
                  report.value("note", ""));
            Check(report["counts"].value("fsms", -1) == 0,
                  "u3.5/fsm: the counts say zero");
        }
        // (h) a non-empty report counts states and transitions across machines.
        {
            const Json first = FsmExportRecord("a", "top", "a.kiss2", kKiss);
            const Json report = FsmReport(Json::array({first, first}), Json::array(),
                                          "");
            Check(report["counts"].value("fsms", 0) == 2,
                  "u3.5/fsm: the machine count is reported");
            Check(report["counts"].value("states", 0) == 6 &&
                      report["counts"].value("transitions", 0) == 10,
                  "u3.5/fsm: states and transitions are summed",
                  report["counts"].dump());
            Check(!report.contains("note"),
                  "u3.5/fsm: a non-empty report carries no empty-note");
        }
        // (i) a KISS2 document without any transition is still readable.
        {
            const Json parsed = ParseKiss2(".i 1\n.o 0\n.p 0\n.s 0\n");
            Check(parsed.value("ok", false) && parsed["transitions"].empty(),
                  "u3.5/fsm: an empty machine parses with no transitions");
        }

        // (j) the embedded engine exports a real machine and we parse what it wrote.
        {
            namespace fs = std::filesystem;
            const fs::path root = fs::temp_directory_path() / "sigflow-u2-fsm-export";
            std::error_code ec;
            fs::remove_all(root, ec);
            fs::create_directories(root / "rtl", ec);
            // fsm_detect only marks a register whose users benefit from recoding:
            // a state register wired straight to a port, or read by a comparator, is
            // refused ("Users of register don't seem to benefit from recoding"), so
            // the state outputs come from a case statement.
            const std::string design =
                "module top(input clk, input rst, input go, output reg [1:0] y);\n"
                "  reg [1:0] s;\n"
                "  always @(posedge clk) begin\n"
                "    if (rst) s <= 2'd0;\n"
                "    else case (s)\n"
                "      2'd0: s <= go ? 2'd1 : 2'd0;\n"
                "      2'd1: s <= 2'd2;\n"
                "      default: s <= 2'd0;\n"
                "    endcase\n"
                "  end\n"
                "  always @* begin\n"
                "    case (s)\n"
                "      2'd0: y = 2'd0;\n"
                "      2'd1: y = 2'd1;\n"
                "      default: y = 2'd2;\n"
                "    endcase\n"
                "  end\n"
                "endmodule\n";
            std::ofstream( (root / "rtl/design.v").string(), std::ios::binary ) << design;
            std::ofstream( (root / "design.json").string(), std::ios::binary ) <<
                "{\n  \"schema\": \"sigflow.sgraph-project/1\",\n"
                "  \"files\": [\"rtl/design.v\"],\n  \"top\": \"top\",\n"
                "  \"language\": \"verilog-2005\",\n  \"device\": \"generic\",\n"
                "  \"libraries\": [\"builtin:yosys\"],\n"
                "  \"primitives\": [\"builtin:generic\"],\n  \"includes\": [],\n"
                "  \"defines\": [],\n  \"params\": {},\n"
                "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n}\n";
            const Json report = ExportFsms((root / "design.json").string(),
                                           (root / "work").string());
            Check(report.value("ok", false), "u3.5/fsm: the engine exports a machine",
                  report.value("ok", false)
                      ? std::string("exported")
                      : report.value("refusal", Json::object()).dump());
            const Json counts = report.value("counts", Json::object());
            Check(counts.value("fsms", 0) >= 1,
                  "u3.5/fsm: at least one machine was exported", counts.dump());
            const Json first = report["fsms"][0];
            Check(first["states"].size() >= 2,
                  "u3.5/fsm: the exported machine has states", first.dump().substr(0, 200));
            Check(first["transitions"].size() >= 1,
                  "u3.5/fsm: the exported machine has transitions");
            Check(!first.value("reset", "").empty(),
                  "u3.5/fsm: the exported machine names its reset state",
                  first.value("reset", ""));
            Check(first.value("file", "").rfind("fsm.kiss2", 0) == 0,
                  "u3.5/fsm: the record names the file it came from",
                  first.value("file", ""));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_fsm_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_fsm_test passed\n");
    return 0;
}
