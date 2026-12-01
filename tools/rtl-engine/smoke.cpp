#include "engine.h"
#include <iostream>
#include <atomic>
#include <thread>
#include <vector>
int main() {
    const char* invalid[] = {"module broken( ;",
        "module broken(); missing_module u(); endmodule",
        "module broken(input clk); always @(posedge clk) begin if ("};
    for (int i = 0; i < 3; ++i) {
        auto bad = sigflow::rtl::Generate(invalid[i], "broken.v", "broken");
        if (bad.ok || bad.diagnostics.empty()) return 1;
        auto good = sigflow::rtl::Generate(
            "module test(input clk, input [3:0] a, output reg [3:0] y);"
            "always @(posedge clk) y <= a + 1'b1; endmodule", "buffer.v", "test");
        if (!good.ok || good.netlist_json.find("$dff") == std::string::npos ||
            good.netlist_json.find("$add") == std::string::npos ||
            good.netlist_json.find("broken") != std::string::npos) {
            std::cerr << good.diagnostics;
            return 2;
        }
    }
    std::cout << "3 invalid/valid request pairs passed in the same process\n";
    std::atomic<int> errors{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) threads.emplace_back([t, &errors] {
        for (int i = 0; i < 20; ++i) {
            const std::string source = "module test(input a, output y); assign y = ~a; endmodule";
            if (i % 5 == 0) {
                auto bad = sigflow::rtl::DumpAstMap("module broken( ;", "broken.v", "broken");
                if (bad.ok || bad.diagnostics.empty()) ++errors;
            }
            if ((t + i) % 2) {
                auto result = sigflow::rtl::DumpAstMap(source, "thread.v", "test");
                if (!result.ok || result.astmap_json.find("AST_ASSIGN") == std::string::npos) ++errors;
            } else {
                auto result = sigflow::rtl::Generate(source, "thread.v", "test");
                if (!result.ok || result.netlist_json.find("$not") == std::string::npos) ++errors;
            }
        }
    });
    for (auto& thread : threads) thread.join();
    if (errors) return 3;
    std::cout << "80 mixed concurrent requests passed\n";
    sigflow::rtl::ProjectConfig project;
    project.sources = {{"child.v", "module child(input a, output y); assign y = ~a; endmodule"},
                       {"top.v", "module root(input a, output y); child u(a, y); endmodule"}};
    auto multi = sigflow::rtl::GenerateProject(project);
    if (!multi.ok || multi.netlist_json.find("root") == std::string::npos ||
        multi.netlist_json.find("child") == std::string::npos) {
        std::cerr << multi.diagnostics;
        return 4;
    }
    project.sources = {{"defined.v", "module root(input a, output y); assign y = `VALUE; endmodule"}};
    project.defines = {"VALUE=a"};
    project.top = "root";
    auto defined = sigflow::rtl::GenerateProject(project);
    if (!defined.ok) { std::cerr << defined.diagnostics; return 5; }
    project.sources = {{"virtual/top.v", "`include \"defs.vh\"\nmodule root(input a, output y); assign y = `PICK; endmodule"}};
    project.defines.clear();
    project.use_frozen_includes = true;
    project.frozen_includes = {{"virtual/defs.vh", "`define PICK ~a\n"}};
    auto frozen = sigflow::rtl::GenerateProject(project);
    if (!frozen.ok || frozen.netlist_json.find("$not") == std::string::npos ||
        frozen.included_sources.size() != 1 || frozen.included_sources[0].contents != "`define PICK ~a\n") {
        std::cerr << frozen.diagnostics; return 6;
    }
    project.frozen_includes.clear();
    auto missing = sigflow::rtl::GenerateProject(project);
    if (missing.ok || missing.diagnostics.empty()) return 7;
    std::cout << "multi-buffer and define requests passed\n";
    std::cout << "frozen include replay and missing include refusal passed\n";
}
