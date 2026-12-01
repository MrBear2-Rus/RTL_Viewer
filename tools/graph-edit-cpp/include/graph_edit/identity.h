#pragma once

#include <initializer_list>
#include <string>
#include <vector>
#include <cstdint>
#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

std::string StableObjectId(const std::string& kind,
                           std::initializer_list<std::string> parts);

// U2 identities use a length-prefixed tuple so separators inside escaped HDL
// identifiers cannot make distinct scopes encode to the same input. The old
// StableObjectId remains available for existing persisted sgraph sessions.
std::string ScopedObjectId(const std::string& kind,
                           const std::vector<std::string>& scope_parts);

// A reference is meaningful only in the snapshot, configuration and draft
// revision in which it was issued. The old-value digest guards mutation.
struct ObjectRef {
    std::string snapshot_id;
    std::string config_digest;
    std::string kind;
    std::string stable_id;
    std::string definition_id;
    std::vector<std::string> instance_path;
    std::string specialization_id;
    std::string specialization_absent_reason;
    nlohmann::json bit_range = nullptr;
    std::uint64_t revision = 0;
    std::string expected_old_value_digest;
};

void to_json(nlohmann::json& json, const ObjectRef& ref);
void from_json(const nlohmann::json& json, ObjectRef& ref);
bool ValidateObjectRef(const ObjectRef& ref, std::string* error);
bool MatchesObjectRefContext(const ObjectRef& ref, const std::string& snapshot_id,
                             const std::string& config_digest, std::uint64_t revision,
                             const std::string& old_value_digest, std::string* error);

}  // namespace sigflow::graph_edit
