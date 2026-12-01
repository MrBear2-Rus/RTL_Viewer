#include "graph_edit/u2_component.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

#include "graph_edit/u2_layers.h"

namespace sigflow::graph_edit::u2 {
namespace {

bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

bool HasCapability(const ComponentDefinition& definition, ComponentCapability capability) {
    for (const auto capability_entry : definition.capabilities) {
        if (capability_entry == capability) return true;
    }
    return false;
}

nlohmann::json CapabilitiesToJson(const std::vector<ComponentCapability>& capabilities) {
    std::vector<std::string> names;
    names.reserve(capabilities.size());
    for (const auto capability : capabilities) names.emplace_back(ComponentCapabilityName(capability));
    std::sort(names.begin(), names.end());
    return nlohmann::json(names);
}

nlohmann::json PortsToJson(const std::vector<PortDecl>& ports) {
    nlohmann::json array = nlohmann::json::array();
    for (const auto& port : ports) {
        nlohmann::json entry = nlohmann::json::object();
        entry["name"] = port.name;
        entry["direction"] = PortDirectionName(port.direction);
        entry["role"] = PortRoleName(port.role);
        entry["type"] = DataTypeToJson(port.type);
        entry["required"] = port.required;
        entry["default_connection"] = port.default_connection;
        if (!port.width_param.empty()) entry["width_param"] = port.width_param;
        array.push_back(std::move(entry));
    }
    return array;
}

nlohmann::json ParamsToJson(const std::vector<ParamSpec>& parameters) {
    nlohmann::json array = nlohmann::json::array();
    for (const auto& parameter : parameters) {
        nlohmann::json entry = nlohmann::json::object();
        entry["name"] = parameter.name;
        entry["type"] = DataTypeToJson(parameter.type);
        entry["required"] = parameter.required;
        entry["default_value"] = parameter.default_value;
        array.push_back(std::move(entry));
    }
    return array;
}

}  // namespace

const char* PortDirectionName(PortDirection direction) noexcept {
    switch (direction) {
        case PortDirection::input: return "input";
        case PortDirection::output: return "output";
        case PortDirection::inout: return "inout";
        case PortDirection::unknown: return "unknown";
    }
    return "unknown";
}

const char* PortRoleName(PortRole role) noexcept {
    switch (role) {
        case PortRole::data: return "data";
        case PortRole::clock: return "clock";
        case PortRole::reset: return "reset";
        case PortRole::enable: return "enable";
        case PortRole::unknown: return "unknown";
    }
    return "unknown";
}

const char* SymbolSideName(SymbolSide side) noexcept {
    switch (side) {
        case SymbolSide::left: return "left";
        case SymbolSide::right: return "right";
        case SymbolSide::top: return "top";
        case SymbolSide::bottom: return "bottom";
        case SymbolSide::unknown: return "unknown";
    }
    return "unknown";
}

const char* ComponentCapabilityName(ComponentCapability capability) noexcept {
    switch (capability) {
        case ComponentCapability::semantics: return "semantics";
        case ComponentCapability::emission: return "emission";
        case ComponentCapability::proof: return "proof";
        case ComponentCapability::simulation: return "simulation";
    }
    return "unknown";
}

bool ParsePortDirection(const std::string& name, PortDirection* direction) noexcept {
    if (!direction) return false;
    for (int index = 0; index <= static_cast<int>(PortDirection::unknown); ++index) {
        const auto candidate = static_cast<PortDirection>(index);
        if (name == PortDirectionName(candidate)) {
            *direction = candidate;
            return true;
        }
    }
    return false;
}

bool ParsePortRole(const std::string& name, PortRole* role) noexcept {
    if (!role) return false;
    for (int index = 0; index <= static_cast<int>(PortRole::unknown); ++index) {
        const auto candidate = static_cast<PortRole>(index);
        if (name == PortRoleName(candidate)) {
            *role = candidate;
            return true;
        }
    }
    return false;
}

bool ParseSymbolSide(const std::string& name, SymbolSide* side) noexcept {
    if (!side) return false;
    for (int index = 0; index <= static_cast<int>(SymbolSide::unknown); ++index) {
        const auto candidate = static_cast<SymbolSide>(index);
        if (name == SymbolSideName(candidate)) {
            *side = candidate;
            return true;
        }
    }
    return false;
}

bool ParseComponentCapability(const std::string& name,
                              ComponentCapability* capability) noexcept {
    if (!capability) return false;
    for (int index = 0; index <= static_cast<int>(ComponentCapability::simulation); ++index) {
        const auto candidate = static_cast<ComponentCapability>(index);
        if (name == ComponentCapabilityName(candidate)) {
            *capability = candidate;
            return true;
        }
    }
    return false;
}

const char* ProvenanceKindName(ProvenanceKind kind) noexcept {
    switch (kind) {
        case ProvenanceKind::authored: return "authored";
        case ProvenanceKind::extracted: return "extracted";
        case ProvenanceKind::imported: return "imported";
        case ProvenanceKind::unknown: return "unknown";
    }
    return "unknown";
}

bool ParseProvenanceKind(const std::string& name, ProvenanceKind* kind) noexcept {
    if (!kind) return false;
    for (int index = 0; index <= static_cast<int>(ProvenanceKind::unknown); ++index) {
        const auto candidate = static_cast<ProvenanceKind>(index);
        if (name == ProvenanceKindName(candidate)) {
            *kind = candidate;
            return true;
        }
    }
    return false;
}

std::string ComponentDefinitionId(const std::string& library_id, const std::string& name,
                                  const std::string& version) {
    return ScopedObjectId("component_definition", {library_id, name, version});
}

std::string ComponentInstanceId(const std::string& definition_id, const InstancePath& path) {
    std::vector<std::string> scope{definition_id};
    scope.insert(scope.end(), path.segments.begin(), path.segments.end());
    return ScopedObjectId("component_instance", scope);
}

std::string ComponentSemanticDigest(const ComponentDefinition& definition) {
    nlohmann::json document = nlohmann::json::object();
    document["library_id"] = definition.library_id;
    document["library_version"] = definition.library_version;
    document["name"] = definition.name;
    document["version"] = definition.version;
    document["parameters"] = ParamsToJson(definition.parameters);
    document["ports"] = PortsToJson(definition.ports);
    document["capabilities"] = CapabilitiesToJson(definition.capabilities);
    document["emit_function"] = definition.emit_function;
    document["proof_checker"] = definition.proof_checker;
    nlohmann::json dependencies = nlohmann::json::array();
    for (const auto& dependency : definition.dependencies) {
        dependencies.push_back(nlohmann::json{{"component_id", dependency.component_id},
                                             {"minimum_version", dependency.minimum_version}});
    }
    document["dependencies"] = std::move(dependencies);
    return JsonDigest(document);
}

bool ValidateComponentDefinition(const ComponentDefinition& definition, std::string* error) {
    if (definition.library_id.empty()) return Fail(error, "component definition has no library id");
    if (definition.library_version.empty()) {
        return Fail(error, "component definition has no library version");
    }
    if (definition.name.empty()) return Fail(error, "component definition has no name");
    if (definition.version.empty()) return Fail(error, "component definition has no version");
    const std::string expected =
        ComponentDefinitionId(definition.library_id, definition.name, definition.version);
    if (definition.id != expected) {
        return Fail(error, "component definition id does not match its library/name/version");
    }

    std::set<std::string> port_names;
    for (const auto& port : definition.ports) {
        if (port.name.empty()) return Fail(error, "component definition has an unnamed port");
        if (!port_names.insert(port.name).second) {
            return Fail(error, "duplicate port '" + port.name + "'");
        }
        if (port.direction == PortDirection::unknown) {
            return Fail(error, "port '" + port.name + "' has no direction");
        }
        if (port.role == PortRole::unknown) {
            return Fail(error, "port '" + port.name + "' has no role");
        }
        if ((port.role == PortRole::clock || port.role == PortRole::reset ||
             port.role == PortRole::enable) &&
            port.direction != PortDirection::input) {
            return Fail(error, "port '" + port.name + "' carries the " + PortRoleName(port.role) +
                                   " role but is not an input");
        }
        std::string type_error;
        if (!ValidateDataType(port.type, &type_error)) {
            return Fail(error, "port '" + port.name + "': " + type_error);
        }
        if (!port.width_param.empty()) {
            bool declared = false;
            for (const auto& parameter : definition.parameters) {
                if (parameter.name == port.width_param) declared = true;
            }
            if (!declared) {
                return Fail(error, "port '" + port.name + "' takes its width from undeclared "
                                   "parameter '" + port.width_param + "'");
            }
        }
    }

    std::set<std::string> parameter_names;
    for (const auto& parameter : definition.parameters) {
        if (parameter.name.empty()) {
            return Fail(error, "component definition has an unnamed parameter");
        }
        if (!parameter_names.insert(parameter.name).second) {
            return Fail(error, "duplicate parameter '" + parameter.name + "'");
        }
        std::string type_error;
        if (!ValidateDataType(parameter.type, &type_error)) {
            return Fail(error, "parameter '" + parameter.name + "': " + type_error);
        }
        if (parameter.required && !parameter.default_value.empty()) {
            return Fail(error, "required parameter '" + parameter.name +
                                   "' must not carry a default value");
        }
    }

    if (definition.capabilities.empty()) {
        return Fail(error, "component definition declares no capability");
    }
    std::set<int> seen_capabilities;
    for (const auto capability : definition.capabilities) {
        if (!seen_capabilities.insert(static_cast<int>(capability)).second) {
            return Fail(error, "duplicate capability '" +
                                   std::string(ComponentCapabilityName(capability)) + "'");
        }
    }
    if (HasCapability(definition, ComponentCapability::emission) &&
        definition.emit_function.empty()) {
        return Fail(error, "component claims the emission capability without an emitter");
    }
    if (!definition.emit_function.empty() &&
        !HasCapability(definition, ComponentCapability::emission)) {
        return Fail(error, "component has an emitter but does not declare the emission capability");
    }
    if (HasCapability(definition, ComponentCapability::proof) &&
        definition.proof_checker.empty()) {
        return Fail(error, "component claims the proof capability without a checker");
    }
    if (!definition.proof_checker.empty() &&
        !HasCapability(definition, ComponentCapability::proof)) {
        return Fail(error, "component has a proof checker but does not declare the proof capability");
    }

    for (const auto& dependency : definition.dependencies) {
        if (dependency.component_id.empty()) {
            return Fail(error, "component has a dependency with no component id");
        }
        if (dependency.component_id == definition.id) {
            return Fail(error, "component depends on itself");
        }
        if (dependency.minimum_version.empty()) {
            return Fail(error, "dependency '" + dependency.component_id + "' has no version");
        }
    }

    for (const auto& pin : definition.symbol.pins) {
        if (port_names.count(pin.port) == 0) {
            return Fail(error, "symbol pin '" + pin.port + "' names no declared port");
        }
    }

    if (!definition.semantic_digest.empty() &&
        definition.semantic_digest != ComponentSemanticDigest(definition)) {
        return Fail(error, "component semantic digest does not match its definition");
    }
    if (error) error->clear();
    return true;
}

namespace {

// A width taken from a parameter must be a positive decimal integer. Refusing
// anything else keeps the port shape undefined instead of guessing a width.
bool ParseWidthValue(const std::string& text, std::uint32_t* width) {
    if (text.empty() || text.size() > 6) return false;
    std::uint32_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') return false;
        value = value * 10 + static_cast<std::uint32_t>(character - '0');
    }
    if (value == 0) return false;
    *width = value;
    return true;
}

}  // namespace

