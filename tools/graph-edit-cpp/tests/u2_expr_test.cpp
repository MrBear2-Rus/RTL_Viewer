// Expression parsing: the accepted subset, the spans, literal values, and the
// refusals that keep a call or an unbalanced bracket from being parsed loosely.
#include <cstdio>
#include <string>

#include "graph_edit/u2_expr.h"

using sigflow::graph_edit::ExprParseResult;
using sigflow::graph_edit::ParseExpression;
using sigflow::graph_edit::TokenizeExpression;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

ExprParseResult Parse(const std::string& text) {
    return ParseExpression(text);
}

}  // namespace

int main() {
    try {
        // (a) a plain reference, with span offsets.
        {
            const auto parsed = Parse("  data  ");
            Check(parsed.ok, "u5.3/expr: a reference parses", parsed.error_message);
            Check(parsed.root.kind == "ref" && parsed.root.text == "data",
                  "u5.3/expr: the root is the reference", parsed.root.text);
            Check(parsed.root.start == 2 && parsed.root.end == 6,
                  "u5.3/expr: the span excludes the whitespace",
                  std::to_string(parsed.root.start) + ".." +
                      std::to_string(parsed.root.end));
        }
        // (b) a select keeps its range text.
        {
            const auto parsed = Parse("bus[7:4]");
            Check(parsed.ok && parsed.root.kind == "ref",
                  "u5.3/expr: a select parses", parsed.error_message);
            Check(parsed.root.op == "7:4",
                  "u5.3/expr: the select range is kept", parsed.root.op);
            const auto bit = Parse("flag[3]");
            Check(bit.ok && bit.root.op == "3",
                  "u5.3/expr: a single bit select is kept", bit.root.op);
        }
        // (c) literals decode, including sized ones.
        {
            const auto plain = Parse("42");
            Check(plain.ok && plain.root.has_literal_value &&
                      plain.root.literal_value == 42,
                  "u5.3/expr: a decimal literal decodes");
            const auto hex = Parse("8'hFF");
            Check(hex.ok && hex.root.literal_value == 255,
                  "u5.3/expr: a sized hex literal decodes",
                  std::to_string(hex.root.literal_value));
            const auto binary = Parse("4'b1010");
            Check(binary.ok && binary.root.literal_value == 10,
                  "u5.3/expr: a sized binary literal decodes");
            const auto must = Parse("8'hx");
            Check(!must.ok && must.error_code == "expr.literal_unsupported",
                  "u5.3/expr: a four-state literal is refused, not valued",
                  must.error_code);
        }
        // (d) operator precedence shapes the tree.
        {
            const auto parsed = Parse("a + b * c");
            Check(parsed.ok && parsed.root.kind == "binary" && parsed.root.op == "+",
                  "u5.3/expr: the root is the lowest-precedence operator",
                  parsed.root.op);
            Check(parsed.root.children.size() == 2 &&
                      parsed.root.children[1].op == "*",
                  "u5.3/expr: multiply binds tighter than add",
                  parsed.root.children[1].op);
            const auto comparison = Parse("a == b & c");
            Check(comparison.ok && comparison.root.op == "&",
                  "u5.3/expr: bitwise-and is below equality",
                  comparison.root.op);
            const auto parens = Parse("(a + b) * c");
            Check(parens.ok && parens.root.op == "*",
                  "u5.3/expr: parentheses override precedence",
                  parens.root.op);
        }
        // (e) unary operators fold into literal values.
        {
            const auto negated = Parse("-5");
            Check(negated.ok && negated.root.kind == "unary" &&
                      negated.root.literal_value == -5,
                  "u5.3/expr: unary minus folds a literal",
                  std::to_string(negated.root.literal_value));
            const auto inverted = Parse("~4'b1010");
            Check(inverted.ok && inverted.root.kind == "unary",
                  "u5.3/expr: unary not parses");
        }
        // (f) concatenation and ternary.
        {
            const auto concat = Parse("{a, b[1:0]}");
            Check(concat.ok && concat.root.kind == "concat" &&
                      concat.root.children.size() == 2,
                  "u5.3/expr: a concatenation has both parts",
                  concat.error_message);
            const auto ternary = Parse("sel ? a : b");
            Check(ternary.ok && ternary.root.kind == "ternary" &&
                      ternary.root.children.size() == 3,
                  "u5.3/expr: a ternary has three children",
                  ternary.error_message);
        }
        // (g) every node is listed, root first, with spans inside the text.
        {
            const auto parsed = Parse("a & b");
            Check(parsed.nodes.size() == 3,
                  "u5.3/expr: the node list holds the root and both operands",
                  std::to_string(parsed.nodes.size()));
            Check(parsed.nodes[0].kind == "binary" &&
                      parsed.nodes[1].kind == "ref" &&
                      parsed.nodes[2].kind == "ref",
                  "u5.3/expr: the nodes are listed root first");
        }
        // (h) refusals carry a code and a span.
        {
            const auto call = Parse("f(a)");
            Check(!call.ok && call.error_code == "expr.call_unsupported",
                  "u5.3/expr: a function call is refused", call.error_code);
            const auto unbalanced = Parse("(a + b");
            Check(!unbalanced.ok && unbalanced.error_code ==
                      "expr.unbalanced_parenthesis",
                  "u5.3/expr: an unbalanced paren is refused",
                  unbalanced.error_code);
            const auto trailing = Parse("a b");
            Check(!trailing.ok && trailing.error_code == "expr.trailing_tokens",
                  "u5.3/expr: trailing tokens are refused", trailing.error_code);
            const auto empty = Parse("   ");
            Check(!empty.ok, "u5.3/expr: an empty expression is refused",
                  empty.error_code);
            Check(!call.ok && call.error_end > call.error_start,
                  "u5.3/expr: a refusal carries a span");
        }
        // (i) tokenization separates sized literals from selects.
        {
            const auto tokens = TokenizeExpression("a[3:0]");
            Check(tokens.size() == 6,
                  "u5.3/expr: the tokens are ident, [, number, :, number, ]",
                  std::to_string(tokens.size()));
            const auto sized = TokenizeExpression("8'hFF");
            Check(sized.size() == 1 && sized[0].kind == "number" &&
                      sized[0].text == "8'hFF",
                  "u5.3/expr: a sized literal is one token",
                  std::to_string(sized.size()) + ":" + sized[0].text);
        }
        // (j) the base offset shifts every span.
        {
            const auto parsed = ParseExpression("ab", 100);
            Check(parsed.ok && parsed.root.start == 100 && parsed.root.end == 102,
                  "u5.3/expr: the base shifts the span",
                  std::to_string(parsed.root.start));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_expr_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_expr_test passed\n");
    return 0;
}
