#include "graph_edit/u2_types.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace sigflow::graph_edit::u2 {
namespace {

bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

Logic4 Normalize(Logic4 bit) { return bit == Logic4::z ? Logic4::x : bit; }

// Out-of-range reads are an implicit zero extension, not an unknown: Verilog
// extends a narrower operand rather than poisoning the expression.
Logic4 BitOrZero(const LogicValue& value, std::uint32_t index) {
    if (index >= value.Width()) return Logic4::zero;
    return value.bits[value.Width() - 1 - index];
}

bool IsIntegralClass(TypeClass klass) {
    switch (klass) {
        case TypeClass::bit_vector:
        case TypeClass::integer_atom:
        case TypeClass::packed_struct:
        case TypeClass::packed_array:
        case TypeClass::unpacked_array:
        case TypeClass::memory:
            return true;
        case TypeClass::real_number:
        case TypeClass::string:
        case TypeClass::event:
        case TypeClass::unknown:
            return false;
    }
    return false;
}

bool IsArithmeticOp(BinaryOp op) {
    switch (op) {
        case BinaryOp::add:
        case BinaryOp::sub:
        case BinaryOp::mul:
        case BinaryOp::div:
        case BinaryOp::mod:
        case BinaryOp::power:
            return true;
        default:
            return false;
    }
}

bool IsBitwiseOp(BinaryOp op) {
    return op == BinaryOp::bit_and || op == BinaryOp::bit_or || op == BinaryOp::bit_xor ||
           op == BinaryOp::bit_xnor;
}

bool IsShiftOp(BinaryOp op) {
    return op == BinaryOp::shift_left || op == BinaryOp::shift_right ||
           op == BinaryOp::arithmetic_shift_left || op == BinaryOp::arithmetic_shift_right;
}

bool IsComparisonOp(BinaryOp op) {
    switch (op) {
        case BinaryOp::equal:
        case BinaryOp::not_equal:
        case BinaryOp::case_equal:
        case BinaryOp::case_not_equal:
        case BinaryOp::less:
        case BinaryOp::less_equal:
        case BinaryOp::greater:
        case BinaryOp::greater_equal:
            return true;
        default:
            return false;
    }
}

bool IsLogicalOp(BinaryOp op) {
    return op == BinaryOp::logical_and || op == BinaryOp::logical_or ||
           op == BinaryOp::logical_implies;
}

LogicValue AddKnown(const LogicValue& lhs, const LogicValue& rhs, std::uint32_t width) {
    std::vector<Logic4> out(width, Logic4::zero);
    int carry = 0;
    for (std::uint32_t index = 0; index < width; ++index) {
        const int a = BitOrZero(lhs, index) == Logic4::one ? 1 : 0;
        const int b = BitOrZero(rhs, index) == Logic4::one ? 1 : 0;
        const int sum = a + b + carry;
        out[width - 1 - index] = (sum & 1) ? Logic4::one : Logic4::zero;
        carry = (sum >> 1) & 1;
    }
    return LogicValue{std::move(out)};
}

LogicValue ShiftedAdd(const LogicValue& value, std::uint32_t shift, std::uint32_t width) {
    std::vector<Logic4> out(width, Logic4::zero);
    for (std::uint32_t index = 0; index < width; ++index) {
        // Bit `index` (from the LSB) of the result is bit `index - shift` of the
        // input: this is a left shift, truncated to `width`.
        if (index < shift) continue;
        out[width - 1 - index] = BitOrZero(value, index - shift);
    }
    return LogicValue{std::move(out)};
}

bool ParseUnsignedDecimal(const std::string& text, std::uint64_t* value) {
    if (text.empty()) return false;
    std::uint64_t parsed = 0;
    for (const char character : text) {
        if (!std::isdigit(static_cast<unsigned char>(character))) return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(character - '0');
        if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) return false;
        parsed = parsed * 10 + digit;
    }
    *value = parsed;
    return true;
}

LogicValue FromUint64(std::uint64_t value, std::uint32_t width) {
    std::vector<Logic4> bits(width, Logic4::zero);
    for (std::uint32_t index = 0; index < width; ++index) {
        const bool set = index < 64 && ((value >> index) & 1u) != 0;
        bits[width - 1 - index] = set ? Logic4::one : Logic4::zero;
    }
    return LogicValue{std::move(bits)};
}

}  // namespace

// ---------------------------------------------------------------------------
// Four-state values
// ---------------------------------------------------------------------------

const char* Logic4Name(Logic4 bit) noexcept {
    switch (bit) {
        case Logic4::zero: return "0";
        case Logic4::one: return "1";
        case Logic4::x: return "x";
        case Logic4::z: return "z";
    }
    return "x";
}

bool ParseLogic4(char text, Logic4* bit) noexcept {
    if (!bit) return false;
    switch (text) {
        case '0': *bit = Logic4::zero; return true;
        case '1': *bit = Logic4::one; return true;
        case 'x':
        case 'X': *bit = Logic4::x; return true;
        case 'z':
        case 'Z':
        case '?': *bit = Logic4::z; return true;
        default: return false;
    }
}

LogicValue LogicValue::FromBinary(const std::string& text) {
    LogicValue value;
    value.bits.reserve(text.size());
    for (const char character : text) {
        Logic4 bit = Logic4::x;
        if (!ParseLogic4(character, &bit)) {
            throw std::invalid_argument("invalid logic digit in '" + text + "'");
        }
        value.bits.push_back(bit);
    }
    return value;
}