bool ResolvePorts(const ComponentDefinition& definition,
                  const std::vector<std::pair<std::string, std::string>>& bindings,
                  std::vector<PortDecl>* ports, std::string* error) {
    if (!ports) return Fail(error, "no port output");
    std::map<std::string, std::string> values;
    for (const auto& parameter : definition.parameters) {
        values[parameter.name] = parameter.default_value;
    }
    for (const auto& binding : bindings) {
        if (values.find(binding.first) == values.end()) {
            return Fail(error, "instance binds undeclared parameter '" + binding.first + "'");
        }
        values[binding.first] = binding.second;
    }
    ports->clear();
    ports->reserve(definition.ports.size());
    for (const auto& port : definition.ports) {
        PortDecl resolved = port;
        if (!port.width_param.empty()) {
            const auto found = values.find(port.width_param);
            if (found == values.end()) {
                return Fail(error, "port '" + port.name + "' takes its width from undeclared "
                                   "parameter '" + port.width_param + "'");
            }
            std::uint32_t width = 0;
            if (!ParseWidthValue(found->second, &width)) {
                return Fail(error, "port '" + port.name + "' needs parameter '" +
                                       port.width_param + "' to be a positive integer, but it is '" +
                                       found->second + "'");
            }
            resolved.type.width = width;
            resolved.type.packed_dims.clear();
        }
        ports->push_back(std::move(resolved));
    }
    if (error) error->clear();
    return true;
}

