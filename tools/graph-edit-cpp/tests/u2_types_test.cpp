// U2.2 runtime acceptance: logic values, types, literals, operator rules,
// assignment conversion and backend value domains.
//
// Run: graph-edit-u2-types-test   (exit code 0 == all checks pass)

#include <string>
#include <vector>

#include "graph_edit/u2_types.h"
#include "u2_test_support.h"

namespace {

using namespace sigflow::graph_edit::u2;
using u2_test::Check;
using u2_test::CheckFails;

DataType Vector(std::uint32_t width, bool is_signed = false, bool is_four_state = true) {
    DataType type;
    type.klass = TypeClass::bit_vector;
    type.width = width;
    type.is_signed = is_signed;
    type.is_four_state = is_four_state;
    return type;
}

std::string Bits(const LogicValue& value) { return value.ToBinary(); }

void CheckValues() {
    Check(Bits(LogicValue::FromBinary("1010")) == "1010", "u2.2: binary round trip");
    Check(Bits(LogicValue::Zero(3)) == "000", "u2.2: zero value has the requested width");
    Check(Bits(LogicValue::Unknown(3)) == "xxx", "u2.2: unknown value is all x");
    Check(LogicValue::FromBinary("10x1").HasUnknown(), "u2.2: x is reported as unknown");
    Check(!LogicValue::FromBinary("1011").HasUnknown(), "u2.2: a known value reports no unknown");
    Check(Bits(LogicValue::FromBinary("10110").Slice(3, 1)) == "011",
          "u2.2: an inclusive bit slice keeps the declared order");
    Check(Bits(LogicValue::FromBinary("1010").Resize(2, Logic4::zero)) == "10",
          "u2.2: truncation drops the most significant bits");
    Check(Bits(LogicValue::FromBinary("1010").Resize(6, Logic4::zero)) == "001010",
          "u2.2: zero extension widens on the left");

    std::uint64_t number = 0;
    Check(!LogicValue::FromBinary("10x1").ToUint64(&number),
          "u2.2 negative: an unknown value does not convert to an integer");
    Check(LogicValue::FromBinary("0101").ToUint64(&number) && number == 5,
          "u2.2: a known value converts to its integer");
}

void CheckFourStateOperators() {
    Check(Bits(BitwiseAnd(LogicValue::FromBinary("1x"), LogicValue::FromBinary("01"))) == "0x",
          "u2.2: AND with a zero is determined even when the other bit is unknown");
    Check(Bits(BitwiseOr(LogicValue::FromBinary("1x"), LogicValue::FromBinary("01"))) == "11",
          "u2.2: OR with a one is determined even when the other bit is unknown");
    Check(Bits(BitwiseXor(LogicValue::FromBinary("1x"), LogicValue::FromBinary("01"))) == "1x",
          "u2.2: XOR with an unknown bit is unknown");
    Check(Bits(BitwiseNot(LogicValue::FromBinary("10z"))) == "01x",
          "u2.2: NOT maps z to x");
    Check(Bits(ReduceAnd(LogicValue::FromBinary("11"))) == "1", "u2.2: reduction AND of all ones");
    Check(Bits(ReduceAnd(LogicValue::FromBinary("10"))) == "0",
          "u2.2: a zero determines reduction AND");
    Check(Bits(ReduceAnd(LogicValue::FromBinary("xx"))) == "x",
          "u2.2: reduction AND of unknowns is unknown");
    Check(Bits(ReduceOr(LogicValue::FromBinary("x1"))) == "1",
          "u2.2: a one determines reduction OR");
    Check(Bits(ReduceOr(LogicValue::FromBinary("00"))) == "0", "u2.2: reduction OR of zeros");
    Check(Bits(ReduceXor(LogicValue::FromBinary("1x"))) == "x",
          "u2.2: reduction XOR with an unknown is unknown");

    Check(Bits(Add(LogicValue::FromBinary("0011"), LogicValue::FromBinary("0101"))) == "1000",
          "u2.2: four bit addition");
    Check(Bits(Subtract(LogicValue::FromBinary("0101"), LogicValue::FromBinary("0011"))) == "0010",
          "u2.2: four bit subtraction");
    Check(Bits(Multiply(LogicValue::FromBinary("0011"), LogicValue::FromBinary("0011"))) == "1001",
          "u2.2: four bit multiplication keeps the operand width");
    Check(Bits(Add(LogicValue::FromBinary("0011"), LogicValue::FromBinary("0001"))) == "0100",
          "u2.2: four bit addition without carry out");
    Check(Bits(Add(LogicValue::FromBinary("0011"), LogicValue::FromBinary("01"))) == "0100",
          "u2.2: a narrower operand is zero extended before addition");
    Check(Bits(Add(LogicValue::FromBinary("1111"), LogicValue::FromBinary("01"))) == "0000",
          "u2.2: addition keeps the widest operand width instead of widening");
    Check(Bits(Add(LogicValue::FromBinary("0x01"), LogicValue::FromBinary("0001"))) == "xxxx",
          "u2.2: arithmetic with an unknown operand is unknown");
}

void CheckLiterals() {
    ParsedLiteral literal;
    std::string error;
    Check(ParseVerilogLiteral("4'hf", &literal, &error) && Bits(literal.value) == "1111" &&
              !literal.is_signed && literal.declared_width == 4,
          "u2.2: sized hex literal");
    Check(ParseVerilogLiteral("8'sh8", &literal, &error) && literal.is_signed &&
              Bits(literal.value) == "11111000",
          "u2.2: a signed sized literal sign extends its own value");
    Check(ParseVerilogLiteral("4'b10x1", &literal, &error) && Bits(literal.value) == "10x1",
          "u2.2: a binary literal keeps x digits");
    Check(ParseVerilogLiteral("'b101", &literal, &error) && Bits(literal.value) == "101" &&
              literal.declared_width == 0,
          "u2.2: an unsized binary literal keeps its digits");
    Check(ParseVerilogLiteral("12", &literal, &error) && literal.value.Width() == 32 &&
              literal.is_signed,
          "u2.2: a bare decimal literal is 32 bit and signed");
    Check(ParseVerilogLiteral("'0", &literal, &error) && Bits(literal.value) == "0",
          "u2.2: a fill literal defaults to one bit when unsized");
    Check(ParseVerilogLiteral("4'0", &literal, &error) && Bits(literal.value) == "0000",
          "u2.2: a sized fill literal");
    CheckFails(ParseVerilogLiteral("4'd3x", &literal, &error),
               "u2.2 negative: a malformed decimal literal is rejected");
    CheckFails(ParseVerilogLiteral("4'q3", &literal, &error),
               "u2.2 negative: an unsupported base is rejected");
    CheckFails(ParseVerilogLiteral("", &literal, &error),
               "u2.2 negative: an empty literal is rejected");
}

void CheckOperatorRules() {
    DataType result;
    std::string error;
    Check(SelfDeterminedType(BinaryOp::add, Vector(4), Vector(8, true), &result, &error) &&
              result.width == 8 && !result.is_signed,
          "u2.2: addition width is the widest operand and signing needs both signed");
    Check(SelfDeterminedType(BinaryOp::add, Vector(4, true), Vector(8, true), &result, &error) &&
              result.width == 8 && result.is_signed,
          "u2.2: addition of two signed operands is signed");
    Check(SelfDeterminedType(BinaryOp::equal, Vector(4), Vector(4), &result, &error) &&
              result.width == 1 && !result.is_signed,
          "u2.2: a comparison yields one unsigned bit");
    Check(SelfDeterminedType(BinaryOp::case_equal, Vector(4, false, true), Vector(4, false, true),
                             &result, &error) &&
              !result.is_four_state,
          "u2.2: a case comparison is two state even on four-state operands");
    Check(SelfDeterminedType(BinaryOp::shift_left, Vector(4, true), Vector(16), &result, &error) &&
              result.width == 4 && result.is_signed,
          "u2.2: a shift takes the left operand's width and signing");

    DataType operand;
    Check(SelfDeterminedType(UnaryOp::reduce_and, Vector(7), &operand, &error) &&
              operand.width == 1,
          "u2.2: a reduction yields one bit");
    Check(SelfDeterminedType(UnaryOp::bit_not, Vector(6, true), &operand, &error) &&
              operand.width == 6 && operand.is_signed,
          "u2.2: bitwise NOT keeps width and signing");

    DataType target = Vector(12);
    ExpressionContext context;
    context.target = &target;
    DataType left;
    DataType right;
    DataType widened;
    Check(ContextualOperandType(BinaryOp::add, Vector(4), Vector(8, true), context, &left, &right,
                                &widened, &error) &&
              widened.width == 12 && left.width == 12 && right.width == 12,
          "u2.2: the assignment context widens every operand to the target width");
    Check(left.is_signed == false && right.is_signed == false,
          "u2.2: a mixed signedness expression widens both operands as unsigned");
    DataType signed_target = Vector(8, true);
    ExpressionContext signed_context;
    signed_context.target = &signed_target;
    Check(ContextualOperandType(BinaryOp::add, Vector(4, true), Vector(4, true), signed_context,
                                &left, &right, &widened, &error) &&
              left.is_signed && right.is_signed && widened.is_signed,
          "u2.2: two signed operands keep sign extension");
    Check(ContextualOperandType(BinaryOp::add, Vector(4, true), Vector(4, false), signed_context,
                                &left, &right, &widened, &error) &&
              !left.is_signed && !right.is_signed && !widened.is_signed,
          "u2.2: one unsigned operand makes the whole expression unsigned");

    ExpressionContext self_determined;
    Check(ContextualOperandType(BinaryOp::equal, Vector(4), Vector(4), self_determined, &left,
                                &right, &widened, &error) &&
              left.width == 4 && widened.width == 1,
          "u2.2: a comparison is not widened by the assignment context");

    CheckFails(SelfDeterminedType(BinaryOp::add, Vector(4), DataType{},
                                  &result, &error),
               "u2.2 negative: an unknown operand type is rejected");
    DataType real_type;
    real_type.klass = TypeClass::real_number;
    real_type.width = 64;
    CheckFails(SelfDeterminedType(BinaryOp::add, real_type, Vector(4), &result, &error),
               "u2.2 negative: real arithmetic is refused rather than guessed");
}

void CheckArithmeticAndAggregates() {
    Check(Bits(Divide(LogicValue::FromBinary("1000"), LogicValue::FromBinary("0010"))) == "0100",
          "u2.2: eight divided by two");
    Check(Bits(Modulo(LogicValue::FromBinary("1001"), LogicValue::FromBinary("0100"))) == "0001",
          "u2.2: nine modulo four");
    bool divide_by_zero = false;
    Check(Bits(Divide(LogicValue::FromBinary("1000"), LogicValue::FromBinary("0000"),
                      &divide_by_zero)) == "xxxx" &&
              divide_by_zero,
          "u2.2 negative: division by zero is unknown and reported");
    divide_by_zero = false;
    Check(Bits(Modulo(LogicValue::FromBinary("1000"), LogicValue::FromBinary("0000"),
                      &divide_by_zero)) == "xxxx" &&
              divide_by_zero,
          "u2.2 negative: modulo by zero is unknown and reported");
    Check(Bits(Divide(LogicValue::FromBinary("1000"), LogicValue::FromBinary("00x0"))) == "xxxx",
          "u2.2 negative: division with an unknown operand is unknown");

    Check(Bits(Power(LogicValue::FromBinary("0010"), LogicValue::FromBinary("0011"))) ==
              "1000",
          "u2.2: two to the third fits the operand width");
    Check(Bits(Power(LogicValue::FromBinary("0010"), LogicValue::FromBinary("00x1"))) ==
              "xxxx",
          "u2.2 negative: an unknown exponent is unknown");

    Check(Bits(ShiftLeft(LogicValue::FromBinary("1001"), 1)) == "0010",
          "u2.2: a left shift drops the most significant bit");
    Check(Bits(ShiftLeft(LogicValue::FromBinary("1001"), 4)) == "0000",
          "u2.2: a shift beyond the width fills with zeros");
    Check(Bits(ShiftRightLogical(LogicValue::FromBinary("1001"), 1)) == "0100",
          "u2.2: a logical right shift fills with zero");
    Check(Bits(ShiftRightArithmetic(LogicValue::FromBinary("1001"), 1)) == "1100",
          "u2.2: an arithmetic right shift replicates the sign bit");
    Check(Bits(ShiftRightArithmetic(LogicValue::FromBinary("0101"), 1)) == "0010",
          "u2.2: an arithmetic right shift of a positive value fills with zero");

    LogicValue packed;
    std::string error;
    Check(PackElements({LogicValue::FromBinary("01"), LogicValue::FromBinary("10")}, &packed,
                       &error) &&
              Bits(packed) == "0110",
          "u2.2: packing two elements concatenates them most significant first");
    std::vector<LogicValue> elements;
    Check(UnpackElements(packed, 2, 2, &elements, &error) && elements.size() == 2 &&
              Bits(elements[0]) == "01" && Bits(elements[1]) == "10",
          "u2.2: unpacking restores the element order");
    CheckFails(UnpackElements(packed, 3, 2, &elements, &error),
               "u2.2 negative: unpacking with the wrong element count is refused");
    CheckFails(PackElements({}, &packed, &error),
               "u2.2 negative: packing no elements is refused");
}

void CheckConversionAndWidths() {
    Conversion plan;
    std::string error;
    Check(PlanConversion(Vector(8), Vector(4), &plan, &error) &&
              plan.kind == Conversion::Kind::zero_extend,
          "u2.2: widening an unsigned value is a zero extension");
    Check(PlanConversion(Vector(8), Vector(4, true), &plan, &error) &&
              plan.kind == Conversion::Kind::sign_extend,
          "u2.2: widening a signed value is a sign extension");
    Check(PlanConversion(Vector(4), Vector(8), &plan, &error) &&
              plan.kind == Conversion::Kind::truncate,
          "u2.2: narrowing is a truncation");
    Check(PlanConversion(Vector(4, true), Vector(4, false), &plan, &error) &&
              plan.kind == Conversion::Kind::rewrap,
          "u2.2: a signedness change at equal width is a reinterpretation");

    DataType memory;
    memory.klass = TypeClass::memory;
    memory.width = 8;
    memory.unpacked_dims = {LogicRange{0, 3}};
    Check(ValidateDataType(memory, &error), "u2.2: a memory with an unpacked dimension is valid");
    DataType broken_memory = memory;
    broken_memory.unpacked_dims.clear();
    CheckFails(ValidateDataType(broken_memory, &error),
               "u2.2 negative: a memory without a dimension is rejected");
    DataType real_type;
    real_type.klass = TypeClass::real_number;
    real_type.width = 64;
    real_type.is_four_state = true;
    CheckFails(ValidateDataType(real_type, &error),
               "u2.2 negative: a four-state real is rejected");

    std::uint32_t width = 0;
    Check(ResolveWidth(SymbolicWidth::Constant(17), &width, &error) && width == 17,
          "u2.2: a constant width resolves");
    ParamDomain fixed;
    fixed.known = true;
    fixed.minimum = 8;
    fixed.maximum = 8;
    Check(ResolveWidth(SymbolicWidth::Parameter("W", fixed), &width, &error) && width == 8,
          "u2.2: a parameter with a single known value resolves");
    ParamDomain ranged;
    ranged.known = true;
    ranged.minimum = 4;
    ranged.maximum = 16;
    CheckFails(ResolveWidth(SymbolicWidth::Parameter("W", ranged), &width, &error),
               "u2.2 negative: a ranged parameter is not guessed");
    SymbolicWidth unresolved;
    CheckFails(ResolveWidth(unresolved, &width, &error),
               "u2.2 negative: an unresolved width is not guessed");

    Check(LogicRange{7, 0}.Width() == 8, "u2.2: a descending range has its natural width");
    Check(LogicRange{0, 7}.Width() == 8, "u2.2: an ascending range has the same width");
}

void CheckBackendDomains() {
    std::string error;
    Check(FindBackendDomain("yosys-netlist") != nullptr, "u2.2: the netlist domain is declared");
    Check(FindBackendDomain("nonexistent") == nullptr,
          "u2.2 negative: an unknown backend has no domain");

    const BackendValueDomain* legacy = FindBackendDomain("seir-prototype");
    Check(legacy != nullptr && !legacy->four_state && !legacy->signed_arithmetic,
          "u2.2: the seir prototype domain is declared as two-state and unsigned");

    Check(CheckValueRepresentable("rtl-relation", LogicValue::FromBinary("10x1"), &error),
          "u2.2: the relation backend carries four-state values");
    CheckFails(CheckValueRepresentable("seir-prototype", LogicValue::FromBinary("10x1"), &error),
               "u2.2 negative: the prototype backend cannot carry x");
    CheckFails(CheckValueRepresentable("view-layout", LogicValue::FromBinary("10"), &error),
               "u2.2 negative: the layout backend carries no logic values");
    CheckFails(CheckValueRepresentable("unknown-backend", LogicValue::FromBinary("10"), &error),
               "u2.2 negative: an unknown backend is refused");

    nlohmann::json encoded = DataTypeToJson(Vector(8, true, false));
    DataType decoded;
    Check(DataTypeFromJson(encoded, &decoded, &error) && decoded.width == 8 && decoded.is_signed,
          "u2.2: data type JSON round trip");
    nlohmann::json bad = encoded;
    bad["width"] = 0;
    CheckFails(DataTypeFromJson(bad, &decoded, &error),
               "u2.2 negative: a zero width data type is rejected on decode");
    nlohmann::json value_json = LogicValueToJson(LogicValue::FromBinary("10x1"));
    LogicValue value;
    Check(LogicValueFromJson(value_json, &value, &error) && Bits(value) == "10x1",
          "u2.2: logic value JSON round trip");
    nlohmann::json mismatched = value_json;
    mismatched["width"] = 9;
    CheckFails(LogicValueFromJson(mismatched, &value, &error),
               "u2.2 negative: a value whose width disagrees with its bits is rejected");
}

}  // namespace

int main() {
    CheckValues();
    CheckFourStateOperators();
    CheckLiterals();
    CheckOperatorRules();
    CheckArithmeticAndAggregates();
    CheckConversionAndWidths();
    CheckBackendDomains();
    return u2_test::Summary("u2_types_test");
}
