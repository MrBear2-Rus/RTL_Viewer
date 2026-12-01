#pragma once

// U2.4 -- object identity.
//
// Six object families must not be confused with each other, and each has its own
// stable id recipe:
//
//   definition      a module/component declaration        (module name + unit)
//   instance        a placed definition                   (definition + instance path)
//   specialization  a parameter bind of a definition      (definition + parameter key)
//   declaration     a net/port/variable declaration       (definition + name + unit)
//   expression      an expression node                    (owner + syntactic path)
//   use_site        one occurrence of an object           (owner + expression + ordinal)
//   bit_range       a slice of a parent object            (parent + hi + lo)
//
// Properties this module guarantees:
//   * identity never depends on byte offsets or whitespace, so reformatting a
//     file keeps every id;
//   * copying or reparenting an instance mints a new id and never reuses the
//     source id;
//   * rematching a stale reference either lands on exactly one object or reports
//     ambiguity -- an ambiguous match never silently reuses the old id;
//   * an ObjectRef is only valid inside the snapshot/config/revision it was
//     issued in, together with its expected old-value digest.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

#include "graph_edit/identity.h"

namespace sigflow::graph_edit::u2 {

enum class ObjectKind {
    definition,
    instance,
    specialization,
    declaration,
    expression,
    use_site,
    bit_range,
};

const char* ObjectKindName(ObjectKind kind) noexcept;
bool ParseObjectKind(const std::string& name, ObjectKind* kind) noexcept;

struct InstancePath {
    std::vector<std::string> segments;

    bool Empty() const { return segments.empty(); }
    std::string ToString() const;
    static bool Parse(const std::string& text, InstancePath* path, std::string* error);
    bool operator==(const InstancePath& other) const { return segments == other.segments; }
};

// Parameter bindings of a specialization, in a canonical (sorted) order so two
// spellings of the same specialization share one id.
struct Specialization {
    std::vector<std::pair<std::string, std::string>> parameters;

    std::string Key() const;
};

// Whitespace is formatting only where the lexer agrees. It is dropped between
// structural punctuation, kept when it separates two identifiers, and always
// kept as the terminator of a Verilog escaped identifier: `\foo bar` is the
// identifier `foo` followed by `bar`, so collapsing it into `\foobar` would make
// two different scopes share one id. A bare trailing backslash yields no id.
std::string NormalizeSyntacticPath(const std::string& raw);

std::string DefinitionId(const std::string& module_name, const std::string& source_unit_id);
std::string InstanceId(const std::string& definition_id, const InstancePath& path);
std::string SpecializationId(const std::string& definition_id, const Specialization& bind);
std::string DeclarationId(const std::string& definition_id, const std::string& declaration_name,
                          const std::string& source_unit_id);
std::string ExpressionId(const std::string& owner_id, const std::string& syntactic_path);
std::string UseSiteId(const std::string& owner_id, const std::string& expression_id,
                      std::uint32_t ordinal);
std::string BitRangeId(const std::string& parent_id, std::int64_t hi, std::int64_t lo);

struct ObjectIdentity {
    ObjectKind kind = ObjectKind::definition;
    std::string stable_id;
    std::string definition_id;
    InstancePath instance_path;
    std::string specialization_id;
    // Exactly one of specialization_id / specialization_absent_reason is set,
    // matching ObjectRef so a reference and an identity agree on the reason.
    std::string specialization_absent_reason;
    nlohmann::json bit_range = nullptr;
};

bool ValidateObjectIdentity(const ObjectIdentity& identity, std::string* error);

// Builders that populate the cross-fields consistently.
ObjectIdentity MakeDefinition(const std::string& module_name, const std::string& source_unit_id);
ObjectIdentity MakeInstance(const std::string& definition_id, const InstancePath& path,
                            const std::string& specialization_id,
                            const std::string& specialization_absent_reason);
ObjectIdentity MakeDeclaration(const std::string& definition_id, const std::string& name,
                               const std::string& source_unit_id);
ObjectIdentity MakeExpression(const std::string& owner_id, const std::string& syntactic_path);
ObjectIdentity MakeUseSite(const std::string& owner_id, const std::string& expression_id,
                           std::uint32_t ordinal);
ObjectIdentity MakeBitRange(const std::string& parent_id, std::int64_t hi, std::int64_t lo);

// ---------------------------------------------------------------------------
// Copy / reparent
// ---------------------------------------------------------------------------

struct IdentityTransfer {
    bool ok = false;
    std::string error;
    ObjectIdentity identity;
    // True when the transfer had to mint a different id from the source. It is
    // always true for a successful transfer: reusing the source id is the defect
    // this API exists to prevent.
    bool id_minted = false;
};

IdentityTransfer CopyInstance(const ObjectIdentity& source, const InstancePath& new_path);
IdentityTransfer ReparentInstance(const ObjectIdentity& source, const InstancePath& new_path);

// ---------------------------------------------------------------------------
// ObjectRef binding
// ---------------------------------------------------------------------------

ObjectRef ToObjectRef(const ObjectIdentity& identity, const std::string& snapshot_id,
                      const std::string& config_digest, std::uint64_t revision,
                      const std::string& expected_old_value_digest);
bool FromObjectRef(const ObjectRef& ref, ObjectIdentity* identity, std::string* error);
// The reference must describe the same object, not merely a live one.
bool RefMatchesIdentity(const ObjectRef& ref, const ObjectIdentity& identity,
                        std::string* error);

// ---------------------------------------------------------------------------
// Rematching
// ---------------------------------------------------------------------------

enum class RematchStatus {
    matched,
    ambiguous,
    // The reference has candidates but none of them carries enough evidence to
    // be the same object. Reporting a match here would let a copy or a refactor
    // inherit the old identity, so it never produces an id.
    insufficient_evidence,
    not_found,
    stale_reference,
};

struct RematchCandidate {
    std::string stable_id;
    ObjectKind kind = ObjectKind::expression;
    int score = 0;
    // True only for evidence that identifies one object on its own (its own id,
    // or its definition plus its full instance path). Everything weaker is
    // listed for the caller but cannot be acted on.
    bool matchable = false;
    std::string evidence;
};

struct RematchResult {
    RematchStatus status = RematchStatus::not_found;
    std::string matched_id;
    // Set when the match is real but the id changed. The caller must adopt the
    // new id and must not rewrite the old one.
    bool id_reassigned = false;
    std::vector<RematchCandidate> candidates;
    std::string message;
};

// `current` must be the live object set of the new revision. Two candidates with
// the same best *matchable* score make the result ambiguous; a candidate set
// that only offers weak evidence (same definition, or only the same kind) is
// reported as insufficient_evidence and leaves matched_id empty.
RematchResult RematchObjectRef(const ObjectRef& ref, const std::vector<ObjectIdentity>& current);

nlohmann::json IdentityToJson(const ObjectIdentity& identity);
bool IdentityFromJson(const nlohmann::json& json, ObjectIdentity* identity, std::string* error);

}  // namespace sigflow::graph_edit::u2
