// U2.2 cross-check against an independent implementation: the embedded Yosys
// frontend plus its optimiser, which constant-folds each expression on its own.
//
// This is deliberately NOT two hand-written evaluators agreeing with each other.
// Each case is emitted as real Verilog, run through the frozen frontend, and the
// resulting constant is compared with the U2 rule being checked. If the U2
// extension/width/sign rule disagrees with Verilog, Yosys says so.
//
// Run: graph-edit-u2_yosys_reference_test   (exit code 0 == every folded case agrees)

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "graph_edit/frontend.h"
#include "graph_edit/project.h"
#include "graph_edit/u2_invariants.h"
#include "graph_edit/u2_types.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::BuildFrontendArtifacts;
using sigflow::graph_edit::FreezeProject;
using sigflow::graph_edit::ProjectSnapshot;
using sigflow::graph_edit::u2::DataType;
using sigflow::graph_edit::u2::LogicValue;
using sigflow::graph_edit::u2::TypeClass;
using u2_test::Check;

namespace {

constexpr std::uint32_t kTargetWidth = 8;

struct Case {
    const char* name;
    sigflow::graph_edit::u2::BinaryOp op;
    std::uint32_t lhs_width;
    bool lhs_signed;
    const char* lhs_bits;
    std::uint32_t rhs_width;
    bool rhs_signed;
    const char* rhs_bits;
};

std::string OpText(sigflow::graph_edit::u2::BinaryOp op) {
    return sigflow::graph_edit::u2::BinaryOpName(op);
}

std::string Literal(std::uint32_t width, bool is_signed, const std::string& bits) {
    return std::to_string(width) + "'" + (is_signed ? "sb" : "b") + bits;
}

DataType Vector(std::uint32_t width, bool is_signed) {
    DataType type;
    type.klass = TypeClass::bit_vector;
    type.width = width;
    type.is_signed = is_signed;
    type.is_four_state = true;
    return type;
}

// What the U2 rule says the expression is worth, at the assignment width.
bool Expected(sigflow::graph_edit::u2::BinaryOp op, const Case& item, std::string* bits,
              std::string* error) {
    using namespace sigflow::graph_edit::u2;
    const DataType lhs = Vector(item.lhs_width, item.lhs_signed);
    const DataType rhs = Vector(item.rhs_width, item.rhs_signed);
    const DataType target = Vector(kTargetWidth, false);
    ExpressionContext context;
    context.target = &target;
    DataType lhs_type, rhs_type, result;
    if (!ContextualOperandType(op, lhs, rhs, context, &lhs_type, &rhs_type, &result, error)) {
        return false;
    }
    const auto widen = [&](const DataType& contextual, const LogicValue& value, LogicValue* out,
                           std::string* widen_error) -> bool {
        // The contextual operand type already says whether this operand is
        // treated as signed for the whole expression, which is exactly what
        // decides sign versus zero extension.
        (void)widen_error;
        Logic4 fill = Logic4::zero;
        if (contextual.is_signed && value.Width() > 0) fill = value.bits.front();
        *out = value.Resize(kTargetWidth, fill);
        return true;
    };
    LogicValue lhs_value;
    LogicValue rhs_value;
    try {
        lhs_value = LogicValue::FromBinary(item.lhs_bits);
        rhs_value = LogicValue::FromBinary(item.rhs_bits);
    } catch (const std::exception& exception) {
        *error = exception.what();
        return false;
    }
    LogicValue lhs_wide;
    LogicValue rhs_wide;
    if (!widen(lhs_type, lhs_value, &lhs_wide, error)) return false;
    if (!widen(rhs_type, rhs_value, &rhs_wide, error)) return false;
    const LogicValue value = EvaluateReference(op, lhs_wide, rhs_wide);
    if (value.Width() != kTargetWidth) {
        *error = "the reference evaluator returned an unexpected width";
        return false;
    }
    *bits = value.ToBinary();
    return true;
}

bool Write(const fs::path& path, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(file);
}

bool ConstantBits(const nlohmann::json& connection, std::string* bits) {
    if (connection.is_array()) {
        std::string expanded;
        for (const auto& bit : connection) {
            std::string one;
            if (!ConstantBits(bit, &one)) return false;
            expanded += one;
        }
        if (expanded.empty()) return false;
        *bits = std::move(expanded);
        return true;
    }
    if (!connection.is_string()) return false;
    const std::string text = connection.get<std::string>();
    if (text == "0" || text == "1" || text == "x" || text == "z") {
        *bits = (text == "z") ? std::string("x") : text;
        return true;
    }
    const auto quote = text.find('\'');
    if (quote == std::string::npos) return false;
    std::string digits = text.substr(quote + 1);
    std::string expanded;
    for (const char digit : digits) {
        if (digit == '0' || digit == '1') expanded.push_back(digit);
        else if (digit == 'x' || digit == 'X') expanded.push_back('x');
        else if (digit == 'z' || digit == 'Z') expanded.push_back('x');
        else return false;
    }
    if (expanded.empty()) return false;
    *bits = std::move(expanded);
    return true;
}

// Yosys writes a folded port into `netnames.<port>.bits`, and that array is
// least-significant bit first. Each entry is either a net id (not folded) or a
// constant such as "0" / "1" / "x" / "z" / "4'1010".
bool PortBits(const nlohmann::json& module, const std::string& port, std::string* bits) {
    nlohmann::json entries;
    const auto netnames = module.find("netnames");
    if (netnames != module.end() && netnames->is_object()) {
        const auto found = netnames->find(port);
        if (found != netnames->end()) entries = found->value("bits", nlohmann::json::array());
    }
    if (entries.is_null() || entries.empty()) {
        const auto connections = module.find("connections");
        if (connections != module.end() && connections->is_object()) {
            const auto found = connections->find(port);
            if (found == connections->end()) return false;
            entries = *found;
        }
    }
    if (!entries.is_array() || entries.empty()) return false;
    std::string least_significant_first;
    for (const auto& entry : entries) {
        std::string chunk;
        if (!ConstantBits(entry, &chunk)) return false;  // still a net id
        std::reverse(chunk.begin(), chunk.end());
        least_significant_first += chunk;
    }
    std::reverse(least_significant_first.begin(), least_significant_first.end());
    *bits = std::move(least_significant_first);
    return true;
}

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    const std::vector<Case> cases = {
        {"unsigned add", sigflow::graph_edit::u2::BinaryOp::add, 4, false, "1011", 4, false, "0011"},
        {"unsigned sub", sigflow::graph_edit::u2::BinaryOp::sub, 4, false, "0011", 4, false, "0101"},
        {"unsigned mul", sigflow::graph_edit::u2::BinaryOp::mul, 4, false, "0011", 4, false, "0101"},
        {"unsigned div", sigflow::graph_edit::u2::BinaryOp::div, 4, false, "1111", 4, false, "0011"},
        {"unsigned mod", sigflow::graph_edit::u2::BinaryOp::mod, 4, false, "1011", 4, false, "0100"},
        {"mixed width add", sigflow::graph_edit::u2::BinaryOp::add, 4, false, "0011", 8, false, "00000101"},
        {"signed add", sigflow::graph_edit::u2::BinaryOp::add, 4, true, "1011", 4, true, "0011"},
        {"signed mul", sigflow::graph_edit::u2::BinaryOp::mul, 4, true, "1101", 4, true, "0011"},
        {"signed plus unsigned", sigflow::graph_edit::u2::BinaryOp::add, 4, true, "1011", 4, false, "0011"},
        {"unsigned plus signed", sigflow::graph_edit::u2::BinaryOp::add, 4, false, "1011", 4, true, "0011"},
        {"signed sub mixed width", sigflow::graph_edit::u2::BinaryOp::sub, 4, true, "1000", 8, true, "00000010"},
        {"bit and", sigflow::graph_edit::u2::BinaryOp::bit_and, 4, false, "1011", 4, false, "0110"},
        {"bit or signed", sigflow::graph_edit::u2::BinaryOp::bit_or, 4, true, "1011", 4, false, "0110"},
        {"bit xor", sigflow::graph_edit::u2::BinaryOp::bit_xor, 4, false, "1011", 4, false, "0110"},
        {"ldiv unsigned", sigflow::graph_edit::u2::BinaryOp::div, 8, false, "11111111", 4, false, "0011"},
        {"unknown add", sigflow::graph_edit::u2::BinaryOp::add, 4, false, "10x1", 4, false, "0001"},
        {"unknown and zero", sigflow::graph_edit::u2::BinaryOp::bit_and, 4, false, "10x1", 4, false, "0100"},
        {"unknown or one", sigflow::graph_edit::u2::BinaryOp::bit_or, 4, false, "10x1", 4, false, "0100"},
        {"shift left", sigflow::graph_edit::u2::BinaryOp::shift_left, 4, false, "1011", 4, false, "0001"},
        {"logical shift right", sigflow::graph_edit::u2::BinaryOp::shift_right, 4, false, "1011", 4, false, "0001"},
        {"arithmetic shift right", sigflow::graph_edit::u2::BinaryOp::arithmetic_shift_right, 4, true, "1011", 4, false, "0001"},
        {"arithmetic shift right positive", sigflow::graph_edit::u2::BinaryOp::arithmetic_shift_right, 4, true, "0101", 4, false, "0001"},
    };

