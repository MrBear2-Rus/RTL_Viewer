// U3.3: combinational optimisation, proven per property.
//
// Each scenario is a design that forces exactly one transformation, so the report can
// say *which* property it measured instead of "optimisation happened".  The event
// stream is checked against the passes that actually ran, and two runs are compared
// byte for byte: a non-deterministic optimiser would show up here.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_events.h"
#include "graph_edit/u2_reference.h"
#include "graph_edit/u2_replay.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::EventsDigest;
using sigflow::graph_edit::EventsFromReplay;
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

int Count(const Json& counts, const std::string& kind) {
    return counts.is_object() && counts.contains(kind) && counts[kind].is_number_integer()
               ? counts[kind].get<int>()
               : 0;
}

// Writes a project whose single source is `rtl/design.v` and returns the config path.
std::string Project(const fs::path& root, const std::string& design) {
    if (!Write(root / "rtl/design.v", design)) return std::string();
    if (!Write(root / "design.json", Config("top", "rtl/design.v"))) return std::string();
    return (root / "design.json").string();
}

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    const fs::path root = fs::temp_directory_path() / "sigflow-u2-combopt";
    std::error_code ec;
    fs::remove_all(root, ec);

    // (a)-(c) Constant propagation and boolean simplification on these shapes happen
    // in the frontend/proc stage, not in a later `opt` pass: the frozen elaboration
    // already has no `$and`/`$or` to fold.  The honest assertion is therefore "folded",
    // plus `opt_clean` *attributed* for the dead logic, which the replay does prove.
    {
        struct Folded {
            const char* name;
            const char* design;
            const char* cell_kind;
        };
        const Folded folded[] = {
            {"constant-fold",
             "module top(input a, output y);\n  assign y = a & 1'b1;\nendmodule\n",
             "$and"},
            {"boolean-simplify",
             "module top(input b, output z);\n  assign z = b | 1'b0;\nendmodule\n",
             "$or"},
        };
        for (const auto& scenario : folded) {
            const std::string config = Project(root / scenario.name, scenario.design);
            Check(!config.empty(),
                  std::string("u3.3/combopt: the ") + scenario.name +
                      " project is written");
            const Json report =
                RunExtraPasses(config, {"opt"}, std::string(scenario.name) + "-after");
            Check(report.value("ok", false),
                  std::string("u3.3/combopt: the ") + scenario.name + " run succeeds");
            // `before` is the frozen elaboration: if the fold is already there, the
            // gate kind is absent and there is nothing left for `opt` to remove.
            Check(Count(report["before"], scenario.cell_kind) == 0,
                  std::string("u3.3/combopt: ") + scenario.name +
                      " is folded by the frontend/proc stage, so the frozen "
                      "elaboration has no " + scenario.cell_kind +
                      " (" + report["before"].dump() + ")");
            Check(Count(report["after"], scenario.cell_kind) == 0,
                  std::string("u3.3/combopt: ") + scenario.name +
                      " leaves no " + scenario.cell_kind + " afterwards");
        }
    }

    // (c) dead logic removal, attributed to the pass that did it.
    {
        const std::string config = Project(
            root / "dead-removal",
            "module top(input a, input b, output y);\n"
            "  wire dead;\n  assign dead = a & b;\n  assign y = a;\nendmodule\n");
        Check(!config.empty(), "u3.3/combopt: the dead-removal project is written");
        const Json replay = ReplayPasses(config);
        Check(replay.value("ok", false), "u3.3/combopt: the dead-removal replay runs");
        std::string detail;
        bool removed = false;
        for (const auto& step : replay["steps"]) {
            if (!step.is_object()) continue;
            const std::string pass = step.value("pass", "");
            if (pass.rfind("opt_clean", 0) != 0) continue;
            for (const auto& entry : step.value("removed", Json::array())) {
                const std::string id =
                    entry.is_string() ? entry.get<std::string>() : entry.dump();
                if (id.find("$and") == std::string::npos) continue;
                removed = true;
                detail = pass + " removed " + id;
            }
        }
        Check(removed, "u3.3/combopt: dead logic is removed by opt_clean (" + detail + ")");
    }

    // (d) sharing merge: two identical gates collapse into one.
    {
        const std::string config = Project(
            root / "share",
            "module top(input a, input b, output y, output z);\n"
            "  wire p, q;\n"
            "  assign p = a & b;\n"
            "  assign q = a & b;\n"
            "  assign y = p;\n"
            "  assign z = q;\nendmodule\n");
        const Json report =
            RunExtraPasses(config, {"opt", "opt_merge", "opt_clean"}, "sharing-merge");
        Check(Count(report["before"], "$and") == 2,
              "u3.3/combopt: two identical gates exist before (" +
                  report["before"].dump() + ")");
        Check(Count(report["after"], "$and") == 1,
              "u3.3/combopt: equal gates are merged into one (" +
                  report["after"].dump() + ")");
        Check(report["changed"].contains("$and"),
              "u3.3/combopt: the merge is reported for $and (" +
                  report["changed"].dump() + ")");
    }

    // (e) determinism and event sync on the frozen pass list.
    {
        const std::string config = Project(
            root / "sync",
            "module top(input a, input b, input en, output y);\n"
            "  wire used, unused;\n"
            "  reg acc;\n"
            "  assign used = a & b;\n"
            "  assign unused = a | b;\n"
            "  always @* acc = en ? used : 1'b0;\n"
            "  assign y = acc;\nendmodule\n");
        const Json first = ReplayPasses(config);
        const Json second = ReplayPasses(config);
        Check(first.value("ok", false) && second.value("ok", false),
              "u3.3/combopt: the replay runs twice");
        Check(first["steps"].dump() == second["steps"].dump(),
              "u3.3/combopt: two replays are identical step for step");
        const Json events = EventsFromReplay(first, 4, "rev-4", "default");
        const Json again = EventsFromReplay(second, 4, "rev-4", "default");
        Check(EventsDigest(events) == EventsDigest(again),
              "u3.3/combopt: the event stream is deterministic");
        // Every event names a pass that the frozen list really ran.
        const Json passes = first.value("passes", Json::array());
        bool all_real = true;
        for (const auto& event : events) {
            const std::string pass = event.value("pass", "");
            bool found = false;
            for (const auto& declared : passes) {
                if (declared.is_string() && declared.get<std::string>() == pass)
                    found = true;
            }
            if (!found) all_real = false;
        }
        Check(all_real,
              "u3.3/combopt: every event names a pass that actually ran (" +
                  events.dump().substr(0, 220) + ")");
        // The event count equals the number of steps that changed the cell set.
        int changed_steps = 0;
        for (const auto& step : first["steps"]) {
            const std::string kind = step.value("event", "");
            if (kind == "unchanged" || kind == "base" || kind.empty()) continue;
            ++changed_steps;
        }
        Check(static_cast<int>(events.size()) == changed_steps,
              "u3.3/combopt: events are in sync with the actual transforms (" +
                  std::to_string(events.size()) + " events, " +
                  std::to_string(changed_steps) + " changed steps)");
    }

    return u2_test::Summary("u2_combopt_test");
}
