#pragma once

// U2.7 -- a real, versioned, persistable component library.
//
// This is not derived from a netlist. A library is an authored document with a
// stable identity: library id, library version, and a content digest over the
// normalised document. Locking it validates every definition, every fragment and
// every declared capability, and the normalised document is what gets persisted
// in a content-addressed store, so the same library always has the same digest.
//
// Two capabilities are executable rather than declarative:
//   * emission builds Verilog from the definition's ports and its authored body;
//   * proof checks the authored truth table is complete and consistent with the
//     declared port shape. A definition that declares a capability without the
//     data to serve it is rejected at parse time, not silently accepted.
//
// Instances are bound to a locked library (id + version + digest), validated
// against its ports and parameters, persisted as a collection, and always mint a
// new identity when copied.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "graph_edit/u2_component.h"

namespace sigflow::graph_edit::u2 {

inline constexpr const char* kComponentLibrarySchema = "sigflow.ir/component-library/1";
inline constexpr const char* kComponentInstancesSchema =
    "sigflow.ir/component-instances/1";

// Behaviour data that makes the declared capabilities real. Keyed by definition
// name in the authored file so it stays readable.
struct DefinitionBehaviour {
    // Structural assignment statements, e.g. "assign y = a & b;". Used when no
    // per-output expression is declared.
    std::string body;
    // Output name -> expression. The emitter builds the RTL from these and the
    // prover parses the emitted RTL back, so the proof is about the emitted text.
    std::map<std::string, std::string> expressions;
    // Complete truth table rows, "inputs:outputs" using binary digits, e.g. "11:1".
    std::vector<std::string> table;
};

struct ComponentLibrary {
    std::string library_id;
    std::string library_version;
    // Content digest of the normalised document; also the storage key.
    std::string digest;
    LockedLibrary locked;
    std::vector<ComponentFragment> fragments;
    std::map<std::string, DefinitionBehaviour> behaviour;  // by definition id
    nlohmann::json document = nlohmann::json::object();

    const ComponentDefinition* Find(const std::string& definition_id) const;
    const DefinitionBehaviour* BehaviourOf(const std::string& definition_id) const;
};

// <project directory>/component-library.json
std::string ComponentLibraryPathFor(const std::string& project_config_path);

bool ParseComponentLibrary(const nlohmann::json& document, ComponentLibrary* library,
                           std::string* error);
bool LoadComponentLibraryFile(const std::string& path, ComponentLibrary* library,
                              std::string* error);

// <work>/cpp-engine/component-library
std::string ComponentLibraryDirectory(const std::string& work_directory);
// Content addressed by `library.digest`; immutable and never overwritten.
bool StoreComponentLibrary(const std::string& work_directory, const ComponentLibrary& library,
                           std::string* error);
bool LoadStoredComponentLibrary(const std::string& work_directory, const std::string& digest,
                                ComponentLibrary* library, std::string* error);

// The locked identity must still match, otherwise the session refuses the load.
bool ValidateLibraryLock(const ComponentLibrary& library, const std::string& expected_version,
                         const std::string& expected_digest, std::string* error);

struct ComponentEmission {
    bool ok = false;
    std::string error;
    std::string verilog;
    std::string module_name;
};

// Builds a Verilog module from the definition's ports and its authored body.
ComponentEmission EmitDefinition(const ComponentLibrary& library,
                                 const std::string& definition_id);

struct ComponentProof {
    bool ok = false;
    std::string error;
    std::size_t rows = 0;
    std::size_t input_bits = 0;
    std::size_t output_bits = 0;
    std::size_t assignments = 0;
    std::string evidence;
};

// Per-input proof that the *emitted RTL* reproduces the authored truth table.
//
// The proof parses the `assign` statements out of the emitted text, evaluates
// them for every row of the table and compares the result. It is refused (with a
// reason) when the proof is undefined: a parameterized definition, a sequential
// definition, multi-bit ports, or an emitted body that is not a parseable
// assignment. That refusal is the answer, not a silent pass.
ComponentProof ProveDefinition(const ComponentLibrary& library,
                               const std::string& definition_id);

// ---------------------------------------------------------------------------
// Instances
// ---------------------------------------------------------------------------

nlohmann::json InstanceToJson(const ComponentInstance& instance);
bool InstanceFromJson(const nlohmann::json& json, ComponentInstance* instance,
                      std::string* error);

// <work>/cpp-engine/component-instances.json
bool StoreLibraryInstances(const std::string& work_directory,
                           const std::vector<ComponentInstance>& instances, std::string* error);
bool LoadLibraryInstances(const std::string& work_directory,
                          std::vector<ComponentInstance>* instances, bool* present,
                          std::string* error);

// ---------------------------------------------------------------------------
// Session fragments
// ---------------------------------------------------------------------------
//
// Fragments shipped with the library are read-only. A session may add its own
// fragment or revise the content of one, and that edit is persisted separately
// and revalidated on the next open. The safety rules are:
//   * the provenance of one fragment id is immutable: re-attributing history
//     needs a new id, so an extraction cannot be turned into an authoring (or
//     the other way round) in place;
//   * content is bounded and must not contain a NUL byte;
//   * the definition must exist in the locked library and the fragment must pass
//     the same provenance rules as an authored one.
struct FragmentEdit {
    std::string fragment_id;
    std::string definition_id;
    std::string content;
    ProvenanceKind provenance_kind = ProvenanceKind::authored;
    std::string source_component_id;
    std::string source_reference;
};

bool ApplyFragmentEdit(const ComponentLibrary& library,
                       const std::vector<ComponentFragment>& current,
                       const FragmentEdit& edit, std::vector<ComponentFragment>* next,
                       std::string* error);

inline constexpr std::size_t kMaxFragmentBytes = 64 * 1024;

// <work>/cpp-engine/component-fragments.json
bool StoreLibraryFragments(const std::string& work_directory,
                           const std::vector<ComponentFragment>& fragments, std::string* error);
bool LoadLibraryFragments(const std::string& work_directory,
                          std::vector<ComponentFragment>* fragments, bool* present,
                          std::string* error);
bool UpdateSessionFragment(const std::string& work_directory, const ComponentLibrary& library,
                           const FragmentEdit& edit, std::string* error);

// Appends a revision that restores the content of the previous revision. The
// history is never rewritten, so an undo is itself undoable.
bool UndoSessionFragment(const std::string& work_directory, const ComponentLibrary& library,
                         const std::string& fragment_id, ComponentFragment* restored,
                         std::string* error);

// Starts a new identity that carries the content of `source_fragment_id`. The new
// id gets its own provenance ("authored", referencing the fork), because
// re-attributing the source in place would rewrite its history.
bool ForkSessionFragment(const std::string& work_directory, const ComponentLibrary& library,
                         const std::string& source_fragment_id,
                         const std::string& new_fragment_id, ComponentFragment* created,
                         std::string* error);

// Reverse index of the library -> graph references: which instances point at one
// design object.
std::map<std::string, std::vector<std::string>> ObjectInstanceBindings(
    const std::vector<ComponentInstance>& instances);

}  // namespace sigflow::graph_edit::u2
