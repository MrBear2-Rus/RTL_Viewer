#include "graph_edit/u2_behavior_scope.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <set>
#include <utility>

#include "graph_edit/u2_layers.h"
#include "graph_edit/u2_types.h"

namespace sigflow::graph_edit::u2 {
namespace {


struct AstView {
    std::map<int, const nlohmann::json*> by_id;
    std::map<int, std::vector<int>> children;

    const nlohmann::json* Node(int id) const {
        const auto found = by_id.find(id);
        return found == by_id.end() ? nullptr : found->second;
    }
    std::vector<int> Ancestors(int id) const {
        std::vector<int> chain;
        const nlohmann::json* node = Node(id);
        int guard = 0;
        while (node != nullptr && guard++ < 4096) {
            const int parent = node->value("parent", -1);
            if (parent < 0) break;
            chain.push_back(parent);
            node = Node(parent);
        }
        return chain;
    }
};

std::string KindOf(const nlohmann::json& node) {
    return node.value("kind", std::string{});
}

void CollectIdentifiers(const AstView& ast, int id, std::vector<std::string>* names,
                        int depth = 0) {
    if (depth > 64) return;
    const nlohmann::json* node = ast.Node(id);
    if (node == nullptr) return;
    if (KindOf(*node) == "AST_IDENTIFIER") {
        const std::string name = node->value("name", std::string{});
        if (!name.empty()) names->push_back(name);
        return;
    }
    const auto found = ast.children.find(id);
    if (found == ast.children.end()) return;
    for (const int child : found->second) CollectIdentifiers(ast, child, names, depth + 1);
}

// Guard identifiers of one `if`/`case`: the members before the first branch.
std::vector<std::string> GuardNames(const AstView& ast, int case_id) {
    std::vector<std::string> names;
    const auto members = ast.children.find(case_id);
    if (members == ast.children.end()) return names;
    for (const int child : members->second) {
        const nlohmann::json* member = ast.Node(child);
        if (member != nullptr && KindOf(*member) == "AST_COND") break;
        CollectIdentifiers(ast, child, &names);
    }
    return names;
}

// True when the guard applies a logical NOT to `name` between the identifier and
// the case node.
bool GuardNegates(const AstView& ast, int case_id, const std::string& name) {
    bool negated = false;
    for (const auto& entry : ast.by_id) {
        const nlohmann::json& node = *entry.second;
        if (KindOf(node) != "AST_IDENTIFIER") continue;
        if (node.value("name", std::string{}) != name) continue;
        const auto ancestors = ast.Ancestors(entry.first);
        bool inside = false;
        bool not_seen = false;
        for (const int ancestor : ancestors) {
            const nlohmann::json* parent = ast.Node(ancestor);
            if (parent == nullptr) break;
            const std::string kind = KindOf(*parent);
            if (kind == "AST_CASE") {
                inside = ancestor == case_id;
                break;
            }
            if (kind == "AST_LOGIC_NOT") not_seen = true;
        }
        if (inside && not_seen) negated = true;
    }
    return negated;
}

// A conditional has a default when it carries an explicit AST_DEFAULT, or when it
// is an if/else lowering: a non-constant condition plus a constant else branch.
// A case whose items are all constants has no default.
bool CaseHasDefault(const AstView& ast, int case_id) {
    const auto members = ast.children.find(case_id);
    if (members == ast.children.end()) return false;
    bool constant_condition = false;
    bool nonconstant_condition = false;
    for (const int child : members->second) {
        const nlohmann::json* member = ast.Node(child);
        if (member == nullptr || KindOf(*member) != "AST_COND") continue;
        const auto branch = ast.children.find(child);
        if (branch == ast.children.end() || branch->second.empty()) continue;
        const nlohmann::json* first = ast.Node(branch->second.front());
        if (first == nullptr) continue;
        const std::string kind = KindOf(*first);
        if (kind == "AST_DEFAULT") return true;
        if (kind == "AST_CONSTANT") constant_condition = true;
        else nonconstant_condition = true;
    }
    return nonconstant_condition && constant_condition;
}

// Object names assigned by each branch of a case, in branch order.
std::vector<std::set<std::string>> CaseBranchTargets(const AstView& ast, int case_id) {
    std::vector<std::set<std::string>> branches;
    const auto members = ast.children.find(case_id);
    if (members == ast.children.end()) return branches;
    std::vector<int> pending;
    for (const int child : members->second) {
        const nlohmann::json* member = ast.Node(child);
        if (member != nullptr && KindOf(*member) == "AST_COND") pending.push_back(child);
    }
    for (const int cond : pending) {
        std::set<std::string> targets;
        std::vector<int> stack{cond};
        while (!stack.empty()) {
            const int current = stack.back();
            stack.pop_back();
            const nlohmann::json* node = ast.Node(current);
            if (node == nullptr) continue;
            const std::string kind = KindOf(*node);
            if (kind == "AST_ASSIGN_EQ" || kind == "AST_ASSIGN" || kind == "AST_ASSIGN_LE") {
                const auto members2 = ast.children.find(current);
                if (members2 != ast.children.end() && !members2->second.empty()) {
                    const nlohmann::json* target = ast.Node(members2->second.front());
                    if (target != nullptr) {
                        const std::string name = target->value("name", std::string{});
                        if (!name.empty()) targets.insert(name);
                    }
                }
            }
            const auto nested = ast.children.find(current);
            if (nested == ast.children.end()) continue;
            for (const int child : nested->second) stack.push_back(child);
        }
        branches.push_back(std::move(targets));
    }
    return branches;
}

std::string Trimmed(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) --end;
    return text.substr(begin, end - begin);
}

// The literal text of a node, used for range bounds and initial values.
std::string LiteralText(const AstView& ast, int id) {
    const nlohmann::json* node = ast.Node(id);
    if (node == nullptr) return {};
    const std::string text = Trimmed(node->value("text", std::string{}));
    if (!text.empty()) return text;
    return Trimmed(node->value("name", std::string{}));
}

bool ParseIntegerText(const std::string& text, std::int64_t* value) {
    if (text.empty() || text.size() > 12) return false;
    std::int64_t parsed = 0;
    std::size_t index = 0;
    bool negative = false;
    if (text[0] == '-') {
        negative = true;
        index = 1;
    }
    if (index >= text.size()) return false;
    for (; index < text.size(); ++index) {
        if (text[index] < '0' || text[index] > '9') return false;
        parsed = parsed * 10 + (text[index] - '0');
    }
    *value = negative ? -parsed : parsed;
    return true;
}

// Memory depth from the declaration's first range, e.g. `reg [7:0] mem [0:15]`.
[[maybe_unused]] bool MemoryDepth(const AstView& ast, int memory_id, std::int64_t* left,
                 std::int64_t* right) {
    const auto children = ast.children.find(memory_id);
    if (children == ast.children.end()) return false;
    for (const int child : children->second) {
        const nlohmann::json* range = ast.Node(child);
        if (range == nullptr || KindOf(*range) != "AST_RANGE") continue;
        const auto bounds = ast.children.find(child);
        if (bounds == ast.children.end() || bounds->second.size() < 2) return false;
        std::int64_t low = 0;
        std::int64_t high = 0;
        if (!ParseIntegerText(LiteralText(ast, bounds->second[0]), &low)) return false;
        if (!ParseIntegerText(LiteralText(ast, bounds->second[1]), &high)) return false;
        *left = low;
        *right = high;
        return true;
    }
    return false;
}

std::string Qualify(const std::string& scope, const std::string& name) {
    if (scope.empty()) return name;
    return scope + "/" + name;
}

}  // namespace

bool ScopedBehaviorResult::HasCode(const std::string& code) const {
    for (const auto& diagnostic : diagnostics) {
        if (diagnostic.code == code) return true;
    }
    return false;
}

std::string ScopeOfNode(const nlohmann::json& node) {
    const std::string module = node.value("module", std::string{});
    if (!module.empty()) return module;
    const std::string scope = node.value("scope", std::string{});
    if (!scope.empty()) return scope;
    return "global";
}

std::string ScopedObjectName(const std::string& scope, const std::string& name) {
    return Qualify(scope, name);
}

