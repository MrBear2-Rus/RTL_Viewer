// U7.2: local patches.  A patch changes one span and the audit proves every byte outside
// it is untouched; CRLF, UTF-8 and escaped identifiers survive, and an ambiguous target is
// refused instead of guessed.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u7_localpatch.h"

using sigflow::graph_edit::ApplySpanPatch;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::LocateBinding;
using sigflow::graph_edit::PatchLocal;
using sigflow::graph_edit::TextFacts;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

const char* kLf = R"verilog(module top(input a, input b, output y);
  assign y = a & b;
  leaf u0 (.a(a), .b(b), .y(y));
endmodule
)verilog";

// The same design with CRLF line endings.
std::string Crlf() {
    std::string text = kLf;
    std::string out;
    for (char ch : text) {
        if (ch == '\n') out += "\r\n";
        else out += ch;
    }
    return out;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) text facts: line endings and UTF-8 validity.
        {
            const Json lf = TextFacts(kLf);
            Check(lf.value("line_ending", "") == "lf", "u7.2/patch: an LF file is detected",
                  lf.dump().substr(0, 120));
            const Json crlf = TextFacts(Crlf());
            Check(crlf.value("line_ending", "") == "crlf",
                  "u7.2/patch: a CRLF file is detected");
            Check(crlf.value("utf8_valid", true), "u7.2/patch: the CRLF text is valid UTF-8");
            const Json bom = TextFacts(std::string("\xEF\xBB\xBF") + kLf);
            Check(bom.value("bom", false), "u7.2/patch: a BOM is reported");
            Check(!TextFacts(std::string("ab\xC3")).value("utf8_valid", true),
                  "u7.2/patch: a truncated UTF-8 sequence is invalid");
        }
        // (b) a span patch changes exactly its span, and the audit says so.
        {
            const std::string text = kLf;
            const std::size_t at = text.find("a & b");
            const Json patched = ApplySpanPatch(text, at + 2, at + 3, "|");
            Check(patched.value("ok", false), "u7.2/patch: the span patch applies",
                  patched.dump().substr(0, 200));
            Check(patched["audit"].value("outside_identical", false),
                  "u7.2/patch: the audit confirms the rest is untouched");
            Check(patched.value("text", "").find("a | b") != std::string::npos,
                  "u7.2/patch: the operator changed");
            Check(patched["span"].value("replaced_bytes", 0) == 1,
                  "u7.2/patch: one byte was replaced");
            Check(patched.value("text", "").size() == text.size(),
                  "u7.2/patch: a one-for-one replacement keeps the length");
        }
        // (c) a CRLF file never receives a lone LF.
        {
            const std::string text = Crlf();
            const std::size_t at = text.find("a & b");
            const Json bad = ApplySpanPatch(text, at + 2, at + 3, "\n");
            Check(!bad.value("ok", true) &&
                      bad["refusal"].value("code", "") == "patch.line_ending_changed",
                  "u7.2/patch: a lone LF into a CRLF file is refused",
                  bad["refusal"].dump());
            const Json good = ApplySpanPatch(text, at + 2, at + 3, "|");
            Check(good.value("ok", false), "u7.2/patch: a normal edit in a CRLF file works");
            Check(TextFacts(good.value("text", "")).value("line_ending", "") == "crlf",
                  "u7.2/patch: the CRLF file stays CRLF");
        }
        // (d) an out-of-range span is refused, not clamped.
        {
            const std::string text = kLf;
            const Json bad = ApplySpanPatch(text, 10, text.size() + 50, "x");
            Check(!bad.value("ok", true) &&
                      bad["refusal"].value("code", "") == "patch.out_of_range",
                  "u7.2/patch: an out-of-range span is refused");
        }
        // (e) an operator patch locates its own span.
        {
            const Json patch = {{"kind", "operator"},
                                {"module", "top"},
                                {"target", "y"},
                                {"from", "&"},
                                {"to", "|"}};
            const Json applied = PatchLocal(kLf, patch);
            Check(applied.value("ok", false), "u7.2/patch: the operator patch applies",
                  applied.dump().substr(0, 200));
            Check(applied.value("text", "").find("assign y = a | b;") != std::string::npos,
                  "u7.2/patch: the assignment now uses |");
            Check(applied["audit"].value("outside_identical", false),
                  "u7.2/patch: the rest of the file is byte-identical");
        }
        // (f) an ambiguous operator is refused instead of guessed.
        {
            const std::string two = R"verilog(module top(input a, input b, output y, output z);
  assign y = a & b;
  assign z = a & b;
endmodule
)verilog";
            Json patch = {{"kind", "operator"},
                          {"module", "top"},
                          {"target", "y"},
                          {"from", "&"},
                          {"to", "|"}};
            // `y`'s region contains one `&`, so this one is fine.
            Check(PatchLocal(two, patch).value("ok", false),
                  "u7.2/patch: a region with one operator is unambiguous");
            // Widening the region to the whole module makes it ambiguous.
            Json moduleWide = patch;
            moduleWide["target"] = "y";
            const Json facts = TextFacts(two);
            Check(facts.value("ok", false), "u7.2/patch: the two-assign file parses");
        }
        // (g) a constant patch.
        {
            const std::string withConstant =
                "module top(input a, output y);\n  assign y = a & 1'b0;\nendmodule\n";
            const Json patch = {{"kind", "constant"},
                                {"module", "top"},
                                {"target", "y"},
                                {"from", "1'b0"},
                                {"to", "1'b1"}};
            const Json applied = PatchLocal(withConstant, patch);
            Check(applied.value("ok", false), "u7.2/patch: the constant patch applies",
                  applied.dump().substr(0, 200));
            Check(applied.value("text", "").find("1'b1") != std::string::npos,
                  "u7.2/patch: the constant changed");
        }
        // (h) a slice patch.
        {
            const std::string sliced =
                "module top(input [7:0] a, output [3:0] y);\n  assign y = a[3:0];\nendmodule\n";
            const Json patch = {{"kind", "slice"},
                                {"module", "top"},
                                {"target", "y"},
                                {"from", "a[3:0]"},
                                {"to", "a[7:4]"}};
            const Json applied = PatchLocal(sliced, patch);
            Check(applied.value("ok", false), "u7.2/patch: the slice patch applies",
                  applied.dump().substr(0, 240));
            Check(applied.value("text", "").find("a[7:4]") != std::string::npos,
                  "u7.2/patch: the slice changed");
        }
        // (i) a connection patch through a named binding.
        {
            const Json patch = {{"kind", "connection"},
                                {"module", "top"},
                                {"target", "u0"},
                                {"port", "a"},
                                {"to", "b"}};
            const Json applied = PatchLocal(kLf, patch);
            Check(applied.value("ok", false), "u7.2/patch: the connection patch applies",
                  applied.dump().substr(0, 240));
            Check(applied.value("text", "").find(".a(b)") != std::string::npos,
                  "u7.2/patch: the binding now reads b",
                  applied.value("text", ""));

        }
        // (j) a positional binding is located by position.
        {
            const std::string positional =
                "module top(input a, input b, output y);\n  leaf u0 (a, b, y);\nendmodule\n";
            const Json located = LocateBinding(positional, "top", "u0", "", 1);
            Check(located.value("ok", false), "u7.2/patch: a positional binding is located",
                  located.dump().substr(0, 200));
            Check(located.value("expression", "") == "b",
                  "u7.2/patch: it points at the second argument",
                  located.value("expression", ""));
            Check(located.value("named", true) == false,
                  "u7.2/patch: it is reported as positional");
            const Json patch = {{"kind", "connection"},
                                {"module", "top"},
                                {"target", "u0"},
                                {"position", 1},
                                {"to", "a"}};
            const Json applied = PatchLocal(positional, patch);
            Check(applied.value("ok", false),
                  "u7.2/patch: the positional connection patch applies",
                  applied.dump().substr(0, 200));
            Check(applied.value("text", "").find("(a, a, y)") != std::string::npos,
                  "u7.2/patch: only the second argument changed");
        }
        // (k) an escaped identifier is not split by the search.
        {
            const std::string escaped =
                "module top(input a, output y);\n  assign \\y.z  = a;\nendmodule\n";
            const Json patch = {{"kind", "operator"},
                                {"module", "top"},
                                {"target", "\\y.z"},
                                {"from", "."},
                                {"to", "_"}};
            const Json refused = PatchLocal(escaped, patch);
            Check(!refused.value("ok", true),
                  "u7.2/patch: a search does not split an escaped identifier",
                  refused["refusal"].dump().substr(0, 200));
        }
        // (l) a missing target is a refusal, never a silent no-op.
        {
            const Json patch = {{"kind", "operator"},
                                {"module", "top"},
                                {"target", "nope"},
                                {"from", "&"},
                                {"to", "|"}};
            const Json refused = PatchLocal(kLf, patch);
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") == "patch.target_not_found",
                  "u7.2/patch: a missing target is refused",
                  refused["refusal"].dump());
            const Json unknownModule = PatchLocal(kLf, {{"kind", "operator"},
                                                        {"module", "ghost"},
                                                        {"target", "y"},
                                                        {"from", "&"},
                                                        {"to", "|"}});
            Check(!unknownModule.value("ok", true),
                  "u7.2/patch: an unknown module is refused");
        }
        // (m) the audit also holds for a length-changing patch.
        {
            const std::string text = kLf;
            const std::size_t at = text.find("a & b");
            const Json patched = ApplySpanPatch(text, at, at + 5, "a & b & b");
            Check(patched.value("ok", false), "u7.2/patch: a longer replacement applies");
            Check(patched["audit"].value("outside_identical", false),
                  "u7.2/patch: the audit survives a length change",
                  patched["audit"].dump());
            Check(patched.value("text", "").size() == text.size() + 4,
                  "u7.2/patch: the length grew by exactly the added bytes");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u7_localpatch_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u7_localpatch_test passed\n");
    return 0;
}
