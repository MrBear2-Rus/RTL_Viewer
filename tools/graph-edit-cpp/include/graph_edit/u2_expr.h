#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// A minimal source-expression parser for the C++ editing path (ported from
// sg_expr.py).  It only accepts the subset the product can honestly round-trip:
// identifiers with an optional select, sized and plain literals, concatenation,
// unary/binary operators, parentheses and the ternary operator.  Anything else
// (calls, casts, `**`, strings) is refused with a span, not parsed loosely.
using Json = nlohmann::json;

struct ExprNode {
    std::string kind;       // literal | ref | unary | binary | ternary | concat
    std::string text;       // the exact source text of the node
    std::string op;         // operator or selected bit range ("" when unused)
    std::size_t start = 0;
    std::size_t end = 0;
    long long literal_value = 0;
    bool has_literal_value = false;
    std::vector<ExprNode> children;
};

struct ExprParseResult {
    bool ok = false;
    ExprNode root;
    std::vector<ExprNode> nodes;        // every node, root first
    std::string error_code;             // expr.<reason>
    std::string error_message;
    std::size_t error_start = 0;
    std::size_t error_end = 0;
};

// Parses one expression occupying the whole `text` (whitespace allowed at the
// edges).  `base` is added to every span so callers can map back to a file.
ExprParseResult ParseExpression(const std::string& text, std::size_t base = 0);

// A token view, exposed because the tests (and the patch planner) need to know how
// `8'hFF` or `a[3:0]` was split.
struct ExprToken {
    std::string kind;       // ident | number | punct | eof
    std::string text;
    std::size_t start = 0;
    std::size_t end = 0;
};
std::vector<ExprToken> TokenizeExpression(const std::string& text,
                                          std::size_t base = 0);

}  // namespace sigflow::graph_edit
