#include "graph_edit/u2_invariants.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

#include "graph_edit/u2_store.h"

namespace sigflow::graph_edit::u2 {
namespace {

bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

const nlohmann::json* LayerIdentities(const LayeredIrBundle& bundle, IrLayer layer) {
    const LayerEnvelope* envelope = bundle.Find(layer);
    if (!envelope) return nullptr;
    const auto found = envelope->body.find(LayerIdentityKey(layer));
    if (found == envelope->body.end() || !found->is_array()) return nullptr;
    return &(*found);
}

std::vector<IrLayer> FindObjectLayers(const LayeredIrBundle& bundle, const std::string& id) {
    std::vector<IrLayer> layers;
    if (id.empty()) return layers;
    for (const IrLayer layer : AllLayers()) {
        const nlohmann::json* identities = LayerIdentities(bundle, layer);
        if (!identities) continue;
        for (const auto& entry : *identities) {
            if (!entry.is_object()) continue;
            if (entry.value("id", std::string{}) != id) continue;
            layers.push_back(layer);
            break;
        }
    }
    return layers;
}

void AddViolation(InvariantReport* report, std::string code, std::string message,
                  std::vector<std::string> ids) {
    InvariantViolation violation;
    violation.code = std::move(code);
    violation.message = std::move(message);
    violation.object_ids = std::move(ids);
    report->violations.push_back(std::move(violation));
}

void CheckBehaviour(const InvariantOptions& options, InvariantReport* report) {
    if (options.processes.empty() && options.storage.empty()) return;
    std::vector<BehaviorViolation> violations;
    std::string error;
    if (!ValidateBehavior(options.processes, options.storage, &violations, &error)) {
        AddViolation(report, "behavior-unchecked", error, {});
        return;
    }
    for (auto& violation : violations) {
        AddViolation(report, "behavior-" + violation.code, violation.message,
                     std::move(violation.object_ids));
    }
}

void CheckIdentities(const LayeredIrBundle& bundle, const InvariantOptions& options,
                     InvariantReport* report) {
    for (const auto& identity : options.identities) {
        std::string identity_error;
        if (!ValidateObjectIdentity(identity, &identity_error)) {
            AddViolation(report, "identity-invalid", identity_error, {identity.stable_id});
            continue;
        }
        const std::vector<IrLayer> layers = FindObjectLayers(bundle, identity.stable_id);
        if (layers.empty()) {
            AddViolation(report, "identity-not-found",
                         "object '" + identity.stable_id + "' is not visible in any layer",
                         {identity.stable_id});
            continue;
        }
        if (layers.size() > 1) {
            AddViolation(report, "identity-ambiguous-owner",
                         "object '" + identity.stable_id + "' appears in more than one layer",
                         {identity.stable_id});
        }
    }
}

void CheckReferences(const LayeredIrBundle& bundle, const InvariantOptions& options,
                     InvariantReport* report) {
    for (const auto& ref : options.references) {
        std::string ref_error;
        if (!ValidateObjectRef(ref, &ref_error)) {
            AddViolation(report, "reference-invalid", ref_error, {ref.stable_id});
            continue;
        }
        if (ref.snapshot_id != bundle.snapshot_id) {
            AddViolation(report, "reference-stale",
                         "reference names snapshot '" + ref.snapshot_id + "'", {ref.stable_id});
            continue;
        }
        if (ref.config_digest != bundle.config_digest) {
            AddViolation(report, "reference-stale",
                         "reference names a different configuration", {ref.stable_id});
            continue;
        }
        if (FindObjectLayers(bundle, ref.stable_id).empty()) {
            AddViolation(report, "reference-object-missing",
                         "referenced object '" + ref.stable_id + "' left the bundle",
                         {ref.stable_id});
        }
    }
}

void CheckCrossLayerReferences(const LayeredIrBundle& bundle, InvariantReport* report) {
    const nlohmann::json* edges = LayerIdentities(bundle, IrLayer::relation);
    if (!edges) return;
    for (const auto& edge : *edges) {
        if (!edge.is_object()) continue;
        const std::string from = edge.value("from", std::string{});
        const std::string to = edge.value("to", std::string{});
        const std::string edge_id = edge.value("id", std::string{});
        if (from.empty() || to.empty()) {
            AddViolation(report, "relation-edge-incomplete",
                         "relation edge '" + edge_id + "' lacks an endpoint", {edge_id});
            continue;
        }
        if (FindObjectLayers(bundle, from).empty()) {
            AddViolation(report, "cross-layer-reference-missing",
                         "relation edge '" + edge_id + "' starts at unknown object '" + from + "'",
                         {edge_id, from});
        }
        if (FindObjectLayers(bundle, to).empty()) {
            AddViolation(report, "cross-layer-reference-missing",
                         "relation edge '" + edge_id + "' ends at unknown object '" + to + "'",
                         {edge_id, to});
        }
    }
}

void CheckNameConflicts(const LayeredIrBundle& bundle, InvariantReport* report) {
    for (const IrLayer layer : AllLayers()) {
        const nlohmann::json* identities = LayerIdentities(bundle, layer);
        if (!identities) continue;
        // A name only has to be unique inside its scope *and* its kind. Two
        // modules may each declare a port `a`, and a Verilog port `a` is also
        // the net `a`, so a port and a net may share a name while two instances
        // or two nets in one definition may not.
        std::map<std::tuple<std::string, std::string, std::string>, int> names;
        for (const auto& entry : *identities) {
            if (!entry.is_object()) continue;
            const std::string name = entry.value("name", std::string{});
            if (name.empty()) continue;
            const std::string scope = entry.value("definition", std::string{});
            const std::string kind = entry.value("kind", std::string{});
            ++names[{scope, kind, name}];
        }
        for (const auto& entry : names) {
            if (entry.second <= 1) continue;
            const std::string& scope = std::get<0>(entry.first);
            const std::string& kind = std::get<1>(entry.first);
            const std::string& name = std::get<2>(entry.first);
            std::string message = "name '" + name + "' is declared " +
                                  std::to_string(entry.second) + " times";
            if (!kind.empty()) message += " for kind '" + kind + "'";
            if (!scope.empty()) message += " in definition '" + scope + "'";
            message += std::string(" in layer '") + LayerName(layer) + "'";
            AddViolation(report, "name-conflict", std::move(message), {});
        }
    }
}

void CheckBitSliceOverlap(const InvariantOptions& options, InvariantReport* report) {
    struct Slice {
        std::string parent;
        std::int64_t hi = 0;
        std::int64_t lo = 0;
        std::string id;
    };
    std::vector<Slice> slices;
    for (const auto& identity : options.identities) {
        if (identity.kind != ObjectKind::bit_range) continue;
        if (identity.bit_range.is_null() || !identity.bit_range.is_array() ||
            identity.bit_range.size() != 2) {
            continue;
        }
        Slice slice;
        slice.parent = identity.definition_id;
        slice.hi = identity.bit_range[0].get<std::int64_t>();
        slice.lo = identity.bit_range[1].get<std::int64_t>();
        slice.id = identity.stable_id;
        slices.push_back(std::move(slice));
    }
    for (std::size_t lhs = 0; lhs < slices.size(); ++lhs) {
        for (std::size_t rhs = lhs + 1; rhs < slices.size(); ++rhs) {
            if (slices[lhs].parent != slices[rhs].parent) continue;
            const std::int64_t low = std::max(std::min(slices[lhs].hi, slices[lhs].lo),
                                              std::min(slices[rhs].hi, slices[rhs].lo));
            const std::int64_t high = std::min(std::max(slices[lhs].hi, slices[lhs].lo),
                                               std::max(slices[rhs].hi, slices[rhs].lo));
            if (low > high) continue;
            AddViolation(report, "bit-slice-overlap",
                         "two slices of '" + slices[lhs].parent + "' overlap on bits",
                         {slices[lhs].id, slices[rhs].id});
        }
    }
}

// --- independent evaluation helpers ---------------------------------------

// The independent path deliberately does not use the LogicValue primitives.
int DigitAt(const LogicValue& value, std::uint32_t index) {
    if (index >= value.Width()) return 0;
    const Logic4 bit = value.bits[value.Width() - 1 - index];
    if (bit == Logic4::zero) return 0;
    if (bit == Logic4::one) return 1;
    return -1;
}

LogicValue FromDigits(const std::vector<int>& digits) {
    std::vector<Logic4> bits;
    bits.reserve(digits.size());
    for (const int digit : digits) {
        bits.push_back(digit == 0 ? Logic4::zero : digit == 1 ? Logic4::one : Logic4::x);
    }
    return LogicValue{std::move(bits)};
}

bool AllKnown(const std::vector<int>& digits) {
    for (const int digit : digits) {
        if (digit < 0) return false;
    }
    return true;
}

std::uint64_t ToMachine(const std::vector<int>& digits) {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < digits.size(); ++index) {
        value = (value << 1) | (digits[index] == 1 ? 1u : 0u);
    }
    return value;
}

std::vector<int> FromMachine(std::uint64_t value, std::uint32_t width) {
    std::vector<int> digits(width, 0);
    for (std::uint32_t index = 0; index < width; ++index) {
        digits[width - 1 - index] = static_cast<int>((value >> index) & 1u);
    }
    return digits;
}

std::string ToText(const LogicValue& value) { return value.ToBinary(); }

}  // namespace

