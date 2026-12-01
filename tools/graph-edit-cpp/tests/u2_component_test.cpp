// U2.7 runtime acceptance: component definitions, locked libraries, instances
// with copy identity, fragments and provenance honesty.
//
// Run: graph-edit-u2-component-test   (exit code 0 == all checks pass)

#include <string>
#include <vector>

#include "graph_edit/u2_component.h"
#include "u2_test_support.h"

namespace {

using namespace sigflow::graph_edit::u2;
using u2_test::Check;
using u2_test::CheckFails;

const char* kLibrary = "sigflow.basic";
const char* kLibraryVersion = "1.0.0";

DataType Vector(std::uint32_t width) {
    DataType type;
    type.klass = TypeClass::bit_vector;
    type.width = width;
    type.is_four_state = true;
    return type;
}

ParamSpec MakeParam(const std::string& name, bool required) {
    ParamSpec spec;
    spec.name = name;
    spec.type = Vector(32);
    spec.required = required;
    return spec;
}

PortDecl MakePort(const std::string& name, PortDirection direction, PortRole role,
                  std::uint32_t width) {
    PortDecl port;
    port.name = name;
    port.direction = direction;
    port.role = role;
    port.type = Vector(width);
    return port;
}

ComponentDefinition And2() {
    ComponentDefinition def;
    def.library_id = kLibrary;
    def.library_version = kLibraryVersion;
    def.name = "and2";
    def.version = "1.0.0";
    def.id = ComponentDefinitionId(def.library_id, def.name, def.version);
    def.ports = {MakePort("a", PortDirection::input, PortRole::data, 1),
                 MakePort("b", PortDirection::input, PortRole::data, 1),
                 MakePort("y", PortDirection::output, PortRole::data, 1)};
    def.capabilities = {ComponentCapability::semantics};
    def.symbol.shape = "rectangle";
    def.symbol.pins = {{"a", SymbolSide::left, 0.0},
                       {"b", SymbolSide::left, 1.0},
                       {"y", SymbolSide::right, 0.0}};
    def.semantic_digest = ComponentSemanticDigest(def);
    return def;
}

ComponentDefinition Dff() {
    ComponentDefinition def;
    def.library_id = kLibrary;
    def.library_version = kLibraryVersion;
    def.name = "dff8";
    def.version = "1.0.0";
    def.id = ComponentDefinitionId(def.library_id, def.name, def.version);
    def.parameters = {MakeParam("RESET_VALUE", false)};
    def.parameters[0].default_value = "0";
    def.ports = {MakePort("clk", PortDirection::input, PortRole::clock, 1),
                 MakePort("rst_n", PortDirection::input, PortRole::reset, 1),
                 MakePort("en", PortDirection::input, PortRole::enable, 1),
                 MakePort("d", PortDirection::input, PortRole::data, 8),
                 MakePort("q", PortDirection::output, PortRole::data, 8)};
    def.capabilities = {ComponentCapability::semantics, ComponentCapability::proof};
    def.proof_checker = "check_dff8";
    def.symbol.pins = {{"clk", SymbolSide::left, 0.0},
                       {"rst_n", SymbolSide::left, 1.0},
                       {"en", SymbolSide::left, 2.0},
                       {"d", SymbolSide::left, 3.0},
                       {"q", SymbolSide::right, 0.0}};
    def.semantic_digest = ComponentSemanticDigest(def);
    return def;
}

LockedLibrary LockSample() {
    LockedLibrary locked;
    std::string error;
    LockLibrary(kLibrary, kLibraryVersion, {And2(), Dff()}, &locked, &error);
    return locked;
}

ComponentInstance MakeInstance(const LockedLibrary& library, const ComponentDefinition& def,
                               std::initializer_list<std::string> path) {
    ComponentInstance instance;
    instance.definition_id = def.id;
    instance.library_id = library.library_id;
    instance.library_version = library.library_version;
    instance.instance_path.segments.assign(path.begin(), path.end());
    instance.id = ComponentInstanceId(def.id, instance.instance_path);
    instance.port_bindings = {{"clk", "clk"}, {"rst_n", "rst_n"}, {"en", "en"},
                              {"d", "d"},   {"q", "q"}};
    return instance;
}

void CheckDefinitions() {
    const ComponentDefinition dff = Dff();
    std::string error;
    Check(ValidateComponentDefinition(dff, &error), "u2.7: a component definition validates");
    Check(ComponentDefinitionId(kLibrary, "dff8", "1.0.0") == dff.id,
          "u2.7: the definition id is derived from library, name and version");
    Check(ComponentSemanticDigest(dff).size() == 64,
          "u2.7: the semantic digest is a SHA-256");

    // Symbol geometry is not semantics (G2 for components).
    ComponentDefinition redrawn = dff;
    redrawn.symbol.shape = "rounded";
    redrawn.symbol.pins[0].offset = 42.0;
    Check(ComponentSemanticDigest(redrawn) == ComponentSemanticDigest(dff),
          "u2.7: redrawing the symbol leaves the semantic digest untouched");
    Check(ValidateComponentDefinition(redrawn, &error),
          "u2.7: a redrawn component remains valid");

    ComponentDefinition wider = dff;
    wider.ports[3].type = Vector(16);
    Check(ComponentSemanticDigest(wider) != ComponentSemanticDigest(dff),
          "u2.7: changing a port type moves the semantic digest");

    ComponentDefinition renamed = dff;
    renamed.name = "dff16";
    renamed.id = ComponentDefinitionId(kLibrary, renamed.name, renamed.version);
    Check(ComponentSemanticDigest(renamed) != ComponentSemanticDigest(dff),
          "u2.7: renaming a component moves the semantic digest");
}

void CheckDefinitionRejections() {
    std::string error;

    ComponentDefinition wrong_id = Dff();
    wrong_id.id = "hand-written-id";
    CheckFails(ValidateComponentDefinition(wrong_id, &error),
               "u2.7 negative: a definition id that disagrees with its identity is rejected");

    ComponentDefinition emission_without_emitter = Dff();
    emission_without_emitter.capabilities.push_back(ComponentCapability::emission);
    CheckFails(ValidateComponentDefinition(emission_without_emitter, &error),
               "u2.7 negative: claiming emission without an emitter is rejected");

    ComponentDefinition emitter_without_claim = Dff();
    emitter_without_claim.emit_function = "emit_dff8";
    CheckFails(ValidateComponentDefinition(emitter_without_claim, &error),
               "u2.7 negative: an emitter without the emission capability is rejected");

    ComponentDefinition proof_without_checker = Dff();
    proof_without_checker.proof_checker.clear();
    CheckFails(ValidateComponentDefinition(proof_without_checker, &error),
               "u2.7 negative: claiming proof without a checker is rejected");

    ComponentDefinition clock_not_input = Dff();
    clock_not_input.ports[0].direction = PortDirection::output;
    CheckFails(ValidateComponentDefinition(clock_not_input, &error),
               "u2.7 negative: a clock port that is not an input is rejected");

    ComponentDefinition duplicate_port = And2();
    duplicate_port.ports.push_back(MakePort("a", PortDirection::input, PortRole::data, 1));
    CheckFails(ValidateComponentDefinition(duplicate_port, &error),
               "u2.7 negative: a duplicate port is rejected");

    ComponentDefinition required_with_default = Dff();
    required_with_default.parameters[0].required = true;
    CheckFails(ValidateComponentDefinition(required_with_default, &error),
               "u2.7 negative: a required parameter with a default is rejected");

    ComponentDefinition self_dependency = Dff();
    self_dependency.dependencies = {{self_dependency.id, "1.0.0"}};
    CheckFails(ValidateComponentDefinition(self_dependency, &error),
               "u2.7 negative: a self dependency is rejected");

    ComponentDefinition stray_pin = Dff();
    stray_pin.symbol.pins.push_back({"nope", SymbolSide::top, 0.0});
    CheckFails(ValidateComponentDefinition(stray_pin, &error),
               "u2.7 negative: a symbol pin that names no port is rejected");

    ComponentDefinition no_capability = Dff();
    no_capability.capabilities.clear();
    no_capability.proof_checker.clear();
    CheckFails(ValidateComponentDefinition(no_capability, &error),
               "u2.7 negative: a definition without a capability is rejected");

    ComponentDefinition forged_digest = Dff();
    forged_digest.semantic_digest = std::string(64, 'e');
    CheckFails(ValidateComponentDefinition(forged_digest, &error),
               "u2.7 negative: a forged semantic digest is rejected");
}

void CheckLibraryLock() {
    LockedLibrary locked;
    std::string error;
    Check(LockLibrary(kLibrary, kLibraryVersion, {Dff(), And2()}, &locked, &error),
          "u2.7: a library locks");
    Check(locked.definitions.size() == 2 && locked.library_digest.size() == 64,
          "u2.7: the lock records its definitions and digest");
    Check(locked.definitions[0].id < locked.definitions[1].id,
          "u2.7: the lock orders definitions deterministically");
    Check(ValidateLockedLibrary(locked, &error), "u2.7: the lock revalidates");

    Check(CheckLibraryLock(locked, kLibraryVersion, locked.library_digest, &error),
          "u2.7: the lock matches itself");
    CheckFails(CheckLibraryLock(locked, "2.0.0", locked.library_digest, &error),
               "u2.7 negative: a library version drift is refused");
    CheckFails(CheckLibraryLock(locked, kLibraryVersion, std::string(64, 'f'), &error),
               "u2.7 negative: a library content drift is refused");
    CheckFails(CheckLibraryLock(locked, "", "", &error),
               "u2.7 negative: an empty expected lock is refused");

    // Reordering the definitions must not change the lock.
    LockedLibrary reordered;
    LockLibrary(kLibrary, kLibraryVersion, {And2(), Dff()}, &reordered, &error);
    Check(reordered.library_digest == locked.library_digest,
          "u2.7: the library digest is order independent");

    ComponentDefinition wrong_library = Dff();
    wrong_library.library_version = "9.9.9";
    LockedLibrary rejected;
    CheckFails(LockLibrary(kLibrary, kLibraryVersion, {wrong_library}, &rejected, &error),
               "u2.7 negative: a definition from another library version is refused");

    ComponentDefinition outside_dependency = Dff();
    outside_dependency.dependencies = {{"not-in-this-lock", "1.0.0"}};
    outside_dependency.semantic_digest = ComponentSemanticDigest(outside_dependency);
    CheckFails(LockLibrary(kLibrary, kLibraryVersion, {outside_dependency}, &rejected, &error),
               "u2.7 negative: a dependency outside the lock is refused");

    LockedLibrary empty;
    CheckFails(LockLibrary(kLibrary, kLibraryVersion, {}, &empty, &error),
               "u2.7 negative: an empty library cannot be locked");
}

void CheckInstances() {
    const LockedLibrary library = LockSample();
    const ComponentDefinition* dff = library.Find(
        ComponentDefinitionId(kLibrary, "dff8", "1.0.0"));
    Check(dff != nullptr, "u2.7: a definition is found in the locked library");

    const ComponentInstance instance = MakeInstance(library, *dff, {"top", "u0"});
    std::string error;
    Check(ValidateComponentInstance(instance, library, &error),
          "u2.7: an instance with every required port bound validates");

    ComponentInstance unbound = instance;
    unbound.port_bindings.pop_back();
    CheckFails(ValidateComponentInstance(unbound, library, &error),
               "u2.7 negative: an unconnected required port is rejected");

    ComponentInstance unknown_port = instance;
    unknown_port.port_bindings.push_back({"nope", "x"});
    CheckFails(ValidateComponentInstance(unknown_port, library, &error),
               "u2.7 negative: a binding to an undeclared port is rejected");

    ComponentInstance unknown_parameter = instance;
    unknown_parameter.parameter_bindings = {{"NOPE", "1"}};
    CheckFails(ValidateComponentInstance(unknown_parameter, library, &error),
               "u2.7 negative: a binding to an undeclared parameter is rejected");

    ComponentInstance wrong_version = instance;
    wrong_version.library_version = "2.0.0";
    CheckFails(ValidateComponentInstance(wrong_version, library, &error),
               "u2.7 negative: an instance from another library version is rejected");

    ComponentInstance forged_id = instance;
    forged_id.id = "hand-written-instance-id";
    CheckFails(ValidateComponentInstance(forged_id, library, &error),
               "u2.7 negative: an instance id that disagrees with its path is rejected");

    // Copy identity.
    ComponentInstance copy_source = instance;
    InstancePath copy_path;
    copy_path.segments = {"top", "u1"};
    const InstanceCopy copied = CopyComponentInstance(copy_source, copy_path);
    Check(copied.ok && copied.id_minted, "u2.7: copying an instance mints a new id");
    Check(copied.ok && copied.instance.id != copy_source.id,
          "u2.7: the copy does not reuse the source instance id");
    Check(copied.ok && copied.instance.instance_path.ToString() == "top/u1",
          "u2.7: the copy carries its own instance path");
    Check(copied.ok && ValidateComponentInstance(copied.instance, library, &error),
          "u2.7: the copied instance is still valid in the same library");

    const InstanceCopy same_path = CopyComponentInstance(copy_source, copy_source.instance_path);
    CheckFails(same_path.ok, "u2.7 negative: copying onto the same path is refused");

    ComponentInstance without_definition = copy_source;
    without_definition.definition_id.clear();
    const InstanceCopy rejected = CopyComponentInstance(without_definition, copy_path);
    CheckFails(rejected.ok, "u2.7 negative: copying an instance without a definition is refused");
}

void CheckProvenance() {
    const LockedLibrary library = LockSample();
    const ComponentDefinition* dff = library.Find(
        ComponentDefinitionId(kLibrary, "dff8", "1.0.0"));
    const ComponentDefinition* and2 = library.Find(
        ComponentDefinitionId(kLibrary, "and2", "1.0.0"));

    ComponentFragment authored;
    authored.id = "fragment-1";
    authored.definition_id = dff->id;
    authored.content = "always @(posedge clk) q <= d;";
    authored.provenance.kind = ProvenanceKind::authored;
    authored.provenance.source_reference = "library source dff8.v";
    std::string error;
    Check(ValidateFragmentProvenance(authored, library, &error),
          "u2.7: an authored fragment validates");

    ComponentFragment extracted;
    extracted.id = "fragment-2";
    extracted.definition_id = dff->id;
    extracted.content = "assign y = a & b;";
    extracted.provenance.kind = ProvenanceKind::extracted;
    extracted.provenance.source_component_id = and2->id;
    extracted.provenance.source_reference = "and2 body at line 12";
    Check(ValidateFragmentProvenance(extracted, library, &error),
          "u2.7: an extracted fragment that names another component validates");

    ComponentFragment impostor = extracted;
    impostor.provenance.source_component_id = dff->id;
    CheckFails(ValidateFragmentProvenance(impostor, library, &error),
               "u2.7 negative: an extracted fragment may not pass history off as its own source");

    ComponentFragment sourceless = extracted;
    sourceless.provenance.source_component_id.clear();
    CheckFails(ValidateFragmentProvenance(sourceless, library, &error),
               "u2.7 negative: an extracted fragment without a source is rejected");

    ComponentFragment unknown_source = extracted;
    unknown_source.provenance.source_component_id = "not-a-component";
    CheckFails(ValidateFragmentProvenance(unknown_source, library, &error),
               "u2.7 negative: an extracted fragment from an unknown component is rejected");

    ComponentFragment authored_with_source = authored;
    authored_with_source.provenance.source_component_id = and2->id;
    CheckFails(ValidateFragmentProvenance(authored_with_source, library, &error),
               "u2.7 negative: an authored fragment may not name a source component");

    ComponentFragment unmarked;
    unmarked.id = "fragment-3";
    unmarked.definition_id = dff->id;
    CheckFails(ValidateFragmentProvenance(unmarked, library, &error),
               "u2.7 negative: a fragment with unknown provenance is rejected");

    ComponentFragment wrong_definition = authored;
    wrong_definition.definition_id = "not-a-definition";
    CheckFails(ValidateFragmentProvenance(wrong_definition, library, &error),
               "u2.7 negative: a fragment for an unknown definition is rejected");
}

void CheckCodec() {
    const ComponentDefinition dff = Dff();
    const nlohmann::json document = ComponentDefinitionToJson(dff);
    ComponentDefinition decoded;
    std::string error;
    Check(ComponentDefinitionFromJson(document, &decoded, &error),
          "u2.7: the component definition codec decodes its own output");
    Check(ComponentDefinitionToJson(decoded) == document,
          "u2.7: component definition round trip is lossless");
    Check(decoded.symbol.pins.size() == dff.symbol.pins.size(),
          "u2.7: the symbol survives the round trip");

    nlohmann::json unsupported = document;
    unsupported["schema"] = "sigflow.ir/component-definition/0";
    CheckFails(ComponentDefinitionFromJson(unsupported, &decoded, &error),
               "u2.7 negative: an unsupported definition schema is rejected");

    nlohmann::json bad_capability = document;
    bad_capability["capabilities"] = nlohmann::json::array({"teleport"});
    CheckFails(ComponentDefinitionFromJson(bad_capability, &decoded, &error),
               "u2.7 negative: an unknown capability is rejected");
}

}  // namespace

int main() {
    CheckDefinitions();
    CheckDefinitionRejections();
    CheckLibraryLock();
    CheckInstances();
    CheckProvenance();
    CheckCodec();
    return u2_test::Summary("u2_component_test");
}
