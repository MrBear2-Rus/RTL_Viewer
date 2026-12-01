// The edit-grade port declaration locator, pinned against shapes the scanner gets wrong.
//
// Every expectation here was first observed with a probe (`out/perf-lab/probe_port_decl.cpp`)
// and then written down, so this suite records behaviour rather than my guess. Three of these
// cases are exactly where `u2_source::ScanModule` is not good enough to edit against: a span
// with a leading newline or a CRLF byte, a body-style declaration whose first name it reads as
// `reg [3:0] q`. (Escaped identifiers used to be refused here; round 21 taught the locator to
// match them by their bare name, and this suite records that instead.)
#include <cstdio>
#include <string>

#include "graph_edit/u2_port_decl.h"
#include "u2_test_support.h"

using namespace sigflow::graph_edit::u2;

namespace {

void Check(bool condition, const std::string& label) { u2_test::Check(condition, label); }

std::string Slice(const std::string& text, const PortDeclaration& declaration) {
    if (!declaration.ok || declaration.end <= declaration.start) return {};
    return text.substr(declaration.start, declaration.end - declaration.start);
}

bool HasCr(const std::string& text) { return text.find('\r') != std::string::npos; }

}  // namespace

int main() {
    // ---- ANSI, one port per line: the span is the item alone -------------------
    {
        const std::string text =
            "module top (\n  input [7:0] a,\n  output [7:0] y\n);\nendmodule\n";
        const PortDeclaration a = LocatePortDeclaration(text, "top", "a");
        Check(a.ok, "u6.2: an ANSI port is located, " + a.error);
        if (a.ok) {
            Check(Slice(text, a) == "input [7:0] a", "u6.2: the span is the declaration without the comma");
            Check(text.substr(a.name_start, a.name_end - a.name_start) == "a", "u6.2: the identifier span is the name");
            Check(a.direction == "input" && a.range_text == "[7:0]" && !a.range_is_parameterised,
                  "u6.2: direction and range are read verbatim");
            Check(!a.shared_declaration, "u6.2: an ANSI item owns its own declaration");
            Check(a.line == 2 && a.column == 15, "u6.2: the identifier position is reported");
        }
        const PortDeclaration y = LocatePortDeclaration(text, "top", "y");
        Check(y.ok && Slice(text, y) == "output [7:0] y",
              "u6.2: the last port has no trailing comma or newline in its span");
    }

    // ---- two ports on one line, keyword soup ---------------------------------
    {
        const std::string text =
            "module top (input wire signed [W-1:0] i, output reg [3:0] q);\nendmodule\n";
        const PortDeclaration i = LocatePortDeclaration(text, "top", "i");
        Check(i.ok, "u6.2: a port with keywords is located, " + i.error);
        if (i.ok) {
            Check(Slice(text, i) == "input wire signed [W-1:0] i", "u6.2: every keyword stays inside the span");
            Check(i.direction == "input" && i.net_type == "wire" && i.is_signed,
                  "u6.2: direction, net type and signedness are separated");
            Check(i.range_text == "[W-1:0]" && i.range_is_parameterised,
                  "u6.2: a parameterised range is kept verbatim and flagged");
        }
        const PortDeclaration q = LocatePortDeclaration(text, "top", "q");
        Check(q.ok && q.net_type == "reg" && !q.is_signed && q.range_text == "[3:0]",
              "u6.2: reg without signed is read correctly");
    }

    // ---- body-style declarations, including a shared one ---------------------
    {
        const std::string text =
            "module top (a, y);\n  input [7:0] a;\n  output reg [3:0] q, r;\nendmodule\n";
        const PortDeclaration a = LocatePortDeclaration(text, "top", "a");
        Check(a.ok && Slice(text, a) == "input [7:0] a" && a.shape == PortDeclShape::body,
              "u6.2: a body declaration is located without its semicolon");
        const PortDeclaration q = LocatePortDeclaration(text, "top", "q");
        Check(q.ok, "u6.2: the first name of a shared body declaration is located, " + q.error);
        if (q.ok) {
            // The scanner reports this name as "reg [3:0] q" with width 1; the locator must not.
            Check(text.substr(q.name_start, q.name_end - q.name_start) == "q",
                  "u6.2: the name inside a shared declaration is the name, not the keywords");
            Check(q.range_text == "[3:0]" && q.net_type == "reg" && !q.shared_declaration,
                  "u6.2: the first name owns the range");
        }
        const PortDeclaration r = LocatePortDeclaration(text, "top", "r");
        Check(r.ok, "u6.2: a later name of a shared declaration is located, " + r.error);
        if (r.ok) {
            Check(r.shared_declaration && r.shape == PortDeclShape::continuation,
                  "u6.2: a continuation item is marked as sharing its declaration");
            Check(Slice(text, r) == "r", "u6.2: a continuation item's span is just its name");
            Check(r.direction.empty() && r.range_text.empty(),
                  "u6.2: a continuation item carries no direction or range of its own");
        }
    }

    // ---- a comment before the port is not part of the span -------------------
    {
        const std::string text =
            "module top (\n  // input [7:0] not_a_port,\n  input [7:0] real_port\n);\nendmodule\n";
        const PortDeclaration port = LocatePortDeclaration(text, "top", "real_port");
        Check(port.ok, "u6.2: a port after a comment is located, " + port.error);
        if (port.ok) {
            Check(Slice(text, port) == "input [7:0] real_port",
                  "u6.2: the span starts at the declaration, not at the comment");
            Check(Slice(text, port).find("//") == std::string::npos,
                  "u6.2: no comment text is inside the span");
        }
        const PortDeclaration ghost = LocatePortDeclaration(text, "top", "not_a_port");
        Check(!ghost.ok, "u6.2: a name that only appears in a comment is not a port");
    }

    // ---- CRLF: no carriage return survives into the span --------------------
    {
        const std::string text =
            "module top (\r\n  input [7:0] a,\r\n  output y\r\n);\r\nendmodule\r\n";
        const PortDeclaration a = LocatePortDeclaration(text, "top", "a");
        Check(a.ok && Slice(text, a) == "input [7:0] a", "u6.2: a CRLF file still yields a clean span");
        if (a.ok) Check(!HasCr(Slice(text, a)), "u6.2: the span carries no carriage return");
    }

    // ---- escaped identifiers are located by their bare name -----------------
    // Round 21 made these editable: the graph stores `a.b`, the source writes `\a.b `, and the
    // locator matches through the escape and records that the source spells it that way.
    {
        // A legal escaped declaration needs a direction, like any ANSI header.
        const std::string text = "module top (input [1:0] \\a.b );\nendmodule\n";
        const PortDeclaration escaped = LocatePortDeclaration(text, "top", "a.b");
        Check(escaped.ok, "u6.2: an escaped identifier is located by its bare name, " + escaped.error);
        if (escaped.ok) {
            Check(escaped.escaped, "u6.2: the declaration records that the source escaped it");
            Check(Slice(text, escaped) == "input [1:0] \\a.b",
                  "u6.2: the span still covers the declaration, got '" + Slice(text, escaped) + "'");
            Check(text.substr(escaped.name_start, escaped.name_end - escaped.name_start) == "\\a.b",
                  "u6.2: the name span covers the escaped token without its terminator");
        }
        // Both spellings find the same declaration: the graph passes the bare name, a person may
        // paste the escaped one, and neither should have to know which the parser wants.
        const PortDeclaration literal = LocatePortDeclaration(text, "top", "\\a.b");
        Check(literal.ok, "u6.2: the escaped spelling also locates the declaration");
        if (literal.ok && escaped.ok)
            Check(literal.name_start == escaped.name_start,
                  "u6.2: both spellings resolve to the same span");
    }

    // ---- a port that is only used, not declared ----------------------------
    {
        const std::string text = "module top (input [7:0] a);\n  assign a = 1;\nendmodule\n";
        Check(LocatePortDeclaration(text, "top", "a").ok,
              "u6.2: a port is found even when its name also appears in the body");
        Check(!LocatePortDeclaration(text, "top", "w").ok,
              "u6.2: a signal that is not a port is not located");
    }

    // ---- refusals name what is missing ------------------------------------
    {
        const PortDeclaration other = LocatePortDeclaration("module other (input a);\nendmodule\n", "top", "a");
        Check(!other.ok && other.error.find("is not in this source file") != std::string::npos,
              "u6.2: an absent module names the module");
        const PortDeclaration absent = LocatePortDeclaration("module top (input a);\nendmodule\n", "top", "zz");
        Check(!absent.ok && absent.error.find("does not declare a port") != std::string::npos,
              "u6.2: an absent port names the port");
        Check(!LocatePortDeclaration("", "top", "a").ok, "u6.2: empty source is refused");
    }

    // ---- the offset form cross-checks the graph's own origin ---------------
    {
        const std::string text = "module top (input [7:0] a);\nendmodule\n";
        const PortDeclaration plain = LocatePortDeclaration(text, "top", "a");
        Check(plain.ok, "u6.2: the offset form has a baseline");
        if (plain.ok) {
            const PortDeclaration at =
                LocatePortDeclarationAt(text, "top", "a", plain.name_start);
            Check(at.ok && at.name_start == plain.name_start,
                  "u6.2: a matching origin offset locates the same declaration");
            const PortDeclaration wrong =
                LocatePortDeclarationAt(text, "top", "a", plain.name_start + 1);
            Check(!wrong.ok, "u6.2: a mismatched origin offset is refused, not silently accepted");
        }
    }

    // ---- module with a parameter list and no ports -------------------------
    {
        const std::string text = "module top #(parameter W = 4) ();\nendmodule\n";
        const PortDeclaration none = LocatePortDeclaration(text, "top", "a");
        Check(!none.ok, "u6.2: a module with an empty port list declares no port");
        const std::string params = "module top #(parameter W = 4) (input [W-1:0] i);\nendmodule\n";
        const PortDeclaration i = LocatePortDeclaration(params, "top", "i");
        Check(i.ok && i.range_is_parameterised,
              "u6.2: a parameterised module header still locates its port");
    }

    return u2_test::Summary("port_decl_test");
}
