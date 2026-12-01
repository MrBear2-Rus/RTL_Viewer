// Source text patches: replace or insert one pin expression, keep every other byte.
#include <cstdio>
#include <string>

#include "graph_edit/u2_textpatch.h"

using sigflow::graph_edit::ApplyPatches;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanPinExpression;
using sigflow::graph_edit::TextPatch;
using sigflow::graph_edit::VisibleNetExpression;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

const char* kText = R"verilog(module top(input a, input b, output y);
  wire sum;
  leaf u_leaf (.a(a), .b(b), .y(sum));
  leaf u_single (
      .a(a),
      .b(b),
      .y(y)
  );
  leaf u_open ();
  assign y = sum;
endmodule
)verilog";

}  // namespace

int main() {
    try {
        // (a) an existing single-line binding is replaced in place.
        {
            const Json plan = PlanPinExpression(kText, "top", "u_leaf", "b", "sum");
            Check(plan.value("ok", false), "u5.3/patch: the plan succeeds",
                  plan.dump());
            const Json patch = plan["patches"][0];
            const std::string old_text = patch.value("old", "");
            Check(old_text.find(".b(b)") != std::string::npos,
                  "u5.3/patch: the patch spans the existing binding", old_text);
            const std::string source_text = kText;
            const std::string updated =
                ApplyPatches(source_text, {TextPatch{"x.v", patch["start"].get<size_t>(),
                                                     patch["end"].get<size_t>(), old_text,
                                                     patch["new"].get<std::string>(), ""}});
            Check(updated.find(".b(sum)") != std::string::npos,
                  "u5.3/patch: the binding now names the new expression");
            Check(updated.size() == source_text.size() +
                                         std::string(".b(sum)").size() -
                                         std::string(".b(b)").size(),
                  "u5.3/patch: only the binding bytes changed",
                  std::to_string(updated.size()));
        }
        // (b) a multi-line binding keeps its own layout.
        {
            const Json plan = PlanPinExpression(kText, "top", "u_single", "b", "sum");
            const Json patch = plan["patches"][0];
            Check(patch.value("old", "").find(".b(b)") != std::string::npos,
                  "u5.3/patch: a multi-line instance is located too",
                  patch.value("old", ""));
        }
        // (c) an absent binding is inserted before the closing parenthesis.
        {
            const Json plan = PlanPinExpression(kText, "top", "u_leaf", "en", "a & b");
            Check(plan.value("ok", false), "u5.3/patch: an insertion plans",
                  plan.dump());
            const Json patch = plan["patches"][0];
            const std::string updated = ApplyPatches(
                std::string(kText), {TextPatch{"x.v", patch["start"].get<size_t>(),
                                  patch["end"].get<size_t>(), "",
                                  patch["new"].get<std::string>(), ""}});
            Check(updated.find(", .en(a & b))") != std::string::npos,
                  "u5.3/patch: the new binding is comma separated and legal",
                  updated.substr(updated.find("u_leaf"), 80));
            Check(updated.find(".b(b)") != std::string::npos,
                  "u5.3/patch: the existing binding survives the insertion");
        }
        // (d) an instance with no bindings gets a bare binding (no leading comma).
        {
            const Json plan = PlanPinExpression(kText, "top", "u_open", "a", "a");
            const Json patch = plan["patches"][0];
            Check(patch.value("new", "").rfind(".a(a)", 0) == 0,
                  "u5.3/patch: no comma is emitted when nothing precedes",
                  patch.value("new", ""));
        }
        // (e) refusals carry a code.
        {
            const Json unknown = PlanPinExpression(kText, "top", "ghost", "a", "a");
            Check(!unknown.value("ok", true) &&
                      unknown["refusal"].value("code", "") == "patch.unknown_instance",
                  "u5.3/patch: an unknown instance is refused");
            const Json module = PlanPinExpression(kText, "ghost_mod", "u_leaf", "a", "a");
            Check(!module.value("ok", true) &&
                      module["refusal"].value("code", "") == "patch.unknown_module",
                  "u5.3/patch: an unknown module is refused");
        }
        // (f) the visible-net expression comes from the graph, or refuses.
        {
            Json graph = {{"defs", Json::array()}, {"ports", Json::array()},
                          {"instances", Json::array()}, {"cells", Json::array()},
                          {"nets", Json::array({{{"id", "n1"}, {"name", "sum"},
                                                 {"width", 1}}})},
                          {"connections", Json::array()},
                          {"top", "dtop"}};
            graph["instances"].push_back({{"id", "i1"}, {"name", "u_leaf"},
                                          {"parent", "dtop"},
                                          {"module_ref", "leaf"}});
            graph["connections"].push_back({{"owner", "i1"}, {"pin", "y"},
                                            {"parent", "dtop"},
                                            {"net_ids", Json::array({"n1"})}});
            const Json visible = VisibleNetExpression(graph, "u_leaf", "y");
            Check(visible.value("ok", false) &&
                      visible.value("expression", "") == "sum",
                  "u5.3/patch: a visible net is used by name", visible.dump());
            const Json missing = VisibleNetExpression(graph, "u_leaf", "zz");
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") == "patch.pin_unconnected",
                  "u5.3/patch: an unconnected pin is refused");
            // Two distinct nets on one pin: no single name expresses it.
            graph["nets"].push_back({{"id", "n2"}, {"name", "other"}, {"width", 1}});
            graph["connections"][0]["net_ids"] = Json::array({"n1", "n2"});
            const Json split = VisibleNetExpression(graph, "u_leaf", "y");
            Check(!split.value("ok", true) &&
                      split["refusal"].value("code", "") ==
                          "patch.bits_have_no_single_name",
                  "u5.3/patch: bits spanning two nets are refused", split.dump());
            const Json ghost = VisibleNetExpression(graph, "nobody", "y");
            Check(!ghost.value("ok", true) &&
                      ghost["refusal"].value("code", "") == "patch.unknown_owner",
                  "u5.3/patch: an unknown owner is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_textpatch_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_textpatch_test passed\n");
    return 0;
}