LogicValue LogicValue::Zero(std::uint32_t width) {
    LogicValue value;
    value.bits.assign(width, Logic4::zero);
    return value;
}

LogicValue LogicValue::Unknown(std::uint32_t width) {
    LogicValue value;
    value.bits.assign(width, Logic4::x);
    return value;
}

std::string LogicValue::ToBinary() const {
    std::string text;
    text.reserve(bits.size());
    for (const Logic4 bit : bits) text.push_back(Logic4Name(bit)[0]);
    return text;
}

bool LogicValue::HasUnknown() const {
    for (const Logic4 bit : bits) {
        if (bit != Logic4::zero && bit != Logic4::one) return true;
    }
    return false;
}

Logic4 LogicValue::BitFromLsb(std::uint32_t index) const {
    if (index >= Width()) return Logic4::x;
    return bits[Width() - 1 - index];
}

void LogicValue::SetBitFromLsb(std::uint32_t index, Logic4 bit) {
    if (index >= Width()) return;
    bits[Width() - 1 - index] = bit;
}

LogicValue LogicValue::Slice(std::uint32_t hi, std::uint32_t lo) const {
    if (hi < lo || hi >= Width()) return LogicValue{};
    const std::uint32_t count = hi - lo + 1;
    std::vector<Logic4> out(count, Logic4::zero);
    for (std::uint32_t index = 0; index < count; ++index) {
        out[count - 1 - index] = BitOrZero(*this, lo + index);
    }
    return LogicValue{std::move(out)};
}

LogicValue LogicValue::Resize(std::uint32_t width, Logic4 fill) const {
    if (width == Width()) return *this;
    if (width < Width()) {
        std::vector<Logic4> out(bits.end() - static_cast<std::ptrdiff_t>(width), bits.end());
        return LogicValue{std::move(out)};
    }
    std::vector<Logic4> out(width - Width(), fill);
    out.insert(out.end(), bits.begin(), bits.end());
    return LogicValue{std::move(out)};
}

bool LogicValue::ToUint64(std::uint64_t* value) const {
    if (!value || Width() > 64 || HasUnknown()) return false;
    std::uint64_t parsed = 0;
    for (const Logic4 bit : bits) {
        parsed = (parsed << 1) | (bit == Logic4::one ? 1u : 0u);
    }
    *value = parsed;
    return true;
}

LogicValue BitwiseAnd(const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    std::vector<Logic4> out(width, Logic4::zero);
    for (std::uint32_t index = 0; index < width; ++index) {
        const Logic4 a = Normalize(BitOrZero(lhs, index));
        const Logic4 b = Normalize(BitOrZero(rhs, index));
        Logic4 result = Logic4::x;
        if (a == Logic4::zero || b == Logic4::zero) result = Logic4::zero;
        else if (a == Logic4::one && b == Logic4::one) result = Logic4::one;
        out[width - 1 - index] = result;
    }
    return LogicValue{std::move(out)};
}

LogicValue BitwiseOr(const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    std::vector<Logic4> out(width, Logic4::zero);
    for (std::uint32_t index = 0; index < width; ++index) {
        const Logic4 a = Normalize(BitOrZero(lhs, index));
        const Logic4 b = Normalize(BitOrZero(rhs, index));
        Logic4 result = Logic4::x;
        if (a == Logic4::one || b == Logic4::one) result = Logic4::one;
        else if (a == Logic4::zero && b == Logic4::zero) result = Logic4::zero;
        out[width - 1 - index] = result;
    }
    return LogicValue{std::move(out)};
}

LogicValue BitwiseXor(const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    std::vector<Logic4> out(width, Logic4::zero);
    for (std::uint32_t index = 0; index < width; ++index) {
        const Logic4 a = Normalize(BitOrZero(lhs, index));
        const Logic4 b = Normalize(BitOrZero(rhs, index));
        Logic4 result = Logic4::x;
        if (a != Logic4::x && b != Logic4::x) {
            result = (a != b) ? Logic4::one : Logic4::zero;
        }
        out[width - 1 - index] = result;
    }
    return LogicValue{std::move(out)};
}

LogicValue BitwiseNot(const LogicValue& value) {
    std::vector<Logic4> out(value.bits.size(), Logic4::x);
    for (std::size_t index = 0; index < value.bits.size(); ++index) {
        const Logic4 bit = Normalize(value.bits[index]);
        out[index] = bit == Logic4::zero ? Logic4::one
                    : bit == Logic4::one ? Logic4::zero
                                         : Logic4::x;
    }
    return LogicValue{std::move(out)};
}

LogicValue Add(const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    if (width == 0) return LogicValue{};
    if (lhs.HasUnknown() || rhs.HasUnknown()) return LogicValue::Unknown(width);
    return AddKnown(lhs, rhs, width);
}

LogicValue Subtract(const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    if (width == 0) return LogicValue{};
    if (lhs.HasUnknown() || rhs.HasUnknown()) return LogicValue::Unknown(width);
    const LogicValue minuend = lhs.Resize(width, Logic4::zero);
    const LogicValue inverted = BitwiseNot(rhs.Resize(width, Logic4::zero));
    LogicValue one = LogicValue::Zero(width);
    one.SetBitFromLsb(0, Logic4::one);
    return AddKnown(AddKnown(minuend, inverted, width), one, width);
}

