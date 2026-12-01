#pragma once

// U2.3 -- scoped behavioural model for real multi-module designs.
//
// `ImportBehaviorFromAst` derives the facts of one syntax tree but names objects
// by their bare identifier, which is only unique inside a definition. This module
// does the part that needs hierarchy knowledge:
//
//   * it partitions the frozen AST by module (and therefore by parameter
//     specialisation, because Yosys publishes a derived module per bind), so two
//     modules that both declare `q` no longer collide;
//   * it qualifies every identity with that scope, giving each process, storage
//     object and reference a name that is unique in the design;
//   * it re-derives the facts the bare model can only guess at, and refuses to
//     guess: an unresolved parameter width is reported instead of being called
//     one bit, an unknown memory depth is reported instead of `[0:0]`, a guard
//     whose polarity disagrees with the sensitivity edge is reported, and a
//     conditional is only called a reset when the shape actually is one;
//   * it evaluates a parameter *binding* as a constant expression (`2*4`,
//     `$clog2(1024)`, `(BASE+3)/2`, a call to a constant function) instead of
//     accepting only a literal, and it refuses a binding it cannot evaluate with a
//     stable code rather than falling back to a default.
//
// Everything that cannot be established is a diagnostic, never a value. The
// result therefore states both what was modelled and what was refused.

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "graph_edit/u2_behavior.h"

namespace sigflow::graph_edit::u2 {

struct ScopedBehaviorDiagnostic {
    // Stable code, e.g. "width-unresolved", "memory-depth-unresolved",
    // "reset-polarity-mismatch", "case-without-default", "module-refused",
    // "parameter-value-unavailable", "port-range-unknown".
    //
    // A parameter binding adds its own vocabulary, so an unproved value is never
    // silent: "parameter-expression-unproven", "parameter-expression-budget",
    // "parameter-expression-divides-by-zero", "parameter-expression-overflow",
    // "parameter-expression-domain", "parameter-function-unproven",
    // "parameter-cycle" and "parameter-binding-mismatch" (a derived value that
    // disagrees with the one the derived module name encodes).
    std::string code;
    std::string message;
    std::string scope;
    std::string object_id;
};

struct ScopedBehaviorResult {
    // False only when the AST projection itself could not be read.
    bool ok = false;
    std::string error;
    // True when every module was imported and no diagnostic blocks a semantic
    // claim.
    bool complete = false;
    std::vector<std::string> scopes;
    std::vector<ProcessModel> processes;
    std::vector<StorageModel> storage;
    std::vector<ScopedBehaviorDiagnostic> diagnostics;