bool HasParameterizedPorts(const ComponentDefinition& definition) {
    for (const auto& port : definition.ports) {
        if (!port.width_param.empty()) return true;
    }
    return false;
}

const ComponentDefinition* LockedLibrary::Find(const std::string& definition_id) const {
    for (const auto& definition : definitions) {
        if (definition.id == definition_id) return &definition;
    }
    return nullptr;
}

bool LockLibrary(const std::string& library_id, const std::string& library_version,
                 const std::vector<ComponentDefinition>& definitions, LockedLibrary* locked,
                 std::string* error) {
    if (!locked) return Fail(error, "no locked library output");
    if (library_id.empty()) return Fail(error, "library lock needs a library id");
    if (library_version.empty()) return Fail(error, "library lock needs a library version");
    if (definitions.empty()) return Fail(error, "library lock needs at least one definition");

    std::vector<ComponentDefinition> normalised = definitions;
    std::sort(normalised.begin(), normalised.end(),
              [](const ComponentDefinition& lhs, const ComponentDefinition& rhs) {
                  return lhs.id < rhs.id;
              });
    std::set<std::string> ids;
    nlohmann::json digest_document = nlohmann::json::array();
    for (auto& definition : normalised) {
        if (definition.library_id != library_id) {
            return Fail(error, "definition '" + definition.id + "' belongs to library '" +
                                   definition.library_id + "'");
        }
        if (definition.library_version != library_version) {
            return Fail(error, "definition '" + definition.id + "' belongs to library version '" +
                                   definition.library_version + "'");
        }
        std::string definition_error;
        if (!ValidateComponentDefinition(definition, &definition_error)) {
            return Fail(error, "definition '" + definition.id + "': " + definition_error);
        }
        if (!ids.insert(definition.id).second) {
            return Fail(error, "duplicate definition id '" + definition.id + "'");
        }
        if (definition.semantic_digest.empty()) {
            definition.semantic_digest = ComponentSemanticDigest(definition);
        }
        digest_document.push_back(
            nlohmann::json{{"id", definition.id}, {"digest", definition.semantic_digest}});
    }
    for (const auto& definition : normalised) {
        for (const auto& dependency : definition.dependencies) {
            if (ids.count(dependency.component_id) == 0 && dependency.component_id != definition.id) {
                // A dependency outside the lock is recorded, not silently ignored:
                // the caller has to lock that library too.
                return Fail(error, "definition '" + definition.id + "' depends on '" +
                                       dependency.component_id +
                                       "', which is not part of this library lock");
            }
        }
    }

    LockedLibrary built;
    built.library_id = library_id;
    built.library_version = library_version;
    built.definitions = std::move(normalised);
    nlohmann::json document = nlohmann::json::object();
    document["library_id"] = library_id;
    document["library_version"] = library_version;
    document["definitions"] = std::move(digest_document);
    built.library_digest = JsonDigest(document);
    *locked = std::move(built);
    if (error) error->clear();
    return true;
}