LogicValue Multiply(const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    if (width == 0) return LogicValue{};
    if (lhs.HasUnknown() || rhs.HasUnknown()) return LogicValue::Unknown(width);
    const std::uint32_t product_width = width + width;
    LogicValue product = LogicValue::Zero(product_width);
    for (std::uint32_t index = 0; index < width; ++index) {
        if (BitOrZero(rhs, index) != Logic4::one) continue;
        product = AddKnown(product, ShiftedAdd(lhs, index, product_width), product_width);
    }
    return product.Resize(width, Logic4::zero);
}

LogicValue ReduceAnd(const LogicValue& value) {
    bool unknown = false;
    for (const Logic4 bit : value.bits) {
        const Logic4 normalized = Normalize(bit);
        if (normalized == Logic4::zero) return LogicValue::Zero(1);
        if (normalized != Logic4::one) unknown = true;
    }
    if (value.bits.empty()) return LogicValue::Zero(1);
    return unknown ? LogicValue::Unknown(1) : LogicValue{std::vector<Logic4>{Logic4::one}};
}

LogicValue ReduceOr(const LogicValue& value) {
    bool unknown = false;
    for (const Logic4 bit : value.bits) {
        const Logic4 normalized = Normalize(bit);
        if (normalized == Logic4::one) return LogicValue{std::vector<Logic4>{Logic4::one}};
        if (normalized != Logic4::zero) unknown = true;
    }
    return unknown ? LogicValue::Unknown(1) : LogicValue::Zero(1);
}

LogicValue ReduceXor(const LogicValue& value) {
    bool unknown = false;
    bool parity = false;
    for (const Logic4 bit : value.bits) {
        const Logic4 normalized = Normalize(bit);
        if (normalized == Logic4::one) parity = !parity;
        else if (normalized != Logic4::zero) unknown = true;
    }
    if (unknown) return LogicValue::Unknown(1);
    return parity ? LogicValue{std::vector<Logic4>{Logic4::one}} : LogicValue::Zero(1);
}

namespace {

bool GreaterOrEqualUnsigned(const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    for (std::uint32_t index = width; index-- > 0;) {
        const Logic4 left = BitOrZero(lhs, index);
        const Logic4 right = BitOrZero(rhs, index);
        if (left == right) continue;
        return left == Logic4::one;
    }
    return true;
}

LogicValue LongDivide(const LogicValue& lhs, const LogicValue& rhs, bool keep_remainder,
                      bool* divide_by_zero) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    if (divide_by_zero) *divide_by_zero = false;
    if (width == 0) return LogicValue{};
    if (lhs.HasUnknown() || rhs.HasUnknown()) return LogicValue::Unknown(width);

    bool zero_divisor = true;
    for (std::uint32_t index = 0; index < width; ++index) {
        if (BitOrZero(rhs, index) == Logic4::one) {
            zero_divisor = false;
            break;
        }
    }
    if (zero_divisor) {
        if (divide_by_zero) *divide_by_zero = true;
        return LogicValue::Unknown(width);
    }

    const LogicValue divisor = rhs.Resize(width, Logic4::zero);
    LogicValue remainder = LogicValue::Zero(width);
    std::vector<Logic4> quotient(width, Logic4::zero);
    for (std::uint32_t position = width; position-- > 0;) {
        remainder = ShiftLeft(remainder, 1);
        remainder.SetBitFromLsb(0, BitOrZero(lhs, position));
        if (GreaterOrEqualUnsigned(remainder, divisor)) {
            remainder = Subtract(remainder, divisor);
            quotient[width - 1 - position] = Logic4::one;
        }
    }
    if (keep_remainder) return remainder;
    return LogicValue{std::move(quotient)};
}

}  // namespace

LogicValue Divide(const LogicValue& lhs, const LogicValue& rhs, bool* divide_by_zero) {
    return LongDivide(lhs, rhs, false, divide_by_zero);
}

LogicValue Modulo(const LogicValue& lhs, const LogicValue& rhs, bool* divide_by_zero) {
    return LongDivide(lhs, rhs, true, divide_by_zero);
}

LogicValue Power(const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    if (width == 0) return LogicValue{};
    if (lhs.HasUnknown() || rhs.HasUnknown()) return LogicValue::Unknown(width);
    std::uint64_t exponent = 0;
    if (!rhs.Resize(64, Logic4::zero).ToUint64(&exponent)) return LogicValue::Unknown(width);
    // Refuse a runaway exponent rather than pretending the result is known.
    if (exponent > 4096) return LogicValue::Unknown(width);
    LogicValue result = LogicValue::Zero(width);
    result.SetBitFromLsb(0, Logic4::one);
    const LogicValue base = lhs.Resize(width, Logic4::zero);
    for (std::uint64_t step = 0; step < exponent; ++step) result = Multiply(result, base);
    return result;
}

LogicValue ShiftLeft(const LogicValue& value, std::uint32_t amount) {
    if (value.Empty()) return LogicValue{};
    if (amount >= value.Width()) return LogicValue::Zero(value.Width());
    std::vector<Logic4> out(value.bits.begin() + static_cast<std::ptrdiff_t>(amount),
                            value.bits.end());
    out.insert(out.end(), amount, Logic4::zero);
    return LogicValue{std::move(out)};
}

LogicValue ShiftRightLogical(const LogicValue& value, std::uint32_t amount) {
    if (value.Empty()) return LogicValue{};
    if (amount >= value.Width()) return LogicValue::Zero(value.Width());
    std::vector<Logic4> out(amount, Logic4::zero);
    out.insert(out.end(), value.bits.begin(),
               value.bits.end() - static_cast<std::ptrdiff_t>(amount));
    return LogicValue{std::move(out)};
}

