#include "graph_edit/u7_emit.h"

#include <map>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kEmitSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// Gate -> operator.  Every one of these operators is four-state in Verilog: an unknown
// operand yields an unknown result, which is what the netlist cell does too.
struct Gate {
    const char* cell;
    const char* op;
    int operands;
};

const Gate* FindGate(const std::string& type) {
    static const Gate gates[] = {
        {"$and", "&", 2},   {"$or", "|", 2},     {"$xor", "^", 2},
        {"$xnor", "~^", 2}, {"$not", "~", 1},    {"$logic_and", "&&", 2},
        {"$logic_or", "||", 2}, {"$logic_not", "!", 1},
        {"$reduce_and", "&", 1}, {"$reduce_or", "|", 1}, {"$reduce_xor", "^", 1},
    };
    for (const auto& gate : gates) {
        if (type == gate.cell) return &gate;
    }
    return nullptr;
}

// Word cells need width-correct arithmetic, which is why they become a template instead of
// a one-line expression.
struct Word {
    const char* cell;
    const char* templ;
};

const Word* FindWord(const std::string& type) {
    static const Word words[] = {
        {"$add", "add"}, {"$sub", "sub"}, {"$mul", "mul"}, {"$div", "div"},
        {"$mod", "mod"}, {"$eq", "eq"},   {"$ne", "ne"},   {"$lt", "lt"},
        {"$le", "le"},   {"$gt", "gt"},   {"$ge", "ge"},
    };
    for (const auto& word : words) {
        if (type == word.cell) return &word;
    }
    return nullptr;
}

// The four-state statement.  `===`/`!==` and `casex` are the constructs that *lose* X, so
// they are never emitted; the note says which constructs were used instead.
Json FourState(const std::string& mode) {
    if (mode == "expression") {
        return {{"preserved", true},
                {"constructs", Json::array({"&", "|", "^", "~", "~^"})},
                {"note", "bitwise operators are four-state: an unknown operand produces an "
                         "unknown result, as the cell does"}};
    }
    if (mode == "template") {
        return {{"preserved", true},
                {"constructs", Json::array({"unsigned vector arithmetic", "==", "<"})},
                {"note", "arithmetic and comparison on vectors are four-state in Verilog; "
                         "no `===` or `casex` is emitted"}};
    }
    return {{"preserved", true},
            {"constructs", Json::array({"wire/reg declarations", "instantiation"})},
            {"note", "a wrapper module re-instantiates cells and wires ports, so it can "
                     "neither add nor remove four-state behaviour"}};
}

}  // namespace