    const fs::path root = fs::temp_directory_path() / "sigflow-u2-yosys-reference";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "rtl", ec);

    std::string rtl = "module u2_ref (\n";
    for (std::size_t index = 0; index < cases.size(); ++index) {
        rtl += "  output [" + std::to_string(kTargetWidth - 1) + ":0] o" + std::to_string(index) +
               (index + 1 == cases.size() ? "\n" : ",\n");
    }
    rtl += ");\n";
    for (std::size_t index = 0; index < cases.size(); ++index) {
        const Case& item = cases[index];
        const std::string tag = std::to_string(index);
        rtl += "  wire " + std::string(item.lhs_signed ? "signed " : "") + "[" +
               std::to_string(item.lhs_width - 1) + ":0] w" + tag + "_l = " +
               Literal(item.lhs_width, item.lhs_signed, item.lhs_bits) + ";\n";
        rtl += "  wire " + std::string(item.rhs_signed ? "signed " : "") + "[" +
               std::to_string(item.rhs_width - 1) + ":0] w" + tag + "_r = " +
               Literal(item.rhs_width, item.rhs_signed, item.rhs_bits) + ";\n";
        rtl += "  assign o" + tag + " = w" + tag + "_l " + OpText(item.op) + " w" + tag + "_r;\n";
    }
    rtl += "endmodule\n";
    Check(Write(root / "rtl/u2_ref.v", rtl), "u2.2/yosys: the reference module is written");

    const fs::path config = root / "project.json";
    const std::string config_text =
        "{\n"
        "  \"schema\": \"sigflow.sgraph-project/1\",\n"
        "  \"files\": [\"rtl/u2_ref.v\"],\n"
        "  \"top\": \"u2_ref\",\n"
        "  \"language\": \"verilog-2005\",\n"
        "  \"device\": \"generic\",\n"
        "  \"libraries\": [\"builtin:yosys\"],\n"
        "  \"primitives\": [\"builtin:generic\"],\n"
        "  \"includes\": [],\n"
        "  \"defines\": [],\n"
        "  \"params\": {},\n"
        "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
        "}\n";
    Check(Write(config, config_text), "u2.2/yosys: the reference project is written");

    ProjectSnapshot snapshot;
    std::string error;
    Check(FreezeProject(config.string(), &snapshot, &error),
          "u2.2/yosys: the reference project freezes, " + error);
    if (snapshot.id.empty()) return u2_test::Summary("u2_yosys_reference_test");

    const auto frontend = BuildFrontendArtifacts(snapshot);
    Check(frontend.ok, "u2.2/yosys: the embedded frontend accepts the reference module, " +
                           frontend.error);
    if (!frontend.ok) return u2_test::Summary("u2_yosys_reference_test");

    nlohmann::json netlist;
    bool parsed = true;
    try {
        netlist = nlohmann::json::parse(frontend.netlist_json);
    } catch (const std::exception& exception) {
        parsed = false;
        std::cout << "  netlist parse failed: " << exception.what() << "\n";
    }
    Check(parsed, "u2.2/yosys: the netlist is JSON");
    const nlohmann::json modules = netlist.value("modules", nlohmann::json::object());
    if (modules.empty()) std::cout << "  netlist has no modules\n";
    for (auto entry = modules.begin(); entry != modules.end(); ++entry) {
        std::cout << "  module: " << entry.key() << "\n";
    }
    nlohmann::json module = nlohmann::json::object();
    for (auto entry = modules.begin(); entry != modules.end(); ++entry) {
        if (entry.value().contains("ports")) {
            module = entry.value();
            break;
        }
    }
    Check(module.contains("netnames"), "u2.2/yosys: the reference module carries its folded nets");

    std::size_t agreed = 0;
    std::size_t unfolded = 0;
    std::size_t mismatched = 0;
    for (std::size_t index = 0; index < cases.size(); ++index) {
        const Case& item = cases[index];
        const std::string port = "o" + std::to_string(index);
        std::string yosys_bits;
        if (!PortBits(module, port, &yosys_bits) || yosys_bits.size() != kTargetWidth) {
            ++unfolded;
            std::cout << "  not folded by the optimiser: " << item.name << "\n";
            continue;
        }
        std::string u2_bits;
        if (!Expected(item.op, item, &u2_bits, &error)) {
            ++mismatched;
            std::cout << "  u2 refused " << item.name << ": " << error << "\n";
            continue;
        }
        if (u2_bits == yosys_bits) {
            ++agreed;
            continue;
        }
        ++mismatched;
        std::cout << "  MISMATCH " << item.name << ": u2=" << u2_bits
                  << " yosys=" << yosys_bits << "\n";
    }
    std::cout << "  cases=" << cases.size() << " agreed=" << agreed
              << " unfolded=" << unfolded << " mismatched=" << mismatched << "\n";
    Check(mismatched == 0, "u2.2/yosys: every folded case agrees with the Yosys optimiser");
    Check(agreed >= cases.size() * 3 / 4,
          "u2.2/yosys: at least three quarters of the corpus actually folds");

    // The unsupported domains stay explicit rather than silently accepted.
    {
        using namespace sigflow::graph_edit::u2;
        DataType real_type;
        real_type.klass = TypeClass::real_number;
        real_type.width = 64;
        DataType result;
        std::string type_error;
        Check(!SelfDeterminedType(BinaryOp::add, real_type, Vector(4, false), &result, &type_error),
              "u2.2/yosys negative: real arithmetic is refused by the type rules");
        DataType string_type;
        string_type.klass = TypeClass::string;
        string_type.width = 8;
        Check(!SelfDeterminedType(BinaryOp::add, string_type, Vector(4, false), &result,
                                  &type_error),
              "u2.2/yosys negative: string arithmetic is refused by the type rules");
    }

    fs::remove_all(root, ec);
    return u2_test::Summary("u2_yosys_reference_test");
}