nlohmann::json InvariantReport::ToJson() const {
    nlohmann::json violations = nlohmann::json::array();
    for (const auto& violation : this->violations) {
        nlohmann::json entry = nlohmann::json::object();
        entry["code"] = violation.code;
        entry["message"] = violation.message;
        entry["object_ids"] = violation.object_ids;
        violations.push_back(std::move(entry));
    }
    nlohmann::json document = nlohmann::json::object();
    document["schema"] = "sigflow.ir/invariant-report/1";
    document["ok"] = ok();
    document["violations"] = std::move(violations);
    return document;
}

bool CheckInvariants(const LayeredIrBundle& bundle, const InvariantOptions& options,
                     InvariantReport* report, std::string* error) {
    if (!report) return Fail(error, "no report output");
    report->violations.clear();
    if (error) error->clear();

    std::string bundle_error;
    if (!ValidateBundle(bundle, &bundle_error)) {
        AddViolation(report, "bundle-invalid", bundle_error, {});
        return true;
    }
    CheckIdentities(bundle, options, report);
    CheckReferences(bundle, options, report);
    CheckCrossLayerReferences(bundle, report);
    CheckNameConflicts(bundle, report);
    CheckBitSliceOverlap(options, report);
    CheckBehaviour(options, report);
    return true;
}

