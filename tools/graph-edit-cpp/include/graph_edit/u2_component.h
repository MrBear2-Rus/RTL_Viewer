#pragma once

// U2.7 -- component library contract.
//
// A component definition is a *locked* artefact: library id, library version,
// parameterised ports, clock/reset roles, declared semantic/emission/proof
// capabilities, symbol and dependencies. Locking computes one library digest so
// a version drift cannot pass silently.
//
// Two honesty rules are enforced rather than documented:
//   * a definition may only claim a capability it can actually serve -- claiming
//     emission without an emitter, or proof without a checker, is rejected;
//   * the symbol contributes nothing to the semantic digest, so redrawing a
//     component never changes its semantic identity (G2).
//
// Instances are identified by definition + instance path, so a copy always gets
// a new id. A fragment carries provenance, and an extracted fragment may not
// present its history as the new object's own source mapping.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

#include "graph_edit/u2_identity.h"
#include "graph_edit/u2_types.h"

namespace sigflow::graph_edit::u2 {

enum class PortDirection { input, output, inout, unknown };
enum class PortRole { data, clock, reset, enable, unknown };
enum class SymbolSide { left, right, top, bottom, unknown };
enum class ComponentCapability { semantics, emission, proof, simulation };

const char* PortDirectionName(PortDirection direction) noexcept;
const char* PortRoleName(PortRole role) noexcept;
const char* SymbolSideName(SymbolSide side) noexcept;
const char* ComponentCapabilityName(ComponentCapability capability) noexcept;
bool ParsePortDirection(const std::string& name, PortDirection* direction) noexcept;
bool ParsePortRole(const std::string& name, PortRole* role) noexcept;
bool ParseSymbolSide(const std::string& name, SymbolSide* side) noexcept;
bool ParseComponentCapability(const std::string& name, ComponentCapability* capability) noexcept;

struct ParamSpec {
    std::string name;
    DataType type;
    std::string default_value;
    bool required = false;
};

struct PortDecl {
    std::string name;
    PortDirection direction = PortDirection::unknown;
    PortRole role = PortRole::data;
    DataType type;
    bool required = true;
    std::string default_connection;
    // When set, the port width is the value of this parameter for the instance
    // being resolved. `type.width` is then only a placeholder and must not be
    // treated as the port's width.
    std::string width_param;
};

struct SymbolPin {
    std::string port;
    SymbolSide side = SymbolSide::left;
    double offset = 0.0;
};

struct SymbolModel {
    std::string shape = "rectangle";
    std::string view_box;
    std::vector<SymbolPin> pins;
};

struct ComponentDependency {
    std::string component_id;
    std::string minimum_version;
};

struct ComponentDefinition {
    std::string id;
    std::string library_id;
    std::string library_version;
    std::string name;
    std::string version;
    std::vector<ParamSpec> parameters;
    std::vector<PortDecl> ports;
    std::vector<ComponentCapability> capabilities;
    SymbolModel symbol;
    std::vector<ComponentDependency> dependencies;
    // Non-empty only when the capability is real.
    std::string emit_function;
    std::string proof_checker;
    std::string semantic_digest;
};

std::string ComponentDefinitionId(const std::string& library_id, const std::string& name,
                                  const std::string& version);
std::string ComponentInstanceId(const std::string& definition_id, const InstancePath& path);

// Symbol excluded on purpose: geometry is not semantics.
std::string ComponentSemanticDigest(const ComponentDefinition& definition);
bool ValidateComponentDefinition(const ComponentDefinition& definition, std::string* error);

// Resolves every port against one parameter binding set (instance bindings win
// over the parameter defaults). A width taken from a parameter must resolve to a
// positive decimal integer; anything else is an error rather than a width guess.
bool ResolvePorts(const ComponentDefinition& definition,
                  const std::vector<std::pair<std::string, std::string>>& bindings,
                  std::vector<PortDecl>* ports, std::string* error);
// True when any port takes its width from a parameter, which makes a per-input
// truth table proof undefined.
bool HasParameterizedPorts(const ComponentDefinition& definition);

struct LockedLibrary {
    std::string library_id;
    std::string library_version;
    std::string library_digest;
    std::vector<ComponentDefinition> definitions;

    const ComponentDefinition* Find(const std::string& definition_id) const;
};

bool LockLibrary(const std::string& library_id, const std::string& library_version,
                 const std::vector<ComponentDefinition>& definitions, LockedLibrary* locked,
                 std::string* error);
bool ValidateLockedLibrary(const LockedLibrary& library, std::string* error);
// Refuses a library whose version or content digest drifted from the locked one.
bool CheckLibraryLock(const LockedLibrary& library, const std::string& expected_version,
                      const std::string& expected_digest, std::string* error);

struct ComponentInstance {
    std::string id;
    std::string definition_id;
    std::string library_id;
    std::string library_version;
    InstancePath instance_path;
    std::vector<std::pair<std::string, std::string>> parameter_bindings;
    std::vector<std::pair<std::string, std::string>> port_bindings;
    // The design object this instance stands for, in the engine's identity
    // space. Empty means "a library instance with no design object yet". A copy
    // never inherits it, so one object cannot be claimed twice.
    std::string object_id;
};

bool ValidateComponentInstance(const ComponentInstance& instance, const LockedLibrary& library,
                               std::string* error);

struct InstanceCopy {
    bool ok = false;
    std::string error;
    ComponentInstance instance;
    bool id_minted = false;
};

// A copy always receives a fresh id derived from its own instance path.
InstanceCopy CopyComponentInstance(const ComponentInstance& source, const InstancePath& new_path);

enum class ProvenanceKind { authored, extracted, imported, unknown };

const char* ProvenanceKindName(ProvenanceKind kind) noexcept;
bool ParseProvenanceKind(const std::string& name, ProvenanceKind* kind) noexcept;

struct Provenance {
    ProvenanceKind kind = ProvenanceKind::unknown;
    std::string source_component_id;
    std::string source_reference;
};

// One recorded revision of a fragment. A fragment is an append-only history: an
// edit adds a revision, an undo adds a revision that restores an earlier content,
// and a fork starts a new identity whose first revision names where it came from.
struct FragmentRevision {
    std::uint32_t version = 1;
    std::string content;
    std::string digest;
    // "create", "edit", "undo", "fork", or "migrated" for a document that predates
    // the history format.
    std::string action;
    Provenance provenance;
};

struct ComponentFragment {
    std::string id;
    std::string definition_id;
    std::string content;
    Provenance provenance;
    // Current head of the history, mirrored for convenience.
    std::uint32_t version = 1;
    std::string digest;
    std::vector<FragmentRevision> history;
};

// An extracted fragment must name where it came from, and must not point at its
// own definition: that would present history as the new object's source mapping.
bool ValidateFragmentProvenance(const ComponentFragment& fragment, const LockedLibrary& library,
                                std::string* error);

nlohmann::json ComponentDefinitionToJson(const ComponentDefinition& definition);
bool ComponentDefinitionFromJson(const nlohmann::json& json, ComponentDefinition* definition,
                                 std::string* error);

}  // namespace sigflow::graph_edit::u2
