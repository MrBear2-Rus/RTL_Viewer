// U2.3 runtime acceptance: assignment order, blocking/non-blocking, priority,
// register/latch intent, clock/reset/enable roles, initial state, memory rules
// and the refusal to flatten control flow in a way that changes behaviour.
//
// Run: graph-edit-u2-behavior-test   (exit code 0 == all checks pass)

#include <algorithm>
#include <string>
#include <vector>

#include "graph_edit/u2_behavior.h"
#include "u2_test_support.h"

namespace {

using namespace sigflow::graph_edit::u2;
using u2_test::Check;
using u2_test::CheckFails;

DataType Vector(std::uint32_t width) {
    DataType type;
    type.klass = TypeClass::bit_vector;
    type.width = width;
    type.is_four_state = true;
    return type;
}

StorageModel MakeStorage(const std::string& id, std::uint32_t width,
                         StorageModel::Kind kind = StorageModel::Kind::reg) {
    StorageModel storage;
    storage.id = id;
    storage.kind = kind;
    storage.type = Vector(width);
    if (kind == StorageModel::Kind::memory) {
        storage.type.klass = TypeClass::memory;
        storage.type.unpacked_dims = {LogicRange{0, 15}};
    }
    return storage;
}

AssignmentRecord MakeAssignment(const std::string& object, std::uint32_t index,
                                AssignKind kind = AssignKind::nonblocking,
                                const std::string& condition = std::string(),
                                int priority = 0) {
    AssignmentRecord record;
    record.object_id = object;
    record.statement_index = index;
    record.kind = kind;
    record.condition_id = condition;
    record.priority = priority;
    return record;
}

ProcessModel ClockedProcess() {
    ProcessModel process;
    process.id = "p_clk";
    process.kind = ProcessKind::clocked;
    process.clock_id = "clk";
    process.clock_edge = EdgeKind::posedge;
    process.reset_id = "rst_n";
    process.reset_edge = EdgeKind::negedge;
    process.reset_kind = ResetKind::asynchronous;
    process.sensitivity = {{"clk", EdgeKind::posedge}, {"rst_n", EdgeKind::negedge}};
    process.assignments = {MakeAssignment("q", 0), MakeAssignment("q", 1)};
    return process;
}

bool HasCode(const std::vector<BehaviorViolation>& violations, const std::string& code) {
    for (const auto& violation : violations) {
        if (violation.code == code) return true;
    }
    return false;
}

void CheckValidModels() {
    std::string error;
    const ProcessModel clocked = ClockedProcess();
    Check(ValidateProcessModel(clocked, &error),
          "u2.3: a clocked process with an asynchronous reset validates");

    ProcessModel synchronous = clocked;
    synchronous.reset_kind = ResetKind::synchronous;
    synchronous.sensitivity = {{"clk", EdgeKind::posedge}};
    Check(ValidateProcessModel(synchronous, &error),
          "u2.3: a clocked process with a synchronous reset validates");

    ProcessModel combinational;
    combinational.id = "p_comb";
    combinational.kind = ProcessKind::combinational;
    combinational.sensitivity = {{"a", EdgeKind::none}, {"b", EdgeKind::none}};
    combinational.assignments = {MakeAssignment("y", 0, AssignKind::blocking)};
    Check(ValidateProcessModel(combinational, &error),
          "u2.3: a combinational process with a sensitivity list validates");

    ProcessModel latched = combinational;
    latched.id = "p_latch";
    latched.kind = ProcessKind::latched;
    latched.incomplete_assignment = true;
    Check(ValidateProcessModel(latched, &error),
          "u2.3: a latched process that leaves outputs unassigned validates");

    ProcessModel initialization;
    initialization.id = "p_init";
    initialization.kind = ProcessKind::initialization;
    initialization.assignments = {MakeAssignment("q", 0, AssignKind::initialization)};
    Check(ValidateProcessModel(initialization, &error),
          "u2.3: an initialization process validates");

    StorageModel memory = MakeStorage("mem", 8, StorageModel::Kind::memory);
    memory.address_object_id = "addr";
    Check(ValidateStorageModel(memory, &error),
          "u2.3: a memory that names its address object validates");
    StorageModel memory_without_address = memory;
    memory_without_address.address_object_id.clear();
    CheckFails(ValidateStorageModel(memory_without_address, &error),
               "u2.3 negative: a memory without an address object is rejected");
    StorageModel scalar_with_address = MakeStorage("q2", 4);
    scalar_with_address.address_object_id = "addr";
    CheckFails(ValidateStorageModel(scalar_with_address, &error),
               "u2.3 negative: a scalar that declares an address object is rejected");
    StorageModel driven_parameter = MakeStorage("P", 4, StorageModel::Kind::parameter);
    driven_parameter.written_continuous = true;
    CheckFails(ValidateStorageModel(driven_parameter, &error),
               "u2.3 negative: a driven parameter is rejected");
    StorageModel wrong_initial = MakeStorage("q3", 4);
    wrong_initial.has_initial_value = true;
    wrong_initial.initial_value = LogicValue::FromBinary("101010");
    CheckFails(ValidateStorageModel(wrong_initial, &error),
               "u2.3 negative: an initial value that disagrees with the width is rejected");
    StorageModel driven_latch = MakeStorage("l", 1, StorageModel::Kind::latch);
    driven_latch.written_continuous = true;
    CheckFails(ValidateStorageModel(driven_latch, &error),
               "u2.3 negative: a continuously driven latch is rejected");
}

void CheckProcessRejections() {
    std::string error;
    ProcessModel valid = ClockedProcess();

    ProcessModel no_clock = valid;
    no_clock.clock_id.clear();
    CheckFails(ValidateProcessModel(no_clock, &error),
               "u2.3 negative: a clocked process without a clock is rejected");

    ProcessModel no_edge = valid;
    no_edge.clock_edge = EdgeKind::none;
    CheckFails(ValidateProcessModel(no_edge, &error),
               "u2.3 negative: a clocked process without a clock edge is rejected");

    ProcessModel clock_not_listed = valid;
    clock_not_listed.sensitivity = {{"rst_n", EdgeKind::negedge}};
    CheckFails(ValidateProcessModel(clock_not_listed, &error),
               "u2.3 negative: a clock missing from the sensitivity list is rejected");

    ProcessModel async_reset_not_listed = valid;
    async_reset_not_listed.sensitivity = {{"clk", EdgeKind::posedge}};
    CheckFails(ValidateProcessModel(async_reset_not_listed, &error),
               "u2.3 negative: an asynchronous reset missing from the sensitivity list is rejected");

    ProcessModel sync_reset_listed = valid;
    sync_reset_listed.reset_kind = ResetKind::synchronous;
    CheckFails(ValidateProcessModel(sync_reset_listed, &error),
               "u2.3 negative: a synchronous reset inside the sensitivity list is rejected");

    ProcessModel reset_without_kind = valid;
    reset_without_kind.reset_kind = ResetKind::none;
    CheckFails(ValidateProcessModel(reset_without_kind, &error),
               "u2.3 negative: a named reset without a reset kind is rejected");

    ProcessModel combinational;
    combinational.id = "p_comb";
    combinational.kind = ProcessKind::combinational;
    combinational.sensitivity = {{"a", EdgeKind::none}};
    ProcessModel inferred_latch = combinational;
    inferred_latch.incomplete_assignment = true;
    CheckFails(ValidateProcessModel(inferred_latch, &error),
               "u2.3 negative: a combinational process that infers a latch is rejected");

    ProcessModel no_sensitivity = combinational;
    no_sensitivity.sensitivity.clear();
    CheckFails(ValidateProcessModel(no_sensitivity, &error),
               "u2.3 negative: a combinational process without sensitivity is rejected");

    ProcessModel latched = combinational;
    latched.kind = ProcessKind::latched;
    CheckFails(ValidateProcessModel(latched, &error),
               "u2.3 negative: a latched process that assigns everything is rejected");

    ProcessModel latched_with_clock = latched;
    latched_with_clock.incomplete_assignment = true;
    latched_with_clock.clock_id = "clk";
    CheckFails(ValidateProcessModel(latched_with_clock, &error),
               "u2.3 negative: a latch that names a clock is rejected");

    ProcessModel initialization;
    initialization.id = "p_init";
    initialization.kind = ProcessKind::initialization;
    initialization.clock_id = "clk";
    CheckFails(ValidateProcessModel(initialization, &error),
               "u2.3 negative: an initialization process that names a clock is rejected");

    ProcessModel unnamed = valid;
    unnamed.assignments = {MakeAssignment("", 0)};
    CheckFails(ValidateProcessModel(unnamed, &error),
               "u2.3 negative: an assignment to an unnamed object is rejected");

    ProcessModel out_of_order = valid;
    out_of_order.assignments = {MakeAssignment("q", 3), MakeAssignment("q", 1)};
    CheckFails(ValidateProcessModel(out_of_order, &error),
               "u2.3 negative: assignments listed out of statement order are rejected");

    ProcessModel continuous_inside = valid;
    continuous_inside.assignments = {MakeAssignment("q", 0, AssignKind::continuous)};
    CheckFails(ValidateProcessModel(continuous_inside, &error),
               "u2.3 negative: a continuous assignment inside a process is rejected");
}

void CheckOrderAndFlattening() {
    ProcessModel process = ClockedProcess();
    process.assignments = {MakeAssignment("q", 0), MakeAssignment("d", 1),
                           MakeAssignment("q", 2, AssignKind::nonblocking, "cond", 1)};
    const std::vector<std::uint32_t> order = AssignmentOrder(process, "q");
    Check(order.size() == 2 && order[0] == 0 && order[1] == 2,
          "u2.3: assignment order keeps only the requested object, in statement order");
    Check(AssignmentOrder(process, "absent").empty(),
          "u2.3: an unwritten object has no assignment order");

    std::string error;
    Check(AssignmentOrderPreserved(process, process, &error),
          "u2.3: an unchanged process preserves assignment order");
    Check(DetectFlatteningHazard(process, process, &error),
          "u2.3: an unchanged process is not a flattening hazard");

    ProcessModel unguarded = process;
    unguarded.assignments[2].condition_id.clear();
    unguarded.assignments[2].priority = 0;
    CheckFails(DetectFlatteningHazard(process, unguarded, &error),
               "u2.3 negative: dropping a branch guard is a flattening hazard");

    ProcessModel priority_lost = process;
    priority_lost.assignments[2].priority = 0;
    CheckFails(DetectFlatteningHazard(process, priority_lost, &error),
               "u2.3 negative: dropping branch priority is a flattening hazard");

    ProcessModel kind_changed = process;
    kind_changed.assignments[0].kind = AssignKind::blocking;
    CheckFails(DetectFlatteningHazard(process, kind_changed, &error),
               "u2.3 negative: turning a non-blocking assignment into a blocking one is a hazard");

    ProcessModel shortened = process;
    shortened.assignments.pop_back();
    CheckFails(DetectFlatteningHazard(process, shortened, &error),
               "u2.3 negative: dropping an assignment is a flattening hazard");

    ProcessModel reordered = process;
    reordered.assignments[0] = MakeAssignment("d", 0);
    reordered.assignments[1] = MakeAssignment("q", 1);
    CheckFails(DetectFlatteningHazard(process, reordered, &error),
               "u2.3 negative: reordering assignments is a flattening hazard");

    ProcessModel reclocked = process;
    reclocked.clock_id = "clk2";
    CheckFails(DetectFlatteningHazard(process, reclocked, &error),
               "u2.3 negative: changing the clock is a flattening hazard");

    ProcessModel renamed = process;
    renamed.id = "other";
    CheckFails(DetectFlatteningHazard(process, renamed, &error),
               "u2.3 negative: changing the process identity is a flattening hazard");
}

void CheckBehaviourRules() {
    std::vector<BehaviorViolation> violations;
    std::string error;

    ProcessModel clocked = ClockedProcess();
    clocked.assignments = {MakeAssignment("q", 0)};
    StorageModel q = MakeStorage("q", 4);
    q.driver_process_ids = {"p_clk"};
    q.written_nonblocking = true;
    Check(ValidateBehavior({clocked}, {q}, &violations, &error) && violations.empty(),
          "u2.3: a clean clocked process reports no behaviour violation");

    // Two clock domains driving one object.
    ProcessModel second = ClockedProcess();
    second.id = "p_clk2";
    second.clock_id = "clk2";
    second.sensitivity = {{"clk2", EdgeKind::posedge}, {"rst_n", EdgeKind::negedge}};
    second.assignments = {MakeAssignment("q", 0)};
    StorageModel shared = MakeStorage("q", 4);
    shared.driver_process_ids = {"p_clk", "p_clk2"};
    shared.written_nonblocking = true;
    ValidateBehavior({clocked, second}, {shared}, &violations, &error);
    Check(HasCode(violations, "multiple-clock-drivers"),
          "u2.3 negative: two clock domains writing one object are reported");

    // Blocking and non-blocking to the same object.
    ProcessModel blocking_writer = clocked;
    blocking_writer.id = "p_block";
    blocking_writer.assignments = {MakeAssignment("q", 0, AssignKind::blocking)};
    ProcessModel nonblocking_writer = clocked;
    nonblocking_writer.id = "p_nonblock";
    nonblocking_writer.assignments = {MakeAssignment("q", 0)};
    StorageModel mixed = MakeStorage("q", 4);
    mixed.driver_process_ids = {"p_block", "p_nonblock"};
    ValidateBehavior({blocking_writer, nonblocking_writer}, {mixed}, &violations, &error);
    Check(HasCode(violations, "mixed-assignment-kinds"),
          "u2.3 negative: blocking and non-blocking writes to one object are reported");
    Check(HasCode(violations, "blocking-write-in-clocked-process"),
          "u2.3: a blocking write inside a clocked process is reported");

    // Continuous plus procedural.
    StorageModel wire = MakeStorage("w", 1, StorageModel::Kind::wire);
    wire.written_continuous = true;
    wire.written_blocking = true;
    wire.driver_process_ids = {"p_block"};
    ValidateBehavior({blocking_writer}, {wire}, &violations, &error);
    Check(HasCode(violations, "continuous-and-procedural"),
          "u2.3 negative: continuous and procedural drivers on one object are reported");

    // No driver at all.
    StorageModel orphan = MakeStorage("orphan", 1);
    ValidateBehavior({}, {orphan}, &violations, &error);
    Check(HasCode(violations, "no-driver"),
          "u2.3 negative: an undriven register is reported");

    // Driver without a declaration.
    ValidateBehavior({clocked}, {}, &violations, &error);
    Check(HasCode(violations, "undeclared-driver"),
          "u2.3 negative: an assignment to an undeclared object is reported");

    // Memory written continuously.
    StorageModel memory = MakeStorage("mem", 8, StorageModel::Kind::memory);
    memory.address_object_id = "addr";
    memory.written_continuous = true;
    ValidateBehavior({}, {memory}, &violations, &error);
    Check(HasCode(violations, "memory-continuous-driver"),
          "u2.3 negative: a continuously written memory is reported");
}

void CheckBehaviourCodec() {
    ProcessModel clocked = ClockedProcess();
    StorageModel q = MakeStorage("q", 2);
    q.driver_process_ids = {"p_clk"};
    q.written_nonblocking = true;
    q.has_initial_value = true;
    q.initial_value = LogicValue::FromBinary("10");

    const nlohmann::json document = BehaviorToJson({clocked}, {q});
    std::vector<ProcessModel> processes;
    std::vector<StorageModel> storage;
    std::string error;
    Check(BehaviorFromJson(document, &processes, &storage, &error),
          "u2.3: the behaviour codec decodes its own output");
    Check(processes.size() == 1 && storage.size() == 1,
          "u2.3: the behaviour codec preserves both collections");
    Check(nlohmann::json(BehaviorToJson(processes, storage)) == document,
          "u2.3: behaviour round trip is lossless");

    nlohmann::json unsupported = document;
    unsupported["schema"] = "sigflow.behavior/0";
    CheckFails(BehaviorFromJson(unsupported, &processes, &storage, &error),
               "u2.3 negative: an unsupported behaviour schema is rejected");
}

void CheckImportCapability() {
    const BehaviorImportCapability capability = DescribeBehaviorImport();
    Check(capability.imports_from_ast,
          "u2.3: the behaviour model is imported from the frozen AST");
    Check(!capability.imports_from_semantic_ir,
          "u2.3: the semantic IR is not a behaviour source and is not claimed as one");
    Check(!capability.blocking_gaps.empty(),
          "u2.3: the import limitation names the concrete missing facts");
    Check(capability.available_facts.size() >= 7,
          "u2.3: the import capability states the facts it does derive");
    bool mentions_nba = false;
    for (const auto& fact : capability.available_facts) {
        if (fact.find("non-blocking") != std::string::npos) mentions_nba = true;
    }
    Check(mentions_nba, "u2.3: the derived facts include blocking versus non-blocking");
}

}  // namespace

int main() {
    CheckValidModels();
    CheckProcessRejections();
    CheckOrderAndFlattening();
    CheckBehaviourRules();
    CheckBehaviourCodec();
    CheckImportCapability();
    return u2_test::Summary("u2_behavior_test");
}