bool CheckInverseOperation(const LayeredIrBundle& before,
                           const LayeredIrBundle& after_forward,
                           const LayeredIrBundle& after_inverse, std::string* error) {
    std::string bundle_error;
    if (!ValidateBundle(before, &bundle_error)) {
        return Fail(error, "the state before the operation is invalid: " + bundle_error);
    }
    if (!ValidateBundle(after_forward, &bundle_error)) {
        return Fail(error, "the state after the operation is invalid: " + bundle_error);
    }
    if (!ValidateBundle(after_inverse, &bundle_error)) {
        return Fail(error, "the state after the inverse is invalid: " + bundle_error);
    }
    if (SemanticDigest(before) == SemanticDigest(after_forward) &&
        BundleDigest(before) == BundleDigest(after_forward)) {
        return Fail(error, "the forward operation changed nothing, so the inverse check proves nothing");
    }
    if (SemanticDigest(before) != SemanticDigest(after_inverse)) {
        return Fail(error, "the inverse operation did not restore the semantic digest");
    }
    if (BundleDigest(before) != BundleDigest(after_inverse)) {
        return Fail(error, "the inverse operation did not restore the exact layer state");
    }
    if (error) error->clear();
    return true;
}

bool CheckLayoutIndependence(const LayeredIrBundle& before, const LayeredIrBundle& after,
                             std::string* error) {
    std::string bundle_error;
    if (!ValidateBundle(before, &bundle_error)) {
        return Fail(error, "the state before the layout change is invalid: " + bundle_error);
    }
    if (!ValidateBundle(after, &bundle_error)) {
        return Fail(error, "the state after the layout change is invalid: " + bundle_error);
    }
    if (LayoutDigest(before) == LayoutDigest(after)) {
        return Fail(error, "the layout did not change, so the check proves nothing");
    }
    if (SemanticDigest(before) != SemanticDigest(after)) {
        return Fail(error, "a layout-only change moved the semantic digest");
    }
    if (error) error->clear();
    return true;
}