    bool HasCode(const std::string& code) const;
};

// Scope key of one AST partition: the module name, which for a parameter
// specialisation is the derived module name and therefore distinguishes two
// binds of the same source module.
std::string ScopeOfNode(const nlohmann::json& node);

// Fully scoped identity of an object inside a scope.
std::string ScopedObjectName(const std::string& scope, const std::string& name);

// `netlist` is the Yosys netlist of the same run. It is the only source this
// module trusts for a specialisation's identity and realised port widths: the
// derived module name may be `$paramod$<hash>\<module>` and carries no parameter
// values, so parameter *values* are only used when the frontend published them
// explicitly. Anything that needs a value nobody published is refused.
ScopedBehaviorResult ImportScopedBehavior(const nlohmann::json& source_ir,
                                          const nlohmann::json& semantic_ir,
                                          const nlohmann::json& netlist);

// Serialised form for the semantic layer, so the model is versioned with the
// revision it belongs to.
nlohmann::json ScopedBehaviorToJson(const ScopedBehaviorResult& result);

// ---------------------------------------------------------------------------
// U2.2 -- parameter bindings that are constant expressions
// ---------------------------------------------------------------------------
//
// A parameter value is only usable if it was *derived*, so a binding is either
// evaluated exactly or refused with a code; there is no third outcome and no
// fallback to a default. This is the single place a binding becomes a number,
// and it is deliberately small:
//
//   * grammar (Verilog-2005 integer subset): unsized and sized literals
//     (`123`, `8'hFF`, `4'shF`), identifiers the caller bound, unary
//     `+ - ~ !`, binary `* / % + - << >> <<< >>> < <= > >= == != === !==
//     & ^ ^~ ~^ | && ||`, conditional `?:`, parentheses, `$clog2(expr)` and
//     calls to functions the caller registered as pure constant expressions;
//   * precision: every intermediate is a signed 64 bit integer. A signed literal
//     keeps its sign (`4'shF` is -1), an unsigned literal is its raw value
//     (`8'hFF` is 255), an unsized decimal is 32 bit as in Verilog, `/` and `%`
//     truncate toward zero, and bitwise/shift operators work on the 64 bit
//     two's-complement pattern with a shift amount in [0,63];
//   * overflow never wraps: an addition, subtraction, multiplication, negation or
//     division that leaves the 64 bit range is a refusal, as is a literal that
//     cannot be represented;
//   * `?:`, `&&` and `||` evaluate *both* operands (a Verilog constant must be
//     constant either way), so a refusal inside an arm is a refusal;
//   * budget: `ParamEvalLimits` bounds the nesting depth, the expression length,
//     the number of evaluated steps and the nesting of constant function calls,
//     so a pathological binding is refused instead of hanging;
//   * refusal codes: `parameter-expression-unproven` (an identifier nobody
//     bound, an unsupported operator, a four-state or string value),
//     `parameter-expression-budget` (a budget above was exhausted),
//     `parameter-expression-divides-by-zero`, `parameter-expression-overflow`,
//     `parameter-expression-domain` (an undefined `$clog2` argument or an out of
//     range shift amount) and `parameter-function-unproven` (a call to a
//     function that is not one constant expression).
struct ParamEvalLimits {
    int max_depth = 32;         // nesting of parentheses/operators
    int max_characters = 2048;  // whitespace-stripped expression length
    int max_steps = 4096;       // evaluated primaries and operators
    int max_calls = 8;          // nested constant-function calls
};

// A function whose whole body is one constant expression, as the frozen AST
// publishes it (`function automatic integer f(input integer x); f = x*2+1;
// endfunction`). A function with branches, loops or local variables is not
// registered, and a call to it is refused as `parameter-function-unproven`.
struct ParamFunction {
    std::vector<std::string> parameters;  // argument names, declaration order
    std::string body;                     // the returning expression, as text
};

using ParamValues = std::map<std::string, std::int64_t>;
using ParamFunctionMap = std::map<std::string, ParamFunction>;

struct ParamEvalResult {
    bool ok = false;
    std::int64_t value = 0;
    // Stable refusal code, empty when `ok`. The value is only meaningful when
    // `ok` is true; a refusal never carries a guessed number.
    std::string code;
    std::string message;
};

ParamEvalResult EvaluateParamExpression(const std::string& expression, const ParamValues& values,
                                        const ParamFunctionMap& functions = ParamFunctionMap{},
                                        const ParamEvalLimits& limits = ParamEvalLimits{});

// One `parameter`/`localparam` declaration: its name and the text of its value
// expression, exactly as the frozen AST publishes it.
struct ParamDeclaration {
    std::string name;
    std::string expression;
};

struct ParamEvalDiagnostic {
    std::string name;
    std::string code;
    std::string message;
};

// Resolves declarations in dependency order, because `localparam AW = $clog2(N)`
// needs `N` first; `seed` holds the values that are already proven (an instance
// override wins over a declaration). A declaration that cannot be evaluated
// stays out of `values` and is reported with its code; a cycle (`A` reads `B`,
// `B` reads `A`, or `A` reads itself) is reported as `parameter-cycle` for every
// member of the cycle. Returns true only when every declaration resolved.
bool ResolveParamDeclarations(const std::vector<ParamDeclaration>& declarations,
                              const ParamValues& seed, const ParamFunctionMap& functions,
                              const ParamEvalLimits& limits, ParamValues* values,
                              std::vector<ParamEvalDiagnostic>* diagnostics);

}  // namespace sigflow::graph_edit::u2
