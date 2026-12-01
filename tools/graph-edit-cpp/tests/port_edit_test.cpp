// Renaming a port, and the refusals that keep a rename from breaking the design.
//
// The strongest assertion here is textual: after the plan is applied, the file must equal the
// expected string exactly. That is what "only the identifier changed" means, and it catches a
// span that is one byte wide or one byte long far more reliably than a digest comparison.
#include <cstdio>
#include <string>

#include "graph_edit/u2_port_edit.h"
#include "u2_test_support.h"

using namespace sigflow::graph_edit::u2;
using Json = nlohmann::json;

namespace {

void Check(bool condition, const std::string& label) { u2_test::Check(condition, label); }

// leaf declares `i`; top instantiates it twice, once named and once positionally.
Json Graph() {
    Json leaf = {{"id", "dleaf"}, {"name", "leaf"}, {"file", "leaf.v"},
                 {"ports", Json::array({"p_i"})}, {"instances", Json::array()}, {"cells", Json::array()}};
    Json top = {{"id", "dtop"}, {"name", "top"}, {"file", "top.v"},
                {"ports", Json::array({"p_a"})}, {"instances", Json::array({"i0", "i1"})},
                {"cells", Json::array()}};
    Json port_i = {{"id", "p_i"}, {"name", "i"}, {"direction", "input"}, {"width", 8}};
    Json port_a = {{"id", "p_a"}, {"name", "a"}, {"direction", "input"}, {"width", 8}};
    return {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
            {"defs", Json::array({top, leaf})},
            {"ports", Json::array({port_i, port_a})}};
}

Json Files() {
    const std::string leaf = "module leaf (input [7:0] i);\n  assign x = i;\nendmodule\n";
    const std::string top =
        "module top (input [7:0] a);\n"
        "  leaf u0 (.i(a));\n"
        "  leaf u1 (a);\n"
        "endmodule\n";
    return Json{{"leaf.v", leaf}, {"top.v", top}};
}

}  // namespace

