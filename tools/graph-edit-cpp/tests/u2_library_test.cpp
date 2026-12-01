// U2.7 acceptance: a real, versioned, persistable component library.
//
// The authored artifact at U2_BASIC_LIBRARY_PATH is the source of truth; nothing
// here is derived from a netlist. The test checks locking/identity, emission and
// proof as executable capabilities, dependency resolution, fragment provenance,
// instance binding, persistence and copy identity.
//
// Run: graph-edit-u2_library_test   (exit code 0 == all checks pass)

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "graph_edit/u2_library.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using namespace sigflow::graph_edit::u2;
using u2_test::Check;
using u2_test::CheckFails;

namespace {

const char* kLibraryPath = U2_BASIC_LIBRARY_PATH;

std::string Read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

const ComponentDefinition* ByName(const ComponentLibrary& library, const std::string& name) {
    for (const auto& definition : library.locked.definitions) {
        if (definition.name == name) return &definition;
    }
    return nullptr;
}

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

ComponentInstance MakeInstance(const ComponentLibrary& library, const std::string& name,
                               std::initializer_list<std::string> path) {
    ComponentInstance instance;
    const ComponentDefinition* definition = ByName(library, name);
    if (definition == nullptr) return instance;
    instance.definition_id = definition->id;
    instance.library_id = library.library_id;
    instance.library_version = library.library_version;
    instance.instance_path.segments.assign(path.begin(), path.end());
    instance.id = ComponentInstanceId(definition->id, instance.instance_path);
    for (const auto& port : definition->ports) {
        if (!port.required) continue;
        instance.port_bindings.push_back({port.name, port.name + "_net"});
    }
    return instance;
}

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    ComponentLibrary library;
    std::string error;
    Check(LoadComponentLibraryFile(kLibraryPath, &library, &error),
          "u2.7: the authored library loads and locks, " + error);
    if (library.library_id.empty()) return u2_test::Summary("u2_library_test");
    Check(library.library_id == "sigflow.basic", "u2.7: the library keeps its id");
    Check(library.library_version == "1.2.0", "u2.7: the library keeps its version");
    Check(library.digest.size() == 64, "u2.7: the library identity is a content digest");
    Check(library.locked.definitions.size() == 6, "u2.7: every authored definition is locked");
    Check(library.fragments.size() == 4, "u2.7: every authored fragment is parsed");

    // ---- locking is content addressed and stable --------------------------
    ComponentLibrary again;
    Check(LoadComponentLibraryFile(kLibraryPath, &again, &error) &&
              again.digest == library.digest,
          "u2.7: parsing the same library twice yields the same digest");
    Check(ValidateLibraryLock(library, library.library_version, library.digest, &error),
          "u2.7: the library lock validates against itself");
    CheckFails(ValidateLibraryLock(library, "9.9.9", library.digest, &error),
               "u2.7 negative: a version drift is refused");
    CheckFails(ValidateLibraryLock(library, library.library_version, std::string(64, 'a'), &error),
               "u2.7 negative: a content drift is refused");

    // ---- dependencies resolve to locked ids ------------------------------
    const ComponentDefinition* half_adder = ByName(library, "half_adder");
    Check(half_adder != nullptr, "u2.7: the half adder definition exists");
    if (half_adder) {
        Check(half_adder->dependencies.size() == 2,
              "u2.7: authored dependency names resolve to two dependencies");
        bool resolved = true;
        for (const auto& dependency : half_adder->dependencies) {
            resolved = resolved && library.locked.Find(dependency.component_id) != nullptr &&
                       !dependency.minimum_version.empty();
        }
        Check(resolved, "u2.7: dependencies point at locked definitions with versions");
    }