bool CheckCanonicalRoundTrip(const LayeredIrBundle& bundle, nlohmann::json* encoded,
                             std::string* error) {
    std::string bundle_error;
    if (!ValidateBundle(bundle, &bundle_error)) {
        return Fail(error, "the bundle is invalid: " + bundle_error);
    }
    nlohmann::json first;
    try {
        first = bundle;
    } catch (const std::exception& exception) {
        return Fail(error, std::string("the bundle does not encode: ") + exception.what());
    }
    const std::string canonical = CanonicalJson(first);
    LayeredIrBundle decoded;
    try {
        decoded = first.get<LayeredIrBundle>();
    } catch (const std::exception& exception) {
        return Fail(error, std::string("the encoded bundle does not decode: ") + exception.what());
    }
    nlohmann::json second;
    try {
        second = decoded;
    } catch (const std::exception& exception) {
        return Fail(error, std::string("the decoded bundle does not re-encode: ") + exception.what());
    }
    if (CanonicalJson(second) != canonical) {
        return Fail(error, "encoding is not a fixed point: a second round trip differs");
    }
    if (SemanticDigest(decoded) != SemanticDigest(bundle)) {
        return Fail(error, "round trip changed the semantic digest");
    }
    if (encoded) *encoded = std::move(first);
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Independent semantic comparison
// ---------------------------------------------------------------------------

LogicValue EvaluateReference(BinaryOp op, const LogicValue& lhs, const LogicValue& rhs) {
    switch (op) {
        case BinaryOp::add: return Add(lhs, rhs);
        case BinaryOp::sub: return Subtract(lhs, rhs);
        case BinaryOp::mul: return Multiply(lhs, rhs);
        case BinaryOp::div: return Divide(lhs, rhs);
        case BinaryOp::mod: return Modulo(lhs, rhs);
        case BinaryOp::bit_and: return BitwiseAnd(lhs, rhs);
        case BinaryOp::bit_or: return BitwiseOr(lhs, rhs);
        case BinaryOp::bit_xor: return BitwiseXor(lhs, rhs);
        case BinaryOp::bit_xnor: return BitwiseNot(BitwiseXor(lhs, rhs));
        case BinaryOp::shift_left:
        case BinaryOp::arithmetic_shift_left: {
            std::uint64_t amount = 0;
            if (lhs.HasUnknown() || !rhs.ToUint64(&amount)) {
                return LogicValue::Unknown(lhs.Width());
            }
            const std::uint64_t capped =
                std::min<std::uint64_t>(amount, lhs.Width() + 1ull);
            return ShiftLeft(lhs, static_cast<std::uint32_t>(capped));
        }
        case BinaryOp::shift_right: {
            std::uint64_t amount = 0;
            if (lhs.HasUnknown() || !rhs.ToUint64(&amount)) {
                return LogicValue::Unknown(lhs.Width());
            }
            const std::uint64_t capped =
                std::min<std::uint64_t>(amount, lhs.Width() + 1ull);
            return ShiftRightLogical(lhs, static_cast<std::uint32_t>(capped));
        }
        case BinaryOp::arithmetic_shift_right: {
            std::uint64_t amount = 0;
            if (lhs.HasUnknown() || !rhs.ToUint64(&amount)) {
                return LogicValue::Unknown(lhs.Width());
            }
            const std::uint64_t capped =
                std::min<std::uint64_t>(amount, lhs.Width() + 1ull);
            return ShiftRightArithmetic(lhs, static_cast<std::uint32_t>(capped));
        }
        default: return LogicValue{};
    }
}

LogicValue EvaluateIndependent(BinaryOp op, const LogicValue& lhs, const LogicValue& rhs) {
    const std::uint32_t width = std::max(lhs.Width(), rhs.Width());
    if (width == 0) return LogicValue{};
    std::vector<int> left(width, 0);
    std::vector<int> right(width, 0);
    for (std::uint32_t index = 0; index < width; ++index) {
        left[width - 1 - index] = DigitAt(lhs, index);
        right[width - 1 - index] = DigitAt(rhs, index);
    }

    // Explicit four-state table, written out rather than derived from the
    // primitives above.
    const auto table = [&](BinaryOp binary, int a, int b) -> int {
        switch (binary) {
            case BinaryOp::bit_and:
                if (a == 0 || b == 0) return 0;
                if (a == 1 && b == 1) return 1;
                return -1;
            case BinaryOp::bit_or:
                if (a == 1 || b == 1) return 1;
                if (a == 0 && b == 0) return 0;
                return -1;
            case BinaryOp::bit_xor:
                if (a < 0 || b < 0) return -1;
                return a != b ? 1 : 0;
            case BinaryOp::bit_xnor:
                if (a < 0 || b < 0) return -1;
                return a == b ? 1 : 0;
            default:
                return -1;
        }
    };

    const bool bitwise = op == BinaryOp::bit_and || op == BinaryOp::bit_or ||
                         op == BinaryOp::bit_xor || op == BinaryOp::bit_xnor;
    if (bitwise) {
        std::vector<int> digits(width, -1);
        for (std::uint32_t index = 0; index < width; ++index) {
            digits[width - 1 - index] =
                table(op, left[width - 1 - index], right[width - 1 - index]);
        }
        return FromDigits(digits);
    }

    const bool shift = op == BinaryOp::shift_left ||
                       op == BinaryOp::arithmetic_shift_left || op == BinaryOp::shift_right ||
                       op == BinaryOp::arithmetic_shift_right;
    if (shift) {
        if (!AllKnown(left) || !AllKnown(right) || width > 64) {
            return LogicValue::Unknown(width);
        }
        const std::uint64_t mask = width == 64 ? ~std::uint64_t{0}
                                               : ((std::uint64_t{1} << width) - 1u);
        const std::uint64_t a = ToMachine(left) & mask;
        const std::uint64_t amount = ToMachine(right);
        const bool negative = ((a >> (width - 1)) & 1ull) != 0;
        std::vector<int> digits(width, 0);
        for (std::uint32_t index = 0; index < width; ++index) {
            int bit = 0;
            if (op == BinaryOp::shift_left || op == BinaryOp::arithmetic_shift_left) {
                if (amount <= index) {
                    bit = static_cast<int>((a >> (index - static_cast<std::uint32_t>(amount))) & 1ull);
                }
            } else if (op == BinaryOp::shift_right) {
                const std::uint64_t source = static_cast<std::uint64_t>(index) + amount;
                bit = source < width ? static_cast<int>((a >> source) & 1ull) : 0;
            } else {
                const std::uint64_t source = static_cast<std::uint64_t>(index) + amount;
                bit = source < width ? static_cast<int>((a >> source) & 1ull)
                                     : (negative ? 1 : 0);
            }
            digits[width - 1 - index] = bit;
        }
        return FromDigits(digits);
    }

    const bool arithmetic = op == BinaryOp::add || op == BinaryOp::sub ||
                            op == BinaryOp::mul || op == BinaryOp::div ||
                            op == BinaryOp::mod;
    if (!arithmetic) return LogicValue{};
    if (!AllKnown(left) || !AllKnown(right)) return LogicValue::Unknown(width);
    if (width > 64) {
        // The independent path is defined up to 64 bits; a wider operand is
        // reported as unknown so a comparison surfaces the gap instead of
        // returning a wrong answer that looks authoritative.
        return LogicValue::Unknown(width);
    }
    const std::uint64_t mask = width == 64 ? ~std::uint64_t{0}
                                           : ((std::uint64_t{1} << width) - 1u);
    const std::uint64_t a = ToMachine(left) & mask;
    const std::uint64_t b = ToMachine(right) & mask;
    std::uint64_t answer = 0;
    if (op == BinaryOp::add) answer = (a + b) & mask;
    else if (op == BinaryOp::sub) answer = (a - b) & mask;
    else if (op == BinaryOp::mul) answer = (a * b) & mask;
    else if (op == BinaryOp::div) {
        if (b == 0) return LogicValue::Unknown(width);
        answer = (a / b) & mask;
    } else {
        if (b == 0) return LogicValue::Unknown(width);
        answer = (a % b) & mask;
    }
    return FromDigits(FromMachine(answer, width));
}

DifferentialResult CompareSemantics(const std::vector<DifferentialCase>& cases) {
    DifferentialResult result;
    result.cases = cases.size();
    for (const auto& item : cases) {
        LogicValue lhs;
        LogicValue rhs;
        try {
            lhs = LogicValue::FromBinary(item.lhs);
            rhs = LogicValue::FromBinary(item.rhs);
        } catch (const std::exception&) {
            ++result.mismatches;
            if (result.examples.size() < 8) {
                result.examples.push_back(std::string(BinaryOpName(item.op)) + " " + item.lhs +
                                          " " + item.rhs + " : unparsable operand");
            }
            continue;
        }
        const LogicValue reference = EvaluateReference(item.op, lhs, rhs);
        const LogicValue independent = EvaluateIndependent(item.op, lhs, rhs);
        const std::string reference_text = ToText(reference);
        const std::string independent_text = ToText(independent);
        if (reference_text == independent_text) continue;
        ++result.mismatches;
        if (result.examples.size() < 8) {
            result.examples.push_back(std::string(BinaryOpName(item.op)) + " " + item.lhs + " " +
                                      item.rhs + " : reference=" + reference_text +
                                      " independent=" + independent_text);
        }
    }
    return result;
}

std::vector<DifferentialCase> ExhaustiveKnownCases(std::uint32_t width,
                                                   const std::vector<BinaryOp>& ops) {
    std::vector<DifferentialCase> cases;
    if (width == 0 || width > 16) return cases;
    const std::uint32_t limit = 1u << width;
    const auto encode = [&](std::uint32_t value) {
        std::string text(width, '0');
        for (std::uint32_t index = 0; index < width; ++index) {
            text[width - 1 - index] = ((value >> index) & 1u) ? '1' : '0';
        }
        return text;
    };
    for (const BinaryOp op : ops) {
        for (std::uint32_t lhs = 0; lhs < limit; ++lhs) {
            for (std::uint32_t rhs = 0; rhs < limit; ++rhs) {
                DifferentialCase item;
                item.op = op;
                item.lhs = encode(lhs);
                item.rhs = encode(rhs);
                cases.push_back(std::move(item));
            }
        }
    }
    return cases;
}

std::vector<DifferentialCase> FourStateCases() {
    const std::vector<std::string> operands = {"0000", "0001", "1111", "10x0",
                                               "1z01", "0xx1", "xxxx", "zzzz"};
    const std::vector<BinaryOp> ops = {BinaryOp::bit_and, BinaryOp::bit_or,
                                       BinaryOp::bit_xor, BinaryOp::bit_xnor,
                                       BinaryOp::add,     BinaryOp::sub,
                                       BinaryOp::mul};
    std::vector<DifferentialCase> cases;
    for (const BinaryOp op : ops) {
        for (const auto& lhs : operands) {
            for (const auto& rhs : operands) {
                DifferentialCase item;
                item.op = op;
                item.lhs = lhs;
                item.rhs = rhs;
                cases.push_back(std::move(item));
            }
        }
    }
    return cases;
}

}  // namespace sigflow::graph_edit::u2
