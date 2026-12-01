#pragma once

// U2.2 -- unified types, values and operator rules.
//
// The upgrade has to answer three questions in one place, for every layer:
//   * how wide is a value and is it signed / four-state / packed / unpacked;
//   * what is the result type of an operator under Verilog's self-determined
//     and context-determined rules;
//   * can a value of type A be represented in type B, and in which backends.
//
// Everything here is a pure function over plain data: no Yosys, no wx, no file
// system. That is what makes the rules independently checkable (U2.6).

#include <cstdint>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::u2 {

// ---------------------------------------------------------------------------
// Four-state values
// ---------------------------------------------------------------------------

enum class Logic4 : std::uint8_t { zero = 0, one = 1, x = 2, z = 3 };

const char* Logic4Name(Logic4 bit) noexcept;
bool ParseLogic4(char text, Logic4* bit) noexcept;

// A bit vector, most significant bit first (index 0 is the MSB), which is the
// order Verilog literals and Yosys constants use.
struct LogicValue {
    std::vector<Logic4> bits;

    static LogicValue FromBinary(const std::string& text);
    static LogicValue Zero(std::uint32_t width);
    static LogicValue Unknown(std::uint32_t width);

    std::uint32_t Width() const { return static_cast<std::uint32_t>(bits.size()); }
    bool Empty() const { return bits.empty(); }
    std::string ToBinary() const;
    bool HasUnknown() const;
    bool IsFullyKnown() const { return !HasUnknown(); }
    // LSB index 0. Returns Logic4::x when out of range.
    Logic4 BitFromLsb(std::uint32_t index) const;
    void SetBitFromLsb(std::uint32_t index, Logic4 bit);
    // Inclusive [hi:lo] slice in MSB-index terms, as in `value[7:4]`.
    LogicValue Slice(std::uint32_t hi, std::uint32_t lo) const;
    // Zero/one/x extension or truncation to `width`.
    LogicValue Resize(std::uint32_t width, Logic4 fill) const;
    bool ToUint64(std::uint64_t* value) const;
};

// Verilog four-state bitwise rules: a zero in an AND (or a one in an OR)
// determines the result even when the other operand is unknown, so a blanket
// "any unknown poisons everything" rule would be wrong.
LogicValue BitwiseAnd(const LogicValue& lhs, const LogicValue& rhs);
LogicValue BitwiseOr(const LogicValue& lhs, const LogicValue& rhs);
LogicValue BitwiseXor(const LogicValue& lhs, const LogicValue& rhs);
LogicValue BitwiseNot(const LogicValue& value);
// Unknown in either operand yields an all-x result at the arithmetic width.
LogicValue Add(const LogicValue& lhs, const LogicValue& rhs);
LogicValue Subtract(const LogicValue& lhs, const LogicValue& rhs);
LogicValue Multiply(const LogicValue& lhs, const LogicValue& rhs);
// Division and modulo are defined only for known operands and a non-zero
// divisor; anything else is all-x, and `divide_by_zero` reports which case it
// was. Power refuses a runaway exponent instead of looping.
LogicValue Divide(const LogicValue& lhs, const LogicValue& rhs,
                  bool* divide_by_zero = nullptr);
LogicValue Modulo(const LogicValue& lhs, const LogicValue& rhs,
                  bool* divide_by_zero = nullptr);
LogicValue Power(const LogicValue& lhs, const LogicValue& rhs);
// A shift keeps the left operand's width. A shift amount at or beyond the width
// fills with zeros (logical) or with the sign (arithmetic).
LogicValue ShiftLeft(const LogicValue& value, std::uint32_t amount);
LogicValue ShiftRightLogical(const LogicValue& value, std::uint32_t amount);
LogicValue ShiftRightArithmetic(const LogicValue& value, std::uint32_t amount);
// Reduction to one bit. Unknown propagation follows Verilog (an unknown input
// makes a reduction unknown unless a determining bit decides it).
LogicValue ReduceAnd(const LogicValue& value);
LogicValue ReduceOr(const LogicValue& value);
LogicValue ReduceXor(const LogicValue& value);

// Aggregates are packed most-significant element first, which is the order a
// Verilog concatenation and an unpacked array both use.
bool PackElements(const std::vector<LogicValue>& elements, LogicValue* packed,
                  std::string* error);
bool UnpackElements(const LogicValue& packed, std::uint32_t element_count,
                    std::uint32_t element_width, std::vector<LogicValue>* elements,
                    std::string* error);

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

struct LogicRange {
    std::int64_t msb = 0;
    std::int64_t lsb = 0;

    std::uint32_t Width() const;
    bool IsDescending() const { return msb >= lsb; }
    bool IsValid() const;
};

enum class TypeClass {
    bit_vector,
    integer_atom,
    packed_struct,
    packed_array,
    unpacked_array,
    memory,
    real_number,
    string,
    event,
    unknown,
};

const char* TypeClassName(TypeClass klass) noexcept;

struct DataType {
    TypeClass klass = TypeClass::unknown;
    // Element width for aggregates, value width otherwise.
    std::uint32_t width = 1;
    bool is_signed = false;
    bool is_four_state = false;
    std::vector<LogicRange> packed_dims;
    std::vector<LogicRange> unpacked_dims;

