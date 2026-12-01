#pragma once

// U2.3 -- behavioural semantics that must survive editing and lowering.
//
// The model records what a synthesized/flattened structure loses: assignment
// order, blocking versus non-blocking, branch priority, register/latch intent,
// clock/reset/enable roles, initial state and memory read/write rules. A
// lowering that flattens control flow without carrying these facts is refused
// by DetectFlatteningHazard instead of silently changing behaviour.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

#include "graph_edit/u2_types.h"

namespace sigflow::graph_edit::u2 {

enum class AssignKind { continuous, blocking, nonblocking, initialization };
enum class ProcessKind { combinational, clocked, latched, initialization, unknown };
enum class ResetKind { none, synchronous, asynchronous };
enum class EdgeKind { none, posedge, negedge, both };

const char* AssignKindName(AssignKind kind) noexcept;
const char* ProcessKindName(ProcessKind kind) noexcept;
const char* ResetKindName(ResetKind kind) noexcept;
const char* EdgeKindName(EdgeKind kind) noexcept;
bool ParseAssignKind(const std::string& name, AssignKind* kind) noexcept;
bool ParseProcessKind(const std::string& name, ProcessKind* kind) noexcept;
bool ParseResetKind(const std::string& name, ResetKind* kind) noexcept;
bool ParseEdgeKind(const std::string& name, EdgeKind* kind) noexcept;

struct SensitivityItem {
    // "*" means an explicit wildcard sensitivity (@* / @(*) ) and is the only
    // sensitivity that is accepted without a named object.
    std::string object_id;
    EdgeKind edge = EdgeKind::none;
};

struct AssignmentRecord {
    std::string object_id;
    AssignKind kind = AssignKind::blocking;
    // Position of the statement inside the process body. Strictly increasing in
    // vector order; this is the fact a flattening pass destroys.
    std::uint32_t statement_index = 0;
    // Dominating branch guard, "" for an unconditional assignment.
    std::string condition_id;
    // Nesting depth of the guard (0 == unconditional).
    int priority = 0;
    // Memory writes carry an address expression id; scalar writes leave it empty.
    std::string address_id;
};

struct ProcessModel {
    std::string id;
    ProcessKind kind = ProcessKind::unknown;
    std::vector<SensitivityItem> sensitivity;
    std::string clock_id;
    EdgeKind clock_edge = EdgeKind::none;
    std::string reset_id;
    EdgeKind reset_edge = EdgeKind::none;
    ResetKind reset_kind = ResetKind::none;
    std::string enable_id;
    // True when the body does not assign every output on every path, which is
    // what makes the process a latch.
    bool incomplete_assignment = false;
    // Object holding the initial value (initial block / declaration initialiser).
    std::string initial_state_id;
    std::vector<AssignmentRecord> assignments;
};

struct StorageModel {
    enum class Kind { wire, reg, latch, memory, parameter, port };
    std::string id;
    Kind kind = Kind::wire;
    DataType type;
    std::vector<std::string> driver_process_ids;
    bool written_continuous = false;
    bool written_blocking = false;
    bool written_nonblocking = false;
    bool has_initial_value = false;
    LogicValue initial_value;
    // Memory read/write rules: a memory must declare its address width and
    // whether a write may overlap a read in the same cycle.
    std::string address_object_id;
    bool read_write_same_cycle = false;
};

bool ValidateProcessModel(const ProcessModel& process, std::string* error);
bool ValidateStorageModel(const StorageModel& storage, std::string* error);

struct BehaviorViolation {
    std::string code;
    std::string message;
    std::vector<std::string> object_ids;
};

const char* const* BehaviorViolationCodes(std::size_t* count) noexcept;
// Every rule is named by a stable code so a later slice can widen the set
// without renaming reports.
bool ValidateBehavior(const std::vector<ProcessModel>& processes,
                      const std::vector<StorageModel>& storage,
                      std::vector<BehaviorViolation>* violations, std::string* error);

// Detects a lowering that claims to preserve behaviour while it actually drops
// ordering or guard information. `error` explains the first concrete loss.
bool DetectFlatteningHazard(const ProcessModel& before, const ProcessModel& after,
                            std::string* error);

// Assignment order for one object inside a process, in execution order.
std::vector<std::uint32_t> AssignmentOrder(const ProcessModel& process,
                                           const std::string& object_id);
bool AssignmentOrderPreserved(const ProcessModel& before, const ProcessModel& after,
                              std::string* error);

nlohmann::json BehaviorToJson(const std::vector<ProcessModel>& processes,
                              const std::vector<StorageModel>& storage);
bool BehaviorFromJson(const nlohmann::json& json, std::vector<ProcessModel>* processes,
                      std::vector<StorageModel>* storage, std::string* error);

// ---------------------------------------------------------------------------
// Import capability
// ---------------------------------------------------------------------------

// What this slice can and cannot derive from the frozen frontend. It is a
// function rather than a paragraph so the limitation is executable: a caller
// (and a test) can ask instead of assuming, and the answer cannot drift away
// from the code without failing.
struct BehaviorImportCapability {
    bool imports_from_ast = true;
    bool imports_from_semantic_ir = false;
    std::vector<std::string> available_facts;
    std::vector<std::string> blocking_gaps;
};

BehaviorImportCapability DescribeBehaviorImport();

// ---------------------------------------------------------------------------
// AST import
// ---------------------------------------------------------------------------

struct BehaviorImportDiagnostic {
    std::string code;
    std::string message;
    std::string site_id;
};

struct BehaviorImportResult {
    bool ok = false;
    std::string error;
    std::vector<ProcessModel> processes;
    std::vector<StorageModel> storage;
    std::vector<BehaviorImportDiagnostic> diagnostics;
};

// Derives the behavioural model from the frozen frontend's AST projection.
//
// The projection carries what the model needs and nothing invented:
//   * `AST_ALWAYS` nodes, with `edge`/`clock` attributes for edge-triggered
//     processes and `AST_POSEDGE`/`AST_NEGEDGE` sensitivity children;
//   * `AST_ASSIGN_EQ` (blocking) versus `AST_ASSIGN_LE` (non-blocking);
//   * `AST_CASE`/`AST_COND` enclosing each assignment, which yields the branch
//     guard, the nesting priority and therefore latch detection;
//   * `AST_MEMORY` declarations and `AST_RANGE` index children on an assignment
//     target, which yields the memory address;
//   * `AST_INITIAL` for initialization processes.
//
// A construct outside that vocabulary is reported as a diagnostic and skipped;
// it is never turned into a fact. Imports that would produce a model failing its
// own validator return `ok=false` with the validator message.
BehaviorImportResult ImportBehaviorFromAst(const nlohmann::json& source_ir,
                                           const nlohmann::json& semantic_ir);

}  // namespace sigflow::graph_edit::u2