namespace {

using ParameterMap = std::map<std::string, std::int64_t>;

// Decodes a Verilog value as Yosys writes it in a derived module name:
// `s32'11111111111111111111111111111111` (signed, 32 bit), `4'0101`, or a plain
// decimal. The width and the `s` prefix decide the interpretation, so an all-ones
// signed 32 bit value is -1 and not 4294967295.
bool DecodeVerilogValue(const std::string& text, std::int64_t* value) {
    if (text.empty()) return false;
    const auto quote = text.find('\'');
    if (quote == std::string::npos) return ParseIntegerText(text, value);
    std::string head = text.substr(0, quote);
    bool is_signed = false;
    if (!head.empty() && (head.front() == 's' || head.front() == 'S')) {
        is_signed = true;
        head.erase(head.begin());
    }
    std::int64_t width = 0;
    if (!head.empty() && !ParseIntegerText(head, &width)) return false;
    if (width < 0 || width > 64) return false;
    const std::string digits = text.substr(quote + 1);
    if (digits.empty()) return false;
    bool binary = true;
    for (const char digit : digits) {
        if (digit != '0' && digit != '1') binary = false;
    }
    if (!binary) return ParseIntegerText(digits, value);
    if (digits.size() > 64) return false;
    std::uint64_t raw = 0;
    for (const char digit : digits) raw = (raw << 1) | (digit == '1' ? 1u : 0u);
    const std::int64_t effective_width =
        width == 0 ? static_cast<std::int64_t>(digits.size()) : width;
    if (!is_signed) {
        if (effective_width < 64 &&
            raw >= (std::uint64_t{1} << effective_width)) {
            return false;  // does not fit the declared width
        }
        *value = static_cast<std::int64_t>(raw);
        return true;
    }
    // Sign extend from the declared width.
    if (effective_width >= 64) {
        *value = static_cast<std::int64_t>(raw);
        return true;
    }
    const std::uint64_t sign_bit = std::uint64_t{1} << (effective_width - 1);
    const std::uint64_t mask = (std::uint64_t{1} << effective_width) - 1;
    const std::uint64_t trimmed = raw & mask;
    *value = (trimmed & sign_bit) != 0
                 ? static_cast<std::int64_t>(trimmed | ~mask)
                 : static_cast<std::int64_t>(trimmed);
    return true;
}

// Checked integer arithmetic: an overflow is an error, never a wrapped value.
bool CheckedAdd(std::int64_t a, std::int64_t b, std::int64_t* out) {
    if (b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) return false;
    if (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b) return false;
    *out = a + b;
    return true;
}
bool CheckedSub(std::int64_t a, std::int64_t b, std::int64_t* out) {
    if (b < 0 && a > std::numeric_limits<std::int64_t>::max() + b) return false;
    if (b > 0 && a < std::numeric_limits<std::int64_t>::min() + b) return false;
    *out = a - b;
    return true;
}
bool CheckedMul(std::int64_t a, std::int64_t b, std::int64_t* out) {
    if (a == 0 || b == 0) {
        *out = 0;
        return true;
    }
    if (a == -1 && b == std::numeric_limits<std::int64_t>::min()) return false;
    if (b == -1 && a == std::numeric_limits<std::int64_t>::min()) return false;
    const std::int64_t product = a * b;
    if (product / b != a) return false;
    *out = product;
    return true;
}

// A module reference published by Yosys for a parameterised instance, e.g.
// `$paramod\leaf\W=s32'00000000000000000000000000000100`.
[[maybe_unused]] bool ParseParamodName(const std::string& module_ref, std::string* source,
                      ParameterMap* parameters) {
    if (module_ref.rfind("$paramod", 0) != 0) return false;
    const std::string rest = module_ref.substr(std::string("$paramod").size());
    if (rest.empty() || rest.front() != '\\') return false;
    const std::size_t next = rest.find('\\', 1);
    const std::string name = next == std::string::npos ? rest.substr(1)
                                                       : rest.substr(1, next - 1);
    if (name.empty()) return false;
    *source = name;
    if (next == std::string::npos) return true;
    std::size_t position = next + 1;
    while (position < rest.size()) {
        const std::size_t equals = rest.find('=', position);
        if (equals == std::string::npos) return false;
        const std::string key = rest.substr(position, equals - position);
        const std::size_t separator = rest.find('\\', equals + 1);
        std::string value = separator == std::string::npos
                                ? rest.substr(equals + 1)
                                : rest.substr(equals + 1, separator - equals - 1);
        position = separator == std::string::npos ? rest.size() : separator + 1;
        std::int64_t number = 0;
        if (!DecodeVerilogValue(value, &number)) return false;
        if (!key.empty()) (*parameters)[key] = number;
    }
    return true;
}

[[maybe_unused]] std::string ParameterKey(const ParameterMap& parameters) {
    std::string key;
    for (const auto& entry : parameters) {
        if (!key.empty()) key.push_back(',');
        key += entry.first + "=" + std::to_string(entry.second);
    }
    return key;
}

// Evaluates a range bound from the AST with parameters substituted. Anything the
// evaluator does not understand is refused, so a wrong width is never published.
bool EvalAstInt(const AstView& ast, int id, const ParameterMap& parameters,
                std::int64_t* value, std::string* error, int depth = 0) {
    if (depth > 32) {
        if (error) *error = "range expression is too deep";
        return false;
    }
    const nlohmann::json* node = ast.Node(id);
    if (node == nullptr) {
        if (error) *error = "range expression node is missing";
        return false;
    }
    const std::string kind = KindOf(*node);
    if (kind == "AST_CONSTANT") {
        const std::string text = Trimmed(node->value("text", std::string{}));
        std::int64_t parsed = 0;
        if (ParseIntegerText(text, &parsed)) {
            *value = parsed;
            return true;
        }
        ParsedLiteral literal;
        std::string literal_error;
        if (!ParseVerilogLiteral(text, &literal, &literal_error)) {
            if (error) *error = "range constant '" + text + "' cannot be evaluated";
            return false;
        }
        std::uint64_t raw = 0;
        if (!literal.value.ToUint64(&raw)) {
            if (error) *error = "range constant '" + text + "' is not a plain number";
            return false;
        }
        *value = static_cast<std::int64_t>(raw);
        return true;
    }
    if (kind == "AST_IDENTIFIER") {
        const std::string name = node->value("name", std::string{});
        const auto found = parameters.find(name);
        if (found == parameters.end()) {
            if (error) *error = "range reads unknown parameter '" + name + "'";
            return false;
        }
        *value = found->second;
        return true;
    }
    if (kind == "AST_TO_SIGNED" || kind == "AST_TO_UNSIGNED") {
        // A cast changes how the same bits are read, so it can change the value of
        // a range bound. There is no width to re-interpret here, so this is
        // refused instead of passed through.
        const auto members = ast.children.find(id);
        if (members != ast.children.end() && !members->second.empty()) {
            const nlohmann::json* inner = ast.Node(members->second.front());
            if (inner != nullptr && KindOf(*inner) == "AST_CONSTANT") {
                std::int64_t constant = 0;
                if (EvalAstInt(ast, members->second.front(), parameters, &constant, error,
                               depth + 1)) {
                    *value = constant;  // a literal cast is already exact
                    return true;
                }
            }
        }
        if (error) *error = "range applies " + kind + ", which is not modelled";
        return false;
    }
    if (kind == "AST_NEG") {
        const auto members = ast.children.find(id);
        if (members == ast.children.end() || members->second.empty()) return false;
        std::int64_t inner = 0;
        if (!EvalAstInt(ast, members->second.front(), parameters, &inner, error, depth + 1)) {
            return false;
        }
        if (inner == std::numeric_limits<std::int64_t>::min()) {
            if (error) *error = "range negation overflows";
            return false;
        }
        *value = -inner;
        return true;
    }
    const auto members = ast.children.find(id);
    if (members == ast.children.end() || members->second.size() < 2) {
        if (error) *error = "unsupported range expression '" + kind + "'";
        return false;
    }
    std::int64_t left = 0;
    std::int64_t right = 0;
    if (!EvalAstInt(ast, members->second[0], parameters, &left, error, depth + 1)) return false;
    if (!EvalAstInt(ast, members->second[1], parameters, &right, error, depth + 1)) return false;
    if (kind == "AST_ADD") {
        if (!CheckedAdd(left, right, value)) {
            if (error) *error = "range addition overflows";
            return false;
        }
    } else if (kind == "AST_SUB") {
        if (!CheckedSub(left, right, value)) {
            if (error) *error = "range subtraction overflows";
            return false;
        }
    } else if (kind == "AST_MUL") {
        if (!CheckedMul(left, right, value)) {
            if (error) *error = "range multiplication overflows";
            return false;
        }
    } else if (kind == "AST_DIV") {
        if (right == 0) {
            if (error) *error = "range divides by zero";
            return false;
        }
        if (left == std::numeric_limits<std::int64_t>::min() && right == -1) {
            if (error) *error = "range division overflows";
            return false;
        }
        *value = left / right;
    } else if (kind == "AST_MOD") {
        if (right == 0) {
            if (error) *error = "range takes a modulo by zero";
            return false;
        }
        if (left == std::numeric_limits<std::int64_t>::min() && right == -1) {
            *value = 0;  // the remainder of INT64_MIN % -1 is zero by definition
        } else {
            *value = left % right;
        }
    } else {
        if (error) *error = "unsupported range operator '" + kind + "'";
        return false;
    }
    return true;
}

[[maybe_unused]] bool RangeReferencesIdentifier(const AstView& ast, int range_id, int depth = 0) {
    if (depth > 32) return true;
    const nlohmann::json* node = ast.Node(range_id);
    if (node == nullptr) return true;
    if (KindOf(*node) == "AST_IDENTIFIER") return true;
    const auto members = ast.children.find(range_id);
    if (members == ast.children.end()) return false;
    for (const int child : members->second) {
        if (RangeReferencesIdentifier(ast, child, depth + 1)) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// U2.2 -- constant expressions
// ---------------------------------------------------------------------------
//
// Names a declaration reads, used for the dependency graph of a parameter set.
std::set<std::string> ExpressionNames(const std::string& expression) {
    std::set<std::string> names;
    std::size_t position = 0;
    while (position < expression.size()) {
        const char character = expression[position];
        const bool starts_name =
            std::isalpha(static_cast<unsigned char>(character)) != 0 || character == '_';
        if (!starts_name) {
            ++position;
            continue;
        }
        const std::size_t begin = position;
        while (position < expression.size()) {
            const char inner = expression[position];
            if (std::isalnum(static_cast<unsigned char>(inner)) != 0 || inner == '_') {
                ++position;
                continue;
            }
            break;
        }
        names.insert(expression.substr(begin, position - begin));
    }
    return names;
}

// Shared by every function-body evaluation of one call tree, so a nested call
// cannot multiply the step budget.
struct EvalBudget {
    int steps = 0;
};

// A recursive-descent evaluator over the binding text. It carries no type system:
// a parameter value is one signed 64 bit integer, and anything the grammar does
// not cover is a refusal rather than an approximation.
class ConstantExpressionEvaluator {
  public:
    ConstantExpressionEvaluator(const ParamValues& values, const ParamFunctionMap& functions,
                                const ParamEvalLimits& limits, EvalBudget* budget,
                                int call_depth = 0)
        : values_(values), functions_(functions), limits_(limits), budget_(budget),
          call_depth_(call_depth) {}

    ParamEvalResult Evaluate(const std::string& expression);

  private:
    using Levels = std::vector<std::vector<std::string>>;

    // One precedence table, lowest binding power first: the grammar is data, so
    // there are no eleven near-identical parsing functions to drift apart.
    static const Levels& Precedence();
    // Longest match first, so `<<<` is never read as `<` and `&&` never as `&`.
    std::string Peek() const;
    bool Spend(int depth);
    bool Fail(const std::string& code, const std::string& message);
    ParamEvalResult Refuse(const std::string& code, const std::string& message) const;

    bool ParseConditional(std::int64_t* value, int depth);
    bool ParseBinary(std::size_t level, std::int64_t* value, int depth);
    bool ParseUnary(std::int64_t* value, int depth);
    bool ParsePrimary(std::int64_t* value, int depth);
    bool ParseNumber(std::int64_t* value);
    bool ParseIdentifier(std::int64_t* value, int depth);
    bool ParseCall(const std::string& name, std::int64_t* value, int depth);
    bool ParseSystemFunction(std::int64_t* value, int depth);
    bool Apply(const std::string& op, std::int64_t left, std::int64_t right, std::int64_t* value);

    std::string text_;
    std::size_t position_ = 0;
    const ParamValues& values_;
    const ParamFunctionMap& functions_;
    ParamEvalLimits limits_;
    EvalBudget* budget_ = nullptr;
    int call_depth_ = 0;
    std::string fail_code_;
    std::string fail_message_;
};

const ConstantExpressionEvaluator::Levels& ConstantExpressionEvaluator::Precedence() {
    static const Levels levels = {
        {"||"},
        {"&&"},
        {"|"},
        {"^", "^~", "~^"},
        {"&"},
        {"==", "!=", "===", "!=="},
        {"<", "<=", ">", ">="},
        {"<<", ">>", "<<<", ">>>"},
        {"+", "-"},
        {"*", "/", "%", "**"},
    };
    return levels;
}

std::string ConstantExpressionEvaluator::Peek() const {
    static const std::vector<std::string> operators = {
        "<<<", ">>>", "===", "!==", "&&", "||", "<<", ">>", "==", "!=", "<=", ">=",
        "^~",  "~^",  "**",  "<",   ">",  "+",  "-",  "*",  "/",  "%",  "&",  "|",
        "^",   "~",   "!",   "?",   ":",  "(",  ")",  ","};
    if (position_ > text_.size()) return {};
    for (const auto& op : operators) {
        if (position_ + op.size() <= text_.size() &&
            text_.compare(position_, op.size(), op) == 0) {
            return op;
        }
    }
    return {};
}

bool ConstantExpressionEvaluator::Spend(int depth) {
    if (depth > limits_.max_depth) {
        return Fail("parameter-expression-budget",
                    "the expression nests deeper than " + std::to_string(limits_.max_depth) +
                        " levels");
    }
    if (++budget_->steps > limits_.max_steps) {
        return Fail("parameter-expression-budget",
                    "the expression needs more than " + std::to_string(limits_.max_steps) +
                        " evaluated steps");
    }
    return true;
}

bool ConstantExpressionEvaluator::Fail(const std::string& code, const std::string& message) {
    if (fail_code_.empty()) {
        fail_code_ = code;
        fail_message_ = message;
    }
    return false;
}

ParamEvalResult ConstantExpressionEvaluator::Refuse(const std::string& code,
                                                    const std::string& message) const {
    ParamEvalResult result;
    result.ok = false;
    result.code = code.empty() ? "parameter-expression-unproven" : code;
    result.message = message.empty() ? "the expression cannot be evaluated" : message;
    return result;
}

ParamEvalResult ConstantExpressionEvaluator::Evaluate(const std::string& expression) {
    text_.clear();
    for (const char character : expression) {
        if (std::isspace(static_cast<unsigned char>(character)) == 0) text_.push_back(character);
    }
    position_ = 0;
    fail_code_.clear();
    fail_message_.clear();
    if (text_.empty()) return Refuse("parameter-expression-unproven", "the expression is empty");
    if (static_cast<int>(text_.size()) > limits_.max_characters) {
        return Refuse("parameter-expression-budget",
                      "the expression is " + std::to_string(text_.size()) +
                          " characters, over the " + std::to_string(limits_.max_characters) +
                          " the evaluator accepts");
    }
    std::int64_t value = 0;
    if (!ParseConditional(&value, 0)) return Refuse(fail_code_, fail_message_);
    if (position_ != text_.size()) {
        return Refuse("parameter-expression-unproven",
                      "the expression has unparsed text '" + text_.substr(position_) + "'");
    }
    ParamEvalResult result;
    result.ok = true;
    result.value = value;
    return result;
}

bool ConstantExpressionEvaluator::ParseConditional(std::int64_t* value, int depth) {
    if (!Spend(depth)) return false;
    std::int64_t condition = 0;
    if (!ParseBinary(0, &condition, depth)) return false;
    if (Peek() != "?") {
        *value = condition;
        return true;
    }
    position_ += 1;
    // Verilog requires both arms of a constant conditional to be constant, so
    // both are evaluated and a refusal in the arm that is not taken is still a
    // refusal: the expression is not a constant, and pretending otherwise would
    // be the guess this module exists to avoid.
    std::int64_t taken = 0;
    if (!ParseConditional(&taken, depth + 1)) return false;
    if (Peek() != ":") {
        return Fail("parameter-expression-unproven", "the conditional has no ':' arm");
    }
    position_ += 1;
    std::int64_t other = 0;
    if (!ParseConditional(&other, depth + 1)) return false;
    *value = condition != 0 ? taken : other;
    return true;
}

bool ConstantExpressionEvaluator::ParseBinary(std::size_t level, std::int64_t* value, int depth) {
    if (level >= Precedence().size()) return ParseUnary(value, depth);
    if (!ParseBinary(level + 1, value, depth)) return false;
    const auto& operators = Precedence()[level];
    while (true) {
        const std::string op = Peek();
        if (op.empty()) return true;
        if (std::find(operators.begin(), operators.end(), op) == operators.end()) return true;
        position_ += op.size();
        if (!Spend(depth)) return false;
        std::int64_t right = 0;
        if (!ParseBinary(level + 1, &right, depth)) return false;
        if (!Apply(op, *value, right, value)) return false;
    }
}

bool ConstantExpressionEvaluator::ParseUnary(std::int64_t* value, int depth) {
    static const std::vector<std::string> unary = {"+", "-", "~", "!"};
    const std::string op = Peek();
    if (!op.empty() && std::find(unary.begin(), unary.end(), op) != unary.end()) {
        if (!Spend(depth + 1)) return false;
        position_ += op.size();
        std::int64_t operand = 0;
        if (!ParseUnary(&operand, depth + 1)) return false;
        if (op == "+") {
            *value = operand;
            return true;
        }
        if (op == "-") {
            if (operand == std::numeric_limits<std::int64_t>::min()) {
                return Fail("parameter-expression-overflow",
                            "the negation overflows a signed 64 bit value");
            }
            *value = -operand;
            return true;
        }
        if (op == "~") {
            *value = static_cast<std::int64_t>(~static_cast<std::uint64_t>(operand));
            return true;
        }
        *value = operand == 0 ? 1 : 0;  // logical not
        return true;
    }
    return ParsePrimary(value, depth);
}

bool ConstantExpressionEvaluator::ParsePrimary(std::int64_t* value, int depth) {
    if (position_ >= text_.size()) {
        return Fail("parameter-expression-unproven",
                    "the expression ends where a value is expected");
    }
    const char character = text_[position_];
    if (character == '(') {
        position_ += 1;
        if (!Spend(depth + 1)) return false;
        if (!ParseConditional(value, depth + 1)) return false;
        if (Peek() != ")") {
            return Fail("parameter-expression-unproven", "a parenthesis is not closed");
        }
        position_ += 1;
        return true;
    }
    if (character == '$') return ParseSystemFunction(value, depth);
    if (std::isdigit(static_cast<unsigned char>(character)) != 0 || character == '\'') {
        return ParseNumber(value);
    }
    if (std::isalpha(static_cast<unsigned char>(character)) != 0 || character == '_' ||
        character == '\\') {
        return ParseIdentifier(value, depth);
    }
    if (character == '"') {
        return Fail("parameter-expression-unproven", "a string has no integer value");
    }
    return Fail("parameter-expression-unproven",
                std::string("'") + character + "' cannot start a constant expression");
}

bool ConstantExpressionEvaluator::ParseNumber(std::int64_t* value) {
    const std::size_t begin = position_;
    while (position_ < text_.size()) {
        const char character = text_[position_];
        if (std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_' ||
            character == '\'') {
            ++position_;
            continue;
        }
        break;
    }
    const std::string token = text_.substr(begin, position_ - begin);
    ParsedLiteral literal;
    std::string error;
    if (!ParseVerilogLiteral(token, &literal, &error)) {
        return Fail("parameter-expression-unproven",
                    "the literal '" + token + "' is not an integer: " + error);
    }
    if (!literal.value.IsFullyKnown()) {
        return Fail("parameter-expression-unproven",
                    "the literal '" + token + "' carries x/z bits, so it has no integer value");
    }
    std::uint64_t raw = 0;
    if (!literal.value.ToUint64(&raw)) {
        return Fail("parameter-expression-unproven",
                    "the literal '" + token + "' is not a plain number");
    }
    const std::uint32_t width = literal.value.Width();
    if (literal.is_signed) {
        // A signed literal keeps its sign: `4'shF` is -1, not 15.
        if (width > 0 && width < 64) {
            const std::uint64_t sign_bit = std::uint64_t{1} << (width - 1);
            const std::uint64_t mask = (std::uint64_t{1} << width) - 1;
            *value = (raw & sign_bit) != 0 ? static_cast<std::int64_t>(raw | ~mask)
                                           : static_cast<std::int64_t>(raw & mask);
            return true;
        }
        *value = static_cast<std::int64_t>(raw);
        return true;
    }
    if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return Fail("parameter-expression-overflow",
                    "the literal '" + token + "' does not fit a signed 64 bit value");
    }
    *value = static_cast<std::int64_t>(raw);
    return true;
}

bool ConstantExpressionEvaluator::ParseIdentifier(std::int64_t* value, int depth) {
    const std::size_t begin = position_;
    while (position_ < text_.size()) {
        const char character = text_[position_];
        if (std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_' ||
            character == '\\') {
            ++position_;
            continue;
        }
        break;
    }
    const std::string name = text_.substr(begin, position_ - begin);
    if (name.empty()) {
        return Fail("parameter-expression-unproven",
                    std::string("'") + text_[begin] + "' cannot start a constant expression");
    }
    if (Peek() == "(") return ParseCall(name, value, depth);
    const auto found = values_.find(name);
    if (found == values_.end()) {
        // A signal, a memory or a parameter nobody published: there is no value to
        // read, so this is a refusal and not a default.
        return Fail("parameter-expression-unproven",
                    "the expression reads unknown parameter '" + name + "'");
    }
    *value = found->second;
    return true;
}

bool ConstantExpressionEvaluator::ParseCall(const std::string& name, std::int64_t* value,
                                            int depth) {
    position_ += 1;  // '('
    std::vector<std::int64_t> arguments;
    if (Peek() == ")") {
        position_ += 1;
    } else {
        while (true) {
            std::int64_t argument = 0;
            if (!ParseConditional(&argument, depth + 1)) return false;
            arguments.push_back(argument);
            const std::string separator = Peek();
            if (separator == ",") {
                position_ += 1;
                continue;
            }
            if (separator == ")") {
                position_ += 1;
                break;
            }
            return Fail("parameter-expression-unproven",
                        "the argument list of '" + name + "' is not closed");
        }
    }
    const auto found = functions_.find(name);
    if (found == functions_.end()) {
        return Fail("parameter-function-unproven",
                    "the function '" + name +
                        "' is not a constant function this evaluator can prove");
    }
    const ParamFunction& function = found->second;
    if (arguments.size() != function.parameters.size()) {
        return Fail("parameter-function-unproven",
                    "the function '" + name + "' takes " +
                        std::to_string(function.parameters.size()) + " arguments but " +
                        std::to_string(arguments.size()) + " were given");
    }
    if (call_depth_ + 1 > limits_.max_calls) {
        return Fail("parameter-expression-budget",
                    "the expression nests more than " + std::to_string(limits_.max_calls) +
                        " constant function calls");
    }
    ParamValues inner = values_;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        inner[function.parameters[index]] = arguments[index];
    }
    ConstantExpressionEvaluator nested(inner, functions_, limits_, budget_, call_depth_ + 1);
    const ParamEvalResult result = nested.Evaluate(function.body);
    if (!result.ok) return Fail(result.code, "in function '" + name + "': " + result.message);
    *value = result.value;
    return true;
}

bool ConstantExpressionEvaluator::ParseSystemFunction(std::int64_t* value, int depth) {
    const std::size_t begin = position_;
    position_ += 1;  // '$'
    while (position_ < text_.size()) {
        const char character = text_[position_];
        if (std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_') {
            ++position_;
            continue;
        }
        break;
    }
    const std::string name = text_.substr(begin + 1, position_ - begin - 1);
    if (name != "clog2") {
        return Fail("parameter-expression-unproven",
                    "$" + name +
                        " is not a system function the constant evaluator models (only $clog2)");
    }
    if (Peek() != "(") {
        return Fail("parameter-expression-unproven", "$clog2 needs a parenthesised argument");
    }
    position_ += 1;
    std::int64_t argument = 0;
    if (!ParseConditional(&argument, depth + 1)) return false;
    if (Peek() != ")") {
        return Fail("parameter-expression-unproven", "the $clog2 argument list is not closed");
    }
    position_ += 1;
    if (argument < 0) {
        return Fail("parameter-expression-domain",
                    "$clog2(" + std::to_string(argument) +
                        ") is not defined for a negative value");
    }
    // The number of bits needed to index `argument` entries: zero for 0 and 1, and
    // the ceiling of the binary logarithm otherwise.
    std::int64_t result = 0;
    for (std::int64_t probe = argument; probe > 1; probe >>= 1) ++result;
    if (argument > 1 && (argument & (argument - 1)) != 0) ++result;
    *value = result;
    return true;
}

bool ConstantExpressionEvaluator::Apply(const std::string& op, std::int64_t left,
                                        std::int64_t right, std::int64_t* value) {
    if (op == "+") {
        if (!CheckedAdd(left, right, value)) {
            return Fail("parameter-expression-overflow",
                        "the addition overflows a signed 64 bit value");
        }
        return true;
    }
    if (op == "-") {
        if (!CheckedSub(left, right, value)) {
            return Fail("parameter-expression-overflow",
                        "the subtraction overflows a signed 64 bit value");
        }
        return true;
    }
    if (op == "*") {
        if (!CheckedMul(left, right, value)) {
            return Fail("parameter-expression-overflow",
                        "the multiplication overflows a signed 64 bit value");
        }
        return true;
    }
    if (op == "/" || op == "%") {
        if (right == 0) {
            return Fail("parameter-expression-divides-by-zero",
                        "the expression divides by zero");
        }
        if (left == std::numeric_limits<std::int64_t>::min() && right == -1) {
            if (op == "/") {
                return Fail("parameter-expression-overflow",
                            "the division overflows a signed 64 bit value");
            }
            *value = 0;  // the remainder of INT64_MIN % -1 is zero by definition
            return true;
        }
        *value = op == "/" ? left / right : left % right;  // truncates toward zero
        return true;
    }
    if (op == "**") {
        return Fail("parameter-expression-unproven",
                    "the power operator is not modelled by the constant evaluator");
    }
    if (op == "<<" || op == "<<<") {
        if (right < 0 || right > 63) {
            return Fail("parameter-expression-domain",
                        "the shift amount " + std::to_string(right) + " is outside [0,63]");
        }
        *value = static_cast<std::int64_t>(static_cast<std::uint64_t>(left) << right);
        return true;
    }
    if (op == ">>" || op == ">>>") {
        if (right < 0 || right > 63) {
            return Fail("parameter-expression-domain",
                        "the shift amount " + std::to_string(right) + " is outside [0,63]");
        }
        // The evaluator carries no unsigned flag, and a parameter value is a
        // signed 64 bit integer, so a right shift keeps the sign.
        *value = left >> right;
        return true;
    }
    if (op == "==" || op == "===") {
        *value = left == right ? 1 : 0;
        return true;
    }
    if (op == "!=" || op == "!==") {
        *value = left != right ? 1 : 0;
        return true;
    }
    if (op == "<") {
        *value = left < right ? 1 : 0;
        return true;
    }
    if (op == "<=") {
        *value = left <= right ? 1 : 0;
        return true;
    }
    if (op == ">") {
        *value = left > right ? 1 : 0;
        return true;
    }
    if (op == ">=") {
        *value = left >= right ? 1 : 0;
        return true;
    }
    if (op == "&") {
        *value = static_cast<std::int64_t>(static_cast<std::uint64_t>(left) &
                                           static_cast<std::uint64_t>(right));
        return true;
    }
    if (op == "|") {
        *value = static_cast<std::int64_t>(static_cast<std::uint64_t>(left) |
                                           static_cast<std::uint64_t>(right));
        return true;
    }
    if (op == "^") {
        *value = static_cast<std::int64_t>(static_cast<std::uint64_t>(left) ^
                                           static_cast<std::uint64_t>(right));
        return true;
    }
    if (op == "^~" || op == "~^") {
        *value = static_cast<std::int64_t>(~(static_cast<std::uint64_t>(left) ^
                                            static_cast<std::uint64_t>(right)));
        return true;
    }
    if (op == "&&") {
        *value = (left != 0 && right != 0) ? 1 : 0;
        return true;
    }
    if (op == "||") {
        *value = (left != 0 || right != 0) ? 1 : 0;
        return true;
    }
    return Fail("parameter-expression-unproven",
                "the operator '" + op + "' is not modelled by the constant evaluator");
}

// ---------------------------------------------------------------------------
// The AST bridge: the frozen projection publishes the source text of every
// expression it could span, and the text is the whole expression except for a
// call, whose text is only the function name. Both forms are handled here, so a
// binding is evaluated the same way whether it came from a declaration, a cell
// override or a range bound.
// ---------------------------------------------------------------------------

// Declared before the public evaluator and defined with the other AST helpers
// below, because a parameter declaration, a cell override and a range bound are
// all "evaluate this AST expression in this value environment".
bool EvalAstConstant(const AstView& ast, int id, const ParamValues& values,
                     const ParamFunctionMap& functions, const ParamEvalLimits& limits, int depth,
                     std::int64_t* value, std::string* code, std::string* message);

// The complete source text of one expression node. The projection publishes the
// whole expression as text *except* for a call, whose text is only the function
// name (`$clog2`, `inc_by`), so a call is rebuilt from its arguments. A node whose
// text nobody published stays unspellable rather than half-spelled.
std::string ExpressionText(const AstView& ast, int id, int depth = 0) {
    if (depth > 32) return {};
    const nlohmann::json* node = ast.Node(id);
    if (node == nullptr) return {};
    const std::string kind = KindOf(*node);
    const std::string text = Trimmed(node->value("text", std::string{}));
    if (kind != "AST_FCALL") return text;
    const std::string name = node->value("name", std::string{});
    if (name.empty()) return {};
    std::string call = name + "(";
    const auto members = ast.children.find(id);
    bool first = true;
    if (members != ast.children.end()) {
        for (const int child : members->second) {
            const std::string argument = ExpressionText(ast, child, depth + 1);
            if (argument.empty()) return {};  // an argument nobody can spell
            if (!first) call += ",";
            first = false;
            call += argument;
        }
    }
    call += ")";
    return call;
}

// The constant surface of one module: its `parameter`/`localparam` declarations
// and its constant functions, each as the text the frozen AST publishes.
struct ModuleConstants {
    std::vector<ParamDeclaration> parameters;
    std::vector<ParamDeclaration> localparams;
    ParamFunctionMap functions;
    // Declared names whose value expression the projection could not span: they
    // have no text, so nothing can be evaluated for them.
    std::vector<std::string> without_expression;
};

// True when a function port is a plain 32 bit integer, i.e. the only shape whose
// value the 64 bit evaluator carries without reinterpreting a width. A narrower or
// unsigned port would need Verilog's truncation and sign rules to agree, so such a
// function is refused instead of evaluated differently from a simulator.
bool IsPlainIntegerPort(const nlohmann::json& node) {
    const int width = node.value("width", 0);
    if (width != 32) return false;
    return node.value("signed", false);
}

// A function is a constant function only when its whole body is one constant
// expression: one assignment to its own name, whose right-hand side is an
// expression. A body with a branch, a loop, an extra statement, a local variable
// or a narrowed port is *not* registered, and a call to it is refused by name.
void CollectFunctions(const AstView& ast, int function_id, const nlohmann::json& node,
                      ParamFunctionMap* functions) {
    const std::string name = node.value("name", std::string{});
    if (name.empty()) return;
    const auto members = ast.children.find(function_id);
    if (members == ast.children.end()) return;
    ParamFunction function;
    const nlohmann::json* returning = nullptr;
    int returning_id = -1;
    bool pure = true;
    for (const int child : members->second) {
        const nlohmann::json* member = ast.Node(child);
        if (member == nullptr) {
            pure = false;
            continue;
        }
        const std::string kind = KindOf(*member);
        if (kind == "AST_WIRE") {
            const std::string argument = member->value("name", std::string{});
            // The function's own result variable is a port of the function node;
            // every other port is an argument, and a local variable is not a
            // constant.
            if (argument == name) {
                if (!IsPlainIntegerPort(*member)) pure = false;
                continue;
            }
            if (member->value("direction", std::string{}) != "input") {
                pure = false;
                continue;
            }
            if (!IsPlainIntegerPort(*member)) {
                pure = false;
                continue;
            }
            if (!argument.empty()) function.parameters.push_back(argument);
            continue;
        }
        if (kind != "AST_ASSIGN_EQ" && kind != "AST_ASSIGN") {
            pure = false;
            continue;
        }
        if (returning != nullptr) {
            pure = false;  // more than one assignment: the body has structure
            continue;
        }
        const auto parts = ast.children.find(child);
        if (parts == ast.children.end() || parts->second.size() < 2) {
            pure = false;
            continue;
        }
        const nlohmann::json* target = ast.Node(parts->second.front());
        if (target == nullptr || target->value("name", std::string{}) != name) {
            pure = false;
            continue;
        }
        returning = ast.Node(parts->second[1]);
        returning_id = parts->second[1];
    }
    if (!pure || returning == nullptr) return;
    const std::string body = ExpressionText(ast, returning_id);
    if (body.empty()) return;
    function.body = body;
    (*functions)[name] = std::move(function);
}

void CollectModuleConstants(const AstView& ast, ModuleConstants* constants) {
    for (const auto& entry : ast.by_id) {
        const nlohmann::json& node = *entry.second;
        const std::string kind = KindOf(node);
        if (kind == "AST_FUNCTION") {
            CollectFunctions(ast, entry.first, node, &constants->functions);
            continue;
        }
        if (kind != "AST_PARAMETER" && kind != "AST_LOCALPARAM") continue;
        const std::string name = node.value("name", std::string{});
        if (name.empty()) continue;
        const auto members = ast.children.find(entry.first);
        std::string expression;
        if (members != ast.children.end() && !members->second.empty()) {
            expression = ExpressionText(ast, members->second.front());
        }
        if (expression.empty()) {
            constants->without_expression.push_back(name);
            continue;
        }
        ParamDeclaration declaration{name, expression};
        if (kind == "AST_LOCALPARAM") {
            constants->localparams.push_back(std::move(declaration));
        } else {
            constants->parameters.push_back(std::move(declaration));
        }
    }
}

// Cell parameter overrides as authored, keyed by cell name. The value text is the
// source expression, which is what `$clog2(1024)`, `2*4` and `inc_by(4)` are.
std::map<std::string, std::vector<ParamDeclaration>> CollectCellBindings(const AstView& ast) {
    std::map<std::string, std::vector<ParamDeclaration>> bindings;
    for (const auto& entry : ast.by_id) {
        const nlohmann::json& node = *entry.second;
        if (KindOf(node) != "AST_CELL") continue;
        const std::string cell = node.value("name", std::string{});
        if (cell.empty()) continue;
        const auto members = ast.children.find(entry.first);
        if (members == ast.children.end()) continue;
        for (const int child : members->second) {
            const nlohmann::json* paraset = ast.Node(child);
            if (paraset == nullptr || KindOf(*paraset) != "AST_PARASET") continue;
            const std::string name = paraset->value("name", std::string{});
            if (name.empty()) continue;
            const auto values = ast.children.find(child);
            std::string expression;
            if (values != ast.children.end() && !values->second.empty()) {
                expression = ExpressionText(ast, values->second.front());
            }
            bindings[cell].push_back(ParamDeclaration{name, expression});
        }
    }
    return bindings;
}

// The values one specialisation knows about itself. A localparam is a
// module-local constant and always a candidate; a parameter default is only a
// candidate under the module's own name, because for a derived module the
// default is the wrong binding. Anything declared but not evaluable is absent and
// its reason is recorded -- nothing falls back to a default.
ParamValues ResolveScopeConstants(const ModuleConstants& declared, const ParamValues& published,
                                  bool include_parameter_defaults, const ParamEvalLimits& limits,
                                  std::vector<ParamEvalDiagnostic>* diagnostics) {
    std::vector<ParamDeclaration> ordered;
    if (include_parameter_defaults) {
        ordered.insert(ordered.end(), declared.parameters.begin(), declared.parameters.end());
    }
    ordered.insert(ordered.end(), declared.localparams.begin(), declared.localparams.end());
    ParamValues values;
    ResolveParamDeclarations(ordered, published, declared.functions, limits, &values, diagnostics);
    for (const auto& name : declared.without_expression) {
        if (values.count(name) != 0) continue;
        if (diagnostics == nullptr) continue;
        diagnostics->push_back(
            {name, "parameter-expression-unproven",
             "the projection publishes no value expression for this declaration"});
    }
    return values;
}

}  // namespace

