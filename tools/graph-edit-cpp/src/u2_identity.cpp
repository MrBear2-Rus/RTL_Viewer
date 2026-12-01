#include "graph_edit/u2_identity.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <utility>

namespace sigflow::graph_edit::u2 {
namespace {

bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

const char* const kNotParameterized = "not parameterized";

bool IsInstanceKind(ObjectKind kind) { return kind == ObjectKind::instance; }

}  // namespace

const char* ObjectKindName(ObjectKind kind) noexcept {
    switch (kind) {
        case ObjectKind::definition: return "definition";
        case ObjectKind::instance: return "instance";
        case ObjectKind::specialization: return "specialization";
        case ObjectKind::declaration: return "declaration";
        case ObjectKind::expression: return "expression";
        case ObjectKind::use_site: return "use_site";
        case ObjectKind::bit_range: return "bit_range";
    }
    return "unknown";
}

bool ParseObjectKind(const std::string& name, ObjectKind* kind) noexcept {
    if (!kind) return false;
    for (int index = 0; index <= static_cast<int>(ObjectKind::bit_range); ++index) {
        const auto candidate = static_cast<ObjectKind>(index);
        if (name == ObjectKindName(candidate)) {
            *kind = candidate;
            return true;
        }
    }
    return false;
}

std::string InstancePath::ToString() const {
    std::string text;
    for (std::size_t index = 0; index < segments.size(); ++index) {
        if (index != 0) text.push_back('/');
        text += segments[index];
    }
    return text;
}

bool InstancePath::Parse(const std::string& text, InstancePath* path, std::string* error) {
    if (!path) return Fail(error, "no path output");
    if (text.empty()) return Fail(error, "instance path is empty");
    InstancePath parsed;
    std::string segment;
    for (const char character : text) {
        if (character == '/') {
            if (segment.empty()) return Fail(error, "instance path has an empty segment");
            parsed.segments.push_back(segment);
            segment.clear();
            continue;
        }
        segment.push_back(character);
    }
    if (segment.empty()) return Fail(error, "instance path has an empty segment");
    parsed.segments.push_back(std::move(segment));
    *path = std::move(parsed);
    if (error) error->clear();
    return true;
}

std::string Specialization::Key() const {
    std::vector<std::pair<std::string, std::string>> sorted = parameters;
    std::sort(sorted.begin(), sorted.end());
    std::string key;
    for (std::size_t index = 0; index < sorted.size(); ++index) {
        if (index != 0) key.push_back(';');
        key += sorted[index].first;
        key.push_back('=');
        key += sorted[index].second;
    }
    return key;
}

std::string NormalizeSyntacticPath(const std::string& raw) {
    const auto is_space = [](char character) {
        return std::isspace(static_cast<unsigned char>(character)) != 0;
    };
    const auto is_word = [](char character) {
        return std::isalnum(static_cast<unsigned char>(character)) || character == '_' ||
               character == '$';
    };
    std::string normalized;
    normalized.reserve(raw.size());
    std::size_t index = 0;
    while (index < raw.size()) {
        const char character = raw[index];
        if (character == '\\') {
            // A Verilog escaped identifier runs to the next whitespace and that
            // whitespace is what terminates it. It is preserved as one canonical
            // space, so `\foo bar` (identifier foo, then bar) can never collapse
            // into `\foobar` (identifier foobar).
            normalized.push_back('\\');
            ++index;
            const std::size_t start = index;
            while (index < raw.size() && !is_space(raw[index])) {
                normalized.push_back(raw[index]);
                ++index;
            }
            if (index == start) return std::string{};
            if (index >= raw.size()) break;  // end of input terminates the name
            while (index < raw.size() && is_space(raw[index])) ++index;
            normalized.push_back(' ');
            continue;
        }
        if (!is_space(character)) {
            normalized.push_back(character);
            ++index;
            continue;
        }
        std::size_t next = index;
        while (next < raw.size() && is_space(raw[next])) ++next;
        // Whitespace between two word characters separates two identifiers and
        // therefore carries meaning; anywhere else it is formatting.
        const bool previous_word = !normalized.empty() &&
                                   (is_word(normalized.back()) || normalized.back() == ']' ||
                                    normalized.back() == ')');
        const bool next_word =
            next < raw.size() && (is_word(raw[next]) || raw[next] == '\\');
        if (previous_word && next_word) normalized.push_back(' ');
        index = next;
    }
    return normalized;
}

std::string DefinitionId(const std::string& module_name, const std::string& source_unit_id) {
    return ScopedObjectId("definition", {module_name, source_unit_id});
}

std::string InstanceId(const std::string& definition_id, const InstancePath& path) {
    std::vector<std::string> scope{definition_id};
    scope.insert(scope.end(), path.segments.begin(), path.segments.end());
    return ScopedObjectId("instance", scope);
}

std::string SpecializationId(const std::string& definition_id, const Specialization& bind) {
    return ScopedObjectId("specialization", {definition_id, bind.Key()});
}

std::string DeclarationId(const std::string& definition_id, const std::string& declaration_name,
                          const std::string& source_unit_id) {
    return ScopedObjectId("declaration", {definition_id, declaration_name, source_unit_id});
}

std::string ExpressionId(const std::string& owner_id, const std::string& syntactic_path) {
    const std::string normalized = NormalizeSyntacticPath(syntactic_path);
    if (normalized.empty()) return std::string{};
    return ScopedObjectId("expression", {owner_id, normalized});
}

std::string UseSiteId(const std::string& owner_id, const std::string& expression_id,
                      std::uint32_t ordinal) {
    return ScopedObjectId("use_site", {owner_id, expression_id, std::to_string(ordinal)});
}

std::string BitRangeId(const std::string& parent_id, std::int64_t hi, std::int64_t lo) {
    return ScopedObjectId("bit_range",
                          {parent_id, std::to_string(hi), std::to_string(lo)});
}

bool ValidateObjectIdentity(const ObjectIdentity& identity, std::string* error) {
    if (identity.stable_id.empty()) return Fail(error, "object identity has no stable id");
    if (identity.specialization_id.empty() == identity.specialization_absent_reason.empty()) {
        return Fail(error,
                    "provide either a specialization id or its absence reason, not both or neither");
    }
    switch (identity.kind) {
        case ObjectKind::definition:
            if (!identity.instance_path.Empty()) {
                return Fail(error, "a definition identity has no instance path");
            }
            break;
        case ObjectKind::instance:
            if (identity.definition_id.empty()) {
                return Fail(error, "an instance identity needs its definition id");
            }
            if (identity.instance_path.Empty()) {
                return Fail(error, "an instance identity needs a non-empty instance path");
            }
            break;
        case ObjectKind::specialization:
            if (identity.definition_id.empty()) {
                return Fail(error, "a specialization identity needs its definition id");
            }
            if (identity.specialization_id.empty()) {
                return Fail(error, "a specialization identity needs a specialization id");
            }
            break;
        case ObjectKind::declaration:
        case ObjectKind::expression:
        case ObjectKind::use_site:
        case ObjectKind::bit_range:
            break;
    }
    for (const auto& segment : identity.instance_path.segments) {
        if (segment.empty()) return Fail(error, "instance path contains an empty segment");
    }
    const bool has_range = !identity.bit_range.is_null();
    if (identity.kind == ObjectKind::bit_range) {
        if (!has_range || !identity.bit_range.is_array() || identity.bit_range.size() != 2 ||
            !identity.bit_range[0].is_number_integer() ||
            !identity.bit_range[1].is_number_integer()) {
            return Fail(error, "a bit-range identity needs an integer [hi, lo] pair");
        }
    } else if (has_range) {
        return Fail(error, "only a bit-range identity carries a bit range");
    }
    if (error) error->clear();
    return true;
}

ObjectIdentity MakeDefinition(const std::string& module_name, const std::string& source_unit_id) {
    ObjectIdentity identity;
    identity.kind = ObjectKind::definition;
    identity.stable_id = DefinitionId(module_name, source_unit_id);
    identity.specialization_absent_reason = kNotParameterized;
    return identity;
}

ObjectIdentity MakeInstance(const std::string& definition_id, const InstancePath& path,
                            const std::string& specialization_id,
                            const std::string& specialization_absent_reason) {
    ObjectIdentity identity;
    identity.kind = ObjectKind::instance;
    identity.stable_id = InstanceId(definition_id, path);
    identity.definition_id = definition_id;
    identity.instance_path = path;
    identity.specialization_id = specialization_id;
    identity.specialization_absent_reason = specialization_absent_reason;
    return identity;
}

ObjectIdentity MakeDeclaration(const std::string& definition_id, const std::string& name,
                               const std::string& source_unit_id) {
    ObjectIdentity identity;
    identity.kind = ObjectKind::declaration;
    identity.stable_id = DeclarationId(definition_id, name, source_unit_id);
    identity.definition_id = definition_id;
    identity.specialization_absent_reason = kNotParameterized;
    return identity;
}

ObjectIdentity MakeExpression(const std::string& owner_id, const std::string& syntactic_path) {
    ObjectIdentity identity;
    identity.kind = ObjectKind::expression;
    identity.stable_id = ExpressionId(owner_id, syntactic_path);
    identity.definition_id = owner_id;
    identity.specialization_absent_reason = kNotParameterized;
    return identity;
}

ObjectIdentity MakeUseSite(const std::string& owner_id, const std::string& expression_id,
                           std::uint32_t ordinal) {
    ObjectIdentity identity;
    identity.kind = ObjectKind::use_site;
    identity.stable_id = UseSiteId(owner_id, expression_id, ordinal);
    identity.definition_id = owner_id;
    identity.specialization_absent_reason = kNotParameterized;
    return identity;
}

ObjectIdentity MakeBitRange(const std::string& parent_id, std::int64_t hi, std::int64_t lo) {
    ObjectIdentity identity;
    identity.kind = ObjectKind::bit_range;
    identity.stable_id = BitRangeId(parent_id, hi, lo);
    identity.definition_id = parent_id;
    identity.specialization_absent_reason = kNotParameterized;
    identity.bit_range = nlohmann::json::array({hi, lo});
    return identity;
}

// ---------------------------------------------------------------------------
// Copy / reparent
// ---------------------------------------------------------------------------

IdentityTransfer CopyInstance(const ObjectIdentity& source, const InstancePath& new_path) {
    IdentityTransfer result;
    if (!IsInstanceKind(source.kind)) {
        result.error = "only an instance identity can be copied";
        return result;
    }
    std::string identity_error;
    if (!ValidateObjectIdentity(source, &identity_error)) {
        result.error = "source identity is invalid: " + identity_error;
        return result;
    }
    if (new_path.Empty()) {
        result.error = "a copy needs a non-empty instance path";
        return result;
    }
    ObjectIdentity copied = source;
    copied.instance_path = new_path;
    copied.stable_id = InstanceId(source.definition_id, new_path);
    if (copied.stable_id == source.stable_id) {
        result.error = "a copy must not reuse the source identity; give the copy its own path";
        return result;
    }
    result.identity = std::move(copied);
    result.id_minted = true;
    result.ok = true;
    return result;
}

IdentityTransfer ReparentInstance(const ObjectIdentity& source, const InstancePath& new_path) {
    IdentityTransfer result;
    if (!IsInstanceKind(source.kind)) {
        result.error = "only an instance identity can be reparented";
        return result;
    }
    if (new_path.Empty() || source.instance_path.Empty()) {
        result.error = "reparenting needs both a source and a target instance path";
        return result;
    }
    if (new_path.segments.back() != source.instance_path.segments.back()) {
        result.error = "reparenting must keep the instance name; use a copy to rename";
        return result;
    }
    if (new_path.segments == source.instance_path.segments) {
        result.error = "reparenting to the same path would reuse the source identity";
        return result;
    }
    IdentityTransfer copied = CopyInstance(source, new_path);
    if (!copied.ok) return copied;
    return copied;
}

// ---------------------------------------------------------------------------
// ObjectRef binding
// ---------------------------------------------------------------------------

ObjectRef ToObjectRef(const ObjectIdentity& identity, const std::string& snapshot_id,
                      const std::string& config_digest, std::uint64_t revision,
                      const std::string& expected_old_value_digest) {
    ObjectRef ref;
    ref.snapshot_id = snapshot_id;
    ref.config_digest = config_digest;
    ref.kind = ObjectKindName(identity.kind);
    ref.stable_id = identity.stable_id;
    ref.definition_id = identity.definition_id;
    ref.instance_path = identity.instance_path.segments;
    ref.specialization_id = identity.specialization_id;
    ref.specialization_absent_reason = identity.specialization_absent_reason;
    ref.bit_range = identity.bit_range;
    ref.revision = revision;
    ref.expected_old_value_digest = expected_old_value_digest;
    return ref;
}

bool FromObjectRef(const ObjectRef& ref, ObjectIdentity* identity, std::string* error) {
    if (!identity) return Fail(error, "no identity output");
    std::string ref_error;
    if (!ValidateObjectRef(ref, &ref_error)) return Fail(error, ref_error);
    ObjectIdentity parsed;
    if (!ParseObjectKind(ref.kind, &parsed.kind)) return Fail(error, "unknown object kind");
    parsed.stable_id = ref.stable_id;
    parsed.definition_id = ref.definition_id;
    parsed.instance_path.segments = ref.instance_path;
    parsed.specialization_id = ref.specialization_id;
    parsed.specialization_absent_reason = ref.specialization_absent_reason;
    parsed.bit_range = ref.bit_range;
    if (!ValidateObjectIdentity(parsed, error)) return false;
    *identity = std::move(parsed);
    return true;
}

bool RefMatchesIdentity(const ObjectRef& ref, const ObjectIdentity& identity,
                        std::string* error) {
    std::string ref_error;
    if (!ValidateObjectRef(ref, &ref_error)) return Fail(error, ref_error);
    std::string identity_error;
    if (!ValidateObjectIdentity(identity, &identity_error)) {
        return Fail(error, "identity is invalid: " + identity_error);
    }
    if (ref.kind != ObjectKindName(identity.kind)) {
        return Fail(error, "reference kind '" + ref.kind + "' does not describe a " +
                               ObjectKindName(identity.kind));
    }
    if (ref.stable_id != identity.stable_id) {
        return Fail(error, "reference does not name this object");
    }
    if (ref.definition_id != identity.definition_id) {
        return Fail(error, "reference names a different owning definition");
    }
    if (ref.instance_path != identity.instance_path.segments) {
        return Fail(error, "reference names a different instance path");
    }
    if (ref.specialization_id != identity.specialization_id) {
        return Fail(error, "reference names a different specialization");
    }
    if (ref.bit_range != identity.bit_range) {
        return Fail(error, "reference names a different bit range");
    }
    if (error) error->clear();
    return true;
}

// ---------------------------------------------------------------------------
// Rematching
// ---------------------------------------------------------------------------

RematchResult RematchObjectRef(const ObjectRef& ref, const std::vector<ObjectIdentity>& current) {
    RematchResult result;
    std::string ref_error;
    if (!ValidateObjectRef(ref, &ref_error)) {
        result.status = RematchStatus::stale_reference;
        result.message = ref_error;
        return result;
    }
    ObjectKind wanted = ObjectKind::expression;
    if (!ParseObjectKind(ref.kind, &wanted)) {
        result.status = RematchStatus::stale_reference;
        result.message = "unknown object kind";
        return result;
    }

    std::vector<RematchCandidate> scored;
    for (const auto& identity : current) {
        if (identity.kind != wanted) continue;
        RematchCandidate candidate;
        candidate.stable_id = identity.stable_id;
        candidate.kind = identity.kind;
        if (identity.stable_id == ref.stable_id) {
            candidate.score = 100;
            candidate.matchable = true;
            candidate.evidence = "stable-id";
        } else if (wanted == ObjectKind::instance && !ref.definition_id.empty() &&
                   !ref.instance_path.empty() &&
                   identity.definition_id == ref.definition_id &&
                   identity.instance_path.segments == ref.instance_path) {
            candidate.score = 60;
            candidate.matchable = true;
            candidate.evidence = "instance-path";
        } else if (!ref.definition_id.empty() && identity.definition_id == ref.definition_id) {
            // Same definition is not identity: every copy, every sibling
            // instance and every refactored clone shares it.
            candidate.score = 20;
            candidate.matchable = false;
            candidate.evidence = "definition";
        } else {
            continue;
        }
        scored.push_back(std::move(candidate));
    }

    if (scored.empty()) {
        result.status = RematchStatus::not_found;
        result.message = "no object of the referenced kind matches the reference";
        return result;
    }

    int best_matchable = 0;
    for (const auto& candidate : scored) {
        if (candidate.matchable) best_matchable = std::max(best_matchable, candidate.score);
    }
    if (best_matchable == 0) {
        // Candidates exist but none of them is the referenced object. Returning
        // one would let a copy or a refactor inherit the old identity.
        result.status = RematchStatus::insufficient_evidence;
        result.candidates = std::move(scored);
        result.message =
            "the reference only matches objects of the same kind or definition; "
            "that is not enough evidence to keep or reassign the identity";
        return result;
    }

    std::vector<RematchCandidate> winners;
    for (const auto& candidate : scored) {
        if (candidate.matchable && candidate.score == best_matchable) winners.push_back(candidate);
    }
    if (winners.size() > 1) {
        result.status = RematchStatus::ambiguous;
        result.candidates = std::move(scored);
        result.message = "the reference matches " + std::to_string(winners.size()) +
                         " objects equally well; refusing to reuse the old id";
        return result;
    }
    result.status = RematchStatus::matched;
    result.matched_id = winners.front().stable_id;
    result.id_reassigned = result.matched_id != ref.stable_id;
    result.candidates = std::move(scored);
    if (result.id_reassigned) {
        result.message = "the object was found under a different id; adopt the new id";
    }
    return result;
}

nlohmann::json IdentityToJson(const ObjectIdentity& identity) {
    nlohmann::json document = nlohmann::json::object();
    document["schema"] = "sigflow.object-identity/1";
    document["kind"] = ObjectKindName(identity.kind);
    document["stable_id"] = identity.stable_id;
    document["definition_id"] = identity.definition_id;
    document["instance_path"] = identity.instance_path.segments;
    document["specialization_id"] = identity.specialization_id.empty()
                                        ? nlohmann::json(nullptr)
                                        : nlohmann::json(identity.specialization_id);
    document["specialization_absent_reason"] = identity.specialization_absent_reason;
    document["bit_range"] = identity.bit_range;
    return document;
}

bool IdentityFromJson(const nlohmann::json& json, ObjectIdentity* identity, std::string* error) {
    if (!identity) return Fail(error, "no identity output");
    if (!json.is_object()) return Fail(error, "object identity must be a JSON object");
    if (json.value("schema", std::string{}) != "sigflow.object-identity/1") {
        return Fail(error, "unsupported object identity schema");
    }
    ObjectIdentity parsed;
    if (!ParseObjectKind(json.value("kind", std::string{}), &parsed.kind)) {
        return Fail(error, "unknown object kind");
    }
    parsed.stable_id = json.value("stable_id", std::string{});
    parsed.definition_id = json.value("definition_id", std::string{});
    const auto path = json.find("instance_path");
    if (path != json.end()) {
        if (!path->is_array()) return Fail(error, "instance_path must be an array");
        for (const auto& segment : *path) {
            if (!segment.is_string()) return Fail(error, "instance_path holds a non-string");
            parsed.instance_path.segments.push_back(segment.get<std::string>());
        }
    }
    const auto specialization = json.find("specialization_id");
    if (specialization != json.end() && !specialization->is_null()) {
        if (!specialization->is_string()) return Fail(error, "specialization_id must be a string");
        parsed.specialization_id = specialization->get<std::string>();
    }
    parsed.specialization_absent_reason = json.value("specialization_absent_reason", std::string{});
    const auto bit_range = json.find("bit_range");
    if (bit_range != json.end()) parsed.bit_range = *bit_range;
    if (!ValidateObjectIdentity(parsed, error)) return false;
    *identity = std::move(parsed);
    return true;
}

}  // namespace sigflow::graph_edit::u2
