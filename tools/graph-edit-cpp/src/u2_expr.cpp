#include "graph_edit/u2_expr.h"

#include <cctype>
#include <map>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

bool IsIdentStart(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool IsIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
}

struct Parser {
    const std::string& text;
    std::size_t base = 0;
    std::vector<ExprToken> tokens;
    std::size_t index = 0;
    std::string error_code;
    std::string error_message;
    std::size_t error_start = 0;
    std::size_t error_end = 0;

    const ExprToken& Peek(std::size_t ahead = 0) const {
        const std::size_t at = index + ahead;
        return at < tokens.size() ? tokens[at] : tokens.back();
    }
    bool Failed() const { return !error_code.empty(); }
    void Fail(const std::string& code, const std::string& message) {
        if (Failed()) return;
        error_code = code;
        error_message = message;
        error_start = Peek().start;
        error_end = Peek().end;
    }
};

ExprNode MakeNode(const std::string& kind, const std::string& text, std::size_t start,
                  std::size_t end) {
    ExprNode node;
    node.kind = kind;
    node.text = text;
    node.start = start;
    node.end = end;
    return node;
}

// Precedence climbing, lowest binding power first.
int BinaryPrecedence(const std::string& op) {
    if (op == "||") return 1;
    if (op == "&&") return 2;
    if (op == "|") return 3;
    if (op == "^" || op == "^~" || op == "~^") return 4;
    if (op == "&") return 5;
    if (op == "==" || op == "!=" || op == "===" || op == "!==") return 6;
    if (op == "<" || op == "<=" || op == ">" || op == ">=") return 7;
    if (op == "<<" || op == ">>" || op == "<<<" || op == ">>>") return 8;
    if (op == "+" || op == "-") return 9;
    if (op == "*" || op == "/" || op == "%") return 10;
    return 0;
}