ParamEvalResult EvaluateParamExpression(const std::string& expression, const ParamValues& values,
                                        const ParamFunctionMap& functions,
                                        const ParamEvalLimits& limits) {
    EvalBudget budget;
    ConstantExpressionEvaluator evaluator(values, functions, limits, &budget);
    return evaluator.Evaluate(expression);
}

bool ResolveParamDeclarations(const std::vector<ParamDeclaration>& declarations,
                              const ParamValues& seed, const ParamFunctionMap& functions,
                              const ParamEvalLimits& limits, ParamValues* values,
                              std::vector<ParamEvalDiagnostic>* diagnostics) {
    if (values == nullptr) return false;
    *values = seed;
    if (diagnostics != nullptr) diagnostics->clear();
    std::vector<ParamDeclaration> pending;
    for (const auto& declaration : declarations) {
        if (declaration.name.empty()) continue;
        // An explicit binding is the specialisation's own value; a declaration is
        // only a default and never overwrites it.
        if (seed.count(declaration.name) != 0) continue;
        pending.push_back(declaration);
    }
    std::vector<ParamEvalDiagnostic> failures;
    // One pass may resolve a declaration that reads one declared later, so passes
    // repeat until nothing moves.
    const int max_rounds = static_cast<int>(pending.size()) + 1;
    for (int round = 0; round < max_rounds && !pending.empty(); ++round) {
        bool progress = false;
        std::vector<ParamDeclaration> next;
        std::vector<ParamEvalDiagnostic> next_failures;
        for (const auto& declaration : pending) {
            const ParamEvalResult result =
                EvaluateParamExpression(declaration.expression, *values, functions, limits);
            if (result.ok) {
                (*values)[declaration.name] = result.value;
                progress = true;
                continue;
            }
            next.push_back(declaration);
            next_failures.push_back({declaration.name, result.code, result.message});
        }
        pending.swap(next);
        failures.swap(next_failures);
        if (!progress) break;  // no pass moved: a cycle or an unprovable expression
    }
    if (diagnostics != nullptr) {
        // A dependency cycle is a different fact from an unprovable expression, so
        // it is reported as one: it is the declaration graph, not the expression,
        // that has no solution.
        std::map<std::string, std::set<std::string>> graph;
        for (const auto& declaration : pending) {
            std::set<std::string> dependencies;
            for (const auto& name : ExpressionNames(declaration.expression)) {
                for (const auto& other : pending) {
                    if (other.name == name) dependencies.insert(name);
                }
            }
            graph[declaration.name] = std::move(dependencies);
        }
        for (const auto& failure : failures) {
            bool cycle = false;
            std::set<std::string> visited{failure.name};
            std::vector<std::string> frontier{failure.name};
            while (!frontier.empty() && !cycle) {
                const std::string current = frontier.back();
                frontier.pop_back();
                const auto found = graph.find(current);
                if (found == graph.end()) continue;
                for (const auto& dependency : found->second) {
                    if (dependency == failure.name) {
                        cycle = true;
                        break;
                    }
                    if (visited.insert(dependency).second) frontier.push_back(dependency);
                }
            }
            if (cycle) {
                diagnostics->push_back({failure.name, "parameter-cycle",
                                        "parameter '" + failure.name +
                                            "' is part of a declaration cycle, so no member of it "
                                            "has a value"});
            } else {
                diagnostics->push_back(failure);
            }
        }
    }
    return pending.empty();
}