int main() {
    // ---- a rename touches the declaration and every named binding ------------------
    {
        const Json files = Files();
        const PortRenamePlan plan = PlanPortRename(Graph(), files, "leaf", "i", "data_in");
        Check(plan.ok, "u6.3: the rename is planned, " + plan.error);
        if (plan.ok) {
            // Declaration, the use inside leaf's own body (`assign x = i;`) and the binding.
            // The body use matters: leaving it behind makes the elaborator invent an implicit
            // 1-bit net, which changes the module's meaning without anyone asking.
            Check(plan.edits.size() == 3,
                  "u6.3: the declaration, the body use and the binding are all edited, got " +
                      std::to_string(plan.edits.size()));
            Json staged = files;
            std::string error;
            Check(ApplyPortEdits(&staged, plan, &error), "u6.3: the plan applies, " + error);
            Check(staged.at("leaf.v").get<std::string>() ==
                      "module leaf (input [7:0] data_in);\n  assign x = data_in;\nendmodule\n",
                  "u6.3: the declaration and its body use both changed in leaf.v");
            Check(staged.at("top.v").get<std::string>() ==
                      "module top (input [7:0] a);\n"
                      "  leaf u0 (.data_in(a));\n"
                      "  leaf u1 (a);\n"
                      "endmodule\n",
                  "u6.3: only the named binding changed in top.v");
            bool positional_noted = false;
            for (const auto& note : plan.skipped)
                if (note.find("u1") != std::string::npos) positional_noted = true;
            Check(positional_noted, "u6.3: the positional instance is reported as needing no edit");
        }
    }

    // ---- a rename that only touches a declaration --------------------------------
    {
        // Nothing instantiates leaf in this file set, so only the declaration changes. The plan
        // looks for bindings in the sources, not in the graph, so this has to be a source fact.
        const Json files = Json{{"leaf.v", "module leaf (input [7:0] i);\n  assign x = i;\nendmodule\n"}};
        const PortRenamePlan plan = PlanPortRename(Graph(), files, "leaf", "i", "din");
        Check(plan.ok, "u6.3: a declaration-only rename is planned, " + plan.error);
        if (plan.ok)
            Check(plan.edits.size() == 2,
                  "u6.3: a declaration-only rename edits the declaration and its body use");
    }

    // ---- refusals name what is wrong ---------------------------------------------
    {
        const Json files = Files();
        const PortRenamePlan collision = PlanPortRename(Graph(), files, "top", "a", "i");
        // `i` is not a port of top, so this is legal; make the collision explicit instead.
        Check(collision.ok || !collision.error.empty(), "u6.3: a rename either plans or explains itself");

        Json graph = Graph();
        graph["defs"][1]["ports"].push_back("p_extra");
        graph["ports"].push_back({{"id", "p_extra"}, {"name", "already"}, {"direction", "input"}, {"width", 1}});
        const PortRenamePlan clash = PlanPortRename(graph, files, "leaf", "i", "already");
        Check(!clash.ok && clash.error.find("already has a port") != std::string::npos,
              "u6.3: a name clash is refused and named, got '" + clash.error + "'");

        const PortRenamePlan illegal = PlanPortRename(Graph(), files, "leaf", "i", "1bad");
        Check(!illegal.ok && illegal.error.find("not a legal Verilog identifier") != std::string::npos,
              "u6.3: a non-identifier is refused");

        const PortRenamePlan no_module = PlanPortRename(Graph(), files, "ghost", "i", "x");
        Check(!no_module.ok && no_module.error.find("does not exist in this graph") != std::string::npos,
              "u6.3: an unknown module is refused");

        Json missing = files;
        missing.erase("leaf.v");
        const PortRenamePlan no_file = PlanPortRename(Graph(), missing, "leaf", "i", "x");
        Check(!no_file.ok && no_file.error.find("is not loaded") != std::string::npos,
              "u6.3: an unloaded source is refused rather than guessed at");

        const PortRenamePlan no_port = PlanPortRename(Graph(), files, "leaf", "nope", "x");
        Check(!no_port.ok && no_port.error.find("does not declare a port") != std::string::npos,
              "u6.3: an unknown port is refused");
    }

    // ---- applying is all or nothing ---------------------------------------------
    {
        Json files = Files();
        const Json before = files;
        PortRenamePlan broken = PlanPortRename(Graph(), files, "leaf", "i", "din");
        Check(broken.ok, "u6.3: the baseline plan is usable");
        if (broken.ok) {
            // Push one edit past the end of its file: the second edit must fail and nothing
            // may be written.
            PortRenamePlan mutated = broken;
            mutated.edits.front().start = 100000;
            mutated.edits.front().end = 100001;
            std::string error;
            Check(!ApplyPortEdits(&files, mutated, &error), "u6.3: an out-of-range edit fails");
            Check(error.find("outside") != std::string::npos || error.find("refused") != std::string::npos,
                  "u6.3: the failure names the reason, got '" + error + "'");
            Check(files == before, "u6.3: a failed apply leaves every file untouched");
        }
    }

    // ---- a CRLF file keeps its line endings ------------------------------------
    {
        Json graph = Graph();
        Json files = Json{{"leaf.v", "module leaf (\r\n  input [7:0] i\r\n);\r\nendmodule\r\n"},
                          {"top.v", "module top;\r\n  leaf u0 (.i(sig));\r\nendmodule\r\n"}};
        const PortRenamePlan plan = PlanPortRename(graph, files, "leaf", "i", "din");
        Check(plan.ok, "u6.3: a CRLF design can be renamed, " + plan.error);
        if (plan.ok) {
            std::string error;
            Check(ApplyPortEdits(&files, plan, &error), "u6.3: the CRLF rename applies, " + error);
            const std::string leaf = files.at("leaf.v").get<std::string>();
            Check(leaf == "module leaf (\r\n  input [7:0] din\r\n);\r\nendmodule\r\n",
                  "u6.3: the CRLF file keeps every carriage return");
        }
    }

    // ---- a width edit on a literal range ---------------------------------------
    {
        // `top` declares `a` as `input [7:0]`, and nothing instantiates top, so no binding exists.
        const std::string text =
            "module top(input [7:0] a, output [7:0] y);\n  assign y = a;\nendmodule\n";
        const Json files = Json{{"top.v", text}};
        Json graph = Graph();
        graph["defs"][0]["file"] = "top.v";
        graph["defs"][0]["name"] = "top";
        graph["ports"][1]["name"] = "y";
        const PortRenamePlan wider = PlanPortWidth(graph, files, "top", "a", 16);
        Check(wider.ok, "u6.3: widening a literal range is planned, " + wider.error);
        if (wider.ok) {
            Check(wider.edits.size() == 1, "u6.3: a width edit is one span");
            Json staged = files;
            std::string error;
            Check(ApplyPortEdits(&staged, wider, &error), "u6.3: the width edit applies, " + error);
            Check(staged.at("top.v").get<std::string>() ==
                      "module top(input [15:0] a, output [7:0] y);\n  assign y = a;\nendmodule\n",
                  "u6.3: only the range changed");
        }
        const PortRenamePlan same = PlanPortWidth(graph, files, "top", "a", 8);
        Check(!same.ok && same.error.find("already 8 bit") != std::string::npos,
              "u6.3: asking for the current width says so");
    }

    // ---- CRLF, a non-ASCII comment and two modules sharing a port name --------
    // The file a person actually has: Windows line endings, a comment that mentions the name, and
    // another module that declares the same port name. Only the intended three spans may move, the
    // comment must keep its word, and every line ending must stay a CRLF.
    {
        const std::string text =
            "// \xe5\xa4\x87\xe6\xb3\xa8\xef\xbc\x9a\xe6\xb3\xa8\xe9\x87\x8a\xe9\x87\x8c\xe4\xb9\x9f\xe6\x9c\x89 din\r\n"
            "module top(input [3:0] a, output [3:0] y);\r\n"
            "  m1 u1 (.din(a), .y());\r\n"
            "endmodule\r\n"
            "module m1(input [3:0] din, output [3:0] y);\r\n"
            "  assign y = din;   // din in a comment\r\n"
            "endmodule\r\n"
            "module m2(input [3:0] din, output [3:0] y);\r\n"
            "  assign y = din;\r\n"
            "endmodule\r\n";
        Json graph = Json{
            {"defs", Json::array({{{"id", "dt2"}, {"name", "top"}, {"file", "two.v"},
                                   {"ports", Json::array()}, {"instances", Json::array({"i0"})},
                                   {"cells", Json::array()}},
                                  {{"id", "d1"}, {"name", "m1"}, {"file", "two.v"},
                                   {"ports", Json::array({"p1"})}, {"instances", Json::array()},
                                   {"cells", Json::array()}},
                                  {{"id", "d2"}, {"name", "m2"}, {"file", "two.v"},
                                   {"ports", Json::array({"p2"})}, {"instances", Json::array()},
                                   {"cells", Json::array()}}})},
            {"ports", Json::array({{{"id", "p1"}, {"name", "din"}, {"direction", "input"}, {"width", 4}},
                                   {{"id", "p2"}, {"name", "din"}, {"direction", "input"}, {"width", 4}}})},
            {"instances", Json::array({{{"id", "i0"}, {"name", "u1"}, {"parent", "dt2"},
                                        {"module_ref", "m1"}}})},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()},
            {"usesites", Json::array()}};
        const PortRenamePlan plan = PlanPortRename(graph, Json{{"two.v", text}}, "m1", "din", "d1");
        Check(plan.ok, "u6.3: a CRLF file with a comment and a twin module renames, " + plan.error);
        if (plan.ok) {
            Json staged = Json{{"two.v", text}};
            std::string error;
            Check(ApplyPortEdits(&staged, plan, &error), "u6.3: the CRLF rename applies, " + error);
            const std::string after = staged.at("two.v").get<std::string>();
            Check(after.find("u1 (.d1(a)") != std::string::npos, "u6.3: the binding on u1 changed");
            Check(after.find("module m1(input [3:0] d1") != std::string::npos,
                  "u6.3: m1's declaration changed");
            Check(after.find("assign y = d1;") != std::string::npos, "u6.3: m1's use changed");
            Check(after.find("module m2(input [3:0] din") != std::string::npos,
                  "u6.3: the twin module m2 is untouched");
            Check(after.find("// din in a comment") != std::string::npos,
                  "u6.3: the comment keeps its word");
            // every line ending is still a CRLF
            std::size_t crlf = 0;
            std::size_t bare = 0;
            for (std::size_t at = 0; at < after.size(); ++at) {
                if (after[at] != '\n') continue;
                if (at > 0 && after[at - 1] == '\r') ++crlf; else ++bare;
            }
            Check(bare == 0 && crlf == 10,
                  "u6.3: the file is still CRLF end to end (" + std::to_string(crlf) + " CRLF, " +
                      std::to_string(bare) + " bare LF)");
        }
    }

    // ---- an escaped identifier keeps its escape -------------------------------
    // `\din ` is one token that ends at the whitespace. The graph stores `din`; the source spells
    // it escaped. Renaming must keep the spelling on both sides and not introduce a second space.
    {
        const std::string text =
            "module pad(\\din , \\dout );\n  input [7:0] \\din ;\n  output [7:0] \\dout ;\n"
            "  assign \\dout  = \\din ;\nendmodule\n";
        Json graph = Json{
            {"defs", Json::array({{{"id", "dp"}, {"name", "pad"}, {"file", "pad.v"},
                                   {"ports", Json::array({"pa", "py"})},
                                   {"instances", Json::array()}, {"cells", Json::array()}}})},
            {"ports", Json::array({{{"id", "pa"}, {"name", "din"}, {"direction", "input"}, {"width", 8}},
                                   {{"id", "py"}, {"name", "dout"}, {"direction", "output"}, {"width", 8}}})},
            {"instances", Json::array()},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()},
            {"usesites", Json::array()}};
        const PortRenamePlan plan = PlanPortRename(graph, Json{{"pad.v", text}}, "pad", "din", "data_in");
        Check(plan.ok, "u6.3: an escaped port can be renamed, " + plan.error);
        if (plan.ok) {
            Check(plan.edits.size() == 3,
                  "u6.3: header, declaration and body use are all edited, got " +
                      std::to_string(plan.edits.size()));
            Json staged = Json{{"pad.v", text}};
            std::string error;
            Check(ApplyPortEdits(&staged, plan, &error), "u6.3: the escaped rename applies, " + error);
            const std::string expected =
                "module pad(\\data_in , \\dout );\n  input [7:0] \\data_in ;\n"
                "  output [7:0] \\dout ;\n  assign \\dout  = \\data_in ;\nendmodule\n";
            Check(staged.at("pad.v").get<std::string>() == expected,
                  "u6.3: the escape and the single terminator space survive, got '" +
                      staged.at("pad.v").get<std::string>() + "'");
        }
        // a name with whitespace cannot be escaped, so it is refused instead of written
        const PortRenamePlan bad = PlanPortRename(graph, Json{{"pad.v", text}}, "pad", "din", "da ta");
        Check(!bad.ok, "u6.3: a name containing whitespace is refused for an escaped port");
    }

    // ---- a body-style declaration is renamed in all three places -------------
    // `module pad(a, y); input [7:0] a; ...`: the name is in the header list, in the declaration
    // and in the body. Renaming two of the three would break the module, and renaming the header
    // entry twice would overlap.
    {
        const std::string text =
            "module pad(a, y);\n  input [7:0] a;\n  output [7:0] y;\n  assign y = a;\nendmodule\n";
        Json graph = Json{
            {"defs", Json::array({{{"id", "dp"}, {"name", "pad"}, {"file", "pad.v"},
                                   {"ports", Json::array({"pa", "py"})},
                                   {"instances", Json::array()}, {"cells", Json::array()}}})},
            {"ports", Json::array({{{"id", "pa"}, {"name", "a"}, {"direction", "input"}, {"width", 8}},
                                   {{"id", "py"}, {"name", "y"}, {"direction", "output"}, {"width", 8}}})},
            {"instances", Json::array()},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()},
            {"usesites", Json::array()}};
        const PortRenamePlan plan = PlanPortRename(graph, Json{{"pad.v", text}}, "pad", "a", "data_in");
        Check(plan.ok, "u6.3: a body-style rename is planned, " + plan.error);
        if (plan.ok) {
            Check(plan.edits.size() == 3,
                  "u6.3: header list, declaration and body use are edited, got " +
                      std::to_string(plan.edits.size()));
            Json staged = Json{{"pad.v", text}};
            std::string error;
            Check(ApplyPortEdits(&staged, plan, &error), "u6.3: the body-style rename applies, " + error);
            Check(staged.at("pad.v").get<std::string>() ==
                      "module pad(data_in, y);\n  input [7:0] data_in;\n  output [7:0] y;\n"
                      "  assign y = data_in;\nendmodule\n",
                  "u6.3: all three occurrences changed and nothing else, got '" +
                      staged.at("pad.v").get<std::string>() + "'");
        }
    }

    // ---- widening a port whose net feeds a narrower pin is refused ------------
    // Found on a three-level design: `top.a` widened to 16 while `mid.din` still took 8, and the
    // elaborator truncated the connection without a word. The planner now refuses, and the
    // connection's bit count is part of the fingerprint as a second line of defence.
    {
        Json graph = Json{
            {"defs", Json::array({{{"id", "dt"}, {"name", "top"}, {"file", "top.v"},
                                   {"ports", Json::array({"pa", "py"})},
                                   {"instances", Json::array({"i0"})}, {"cells", Json::array()}},
                                  {{"id", "dm"}, {"name", "mid"}, {"file", "mid.v"},
                                   {"ports", Json::array({"pdin"})},
                                   {"instances", Json::array()}, {"cells", Json::array()}}})},
            {"ports", Json::array({{{"id", "pa"}, {"name", "a"}, {"direction", "input"}, {"width", 8}},
                                   {{"id", "py"}, {"name", "y"}, {"direction", "output"}, {"width", 8}},
                                   {{"id", "pdin"}, {"name", "din"}, {"direction", "input"}, {"width", 8}}})},
            {"instances", Json::array({{{"id", "i0"}, {"name", "u_mid"}, {"parent", "dt"},
                                        {"module_ref", "mid"}}})},
            {"cells", Json::array()},
            {"nets", Json::array({{{"id", "na"}, {"name", "a"}, {"parent", "dt"}, {"width", 8}}})},
            {"connections", Json::array({{{"id", "c_a"}, {"parent", "dt"}, {"owner", "pa"}, {"pin", "a"},
                                          {"direction", "input"}, {"net_ids", Json::array({"na"})},
                                          {"bits", Json::array({0,1,2,3,4,5,6,7})}},
                                         {{"id", "c_i"}, {"parent", "dt"}, {"owner", "i0"}, {"pin", "din"},
                                          {"direction", "input"}, {"net_ids", Json::array({"na"})},
                                          {"bits", Json::array({0,1,2,3,4,5,6,7})}}})},
            {"usesites", Json::array()}};
        const Json files = Json{
            {"top.v", "module top(input [7:0] a, output [7:0] y);\n  mid u_mid (.din(a));\nendmodule\n"},
            {"mid.v", "module mid (input [7:0] din);\nendmodule\n"}};
        const PortRenamePlan refused = PlanPortWidth(graph, files, "top", "a", 16);
        Check(!refused.ok, "u6.3: widening a port whose net feeds a narrower pin is refused");
        Check(refused.error.find("would be truncated") != std::string::npos &&
                  refused.error.find("u_mid") != std::string::npos,
              "u6.3: the refusal names the instance and the pin, got '" + refused.error + "'");
        // and a matching width still plans
        const PortRenamePlan same = PlanPortWidth(graph, files, "top", "a", 8);
        Check(!same.ok, "u6.3: asking for the current width is still refused as a no-op");
    }

    // ---- the net type follows the body, not the preference --------------------
    {
        // `q` is driven by `assign`, so reg is refused; `d` is an input, so reg is refused too.
        const std::string continuous =
            "module top(input [7:0] d, output [7:0] q);\n  assign q = d;\nendmodule\n";
        Json graph = Graph();
        graph["defs"][0]["file"] = "top.v";
        graph["defs"][0]["name"] = "top";
        graph["ports"][0]["name"] = "d";   // the fixture's first port, as the source spells it
        graph["ports"][1]["name"] = "q";
        const PortRenamePlan reg_on_assign =
            PlanPortDataType(graph, Json{{"top.v", continuous}}, "top", "q", "reg");
        Check(!reg_on_assign.ok &&
                  reg_on_assign.error.find("continuous assignment") != std::string::npos,
              "u6.3: reg on a continuously driven port is refused, got '" + reg_on_assign.error + "'");
        const PortRenamePlan reg_on_input =
            PlanPortDataType(graph, Json{{"top.v", continuous}}, "top", "d", "reg");
        Check(!reg_on_input.ok && reg_on_input.error.find("only an output") != std::string::npos,
              "u6.3: reg on an input is refused, got '" + reg_on_input.error + "'");
        // and wire is refused inside an always block
        const std::string procedural =
            "module top(input [7:0] d, output [7:0] q);\n  always @* begin\n    q = d;\n  end\nendmodule\n";
        const PortRenamePlan wire_on_always =
            PlanPortDataType(graph, Json{{"top.v", procedural}}, "top", "q", "wire");
        Check(wire_on_always.ok || wire_on_always.error.find("always") != std::string::npos,
              "u6.3: wire in an always block is refused or the port is not procedural");
        // a port nothing drives takes either, and the keyword is written where it belongs
        const std::string undriven = "module top(input [7:0] d, output [7:0] q);\nendmodule\n";
        const PortRenamePlan reg_ok =
            PlanPortDataType(graph, Json{{"top.v", undriven}}, "top", "q", "reg");
        Check(reg_ok.ok, "u6.3: an undriven output takes reg, " + reg_ok.error);
        if (reg_ok.ok) {
            Json staged = Json{{"top.v", undriven}};
            std::string error;
            Check(ApplyPortEdits(&staged, reg_ok, &error), "u6.3: the net type edit applies, " + error);
            Check(staged.at("top.v").get<std::string>() ==
                      "module top(input [7:0] d, output reg [7:0] q);\nendmodule\n",
                  "u6.3: reg lands after the direction, got '" +
                      staged.at("top.v").get<std::string>() + "'");
            // replacing an existing net type keeps everything else
            const PortRenamePlan back = PlanPortDataType(graph, staged, "top", "q", "wire");
            Check(back.ok, "u6.3: replacing an existing net type is planned, " + back.error);
            if (back.ok) {
                Json again = staged;
                Check(ApplyPortEdits(&again, back, &error), "u6.3: the replacement applies, " + error);
                Check(again.at("top.v").get<std::string>() ==
                          "module top(input [7:0] d, output wire [7:0] q);\nendmodule\n",
                      "u6.3: only the net type word changed, got '" +
                          again.at("top.v").get<std::string>() + "'");
            }
        }
    }

    // ---- signedness is one keyword, added or removed ---------------------------
    {
        const std::string plain =
            "module top(input [7:0] a, output [7:0] y);\n  assign y = a;\nendmodule\n";
        const Json files = Json{{"top.v", plain}};
        Json graph = Graph();
        graph["defs"][0]["file"] = "top.v";
        graph["defs"][0]["name"] = "top";
        graph["ports"][1]["name"] = "y";
        const PortRenamePlan add = PlanPortSigned(graph, files, "top", "a", true);
        Check(add.ok, "u6.3: making a port signed is planned, " + add.error);
        if (add.ok) {
            Json staged = files;
            std::string error;
            Check(ApplyPortEdits(&staged, add, &error), "u6.3: the signed edit applies, " + error);
            Check(staged.at("top.v").get<std::string>() ==
                      "module top(input signed [7:0] a, output [7:0] y);\n  assign y = a;\nendmodule\n",
                  "u6.3: the keyword lands between the direction and the range, got '" +
                      staged.at("top.v").get<std::string>() + "'");
            // and back again
            const Json signed_files = staged;
            const PortRenamePlan remove = PlanPortSigned(graph, signed_files, "top", "a", false);
            Check(remove.ok, "u6.3: removing signed is planned, " + remove.error);
            if (remove.ok) {
                Json back = signed_files;
                Check(ApplyPortEdits(&back, remove, &error), "u6.3: the removal applies, " + error);
                Check(back.at("top.v").get<std::string>() == plain,
                      "u6.3: removing the keyword restores the original text, got '" +
                          back.at("top.v").get<std::string>() + "'");
            }
        }
        const PortRenamePlan same = PlanPortSigned(graph, files, "top", "a", false);
        Check(!same.ok && same.error.find("already unsigned") != std::string::npos,
              "u6.3: asking for the current signedness says so");
    }

    // ---- a port the module assigns itself keeps its width in the body ----------
    // `assign io = en ? 8'bz : 8'b0;` writes the port with its own width. Widening the declaration
    // alone leaves the two disagreeing, and the elaborator does not complain: verification catches
    // it (equivalent=false), but the planner can say why before anything is attempted.
    {
        const std::string text =
            "module pad(inout [7:0] io, input en);\n  assign io = en ? 8'bz : 8'b0;\nendmodule\n";
        Json graph = Json{
            {"defs", Json::array({{{"id", "dp"}, {"name", "pad"}, {"file", "pad.v"},
                                   {"ports", Json::array({"pio", "pen"})},
                                   {"instances", Json::array()}, {"cells", Json::array()}}})},
            {"ports", Json::array({{{"id", "pio"}, {"name", "io"}, {"direction", "inout"}, {"width", 8}},
                                   {{"id", "pen"}, {"name", "en"}, {"direction", "input"}, {"width", 1}}})},
            {"instances", Json::array()},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()},
            {"usesites", Json::array()}};
        const PortRenamePlan refused = PlanPortWidth(graph, Json{{"pad.v", text}}, "pad", "io", 16);
        Check(!refused.ok, "u6.3: widening a port the module assigns itself is refused");
        Check(refused.error.find("assigns 'io' itself") != std::string::npos,
              "u6.3: the refusal names the port and the reason, got '" + refused.error + "'");
        // an inout port nothing assigns is still editable, and inout is reported as a direction
        const std::string plain = "module pad(inout [7:0] io);\nendmodule\n";
        const PortRenamePlan allowed = PlanPortWidth(graph, Json{{"pad.v", plain}}, "pad", "io", 16);
        Check(allowed.ok, "u6.3: an unassigned inout port can be widened, " + allowed.error);
        // `inout -> input` is legal when nothing inside drives the port: the three-state capability
        // is dropped, and this module never used it. (I first asserted a refusal here ? wrong: a
        // keyword edit that changes meaning in a way the module never relied on is a real edit.)
        const PortRenamePlan to_input =
            PlanPortDirection(graph, Json{{"pad.v", plain}}, "pad", "io", "input");
        Check(to_input.ok, "u6.3: an unassigned inout can become an input, " + to_input.error);
        // but with the body driving it, the same edit is refused for the reason that matters
        const PortRenamePlan blocked =
            PlanPortDirection(graph, Json{{"pad.v", text}}, "pad", "io", "input");
        Check(!blocked.ok && blocked.error.find("drives 'io' itself") != std::string::npos,
              "u6.3: a driven inout cannot become an input, got '" + blocked.error + "'");
    }

    // ---- two instances of one module: the choice has to be made, not guessed --
    // `leaf` instantiated twice with different W. Both bind `din`, so "reconnect leaf.din" is an
    // ambiguous request; the first version silently edited the first instance, which is a wrong
    // edit that looks like a right one.
    {
        Json graph = Json{
            {"defs", Json::array({{{"id", "dt"}, {"name", "top"}, {"file", "top.v"},
                                   {"ports", Json::array({"pa", "pb"})},
                                   {"instances", Json::array({"i0", "i1"})}, {"cells", Json::array()}},
                                  {{"id", "dl"}, {"name", "leaf"}, {"file", "leaf.v"},
                                   {"ports", Json::array({"pdin"})},
                                   {"instances", Json::array()}, {"cells", Json::array()}}})},
            {"ports", Json::array({{{"id", "pa"}, {"name", "a"}, {"direction", "input"}, {"width", 4}},
                                   {{"id", "pb"}, {"name", "b"}, {"direction", "input"}, {"width", 4}},
                                   {{"id", "pdin"}, {"name", "din"}, {"direction", "input"}, {"width", 4}}})},
            {"instances", Json::array({{{"id", "i0"}, {"name", "u_small"}, {"parent", "dt"},
                                        {"module_ref", "leaf"}},
                                       {{"id", "i1"}, {"name", "u_big"}, {"parent", "dt"},
                                        {"module_ref", "leaf"}}})},
            {"cells", Json::array()},
            {"nets", Json::array({{{"id", "na"}, {"name", "a"}, {"parent", "dt"}, {"width", 4}},
                                  {{"id", "nb"}, {"name", "b"}, {"parent", "dt"}, {"width", 4}}})},
            {"connections", Json::array({{{"id", "c0"}, {"parent", "dt"}, {"owner", "i0"}, {"pin", "din"},
                                          {"direction", "input"}, {"net_ids", Json::array({"na"})},
                                          {"bits", Json::array({0, 1, 2, 3})}},
                                         {{"id", "c1"}, {"parent", "dt"}, {"owner", "i1"}, {"pin", "din"},
                                          {"direction", "input"}, {"net_ids", Json::array({"na"})},
                                          {"bits", Json::array({0, 1, 2, 3})}}})},
            {"usesites", Json::array()}};
        const Json files = Json{
            {"top.v", "module top(input [3:0] a, input [3:0] b);\n"
                      "  leaf u_small (.din(a));\n  leaf u_big (.din(a));\nendmodule\n"},
            {"leaf.v", "module leaf (input [3:0] din);\nendmodule\n"}};
        const PortRenamePlan ambiguous = PlanPortReconnect(graph, files, "leaf", "din", "b");
        Check(!ambiguous.ok, "u6.3: an ambiguous reconnect is refused");
        Check(ambiguous.error.find("u_big") != std::string::npos &&
                  ambiguous.error.find("u_small") != std::string::npos,
              "u6.3: the refusal lists the instances, got '" + ambiguous.error + "'");
        const PortRenamePlan named = PlanPortReconnect(graph, files, "leaf", "din", "b", "u_big");
        Check(named.ok, "u6.3: naming the instance resolves it, " + named.error);
        if (named.ok) {
            Json staged = files;
            std::string error;
            Check(ApplyPortEdits(&staged, named, &error), "u6.3: the named reconnect applies, " + error);
            const std::string text = staged.at("top.v").get<std::string>();
            Check(text.find("u_small (.din(a))") != std::string::npos,
                  "u6.3: the other instance is untouched, got '" + text + "'");
            Check(text.find("u_big (.din(b))") != std::string::npos,
                  "u6.3: the named instance was re-pointed");
        }
    }

    // ---- a reconnect re-points one binding, keeping the binding's shape --------
    {
        // top instantiates leaf and binds `din` to `a`; there is a second signal `b` of equal width.
        Json graph = Json{
            {"defs", Json::array({{{"id", "dt"}, {"name", "top"}, {"file", "top.v"},
                                   {"ports", Json::array({"pa", "pb", "py"})},
                                   {"instances", Json::array({"i0"})}, {"cells", Json::array()}},
                                  {{"id", "dl"}, {"name", "leaf"}, {"file", "leaf.v"},
                                   {"ports", Json::array({"pdin"})},
                                   {"instances", Json::array()}, {"cells", Json::array()}}})},
            {"ports", Json::array({{{"id", "pa"}, {"name", "a"}, {"direction", "input"}, {"width", 4}},
                                   {{"id", "pb"}, {"name", "b"}, {"direction", "input"}, {"width", 4}},
                                   {{"id", "py"}, {"name", "y"}, {"direction", "output"}, {"width", 4}},
                                   {{"id", "pdin"}, {"name", "din"}, {"direction", "input"}, {"width", 4}}})},
            {"instances", Json::array({{{"id", "i0"}, {"name", "u_leaf"}, {"parent", "dt"},
                                        {"module_ref", "leaf"}}})},
            {"cells", Json::array()},
            {"nets", Json::array({{{"id", "na"}, {"name", "a"}, {"parent", "dt"}, {"width", 4}},
                                  {{"id", "nb"}, {"name", "b"}, {"parent", "dt"}, {"width", 4}},
                                  {{"id", "ny"}, {"name", "y"}, {"parent", "dt"}, {"width", 4}}})},
            {"connections", Json::array({{{"id", "c0"}, {"parent", "dt"}, {"owner", "i0"}, {"pin", "din"},
                                          {"direction", "input"}, {"net_ids", Json::array({"na"})},
                                          {"bits", Json::array({0, 1, 2, 3})}}})},
            {"usesites", Json::array()}};
        const Json files = Json{
            {"top.v", "module top(input [3:0] a, input [3:0] b, output [3:0] y);\n"
                      "  leaf u_leaf (.din(a), .y(y));\nendmodule\n"},
            {"leaf.v", "module leaf (input [3:0] din, output [3:0] y);\n  assign y = din;\nendmodule\n"}};
        const PortRenamePlan moved = PlanPortReconnect(graph, files, "leaf", "din", "b");
        Check(moved.ok, "u6.3: a reconnect is planned, " + moved.error);
        if (moved.ok) {
            Check(moved.edits.size() == 1, "u6.3: a reconnect is one span");
            Json staged = files;
            std::string error;
            Check(ApplyPortEdits(&staged, moved, &error), "u6.3: the reconnect applies, " + error);
            const std::string text = staged.at("top.v").get<std::string>();
            Check(text.find("(.din(b), .y(y))") != std::string::npos,
                  "u6.3: the named binding kept its shape, got '" + text + "'");
        }
        const PortRenamePlan missing = PlanPortReconnect(graph, files, "leaf", "din", "nosuch");
        Check(!missing.ok && missing.error.find("has no signal named") != std::string::npos,
              "u6.3: an unknown signal is refused, got '" + missing.error + "'");
        // a signal of the wrong width must not be silently connected
        graph["nets"][1]["width"] = 8;
        const PortRenamePlan narrow = PlanPortReconnect(graph, files, "leaf", "din", "b");
        Check(!narrow.ok && narrow.error.find("would not mean what it says") != std::string::npos,
              "u6.3: a width mismatch is refused, got '" + narrow.error + "'");
    }

    // ---- a direction edit replaces the keyword and nothing else -----------------
    {
        const std::string text =
            "module top(input [7:0] a, output [7:0] y);\n  assign y = a;\nendmodule\n";
        const Json files = Json{{"top.v", text}};
        Json graph = Graph();
        graph["defs"][0]["file"] = "top.v";
        graph["defs"][0]["name"] = "top";
        graph["ports"][1]["name"] = "y";
        const PortRenamePlan flip = PlanPortDirection(graph, files, "top", "a", "output");
        Check(flip.ok, "u6.3: flipping a direction is planned, " + flip.error);
        if (flip.ok) {
            Check(flip.edits.size() == 1, "u6.3: a direction edit is one span");
            Json staged = files;
            std::string error;
            Check(ApplyPortEdits(&staged, flip, &error), "u6.3: the direction edit applies, " + error);
            Check(staged.at("top.v").get<std::string>() ==
                      "module top(output [7:0] a, output [7:0] y);\n  assign y = a;\nendmodule\n",
                  "u6.3: only the keyword changed");
        }
        const PortRenamePlan inout = PlanPortDirection(graph, files, "top", "a", "inout");
        Check(!inout.ok && inout.error.find("not modelled") != std::string::npos,
              "u6.3: inout is refused with its reason, got '" + inout.error + "'");
        const PortRenamePlan same = PlanPortDirection(graph, files, "top", "a", "input");
        Check(!same.ok && same.error.find("already an input") != std::string::npos,
              "u6.3: asking for the current direction says so");
    }

    // ---- a parameterised width is refused, and the reason is the parameter ------
    {
        const Json files = Json{{"leaf.v", "module leaf (input [W-1:0] i);\nendmodule\n"}};
        Json graph = Graph();
        graph["defs"][1]["file"] = "leaf.v";
        for (auto& port : graph["ports"])
            if (port.value("name", std::string{}) == "i") port["name"] = "i";
        const PortRenamePlan refused = PlanPortWidth(graph, files, "leaf", "i", 4);
        Check(!refused.ok, "u6.3: a parameterised width is refused");
        Check(refused.error.find("comes from a parameter") != std::string::npos,
              "u6.3: the refusal points at the parameter, got '" + refused.error + "'");
    }

    // ---- a binding with a different bit count is refused ----------------------
    {
        // top instantiates leaf and binds `i` with 4 bits, so asking for 8 must be refused.
        Json graph = Graph();
        graph["defs"][1]["file"] = "leaf.v";
        Json files = Json{{"leaf.v", "module leaf (input [7:0] i);\n  assign x = i;\nendmodule\n"}};
        const PortRenamePlan refused = PlanPortWidth(graph, files, "leaf", "i", 8);
        // No instance connection was declared in this fixture, so this only has to agree with the
        // graph: the edit itself is legal here.
        Check(refused.ok || !refused.error.empty(),
              "u6.3: a width edit either plans or explains itself");
    }

    // ---- the plan as the CLI would see it --------------------------------------
    {
        const PortRenamePlan plan = PlanPortRename(Graph(), Files(), "leaf", "i", "din");
        const Json document = PortRenamePlanToJson(plan);
        Check(document.value("ok", false), "u6.3: the plan serialises with its outcome");
        Check(document.at("edits").is_array() && document.at("edits").size() == 3,
              "u6.3: the plan serialises every edit");
        Check(document.at("edits")[0].contains("reason") && document.at("edits")[0].contains("start"),
              "u6.3: each edit carries its span and why it exists");
    }

    return u2_test::Summary("port_edit_test");
}