bool ValidateLockedLibrary(const LockedLibrary& library, std::string* error) {
    if (library.library_id.empty()) return Fail(error, "locked library has no id");
    if (library.library_version.empty()) return Fail(error, "locked library has no version");
    std::string lock_error;
    LockedLibrary rebuilt;
    if (!LockLibrary(library.library_id, library.library_version, library.definitions, &rebuilt,
                     &lock_error)) {
        return Fail(error, "locked library content is invalid: " + lock_error);
    }
    if (rebuilt.library_digest != library.library_digest) {
        return Fail(error, "locked library digest does not match its content");
    }
    if (error) error->clear();
    return true;
}

bool CheckLibraryLock(const LockedLibrary& library, const std::string& expected_version,
                      const std::string& expected_digest, std::string* error) {
    if (expected_version.empty() || expected_digest.empty()) {
        return Fail(error, "the expected library lock is incomplete");
    }
    if (library.library_version != expected_version) {
        return Fail(error, "library version drifted from '" + expected_version + "' to '" +
                               library.library_version + "'");
    }
    if (library.library_digest != expected_digest) {
        return Fail(error, "library content drifted from the locked digest");
    }
    if (error) error->clear();
    return true;
}

bool ValidateComponentInstance(const ComponentInstance& instance, const LockedLibrary& library,
                               std::string* error) {
    std::string library_error;
    if (!ValidateLockedLibrary(library, &library_error)) {
        return Fail(error, "library lock is invalid: " + library_error);
    }
    if (instance.instance_path.Empty()) return Fail(error, "instance has no instance path");
    if (instance.definition_id.empty()) return Fail(error, "instance names no definition");
    if (instance.library_id != library.library_id) {
        return Fail(error, "instance names library '" + instance.library_id + "'");
    }
    if (instance.library_version != library.library_version) {
        return Fail(error, "instance names library version '" + instance.library_version +
                               "' but the lock is '" + library.library_version + "'");
    }
    const ComponentDefinition* definition = library.Find(instance.definition_id);
    if (!definition) return Fail(error, "instance names an unknown component definition");
    if (!instance.object_id.empty() &&
        instance.object_id.find_first_of(std::string(" \t\r\n")) != std::string::npos) {
        return Fail(error, "the design object an instance names must be a single token");
    }
    const std::string expected = ComponentInstanceId(instance.definition_id, instance.instance_path);
    if (instance.id != expected) {
        return Fail(error, "instance id does not match its definition and instance path");
    }

    std::set<std::string> bound_parameters;
    for (const auto& binding : instance.parameter_bindings) {
        if (!bound_parameters.insert(binding.first).second) {
            return Fail(error, "parameter '" + binding.first + "' is bound twice");
        }
        const auto parameter_match = std::find_if(
            definition->parameters.begin(), definition->parameters.end(),
            [&](const ParamSpec& spec) { return spec.name == binding.first; });
        if (parameter_match == definition->parameters.end()) {
            return Fail(error, "instance binds undeclared parameter '" + binding.first + "'");
        }
    }
    for (const auto& parameter : definition->parameters) {
        if (!parameter.required) continue;
        if (bound_parameters.count(parameter.name) == 0) {
            return Fail(error, "required parameter '" + parameter.name + "' is not bound");
        }
    }

    // The port shape depends on the instance's parameters, so it is resolved for
    // this instance rather than taken from the definition's placeholder widths.
    std::vector<PortDecl> resolved_ports;
    if (!ResolvePorts(*definition, instance.parameter_bindings, &resolved_ports, error)) {
        return false;
    }

    std::set<std::string> bound_ports;
    for (const auto& binding : instance.port_bindings) {
        if (!bound_ports.insert(binding.first).second) {
            return Fail(error, "port '" + binding.first + "' is bound twice");
        }
        const auto port_match = std::find_if(
            resolved_ports.begin(), resolved_ports.end(),
            [&](const PortDecl& port) { return port.name == binding.first; });
        if (port_match == resolved_ports.end()) {
            return Fail(error, "instance binds undeclared port '" + binding.first + "'");
        }
    }
    for (const auto& port : resolved_ports) {
        if (!port.required) continue;
        if (bound_ports.count(port.name) != 0) continue;
        if (!port.default_connection.empty()) continue;
        return Fail(error, "required port '" + port.name + "' is not connected");
    }
    if (error) error->clear();
    return true;
}

