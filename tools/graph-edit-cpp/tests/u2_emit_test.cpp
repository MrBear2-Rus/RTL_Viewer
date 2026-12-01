// Emitting a library definition as Verilog: table-driven bodies, expression bodies,
// and the refusals that stop a guess (no polarity, no behaviour, unknown entry).
#include <cstdio>
#include <cstring>
#include <string>

#include "graph_edit/u2_emit.h"

using sigflow::graph_edit::EmitDefinition;
using sigflow::graph_edit::EmitLibraryEntry;
using sigflow::graph_edit::Json;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Port(const std::string& name, const std::string& direction, int width,
          const std::string& role = "data", const std::string& width_param = "") {
    Json type = {{"class", "bit_vector"}, {"width", width}, {"signed", false}};
    if (!width_param.empty()) type["width_param"] = width_param;
    return {{"name", name}, {"direction", direction}, {"type", type},
            {"role", role}};
}

Json AndDef() {
    return {{"name", "and2"}, {"version", "1.2.0"}, {"parameters", Json::array()},
            {"ports", Json::array({Port("a", "input", 1), Port("b", "input", 1),
                                   Port("y", "output", 1)})}};
}

Json AndBehaviour() {
    return {{"table", Json::array({"00:0", "01:0", "10:0", "11:1"})},
            {"expressions", {{"y", "a & b"}}}};
}

}  // namespace

int main() {
    try {
        // (a) a table definition becomes a case with one arm per row.
        {
            const Json emitted = EmitDefinition(AndDef(), AndBehaviour());
            Check(emitted.value("ok", false), "u5.9/emit: the table definition emits",
                  emitted.dump().substr(0, 200));
            const std::string module = emitted.value("module", "");
            Check(module.find("module and2") != std::string::npos,
                  "u5.9/emit: the module is named after the definition");
            Check(module.find("case ({a, b})") != std::string::npos,
                  "u5.9/emit: the case is over the concatenated inputs",
                  module.substr(module.find("case"), 40));
            Check(module.find("2'b00: y = 1'b0;") != std::string::npos &&
                      module.find("2'b11: y = 1'b1;") != std::string::npos,
                  "u5.9/emit: every row becomes an arm");
            Check(module.find("default: y = 1'bx;") != std::string::npos,
                  "u5.9/emit: the default arm is honestly x");
            Check(emitted["rows"].size() == 4,
                  "u5.9/emit: the rows are reported for row-by-row checking",
                  std::to_string(emitted["rows"].size()));
            Check(emitted.value("semantics", "") == "table",
                  "u5.9/emit: the semantics are reported as a table");
        }
        // (b) an expression definition emits the expressions verbatim, with parameters.
        {
            Json definition = AndDef();
            definition["name"] = "bus_and";
            definition["parameters"] = Json::array({{{"name", "W"}, {"default", 8}}});
            definition["ports"] = Json::array(
                {Port("a", "input", 8, "data", "W"), Port("b", "input", 8, "data", "W"),
                 Port("y", "output", 8, "data", "W")});
            const Json behaviour = {{"table", Json::array()},
                                    {"expressions", {{"y", "a & b"}}}};
            const Json emitted = EmitDefinition(definition, behaviour);
            Check(emitted.value("ok", false), "u5.9/emit: the expression definition emits");
            const std::string module = emitted.value("module", "");
            Check(module.find("parameter W = 8") != std::string::npos,
                  "u5.9/emit: the parameter is declared with its default",
                  module.substr(0, 120));
            Check(module.find("[W-1:0] a") != std::string::npos,
                  "u5.9/emit: a parameterised width is written as a range");
            Check(module.find("assign y = a & b;") != std::string::npos,
                  "u5.9/emit: the expression is emitted verbatim");
            Check(emitted.value("semantics", "") == "expressions",
                  "u5.9/emit: the semantics are reported as expressions");
        }
        // (c) a sequential definition is refused: the polarity is the library's call.
        {
            Json definition = AndDef();
            definition["name"] = "dff8";
            definition["ports"] = Json::array(
                {Port("clk", "input", 1, "clock"), Port("d", "input", 8),
                 Port("q", "output", 8)});
            const Json emitted = EmitDefinition(definition, Json(nullptr));
            Check(!emitted.value("ok", true),
                  "u5.9/emit: a sequential definition is refused");
            Check(emitted["refusal"].value("code", "") ==
                      "emit.sequential_unspecified_polarity",
                  "u5.9/emit: the refusal names the missing polarity",
                  emitted["refusal"].dump());
        }
        // (d) a definition without behaviour is refused, not emitted empty.
        {
            const Json emitted = EmitDefinition(AndDef(), Json(nullptr));
            Check(!emitted.value("ok", true) &&
                      emitted["refusal"].value("code", "") == "emit.no_behaviour",
                  "u5.9/emit: a definition without behaviour is refused",
                  emitted["refusal"].dump());
        }
        // (e) an unknown entry is refused by name.
        {
            const Json library = {{"definitions", Json::array({AndDef()})},
                                  {"behaviour", {{"and2", AndBehaviour()}}}};
            Check(EmitLibraryEntry(library, "and2").value("ok", false),
                  "u5.9/emit: a library entry resolves by name");
            const Json missing = EmitLibraryEntry(library, "xor9");
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") == "emit.unknown_definition",
                  "u5.9/emit: an unknown entry is refused",
                  missing["refusal"].dump());
        }
        // (f) the emitted text is deterministic.
        {
            const std::string first = EmitDefinition(AndDef(), AndBehaviour())
                                          .value("module", "");
            const std::string second = EmitDefinition(AndDef(), AndBehaviour())
                                           .value("module", "");
            Check(first == second, "u5.9/emit: two emissions are byte-identical");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_emit_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_emit_test passed\n");
    return 0;
}