    // ---- emission is executable ------------------------------------------
    const ComponentDefinition* and2 = ByName(library, "and2");
    Check(and2 != nullptr, "u2.7: the and gate definition exists");
    if (and2) {
        const ComponentEmission emission = EmitDefinition(library, and2->id);
        Check(emission.ok, "u2.7: emission succeeds, " + emission.error);
        Check(Contains(emission.verilog, "module u2_and2"),
              "u2.7: emission builds a module from the definition name");
        Check(Contains(emission.verilog, "input a") && Contains(emission.verilog, "output y"),
              "u2.7: emission declares the ports from the contract");
        Check(Contains(emission.verilog, "assign y = a & b;"),
              "u2.7: emission carries the authored body");
        Check(Contains(emission.verilog, "endmodule"), "u2.7: the emitted module is closed");
    }
    const ComponentDefinition* dff8 = ByName(library, "dff8");
    if (dff8) {
        Check(dff8->emit_function == "verilog-structural",
              "u2.7: the sequential definition declares its emitter");
        const ComponentEmission emission = EmitDefinition(library, dff8->id);
        Check(emission.ok && Contains(emission.verilog, "input clk") &&
                  Contains(emission.verilog, "output [7:0] q"),
              "u2.7: emission declares clock and a vector port");
        bool clock_role = false;
        bool reset_role = false;
        for (const auto& port : dff8->ports) {
            if (port.role == PortRole::clock && port.direction == PortDirection::input) clock_role = true;
            if (port.role == PortRole::reset && port.direction == PortDirection::input) reset_role = true;
        }
        Check(clock_role && reset_role,
              "u2.7: the sequential definition declares clock and reset roles");
    }

    // ---- proof is executable ---------------------------------------------
    if (and2) {
        const ComponentProof proof = ProveDefinition(library, and2->id);
        Check(proof.ok, "u2.7: the table proof passes, " + proof.error);
        Check(proof.rows == 4 && proof.input_bits == 2 && proof.output_bits == 1,
              "u2.7: the proof reports the shape it checked");
        Check(Contains(proof.evidence, "emitted-rtl verified") && proof.assignments == 1,
              "u2.7: the proof records that it verified the emitted RTL");
    }
    if (half_adder) {
        const ComponentProof proof = ProveDefinition(library, half_adder->id);
        Check(proof.ok && proof.output_bits == 2,
              "u2.7: a two output definition proves against a wider table");
    }
    if (dff8) {
        const ComponentProof proof = ProveDefinition(library, dff8->id);
        CheckFails(proof.ok,
                   "u2.7 negative: a definition without a table cannot claim a proof");
    }

    // ---- persistence ------------------------------------------------------
    const fs::path work = fs::temp_directory_path() / "sigflow-u2-library-store";
    std::error_code ec;
    fs::remove_all(work, ec);
    Check(StoreComponentLibrary(work.string(), library, &error),
          "u2.7: the library is stored, " + error);
    Check(fs::exists(fs::path(ComponentLibraryDirectory(work.string())) /
                     (library.digest + ".json")),
          "u2.7: the stored library is addressed by its digest");
    ComponentLibrary loaded;
    Check(LoadStoredComponentLibrary(work.string(), library.digest, &loaded, &error),
          "u2.7: the stored library loads back, " + error);
    Check(loaded.digest == library.digest &&
              loaded.locked.definitions.size() == library.locked.definitions.size(),
          "u2.7: the loaded library is the same locked library");
    Check(StoreComponentLibrary(work.string(), library, &error),
          "u2.7: storing the same library again is idempotent");
    CheckFails(LoadStoredComponentLibrary(work.string(), std::string(64, 'b'), &loaded, &error),
               "u2.7 negative: an unknown digest does not load");

    // ---- instances -------------------------------------------------------
    const ComponentInstance instance = MakeInstance(library, "dff8", {"top", "u_reg"});
    Check(!instance.id.empty(), "u2.7: an instance id is derived from definition and path");
    Check(ValidateComponentInstance(instance, library.locked, &error),
          "u2.7: the bound instance validates against the locked library, " + error);
    std::vector<ComponentInstance> instances = {instance};
    Check(StoreLibraryInstances(work.string(), instances, &error),
          "u2.7: instances are persisted, " + error);
    std::vector<ComponentInstance> restored;
    bool present = false;
    Check(LoadLibraryInstances(work.string(), &restored, &present, &error) && present &&
              restored.size() == 1 && restored.front().id == instance.id,
          "u2.7: persisted instances load back");
    const auto copied = CopyComponentInstance(instance, InstancePath{{"top", "u_reg_copy"}});
    Check(copied.ok && copied.instance.id != instance.id,
          "u2.7: copying an instance mints a new identity");
    Check(ValidateComponentInstance(copied.instance, library.locked, &error),
          "u2.7: the copied instance is still valid in the locked library");
    CheckFails(CopyComponentInstance(instance, instance.instance_path).ok,
               "u2.7 negative: copying onto the same path is refused");