InstanceCopy CopyComponentInstance(const ComponentInstance& source, const InstancePath& new_path) {
    InstanceCopy result;
    if (source.definition_id.empty()) {
        result.error = "source instance names no definition";
        return result;
    }
    if (new_path.Empty()) {
        result.error = "a copy needs a non-empty instance path";
        return result;
    }
    ComponentInstance copied = source;
    copied.instance_path = new_path;
    copied.id = ComponentInstanceId(source.definition_id, new_path);
    // The copy is a new object: it must not claim the design object of its source.
    copied.object_id.clear();
    if (copied.id == source.id) {
        result.error = "a copy must not reuse the source instance id";
        return result;
    }
    result.instance = std::move(copied);
    result.id_minted = true;
    result.ok = true;
    return result;
}

bool ValidateFragmentProvenance(const ComponentFragment& fragment, const LockedLibrary& library,
                                std::string* error) {
    if (fragment.id.empty()) return Fail(error, "fragment has no id");
    if (fragment.definition_id.empty()) return Fail(error, "fragment names no definition");
    if (!library.Find(fragment.definition_id)) {
        return Fail(error, "fragment names an unknown definition");
    }
    switch (fragment.provenance.kind) {
        case ProvenanceKind::authored:
            if (!fragment.provenance.source_component_id.empty()) {
                return Fail(error, "an authored fragment must not name a source component");
            }
            if (fragment.provenance.source_reference.empty()) {
                return Fail(error, "an authored fragment must name where it was authored");
            }
            break;
        case ProvenanceKind::extracted:
            if (fragment.provenance.source_component_id.empty()) {
                return Fail(error, "an extracted fragment must name the component it came from");
            }
            if (!library.Find(fragment.provenance.source_component_id)) {
                return Fail(error, "an extracted fragment names an unknown source component");
            }
            if (fragment.provenance.source_component_id == fragment.definition_id) {
                return Fail(error,
                            "an extracted fragment must not present its own definition as the "
                            "source mapping of a new object");
            }
            if (fragment.provenance.source_reference.empty()) {
                return Fail(error, "an extracted fragment must reference the extraction site");
            }
            break;
        case ProvenanceKind::imported:
            if (fragment.provenance.source_reference.empty()) {
                return Fail(error, "an imported fragment must reference its origin");
            }
            break;
        case ProvenanceKind::unknown:
            return Fail(error, "fragment provenance is unknown");
    }
    if (error) error->clear();
    return true;
}

