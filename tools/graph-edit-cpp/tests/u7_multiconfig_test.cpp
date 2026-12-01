// U7.5: multi-configuration protection.  The branch this configuration does not compile,
// the `translate_off` block, the attribute carrying a constraint: all of them have to
// survive a write-back byte-identically, or the change must be narrowed / chosen.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u7_multiconfig.h"

using sigflow::graph_edit::CheckProtectedPreserved;
using sigflow::graph_edit::ExtractProtectedRegions;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanMultiConfigChange;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

const char* kSource = R"verilog(module top(input a, output y);
`ifdef WIDE
  assign y = a[7:0];
`else
  assign y = a[3:0];
`endif
  (* keep = 1 *) wire w;
`ifdef DEBUG
  initial $display("debug");
`endif
`translate_off
  always @* w = 0;
`translate_on
endmodule
)verilog";

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the protected regions are found, with their text.
        {
            const Json extracted = ExtractProtectedRegions(kSource);
            Check(extracted.value("ok", false), "u7.5/config: the scan runs",
                  extracted.dump().substr(0, 160));
            Check(extracted["counts"].value("ifdef", 0) == 2,
                  "u7.5/config: both `ifdef blocks are found",
                  extracted["counts"].dump());
            Check(extracted["counts"].value("translate_off", 0) == 1,
                  "u7.5/config: the translate_off block is found");
            Check(extracted["counts"].value("attribute", 0) == 1,
                  "u7.5/config: the attribute is found");
            bool kept_both = false;
            for (const auto& region : extracted["regions"]) {
                if (region.value("kind", "") != "ifdef") continue;
                const std::string text = region.value("text", "");
                if (text.find("a[7:0]") != std::string::npos &&
                    text.find("a[3:0]") != std::string::npos) {
                    kept_both = true;
                }
            }
            Check(kept_both,
                  "u7.5/config: the whole `ifdef ... `endif is one region, both branches "
                  "included");
        }
        // (b) an untouched file preserves everything.
        {
            const Json check = CheckProtectedPreserved(kSource, kSource);
            Check(check.value("preserved", false), "u7.5/config: an unchanged text preserves "
                                                   "every region");
            Check(check.value("missing", Json::array()).empty(),
                  "u7.5/config: nothing is missing");
        }
        // (c) deleting the inactive branch is detected.
        {
            std::string damaged = kSource;
            const std::size_t at = damaged.find("`else");
            const std::size_t end = damaged.find("`endif");
            damaged.erase(at, end - at);
            const Json check = CheckProtectedPreserved(kSource, damaged);
            Check(!check.value("preserved", true),
                  "u7.5/config: dropping the inactive branch is detected");
            Check(check["missing"].size() >= 1,
                  "u7.5/config: the lost region is listed",
                  check["missing"].dump().substr(0, 200));
            Check(check.value("note", "").find("stop compiling") != std::string::npos,
                  "u7.5/config: the note says what would break");
        }
        // (d) dropping the translate_off block is detected too.
        {
            std::string damaged = kSource;
            const std::size_t at = damaged.find("`translate_off");
            const std::size_t end = damaged.find("`translate_on");
            damaged.erase(at, end - at);
            const Json check = CheckProtectedPreserved(kSource, damaged);
            Check(!check.value("preserved", true),
                  "u7.5/config: dropping translate_off is detected");
            bool named = false;
            for (const auto& item : check["missing"]) {
                if (item.value("kind", "") == "translate_off") named = true;
            }
            Check(named, "u7.5/config: the missing kind is named");
        }
        // (e) a change outside every protected region is safe, given the config set.
        {
            const std::string text = kSource;
            const std::size_t at = text.find("module top");
            Json request = {{"configs", Json::array({"WIDE", "NARROW"})},
                            {"change_span", Json::array({static_cast<int>(at),
                                                         static_cast<int>(at + 10)})}};
            const Json plan = PlanMultiConfigChange(kSource, request);
            Check(plan.value("ok", false), "u7.5/config: an outside change is safe",
                  plan.dump().substr(0, 200));
            Check(plan.value("decision", "") == "safe",
                  "u7.5/config: the decision says safe");
            Check(plan["configs"].size() == 2,
                  "u7.5/config: the verified configuration set is carried");
        }
        // (f) a change inside a protected region demands a choice and offers a smaller one.
        {
            const std::string text = kSource;
            const std::size_t at = text.find("a[7:0]");
            Json request = {{"configs", Json::array({"NARROW"})},
                            {"change_span", Json::array({static_cast<int>(at),
                                                         static_cast<int>(at + 5)})}};
            const Json plan = PlanMultiConfigChange(kSource, request);
            Check(!plan.value("ok", true), "u7.5/config: a change inside a protected region "
                                           "is not accepted silently");
            Check(plan.value("decision", "") == "needs_choice",
                  "u7.5/config: the decision asks for a choice",
                  plan.dump().substr(0, 240));
            Check(plan["refusal"].value("code", "") == "multiconfig.change_in_protected",
                  "u7.5/config: the refusal carries its code");
            Check(plan.contains("smaller_candidate"),
                  "u7.5/config: a smaller candidate is offered",
                  plan.value("smaller_candidate", Json::object()).dump().substr(0, 200));
            Check(plan["protected"].value("kind", "") == "ifdef",
                  "u7.5/config: the protected region kind is named");
        }
        // (g) no configuration set is refused outright.
        {
            const Json plan = PlanMultiConfigChange(kSource, Json::object());
            Check(!plan.value("ok", true) &&
                      plan["refusal"].value("code", "") == "multiconfig.no_configs",
                  "u7.5/config: a change without a configuration set is refused",
                  plan["refusal"].dump());
        }
        // (h) a candidate that would delete protected text is refused with the loss listed.
        {
            std::string damaged = kSource;
            const std::size_t at = damaged.find("`translate_off");
            const std::size_t end = damaged.find("`translate_on");
            damaged.erase(at, end - at);
            Json request = {{"configs", Json::array({"WIDE"})},
                            {"candidate_text", damaged}};
            const Json plan = PlanMultiConfigChange(kSource, request);
            Check(!plan.value("ok", true),
                  "u7.5/config: a candidate that drops protected text is refused");
            Check(plan.value("decision", "") == "refused",
                  "u7.5/config: the decision is a refusal, not a choice",
                  plan.dump().substr(0, 200));
            Check(plan["refusal"].value("code", "") == "multiconfig.protected_lost",
                  "u7.5/config: the code says protected text was lost",
                  plan["refusal"].dump());
            Check(plan["lost"].size() >= 1,
                  "u7.5/config: the lost regions are listed");
        }
        // (i) an unbalanced file still reports what it found, plus a diagnostic.
        {
            const std::string broken = "module top;\n`ifdef A\n  wire w;\nendmodule\n";
            const Json extracted = ExtractProtectedRegions(broken);
            Check(extracted.value("ok", false),
                  "u7.5/config: an unbalanced file still scans");
            Check(!extracted["diagnostics"].empty(),
                  "u7.5/config: the missing endif is a diagnostic",
                  extracted["diagnostics"].dump().substr(0, 160));
            bool unterminated = false;
            for (const auto& region : extracted["regions"]) {
                if (region.value("note", "") == "unterminated") unterminated = true;
            }
            Check(unterminated, "u7.5/config: the region is marked unterminated");
        }
        // (j) the answers are deterministic.
        {
            const Json a = ExtractProtectedRegions(kSource);
            const Json b = ExtractProtectedRegions(kSource);
            Check(a.dump() == b.dump(), "u7.5/config: two scans agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u7_multiconfig_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u7_multiconfig_test passed\n");
    return 0;
}