long long ParseLiteralValue(const std::string& text, bool* ok) {
    *ok = false;
    std::string digits = text;
    int width = 0;
    int radix = 10;
    const std::size_t quote = text.find('\'');
    if (quote != std::string::npos) {
        try {
            width = std::stoi(text.substr(0, quote));
        } catch (...) {
            return 0;
        }
        std::string rest = text.substr(quote + 1);
        if (rest.empty()) return 0;
        const char base = static_cast<char>(std::tolower(
            static_cast<unsigned char>(rest.front())));
        if (base == 'b') radix = 2;
        else if (base == 'o') radix = 8;
        else if (base == 'd') radix = 10;
        else if (base == 'h') radix = 16;
        else return 0;
        digits = rest.substr(1);
        for (const char c : digits) {
            if (c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?') return 0;
        }
    }
    try {
        unsigned long long value = 0;
        for (const char c : digits) {
            int digit = -1;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else if (c == '_') continue;
            else return 0;
            if (digit >= radix) return 0;
            value = value * static_cast<unsigned long long>(radix) +
                    static_cast<unsigned long long>(digit);
        }
        (void)width;
        *ok = true;
        return static_cast<long long>(value);
    } catch (...) {
        return 0;
    }
}

ExprNode ParseExpressionAt(Parser& parser);

// A primary: literal, identifier (with optional select), concatenation, or a
// parenthesised expression.
ExprNode ParsePrimary(Parser& parser) {
    const ExprToken token = parser.Peek();
    if (token.kind == "number") {
        ++parser.index;
        bool ok = false;
        const long long value = ParseLiteralValue(token.text, &ok);
        if (!ok) {
            parser.Fail("expr.literal_unsupported",
                        "the literal " + token.text + " cannot be evaluated");
            return ExprNode{};
        }
        ExprNode node = MakeNode("literal", token.text, token.start, token.end);
        node.literal_value = value;
        node.has_literal_value = true;
        return node;
    }
    if (token.kind == "ident") {
        ++parser.index;
        std::string text = token.text;
        std::string select;
        std::size_t end = token.end;
        if (parser.Peek().text == "[") {
            ++parser.index;
            std::string inner;
            int depth = 1;
            while (!parser.Failed()) {
                const ExprToken item = parser.Peek();
                if (item.kind == "eof") {
                    parser.Fail("expr.unbalanced_bracket",
                                "a select is missing its closing bracket");
                    return ExprNode{};
                }
                ++parser.index;
                if (item.text == "[") ++depth;
                if (item.text == "]") {
                    --depth;
                    if (depth == 0) {
                        end = item.end;
                        break;
                    }
                }
                inner += item.text;
            }
            select = inner;
            text = token.text + "[" + inner + "]";
        }
        if (parser.Peek().text == "(") {
            parser.Fail("expr.call_unsupported",
                        "a function call is outside the expression subset");
            return ExprNode{};
        }
        ExprNode node = MakeNode("ref", text, token.start, end);
        node.op = select;
        return node;
    }
    if (token.text == "(") {
        ++parser.index;
        ExprNode inner = ParseExpressionAt(parser);
        if (parser.Failed()) return ExprNode{};
        if (parser.Peek().text != ")") {
            parser.Fail("expr.unbalanced_parenthesis",
                        "a parenthesised expression is missing its closing paren");
            return ExprNode{};
        }
        const ExprToken close = parser.Peek();
        ++parser.index;
        inner.text = "(" + inner.text + ")";
        inner.end = close.end;
        return inner;
    }
    if (token.text == "{") {
        ++parser.index;
        ExprNode node = MakeNode("concat", "{", token.start, token.end);
        std::string text = "{";
        for (;;) {
            ExprNode part = ParseExpressionAt(parser);
            if (parser.Failed()) return ExprNode{};
            text += part.text;
            node.children.push_back(part);
            if (parser.Peek().text == ",") {
                ++parser.index;
                text += ", ";
                continue;
            }
            break;
        }
        if (parser.Peek().text != "}") {
            parser.Fail("expr.unbalanced_brace",
                        "a concatenation is missing its closing brace");
            return ExprNode{};
        }
        const ExprToken close = parser.Peek();
        ++parser.index;
        text += "}";
        node.text = text;
        node.end = close.end;
        return node;
    }
    if (token.kind == "eof") {
        parser.Fail("expr.unexpected_end", "the expression ends unexpectedly");
        return ExprNode{};
    }
    parser.Fail("expr.unexpected_token",
                "unexpected token '" + token.text + "' in an expression");
    return ExprNode{};
}

ExprNode ParseUnary(Parser& parser) {
    const ExprToken token = parser.Peek();
    if (token.text == "-" || token.text == "+" || token.text == "~" ||
        token.text == "!") {
        ++parser.index;
        ExprNode operand = ParseUnary(parser);
        if (parser.Failed()) return ExprNode{};
        ExprNode node = MakeNode("unary", token.text + operand.text, token.start,
                                 operand.end);
        node.op = token.text;
        node.children.push_back(operand);
        if (operand.has_literal_value) {
            node.has_literal_value = true;
            if (token.text == "-") node.literal_value = -operand.literal_value;
            else if (token.text == "+") node.literal_value = operand.literal_value;
            else if (token.text == "~") node.literal_value = ~operand.literal_value;
            else node.literal_value = operand.literal_value == 0 ? 1 : 0;
        }
        return node;
    }
    return ParsePrimary(parser);
}

ExprNode ParseBinary(Parser& parser, int minimum_precedence) {
    ExprNode left = ParseUnary(parser);
    if (parser.Failed()) return ExprNode{};
    for (;;) {
        const ExprToken op = parser.Peek();
        const int precedence = BinaryPrecedence(op.text);
        if (precedence == 0 || precedence < minimum_precedence) break;
        ++parser.index;
        ExprNode right = ParseBinary(parser, precedence + 1);
        if (parser.Failed()) return ExprNode{};
        ExprNode node = MakeNode("binary", left.text + " " + op.text + " " + right.text,
                                 left.start, right.end);
        node.op = op.text;
        node.children.push_back(left);
        node.children.push_back(right);
        left = node;
    }
    return left;
}

ExprNode ParseExpressionAt(Parser& parser) {
    ExprNode condition = ParseBinary(parser, 1);
    if (parser.Failed()) return ExprNode{};
    if (parser.Peek().text != "?") return condition;
    ++parser.index;
    ExprNode then_branch = ParseExpressionAt(parser);
    if (parser.Failed()) return ExprNode{};
    if (parser.Peek().text != ":") {
        parser.Fail("expr.ternary_missing_colon",
                    "a ternary expression is missing ':'");
        return ExprNode{};
    }
    ++parser.index;
    ExprNode else_branch = ParseExpressionAt(parser);
    if (parser.Failed()) return ExprNode{};
    ExprNode node = MakeNode("ternary",
                             condition.text + " ? " + then_branch.text + " : " +
                                 else_branch.text,
                             condition.start, else_branch.end);
    node.children.push_back(condition);
    node.children.push_back(then_branch);
    node.children.push_back(else_branch);
    return node;
}

void Collect(const ExprNode& node, std::vector<ExprNode>* out) {
    out->push_back(node);
    for (const auto& child : node.children) Collect(child, out);
}

}  // namespace