    ComponentInstance wrong_version = instance;
    wrong_version.library_version = "9.9.9";
    CheckFails(ValidateComponentInstance(wrong_version, library.locked, &error),
               "u2.7 negative: an instance from another library version is refused");
    ComponentInstance unbound = instance;
    unbound.port_bindings.clear();
    CheckFails(ValidateComponentInstance(unbound, library.locked, &error),
               "u2.7 negative: an instance without its required ports is refused");

    // ---- authored data is validated, not trusted -------------------------
    const std::string authored = Read(kLibraryPath);
    ComponentLibrary broken;
    {
        nlohmann::json document = nlohmann::json::parse(authored);
        document["behaviour"]["and2"]["body"] = "";
        document["behaviour"]["and2"].erase("expressions");
        CheckFails(ParseComponentLibrary(document, &broken, &error),
                   "u2.7 negative: emission without an authored body is refused at parse time");
    }
    {
        nlohmann::json document = nlohmann::json::parse(authored);
        document["definitions"][0]["proof_checker"] = "guess";
        CheckFails(ParseComponentLibrary(document, &broken, &error),
                   "u2.7 negative: an unknown proof checker is refused at parse time");
    }
    {
        nlohmann::json document = nlohmann::json::parse(authored);
        document["definitions"][2]["depends_on"] = {"and2", "nope"};
        CheckFails(ParseComponentLibrary(document, &broken, &error),
                   "u2.7 negative: an unknown dependency name is refused at parse time");
    }

    // A table that is not complete must fail the proof, not pass silently.
    nlohmann::json document = nlohmann::json::parse(authored);
    document["behaviour"]["and2"]["table"] = {"00:0", "01:0", "11:1"};
    ComponentLibrary incomplete;
    Check(ParseComponentLibrary(document, &incomplete, &error),
          "u2.7: an incomplete table still parses, so the prover can report it");
    const ComponentDefinition* incomplete_and2 = ByName(incomplete, "and2");
    Check(incomplete_and2 != nullptr, "u2.7: the tampered definition is present");
    if (incomplete_and2) {
        const ComponentProof proof = ProveDefinition(incomplete, incomplete_and2->id);
        CheckFails(proof.ok, "u2.7 negative: an incomplete table fails the proof");
    }
    nlohmann::json duplicated = nlohmann::json::parse(authored);
    duplicated["behaviour"]["and2"]["table"] = {"00:0", "00:1", "10:0", "11:1"};
    ComponentLibrary contradictory;
    Check(ParseComponentLibrary(duplicated, &contradictory, &error),
          "u2.7: a contradictory table still parses");
    const ComponentDefinition* contradictory_and2 = ByName(contradictory, "and2");
    if (contradictory_and2) {
        const ComponentProof proof = ProveDefinition(contradictory, contradictory_and2->id);
        CheckFails(proof.ok, "u2.7 negative: a contradictory table fails the proof");
    }

    // An extracted fragment that points at its own definition is refused.
    nlohmann::json impostor = nlohmann::json::parse(authored);
    for (auto& fragment : impostor["fragments"]) {
        if (fragment.value("id", std::string{}) != "frag-half-adder-from-xor") continue;
        fragment["provenance"]["source_component_name"] = "half_adder";
    }
    CheckFails(ParseComponentLibrary(impostor, &broken, &error),
               "u2.7 negative: an extracted fragment may not point at its own definition");
    nlohmann::json orphan = nlohmann::json::parse(authored);
    orphan["fragments"][3]["provenance"]["source_component_name"] = "not-a-component";
    CheckFails(ParseComponentLibrary(orphan, &broken, &error),
               "u2.7 negative: an extracted fragment from an unknown component is refused");
    nlohmann::json duplicate_name = nlohmann::json::parse(authored);
    duplicate_name["definitions"].push_back(duplicate_name["definitions"][0]);
    CheckFails(ParseComponentLibrary(duplicate_name, &broken, &error),
               "u2.7 negative: a duplicate definition name is refused");