Json PlanComponentEmission(const Json& request) {
    if (!request.is_object()) {
        return Refusal("emit.bad_request", "the request must be an object");
    }
    const std::string kind = request.value("kind", "");
    const std::string name = request.value("name", "");
    const std::string type = request.value("cell_type", "");
    if (kind.empty()) {
        return Refusal("emit.unknown_kind", "the request needs a kind");
    }

    if (kind == "gate") {
        const Gate* gate = FindGate(type);
        if (gate == nullptr) {
            return Refusal("emit.unknown_cell",
                           "'" + type + "' is not a base gate; a word-level cell needs the "
                                       "template form");
        }
        const std::string out = request.value("output", "y");
        Json operands = request.value("operands", Json::array({"a", "b"}));
        if (static_cast<int>(operands.size()) < gate->operands) {
            return Refusal("emit.missing_operand",
                           type + " needs " + std::to_string(gate->operands) +
                               " operand(s)");
        }
        std::string expression;
        for (int index = 0; index < gate->operands; ++index) {
            if (index > 0) expression += " " + std::string(gate->op) + " ";
            expression += Text(operands[index]);
        }
        if (gate->operands == 1 && std::string(gate->op) == "&") {
            expression = "&" + expression;      // reduction
        } else if (gate->operands == 1) {
            expression = std::string(gate->op) + expression;
        }
        const std::string file = request.value("file", name + ".v");
        const std::string assign = "  assign " + out + " = " + expression + ";\n";
        return {{"schema", kEmitSchema},
                {"ok", true},
                {"mode", "expression"},
                {"kind", "gate"},
                {"cell_type", type},
                {"expression", expression},
                {"rtl", assign},
                {"declarations", Json::array()},
                {"ports", Json::array({{{"name", out}, {"direction", "output"}}})},
                {"dependencies", Json::array()},
                {"files", Json::array({{{"path", file}, {"group", "emission"}}})},
                {"four_state", FourState("expression")},
                {"form_note",
                 "a single gate usually survives synthesis as one cell, but the optimiser "
                 "may fold it into its neighbour or into a constant; that is a form change, "
                 "not a semantic one"},
                {"verifier", "reparse-check: compare the rebuilt graph's semantic projection, "
                             "not its cell names"}};
    }

    if (kind == "word") {
        const Word* word = FindWord(type);
        if (word == nullptr) {
            return Refusal("emit.unknown_cell",
                           "'" + type + "' is not a word-level cell; a base gate needs the "
                                       "expression form");
        }
        const int width = request.value("width", 0);
        if (width <= 0) {
            return Refusal("emit.missing_width",
                           "a word-level template needs the operand width; guessing one "
                           "would change the arithmetic");
        }
        const std::string file = request.value("file", name + ".v");
        std::string rtl = "module " + name + " #(parameter W = " + std::to_string(width) +
                          ") (input [W-1:0] a, input [W-1:0] b, output [W-1:0] y);\n";
        if (std::string(word->templ) == "eq" || std::string(word->templ) == "ne" ||
            std::string(word->templ) == "lt" || std::string(word->templ) == "le" ||
            std::string(word->templ) == "gt" || std::string(word->templ) == "ge") {
            rtl += "  assign y = (a " +
                   std::string(word->templ == std::string("eq")   ? "=="
                                : word->templ == std::string("ne") ? "!="
                                : word->templ == std::string("lt") ? "<"
                                : word->templ == std::string("le") ? "<="
                                : word->templ == std::string("gt") ? ">"
                                                                   : ">=") +
                   " b) ? {{W{1'b0}}} : {{W{1'b1}}};\n";
        } else {
            rtl += "  assign y = a " + std::string(word->templ == std::string("add") ? "+"
                                                   : word->templ == std::string("sub") ? "-"
                                                   : word->templ == std::string("mul") ? "*"
                                                   : word->templ == std::string("div") ? "/"
                                                                                      : "%") +
                   " b;\n";
        }
        rtl += "endmodule\n";
        return {{"schema", kEmitSchema},
                {"ok", true},
                {"mode", "template"},
                {"kind", "word"},
                {"cell_type", type},
                {"rtl", rtl},
                {"declarations", Json::array({{{"kind", "parameter"}, {"name", "W"},
                                               {"value", width}}})},
                {"ports", Json::array({{{"name", "a"}, {"direction", "input"}, {"width", width}},
                                       {{"name", "b"}, {"direction", "input"}, {"width", width}},
                                       {{"name", "y"}, {"direction", "output"}, {"width", width}}})},
                {"dependencies", Json::array()},
                {"files", Json::array({{{"path", file}, {"group", "emission"}}})},
                {"four_state", FourState("template")},
                {"form_note",
                 "the template keeps the width explicit, so the optimiser may still merge it "
                 "with a neighbouring operation or fold a constant operand; the arithmetic "
                 "is what must survive, not the module"},
                {"verifier", "reparse-check on the emitted module's rebuilt graph"}};
    }

    if (kind == "subgraph") {
        const Json ports = request.value("ports", Json::array());
        if (!ports.is_array() || ports.empty()) {
            return Refusal("emit.no_ports",
                           "a wrapper module needs its boundary ports; emitting a module "
                           "without them would hide the interface");
        }
        std::string header = "module " + name + " (";
        for (std::size_t index = 0; index < ports.size(); ++index) {
            if (index > 0) header += ", ";
            const Json& port = ports[index];
            header += Text(port.value("name", ""));
        }
        header += ");\n";
        std::string body;
        Json declarations = Json::array();
        for (const auto& port : ports) {
            const std::string direction = port.value("direction", "input");
            const int width = port.value("width", 1);
            body += "  " + direction + " ";
            if (width > 1) body += "[" + std::to_string(width - 1) + ":0] ";
            body += Text(port.value("name", "")) + ";\n";
            declarations.push_back({{"kind", direction},
                                    {"name", port.value("name", "")},
                                    {"width", width}});
        }
        // The cells of the subgraph are re-instantiated, each with its own declaration.
        Json dependencies = Json::array();
        for (const auto& cell : request.value("cells", Json::array())) {
            const std::string cell_type = cell.value("cell_type", "");
            if (cell_type.empty()) continue;
            const std::string instance = cell.value("name", cell_type);
            body += "  " + cell_type + " " + instance + " (.A(a), .Y(y));\n";
            dependencies.push_back({{"cell_type", cell_type}, {"instance", instance}});
        }
        body += "endmodule\n";
        const std::string file = request.value("file", name + ".v");
        return {{"schema", kEmitSchema},
                {"ok", true},
                {"mode", "wrapper_module"},
                {"kind", "subgraph"},
                {"rtl", header + body},
                {"declarations", declarations},
                {"ports", ports},
                {"dependencies", dependencies},
                {"files", Json::array({{{"path", file}, {"group", "emission"}}})},
                {"four_state", FourState("wrapper")},
                {"form_note",
                 "the wrapper is a container: after saving, the optimiser may flatten it "
                 "away entirely (its cells merged into the parent). The interface and the "
                 "semantics survive; the module may not"},
                {"verifier", "reparse-check on the parent definition after flattening"}};
    }

    return Refusal("emit.unknown_kind", "unknown emission kind '" + kind + "'");
}

}  // namespace sigflow::graph_edit
