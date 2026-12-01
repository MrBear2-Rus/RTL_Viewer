// Source scanner for the C++ editing path (ported from sg_source.py).
//
// The fixtures are real Verilog snippets: the point is that masking, spans and
// declarations behave like the Python scanner the rest of the product was built on.
#include <cstdio>
#include <stdexcept>
#include <string>

#include "graph_edit/u2_source.h"

using sigflow::graph_edit::IndentationAt;
using sigflow::graph_edit::MaskCommentsAndStrings;
using sigflow::graph_edit::SafeIdentifier;
using sigflow::graph_edit::ScanFile;
using sigflow::graph_edit::ScanModule;
using sigflow::graph_edit::SourceModuleSpan;
using sigflow::graph_edit::UniqueIdentifier;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

const char* kAnsi = R"verilog(
// a decoy: module fake(input x); endmodule
module leaf #(parameter W = 8) (
  input  wire        clk,
  input  wire [W-1:0] d,
  output reg  [W-1:0] q
);
  wire [W-1:0] mid;
  reg  [W-1:0] hold;
  assign mid = d;
  always @(posedge clk) begin
    q <= mid;
    hold <= q;
  end
endmodule

module top(input a, input b, output y);
  wire sum;
  leaf #(.W(8)) u_leaf (.clk(clk_i), .d({a, a[1:0]}), .q(q_o));
  assign y = a & b;
endmodule
)verilog";

const char* kNonAnsi = R"verilog(
module legacy(clk, d, q);
  input clk;
  input [7:0] d;
  output [7:0] q, q2;
  wire [7:0] t;
  assign q = d;
  assign q2 = d;
endmodule
)verilog";

}  // namespace