std::vector<ExprToken> TokenizeExpression(const std::string& text, std::size_t base) {
    std::vector<ExprToken> tokens;
    std::size_t index = 0;
    static const char* kPunct[] = {"===", "!==", "<<<", ">>>", "<<", ">>", "<=", ">=",
                                   "==", "!=", "&&", "||", "^~", "~^", "+", "-", "*",
                                   "/", "%", "&", "|", "^", "~", "!", "<", ">", "?",
                                   ":", "(", ")", "{", "}", "[", "]", ",", "'"};
    while (index < text.size()) {
        const char current = text[index];
        if (std::isspace(static_cast<unsigned char>(current))) {
            ++index;
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(current)) ||
            (current == '\'' && index + 1 < text.size())) {
            const std::size_t start = index;
            while (index < text.size() &&
                   (std::isalnum(static_cast<unsigned char>(text[index])) ||
                    text[index] == '_' || text[index] == '\'')) {
                ++index;
            }
            tokens.push_back({"number", text.substr(start, index - start),
                              base + start, base + index});
            continue;
        }
        if (IsIdentStart(current)) {
            const std::size_t start = index;
            while (index < text.size() && IsIdentChar(text[index])) ++index;
            tokens.push_back({"ident", text.substr(start, index - start),
                              base + start, base + index});
            continue;
        }
        bool matched = false;
        for (const char* punct : kPunct) {
            const std::string candidate(punct);
            if (text.compare(index, candidate.size(), candidate) != 0) continue;
            if (candidate == "'") continue;      // part of a sized literal
            tokens.push_back({"punct", candidate, base + index,
                              base + index + candidate.size()});
            index += candidate.size();
            matched = true;
            break;
        }
        if (matched) continue;
        // An unknown character is reported by the parser as an unexpected token.
        tokens.push_back({"punct", std::string(1, current), base + index,
                          base + index + 1});
        ++index;
    }
    // The end-of-input marker is an implementation detail of the parser, not a
    // token a caller should have to filter out.
    return tokens;
}

ExprParseResult ParseExpression(const std::string& text, std::size_t base) {
    ExprParseResult result;
    std::vector<ExprToken> tokens = TokenizeExpression(text, base);
    tokens.push_back({"eof", "", base + text.size(), base + text.size()});
    Parser parser{text, base, tokens, 0, "", "", 0, 0};
    ExprNode root = ParseExpressionAt(parser);
    if (parser.Failed()) {
        result.ok = false;
        result.error_code = parser.error_code;
        result.error_message = parser.error_message;
        result.error_start = parser.error_start;
        result.error_end = parser.error_end;
        return result;
    }
    if (parser.Peek().kind != "eof") {
        result.ok = false;
        result.error_code = "expr.trailing_tokens";
        result.error_message = "unexpected trailing tokens after the expression";
        result.error_start = parser.Peek().start;
        result.error_end = parser.Peek().end;
        return result;
    }
    result.ok = true;
    result.root = root;
    Collect(root, &result.nodes);
    return result;
}

}  // namespace sigflow::graph_edit
