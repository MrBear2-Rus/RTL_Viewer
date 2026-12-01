// U2.4 runtime acceptance: seven object families, reference binding, formatting
// stability, copy/reparent identity and non-colluding rematch.
//
// Run: graph-edit-u2-identity-test   (exit code 0 == all checks pass)

#include <string>
#include <vector>

#include "graph_edit/u2_identity.h"
#include "u2_test_support.h"

namespace {

using namespace sigflow::graph_edit::u2;
// ObjectRef lives in the enclosing namespace and is deliberately not re-exported.
using sigflow::graph_edit::ObjectRef;
using u2_test::Check;
using u2_test::CheckFails;

InstancePath Path(std::initializer_list<std::string> segments) {
    InstancePath path;
    path.segments.assign(segments.begin(), segments.end());
    return path;
}

ObjectIdentity SampleInstance() {
    return MakeInstance("definition-a", Path({"top", "u0"}), "", "not parameterized");
}

void CheckIdentityRecipes() {
    const std::string definition = DefinitionId("top", "unit-1");
    const InstancePath path = Path({"top", "u0"});
    Specialization bind;
    bind.parameters = {{"B", "2"}, {"A", "1"}};
    Specialization reversed;
    reversed.parameters = {{"A", "1"}, {"B", "2"}};
    Check(bind.Key() == "A=1;B=2", "u2.4: a specialization key is canonical");
    Check(SpecializationId(definition, bind) == SpecializationId(definition, reversed),
          "u2.4: parameter order does not change the specialization id");

    const std::string instance = InstanceId(definition, path);
    const std::string specialization = SpecializationId(definition, bind);
    const std::string declaration = DeclarationId(definition, "a", "unit-1");
    const std::string expression = ExpressionId(declaration, "lhs.add.0");
    const std::string use_site = UseSiteId(declaration, expression, 0);
    const std::string bit_range = BitRangeId(use_site, 7, 4);

    std::vector<std::string> ids = {definition,    instance,   specialization, declaration,
                                    expression,    use_site,   bit_range};
    bool distinct = true;
    for (std::size_t lhs = 0; lhs < ids.size(); ++lhs) {
        for (std::size_t rhs = lhs + 1; rhs < ids.size(); ++rhs) {
            if (ids[lhs] == ids[rhs]) distinct = false;
        }
    }
    Check(distinct, "u2.4: the seven object families never share an id");
    for (const auto& id : ids) Check(id.size() == 64, "u2.4: every object id is a SHA-256 hex");

    Check(InstanceId(definition, Path({"top", "u1"})) != instance,
          "u2.4: a different instance path yields a different id");
    Check(DeclarationId(definition, "a", "unit-2") != declaration,
          "u2.4: the same declaration name in a different unit is a different object");
    Check(BitRangeId(use_site, 7, 4) != BitRangeId(use_site, 7, 3),
          "u2.4: a different bit range is a different object");
}

void CheckFormattingStability() {
    Check(NormalizeSyntacticPath(" a . b [ 3 ] ") == "a.b[3]",
          "u2.4: syntactic paths drop formatting whitespace");
    Check(ExpressionId("owner", " a . b [ 3 ] ") == ExpressionId("owner", "a.b[3]"),
          "u2.4: reformatting an expression keeps its id");
    Check(ExpressionId("owner", "a\n.b") == ExpressionId("owner", "a.b"),
          "u2.4: a line break is formatting, not identity");
    Check(ExpressionId("owner", "   ").empty(),
          "u2.4 negative: an empty syntactic path produces no id");
    Check(ExpressionId("owner-1", "a.b") != ExpressionId("owner-2", "a.b"),
          "u2.4: the same path under a different owner is a different object");
}

void CheckInstancePaths() {
    InstancePath path;
    std::string error;
    Check(InstancePath::Parse("top/u0/u1", &path, &error) && path.segments.size() == 3 &&
              path.ToString() == "top/u0/u1",
          "u2.4: an instance path parses and round trips");
    CheckFails(InstancePath::Parse("", &path, &error),
               "u2.4 negative: an empty instance path is rejected");
    CheckFails(InstancePath::Parse("top//u0", &path, &error),
               "u2.4 negative: an instance path with an empty segment is rejected");
    CheckFails(InstancePath::Parse("top/", &path, &error),
               "u2.4 negative: a trailing separator is rejected");
}

void CheckIdentityValidation() {
    std::string error;
    const ObjectIdentity instance = SampleInstance();
    Check(ValidateObjectIdentity(instance, &error), "u2.4: an instance identity validates");

    ObjectIdentity no_path = instance;
    no_path.instance_path = InstancePath{};
    CheckFails(ValidateObjectIdentity(no_path, &error),
               "u2.4 negative: an instance identity without a path is rejected");

    ObjectIdentity no_definition = instance;
    no_definition.definition_id.clear();
    CheckFails(ValidateObjectIdentity(no_definition, &error),
               "u2.4 negative: an instance identity without a definition is rejected");

    ObjectIdentity definition = MakeDefinition("top", "unit-1");
    definition.instance_path = Path({"top"});
    CheckFails(ValidateObjectIdentity(definition, &error),
               "u2.4 negative: a definition identity with an instance path is rejected");

    ObjectIdentity both = instance;
    both.specialization_id = "specialization-a";
    CheckFails(ValidateObjectIdentity(both, &error),
               "u2.4 negative: naming both a specialization and its absence reason is rejected");

    ObjectIdentity neither = instance;
    neither.specialization_absent_reason.clear();
    CheckFails(ValidateObjectIdentity(neither, &error),
               "u2.4 negative: naming neither a specialization nor a reason is rejected");

    ObjectIdentity stray_range = instance;
    stray_range.bit_range = nlohmann::json::array({3, 0});
    CheckFails(ValidateObjectIdentity(stray_range, &error),
               "u2.4 negative: a non-bit-range identity carrying a range is rejected");

    ObjectIdentity bad_range = MakeBitRange("parent", 3, 0);
    bad_range.bit_range = nlohmann::json::array({3});
    CheckFails(ValidateObjectIdentity(bad_range, &error),
               "u2.4 negative: a malformed bit range is rejected");

    ObjectIdentity empty_id = instance;
    empty_id.stable_id.clear();
    CheckFails(ValidateObjectIdentity(empty_id, &error),
               "u2.4 negative: an identity without an id is rejected");
}

void CheckReferenceBinding() {
    const ObjectIdentity identity = SampleInstance();
    const ObjectRef ref = ToObjectRef(identity, "snapshot-a", "config-a", 4, "old-a");
    Check(ref.kind == "instance" && ref.revision == 4,
          "u2.4: a reference carries its revision and kind");

    ObjectIdentity decoded;
    std::string error;
    Check(FromObjectRef(ref, &decoded, &error),
          "u2.4: a valid reference decodes back to an identity");
    Check(decoded.stable_id == identity.stable_id && decoded.kind == ObjectKind::instance,
          "u2.4: the decoded identity names the same object");
    Check(nlohmann::json(ToObjectRef(decoded, "snapshot-a", "config-a", 4, "old-a")) ==
              nlohmann::json(ref),
          "u2.4: identity and reference round trip losslessly");
    Check(RefMatchesIdentity(ref, identity, &error),
          "u2.4: the reference matches its own identity");

    ObjectIdentity other = MakeInstance("definition-a", Path({"top", "u1"}), "",
                                        "not parameterized");
    CheckFails(RefMatchesIdentity(ref, other, &error),
               "u2.4 negative: a reference does not match a different instance path");

    ObjectRef stale = ref;
    stale.expected_old_value_digest.clear();
    CheckFails(FromObjectRef(stale, &decoded, &error),
               "u2.4 negative: a reference without an old-value digest is rejected");

    ObjectRef wrong_kind = ref;
    wrong_kind.kind = "module";
    CheckFails(FromObjectRef(wrong_kind, &decoded, &error),
               "u2.4 negative: a reference with an unknown kind is rejected");
}

void CheckCopyAndReparent() {
    const ObjectIdentity instance = SampleInstance();
    const IdentityTransfer copied = CopyInstance(instance, Path({"top", "u1"}));
    Check(copied.ok && copied.id_minted, "u2.4: copying an instance mints a new identity");
    Check(copied.ok && copied.identity.stable_id != instance.stable_id,
          "u2.4: the copy does not reuse the source id");
    Check(copied.ok && copied.identity.instance_path.ToString() == "top/u1",
          "u2.4: the copy carries its own path");

    const IdentityTransfer same_path = CopyInstance(instance, Path({"top", "u0"}));
    CheckFails(same_path.ok, "u2.4 negative: copying onto the same path reuses the id and is refused");

    const IdentityTransfer wrong_kind = CopyInstance(MakeDefinition("top", "unit-1"),
                                                     Path({"top", "u1"}));
    CheckFails(wrong_kind.ok, "u2.4 negative: only an instance identity can be copied");

    const IdentityTransfer reparented = ReparentInstance(instance, Path({"other", "u0"}));
    Check(reparented.ok && reparented.identity.stable_id != instance.stable_id,
          "u2.4: reparenting keeps the name but mints a new identity");

    const IdentityTransfer renamed = ReparentInstance(instance, Path({"other", "renamed"}));
    CheckFails(renamed.ok, "u2.4 negative: reparenting must not rename the instance");

    const IdentityTransfer same_target = ReparentInstance(instance, Path({"top", "u0"}));
    CheckFails(same_target.ok, "u2.4 negative: reparenting onto the same path is refused");
}

void CheckEscapedIdentifiers() {
    // `\foo bar` is the escaped identifier `foo` followed by `bar`; `\foobar` is
    // the escaped identifier `foobar`. Deleting whitespace would merge them and
    // hand two different objects one id.
    const std::string terminated = NormalizeSyntacticPath("\\foo bar");
    const std::string joined = NormalizeSyntacticPath("\\foobar");
    Check(terminated == "\\foo bar", "u2.4: the escaped identifier terminator is preserved");
    Check(terminated != joined,
          "u2.4 negative: an escaped identifier terminator is not collapsed away");
    Check(ExpressionId("owner", "\\foo bar") != ExpressionId("owner", "\\foobar"),
          "u2.4 negative: two escaped identifiers never share one expression id");
    Check(NormalizeSyntacticPath("\\foo    bar") == terminated,
          "u2.4: a longer whitespace run is the same terminator");
    Check(NormalizeSyntacticPath("\\foo .bar") != NormalizeSyntacticPath("\\foo.bar"),
          "u2.4 negative: punctuation after an escaped identifier does not absorb it");
    Check(NormalizeSyntacticPath("\\foo .bar") == "\\foo .bar",
          "u2.4: the escaped identifier keeps its own text verbatim");
    Check(NormalizeSyntacticPath("\\").empty(),
          "u2.4 negative: a bare backslash is not a syntactic path");
    Check(NormalizeSyntacticPath("a b") == "a b",
          "u2.4 negative: whitespace between two plain identifiers is not merged");
    Check(NormalizeSyntacticPath("top/\\my inst /d") == "top/\\my inst/d",
          "u2.4: an escaped segment inside a hierarchy path keeps its terminator");
    Check(ExpressionId("owner", "top/a[3]") == ExpressionId("owner", " top / a [ 3 ] "),
          "u2.4: formatting around punctuation is still not identity");
}

void CheckRematch() {
    const ObjectIdentity instance = SampleInstance();
    std::vector<ObjectIdentity> current = {instance};

    ObjectRef ref = ToObjectRef(instance, "snapshot-a", "config-a", 3, "old-a");
    RematchResult result = RematchObjectRef(ref, current);
    Check(result.status == RematchStatus::matched && result.matched_id == instance.stable_id,
          "u2.4: an unchanged object rematches by its own id");
    Check(!result.id_reassigned, "u2.4: an unchanged object keeps its id");

    // The object kept its place but the id changed (for example after a schema
    // migration): the match is real and the caller must adopt the new id.
    ObjectRef moved = ref;
    moved.stable_id = "a-previous-id";
    result = RematchObjectRef(moved, current);
    Check(result.status == RematchStatus::matched && result.matched_id == instance.stable_id,
          "u2.4: an object found under a different id still rematches");
    Check(result.id_reassigned,
          "u2.4: a rematch that changes the id is flagged so the old id is not reused");

    // Two objects claim the same instance path: ambiguity must not pick one.
    ObjectIdentity twin = instance;
    twin.stable_id = "twin-id";
    current.push_back(twin);
    result = RematchObjectRef(moved, current);
    Check(result.status == RematchStatus::ambiguous,
          "u2.4 negative: two equally good candidates are reported as ambiguous");
    Check(result.matched_id.empty(),
          "u2.4 negative: an ambiguous rematch returns no id to reuse");

    current = {instance};
    ObjectRef elsewhere = ref;
    elsewhere.stable_id = "no-such-id";
    elsewhere.definition_id = "definition-b";
    elsewhere.instance_path = {"other"};
    result = RematchObjectRef(elsewhere, current);
    Check(result.status == RematchStatus::not_found,
          "u2.4 negative: a reference with no surviving object is not found");

    ObjectRef invalid = ref;
    invalid.stable_id.clear();
    result = RematchObjectRef(invalid, current);
    Check(result.status == RematchStatus::stale_reference,
          "u2.4 negative: an invalid reference is reported as stale, not rematched");

    // Same definition is not identity: a copy, a clone or a refactored sibling
    // shares it, so weak evidence must never produce a match.
    ObjectRef weak_definition_only = ref;
    weak_definition_only.stable_id = "pre-copy-id";
    weak_definition_only.instance_path = {"top", "u9"};
    result = RematchObjectRef(weak_definition_only, current);
    Check(result.status == RematchStatus::insufficient_evidence,
          "u2.4 negative: same-definition evidence is not enough to rematch");
    Check(result.matched_id.empty(),
          "u2.4 negative: weak evidence never yields an id to reuse");
    bool weak_listed = false;
    for (const auto& candidate : result.candidates) {
        if (candidate.stable_id == instance.stable_id) {
            weak_listed = !candidate.matchable && candidate.evidence == "definition";
        }
    }
    Check(weak_listed, "u2.4: a weak candidate is listed but marked unmatchable");

    // A refactored expression that moved within the same owner: the owner is
    // shared by every expression in the body, so it cannot decide identity.
    const ObjectIdentity expression_a = MakeExpression("owner-a", "lhs.0");
    ObjectRef moved_expression =
        ToObjectRef(MakeExpression("owner-a", "lhs.1"), "snapshot-a", "config-a", 4, "old-a");
    moved_expression.stable_id = "expression-before-refactor";
    result = RematchObjectRef(moved_expression, {expression_a});
    Check(result.status == RematchStatus::insufficient_evidence,
          "u2.4 negative: a sibling expression under the same owner is not the same object");
    Check(result.matched_id.empty(),
          "u2.4 negative: a refactored expression never inherits the old id");

    // The same instance path under the same definition is strong evidence.
    ObjectRef strong = ref;
    strong.stable_id = "pre-migration-id";
    result = RematchObjectRef(strong, current);
    Check(result.status == RematchStatus::matched && result.matched_id == instance.stable_id &&
              result.id_reassigned,
          "u2.4: definition plus full instance path is strong enough to rematch");
}

void CheckIdentityCodec() {
    const ObjectIdentity range = MakeBitRange("parent", 7, 4);
    const nlohmann::json document = IdentityToJson(range);
    ObjectIdentity decoded;
    std::string error;
    Check(IdentityFromJson(document, &decoded, &error),
          "u2.4: the identity codec decodes its own output");
    Check(IdentityToJson(decoded) == document, "u2.4: identity round trip is lossless");
    Check(decoded.kind == ObjectKind::bit_range && decoded.bit_range.is_array(),
          "u2.4: the bit-range identity survives the round trip");

    nlohmann::json unsupported = document;
    unsupported["schema"] = "sigflow.object-identity/0";
    CheckFails(IdentityFromJson(unsupported, &decoded, &error),
               "u2.4 negative: an unsupported identity schema is rejected");

    nlohmann::json unknown_kind = document;
    unknown_kind["kind"] = "macro";
    CheckFails(IdentityFromJson(unknown_kind, &decoded, &error),
               "u2.4 negative: an unknown object kind is rejected");
}

}  // namespace

int main() {
    CheckIdentityRecipes();
    CheckFormattingStability();
    CheckEscapedIdentifiers();
    CheckInstancePaths();
    CheckIdentityValidation();
    CheckReferenceBinding();
    CheckCopyAndReparent();
    CheckRematch();
    CheckIdentityCodec();
    return u2_test::Summary("u2_identity_test");
}
