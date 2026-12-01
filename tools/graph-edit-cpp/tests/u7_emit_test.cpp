// U7.8: component emission.  A gate becomes an expression, a word-level cell a template, a
// subgraph a wrapper; declarations, ports, dependencies and files travel as one group, the
// four-state statement is explicit, and the form note says what synthesis may fold away.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u7_emit.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanComponentEmission;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Request(const std::string& kind, const std::string& name, const std::string& type) {
    Json request = Json::object();
    request["kind"] = kind;
    request["name"] = name;
    request["cell_type"] = type;
    return request;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) a base gate becomes an expression.
        {
            Json request = Request("gate", "and_gate", "$and");
            Json operands = Json::array();
            operands.push_back("a");
            operands.push_back("b");
            request["operands"] = operands;
            request["output"] = "y";
            const Json plan = PlanComponentEmission(request);
            Check(plan.value("ok", false), "u7.8/emit: the gate emits",
                  plan.dump().substr(0, 200));
            Check(plan.value("mode", "") == "expression",
                  "u7.8/emit: the mode is an expression");
            Check(plan.value("expression", "") == "a & b",
                  "u7.8/emit: the expression is the operator applied to its operands",
                  plan.value("expression", ""));
            Check(plan.value("rtl", "").find("assign y = a & b;") != std::string::npos,
                  "u7.8/emit: the emitted RTL is an assign",
                  plan.value("rtl", ""));
            Check(plan["files"].size() == 1 &&
                      plan["files"][0].value("group", "") == "emission",
                  "u7.8/emit: the file is part of the emission group",
                  plan["files"].dump());
        }
        // (b) every gate declares four-state preservation with its constructs.
        {
            for (const char* type : {"$and", "$or", "$xor", "$not"}) {
                Json request = Request("gate", "g", type);
                const Json plan = PlanComponentEmission(request);
                if (!plan.value("ok", false)) {
                    Check(false, std::string("u7.8/emit: ") + type + " emits",
                          plan["refusal"].dump());
                    continue;
                }
                Check(plan["four_state"].value("preserved", false),
                      std::string("u7.8/emit: ") + type + " declares four-state preserved");
            }
        }
        // (c) a word-level cell becomes a template with an explicit width.
        {
            Json request = Request("word", "adder8", "$add");
            request["width"] = 8;
            const Json plan = PlanComponentEmission(request);
            Check(plan.value("ok", false), "u7.8/emit: the word cell emits",
                  plan.dump().substr(0, 200));
            Check(plan.value("mode", "") == "template",
                  "u7.8/emit: the mode is a template");
            Check(plan.value("rtl", "").find("module adder8") != std::string::npos,
                  "u7.8/emit: the template is a module",
                  plan.value("rtl", ""));
            Check(plan.value("rtl", "").find("parameter W = 8") != std::string::npos,
                  "u7.8/emit: the width is a parameter, not a guess");
            Check(plan["declarations"].size() == 1 &&
                      plan["declarations"][0].value("name", "") == "W",
                  "u7.8/emit: the parameter is declared",
                  plan["declarations"].dump());
            Check(plan["ports"].size() == 3,
                  "u7.8/emit: the template declares its ports",
                  plan["ports"].dump());
        }
        // (d) a comparison template keeps four-state semantics.
        {
            Json request = Request("word", "eq8", "$eq");
            request["width"] = 8;
            const Json plan = PlanComponentEmission(request);
            Check(plan.value("ok", false), "u7.8/emit: a comparison emits",
                  plan.dump().substr(0, 200));
            Check(plan["four_state"].value("preserved", false),
                  "u7.8/emit: the comparison is four-state");
            Check(plan.value("rtl", "").find("===") == std::string::npos,
                  "u7.8/emit: no `===` is emitted (that would collapse X)");
        }
        // (e) a subgraph becomes a wrapper module with its boundary ports.
        {
            Json request = Request("subgraph", "pair", "");
            // Port documents are objects; a nested brace list here becomes an array of
            // arrays, and every `.value()` on it then throws.
            Json port_a = Json::object();
            port_a["name"] = "a";
            port_a["direction"] = "input";
            port_a["width"] = 1;
            Json port_y = Json::object();
            port_y["name"] = "y";
            port_y["direction"] = "output";
            port_y["width"] = 4;
            Json ports = Json::array();
            ports.push_back(port_a);
            ports.push_back(port_y);
            request["ports"] = ports;
            const Json plan = PlanComponentEmission(request);
            Check(plan.value("ok", false), "u7.8/emit: the subgraph emits",
                  plan.dump().substr(0, 200));
            Check(plan.value("mode", "") == "wrapper_module",
                  "u7.8/emit: the mode is a wrapper module");
            Check(plan.value("rtl", "").find("module pair (a, y);") != std::string::npos,
                  "u7.8/emit: the header lists the ports",
                  plan.value("rtl", ""));
            Check(plan.value("rtl", "").find("output [3:0] y;") != std::string::npos,
                  "u7.8/emit: the port declaration carries its width",
                  plan.value("rtl", ""));
            Check(plan["declarations"].size() == 2,
                  "u7.8/emit: the declarations are part of the emission",
                  plan["declarations"].dump());
        }
        // (f) the form note explains what synthesis may fold away, for every mode.
        {
            for (const char* kind : {"gate", "word", "subgraph"}) {
                Json request = Request(kind, "x", kind == std::string("word") ? "$sub"
                                                    : kind == std::string("gate") ? "$or"
                                                                                  : "");
                request["width"] = 4;
                Json only_port = Json::object();
                only_port["name"] = "a";
                only_port["direction"] = "input";
                only_port["width"] = 1;
                Json ports = Json::array();
                ports.push_back(only_port);
                request["ports"] = ports;
                const Json plan = PlanComponentEmission(request);
                Check(plan.value("ok", false), std::string("u7.8/emit: ") + kind + " emits",
                      plan["refusal"].dump());
                Check(plan.value("form_note", "").find("optimiser") != std::string::npos ||
                          plan.value("form_note", "").find("synthesis") != std::string::npos,
                      std::string("u7.8/emit: ") + kind +
                          " explains the form change after saving",
                      plan.value("form_note", ""));
                Check(plan.value("verifier", "").find("reparse") != std::string::npos,
                      std::string("u7.8/emit: ") + kind +
                          " points at the semantic verifier",
                      plan.value("verifier", ""));
            }
        }
        // (g) refusals: a gate form for a word cell, a missing width, a wrapper without
        //     ports, an unknown kind.
        {
            Check(!PlanComponentEmission(Request("gate", "x", "$add")).value("ok", true),
                  "u7.8/emit: a word cell cannot be emitted as one expression");
            Check(PlanComponentEmission(Request("gate", "x", "$add"))
                          ["refusal"].value("code", "") == "emit.unknown_cell",
                  "u7.8/emit: the refusal says the shape is wrong");
            Check(!PlanComponentEmission(Request("word", "x", "$add")).value("ok", true),
                  "u7.8/emit: a word template without a width is refused");
            Check(PlanComponentEmission(Request("word", "x", "$add"))
                          ["refusal"].value("code", "") == "emit.missing_width",
                  "u7.8/emit: the refusal asks for the width");
            Check(!PlanComponentEmission(Request("subgraph", "x", "")).value("ok", true),
                  "u7.8/emit: a wrapper without ports is refused");
            Check(!PlanComponentEmission(Request("mystery", "x", "")).value("ok", true),
                  "u7.8/emit: an unknown kind is refused");
        }
        // (h) the emission is deterministic.
        {
            Json request = Request("gate", "g", "$and");
            const Json a = PlanComponentEmission(request);
            const Json b = PlanComponentEmission(request);
            Check(a.value("rtl", "") == b.value("rtl", ""),
                  "u7.8/emit: two emissions produce the same RTL");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u7_emit_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u7_emit_test passed\n");
    return 0;
}