nlohmann::json ComponentDefinitionToJson(const ComponentDefinition& definition) {
    nlohmann::json document = nlohmann::json::object();
    document["schema"] = "sigflow.ir/component-definition/1";
    document["id"] = definition.id;
    document["library_id"] = definition.library_id;
    document["library_version"] = definition.library_version;
    document["name"] = definition.name;
    document["version"] = definition.version;
    document["parameters"] = ParamsToJson(definition.parameters);
    document["ports"] = PortsToJson(definition.ports);
    document["capabilities"] = CapabilitiesToJson(definition.capabilities);
    document["emit_function"] = definition.emit_function;
    document["proof_checker"] = definition.proof_checker;
    nlohmann::json dependencies = nlohmann::json::array();
    for (const auto& dependency : definition.dependencies) {
        dependencies.push_back(nlohmann::json{{"component_id", dependency.component_id},
                                             {"minimum_version", dependency.minimum_version}});
    }
    document["dependencies"] = std::move(dependencies);
    nlohmann::json pins = nlohmann::json::array();
    for (const auto& pin : definition.symbol.pins) {
        pins.push_back(nlohmann::json{{"port", pin.port},
                                      {"side", SymbolSideName(pin.side)},
                                      {"offset", pin.offset}});
    }
    nlohmann::json symbol = nlohmann::json::object();
    symbol["shape"] = definition.symbol.shape;
    symbol["view_box"] = definition.symbol.view_box;
    symbol["pins"] = std::move(pins);
    document["symbol"] = std::move(symbol);
    document["semantic_digest"] = ComponentSemanticDigest(definition);
    return document;
}

