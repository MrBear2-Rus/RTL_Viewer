// U2.6 runtime acceptance: cross-layer invariants, inverse operations, layout
// independence, canonical round trip and the independent semantic comparison.
//
// Run: graph-edit-u2-invariants-test   (exit code 0 == all checks pass)

#include <string>
#include <vector>

#include "graph_edit/u2_invariants.h"
#include "graph_edit/u2_store.h"
#include "u2_test_support.h"

namespace {

using namespace sigflow::graph_edit::u2;
using sigflow::graph_edit::ObjectRef;
using sigflow::graph_edit::ScopedObjectId;
using u2_test::Check;
using u2_test::CheckFails;

LayeredIrBundle Sample() {
    LayeredIrBundle bundle;
    std::string error;
    u2_test::SampleBundle(&bundle, &error);
    return bundle;
}

bool HasCode(const InvariantReport& report, const std::string& code) {
    for (const auto& violation : report.violations) {
        if (violation.code == code) return true;
    }
    return false;
}

bool HasCodePrefix(const InvariantReport& report, const std::string& prefix) {
    for (const auto& violation : report.violations) {
        if (violation.code.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

ObjectIdentity Ghost(const std::string& stable_id) {
    ObjectIdentity identity;
    identity.kind = ObjectKind::definition;
    identity.stable_id = stable_id;
    identity.specialization_absent_reason = "not parameterized";
    return identity;
}

void CheckCleanBundle() {
    LayeredIrBundle bundle = Sample();
    InvariantOptions options;
    InvariantReport report;
    std::string error;
    Check(CheckInvariants(bundle, options, &report, &error) && report.ok(),
          "u2.6: a clean bundle reports no invariant violation");

    options.identities.push_back(Ghost(ScopedObjectId("source_unit", {"top.v"})));
    options.identities.push_back(Ghost(ScopedObjectId("module_def", {"top"})));
    Check(CheckInvariants(bundle, options, &report, &error) && report.ok(),
          "u2.6: objects that are present in exactly one layer are accepted");

    ObjectRef ref;
    ref.snapshot_id = "snapshot-a";
    ref.config_digest = "config-a";
    ref.kind = "definition";
    ref.stable_id = ScopedObjectId("source_unit", {"top.v"});
    ref.definition_id = "top";
    ref.specialization_absent_reason = "not parameterized";
    ref.revision = 0;
    ref.expected_old_value_digest = "old-a";
    options.identities.clear();
    options.references.push_back(ref);
    Check(CheckInvariants(bundle, options, &report, &error) && report.ok(),
          "u2.6: a live reference passes the reference invariant");

    nlohmann::json document = report.ToJson();
    Check(document.at("ok").get<bool>() && document.at("violations").is_array(),
          "u2.6: the invariant report serializes with a verdict");
}

void CheckInvariantViolations() {
    LayeredIrBundle bundle = Sample();
    InvariantReport report;
    std::string error;

    InvariantOptions missing_identity;
    missing_identity.identities.push_back(Ghost("no-such-object"));
    CheckInvariants(bundle, missing_identity, &report, &error);
    Check(HasCode(report, "identity-not-found"),
          "u2.6 negative: an object that is not visible in any layer is reported");

    InvariantOptions stale_reference;
    ObjectRef ref;
    ref.snapshot_id = "snapshot-a";
    ref.config_digest = "config-b";
    ref.kind = "definition";
    ref.stable_id = ScopedObjectId("source_unit", {"top.v"});
    ref.definition_id = "top";
    ref.specialization_absent_reason = "not parameterized";
    ref.revision = 0;
    ref.expected_old_value_digest = "old-a";
    stale_reference.references.push_back(ref);
    CheckInvariants(bundle, stale_reference, &report, &error);
    Check(HasCode(report, "reference-stale"),
          "u2.6 negative: a reference from another configuration is reported");

    // A relation edge that points at an object no layer contains.
    LayeredIrBundle dangling = bundle;
    LayerEnvelope* relation = dangling.Find(IrLayer::relation);
    relation->body["edges"] = nlohmann::json::array({nlohmann::json{
        {"id", "edge-1"}, {"from", "ghost-from"}, {"to", "ghost-to"}}});
    u2_test::Reparent(&dangling);
    InvariantOptions none;
    CheckInvariants(dangling, none, &report, &error);
    Check(HasCode(report, "cross-layer-reference-missing"),
          "u2.6 negative: a relation edge to an unknown object is reported");

    // Two objects claiming the same id in two layers.
    LayeredIrBundle duplicated = bundle;
    LayerEnvelope* elaborated = duplicated.Find(IrLayer::elaborated);
    nlohmann::json modules = elaborated->body.at("modules");
    modules.push_back(nlohmann::json{{"id", ScopedObjectId("source_unit", {"top.v"})},
                                     {"name", "ghost-module"}});
    elaborated->body["modules"] = modules;
    u2_test::Reparent(&duplicated);
    InvariantOptions ambiguous;
    ambiguous.identities.push_back(Ghost(ScopedObjectId("source_unit", {"top.v"})));
    CheckInvariants(duplicated, ambiguous, &report, &error);
    Check(HasCode(report, "identity-ambiguous-owner"),
          "u2.6 negative: one object visible in two layers is reported");

    // Two modules with the same name.
    LayeredIrBundle conflicting = bundle;
    LayerEnvelope* conflicting_elaborated = conflicting.Find(IrLayer::elaborated);
    nlohmann::json named = conflicting_elaborated->body.at("modules");
    named.push_back(nlohmann::json{{"id", "second-module-id"}, {"name", "top"}});
    conflicting_elaborated->body["modules"] = named;
    u2_test::Reparent(&conflicting);
    CheckInvariants(conflicting, none, &report, &error);
    Check(HasCode(report, "name-conflict"),
          "u2.6 negative: two objects sharing a name in one layer are reported");

    // A name only has to be unique inside its scope: two definitions may each
    // declare the same port name.
    LayeredIrBundle scoped = bundle;
    LayerEnvelope* scoped_synthesis = scoped.Find(IrLayer::synthesis);
    scoped_synthesis->body["cells"] = nlohmann::json::array(
        {nlohmann::json{{"id", "cell-a"}, {"name", "a"}, {"definition", "definition-one"}},
         nlohmann::json{{"id", "cell-b"}, {"name", "a"}, {"definition", "definition-two"}}});
    u2_test::Reparent(&scoped);
    CheckInvariants(scoped, none, &report, &error);
    Check(!HasCode(report, "name-conflict"),
          "u2.6: the same name in two different definitions is not a conflict");

    LayeredIrBundle colliding = bundle;
    LayerEnvelope* colliding_synthesis = colliding.Find(IrLayer::synthesis);
    colliding_synthesis->body["cells"] = nlohmann::json::array(
        {nlohmann::json{{"id", "cell-c"}, {"name", "a"}, {"definition", "definition-one"}},
         nlohmann::json{{"id", "cell-d"}, {"name", "a"}, {"definition", "definition-one"}}});
    u2_test::Reparent(&colliding);
    CheckInvariants(colliding, none, &report, &error);
    Check(HasCode(report, "name-conflict"),
          "u2.6 negative: two objects sharing a name inside one definition are reported");

    // Overlapping bit slices of one parent object.
    InvariantOptions slices;
    slices.identities.push_back(MakeBitRange("parent-a", 7, 4));
    slices.identities.push_back(MakeBitRange("parent-a", 5, 2));
    CheckInvariants(bundle, slices, &report, &error);
    Check(HasCode(report, "bit-slice-overlap"),
          "u2.6 negative: two overlapping bit slices are reported");

    InvariantOptions disjoint;
    disjoint.identities.push_back(MakeBitRange("parent-b", 7, 4));
    disjoint.identities.push_back(MakeBitRange("parent-b", 3, 0));
    CheckInvariants(bundle, disjoint, &report, &error);
    Check(!HasCode(report, "bit-slice-overlap"),
          "u2.6: disjoint bit slices are not reported as overlapping");

    // A behavioural rule is folded into the same report.
    InvariantOptions behaviour;
    ProcessModel process;
    process.id = "p1";
    process.kind = ProcessKind::clocked;
    process.clock_id = "clk";
    process.clock_edge = EdgeKind::posedge;
    process.sensitivity = {{"clk", EdgeKind::posedge}};
    AssignmentRecord assignment;
    assignment.object_id = "q";
    assignment.kind = AssignKind::nonblocking;
    process.assignments.push_back(assignment);
    behaviour.processes.push_back(process);
    CheckInvariants(bundle, behaviour, &report, &error);
    Check(HasCodePrefix(report, "behavior-"),
          "u2.6: a behavioural violation is folded into the invariant report");
}

void CheckInverseAndLayout() {
    LayeredIrBundle before = Sample();
    std::string error;

    LayeredIrBundle forward = before;
    LayerEnvelope* edit = forward.Find(IrLayer::edit);
    edit->body["ops"] = nlohmann::json::array({nlohmann::json{{"id", "op-1"}}});
    u2_test::Reparent(&forward);

    Check(CheckInverseOperation(before, forward, before, &error),
          "u2.6: an operation followed by its inverse restores the prior state");
    CheckFails(CheckInverseOperation(before, before, before, &error),
               "u2.6 negative: a no-op forward operation cannot prove an inverse");
    CheckFails(CheckInverseOperation(before, forward, forward, &error),
               "u2.6 negative: an inverse that does not restore the state is rejected");

    LayeredIrBundle moved = before;
    LayerEnvelope* layout = moved.Find(IrLayer::view_layout);
    nlohmann::json node = nlohmann::json::object();
    node["id"] = "n1";
    node["x"] = 1.0;
    layout->body["nodes"] = nlohmann::json::array({node});
    u2_test::Reparent(&moved);

    Check(CheckLayoutIndependence(before, moved, &error),
          "u2.6: a layout-only change does not move the semantics");
    CheckFails(CheckLayoutIndependence(before, before, &error),
               "u2.6 negative: an unchanged layout cannot prove independence");

    LayeredIrBundle both = moved;
    LayerEnvelope* both_edit = both.Find(IrLayer::edit);
    both_edit->body["ops"] = nlohmann::json::array({nlohmann::json{{"id", "op-9"}}});
    u2_test::Reparent(&both);
    CheckFails(CheckLayoutIndependence(before, both, &error),
               "u2.6 negative: a change that also moves semantics is rejected as a layout change");
}

void CheckCanonicalRoundTrip() {
    LayeredIrBundle bundle = Sample();
    std::string error;
    nlohmann::json encoded;
    Check(CheckCanonicalRoundTrip(bundle, &encoded, &error),
          "u2.6: encoding, decoding and re-encoding is a fixed point");
    Check(encoded.is_object() && encoded.contains("layers"),
          "u2.6: the encoded bundle carries its layers");

    LayeredIrBundle broken = bundle;
    broken.Find(IrLayer::relation)->parent_digest = std::string(64, 'd');
    CheckFails(CheckCanonicalRoundTrip(broken, &encoded, &error),
               "u2.6 negative: an invalid bundle cannot round trip");
}

void CheckSemanticComparison() {
    const std::vector<BinaryOp> ops = {BinaryOp::add,     BinaryOp::sub,
                                       BinaryOp::mul,     BinaryOp::div,
                                       BinaryOp::mod,     BinaryOp::bit_and,
                                       BinaryOp::bit_or,  BinaryOp::bit_xor,
                                       BinaryOp::shift_left, BinaryOp::shift_right,
                                       BinaryOp::arithmetic_shift_right};
    // Five bits keeps the corpus bounded while still exercising the shift
    // amounts that exceed the operand width and the divide-by-zero path.
    const std::vector<DifferentialCase> known = ExhaustiveKnownCases(4, ops);
    Check(known.size() == ops.size() * 16u * 16u,
          "u2.6: the exhaustive corpus covers every four-bit operand pair per operator");
    const DifferentialResult known_result = CompareSemantics(known);
    Check(known_result.cases == known.size(), "u2.6: every exhaustive case was evaluated");
    if (known_result.mismatches != 0) {
        for (const auto& example : known_result.examples) {
            std::cout << "  mismatch: " << example << "\n";
        }
    }
    Check(known_result.mismatches == 0,
          "u2.6: the reference and independent evaluators agree on the known corpus");

    const std::vector<DifferentialCase> four_state = FourStateCases();
    Check(four_state.size() == 7u * 8u * 8u,
          "u2.6: the four-state corpus covers every operand pair per operator");    const DifferentialResult four_state_result = CompareSemantics(four_state);
    if (four_state_result.mismatches != 0) {
        for (const auto& example : four_state_result.examples) {
            std::cout << "  mismatch: " << example << "\n";
        }
    }
    Check(four_state_result.mismatches == 0,
          "u2.6: the reference and independent evaluators agree on four-state operands");

    const LogicValue lhs = LogicValue::FromBinary("1011");
    const LogicValue rhs = LogicValue::FromBinary("0110");
    Check(EvaluateReference(BinaryOp::bit_and, lhs, rhs).ToBinary() ==
              EvaluateIndependent(BinaryOp::bit_and, lhs, rhs).ToBinary(),
          "u2.6: one bitwise example agrees across both evaluators");
    Check(EvaluateReference(BinaryOp::add, lhs, rhs).ToBinary() ==
              EvaluateIndependent(BinaryOp::add, lhs, rhs).ToBinary(),
          "u2.6: one arithmetic example agrees across both evaluators");
}

}  // namespace

int main() {
    CheckCleanBundle();
    CheckInvariantViolations();
    CheckInverseAndLayout();
    CheckCanonicalRoundTrip();
    CheckSemanticComparison();
    return u2_test::Summary("u2_invariants_test");
}