int main() {
    try {
        // (a) masking keeps offsets and hides comments/strings.
        {
            const std::string text =
                "module m(a); // module fake\n  /* module other */\n"
                "  initial $display(\"module in string\");\nendmodule\n";
            const std::string mask = MaskCommentsAndStrings(text);
            Check(mask.size() == text.size(),
                  "u2/source: masking keeps every byte offset");
            Check(mask.find("fake") == std::string::npos &&
                      mask.find("other") == std::string::npos &&
                      mask.find("in string") == std::string::npos,
                  "u2/source: comments and string literals are masked away");
            Check(mask.find("module m") != std::string::npos,
                  "u2/source: real declarations survive the mask");
            Check(mask.find('\n') != std::string::npos,
                  "u2/source: newlines are preserved");
        }
        // (b) ANSI module: span, ports (ranges decoded) and the unit is found.
        {
            const SourceModuleSpan leaf = ScanModule(kAnsi, "leaf");
            Check(leaf.start < leaf.end && leaf.body_start < leaf.body_end,
                  "u2/source: the module span is ordered");
            Check(kAnsi[leaf.start] == 'm' && leaf.end > leaf.start,
                  "u2/source: the span starts at the module keyword");
            const auto* clk = leaf.Port("clk");
            const auto* d = leaf.Port("d");
            const auto* q = leaf.Port("q");
            Check(clk != nullptr && d != nullptr && q != nullptr,
                  "u2/source: every ANSI port is declared",
                  std::to_string(leaf.ports.size()) + " ports");
            Check(clk != nullptr && clk->direction == "input" && clk->width == 1,
                  "u2/source: an untyped port is one bit wide");
            Check(d != nullptr && d->direction == "input" && d->name == "d",
                  "u2/source: a ranged port keeps its name and direction",
                  d == nullptr ? "" : d->name);
            Check(d != nullptr && d->width == 0,
                  "u2/source: a symbolic range is reported as unknown width, not "
                  "guessed",
                  d == nullptr ? "" : std::to_string(d->width));
            Check(q != nullptr && q->direction == "output" && q->name == "q",
                  "u2/source: an output reg keeps its direction and name");
            Check(q != nullptr && q->width == 0,
                  "u2/source: its symbolic width is reported as unknown");
            Check(!leaf.wires.empty() && leaf.wires[0].name == "mid",
                  "u2/source: a wire declaration is recorded by name",
                  leaf.wires.empty() ? "" : leaf.wires[0].name);
            Check(!leaf.wires.empty() && leaf.wires[0].width == 0,
                  "u2/source: its symbolic width stays unknown");
            Check(leaf.assigns.size() == 1 && leaf.assigns[0].target == "mid" &&
                      leaf.assigns[0].expression == "d",
                  "u2/source: an assign is recorded with target and expression");
            Check(leaf.instances.empty(),
                  "u2/source: a module with no instances records none");
        }
        // (c) a parameterised instance with named and concatenated bindings.
        {
            const SourceModuleSpan top = ScanModule(kAnsi, "top");
            const auto* instance = top.Instance("u_leaf");
            Check(instance != nullptr, "u2/source: the instance is found by name");
            Check(instance != nullptr && instance->module == "leaf",
                  "u2/source: the instance records its module",
                  instance == nullptr ? "" : instance->module);
            Check(instance != nullptr && instance->params.size() == 1 &&
                      instance->params[0].first == "W" &&
                      instance->params[0].second == "8",
                  "u2/source: the parameter override is recorded",
                  instance == nullptr ? "" : std::to_string(instance->params.size()));
            const auto* clk = instance == nullptr ? nullptr
                                                  : instance->Binding("clk");
            const auto* d = instance == nullptr ? nullptr : instance->Binding("d");
            Check(clk != nullptr && clk->expression == "clk_i",
                  "u2/source: a named binding keeps its expression");
            Check(d != nullptr && d->expression == "{a, a[1:0]}",
                  "u2/source: a concatenated binding keeps its text",
                  d == nullptr ? "" : d->expression);
            Check(top.assigns.size() == 1 && top.assigns[0].target == "y",
                  "u2/source: the top assignment is recorded");
            Check(top.Port("y") != nullptr && top.Port("y")->direction == "output",
                  "u2/source: the top output port is declared");
        }
        // (d) non-ANSI ports declared in the body, several names per statement.
        {
            const SourceModuleSpan legacy = ScanModule(kNonAnsi, "legacy");
            Check(legacy.ports.size() == 4,
                  "u2/source: every non-ANSI port is declared",
                  std::to_string(legacy.ports.size()));
            const auto* q2 = legacy.Port("q2");
            Check(q2 != nullptr && q2->width == 8 && q2->direction == "output",
                  "u2/source: the second name of an output statement is declared",
                  q2 == nullptr ? "" : std::to_string(q2->width));
            const auto* t = legacy.Port("t");
            Check(t == nullptr, "u2/source: a wire is not mistaken for a port");
            Check(legacy.assigns.size() == 2,
                  "u2/source: both assigns are recorded",
                  std::to_string(legacy.assigns.size()));
        }
        // (e) a decoy module inside a comment is not scanned.
        {
            const auto spans = ScanFile(kAnsi, "x.v", {});
            Check(spans.size() == 2, "u2/source: scan_file finds both real modules",
                  std::to_string(spans.size()));
            Check(spans.count("fake") == 0,
                  "u2/source: the commented-out module is not a declaration");
        }
        // (f) an absent module throws instead of returning an empty span.
        {
            bool threw = false;
            try {
                ScanModule(kAnsi, "ghost");
            } catch (const std::runtime_error&) {
                threw = true;
            }
            Check(threw, "u2/source: an absent module throws");
        }
        // (g) identifier helpers.
        {
            Check(SafeIdentifier("top.bus[0]") == "top_bus_0_",
                  "u2/source: unsafe characters become underscores",
                  SafeIdentifier("top.bus[0]"));
            Check(SafeIdentifier("9lives") == "_9lives",
                  "u2/source: a leading digit is prefixed",
                  SafeIdentifier("9lives"));
            Check(UniqueIdentifier("u_leaf", {"u_leaf"}) == "u_leaf_1",
                  "u2/source: a taken name gets a suffix",
                  UniqueIdentifier("u_leaf", {"u_leaf"}));
            Check(UniqueIdentifier("u_new", {"u_leaf"}) == "u_new",
                  "u2/source: a free name is unchanged");
            const std::string text = "module m;\n\t  assign a = b;\nendmodule\n";
            const size_t offset = text.find("assign");
            Check(IndentationAt(text, offset) == "\t  ",
                  "u2/source: the indentation is copied verbatim",
                  IndentationAt(text, offset));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_source_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_source_test passed\n");
    return 0;
}
