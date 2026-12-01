// U3.5 capability declaration: what the editable slice offers, and what a closed
// transformation would need before it could be offered.
#include <cstdio>
#include <string>

#include "graph_edit/u2_capability.h"

using sigflow::graph_edit::CheckTransformationAllowed;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::TransformationCapabilities;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

const Json* EntryOf(const Json& table, const std::string& id) {
    for (const auto& item : table["transformations"]) {
        if (item.value("id", "") == id) return &item;
    }
    return nullptr;
}

}  // namespace

int main() {
    try {
        const Json table = TransformationCapabilities();

        // (a) the table is declared, and every entry has a state and evidence.
        {
            Check(table.value("ok", false), "u3.5/cap: the capability table builds");
            Check(table["transformations"].size() == 8,
                  "u3.5/cap: eight transformations are declared",
                  std::to_string(table["transformations"].size()));
            bool complete = true;
            for (const auto& item : table["transformations"]) {
                if (item.value("state", "").empty()) complete = false;
                if (item.value("evidence", "").empty()) complete = false;
            }
            Check(complete, "u3.5/cap: every entry names a state and its evidence");
            Check(table["counts"].value("open", 0) == 4,
                  "u3.5/cap: four transformations are open",
                  table["counts"].dump());
            Check(table["counts"].value("analysis_only", 0) == 2,
                  "u3.5/cap: two are analysis-only");
            Check(table["counts"].value("not_implemented", 0) == 1 &&
                      table["counts"].value("refused_by_design", 0) == 1,
                  "u3.5/cap: one is not implemented and one is refused by design");
        }
        // (b) memory lowering and enable/reset are open, with their evidence.
        {
            const Json memory = CheckTransformationAllowed("memory-lowering");
            Check(memory.value("ok", false) &&
                      memory.value("state", "") == "open",
                  "u3.5/cap: memory lowering is open", memory.dump().substr(0, 200));
            Check(memory.value("evidence", "").find("u2_lower") != std::string::npos,
                  "u3.5/cap: its evidence points at the implementation");
            Check(CheckTransformationAllowed("enable-reset").value("ok", false),
                  "u3.5/cap: enable/reset is open");
            Check(CheckTransformationAllowed("process-lowering").value("ok", false),
                  "u3.5/cap: process lowering is open");
            Check(CheckTransformationAllowed("flatten").value("ok", false),
                  "u3.5/cap: flatten is open");
        }
        // (c) FSM work is analysis-only: it runs, and it does not touch the graph.
        {
            const Json fsm = CheckTransformationAllowed("fsm-extract");
            Check(!fsm.value("ok", true) &&
                      fsm["refusal"].value("code", "") == "capability.analysis_only",
                  "u3.5/cap: fsm extraction is analysis-only",
                  fsm["refusal"].dump());
            Check(fsm["refusal"].value("message", "").find("untouched") !=
                      std::string::npos,
                  "u3.5/cap: the refusal says the editable graph is untouched");
            Check(CheckTransformationAllowed("fsm-recode")["refusal"].value("code", "") ==
                      "capability.analysis_only",
                  "u3.5/cap: FSM recoding is analysis-only too");
        }
        // (d) retiming is closed, and the refusal names the proof it would need.
        {
            const Json retiming = CheckTransformationAllowed("retiming");
            Check(!retiming.value("ok", true),
                  "u3.5/cap: retiming is refused");
            const Json refusal = retiming["refusal"];
            Check(refusal.value("code", "") == "capability.not_implemented",
                  "u3.5/cap: retiming is not implemented", refusal.dump());
            Check(refusal.value("required_proof", "") == "state mapping",
                  "u3.5/cap: the refusal names the required proof",
                  refusal.value("required_proof", ""));
            Check(refusal.value("message", "").find("state-mapping") != std::string::npos,
                  "u3.5/cap: the refusal explains why", refusal.value("message", ""));
            const Json* entry = EntryOf(table, "retiming");
            Check(entry != nullptr && entry->value("state", "") == "not_implemented" &&
                      entry->value("required_proof", "") == "state mapping",
                  "u3.5/cap: the table carries the same required proof");
        }
        // (e) techmap is refused by design, not "not implemented".
        {
            const Json techmap = CheckTransformationAllowed("techmap");
            Check(!techmap.value("ok", true) &&
                      techmap["refusal"].value("code", "") ==
                          "capability.not_implemented" &&
                      techmap["refusal"].value("state", "") == "refused_by_design",
                  "u3.5/cap: techmap is refused by design",
                  techmap["refusal"].dump());
            Check(!techmap["refusal"].contains("required_proof"),
                  "u3.5/cap: a by-design refusal demands no proof, it is out of range");
        }
        // (f) an undeclared transformation is refused by name.
        {
            const Json unknown = CheckTransformationAllowed("teleport");
            Check(!unknown.value("ok", true) &&
                      unknown["refusal"].value("code", "") == "capability.unknown",
                  "u3.5/cap: an undeclared transformation is refused",
                  unknown["refusal"].dump());
        }
        // (g) the table says there is no partial state.
        {
            Check(table.value("note", "").find("partially available") !=
                      std::string::npos,
                  "u3.5/cap: the table rules out a partial state explicitly",
                  table.value("note", ""));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_capability_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_capability_test passed\n");
    return 0;
}