    // ---- parameterized ports ---------------------------------------------
    const ComponentDefinition* bus_and = ByName(library, "bus_and");
    Check(bus_and != nullptr, "u2.7: the parameterized definition exists");
    if (bus_and && and2) {
        std::vector<PortDecl> ports;
        Check(ResolvePorts(*bus_and, {}, &ports, &error) && ports.size() == 3 &&
                  ports.front().type.width == 8,
              "u2.7: a port width follows the parameter default");
        Check(ResolvePorts(*bus_and, {{"W", "4"}}, &ports, &error) &&
                  ports.back().type.width == 4,
              "u2.7: an instance parameter changes the resolved width");
        CheckFails(ResolvePorts(*bus_and, {{"W", "0"}}, &ports, &error),
                   "u2.7 negative: a zero width parameter is refused");
        CheckFails(ResolvePorts(*bus_and, {{"W", "wide"}}, &ports, &error),
                   "u2.7 negative: a non-numeric width parameter is refused");
        CheckFails(ResolvePorts(*bus_and, {{"NOPE", "4"}}, &ports, &error),
                   "u2.7 negative: an undeclared parameter binding is refused");
        Check(HasParameterizedPorts(*bus_and), "u2.7: parameterized ports are detected");
        const ComponentEmission emission = EmitDefinition(library, bus_and->id);
        Check(emission.ok && Contains(emission.verilog, "input [7:0] a") &&
                  Contains(emission.verilog, "output [7:0] y"),
              "u2.7: emission uses the resolved parameter width");
        const ComponentProof proof = ProveDefinition(library, bus_and->id);
        CheckFails(proof.ok,
                   "u2.7 negative: a parameterized definition refuses a table proof");
        Check(Contains(proof.error, "does not authorise"),
              "u2.7: a definition without the proof capability refuses with its reason");

        // Authoring a proof on a parameterized definition is refused outright: a
        // table proof is undefined once the port width depends on a parameter.
        nlohmann::json claimed = nlohmann::json::parse(authored);
        for (auto& definition : claimed["definitions"]) {
            if (definition.value("name", std::string{}) != "bus_and") continue;
            definition["capabilities"] = {"semantics", "emission", "proof"};
            definition["proof_checker"] = "table-vs-emitted";
        }
        claimed["behaviour"]["bus_and"]["table"] = {"00:0"};
        CheckFails(ParseComponentLibrary(claimed, &broken, &error),
                   "u2.7 negative: claiming a per-input proof on a parameterized "
                   "definition is refused at parse time");

        ComponentInstance bus = MakeInstance(library, "bus_and", {"top", "u_bus"});
        bus.parameter_bindings = {{"W", "4"}};
        std::string bus_error;
        const bool bus_valid = ValidateComponentInstance(bus, library.locked, &bus_error);
        Check(bus_valid, "u2.7: an instance with a resolved parameter width validates: " +
                             bus_error);
        ComponentInstance bad_bus = bus;
        bad_bus.parameter_bindings = {{"W", "0"}};
        CheckFails(ValidateComponentInstance(bad_bus, library.locked, &error),
                   "u2.7 negative: an instance whose width parameter is zero is refused");
    }

    // ---- the proof is about the emitted RTL, not the table alone ----------
    if (and2) {
        nlohmann::json flipped = nlohmann::json::parse(authored);
        flipped["behaviour"]["and2"]["table"] = {"00:0", "01:0", "10:0", "11:0"};
        ComponentLibrary disagreeing;
        Check(ParseComponentLibrary(flipped, &disagreeing, &error),
              "u2.7: a table that disagrees with its expression still parses");
        const ComponentDefinition* disagreeing_and2 = ByName(disagreeing, "and2");
        if (disagreeing_and2) {
            const ComponentProof proof = ProveDefinition(disagreeing, disagreeing_and2->id);
            CheckFails(proof.ok,
                       "u2.7 negative: a table that disagrees with the emitted RTL fails");
            Check(Contains(proof.error, "emitted RTL"),
                  "u2.7: the failure is reported against the emitted RTL");
        }

        nlohmann::json unsupported = nlohmann::json::parse(authored);
        unsupported["behaviour"]["and2"]["expressions"]["y"] = "a + b";
        ComponentLibrary unprovable;
        Check(ParseComponentLibrary(unsupported, &unprovable, &error),
              "u2.7: an expression outside the provable subset still parses");
        const ComponentDefinition* unprovable_and2 = ByName(unprovable, "and2");
        if (unprovable_and2) {
            const ComponentProof proof = ProveDefinition(unprovable, unprovable_and2->id);
            CheckFails(proof.ok,
                       "u2.7 negative: an unsupported operator is refused, not assumed");
        }

        nlohmann::json unexpressed = nlohmann::json::parse(authored);
        unexpressed["behaviour"]["and2"].erase("expressions");
        CheckFails(ParseComponentLibrary(unexpressed, &broken, &error),
                   "u2.7 negative: claiming a proof without expressions is refused");

        nlohmann::json injected = nlohmann::json::parse(authored);
        injected["behaviour"]["and2"]["expressions"]["y"] =
            "a & b;\n  assign y = a & b";
        ComponentLibrary injected_library;
        if (ParseComponentLibrary(injected, &injected_library, &error)) {
            const auto* injected_and = ByName(injected_library, "and2");
            Check(injected_and && !ProveDefinition(injected_library, injected_and->id).ok,
                  "u2.7 negative: injected duplicate driver cannot receive proof");
        } else {
            Check(true, "u2.7 negative: injected duplicate driver cannot receive proof");
        }
    }

