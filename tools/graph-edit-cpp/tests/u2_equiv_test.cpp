// Equivalence by miter and SAT: the engine's own log decides, and a candidate that
// differs must come back as not equivalent rather than as an error.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_equiv.h"

using sigflow::graph_edit::CandidateSource;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ProveEquivalent;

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
  "files": ["rtl/design.v"],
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

// a & b, written the same way twice (equivalent).
const char* kBase = R"verilog(module top(input a, input b, output y);
  assign y = a & b;
endmodule
)verilog";

}  // namespace

int main() {
    try {
        const fs::path root = fs::temp_directory_path() / "sigflow-u2-equiv";
        std::error_code ec;
        fs::remove_all(root, ec);
        Check(Write(root / "rtl/design.v", kBase) && Write(root / "design.json", kConfig),
              "u5.2/equiv: the base project is written");
        const std::string config = (root / "design.json").string();

        // (a) an identical candidate (different spelling) is equivalent.
        {
            const std::string candidate =
                "module top(input a, input b, output y);\n"
                "  wire t;\n  assign t = a & b;\n  assign y = t;\nendmodule\n";
            const Json proof = ProveEquivalent(
                config, {CandidateSource{"design.v", candidate}}, (root / "work").string());
            Check(proof.value("ok", false), "u5.2/equiv: the proof runs",
                  proof.value("refusal", Json::object()).dump());
            Check(proof.value("method", "") == "miter+sat",
                  "u5.2/equiv: the method is reported");
            Check(proof.value("equivalent", false),
                  "u5.2/equiv: a re-spelled but equal design is proved equivalent",
                  proof.value("log_tail", ""));
            Check(proof.value("top", "") == "top",
                  "u5.2/equiv: the top module is reported");
        }
        // (b) a genuinely different candidate is NOT equivalent, and not an error.
        {
            const std::string candidate =
                "module top(input a, input b, output y);\n  assign y = a | b;\nendmodule\n";
            const Json proof = ProveEquivalent(
                config, {CandidateSource{"design.v", candidate}}, (root / "work2").string());
            Check(proof.value("ok", false),
                  "u5.2/equiv: a differing candidate is still a completed proof",
                  proof.value("refusal", Json::object()).dump());
            Check(!proof.value("equivalent", true),
                  "u5.2/equiv: a differing candidate is not equivalent",
                  proof.value("log_tail", ""));
            Check(!proof.value("log_tail", "").empty(),
                  "u5.2/equiv: the engine log is kept as evidence");
        }
        // (c) no candidate, or a project without a top, is a refusal with a code.
        {
            const Json empty = ProveEquivalent(config, {}, (root / "work3").string());
            Check(!empty.value("ok", true) &&
                      empty["refusal"].value("code", "") == "equiv.no_candidate",
                  "u5.2/equiv: an empty candidate is refused",
                  empty["refusal"].dump());
            const Json missing = ProveEquivalent((root / "absent.json").string(),
                                                 {CandidateSource{"design.v", kBase}},
                                                 (root / "work4").string());
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") == "equiv.freeze_failed",
                  "u5.2/equiv: a missing project is refused",
                  missing["refusal"].dump());
        }
        // (d) a design with no outputs cannot form a miter, and says so.
        {
            Check(Write(root / "rtl/only_inputs.v",
                        "module top(input a);\nendmodule\n"),
                  "u5.2/equiv: the input-only design is written");
            const std::string config2 = (root / "only.json").string();
            Check(Write(root / "only.json",
                        std::string(kConfig)),
                  "u5.2/equiv: a second project config is written");
            const Json no_ports = ProveEquivalent(
                config2, {CandidateSource{"rtl/only_inputs.v",
                                          "module top(input a);\nendmodule\n"}},
                (root / "work5").string());
            Check(!no_ports.value("ok", true) ||
                      !no_ports.value("equivalent", true),
                  "u5.2/equiv: a miter needs outputs",
                  no_ports.value("refusal", Json::object()).dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_equiv_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_equiv_test passed\n");
    return 0;
}