    bool IsAggregate() const;
    // Product of unpacked dimensions, 1 when there is none.
    std::int64_t ElementCount() const;
    std::uint32_t TotalBitWidth() const;
};

bool ValidateDataType(const DataType& type, std::string* error);

// A width that is either a constant or a parameter with a known domain. An
// unresolved parameter domain must not be guessed: ResolveWidth reports the
// gap instead of inventing a width.
struct ParamDomain {
    bool known = false;
    std::int64_t minimum = 0;
    std::int64_t maximum = 0;
};

struct SymbolicWidth {
    enum class Kind { constant, parameter, unresolved };
    Kind kind = Kind::unresolved;
    std::uint32_t constant = 0;
    std::string parameter;
    ParamDomain domain;

    static SymbolicWidth Constant(std::uint32_t width);
    static SymbolicWidth Parameter(std::string name, ParamDomain domain);
};

bool ResolveWidth(const SymbolicWidth& width, std::uint32_t* resolved, std::string* error);

// ---------------------------------------------------------------------------
// Literals
// ---------------------------------------------------------------------------

struct ParsedLiteral {
    LogicValue value;
    bool is_signed = false;
    std::uint32_t declared_width = 0;  // 0 == unsized
};

// Accepts [size]['s]<base><digits> with base b/o/d/h, unsized literals and
// x/z digits. Unsupported forms are rejected rather than guessed.
bool ParseVerilogLiteral(const std::string& text, ParsedLiteral* literal, std::string* error);

// ---------------------------------------------------------------------------
// Operator rules
// ---------------------------------------------------------------------------

enum class UnaryOp {
    plus,
    minus,
    bit_not,
    logical_not,
    reduce_and,
    reduce_or,
    reduce_xor,
    reduce_nand,
    reduce_nor,
    reduce_xnor,
};

enum class BinaryOp {
    add,
    sub,
    mul,
    div,
    mod,
    power,
    bit_and,
    bit_or,
    bit_xor,
    bit_xnor,
    logical_and,
    logical_or,
    logical_implies,
    equal,
    not_equal,
    case_equal,
    case_not_equal,
    less,
    less_equal,
    greater,
    greater_equal,
    shift_left,
    shift_right,
    arithmetic_shift_left,
    arithmetic_shift_right,
};

const char* UnaryOpName(UnaryOp op) noexcept;
const char* BinaryOpName(BinaryOp op) noexcept;
bool ParseBinaryOp(const std::string& name, BinaryOp* op) noexcept;
bool ParseUnaryOp(const std::string& name, UnaryOp* op) noexcept;

// Self-determined result type, i.e. the type before any assignment context
// widens it.
bool SelfDeterminedType(UnaryOp op, const DataType& operand, DataType* result,
                        std::string* error);
bool SelfDeterminedType(BinaryOp op, const DataType& lhs, const DataType& rhs,
                        DataType* result, std::string* error);

// Context-determined rules: every operand of an arithmetic/bitwise expression
// is extended to the widest operand *and* to the assignment target width.
struct ExpressionContext {
    const DataType* target = nullptr;  // may be null: self-determined context
};

bool ContextualOperandType(BinaryOp op, const DataType& lhs, const DataType& rhs,
                           const ExpressionContext& context, DataType* lhs_type,
                           DataType* rhs_type, DataType* result, std::string* error);

// ---------------------------------------------------------------------------
// Assignment conversion
// ---------------------------------------------------------------------------

struct Conversion {
    enum class Kind { none, zero_extend, sign_extend, truncate, rewrap };
    Kind kind = Kind::none;
    std::uint32_t from_width = 0;
    std::uint32_t to_width = 0;
};

// Plans the width/sign conversion an assignment needs. A plan is only produced
// when the conversion is well defined; real-to-integral, string-to-integral and
// aggregate-to-scalar assignments are refused with a reason.
bool PlanConversion(const DataType& target, const DataType& source, Conversion* plan,
                    std::string* error);
bool CanAssign(const DataType& target, const DataType& source, std::string* error);

// ---------------------------------------------------------------------------
// Backend value domains
// ---------------------------------------------------------------------------

struct BackendValueDomain {
    std::string backend;
    bool four_state;         // discrete x/z representable
    bool signed_arithmetic;  // signed operators modelled, not reinterpreted
    bool packed_arrays;
    bool unpacked_arrays;
    bool memories;
    bool real_numbers;
    std::vector<std::string> limits;
};

const std::vector<BackendValueDomain>& BackendValueDomains();
const BackendValueDomain* FindBackendDomain(const std::string& backend);
// Refuses to claim a value a backend cannot carry: the layout backend carries no
// logic values at all, and an unknown backend is an error, not "assume good".
bool CheckValueRepresentable(const std::string& backend, const LogicValue& value,
                             std::string* error);

// ---------------------------------------------------------------------------
// Codec
// ---------------------------------------------------------------------------

nlohmann::json LogicValueToJson(const LogicValue& value);
bool LogicValueFromJson(const nlohmann::json& json, LogicValue* value, std::string* error);
nlohmann::json DataTypeToJson(const DataType& type);
bool DataTypeFromJson(const nlohmann::json& json, DataType* type, std::string* error);

}  // namespace sigflow::graph_edit::u2