namespace {

// The AST bridge itself. A call is the one node whose published text is only its
// own name (`$clog2`, `inc_by`), so its arguments are evaluated from the children
// and the call is then evaluated as text; every other node publishes the whole
// expression as text and is evaluated once.
bool EvalAstConstant(const AstView& ast, int id, const ParamValues& values,
                     const ParamFunctionMap& functions, const ParamEvalLimits& limits, int depth,
                     std::int64_t* value, std::string* code, std::string* message) {
    const auto refuse = [&](const std::string& failure_code, const std::string& failure_message) {
        if (code != nullptr) *code = failure_code;
        if (message != nullptr) *message = failure_message;
        return false;
    };
    if (depth > limits.max_depth) {
        return refuse("parameter-expression-budget",
                      "the expression nests deeper than the AST evaluator follows");
    }
    const nlohmann::json* node = ast.Node(id);
    if (node == nullptr) {
        return refuse("parameter-expression-unproven", "the expression node is missing");
    }
    const std::string kind = KindOf(*node);
    if (kind == "AST_FCALL") {
        const std::string name = node->value("name", std::string{});
        std::string call = name + "(";
        const auto members = ast.children.find(id);
        if (members != ast.children.end()) {
            bool first = true;
            for (const int child : members->second) {
                std::int64_t argument = 0;
                std::string argument_code;
                std::string argument_message;
                if (!EvalAstConstant(ast, child, values, functions, limits, depth + 1, &argument,
                                     &argument_code, &argument_message)) {
                    return refuse(argument_code, argument_message);
                }
                if (!first) call += ",";
                first = false;
                call += std::to_string(argument);
            }
        }
        call += ")";
        const ParamEvalResult result = EvaluateParamExpression(call, values, functions, limits);
        if (!result.ok) return refuse(result.code, result.message);
        *value = result.value;
        return true;
    }
    if (kind == "AST_TO_SIGNED" || kind == "AST_TO_UNSIGNED" || kind == "AST_POS") {
        // A cast reinterprets bits; a parameter value here is already one signed 64
        // bit integer, so the operand is what decides the value.
        const auto members = ast.children.find(id);
        if (members == ast.children.end() || members->second.empty()) {
            return refuse("parameter-expression-unproven", "the cast has no operand");
        }
        return EvalAstConstant(ast, members->second.front(), values, functions, limits, depth + 1,
                               value, code, message);
    }
    const std::string text = Trimmed(node->value("text", std::string{}));
    if (text.empty()) {
        return refuse("parameter-expression-unproven",
                      "the projection publishes no text for this " + kind +
                          ", so it cannot be evaluated");
    }
    const ParamEvalResult result = EvaluateParamExpression(text, values, functions, limits);
    if (!result.ok) return refuse(result.code, result.message);
    *value = result.value;
    return true;
}

// A range bound is an expression, not a literal: `[BASE+7:BASE]`,
// `[$clog2(DEPTH)-1:0]` and `[W-1:0]` all resolve through the same evaluator, and
// a bound that cannot be evaluated is refused instead of becoming a width.
bool EvalRangeBound(const AstView& ast, int id, const ParamValues& values,
                    const ParamFunctionMap& functions, std::int64_t* value, std::string* error) {
    std::string code;
    std::string message;
    if (EvalAstConstant(ast, id, values, functions, ParamEvalLimits{}, 0, value, &code, &message)) {
        return true;
    }
    // A projection that spans no text cannot be evaluated from the text, and the
    // structural walk is the fallback that keeps such a node evaluated rather than
    // silently dropped.
    if (message.find("publishes no text") == std::string::npos) {
        if (error != nullptr) *error = message;
        return false;
    }
    if (EvalAstInt(ast, id, values, value, error)) return true;
    return false;
}

// A specialisation of one source module, as the netlist sees it.
// A port's realised width *and* its numbering, as the netlist resolved it. The
// numbering matters: `[15:8]` and `[0:7]` both have width 8, and inventing
// `[7:0]` for them would be false precision.
struct PortRange {
    std::uint32_t width = 1;
    bool has_numbering = false;
    std::int64_t msb = 0;
    std::int64_t lsb = 0;
};

struct SpecializationInfo {
    std::string module_ref;                                  // netlist module name
    std::string source;                                      // source module (hdlname)
    std::map<std::string, std::uint32_t> port_widths;         // from the netlist
    std::map<std::string, PortRange> port_ranges;              // width + numbering
    ParameterMap parameters;                                  // only when published
    // The same binding as Yosys encodes it in the derived module name. It is used
    // as an independent check on the derived value, never as a value source.
    ParameterMap paramod_parameters;
    bool parameters_proven = false;
    std::vector<std::string> instances;
    std::string scope_key;
};

std::string ShortHash(const std::string& text) {
    std::string digest = JsonDigest(text);
    return digest.substr(0, 8);
}

struct ModuleRanges {
    // Declaration range per object name, already resolved with the parameters.
    std::map<std::string, LogicRange> widths;
    std::map<std::string, LogicRange> memories;
    // Widths that are known without a provable numbering: the width is published,
    // the range is not.
    std::map<std::string, std::uint32_t> widths_only;
    std::vector<ScopedBehaviorDiagnostic> diagnostics;
};

// Resolves every declaration range of one module against one parameter binding and
// rewrites the widths into the node copy, so the value published is derived from
// the locked parameters rather than guessed.
ModuleRanges ResolveModuleRanges(const AstView& ast, const std::string& scope,
                                 const ParameterMap& parameters,
                                 const ParamFunctionMap& functions,
                                 bool parameters_proven,
                                 const std::map<std::string, std::uint32_t>& port_widths,
                                 const std::map<std::string, PortRange>& port_ranges,
                                 nlohmann::json* patched_nodes) {
    ModuleRanges resolved;
    for (auto& node : *patched_nodes) {
        if (!node.is_object()) continue;
        const std::string kind = KindOf(node);
        if (kind != "AST_WIRE" && kind != "AST_MEMORY") continue;
        const std::string name = node.value("name", std::string{});
        if (name.empty()) continue;
        const int id = node.value("id", -1);
        const auto members = ast.children.find(id);
        if (members == ast.children.end()) continue;
        std::vector<int> range_ids;
        for (const int child : members->second) {
            const nlohmann::json* member = ast.Node(child);
            if (member != nullptr && KindOf(*member) == "AST_RANGE") range_ids.push_back(child);
        }
        if (range_ids.empty()) continue;
        const auto eval_range = [&](int range_id, LogicRange* range, std::string* error) {
            const auto bounds = ast.children.find(range_id);
            if (bounds == ast.children.end() || bounds->second.size() < 2) {
                *error = "range has no bounds";
                return false;
            }
            std::int64_t left = 0;
            std::int64_t right = 0;
            if (!EvalRangeBound(ast, bounds->second[0], parameters, functions, &left, error)) {
                return false;
            }
            if (!EvalRangeBound(ast, bounds->second[1], parameters, functions, &right, error)) {
                return false;
            }
            range->msb = left;
            range->lsb = right;
            if (range->Width() == 0) {
                *error = "range is empty";
                return false;
            }
            return true;
        };
        // A memory declares its element range first and its depth range second.
        LogicRange element;
        std::string error;
        const auto proven = port_widths.find(name);
        const auto numbering = port_ranges.find(name);
        if (kind == "AST_WIRE" && proven != port_widths.end()) {
            // The netlist is authoritative for the realised width and numbering.
            // The AST range is used when this specialisation's parameters are
            // proven: then it must agree with the netlist on both, and a
            // disagreement is a refusal rather than a silently invented range.
            LogicRange declared;
            const bool declared_ok = eval_range(range_ids.front(), &declared, &error);
            if (parameters_proven && declared_ok) {
                if (declared.Width() != proven->second) {
                    resolved.diagnostics.push_back(
                        {"width-mismatch",
                         "'" + name + "': the AST range gives " +
                             std::to_string(declared.Width()) + " bits but the netlist gives " +
                             std::to_string(proven->second),
                         scope, name});
                    continue;
                }
                if (numbering != port_ranges.end() && numbering->second.has_numbering &&
                    (declared.msb != numbering->second.msb ||
                     declared.lsb != numbering->second.lsb)) {
                    resolved.diagnostics.push_back(
                        {"range-mismatch",
                         "'" + name + "': the AST range is [" + std::to_string(declared.msb) +
                             ":" + std::to_string(declared.lsb) +
                             "] but the netlist resolves it to [" +
                             std::to_string(numbering->second.msb) + ":" +
                             std::to_string(numbering->second.lsb) + "]",
                         scope, name});
                    continue;
                }
                element = declared;
            } else if (numbering != port_ranges.end() && numbering->second.has_numbering) {
                element.msb = numbering->second.msb;
                element.lsb = numbering->second.lsb;
            } else {
                // Only the width is known: publish it and say the numbering is not.
                resolved.diagnostics.push_back(
                    {"port-range-unknown",
                     "the numbering of '" + name +
                         "' is not provable, so only its width is published",
                     scope, name});
                resolved.widths_only[name] = proven->second;
                node["width"] = proven->second;
                node.erase("range_status");
                continue;
            }
        } else if (!parameters_proven && RangeReferencesIdentifier(ast, range_ids.front())) {
            resolved.diagnostics.push_back(
                {"parameter-value-unavailable",
                 "'" + name + "' needs a parameter value that the frontend did not publish",
                 scope, name});
            continue;
        } else if (!eval_range(range_ids.front(), &element, &error)) {
            const bool missing_value =
                error.find("unknown parameter") != std::string::npos;
            resolved.diagnostics.push_back(
                {missing_value ? "parameter-value-unavailable"
                               : (kind == "AST_MEMORY" ? "memory-depth-unresolved"
                                                       : "width-unresolved"),
                 "'" + name + "': " + error, scope, name});
            continue;
        }
        node["width"] = element.Width();
        node.erase("range_status");
        if (kind == "AST_MEMORY") {
            if (range_ids.size() < 2) {
                resolved.diagnostics.push_back(
                    {"memory-depth-unresolved", "'" + name + "' declares no depth range", scope,
                     name});
                continue;
            }
            LogicRange depth;
            if (!parameters_proven && RangeReferencesIdentifier(ast, range_ids[1])) {
                resolved.diagnostics.push_back(
                    {"parameter-value-unavailable",
                     "the depth of '" + name + "' needs a parameter value that the frontend "
                     "did not publish",
                     scope, name});
                continue;
            }
            if (!eval_range(range_ids[1], &depth, &error)) {
                if (error.find("unknown parameter") != std::string::npos) {
                    resolved.diagnostics.push_back(
                        {"parameter-value-unavailable",
                         "the depth of '" + name + "' needs a parameter value that is not "
                         "published: " + error,
                         scope, name});
                    continue;
                }
                resolved.diagnostics.push_back({"memory-depth-unresolved",
                                                "'" + name + "': " + error, scope, name});
                continue;
            }
            resolved.memories[name] = depth;
        } else {
            resolved.widths[name] = element;
        }
    }
    return resolved;
}

// Values a module knows about itself are not collected here: a declaration is a
// constant expression (`$clog2(DEPTH)`, `2*W`, a call to a constant function), so
// `CollectModuleConstants` keeps the text and `ResolveScopeConstants` evaluates it
// in dependency order.

}  // namespace
ScopedBehaviorResult ImportScopedBehavior(const nlohmann::json& source_ir,
                                          const nlohmann::json& semantic_ir,
                                          const nlohmann::json& netlist) {
    ScopedBehaviorResult result;
    const auto nodes = source_ir.find("syntax_nodes");
    if (nodes == source_ir.end() || !nodes->is_array()) {
        result.error = "the source IR has no syntax_nodes array";
        return result;
    }

    // Partition by module: this is what gives two modules with the same signal
    // names their own identity, and what makes a parameter specialisation a
    // distinct scope (Yosys publishes one derived module per parameter bind).
    std::map<std::string, std::vector<nlohmann::json>> partitions;
    for (const auto& node : *nodes) {
        if (!node.is_object()) continue;
        partitions[ScopeOfNode(node)].push_back(node);
    }
    if (partitions.empty()) {
        result.error = "the source IR published no AST nodes";
        return result;
    }

    // ---- the constant surface of every module, collected once -------------
    // The frozen AST is the only place a binding's *expression* survives: the
    // netlist drops the override once a cell is specialised, and the derived
    // module name carries a hash. So the declarations, the cell overrides and the
    // constant functions are read once per source module and evaluated later
    // against the values of one specialisation.
    std::map<std::string, AstView> module_asts;
    std::map<std::string, ModuleConstants> module_constants;
    std::map<std::string, std::map<std::string, std::vector<ParamDeclaration>>> cell_bindings;
    for (const auto& partition : partitions) {
        AstView module_ast;
        for (const auto& node : partition.second) {
            const int id = node.value("id", -1);
            if (id < 0) continue;
            module_ast.by_id[id] = &node;
            const int parent = node.value("parent", -1);
            if (parent >= 0) module_ast.children[parent].push_back(id);
        }
        CollectModuleConstants(module_ast, &module_constants[partition.first]);
        cell_bindings[partition.first] = CollectCellBindings(module_ast);
        module_asts[partition.first] = std::move(module_ast);
    }

    // Instance -> specialisation, from the netlist. A derived module name may be
    // `$paramod$<hash>\<module>` and then carries no parameter values, so the name
    // is used only as a key: the realised port widths come from the netlist module
    // itself, and parameter values are used only when the frontend published them.
    std::map<std::string, SpecializationInfo> specs_by_ref;
    std::map<std::string, std::vector<std::string>> specs_by_source;
    // (containing netlist module, cell name) -> the netlist module of the child,
    // which is what lets a cell's binding be attributed to the specialisation it
    // created.
    std::map<std::string, std::map<std::string, std::string>> instance_children;
    const auto netlist_modules = netlist.is_object()
                                     ? netlist.value("modules", nlohmann::json::object())
                                     : nlohmann::json::object();
    const auto instances = semantic_ir.find("instances");
    if (instances != semantic_ir.end() && instances->is_array()) {
        for (const auto& instance : *instances) {
            if (!instance.is_object()) continue;
            const std::string module_ref = instance.value("module_ref", std::string{});
            if (module_ref.empty()) continue;
            SpecializationInfo& info = specs_by_ref[module_ref];
            if (info.module_ref.empty()) {
                info.module_ref = module_ref;
                const auto module = netlist_modules.find(module_ref);
                if (module != netlist_modules.end() && module->is_object()) {
                    const auto attributes = module->find("attributes");
                    if (attributes != module->end() && attributes->is_object()) {
                        info.source = attributes->value("hdlname", std::string{});
                    }
                    const auto ports = module->find("ports");
                    if (ports != module->end() && ports->is_object()) {
                        for (auto port = ports->begin(); port != ports->end(); ++port) {
                            const auto bits = port.value().find("bits");
                            if (bits == port.value().end() || !bits->is_array()) continue;
                            PortRange range;
                            range.width = static_cast<std::uint32_t>(bits->size());
                            range.has_numbering = true;
                            // Yosys publishes `offset` (the LSB index) and `upto`
                            // (1 when the declaration ascends, e.g. [0:7]).
                            const std::int64_t offset = port.value().value("offset", 0);
                            const bool upto = port.value().value("upto", 0) != 0;
                            if (range.width == 0) range.width = 1;
                            if (upto) {
                                range.msb = offset;
                                range.lsb = offset + static_cast<std::int64_t>(range.width) - 1;
                            } else {
                                range.msb = offset + static_cast<std::int64_t>(range.width) - 1;
                                range.lsb = offset;
                            }
                            info.port_widths[port.key()] = range.width;
                            info.port_ranges[port.key()] = range;
                        }
                    }
                }
                if (info.source.empty()) {
                    // `$paramod$<hash>\<module>` or `$paramod\<module>\...`
                    const auto separator = module_ref.find('\\');
                    if (separator != std::string::npos) {
                        info.source = module_ref.substr(separator + 1);
                        const auto next = info.source.find('\\');
                        if (next != std::string::npos) info.source = info.source.substr(0, next);
                    } else {
                        info.source = module_ref;
                    }
                }
                // Explicit values only: the field is set for the bindings the
                // frontend could prove, which is a literal today. A value that is
                // a constant *expression* is left to the AST evaluation below, and
                // a value that is neither is left absent -- never defaulted.
                const auto published = instance.find("parameter_values");
                if (published != instance.end() && published->is_object() &&
                    !published->empty()) {
                    bool all_decoded = true;
                    for (auto entry = published->begin(); entry != published->end(); ++entry) {
                        std::int64_t value = 0;
                        bool decoded = false;
                        if (entry.value().is_number_integer()) {
                            value = entry.value().get<std::int64_t>();
                            decoded = true;
                        } else if (entry.value().is_string()) {
                            const std::string text = entry.value().get<std::string>();
                            if (DecodeVerilogValue(text, &value)) {
                                decoded = true;
                            } else {
                                // A published expression is evaluated, not dropped:
                                // `2*4` and `$clog2(1024)` are constants too.
                                const ParamEvalResult result =
                                    EvaluateParamExpression(text, ParamValues{},
                                                            ParamFunctionMap{}, ParamEvalLimits{});
                                if (result.ok) {
                                    value = result.value;
                                    decoded = true;
                                }
                            }
                        } else if (entry.value().is_array()) {
                            // The netlist can publish a parameter as a bit vector.
                            // Reinterpreting those bits needs a verified bit order
                            // and signedness, and neither is established here, so
                            // the value stays unproven: an array is not silently read
                            // as zero, and the AST binding is what resolves it.
                            all_decoded = false;
                            continue;
                        }
                        if (!decoded) {
                            all_decoded = false;
                            continue;
                        }
                        info.parameters[entry.key()] = value;
                    }
                    info.parameters_proven = all_decoded && !info.parameters.empty();
                }
                const bool specialised = module_ref.rfind("$paramod", 0) == 0;
                info.scope_key = specialised
                                     ? info.source + "#" + ShortHash(module_ref)
                                     : info.source;
                // An independent record of the same binding: Yosys encodes the
                // derived parameter values in the module name, so a disagreement
                // with the AST evaluation is a fact worth reporting. The name is
                // never a *source* of a value.
                std::string paramod_source;
                ParseParamodName(module_ref, &paramod_source, &info.paramod_parameters);
            }
            info.instances.push_back(instance.value("name", std::string{}));
            specs_by_source[info.source].push_back(module_ref);
            const std::string definition = instance.value("definition", std::string{});
            const std::string cell = instance.value("name", std::string{});
            if (!definition.empty() && !cell.empty()) {
                instance_children[definition][cell] = module_ref;
            }
        }
    }

    // ---- one scope per distinct specialisation ----------------------------
    // Referenced by netlist module name, not copied: a binding derived for a child
    // specialisation has to reach the object the child scope is built from, and a
    // copy would silently keep the un-derived view.
    std::map<std::string, std::vector<std::string>> variant_refs;
    for (const auto& partition : partitions) {
        const std::string& module = partition.first;
        std::vector<std::string>& refs = variant_refs[module];
        const auto specialised = specs_by_source.find(module);
        if (specialised != specs_by_source.end()) {
            std::set<std::string> seen_refs;
            for (const auto& ref : specialised->second) {
                if (!seen_refs.insert(ref).second) continue;
                refs.push_back(ref);
            }
        }
        bool has_default_binding = false;
        for (const auto& ref : refs) {
            const SpecializationInfo& info = specs_by_ref.at(ref);
            if (info.module_ref == info.source) has_default_binding = true;
        }
        if (refs.empty() || !has_default_binding) {
            // The default binding: no instance values, only the module's own
            // declarations apply, which the constant resolver adds itself.
            if (specs_by_ref.count(module) == 0) {
                SpecializationInfo plain;
                plain.module_ref = module;
                plain.source = module;
                plain.scope_key = module;
                specs_by_ref[module] = std::move(plain);
            }
            if (refs.empty()) refs.push_back(module);
        }
    }

    // ---- the values each specialisation knows, and the bindings that read them
    //
    // A binding is a constant *expression*, not a literal: `2*4`, `$clog2(1024)`,
    // `(BASE+3)/2` and `inc_by(4)` all become one number here, or they become a
    // diagnostic. The loop repeats because a value derived in one scope can be the
    // missing name of a binding in the next, and it stops as soon as a round
    // derives nothing new -- so a cycle costs one round and is reported, not
    // iterated forever.
    const ParamEvalLimits eval_limits;
    std::map<std::string, ParamValues> constants_by_scope;
    std::map<std::string, std::vector<ParamEvalDiagnostic>> constant_diagnostics;
    constexpr int kBindingRounds = 4;
    for (int round = 0; round < kBindingRounds; ++round) {
        bool changed = false;
        for (const auto& entry : variant_refs) {
            const std::string& module = entry.first;
            const ModuleConstants& declared = module_constants[module];
            const auto bindings = cell_bindings.find(module);
            for (const std::string& ref : entry.second) {
                SpecializationInfo& variant = specs_by_ref.at(ref);
                const bool plain_binding = variant.module_ref == variant.source;
                std::vector<ParamEvalDiagnostic> diagnostics;
                const ParamValues resolved = ResolveScopeConstants(
                    declared, variant.parameters, plain_binding, eval_limits, &diagnostics);
                if (resolved != constants_by_scope[variant.scope_key]) changed = true;
                constants_by_scope[variant.scope_key] = resolved;
                constant_diagnostics[variant.scope_key] = std::move(diagnostics);
                if (bindings == cell_bindings.end()) continue;
                const auto definitions = instance_children.find(variant.module_ref);
                if (definitions == instance_children.end()) continue;
                for (const auto& cell : bindings->second) {
                    const auto child = definitions->second.find(cell.first);
                    if (child == definitions->second.end()) continue;
                    const auto target = specs_by_ref.find(child->second);
                    if (target == specs_by_ref.end()) continue;
                    for (const auto& binding : cell.second) {
                        if (target->second.parameters.count(binding.name) != 0) continue;
                        const ParamEvalResult result = EvaluateParamExpression(
                            binding.expression, resolved, declared.functions, eval_limits);
                        if (!result.ok) continue;
                        target->second.parameters[binding.name] = result.value;
                        changed = true;
                    }
                }
            }
        }
        if (!changed) break;
    }

    // ---- what stayed unproven, reported once -------------------------------
    // A binding that could not be derived is a diagnostic with the evaluator's
    // own code, and the parameter stays absent, so a range that reads it is
    // refused downstream instead of receiving a guessed width.
    std::set<std::string> reported;
    for (const auto& entry : variant_refs) {
        const std::string& module = entry.first;
        const ModuleConstants& declared = module_constants[module];
        const auto bindings = cell_bindings.find(module);
        for (const std::string& ref : entry.second) {
            const SpecializationInfo& variant = specs_by_ref.at(ref);
            const std::string& scope = variant.scope_key;
            for (const auto& diagnostic : constant_diagnostics[scope]) {
                if (!reported.insert(scope + "\x1f" + diagnostic.name).second) continue;
                result.diagnostics.push_back(
                    {diagnostic.code,
                     "the declaration of '" + diagnostic.name +
                         "' is not a constant this evaluator can prove: " + diagnostic.message,
                     scope, diagnostic.name});
            }
            // An independent check: Yosys encoded the same binding in the derived
            // module name, so a derived value that disagrees with it is reported.
            for (const auto& paramod : variant.paramod_parameters) {
                const auto derived = variant.parameters.find(paramod.first);
                if (derived == variant.parameters.end()) continue;
                if (derived->second == paramod.second) continue;
                result.diagnostics.push_back(
                    {"parameter-binding-mismatch",
                     "parameter '" + paramod.first + "' is " + std::to_string(derived->second) +
                         " by the AST binding but " + std::to_string(paramod.second) +
                         " in the derived module name",
                     scope, paramod.first});
            }
            if (bindings == cell_bindings.end()) continue;
            const auto definitions = instance_children.find(variant.module_ref);
            if (definitions == instance_children.end()) continue;
            const auto constants = constants_by_scope.find(scope);
            const ParamValues known = constants == constants_by_scope.end() ? ParamValues{}
                                                                           : constants->second;
            for (const auto& cell : bindings->second) {
                const auto child = definitions->second.find(cell.first);
                if (child == definitions->second.end()) continue;
                const auto target = specs_by_ref.find(child->second);
                if (target == specs_by_ref.end()) continue;
                for (const auto& binding : cell.second) {
                    if (target->second.parameters.count(binding.name) != 0) continue;
                    if (!reported.insert(scope + "\x1f" + cell.first + "." + binding.name).second) {
                        continue;
                    }
                    const ParamEvalResult attempt = EvaluateParamExpression(
                        binding.expression, known, declared.functions, eval_limits);
                    const std::string subject = cell.first + "." + binding.name;
                    result.diagnostics.push_back(
                        {attempt.code,
                         "the binding of '" + binding.name + "' on instance '" + cell.first +
                             "' is not a constant this evaluator can prove: " + attempt.message,
                         scope, subject});
                }
            }
        }
    }

    std::size_t refused_modules = 0;
    for (const auto& partition : partitions) {
        const std::string& module = partition.first;
        const AstView& module_ast = module_asts.at(module);
        const ModuleConstants& declared = module_constants.at(module);
        std::set<std::string> seen_scopes;
        for (const std::string& ref : variant_refs.at(module)) {
            const SpecializationInfo& variant = specs_by_ref.at(ref);
            const std::string scope = variant.scope_key;
            if (!seen_scopes.insert(scope).second) continue;
            result.scopes.push_back(scope);
            nlohmann::json patched = partition.second;
            // The values of this specialisation: the declarations it can prove,
            // the published instance overrides, and every binding derived for it.
            ParameterMap effective;
            const auto constants = constants_by_scope.find(scope);
            if (constants != constants_by_scope.end()) effective = constants->second;
            const ModuleRanges ranges =
                ResolveModuleRanges(module_ast, scope, effective, declared.functions, true,
                                    variant.port_widths, variant.port_ranges, &patched);
            for (const auto& diagnostic : ranges.diagnostics) {
                result.diagnostics.push_back(diagnostic);
            }
            nlohmann::json subset = nlohmann::json::object();
            subset["syntax_nodes"] = std::move(patched);
            const BehaviorImportResult imported = ImportBehaviorFromAst(subset, semantic_ir);
            if (!imported.ok) {
                ++refused_modules;
                result.diagnostics.push_back(
                    {"module-refused", imported.error, scope, std::string{}});
                continue;
            }

            const AstView& ast = module_ast;

        // ---- continuous assignments ----------------------------------------
        // `assign y = ...;` is not a process, but it does drive its target. Without
        // this the model would call every continuously driven net undriven.
        std::set<std::string> continuously_driven;
        for (const auto& entry : ast.by_id) {
            const nlohmann::json& node = *entry.second;
            if (KindOf(node) != "AST_ASSIGN") continue;
            const auto members = ast.children.find(entry.first);
            if (members == ast.children.end() || members->second.empty()) continue;
            const nlohmann::json* target = ast.Node(members->second.front());
            if (target == nullptr) continue;
            const std::string name = target->value("name", std::string{});
            if (!name.empty()) continuously_driven.insert(name);
        }

        // ---- storage, qualified and without guessed widths ----------------
        std::map<std::string, std::string> unscoped_to_scoped;
        for (auto storage : imported.storage) {
            const std::string unscoped = storage.id;
            storage.id = Qualify(scope, unscoped);
            unscoped_to_scoped[unscoped] = storage.id;

            // A width the frontend did not resolve must not become one bit.
            if (continuously_driven.count(unscoped) != 0) storage.written_continuous = true;
            // A declaration whose range could not be resolved for this
            // specialisation is not published with a guessed width.
            const auto resolved_width = ranges.widths.find(unscoped);
            const auto width_only = ranges.widths_only.find(unscoped);
            const bool has_range = resolved_width != ranges.widths.end() ||
                             ranges.memories.count(unscoped) != 0;
            bool declared_range = false;
            for (const auto& entry : ast.by_id) {
                const nlohmann::json& node = *entry.second;
                const std::string kind = KindOf(node);
                if (kind != "AST_WIRE" && kind != "AST_MEMORY") continue;
                if (node.value("name", std::string{}) != unscoped) continue;
                const auto members = ast.children.find(node.value("id", -1));
                if (members == ast.children.end()) break;
                for (const int child : members->second) {
                    const nlohmann::json* member = ast.Node(child);
                    if (member != nullptr && KindOf(*member) == "AST_RANGE") declared_range = true;
                }
                break;
            }
            // Only the width can be published when the numbering is not provable.
            if (width_only != ranges.widths_only.end() &&
                storage.kind != StorageModel::Kind::memory) {
                storage.type.width = width_only->second;
                storage.type.packed_dims.clear();
            }
            const bool unresolved_width =
                declared_range && !has_range && width_only == ranges.widths_only.end();
            if (has_range && storage.kind != StorageModel::Kind::memory) {
                storage.type.width = resolved_width->second.Width();
                storage.type.packed_dims = {resolved_width->second};
            }
            if (unresolved_width) {
                result.diagnostics.push_back(
                    {"width-unresolved",
                     "the width of '" + storage.id +
                         "' is not resolved by the frontend, so it is not modelled",
                     scope, storage.id});
                continue;
            }

            // Memory depth comes from the resolved declaration range, which is
            // evaluated with the parameters of this specialisation.
            if (storage.kind == StorageModel::Kind::memory) {
                const auto depth = ranges.memories.find(unscoped);
                if (depth == ranges.memories.end()) {
                    result.diagnostics.push_back(
                        {"memory-depth-unresolved",
                         "the depth of memory '" + storage.id +
                             "' is not a resolved constant range, so it is not modelled",
                         scope, storage.id});
                    continue;
                }
                storage.type.unpacked_dims = {depth->second};
            }

            // Initial values come from an initial block whose value is a literal.
            for (const auto& process : imported.processes) {
                if (process.kind != ProcessKind::initialization) continue;
                for (const auto& assignment : process.assignments) {
                    if (assignment.object_id != unscoped) continue;
                    for (const auto& entry : ast.by_id) {
                        const nlohmann::json& node = *entry.second;
                        const std::string kind = KindOf(node);
                        if (kind != "AST_ASSIGN_EQ" && kind != "AST_ASSIGN") continue;
                        const auto members = ast.children.find(entry.first);
                        if (members == ast.children.end() || members->second.size() < 2) continue;
                        const nlohmann::json* target = ast.Node(members->second.front());
                        if (target == nullptr ||
                            target->value("name", std::string{}) != unscoped) {
                            continue;
                        }
                        const nlohmann::json* value = ast.Node(members->second[1]);
                        if (value == nullptr || KindOf(*value) != "AST_CONSTANT") continue;
                        ParsedLiteral literal;
                        std::string literal_error;
                        if (!ParseVerilogLiteral(LiteralText(ast, members->second[1]), &literal,
                                                 &literal_error)) {
                            result.diagnostics.push_back(
                                {"initial-value-unparsed", literal_error, scope, storage.id});
                            continue;
                        }
                        if (literal.value.Width() != storage.type.TotalBitWidth()) {
                            result.diagnostics.push_back(
                                {"initial-width-mismatch",
                                 "the initial value of '" + storage.id +
                                     "' cannot be represented in its declared width",
                                 scope, storage.id});
                            continue;
                        }
                        storage.has_initial_value = true;
                        storage.initial_value = literal.value;
                    }
                }
            }
            // An object with no driver modelled inside its own module is an
            // interface object (a parent drives it, or a continuous assignment
            // does). Reporting it as undriven would be a false positive, so it is
            // classified as a port instead of being guessed at.
            bool driven_here = storage.written_continuous;
            for (const auto& process : imported.processes) {
                for (const auto& assignment : process.assignments) {
                    if (assignment.object_id == unscoped) driven_here = true;
                }
            }
            if (!driven_here && storage.kind == StorageModel::Kind::reg) {
                storage.kind = StorageModel::Kind::port;
            }
            result.storage.push_back(std::move(storage));
        }

        // A memory the importer did not carry (typically because nothing writes
        // it) is reported instead of being silently dropped.
        for (const auto& entry : ranges.memories) {
            bool modelled = false;
            for (const auto& storage : result.storage) {
                if (storage.id == Qualify(scope, entry.first)) modelled = true;
            }
            if (!modelled) {
                result.diagnostics.push_back(
                    {"memory-without-write",
                     "memory '" + Qualify(scope, entry.first) +
                         "' is declared but has no modelled write, so it is not modelled",
                     scope, Qualify(scope, entry.first)});
            }
        }

        // ---- processes, qualified, with the facts re-derived from the AST --
        for (auto process : imported.processes) {
            // The bare importer names a process after its source module; the same
            // source module can have several specialisations, so the id is
            // re-qualified with the scope this model belongs to.
            const std::size_t slash = process.id.find('/');
            if (slash != std::string::npos) process.id = scope + process.id.substr(slash);
            for (auto& assignment : process.assignments) {
                const auto mapped = unscoped_to_scoped.find(assignment.object_id);
                if (mapped != unscoped_to_scoped.end()) {
                    assignment.object_id = mapped->second;
                } else {
                    assignment.object_id = Qualify(scope, assignment.object_id);
                }
                if (!assignment.address_id.empty()) {
                    assignment.address_id = Qualify(scope, assignment.address_id);
                }
                if (!assignment.condition_id.empty()) {
                    assignment.condition_id = Qualify(scope, assignment.condition_id);
                }
            }
            for (auto& item : process.sensitivity) {
                item.object_id = Qualify(scope, item.object_id);
            }
            if (!process.clock_id.empty()) process.clock_id = Qualify(scope, process.clock_id);
            if (!process.reset_id.empty()) process.reset_id = Qualify(scope, process.reset_id);
            if (!process.enable_id.empty()) process.enable_id = Qualify(scope, process.enable_id);

            // Statement order must be strictly increasing, otherwise the order
            // fact is not usable.
            for (std::size_t index = 1; index < process.assignments.size(); ++index) {
                if (process.assignments[index].statement_index <=
                    process.assignments[index - 1].statement_index) {
                    result.diagnostics.push_back(
                        {"assignment-order-ambiguous",
                         "process '" + process.id + "' has an ambiguous statement order",
                         scope, process.id});
                    break;
                }
            }

            // Assignment kinds must be uniform per process: mixing blocking and
            // non-blocking in one process is reported by the U2.3 rules already,
            // but the AST is the evidence, so it is recorded here too.
            bool blocking = false;
            bool nonblocking = false;
            for (const auto& assignment : process.assignments) {
                if (assignment.kind == AssignKind::blocking) blocking = true;
                if (assignment.kind == AssignKind::nonblocking) nonblocking = true;
            }
            if (blocking && nonblocking) {
                result.diagnostics.push_back(
                    {"mixed-assignment-kinds",
                     "process '" + process.id + "' mixes blocking and non-blocking assignments",
                     scope, process.id});
            }

            for (const auto& item : process.sensitivity) {
                if (item.object_id != process.clock_id) continue;
                if (process.clock_edge != item.edge) {
                    result.diagnostics.push_back(
                        {"clock-edge-mismatch",
                         "process '" + process.id + "' records a clock edge that disagrees "
                         "with its sensitivity list",
                         scope, process.id});
                }
            }

            // Reset and enable are decided from the guard shape, not from names.
            // A complete if/else whose branches assign the same objects is a
            // synchronous reset; an unconditional-looking guard that is not the
            // clock is an enable.
            // The process id ends with the AST node id, which is unique in this
            // partition, so it identifies the always/initial node directly.
            int always_node = -1;
            const auto dash = process.id.rfind('-');
            if (dash != std::string::npos) {
                try {
                    const int candidate = std::stoi(process.id.substr(dash + 1));
                    if (ast.by_id.find(candidate) != ast.by_id.end()) always_node = candidate;
                } catch (const std::exception&) {
                    always_node = -1;
                }
            }
            // Conditional completeness matters for every process kind, so the case
            // nodes are collected before the clocked-only classification below.
            std::vector<int> cases;
            if (always_node >= 0) {
                for (const auto& entry : ast.by_id) {
                    if (KindOf(*entry.second) != "AST_CASE") continue;
                    const auto ancestors = ast.Ancestors(entry.first);
                    if (std::find(ancestors.begin(), ancestors.end(), always_node) ==
                        ancestors.end()) {
                        continue;
                    }
                    cases.push_back(entry.first);
                }
                std::sort(cases.begin(), cases.end());
            }
            if (always_node >= 0) {
                const bool completeness_matters =
                    process.kind == ProcessKind::combinational ||
                    process.kind == ProcessKind::latched;
                for (const int case_id : cases) {
                    // Completeness only decides a latch: a clocked `if` without an
                    // else is the enable idiom, not a defect.
                    if (completeness_matters && !CaseHasDefault(ast, case_id)) {
                        result.diagnostics.push_back(
                            {"case-without-default",
                             "process '" + process.id +
                                 "' has a combinational conditional without a default branch",
                             scope, process.id});
                    }
                    // Reset and enable are properties of an edge-triggered process.
                    if (process.kind != ProcessKind::clocked) continue;
                    const auto branches = CaseBranchTargets(ast, case_id);
                    if (branches.size() < 2) continue;
                    bool same_targets = true;
                    for (std::size_t index = 1; index < branches.size(); ++index) {
                        if (branches[index] != branches[0]) same_targets = false;
                    }
                    if (!same_targets || branches[0].empty()) continue;
                    // Every branch assigns the same objects: this is the reset or
                    // enable idiom, so its guard names that role.
                    const auto names = GuardNames(ast, case_id);
                    for (const auto& name : names) {
                        const std::string qualified = Qualify(scope, name);
                        if (qualified == process.clock_id) continue;
                        if (process.sensitivity.empty()) continue;
                        const bool in_sensitivity = std::any_of(
                            process.sensitivity.begin(), process.sensitivity.end(),
                            [&](const SensitivityItem& item) {
                                return item.object_id == qualified && item.edge != EdgeKind::none;
                            });
                        const bool negated = GuardNegates(ast, case_id, name);
                        if (in_sensitivity) {
                            process.reset_id = qualified;
                            process.reset_edge = negated ? EdgeKind::negedge : EdgeKind::posedge;
                            process.reset_kind = ResetKind::asynchronous;
                        } else if (process.reset_id.empty()) {
                            process.reset_id = qualified;
                            process.reset_edge = negated ? EdgeKind::negedge : EdgeKind::posedge;
                            process.reset_kind = ResetKind::synchronous;
                        }
                        // A guard that resets every branch is a reset, not an enable.
                        if (process.enable_id == qualified) process.enable_id.clear();
                        // A guard that resets a whole branch is not an enable.
                        break;
                    }
                    break;
                }
                // Polarity: the recorded reset edge must agree with the guard.
                if (!process.reset_id.empty() && process.reset_kind == ResetKind::asynchronous) {
                    for (const auto& item : process.sensitivity) {
                        if (item.object_id != process.reset_id) continue;
                        if (item.edge != process.reset_edge && item.edge != EdgeKind::both) {
                            result.diagnostics.push_back(
                                {"reset-polarity-mismatch",
                                 "process '" + process.id + "' records reset polarity that "
                                 "disagrees with its sensitivity edge",
                                 scope, process.id});
                        }
                    }
                }
                // A named agent that is neither clock nor reset is the enable.
                if (process.reset_id.empty()) {
                    for (const int case_id : cases) {
                        const auto names = GuardNames(ast, case_id);
                        for (const auto& name : names) {
                            const std::string qualified = Qualify(scope, name);
                            if (qualified == process.clock_id) continue;
                            process.enable_id = qualified;
                            break;
                        }
                        if (!process.enable_id.empty()) break;
                    }
                }
            }

            result.processes.push_back(std::move(process));
        }
        }  // per specialisation
    }  // per module

    // Scope-wide invariants, now that names cannot collide across modules.
    std::vector<BehaviorViolation> violations;
    std::string violation_error;
    if (!ValidateBehavior(result.processes, result.storage, &violations, &violation_error)) {
        result.error = "the scoped model could not be validated: " + violation_error;
        return result;
    }
    for (const auto& violation : violations) {
        // Drive coverage is a hierarchy-wide question: a per-definition slice
        // cannot see a parent driving an input or a continuous assignment in
        // another module, so those two codes are not reported from a slice. Every
        // other rule (assignment kinds, clock domains, continuous versus
        // procedural, memory writes) is a local fact and is kept.
        if (violation.code == "no-driver" || violation.code == "undeclared-driver") continue;
        result.diagnostics.push_back({violation.code, violation.message, std::string{},
                                      violation.object_ids.empty()
                                          ? std::string{}
                                          : violation.object_ids.front()});
    }

    // A generic module whose parameter width is unresolved is refused by the base
    // importer; that refusal is recorded, and it does not invalidate the scopes
    // that were modelled (the design instantiates the resolved ones).
    bool blocking = false;
    for (const auto& diagnostic : result.diagnostics) {
        if (diagnostic.code != "module-refused") blocking = true;
    }
    result.complete = !blocking && !result.processes.empty();
    result.ok = true;
    return result;
}

nlohmann::json ScopedBehaviorToJson(const ScopedBehaviorResult& result) {
    nlohmann::json diagnostics = nlohmann::json::array();
    for (const auto& diagnostic : result.diagnostics) {
        diagnostics.push_back({{"code", diagnostic.code},
                               {"message", diagnostic.message},
                               {"scope", diagnostic.scope},
                               {"object_id", diagnostic.object_id}});
    }
    nlohmann::json document = BehaviorToJson(result.processes, result.storage);
    document["schema"] = "sigflow.ir/scoped-behavior/1";
    document["ok"] = result.ok;
    document["complete"] = result.complete;
    document["scopes"] = result.scopes;
    if (!result.error.empty()) document["error"] = result.error;
    document["diagnostics"] = std::move(diagnostics);
    return document;
}

}  // namespace sigflow::graph_edit::u2