bool ComponentDefinitionFromJson(const nlohmann::json& json, ComponentDefinition* definition,
                                 std::string* error) {
    if (!definition) return Fail(error, "no definition output");
    if (!json.is_object()) return Fail(error, "component definition must be a JSON object");
    if (json.value("schema", std::string{}) != "sigflow.ir/component-definition/1") {
        return Fail(error, "unsupported component definition schema");
    }
    ComponentDefinition parsed;
    parsed.id = json.value("id", std::string{});
    parsed.library_id = json.value("library_id", std::string{});
    parsed.library_version = json.value("library_version", std::string{});
    parsed.name = json.value("name", std::string{});
    parsed.version = json.value("version", std::string{});
    parsed.emit_function = json.value("emit_function", std::string{});
    parsed.proof_checker = json.value("proof_checker", std::string{});
    parsed.semantic_digest = json.value("semantic_digest", std::string{});

    const auto parameters = json.find("parameters");
    if (parameters != json.end()) {
        if (!parameters->is_array()) return Fail(error, "parameters must be an array");
        for (const auto& entry : *parameters) {
            if (!entry.is_object()) return Fail(error, "parameter entry must be an object");
            ParamSpec spec;
            spec.name = entry.value("name", std::string{});
            const auto type = entry.find("type");
            if (type == entry.end()) return Fail(error, "parameter has no type");
            if (!DataTypeFromJson(*type, &spec.type, error)) return false;
            spec.required = entry.value("required", false);
            spec.default_value = entry.value("default_value", std::string{});
            parsed.parameters.push_back(std::move(spec));
        }
    }
    const auto ports = json.find("ports");
    if (ports != json.end()) {
        if (!ports->is_array()) return Fail(error, "ports must be an array");
        for (const auto& entry : *ports) {
            if (!entry.is_object()) return Fail(error, "port entry must be an object");
            PortDecl port;
            port.name = entry.value("name", std::string{});
            if (!ParsePortDirection(entry.value("direction", std::string{}), &port.direction)) {
                return Fail(error, "port has an unknown direction");
            }
            if (!ParsePortRole(entry.value("role", std::string{}), &port.role)) {
                return Fail(error, "port has an unknown role");
            }
            const auto type = entry.find("type");
            if (type == entry.end()) return Fail(error, "port has no type");
            if (!DataTypeFromJson(*type, &port.type, error)) return false;
            port.required = entry.value("required", true);
            port.default_connection = entry.value("default_connection", std::string{});
            port.width_param = entry.value("width_param", std::string{});
            parsed.ports.push_back(std::move(port));
        }
    }
    const auto capabilities = json.find("capabilities");
    if (capabilities != json.end()) {
        if (!capabilities->is_array()) return Fail(error, "capabilities must be an array");
        for (const auto& entry : *capabilities) {
            if (!entry.is_string()) return Fail(error, "capability must be a string");
            ComponentCapability capability = ComponentCapability::semantics;
            if (!ParseComponentCapability(entry.get<std::string>(), &capability)) {
                return Fail(error, "unknown component capability");
            }
            parsed.capabilities.push_back(capability);
        }
    }
    const auto dependencies = json.find("dependencies");
    if (dependencies != json.end()) {
        if (!dependencies->is_array()) return Fail(error, "dependencies must be an array");
        for (const auto& entry : *dependencies) {
            if (!entry.is_object()) return Fail(error, "dependency entry must be an object");
            ComponentDependency dependency;
            dependency.component_id = entry.value("component_id", std::string{});
            dependency.minimum_version = entry.value("minimum_version", std::string{});
            parsed.dependencies.push_back(std::move(dependency));
        }
    }
    const auto symbol = json.find("symbol");
    if (symbol != json.end() && symbol->is_object()) {
        parsed.symbol.shape = symbol->value("shape", std::string("rectangle"));
        parsed.symbol.view_box = symbol->value("view_box", std::string{});
        const auto pins = symbol->find("pins");
        if (pins != symbol->end()) {
            if (!pins->is_array()) return Fail(error, "symbol pins must be an array");
            for (const auto& entry : *pins) {
                if (!entry.is_object()) return Fail(error, "symbol pin must be an object");
                SymbolPin pin;
                pin.port = entry.value("port", std::string{});
                if (!ParseSymbolSide(entry.value("side", std::string{}), &pin.side)) {
                    return Fail(error, "symbol pin has an unknown side");
                }
                pin.offset = entry.value("offset", 0.0);
                parsed.symbol.pins.push_back(std::move(pin));
            }
        }
    }

    if (!ValidateComponentDefinition(parsed, error)) return false;
    *definition = std::move(parsed);
    return true;
}

}  // namespace sigflow::graph_edit::u2