    // ---- session fragments ------------------------------------------------
    if (and2) {
        std::vector<ComponentFragment> fragments;
        FragmentEdit edit;
        edit.fragment_id = "frag-session-1";
        edit.definition_id = and2->id;
        edit.content = "assign y = a & b;";
        edit.provenance_kind = ProvenanceKind::authored;
        edit.source_reference = "session authoring";
        Check(UpdateSessionFragment(work.string(), library, edit, &error),
              "u2.7: a session fragment is added, " + error);
        std::vector<ComponentFragment> session_fragments;
        bool fragments_present = false;
        Check(LoadLibraryFragments(work.string(), &session_fragments, &fragments_present, &error) &&
                  fragments_present && session_fragments.size() == 1,
              "u2.7: the session fragment is persisted");

        edit.content = "assign y = b & a;";
        Check(UpdateSessionFragment(work.string(), library, edit, &error),
              "u2.7: the same fragment can be revised in place");
        edit.provenance_kind = ProvenanceKind::extracted;
        edit.source_component_id = and2->id;
        CheckFails(UpdateSessionFragment(work.string(), library, edit, &error),
                   "u2.7 negative: a fragment cannot re-attribute its provenance in place");
        edit.provenance_kind = ProvenanceKind::authored;
        edit.source_component_id.clear();
        FragmentEdit unknown = edit;
        unknown.fragment_id = "frag-session-2";
        unknown.definition_id = "no-such-definition";
        CheckFails(UpdateSessionFragment(work.string(), library, unknown, &error),
                   "u2.7 negative: a fragment for an unknown definition is refused");
        FragmentEdit empty = edit;
        empty.fragment_id = "frag-session-3";
        empty.content.clear();
        CheckFails(UpdateSessionFragment(work.string(), library, empty, &error),
                   "u2.7 negative: an empty fragment body is refused");
        FragmentEdit oversized = edit;
        oversized.fragment_id = "frag-session-4";
        oversized.content = std::string(kMaxFragmentBytes + 1, 'x');
        CheckFails(UpdateSessionFragment(work.string(), library, oversized, &error),
                   "u2.7 negative: an oversized fragment body is refused");
    }

    // ---- the design object an instance stands for ------------------------
    if (dff8) {
        ComponentInstance bound = MakeInstance(library, "dff8", {"top", "u_bound"});
        bound.object_id = "netlist-instance-1";
        Check(ValidateComponentInstance(bound, library.locked, &error),
              "u2.7: an instance may name the design object it stands for");
        const auto bound_copy = CopyComponentInstance(bound, InstancePath{{"top", "u_bound_copy"}});
        Check(bound_copy.ok && bound_copy.instance.object_id.empty(),
              "u2.7: a copy does not claim the source's design object");
        ComponentInstance malformed = bound;
        malformed.object_id = "two tokens";
        CheckFails(ValidateComponentInstance(malformed, library.locked, &error),
                   "u2.7 negative: a design object id with whitespace is refused");
        Check(StoreLibraryInstances(work.string(), {bound}, &error),
              "u2.7: an instance with a design object persists");
        std::vector<ComponentInstance> reloaded;
        bool instances_present = false;
        Check(LoadLibraryInstances(work.string(), &reloaded, &instances_present, &error) &&
                  instances_present && reloaded.size() == 1 &&
                  reloaded.front().object_id == "netlist-instance-1",
              "u2.7: the design object binding survives persistence");
    }

