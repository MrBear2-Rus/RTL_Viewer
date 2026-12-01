// The analysis command layer: one JSON step in, one JSON result out, no session.
// These are the questions the Python CLI used to answer; the C++ binary now answers
// them itself.
#include <cstdio>
#include <string>

#include "graph_edit/analysis_cli.h"

using sigflow::graph_edit::AnalysisCommands;
using sigflow::graph_edit::IsAnalysisCommand;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::RunAnalysisStep;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Run(const Json& step) {
    Json out;
    if (!RunAnalysisStep(step, &out)) return Json{{"handled", false}};
    return out;
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", 1}};
}

Json Conn(const std::string& owner, const std::string& pin, const std::string& direction,
          std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

// A small design with one cell, two instances and a memory-like cell.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "py"})}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"direction", "input"}, {"width", 1}},
                                         {{"id", "py"}, {"name", "y"},
                                          {"direction", "output"}, {"width", 1}}})},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u_add"},
                                              {"parent", "dtop"},
                                              {"module_ref", "add2"}},
                                             {{"id", "i2"}, {"name", "u_reg"},
                                              {"parent", "dtop"},
                                              {"module_ref", "reg1"}}})},
                  {"cells", Json::array({{{"id", "c1"}, {"name", "$and"},
                                          {"parent", "dtop"}, {"cell_type", "$and"},
                                          {"pins", Json::array()},
                                          {"params", Json::object()}}})},
                  {"nets", Json::array({Net("na", "a"), Net("ny", "y"),
                                        Net("nsum", "sum")})},
                  {"connections", Json::array()},
                  {"version", "v1"}};
    graph["connections"].push_back(Conn("pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "y", "output", {"nsum"}));
    graph["connections"].push_back(Conn("i2", "d", "input", {"nsum"}));
    graph["connections"].push_back(Conn("i2", "q", "output", {"ny"}));
    graph["connections"].push_back(Conn("py", "y", "output", {"ny"}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) the command list is published and recognised.
        {
            const Json commands = AnalysisCommands();
            Check(commands.size() >= 20, "u5.13/cli: the analysis commands are listed",
                  std::to_string(commands.size()));
            Check(IsAnalysisCommand("memory-records") && !IsAnalysisCommand("open"),
                  "u5.13/cli: session commands are not analysis commands");
            Json out;
            Check(!RunAnalysisStep(Json{{"cmd", "open"}}, &out),
                  "u5.13/cli: an unhandled command returns false");
        }
        // (b) graph analyses run from an inline graph.
        {
            const Json graph = Graph();
            const Json records = Run({{"cmd", "memory-records"}, {"graph", graph}});
            Check(records.value("cmd", "") == "memory-records" &&
                      records.contains("payload"),
                  "u5.13/cli: memory-records returns a payload",
                  records.dump().substr(0, 120));
            const Json crossings = Run({{"cmd", "clock-crossings"}, {"graph", graph}});
            Check(crossings.contains("payload"),
                  "u5.13/cli: clock-crossings returns a payload");
            const Json drivers = Run({{"cmd", "cross-drivers"}, {"graph", graph},
                                      {"definition", "top"}});
            Check(drivers.contains("payload"),
                  "u5.13/cli: cross-drivers returns a payload");
            const Json points = Run({{"cmd", "observation-points"}, {"graph", graph},
                                     {"definition", "top"}});
            Check(points["payload"].value("ok", false) &&
                      points["payload"].value("count", 0) >= 2,
                  "u5.13/cli: observation-points lists the observables",
                  points["payload"].dump().substr(0, 160));
            const Json preserve = Run({{"cmd", "preserve-domain"}, {"graph", graph},
                                       {"definition", "top"}, {"edited_owner", "u_add"}});
            Check(preserve["payload"].value("ok", false),
                  "u5.13/cli: preserve-domain runs");
            const Json cone = Run({{"cmd", "downstream-nets"}, {"graph", graph},
                                    {"definition", "top"}, {"owner", "u_add"}});
            Check(cone["payload"].value("ok", false) &&
                      cone["payload"].value("count", 0) >= 1,
                  "u5.13/cli: downstream-nets walks the cone", cone["payload"].dump());
        }
        // (c) fragment and paste plans answer with a digest and a refusal code.
        {
            const Json graph = Graph();
            const Json fragment = Run({{"cmd", "fragment-boundary"}, {"graph", graph},
                                        {"definition", "top"},
                                        {"selection", Json::array({"u_add", "u_reg"})}});
            Check(fragment["payload"].value("ok", false) &&
                      fragment["payload"].contains("digest"),
                  "u5.13/cli: fragment-boundary returns a digest",
                  fragment["payload"].dump().substr(0, 160));
            const Json refused = Run({{"cmd", "fragment-boundary"}, {"graph", graph},
                                       {"definition", "top"},
                                       {"selection", Json::array({"$and"})}});
            Check(!refused["payload"].value("ok", true) &&
                      refused["payload"]["refusal"].value("code", "") ==
                          "fragment.cell_unsupported",
                  "u5.13/cli: a cell selection is refused with its code",
                  refused["payload"].dump().substr(0, 120));
            const Json paste = Run({{"cmd", "paste-plan"}, {"graph", graph},
                                     {"definition", "top"},
                                     {"selection", Json::array({"u_add", "u_reg"})}});
            Check(paste["payload"].value("ok", false) &&
                      paste["payload"]["counts"].value("shared_nets", 0) == 1,
                  "u5.13/cli: paste-plan shares the internal net",
                  paste["payload"]["counts"].dump());
        }
        // (d) postcondition checks answer ok with a payload.
        {
            const Json graph = Graph();
            const Json connect = Run({{"cmd", "check-connect"}, {"graph", graph},
                                       {"owner", "u_reg"}, {"pin", "d"},
                                       {"src_owner", "u_add"}, {"src_pin", "y"}});
            Check(connect.value("ok", false),
                  "u5.13/cli: a landed connect is confirmed",
                  connect["payload"].dump().substr(0, 160));
            const Json wrong = Run({{"cmd", "check-connect"}, {"graph", graph},
                                     {"owner", "u_reg"}, {"pin", "d"},
                                     {"src_owner", "py"}, {"src_pin", "y"}});
            Check(!wrong.value("ok", true),
                  "u5.13/cli: a connect to the wrong source is refused");
            const Json instance = Run({{"cmd", "check-instance"}, {"graph", graph},
                                        {"definition", "top"}, {"instance", "u_add"},
                                        {"module", "add2"}});
            Check(instance.value("ok", false), "u5.13/cli: an instance check passes");
            const Json port = Run({{"cmd", "check-port"}, {"graph", graph},
                                    {"definition", "top"}, {"port", "y"},
                                    {"present", true}, {"direction", "output"},
                                    {"width", 1}});
            Check(port.value("ok", false), "u5.13/cli: a port check passes");
        }
        // (e) source scanning and expression parsing run on text.
        {
            const std::string text =
                "module m(input a, output y);\n  wire t;\n"
                "  leaf u1 (.a(a), .y(t));\n  assign y = t;\nendmodule\n";
            const Json scan = Run({{"cmd", "scan-module"}, {"text", text},
                                    {"module", "m"}});
            Check(scan.value("ok", false), "u5.13/cli: scan-module parses the text",
                  scan.dump().substr(0, 120));
            Check(scan["payload"]["modules"][0]["instances"].size() == 1,
                  "u5.13/cli: the instance is found",
                  scan["payload"]["modules"][0].dump().substr(0, 160));
            const Json expression = Run({{"cmd", "expression"}, {"text", "a & b[1:0]"}});
            Check(expression.value("ok", false), "u5.13/cli: expression parses",
                  expression.dump().substr(0, 120));
            const Json refused = Run({{"cmd", "expression"}, {"text", "f(a)"}});
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") == "expr.call_unsupported",
                  "u5.13/cli: a call is refused with its code");
        }
        // (f) classification commands answer without a graph.
        {
            const Json support = Run({{"cmd", "pass-support"}, {"command", "opt_clean"}});
            Check(support["payload"].value("event", "") == "eliminate",
                  "u5.13/cli: pass-support classifies a command",
                  support["payload"].dump());
            const Json unknown = Run({{"cmd", "pass-support"}, {"command", "abc -g AND"}});
            Check(unknown["payload"].value("support", "") == "unknown",
                  "u5.13/cli: an unknown family stays unknown");
            Json record = {{"snapshot_id", "s"}, {"config_sha", "c"},
                           {"synth_id", "default"}, {"top", "top"},
                           {"passes", Json::array({"proc"})},
                           {"files", {{"top.v", "h"}}},
                           {"definitions", {{"top", "d1"}}},
                           {"reachable", Json::array({"top"})},
                           {"layout_revision", "l1"}};
            const Json noop = Run({{"cmd", "classify-incremental"}, {"graph", record},
                                    {"previous", record}});
            Check(noop["payload"].value("decision", "") == "noop",
                  "u5.13/cli: an unchanged record classifies as noop",
                  noop["payload"].dump());
            Json changed = record;
            changed["layout_revision"] = "l2";
            const Json layout = Run({{"cmd", "classify-incremental"}, {"graph", changed},
                                      {"previous", record}});
            Check(layout["payload"].value("decision", "") == "layout_only",
                  "u5.13/cli: a layout change classifies as layout_only");
        }
        // (g) bad inputs are refusals, never exceptions.
        {
            const Json missing = Run({{"cmd", "memory-records"}});
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") == "analysis.bad_input",
                  "u5.13/cli: a missing graph is a refusal",
                  missing["refusal"].dump());
            const Json bad_text = Run({{"cmd", "memory-records"}, {"graph", 42}});
            Check(!bad_text.value("ok", true),
                  "u5.13/cli: a non-document graph is a refusal");
        }
        // (h) the template library commands answer in-process.
        {
            Json fragment = {{"schema", "sigflow.ir/fragment/1"}, {"name", "f"},
                             {"status", "preview"}, {"refusal", nullptr},
                             {"source", {{"schema", "s"}, {"mode", "frozen-config"},
                                         {"snapshot_id", "snap"},
                                         {"graph_version", "v1"}}},
                             {"definition", Json::object()},
                             {"selection", Json::array()},
                             {"ports", Json::array()}, {"nets", Json::array()},
                             {"internal_nets", Json::array()},
                             {"constants", Json::array()},
                             {"objects", Json::array()},
                             {"loop_check", Json::object()},
                             {"diagnostics", Json::array()},
                             {"capabilities", Json::object()},
                             {"limits", Json::array()}, {"preview_only", true}};
            const Json entry = Run({{"cmd", "template-entry"}, {"fragment", fragment},
                                     {"name", "tmpl"}, {"version", 1}});
            Check(entry.value("ok", false), "u5.13/cli: template-entry builds an entry",
                  entry.dump().substr(0, 140));
            const Json library = {{"schema", "sigflow.ir/component-library/1"},
                                  {"templates", Json::array({entry["payload"]["entry"]})}};
            const Json report = Run({{"cmd", "verify-library"}, {"library", library}});
            Check(report.value("ok", false), "u5.13/cli: verify-library passes",
                  report["payload"]["counts"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_analysis_cli_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_analysis_cli_test passed\n");
    return 0;
}
