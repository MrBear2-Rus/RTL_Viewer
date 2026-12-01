// Per-pass replay: the events are cell-identity differences between pass prefixes,
// so "this pass merged something" is evidence rather than a claim.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_replay.h"

using sigflow::graph_edit::CellIdentitiesFromText;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ReplayPasses;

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

const char* kDesign = R"verilog(module top(input a, input b, input en, output y);
  wire used;
  wire unused;          // opt_clean removes this one
  reg  acc;
  assign used = a & b;
  assign unused = a | b;
  always @* acc = en ? used : 1'b0;
  assign y = acc;
endmodule
)verilog";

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

}  // namespace

int main() {
    try {
        // (a) cell identities come from the netlist, per module.
        {
            const std::string netlist = R"({"modules":{"top":{"cells":{
                "a":{"type":"$and"},"b":{"type":"$or"}}},"leaf":{"cells":{
                "c":{"type":"$not"}}}}})";
            const Json identities = CellIdentitiesFromText(netlist);
            Check(identities.size() == 3,
                  "u4.2/replay: identities are collected across modules",
                  identities.dump());
            Check(identities[0].get<std::string>() == "leaf.c" &&
                      identities[2].get<std::string>() == "top.b",
                  "u4.2/replay: identities are module-qualified and sorted",
                  identities.dump());
            Check(CellIdentitiesFromText("not json").empty(),
                  "u4.2/replay: malformed text yields no identities");
        }
        // (b) a real replay produces one step per pass prefix.
        const fs::path root = fs::temp_directory_path() / "sigflow-u2-replay";
        std::error_code ec;
        fs::remove_all(root, ec);
        Check(Write(root / "rtl/design.v", kDesign) &&
                  Write(root / "design.json", kConfig),
              "u4.2/replay: the project is written");
        const Json report = ReplayPasses((root / "design.json").string());
        Check(report.value("ok", false), "u4.2/replay: the replay succeeds",
              report.value("refusal", Json::object()).dump());
        const Json counts = report.value("counts", Json::object());
        const int passes = counts.value("passes", -1);
        Check(passes > 0, "u4.2/replay: the frozen pass list is not empty",
              std::to_string(passes));
        const Json steps = report.value("steps", Json::array());
        const Json unsnapshottable = report.value("unsnapshottable", Json::array());
        Check(static_cast<int>(steps.size()) == passes - static_cast<int>(unsnapshottable.size()) + 1,
              "u4.2/replay: one step per measured pass plus the base",
              std::to_string(steps.size()));
        Check(steps[0].value("event", "") == "base",
              "u4.2/replay: the first step is the base elaboration");
        // (c) every step names its pass, its family and its support state.
        {
            bool named = true;
            bool classified = true;
            for (const auto& step : steps) {
                if (step.value("index", -1) == 0) continue;
                if (step.value("pass", "").empty()) named = false;
                const std::string support = step.value("support", "");
                if (support != "instrumented" && support != "unsupported" &&
                    support != "unknown") {
                    classified = false;
                }
            }
            Check(named, "u4.2/replay: every non-base step names its pass");
            Check(classified, "u4.2/replay: every step carries a support state");
        }
        // (d) at least one pass really changed the cell set, with names.
        {
            bool changed = false;
            for (const auto& step : steps) {
                const std::string event = step.value("event", "");
                if (event == "unchanged" || event == "base" || event.empty()) continue;
                changed = true;
                Check(step.contains("added") && step.contains("removed"),
                      "u4.2/replay: a changed step lists what it added and removed");
            }
            Check(changed,
                  "u4.2/replay: this design shows at least one real pass event",
                  report["events"].dump());
            Check(counts.value("events", 0) >= 1,
                  "u4.2/replay: the event count agrees");
        }
        // (e) the summary lists only passes that changed something.
        {
            const Json events = report.value("events", Json::array());
            bool all_changed = true;
            for (const auto& event : events) {
                const std::string kind = event.value("event", "");
                if (kind == "unchanged" || kind == "base") all_changed = false;
            }
            Check(all_changed, "u4.2/replay: the event list holds only real changes",
                  events.dump());
            for (const auto& event : events) {
                Check(event.contains("added") && event.contains("removed"),
                      "u4.2/replay: an event summary carries both counts");
                break;
            }
        }
        // (e2) the passes that cannot be snapshotted are named, not hidden.
        {
            const Json unsnapshottable = report.value("unsnapshottable", Json::array());
            bool mentions_hierarchy = false;
            for (const auto& pass : unsnapshottable) {
                if (pass.get<std::string>().rfind("hierarchy", 0) == 0)
                    mentions_hierarchy = true;
            }
            Check(mentions_hierarchy,
                  "u4.2/replay: the un-snapshottable prologue is reported by name",
                  unsnapshottable.dump());
            Check(report.value("notes", "").find("processes") != std::string::npos,
                  "u4.2/replay: the note explains why the prologue cannot be measured",
                  report.value("notes", ""));
        }
        // (f) a missing project is a refusal with a code.
        {
            const Json missing = ReplayPasses((root / "absent.json").string());
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") == "replay.freeze_failed",
                  "u4.2/replay: a missing project is refused",
                  missing["refusal"].dump());
        }
        // (g) the replay is deterministic.
        {
            const Json again = ReplayPasses((root / "design.json").string());
            Check(again.value("steps", Json::array()).dump() ==
                      report.value("steps", Json::array()).dump(),
                  "u4.2/replay: two replays agree step for step");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_replay_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_replay_test passed\n");
    return 0;
}