    // ---- fragment history: versioning, undo, fork, migration ---------------
    {
        const fs::path history_root =
            fs::temp_directory_path() / "sigflow-u2-library-history";
        std::error_code history_ec;
        fs::remove_all(history_root, history_ec);
        fs::create_directories(history_root, history_ec);
        const std::string history_work = history_root.string();

        const ComponentDefinition* target = nullptr;
        for (const auto& definition : library.locked.definitions) {
            if (definition.name == "and2") target = &definition;
        }
        Check(target != nullptr, "u2.7/history: the target definition exists");
        if (target != nullptr) {
            FragmentEdit create;
            create.fragment_id = "frag-hist-1";
            create.definition_id = target->id;
            create.content = "assign y = a & b;";
            create.provenance_kind = ProvenanceKind::authored;
            create.source_reference = "history fixture";
            Check(UpdateSessionFragment(history_work, library, create, &error),
                  "u2.7/history: the fragment starts at version 1, " + error);

            std::vector<ComponentFragment> stored;
            bool present = false;
            Check(LoadLibraryFragments(history_work, &stored, &present, &error) && present &&
                      stored.size() == 1 && stored.front().version == 1 &&
                      stored.front().history.size() == 1 &&
                      stored.front().history.front().action == "create",
                  "u2.7/history: the first edit records a create revision");
            Check(!stored.empty() && stored.front().digest == JsonDigest(stored.front().content),
                  "u2.7/history: the head digest matches its content");

            FragmentEdit second = create;
            second.content = "assign y = a ^ b;";
            Check(UpdateSessionFragment(history_work, library, second, &error),
                  "u2.7/history: a revision is appended, " + error);
            Check(LoadLibraryFragments(history_work, &stored, &present, &error) && !stored.empty() &&
                      stored.front().version == 2 && stored.front().history.size() == 2 &&
                      stored.front().history[1].action == "edit" &&
                      stored.front().history[0].content == "assign y = a & b;",
                  "u2.7/history: the earlier content stays in the history");
            CheckFails(UpdateSessionFragment(history_work, library, second, &error),
                       "u2.7/history negative: an edit that changes nothing is refused");

            ComponentFragment restored;
            Check(UndoSessionFragment(history_work, library, "frag-hist-1", &restored, &error),
                  "u2.7/history: the previous revision can be restored, " + error);
            Check(restored.version == 3 && restored.content == "assign y = a & b;" &&
                      restored.history.size() == 3 && restored.history.back().action == "undo",
                  "u2.7/history: undo is itself a new revision");
            Check(LoadLibraryFragments(history_work, &stored, &present, &error) && !stored.empty() &&
                      stored.front().content == restored.content &&
                      stored.front().version == 3,
                  "u2.7/history: the undo survives a reload");
            CheckFails(UndoSessionFragment(history_work, library, "frag-hist-missing", nullptr,
                                           &error),
                       "u2.7/history negative: undo of an unknown fragment is refused");

            ComponentFragment forked;
            Check(ForkSessionFragment(history_work, library, "frag-hist-1", "frag-hist-2",
                                      &forked, &error),
                  "u2.7/history: a fork gets a new identity, " + error);
            Check(forked.version == 1 && forked.history.size() == 1 &&
                      forked.history.front().action == "fork" &&
                      forked.provenance.kind == ProvenanceKind::authored &&
                      forked.provenance.source_reference.find("frag-hist-1") != std::string::npos,
                  "u2.7/history: the fork records where it came from");
            Check(forked.content == "assign y = a & b;" && forked.id != "frag-hist-1",
                  "u2.7/history: the fork carries the content under a new id");
            Check(LoadLibraryFragments(history_work, &stored, &present, &error) &&
                      stored.size() == 2,
                  "u2.7/history: the source and the fork coexist");
            bool source_untouched = false;
            for (const auto& fragment : stored) {
                if (fragment.id != "frag-hist-1") continue;
                source_untouched = fragment.version == 3 && fragment.history.size() == 3;
            }
            Check(source_untouched, "u2.7/history: forking does not rewrite the source history");
            CheckFails(ForkSessionFragment(history_work, library, "frag-hist-1", "frag-hist-1",
                                           nullptr, &error),
                       "u2.7/history negative: a fork cannot reuse its source id");
            CheckFails(ForkSessionFragment(history_work, library, "frag-hist-1", "frag-hist-2",
                                           nullptr, &error),
                       "u2.7/history negative: a fork cannot reuse an existing id");
        }

        // A document written before the history format is migrated, not rejected.
        const fs::path legacy_path =
            fs::path(history_work) / "cpp-engine" / "component-fragments.json";
        const ComponentDefinition* legacy_definition = nullptr;
        for (const auto& definition : library.locked.definitions) {
            if (definition.name == "xor2") legacy_definition = &definition;
        }
        if (legacy_definition != nullptr) {
            std::error_code legacy_ec;
            fs::create_directories(legacy_path.parent_path(), legacy_ec);
            const nlohmann::json legacy = {
                {"schema", "sigflow.ir/component-fragments/1"},
                {"fragments",
                 nlohmann::json::array({nlohmann::json{
                     {"id", "frag-legacy"},
                     {"definition_id", legacy_definition->id},
                     {"content", "assign y = a ^ b;"},
                     {"provenance", {{"kind", "authored"},
                                     {"source_component_id", ""},
                                     {"source_reference", "legacy fixture"}}}}})}};
            {
                std::ofstream out(legacy_path, std::ios::binary | std::ios::trunc);
                out << legacy.dump();
            }
            std::vector<ComponentFragment> migrated;
            bool migrated_present = false;
            Check(LoadLibraryFragments(history_work, &migrated, &migrated_present, &error) &&
                      migrated_present && migrated.size() == 1,
                  "u2.7/history: a pre-history document still loads, " + error);
            Check(!migrated.empty() && migrated.front().version == 1 &&
                      migrated.front().history.size() == 1 &&
                      migrated.front().history.front().action == "migrated",
                  "u2.7/history: the legacy document is migrated to one revision");
        }

        // Corrupt content is preserved, not overwritten.
        {
            std::ofstream out(legacy_path, std::ios::binary | std::ios::trunc);
            out << "{broken";
        }
        std::vector<ComponentFragment> broken;
        bool broken_present = false;
        CheckFails(LoadLibraryFragments(history_work, &broken, &broken_present, &error),
                   "u2.7/history negative: a corrupt collection is refused");
        {
            std::ifstream in(legacy_path, std::ios::binary);
            std::string kept((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
            Check(kept == "{broken",
                  "u2.7/history: the corrupt collection is left untouched");
        }
    }

    // ---- reverse reference: design object -> library instances -------------
    {
        std::vector<ComponentInstance> bound;
        const ComponentDefinition* first = nullptr;
        for (const auto& definition : library.locked.definitions) {
            if (definition.name == "and2") first = &definition;
        }
        Check(first != nullptr, "u2.7/reverse: a definition is available");
        if (first != nullptr) {
            ComponentInstance one;
            one.definition_id = first->id;
            one.instance_path.segments = {"top", "u_one"};
            one.id = ComponentInstanceId(one.definition_id, one.instance_path);
            one.object_id = "design-object-7";
            ComponentInstance two = one;
            two.instance_path.segments = {"top", "u_two"};
            two.id = ComponentInstanceId(two.definition_id, two.instance_path);
            ComponentInstance unbound = one;
            unbound.instance_path.segments = {"top", "u_three"};
            unbound.id = ComponentInstanceId(unbound.definition_id, unbound.instance_path);
            unbound.object_id.clear();
            const auto bindings = ObjectInstanceBindings({one, two, unbound});
            Check(bindings.size() == 1 && bindings.count("design-object-7") == 1,
                  "u2.7/reverse: only bound instances appear in the reverse index");
            const auto found = bindings.find("design-object-7");
            Check(found != bindings.end() && found->second.size() == 2 &&
                      found->second[0] < found->second[1],
                  "u2.7/reverse: both instances are listed in a stable order");
            const auto empty_bindings = ObjectInstanceBindings({unbound});
            Check(empty_bindings.empty(),
                  "u2.7/reverse: an unbound instance adds no reverse reference");
        }
    }
    fs::remove_all(work, ec);
    return u2_test::Summary("u2_library_test");
}