LogicValue ShiftRightArithmetic(const LogicValue& value, std::uint32_t amount) {
    if (value.Empty()) return LogicValue{};
    const Logic4 fill = Normalize(value.bits.front());
    if (amount >= value.Width()) {
        return LogicValue{std::vector<Logic4>(value.Width(), fill)};
    }
    std::vector<Logic4> out(amount, fill);
    out.insert(out.end(), value.bits.begin(),
               value.bits.end() - static_cast<std::ptrdiff_t>(amount));
    return LogicValue{std::move(out)};
}

bool PackElements(const std::vector<LogicValue>& elements, LogicValue* packed,
                  std::string* error) {
    if (!packed) return Fail(error, "no packed output");
    if (elements.empty()) return Fail(error, "cannot pack an empty element list");
    std::vector<Logic4> bits;
    for (const auto& element : elements) {
        if (element.Empty()) return Fail(error, "cannot pack an empty element");
        bits.insert(bits.end(), element.bits.begin(), element.bits.end());
    }
    *packed = LogicValue{std::move(bits)};
    if (error) error->clear();
    return true;
}

bool UnpackElements(const LogicValue& packed, std::uint32_t element_count,
                    std::uint32_t element_width, std::vector<LogicValue>* elements,
                    std::string* error) {
    if (!elements) return Fail(error, "no element output");
    if (element_count == 0) return Fail(error, "an aggregate needs at least one element");
    if (element_width == 0) return Fail(error, "an aggregate element needs a width");
    const std::uint64_t total = static_cast<std::uint64_t>(element_count) * element_width;
    if (total != packed.Width()) {
        return Fail(error, "the packed width does not match the aggregate shape");
    }
    elements->clear();
    elements->reserve(element_count);
    for (std::uint32_t index = 0; index < element_count; ++index) {
        const auto start = packed.bits.begin() + static_cast<std::ptrdiff_t>(index) * element_width;
        elements->push_back(LogicValue{std::vector<Logic4>(
            start, start + static_cast<std::ptrdiff_t>(element_width))});
    }
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

std::uint32_t LogicRange::Width() const {
    const std::int64_t span = msb >= lsb ? msb - lsb : lsb - msb;
    if (span < 0 || span + 1 > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        return 0;
    }
    return static_cast<std::uint32_t>(span + 1);
}

bool LogicRange::IsValid() const { return Width() >= 1; }

const char* TypeClassName(TypeClass klass) noexcept {
    switch (klass) {
        case TypeClass::bit_vector: return "bit_vector";
        case TypeClass::integer_atom: return "integer_atom";
        case TypeClass::packed_struct: return "packed_struct";
        case TypeClass::packed_array: return "packed_array";
        case TypeClass::unpacked_array: return "unpacked_array";
        case TypeClass::memory: return "memory";
        case TypeClass::real_number: return "real_number";
        case TypeClass::string: return "string";
        case TypeClass::event: return "event";
        case TypeClass::unknown: return "unknown";
    }
    return "unknown";
}

bool DataType::IsAggregate() const {
    return klass == TypeClass::packed_struct || klass == TypeClass::packed_array ||
           klass == TypeClass::unpacked_array || klass == TypeClass::memory;
}

std::int64_t DataType::ElementCount() const {
    std::int64_t count = 1;
    for (const auto& dim : unpacked_dims) {
        const std::uint32_t width = dim.Width();
        if (width == 0) return 0;
        count *= static_cast<std::int64_t>(width);
        if (count > (std::int64_t{1} << 40)) return count;
    }
    return count;
}

std::uint32_t DataType::TotalBitWidth() const {
    const std::int64_t count = ElementCount();
    const std::int64_t total = static_cast<std::int64_t>(width) * (count > 0 ? count : 0);
    if (total <= 0) return 0;
    if (total > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        return std::numeric_limits<std::uint32_t>::max();
    }
    return static_cast<std::uint32_t>(total);
}

bool ValidateDataType(const DataType& type, std::string* error) {
    if (type.klass == TypeClass::unknown) return Fail(error, "data type class is unknown");
    if (type.width == 0) return Fail(error, "data type width must be at least one bit");
    for (const auto& dim : type.packed_dims) {
        if (!dim.IsValid()) return Fail(error, "packed dimension has no elements");
    }
    for (const auto& dim : type.unpacked_dims) {
        if (!dim.IsValid()) return Fail(error, "unpacked dimension has no elements");
    }
    if (type.klass == TypeClass::real_number) {
        if (type.is_four_state) return Fail(error, "real numbers are two-state");
        if (type.width != 32 && type.width != 64) {
            return Fail(error, "real number width must be 32 (shortreal) or 64");
        }
        if (!type.unpacked_dims.empty() || !type.packed_dims.empty()) {
            return Fail(error, "real numbers have no packed or unpacked dimensions");
        }
    }
    if (type.klass == TypeClass::memory && type.unpacked_dims.empty()) {
        return Fail(error, "a memory needs at least one unpacked dimension");
    }
    if ((type.klass == TypeClass::string || type.klass == TypeClass::event) &&
        type.IsAggregate()) {
        return Fail(error, "string and event types are not aggregates");
    }
    if (error) error->clear();
    return true;
}

SymbolicWidth SymbolicWidth::Constant(std::uint32_t width) {
    SymbolicWidth result;
    result.kind = Kind::constant;
    result.constant = width;
    return result;
}

SymbolicWidth SymbolicWidth::Parameter(std::string name, ParamDomain domain) {
    SymbolicWidth result;
    result.kind = Kind::parameter;
    result.parameter = std::move(name);
    result.domain = domain;
    return result;
}

bool ResolveWidth(const SymbolicWidth& width, std::uint32_t* resolved, std::string* error) {
    if (!resolved) return Fail(error, "no width output");
    switch (width.kind) {
        case SymbolicWidth::Kind::constant:
            if (width.constant == 0) return Fail(error, "constant width must be at least one bit");
            *resolved = width.constant;
            if (error) error->clear();
            return true;
        case SymbolicWidth::Kind::parameter: {
            if (!width.domain.known) {
                return Fail(error, "parameter '" + width.parameter + "' has no resolved range");
            }
            if (width.domain.minimum != width.domain.maximum) {
                return Fail(error, "parameter '" + width.parameter +
                                       "' has a range, so the width cannot be determined statically");
            }
            if (width.domain.minimum < 1) {
                return Fail(error, "parameter '" + width.parameter + "' resolves to a non-positive width");
            }
            *resolved = static_cast<std::uint32_t>(width.domain.minimum);
            if (error) error->clear();
            return true;
        }
        case SymbolicWidth::Kind::unresolved:
            return Fail(error, "width is unresolved; refusing to guess a parameter value");
    }
    return Fail(error, "unknown width kind");
}

// ---------------------------------------------------------------------------
// Literals
// ---------------------------------------------------------------------------

bool ParseVerilogLiteral(const std::string& text, ParsedLiteral* literal, std::string* error) {
    if (!literal) return Fail(error, "no literal output");
    std::string cleaned;
    cleaned.reserve(text.size());
    for (const char character : text) {
        if (character == '_' || std::isspace(static_cast<unsigned char>(character))) continue;
        cleaned.push_back(character);
    }
    if (cleaned.empty()) return Fail(error, "empty literal");

    std::size_t position = 0;
    std::uint32_t declared = 0;
    bool have_size = false;
    while (position < cleaned.size() &&
           std::isdigit(static_cast<unsigned char>(cleaned[position]))) {
        declared = declared * 10 + static_cast<std::uint32_t>(cleaned[position] - '0');
        if (declared > (1u << 24)) return Fail(error, "literal width is unreasonably large");
        ++position;
        have_size = true;
    }
    if (position >= cleaned.size()) {
        // A bare decimal literal is unsized and 32-bit signed in Verilog.
        if (!have_size) return Fail(error, "literal has no digits");
        std::uint64_t value = 0;
        if (!ParseUnsignedDecimal(cleaned, &value)) {
            return Fail(error, "numeric literal is too large to represent");
        }
        literal->value = FromUint64(value, 32);
        literal->is_signed = true;
        literal->declared_width = 0;
        if (error) error->clear();
        return true;
    }
    if (cleaned[position] != '\'') {
        return Fail(error, "unsupported literal form '" + text + "'");
    }
    ++position;
    bool is_signed_literal = false;
    if (position < cleaned.size() &&
        (cleaned[position] == 's' || cleaned[position] == 'S')) {
        is_signed_literal = true;
        ++position;
    }
    if (position >= cleaned.size()) return Fail(error, "literal has no base");
    const char base = static_cast<char>(std::tolower(static_cast<unsigned char>(cleaned[position])));
    ++position;
    const std::string digits = cleaned.substr(position);

    LogicValue value;
    if (digits.empty()) {
        // SystemVerilog fill literals: '0, '1, 'x, 'z. An unsized fill is one bit
        // wide in a self-determined context.
        if (!have_size) declared = 1;
        if (base == '0') value = LogicValue::Zero(declared);
        else if (base == '1') {
            value = LogicValue::Zero(declared);
            for (std::uint32_t index = 0; index < declared; ++index) {
                value.SetBitFromLsb(index, Logic4::one);
            }
        } else if (base == 'x') value = LogicValue::Unknown(declared);
        else if (base == 'z') value = LogicValue{std::vector<Logic4>(declared, Logic4::z)};
        else return Fail(error, "fill literal uses an unsupported base");
        literal->value = std::move(value);
        literal->is_signed = false;
        literal->declared_width = declared;
        if (error) error->clear();
        return true;
    }

    if (base == 'd') {
        std::uint64_t number = 0;
        if (!ParseUnsignedDecimal(digits, &number)) {
            return Fail(error, "decimal literal '" + digits + "' is not a plain number");
        }
        std::uint32_t needed = 1;
        for (std::uint64_t probe = number; probe > 1; probe >>= 1) ++needed;
        const std::uint32_t width = have_size ? declared : std::max<std::uint32_t>(needed, 32);
        value = FromUint64(number, width);
    } else if (base == 'b' || base == 'o' || base == 'h') {
        std::vector<Logic4> bits;
        const std::uint32_t group = base == 'b' ? 1u : base == 'o' ? 3u : 4u;
        for (const char digit : digits) {
            Logic4 first = Logic4::x;
            if (base == 'b') {
                if (!ParseLogic4(digit, &first)) {
                    return Fail(error, "invalid binary digit in literal");
                }
                bits.push_back(first);
                continue;
            }
            std::uint32_t pattern = 0;
            bool unknown = false;
            Logic4 unknown_value = Logic4::x;
            if (std::isxdigit(static_cast<unsigned char>(digit))) {
                pattern = static_cast<std::uint32_t>(std::stoul(std::string(1, digit), nullptr, 16));
            } else {
                if (!ParseLogic4(digit, &first)) {
                    return Fail(error, "invalid digit in literal");
                }
                unknown = true;
                unknown_value = first;
            }
            for (std::uint32_t bit = group; bit > 0; --bit) {
                if (unknown) bits.push_back(unknown_value);
                else bits.push_back(((pattern >> (bit - 1)) & 1u) ? Logic4::one : Logic4::zero);
            }
        }
        value = LogicValue{std::move(bits)};
    } else {
        return Fail(error, "unsupported literal base");
    }

    if (have_size) {
        const Logic4 fill = is_signed_literal && !value.Empty() ? value.bits.front() : Logic4::zero;
        value = value.Resize(declared, fill);
    }
    literal->value = std::move(value);
    literal->is_signed = is_signed_literal;
    literal->declared_width = have_size ? declared : 0;
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Operator rules
// ---------------------------------------------------------------------------

const char* UnaryOpName(UnaryOp op) noexcept {
    switch (op) {
        case UnaryOp::plus: return "+";
        case UnaryOp::minus: return "-";
        case UnaryOp::bit_not: return "~";
        case UnaryOp::logical_not: return "!";
        case UnaryOp::reduce_and: return "&";
        case UnaryOp::reduce_or: return "|";
        case UnaryOp::reduce_xor: return "^";
        case UnaryOp::reduce_nand: return "~&";
        case UnaryOp::reduce_nor: return "~|";
        case UnaryOp::reduce_xnor: return "~^";
    }
    return "?";
}

const char* BinaryOpName(BinaryOp op) noexcept {
    switch (op) {
        case BinaryOp::add: return "+";
        case BinaryOp::sub: return "-";
        case BinaryOp::mul: return "*";
        case BinaryOp::div: return "/";
        case BinaryOp::mod: return "%";
        case BinaryOp::power: return "**";
        case BinaryOp::bit_and: return "&";
        case BinaryOp::bit_or: return "|";
        case BinaryOp::bit_xor: return "^";
        case BinaryOp::bit_xnor: return "~^";
        case BinaryOp::logical_and: return "&&";
        case BinaryOp::logical_or: return "||";
        case BinaryOp::logical_implies: return "->";
        case BinaryOp::equal: return "==";
        case BinaryOp::not_equal: return "!=";
        case BinaryOp::case_equal: return "===";
        case BinaryOp::case_not_equal: return "!==";
        case BinaryOp::less: return "<";
        case BinaryOp::less_equal: return "<=";
        case BinaryOp::greater: return ">";
        case BinaryOp::greater_equal: return ">=";
        case BinaryOp::shift_left: return "<<";
        case BinaryOp::shift_right: return ">>";
        case BinaryOp::arithmetic_shift_left: return "<<<";
        case BinaryOp::arithmetic_shift_right: return ">>>";
    }
    return "?";
}

bool ParseBinaryOp(const std::string& name, BinaryOp* op) noexcept {
    if (!op) return false;
    for (int index = 0; index <= static_cast<int>(BinaryOp::arithmetic_shift_right); ++index) {
        const auto candidate = static_cast<BinaryOp>(index);
        if (name == BinaryOpName(candidate)) {
            *op = candidate;
            return true;
        }
    }
    return false;
}

bool ParseUnaryOp(const std::string& name, UnaryOp* op) noexcept {
    if (!op) return false;
    for (int index = 0; index <= static_cast<int>(UnaryOp::reduce_xnor); ++index) {
        const auto candidate = static_cast<UnaryOp>(index);
        if (name == UnaryOpName(candidate)) {
            *op = candidate;
            return true;
        }
    }
    return false;
}

bool SelfDeterminedType(UnaryOp op, const DataType& operand, DataType* result,
                        std::string* error) {
    if (!result) return Fail(error, "no type output");
    std::string type_error;
    if (!ValidateDataType(operand, &type_error)) return Fail(error, "operand: " + type_error);

    DataType computed;
    switch (op) {
        case UnaryOp::logical_not:
        case UnaryOp::reduce_and:
        case UnaryOp::reduce_or:
        case UnaryOp::reduce_xor:
        case UnaryOp::reduce_nand:
        case UnaryOp::reduce_nor:
        case UnaryOp::reduce_xnor:
            if (!IsIntegralClass(operand.klass)) {
                return Fail(error, "reduction and logical operators require an integral operand");
            }
            computed.klass = TypeClass::bit_vector;
            computed.width = 1;
            computed.is_signed = false;
            computed.is_four_state = operand.is_four_state;
            break;
        case UnaryOp::plus:
        case UnaryOp::minus:
        case UnaryOp::bit_not:
            if (!IsIntegralClass(operand.klass)) {
                return Fail(error, "arithmetic unary operators require an integral operand");
            }
            computed = operand;
            computed.klass = TypeClass::bit_vector;
            computed.packed_dims.clear();
            computed.unpacked_dims.clear();
            break;
    }
    *result = computed;
    if (error) error->clear();
    return true;
}

bool SelfDeterminedType(BinaryOp op, const DataType& lhs, const DataType& rhs,
                        DataType* result, std::string* error) {
    if (!result) return Fail(error, "no type output");
    std::string type_error;
    if (!ValidateDataType(lhs, &type_error)) return Fail(error, "left operand: " + type_error);
    if (!ValidateDataType(rhs, &type_error)) return Fail(error, "right operand: " + type_error);

    DataType computed;
    if (IsShiftOp(op)) {
        if (!IsIntegralClass(lhs.klass) || !IsIntegralClass(rhs.klass)) {
            return Fail(error, "shift operators require integral operands");
        }
        computed = lhs;
        computed.klass = TypeClass::bit_vector;
        computed.packed_dims.clear();
        computed.unpacked_dims.clear();
        computed.is_four_state = lhs.is_four_state || rhs.is_four_state;
    } else if (IsComparisonOp(op) || IsLogicalOp(op)) {
        if (!IsIntegralClass(lhs.klass) || !IsIntegralClass(rhs.klass)) {
            return Fail(error, "comparison and logical operators require integral operands");
        }
        computed.klass = TypeClass::bit_vector;
        computed.width = 1;
        computed.is_signed = false;
        // === and !== are the only two-state comparisons.
        const bool case_comparison =
            op == BinaryOp::case_equal || op == BinaryOp::case_not_equal;
        computed.is_four_state =
            case_comparison ? false : (lhs.is_four_state || rhs.is_four_state);
    } else if (IsArithmeticOp(op) || IsBitwiseOp(op)) {
        if (!IsIntegralClass(lhs.klass) || !IsIntegralClass(rhs.klass)) {
            return Fail(error, "arithmetic and bitwise operators require integral operands");
        }
        computed.klass = TypeClass::bit_vector;
        computed.width = std::max(lhs.width, rhs.width);
        computed.is_signed = lhs.is_signed && rhs.is_signed;
        computed.is_four_state = lhs.is_four_state || rhs.is_four_state;
    } else {
        return Fail(error, std::string("unsupported binary operator '") + BinaryOpName(op) + "'");
    }
    *result = computed;
    if (error) error->clear();
    return true;
}

bool ContextualOperandType(BinaryOp op, const DataType& lhs, const DataType& rhs,
                           const ExpressionContext& context, DataType* lhs_type,
                           DataType* rhs_type, DataType* result, std::string* error) {
    DataType computed;
    if (!SelfDeterminedType(op, lhs, rhs, &computed, error)) return false;

    DataType left = lhs;
    DataType right = rhs;
    if (IsArithmeticOp(op) || IsBitwiseOp(op)) {
        std::uint32_t width = computed.width;
        if (context.target) {
            std::string type_error;
            if (!ValidateDataType(*context.target, &type_error)) {
                return Fail(error, "assignment target: " + type_error);
            }
            width = std::max(width, context.target->width);
        }
        // Verilog widens *both* operands as one expression: when either operand
        // is unsigned the whole expression is unsigned, so the signed operand is
        // zero extended, not sign extended. Extending each operand by its own
        // signedness would make `4'sb1011 + 4'b0001` widen to 0xFFFB + 1 instead
        // of 0x0B + 1. Cross-checked against the Yosys optimiser in
        // graph-edit-u2_yosys_reference_test.
        left.width = width;
        left.klass = TypeClass::bit_vector;
        left.is_signed = computed.is_signed;
        left.packed_dims.clear();
        left.unpacked_dims.clear();
        right.width = width;
        right.klass = TypeClass::bit_vector;
        right.is_signed = computed.is_signed;
        right.packed_dims.clear();
        right.unpacked_dims.clear();
        computed.width = width;
    }
    if (lhs_type) *lhs_type = left;
    if (rhs_type) *rhs_type = right;
    if (result) *result = computed;
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Assignment conversion
// ---------------------------------------------------------------------------

bool PlanConversion(const DataType& target, const DataType& source, Conversion* plan,
                    std::string* error) {
    if (!plan) return Fail(error, "no conversion output");
    std::string type_error;
    if (!ValidateDataType(target, &type_error)) return Fail(error, "target: " + type_error);
    if (!ValidateDataType(source, &type_error)) return Fail(error, "source: " + type_error);

    if (source.klass == TypeClass::string || source.klass == TypeClass::event) {
        return Fail(error, "a string or event value cannot be assigned to a logic target");
    }
    if (target.klass == TypeClass::string || target.klass == TypeClass::event) {
        return Fail(error, "only a string value may be assigned to a string target");
    }
    if (source.klass == TypeClass::real_number && target.klass != TypeClass::real_number) {
        return Fail(error, "real to integral assignment needs an explicit conversion function");
    }
    const std::int64_t target_elements = target.ElementCount();
    const std::int64_t source_elements = source.ElementCount();
    if (target_elements != source_elements) {
        return Fail(error, "aggregate element count mismatch: " + std::to_string(target_elements) +
                               " target vs " + std::to_string(source_elements) + " source");
    }
    if (target.IsAggregate() != source.IsAggregate() && target_elements > 1) {
        return Fail(error, "aggregate and scalar shapes differ");
    }

    Conversion computed;
    computed.from_width = source.width;
    computed.to_width = target.width;
    if (target.width > source.width) {
        computed.kind = source.is_signed ? Conversion::Kind::sign_extend
                                         : Conversion::Kind::zero_extend;
    } else if (target.width < source.width) {
        computed.kind = Conversion::Kind::truncate;
    } else if (target.is_signed != source.is_signed) {
        computed.kind = Conversion::Kind::rewrap;
    } else {
        computed.kind = Conversion::Kind::none;
    }
    *plan = computed;
    if (error) error->clear();
    return true;
}

bool CanAssign(const DataType& target, const DataType& source, std::string* error) {
    Conversion plan;
    return PlanConversion(target, source, &plan, error);
}

// ---------------------------------------------------------------------------
// Backend value domains
// ---------------------------------------------------------------------------

const std::vector<BackendValueDomain>& BackendValueDomains() {
    static const std::vector<BackendValueDomain> domains = {
        {"yosys-netlist", true, true, false, false, true, false,
         {"unpacked arrays are flattened before the netlist stage",
          "real arithmetic is not modelled",
          "x is preserved in constants but passes may resolve it"}},
        {"rtl-relation", true, true, true, true, true, false,
         {"real arithmetic is not modelled"}},
        {"seir-prototype", false, false, false, false, false, false,
         {"declared Phase 1 subset: fixed width, two-state, unsigned, no memories",
          "four-state and signed values are explicitly out of scope"}},
        {"view-layout", false, false, false, false, false, false,
         {"the layout layer carries geometry only, never logic values"}},
    };
    return domains;
}

const BackendValueDomain* FindBackendDomain(const std::string& backend) {
    for (const auto& domain : BackendValueDomains()) {
        if (domain.backend == backend) return &domain;
    }
    return nullptr;
}

bool CheckValueRepresentable(const std::string& backend, const LogicValue& value,
                             std::string* error) {
    const BackendValueDomain* domain = FindBackendDomain(backend);
    if (!domain) return Fail(error, "unknown backend value domain '" + backend + "'");
    if (backend == "view-layout") {
        return Fail(error, "the layout layer carries no logic values");
    }
    if (value.Width() == 0) return Fail(error, "empty value has no representation");
    if (value.HasUnknown() && !domain->four_state) {
        return Fail(error, "backend '" + backend + "' cannot represent x/z values");
    }
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Codec
// ---------------------------------------------------------------------------

nlohmann::json LogicValueToJson(const LogicValue& value) {
    nlohmann::json document = nlohmann::json::object();
    document["width"] = value.Width();
    document["bits"] = value.ToBinary();
    return document;
}

bool LogicValueFromJson(const nlohmann::json& json, LogicValue* value, std::string* error) {
    if (!value) return Fail(error, "no value output");
    if (!json.is_object()) return Fail(error, "logic value must be a JSON object");
    const auto width = json.find("width");
    if (width == json.end() || !width->is_number_unsigned()) {
        return Fail(error, "logic value must carry an unsigned width");
    }
    const auto bits = json.find("bits");
    if (bits == json.end() || !bits->is_string()) {
        return Fail(error, "logic value must carry a bit string");
    }
    LogicValue parsed;
    try {
        parsed = LogicValue::FromBinary(bits->get<std::string>());
    } catch (const std::exception& exception) {
        return Fail(error, exception.what());
    }
    if (parsed.Width() != width->get<std::uint32_t>()) {
        return Fail(error, "logic value width does not match its bit string");
    }
    *value = std::move(parsed);
    if (error) error->clear();
    return true;
}

nlohmann::json DataTypeToJson(const DataType& type) {
    nlohmann::json document = nlohmann::json::object();
    document["class"] = TypeClassName(type.klass);
    document["width"] = type.width;
    document["signed"] = type.is_signed;
    document["four_state"] = type.is_four_state;
    nlohmann::json packed = nlohmann::json::array();
    for (const auto& dim : type.packed_dims) {
        packed.push_back(nlohmann::json{{"msb", dim.msb}, {"lsb", dim.lsb}});
    }
    nlohmann::json unpacked = nlohmann::json::array();
    for (const auto& dim : type.unpacked_dims) {
        unpacked.push_back(nlohmann::json{{"msb", dim.msb}, {"lsb", dim.lsb}});
    }
    document["packed_dims"] = std::move(packed);
    document["unpacked_dims"] = std::move(unpacked);
    return document;
}

bool DataTypeFromJson(const nlohmann::json& json, DataType* type, std::string* error) {
    if (!type) return Fail(error, "no type output");
    if (!json.is_object()) return Fail(error, "data type must be a JSON object");
    DataType parsed;
    const std::string class_name = json.value("class", std::string{});
    bool class_found = false;
    for (int index = 0; index <= static_cast<int>(TypeClass::unknown); ++index) {
        const auto candidate = static_cast<TypeClass>(index);
        if (class_name == TypeClassName(candidate)) {
            parsed.klass = candidate;
            class_found = true;
            break;
        }
    }
    if (!class_found) return Fail(error, "unknown data type class '" + class_name + "'");
    const auto width = json.find("width");
    if (width == json.end() || !width->is_number_unsigned()) {
        return Fail(error, "data type must carry an unsigned width");
    }
    parsed.width = width->get<std::uint32_t>();
    parsed.is_signed = json.value("signed", false);
    parsed.is_four_state = json.value("four_state", false);
    const auto read_dims = [&](const char* key, std::vector<LogicRange>* dims) -> bool {
        const auto found = json.find(key);
        if (found == json.end()) return true;
        if (!found->is_array()) return Fail(error, std::string(key) + " must be an array");
        for (const auto& entry : *found) {
            if (!entry.is_object()) return Fail(error, std::string(key) + " holds a non-object");
            LogicRange range;
            range.msb = entry.value("msb", 0);
            range.lsb = entry.value("lsb", 0);
            dims->push_back(range);
        }
        return true;
    };
    if (!read_dims("packed_dims", &parsed.packed_dims)) return false;
    if (!read_dims("unpacked_dims", &parsed.unpacked_dims)) return false;
    if (!ValidateDataType(parsed, error)) return false;
    *type = std::move(parsed);
    return true;
}

}  // namespace sigflow::graph_edit::u2
