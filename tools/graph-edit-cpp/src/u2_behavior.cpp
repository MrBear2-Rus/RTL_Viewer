#include "graph_edit/u2_behavior.h"

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <set>
#include <utility>

namespace sigflow::graph_edit::u2 {
namespace {

bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

bool HasSensitivity(const ProcessModel& process, const std::string& object_id,
                    EdgeKind edge) {
    for (const auto& item : process.sensitivity) {
        if (item.object_id != object_id) continue;
        if (edge == EdgeKind::none) return true;
        if (item.edge == edge) return true;
    }
    return false;
}

void Add(std::vector<BehaviorViolation>* violations, std::string code, std::string message,
         std::vector<std::string> object_ids) {
    BehaviorViolation violation;
    violation.code = std::move(code);
    violation.message = std::move(message);
    violation.object_ids = std::move(object_ids);
    violations->push_back(std::move(violation));
}

const char* StorageKindName(StorageModel::Kind kind) noexcept {
    switch (kind) {
        case StorageModel::Kind::wire: return "wire";
        case StorageModel::Kind::reg: return "reg";
        case StorageModel::Kind::latch: return "latch";
        case StorageModel::Kind::memory: return "memory";
        case StorageModel::Kind::parameter: return "parameter";
        case StorageModel::Kind::port: return "port";
    }
    return "unknown";
}

bool ParseStorageKind(const std::string& name, StorageModel::Kind* kind) noexcept {
    if (!kind) return false;
    for (int index = 0; index <= static_cast<int>(StorageModel::Kind::port); ++index) {
        const auto candidate = static_cast<StorageModel::Kind>(index);
        if (name == StorageKindName(candidate)) {
            *kind = candidate;
            return true;
        }
    }
    return false;
}

nlohmann::json ProcessToJson(const ProcessModel& process) {
    nlohmann::json sensitivity = nlohmann::json::array();
    for (const auto& item : process.sensitivity) {
        sensitivity.push_back(nlohmann::json{{"object_id", item.object_id},
                                             {"edge", EdgeKindName(item.edge)}});
    }
    nlohmann::json assignments = nlohmann::json::array();
    for (const auto& assignment : process.assignments) {
        assignments.push_back(nlohmann::json{{"object_id", assignment.object_id},
                                             {"kind", AssignKindName(assignment.kind)},
                                             {"statement_index", assignment.statement_index},
                                             {"condition_id", assignment.condition_id},
                                             {"priority", assignment.priority},
                                             {"address_id", assignment.address_id}});
    }
    nlohmann::json document = nlohmann::json::object();
    document["id"] = process.id;
    document["kind"] = ProcessKindName(process.kind);
    document["sensitivity"] = std::move(sensitivity);
    document["clock_id"] = process.clock_id;
    document["clock_edge"] = EdgeKindName(process.clock_edge);
    document["reset_id"] = process.reset_id;
    document["reset_edge"] = EdgeKindName(process.reset_edge);
    document["reset_kind"] = ResetKindName(process.reset_kind);
    document["enable_id"] = process.enable_id;
    document["incomplete_assignment"] = process.incomplete_assignment;
    document["initial_state_id"] = process.initial_state_id;
    document["assignments"] = std::move(assignments);
    return document;
}

bool ProcessFromJson(const nlohmann::json& json, ProcessModel* process, std::string* error) {
    if (!json.is_object()) return Fail(error, "process must be a JSON object");
    ProcessModel parsed;
    parsed.id = json.value("id", std::string{});
    if (!ParseProcessKind(json.value("kind", std::string{}), &parsed.kind)) {
        return Fail(error, "process '" + parsed.id + "' has an unknown kind");
    }
    const auto sensitivity = json.find("sensitivity");
    if (sensitivity != json.end()) {
        if (!sensitivity->is_array()) return Fail(error, "process sensitivity must be an array");
        for (const auto& item : *sensitivity) {
            if (!item.is_object()) return Fail(error, "sensitivity entry must be an object");
            SensitivityItem entry;
            entry.object_id = item.value("object_id", std::string{});
            if (!ParseEdgeKind(item.value("edge", std::string{}), &entry.edge)) {
                return Fail(error, "sensitivity entry has an unknown edge");
            }
            parsed.sensitivity.push_back(std::move(entry));
        }
    }
    parsed.clock_id = json.value("clock_id", std::string{});
    if (!ParseEdgeKind(json.value("clock_edge", std::string{}), &parsed.clock_edge)) {
        return Fail(error, "process '" + parsed.id + "' has an unknown clock edge");
    }
    parsed.reset_id = json.value("reset_id", std::string{});
    if (!ParseEdgeKind(json.value("reset_edge", std::string{}), &parsed.reset_edge)) {
        return Fail(error, "process '" + parsed.id + "' has an unknown reset edge");
    }
    if (!ParseResetKind(json.value("reset_kind", std::string{}), &parsed.reset_kind)) {
        return Fail(error, "process '" + parsed.id + "' has an unknown reset kind");
    }
    parsed.enable_id = json.value("enable_id", std::string{});
    parsed.incomplete_assignment = json.value("incomplete_assignment", false);
    parsed.initial_state_id = json.value("initial_state_id", std::string{});
    const auto assignments = json.find("assignments");
    if (assignments != json.end()) {
        if (!assignments->is_array()) return Fail(error, "process assignments must be an array");
        for (const auto& item : *assignments) {
            if (!item.is_object()) return Fail(error, "assignment entry must be an object");
            AssignmentRecord record;
            record.object_id = item.value("object_id", std::string{});
            if (!ParseAssignKind(item.value("kind", std::string{}), &record.kind)) {
                return Fail(error, "assignment has an unknown kind");
            }
            record.statement_index = item.value("statement_index", 0u);
            record.condition_id = item.value("condition_id", std::string{});
            record.priority = item.value("priority", 0);
            record.address_id = item.value("address_id", std::string{});
            parsed.assignments.push_back(std::move(record));
        }
    }
    if (!ValidateProcessModel(parsed, error)) return false;
    *process = std::move(parsed);
    return true;
}

nlohmann::json StorageToJson(const StorageModel& storage) {
    nlohmann::json document = nlohmann::json::object();
    document["id"] = storage.id;
    document["kind"] = StorageKindName(storage.kind);
    document["type"] = DataTypeToJson(storage.type);
    document["driver_process_ids"] = storage.driver_process_ids;
    document["written_continuous"] = storage.written_continuous;
    document["written_blocking"] = storage.written_blocking;
    document["written_nonblocking"] = storage.written_nonblocking;
    document["has_initial_value"] = storage.has_initial_value;
    if (storage.has_initial_value) {
        document["initial_value"] = LogicValueToJson(storage.initial_value);
    }
    document["address_object_id"] = storage.address_object_id;
    document["read_write_same_cycle"] = storage.read_write_same_cycle;
    return document;
}

bool StorageFromJson(const nlohmann::json& json, StorageModel* storage, std::string* error) {
    if (!json.is_object()) return Fail(error, "storage must be a JSON object");
    StorageModel parsed;
    parsed.id = json.value("id", std::string{});
    if (!ParseStorageKind(json.value("kind", std::string{}), &parsed.kind)) {
        return Fail(error, "storage '" + parsed.id + "' has an unknown kind");
    }
    const auto type = json.find("type");
    if (type == json.end()) return Fail(error, "storage '" + parsed.id + "' has no type");
    if (!DataTypeFromJson(*type, &parsed.type, error)) return false;
    const auto drivers = json.find("driver_process_ids");
    if (drivers != json.end()) {
        if (!drivers->is_array()) return Fail(error, "driver_process_ids must be an array");
        for (const auto& driver : *drivers) {
            if (!driver.is_string()) return Fail(error, "driver_process_ids holds a non-string");
            parsed.driver_process_ids.push_back(driver.get<std::string>());
        }
    }
    parsed.written_continuous = json.value("written_continuous", false);
    parsed.written_blocking = json.value("written_blocking", false);
    parsed.written_nonblocking = json.value("written_nonblocking", false);
    parsed.has_initial_value = json.value("has_initial_value", false);
    if (parsed.has_initial_value) {
        const auto initial = json.find("initial_value");
        if (initial == json.end()) return Fail(error, "storage claims an initial value but carries none");
        if (!LogicValueFromJson(*initial, &parsed.initial_value, error)) return false;
    }
    parsed.address_object_id = json.value("address_object_id", std::string{});
    parsed.read_write_same_cycle = json.value("read_write_same_cycle", false);
    if (!ValidateStorageModel(parsed, error)) return false;
    *storage = std::move(parsed);
    return true;
}

}  // namespace

const char* AssignKindName(AssignKind kind) noexcept {
    switch (kind) {
        case AssignKind::continuous: return "continuous";
        case AssignKind::blocking: return "blocking";
        case AssignKind::nonblocking: return "nonblocking";
        case AssignKind::initialization: return "initialization";
    }
    return "unknown";
}

const char* ProcessKindName(ProcessKind kind) noexcept {
    switch (kind) {
        case ProcessKind::combinational: return "combinational";
        case ProcessKind::clocked: return "clocked";
        case ProcessKind::latched: return "latched";
        case ProcessKind::initialization: return "initialization";
        case ProcessKind::unknown: return "unknown";
    }
    return "unknown";
}

const char* ResetKindName(ResetKind kind) noexcept {
    switch (kind) {
        case ResetKind::none: return "none";
        case ResetKind::synchronous: return "synchronous";
        case ResetKind::asynchronous: return "asynchronous";
    }
    return "none";
}

const char* EdgeKindName(EdgeKind kind) noexcept {
    switch (kind) {
        case EdgeKind::none: return "none";
        case EdgeKind::posedge: return "posedge";
        case EdgeKind::negedge: return "negedge";
        case EdgeKind::both: return "both";
    }
    return "none";
}

bool ParseAssignKind(const std::string& name, AssignKind* kind) noexcept {
    if (!kind) return false;
    for (int index = 0; index <= static_cast<int>(AssignKind::initialization); ++index) {
        const auto candidate = static_cast<AssignKind>(index);
        if (name == AssignKindName(candidate)) {
            *kind = candidate;
            return true;
        }
    }
    return false;
}

bool ParseProcessKind(const std::string& name, ProcessKind* kind) noexcept {
    if (!kind) return false;
    for (int index = 0; index <= static_cast<int>(ProcessKind::unknown); ++index) {
        const auto candidate = static_cast<ProcessKind>(index);
        if (name == ProcessKindName(candidate)) {
            *kind = candidate;
            return true;
        }
    }
    return false;
}

bool ParseResetKind(const std::string& name, ResetKind* kind) noexcept {
    if (!kind) return false;
    for (int index = 0; index <= static_cast<int>(ResetKind::asynchronous); ++index) {
        const auto candidate = static_cast<ResetKind>(index);
        if (name == ResetKindName(candidate)) {
            *kind = candidate;
            return true;
        }
    }
    return false;
}

bool ParseEdgeKind(const std::string& name, EdgeKind* kind) noexcept {
    if (!kind) return false;
    for (int index = 0; index <= static_cast<int>(EdgeKind::both); ++index) {
        const auto candidate = static_cast<EdgeKind>(index);
        if (name == EdgeKindName(candidate)) {
            *kind = candidate;
            return true;
        }
    }
    return false;
}

bool ValidateProcessModel(const ProcessModel& process, std::string* error) {
    if (process.id.empty()) return Fail(error, "process has no id");
    if (process.kind == ProcessKind::unknown) {
        return Fail(error, "process '" + process.id + "' has an unknown kind");
    }

    std::uint32_t previous_index = 0;
    bool first = true;
    for (const auto& assignment : process.assignments) {
        if (assignment.object_id.empty()) {
            return Fail(error, "process '" + process.id + "' assigns an unnamed object");
        }
        if (!first && assignment.statement_index < previous_index) {
            return Fail(error, "process '" + process.id +
                                   "' lists assignments out of statement order");
        }
        previous_index = assignment.statement_index;
        first = false;
        if (assignment.kind == AssignKind::continuous) {
            return Fail(error, "process '" + process.id +
                                   "' records a continuous assignment inside a procedural body");
        }
        if (assignment.kind == AssignKind::initialization &&
            process.kind != ProcessKind::initialization) {
            return Fail(error, "process '" + process.id +
                                   "' records an initializer outside an initialization process");
        }
    }

    for (const auto& item : process.sensitivity) {
        if (item.object_id.empty()) {
            return Fail(error, "process '" + process.id + "' has an unnamed sensitivity item");
        }
    }

    switch (process.kind) {
        case ProcessKind::combinational:
            if (process.sensitivity.empty()) {
                return Fail(error, "combinational process '" + process.id +
                                       "' has no sensitivity list");
            }
            if (!process.clock_id.empty()) {
                return Fail(error, "combinational process '" + process.id + "' names a clock");
            }
            if (process.reset_kind != ResetKind::none) {
                return Fail(error, "combinational process '" + process.id + "' names a reset");
            }
            if (process.incomplete_assignment) {
                return Fail(error, "combinational process '" + process.id +
                                       "' leaves outputs unassigned, which infers a latch");
            }
            break;
        case ProcessKind::latched:
            if (!process.incomplete_assignment) {
                return Fail(error, "latched process '" + process.id +
                                       "' assigns every output, so it is not a latch");
            }
            if (!process.clock_id.empty()) {
                return Fail(error, "latched process '" + process.id + "' names a clock");
            }
            if (process.reset_kind != ResetKind::none) {
                return Fail(error, "latched process '" + process.id + "' names a reset");
            }
            if (process.sensitivity.empty()) {
                return Fail(error, "latched process '" + process.id +
                                       "' has no sensitivity list");
            }
            break;
        case ProcessKind::clocked: {
            if (process.clock_id.empty()) {
                return Fail(error, "clocked process '" + process.id + "' names no clock");
            }
            if (process.clock_edge == EdgeKind::none) {
                return Fail(error, "clocked process '" + process.id + "' names no clock edge");
            }
            if (!HasSensitivity(process, process.clock_id, process.clock_edge)) {
                return Fail(error, "clocked process '" + process.id +
                                       "' does not list its clock in the sensitivity list");
            }
            if (process.reset_kind != ResetKind::none) {
                if (process.reset_id.empty()) {
                    return Fail(error, "process '" + process.id + "' names no reset object");
                }
                if (process.reset_edge == EdgeKind::none) {
                    return Fail(error, "process '" + process.id + "' names no reset edge");
                }
                const bool listed = HasSensitivity(process, process.reset_id, process.reset_edge);
                if (process.reset_kind == ResetKind::asynchronous && !listed) {
                    return Fail(error, "asynchronous reset of process '" + process.id +
                                           "' is missing from the sensitivity list");
                }
                if (process.reset_kind == ResetKind::synchronous && listed) {
                    return Fail(error, "synchronous reset of process '" + process.id +
                                           "' must not appear in the sensitivity list");
                }
            } else if (!process.reset_id.empty()) {
                return Fail(error, "process '" + process.id +
                                       "' names a reset object but no reset kind");
            }
            break;
        }
        case ProcessKind::initialization:
            if (!process.clock_id.empty() || process.reset_kind != ResetKind::none ||
                !process.enable_id.empty()) {
                return Fail(error, "initialization process '" + process.id +
                                       "' declares a clock, reset or enable");
            }
            break;
        case ProcessKind::unknown:
            break;
    }
    if (error) error->clear();
    return true;
}

bool ValidateStorageModel(const StorageModel& storage, std::string* error) {
    if (storage.id.empty()) return Fail(error, "storage object has no id");
    std::string type_error;
    if (!ValidateDataType(storage.type, &type_error)) {
        return Fail(error, "storage '" + storage.id + "': " + type_error);
    }
    if (storage.kind == StorageModel::Kind::memory && storage.address_object_id.empty()) {
        return Fail(error, "memory '" + storage.id + "' declares no address object");
    }
    if (storage.kind != StorageModel::Kind::memory && !storage.address_object_id.empty()) {
        return Fail(error, "scalar storage '" + storage.id + "' declares an address object");
    }
    if (storage.kind == StorageModel::Kind::parameter &&
        (storage.written_continuous || storage.written_blocking || storage.written_nonblocking)) {
        return Fail(error, "parameter '" + storage.id + "' cannot be driven");
    }
    if (storage.has_initial_value) {
        if (storage.initial_value.Width() != storage.type.TotalBitWidth()) {
            return Fail(error, "initial value of '" + storage.id +
                                   "' does not match the declared width");
        }
    }
    if (storage.kind == StorageModel::Kind::latch && storage.written_continuous) {
        return Fail(error, "latch '" + storage.id + "' cannot be driven continuously");
    }
    if (error) error->clear();
    return true;
}

const char* const* BehaviorViolationCodes(std::size_t* count) noexcept {
    static const char* const codes[] = {
        "process-invalid",
        "storage-invalid",
        "undeclared-driver",
        "no-driver",
        "multiple-clock-drivers",
        "mixed-assignment-kinds",
        "continuous-and-procedural",
        "memory-continuous-driver",
        "blocking-write-in-clocked-process",
        "clocked-process-without-binding",
    };
    if (count) *count = sizeof(codes) / sizeof(codes[0]);
    return codes;
}

bool ValidateBehavior(const std::vector<ProcessModel>& processes,
                      const std::vector<StorageModel>& storage,
                      std::vector<BehaviorViolation>* violations, std::string* error) {
    if (!violations) return Fail(error, "no violation output");
    if (error) error->clear();
    violations->clear();

    std::map<std::string, const StorageModel*> storage_by_id;
    for (const auto& item : storage) {
        std::string storage_error;
        if (!ValidateStorageModel(item, &storage_error)) {
            Add(violations, "storage-invalid", storage_error, {item.id});
            continue;
        }
        storage_by_id[item.id] = &item;
    }

    std::map<std::string, std::vector<const ProcessModel*>> writers;
    std::map<std::string, const ProcessModel*> process_by_id;
    for (const auto& process : processes) {
        std::string process_error;
        if (!ValidateProcessModel(process, &process_error)) {
            Add(violations, "process-invalid", process_error, {process.id});
            continue;
        }
        if (!process.id.empty() && process_by_id.count(process.id) != 0) {
            Add(violations, "process-invalid", "duplicate process id '" + process.id + "'",
                {process.id});
            continue;
        }
        process_by_id[process.id] = &process;
        std::set<std::string> seen;
        for (const auto& assignment : process.assignments) {
            if (seen.insert(assignment.object_id).second) {
                writers[assignment.object_id].push_back(&process);
            }
        }
    }

    for (const auto& entry : writers) {
        if (storage_by_id.find(entry.first) != storage_by_id.end()) continue;
        Add(violations, "undeclared-driver",
            "object '" + entry.first + "' is assigned but has no storage declaration",
            {entry.first});
    }

    // Every declared object is checked, not only the ones a process writes: a
    // declaration can also record a continuous driver, and that alone can
    // conflict with a procedural one.
    static const std::vector<const ProcessModel*> kNoWriters;
    for (const auto& storage_entry : storage_by_id) {
        const std::string& object_id = storage_entry.first;
        const StorageModel& declaration = *storage_entry.second;
        const auto writer_entry = writers.find(object_id);
        const std::vector<const ProcessModel*>& drivers =
            writer_entry == writers.end() ? kNoWriters : writer_entry->second;

        std::set<std::string> clocks;
        bool blocking = declaration.written_blocking;
        bool nonblocking = declaration.written_nonblocking;
        bool continuous = declaration.written_continuous;
        for (const ProcessModel* process : drivers) {
            if (!process->clock_id.empty()) clocks.insert(process->clock_id);
            for (const auto& assignment : process->assignments) {
                if (assignment.object_id != object_id) continue;
                if (assignment.kind == AssignKind::blocking) blocking = true;
                if (assignment.kind == AssignKind::nonblocking) nonblocking = true;
                if (assignment.kind == AssignKind::continuous) continuous = true;
            }
        }

        if (clocks.size() > 1) {
            std::vector<std::string> ids{object_id};
            ids.insert(ids.end(), clocks.begin(), clocks.end());
            Add(violations, "multiple-clock-drivers",
                "object '" + object_id + "' is written from more than one clock domain",
                std::move(ids));
        }
        if (blocking && nonblocking) {
            Add(violations, "mixed-assignment-kinds",
                "object '" + object_id + "' is written with blocking and non-blocking assignments",
                {object_id});
        }
        if (continuous && (blocking || nonblocking)) {
            Add(violations, "continuous-and-procedural",
                "object '" + object_id + "' is driven both continuously and procedurally",
                {object_id});
        }
        if (declaration.kind == StorageModel::Kind::memory && continuous) {
            Add(violations, "memory-continuous-driver",
                "memory '" + object_id + "' must be written procedurally", {object_id});
        }
        for (const ProcessModel* process : drivers) {
            if (process->kind != ProcessKind::clocked) continue;
            for (const auto& assignment : process->assignments) {
                if (assignment.object_id != object_id) continue;
                if (assignment.kind != AssignKind::blocking) continue;
                Add(violations, "blocking-write-in-clocked-process",
                    "clocked process '" + process->id + "' writes '" + object_id +
                        "' with a blocking assignment",
                    {object_id, process->id});
            }
        }
    }

    for (const auto& item : storage) {
        if (item.kind != StorageModel::Kind::wire && item.kind != StorageModel::Kind::reg &&
            item.kind != StorageModel::Kind::latch) {
            continue;
        }
        if (writers.count(item.id) != 0) continue;
        if (item.written_continuous || item.written_blocking || item.written_nonblocking) continue;
        if (item.has_initial_value) continue;
        Add(violations, "no-driver", "object '" + item.id + "' has no driver", {item.id});
    }

    for (const auto& process : processes) {
        if (process.kind != ProcessKind::clocked) continue;
        if (process.clock_id.empty()) continue;
        if (writers.empty() && process.assignments.empty()) {
            Add(violations, "clocked-process-without-binding",
                "clocked process '" + process.id + "' drives nothing", {process.id});
        }
    }
    return true;
}

std::vector<std::uint32_t> AssignmentOrder(const ProcessModel& process,
                                           const std::string& object_id) {
    std::vector<std::uint32_t> order;
    for (const auto& assignment : process.assignments) {
        if (assignment.object_id == object_id) order.push_back(assignment.statement_index);
    }
    return order;
}

bool AssignmentOrderPreserved(const ProcessModel& before, const ProcessModel& after,
                              std::string* error) {
    std::set<std::string> objects;
    for (const auto& assignment : before.assignments) objects.insert(assignment.object_id);
    for (const auto& assignment : after.assignments) objects.insert(assignment.object_id);
    for (const auto& object : objects) {
        const auto before_order = AssignmentOrder(before, object);
        const auto after_order = AssignmentOrder(after, object);
        if (before_order.size() != after_order.size()) {
            return Fail(error, "assignment count for '" + object + "' changed from " +
                                   std::to_string(before_order.size()) + " to " +
                                   std::to_string(after_order.size()));
        }
        for (std::size_t index = 1; index < before_order.size(); ++index) {
            if (before_order[index] <= before_order[index - 1]) {
                return Fail(error, "assignment order for '" + object +
                                       "' is not increasing in the source model");
            }
        }
        for (std::size_t index = 1; index < after_order.size(); ++index) {
            if (after_order[index] <= after_order[index - 1]) {
                return Fail(error, "assignment order for '" + object +
                                       "' is not increasing in the lowered model");
            }
        }
    }
    if (error) error->clear();
    return true;
}

bool DetectFlatteningHazard(const ProcessModel& before, const ProcessModel& after,
                            std::string* error) {
    if (before.id != after.id) {
        return Fail(error, "flattening changed the process identity from '" + before.id +
                               "' to '" + after.id + "'");
    }
    if (before.kind != after.kind) {
        return Fail(error, "flattening changed the process kind of '" + before.id + "' from '" +
                               ProcessKindName(before.kind) + "' to '" +
                               ProcessKindName(after.kind) + "'");
    }
    if (before.clock_id != after.clock_id) {
        return Fail(error, "flattening changed the clock of process '" + before.id + "'");
    }
    if (before.reset_kind != after.reset_kind) {
        return Fail(error, "flattening changed the reset kind of process '" + before.id + "'");
    }
    if (before.reset_id != after.reset_id) {
        return Fail(error, "flattening changed the reset object of process '" + before.id + "'");
    }
    if (before.enable_id != after.enable_id) {
        return Fail(error, "flattening changed the enable of process '" + before.id + "'");
    }
    if (before.incomplete_assignment != after.incomplete_assignment) {
        return Fail(error, "flattening changed whether process '" + before.id +
                               "' infers a latch");
    }
    if (before.assignments.size() != after.assignments.size()) {
        return Fail(error, "flattening changed the assignment count of process '" + before.id +
                               "' from " + std::to_string(before.assignments.size()) + " to " +
                               std::to_string(after.assignments.size()));
    }
    for (std::size_t index = 0; index < before.assignments.size(); ++index) {
        const AssignmentRecord& source = before.assignments[index];
        const AssignmentRecord& target = after.assignments[index];
        if (source.object_id != target.object_id) {
            return Fail(error, "flattening reordered the assignments of process '" + before.id +
                                   "' at position " + std::to_string(index));
        }
        if (source.kind != target.kind) {
            return Fail(error, "flattening changed the assignment kind of '" + source.object_id +
                                   "' from '" + AssignKindName(source.kind) + "' to '" +
                                   AssignKindName(target.kind) + "'");
        }
        if (!source.condition_id.empty() && target.condition_id.empty()) {
            return Fail(error, "flattening dropped the branch guard on '" + source.object_id +
                                   "' in process '" + before.id + "'");
        }
        if (source.priority > 0 && target.priority == 0) {
            return Fail(error, "flattening dropped the branch priority of '" + source.object_id +
                                   "' in process '" + before.id + "'");
        }
        if (source.address_id != target.address_id) {
            return Fail(error, "flattening changed the memory address of '" + source.object_id +
                                   "' in process '" + before.id + "'");
        }
    }
    if (error) error->clear();
    return true;
}

BehaviorImportCapability DescribeBehaviorImport() {
    BehaviorImportCapability capability;
    capability.imports_from_ast = true;
    capability.imports_from_semantic_ir = false;
    capability.available_facts = {
        "always sensitivity, clock and edge from AST_ALWAYS and its edge children",
        "blocking versus non-blocking from AST_ASSIGN_EQ versus AST_ASSIGN_LE",
        "statement order, branch guard and nesting priority from the AST parent chain",
        "latch detection from assignments that are only ever conditional",
        "asynchronous reset and enable from the enclosing AST_CASE conditions",
        "AST_INITIAL as an initialization process",
        "AST_MEMORY declarations and AST_RANGE index children as the memory address",
    };
    capability.blocking_gaps = {
        "no real/time semantics",
        "no multi-cycle or cross-process equivalence proof",
        "no SystemVerilog assertion or coverage modelling",
        "multi-driven resolution beyond the reported conflict codes is not modelled",
    };
    return capability;
}

namespace {

// Minimal index over the frozen AST projection.
struct AstIndex {
    std::map<int, const nlohmann::json*> by_id;
    std::map<int, std::vector<int>> children;

    const nlohmann::json* Node(int id) const {
        const auto found = by_id.find(id);
        return found == by_id.end() ? nullptr : found->second;
    }
    std::vector<int> Ancestors(int id) const {
        std::vector<int> chain;
        const nlohmann::json* node = Node(id);
        int guard = 0;
        while (node != nullptr && guard++ < 4096) {
            const int parent = node->value("parent", -1);
            if (parent < 0) break;
            chain.push_back(parent);
            node = Node(parent);
        }
        return chain;
    }
};

std::string AstKind(const nlohmann::json& node) {
    return node.value("kind", std::string{});
}

// Collects the identifiers a condition expression mentions, left to right.
void CollectIdentifiers(const AstIndex& index, int id, std::vector<std::string>* names,
                        int depth = 0) {
    if (depth > 64) return;
    const nlohmann::json* node = index.Node(id);
    if (node == nullptr) return;
    if (AstKind(*node) == "AST_IDENTIFIER") {
        const std::string name = node->value("name", std::string{});
        if (!name.empty()) names->push_back(name);
        return;
    }
    const auto found = index.children.find(id);
    if (found == index.children.end()) return;
    for (const int child : found->second) CollectIdentifiers(index, child, names, depth + 1);
}

// Names mentioned by the guard of one `if`/`case`, i.e. the members that precede
// the first AST_COND branch.
std::vector<std::string> CaseGuardNames(const AstIndex& index, int case_id) {
    std::vector<std::string> names;
    const auto members = index.children.find(case_id);
    if (members == index.children.end()) return names;
    for (const int child : members->second) {
        const nlohmann::json* member = index.Node(child);
        if (member != nullptr && AstKind(*member) == "AST_COND") break;
        CollectIdentifiers(index, child, &names);
    }
    return names;
}

}  // namespace

BehaviorImportResult ImportBehaviorFromAst(const nlohmann::json& source_ir,
                                           const nlohmann::json&) {
    BehaviorImportResult result;
    const auto nodes = source_ir.find("syntax_nodes");
    if (nodes == source_ir.end() || !nodes->is_array()) {
        result.error = "the source IR has no syntax_nodes array";
        return result;
    }

    AstIndex index;
    for (const auto& node : *nodes) {
        if (!node.is_object()) continue;
        const int id = node.value("id", -1);
        if (id < 0) continue;
        index.by_id[id] = &node;
        const int parent = node.value("parent", -1);
        if (parent >= 0) index.children[parent].push_back(id);
    }
    if (index.by_id.empty()) {
        result.error = "the source IR published no AST nodes";
        return result;
    }

    // StorageModel currently uses unqualified names. Until identifiers and
    // expression references carry definition/specialization identities, two
    // modules declaring the same spelling cannot be safely merged.
    std::map<std::string, std::string> declaration_modules;
    for (const auto& [id, ptr] : index.by_id) {
        (void)id;
        const auto kind = AstKind(*ptr);
        if (kind != "AST_WIRE" && kind != "AST_MEMORY") continue;
        const auto name = ptr->value("name", std::string{});
        const auto module = ptr->value("module", std::string{});
        if (name.empty()) continue;
        const auto [prior, inserted] = declaration_modules.emplace(name, module);
        if (!inserted && prior->second != module) {
            result.error = "behavior import cannot disambiguate declaration '" + name +
                           "' across modules; scoped identities are required";
            return result;
        }
        if (ptr->value("range_status", std::string{}) == "parameterized_unresolved") {
            result.error = "behavior import cannot resolve the parameterized width of '" + name + "'";
            return result;
        }
    }

    // ---- storage ---------------------------------------------------------
    std::map<std::string, StorageModel> storage_by_name;
    for (const auto& entry : index.by_id) {
        const nlohmann::json& node = *entry.second;
        const std::string kind = AstKind(node);
        if (kind != "AST_WIRE" && kind != "AST_MEMORY") continue;
        const std::string name = node.value("name", std::string{});
        if (name.empty()) continue;
        StorageModel storage;
        storage.id = name;
        storage.kind = kind == "AST_MEMORY" ? StorageModel::Kind::memory
                                            : StorageModel::Kind::reg;
        storage.type.klass = kind == "AST_MEMORY" ? TypeClass::memory : TypeClass::bit_vector;
        const std::size_t width = node.value("width", std::size_t{1});
        storage.type.width = width == 0 ? 1 : static_cast<std::uint32_t>(width);
        storage.type.is_signed = node.value("signed", false);
        storage.type.is_four_state = true;
        if (kind == "AST_MEMORY") storage.type.unpacked_dims = {LogicRange{0, 0}};
        storage_by_name[name] = std::move(storage);
    }

    // ---- processes -------------------------------------------------------
    std::map<std::string, ProcessModel> processes;
    const auto build_process = [&](int always_id) {
        const nlohmann::json* always = index.Node(always_id);
        if (always == nullptr) return;
        ProcessModel process;
        const std::string module = always->value("module", std::string{});
        process.id = (module.empty() ? std::string("module") : module) + "/always-" +
                     std::to_string(always_id);

        bool initialization = AstKind(*always) == "AST_INITIAL";
        for (const int ancestor : index.Ancestors(always_id)) {
            const nlohmann::json* node = index.Node(ancestor);
            if (node != nullptr && AstKind(*node) == "AST_INITIAL") initialization = true;
        }

        const auto children = index.children.find(always_id);
        if (children != index.children.end()) {
            for (const int child : children->second) {
                const nlohmann::json* node = index.Node(child);
                if (node == nullptr) continue;
                const std::string kind = AstKind(*node);
                EdgeKind edge = EdgeKind::none;
                if (kind == "AST_POSEDGE") edge = EdgeKind::posedge;
                else if (kind == "AST_NEGEDGE") edge = EdgeKind::negedge;
                else if (kind == "AST_EDGE") edge = EdgeKind::both;
                else continue;
                SensitivityItem item;
                item.edge = edge;
                const auto targets = index.children.find(child);
                if (targets != index.children.end() && !targets->second.empty()) {
                    const nlohmann::json* target = index.Node(targets->second.front());
                    if (target != nullptr) item.object_id = target->value("name", std::string{});
                }
                if (!item.object_id.empty()) process.sensitivity.push_back(std::move(item));
            }
        }

        std::uint32_t statement_index = 0;
        std::vector<int> case_stack;
        const std::function<void(int)> visit = [&](int node_id) {
            const nlohmann::json* node = index.Node(node_id);
            if (node == nullptr) return;
            const std::string kind = AstKind(*node);
            const bool is_case = kind == "AST_CASE";
            if (is_case) case_stack.push_back(node_id);
            if (kind == "AST_ASSIGN_EQ" || kind == "AST_ASSIGN" || kind == "AST_ASSIGN_LE") {
                const auto members = index.children.find(node_id);
                if (members != index.children.end() && !members->second.empty()) {
                    const int target_id = members->second.front();
                    const nlohmann::json* target = index.Node(target_id);
                    if (target != nullptr) {
                        AssignmentRecord record;
                        record.object_id = target->value("name", std::string{});
                        const bool nonblocking = kind == "AST_ASSIGN_LE";
                        record.kind = initialization
                                          ? AssignKind::initialization
                                          : (nonblocking ? AssignKind::nonblocking
                                                         : AssignKind::blocking);
                        record.statement_index = statement_index++;
                        if (!case_stack.empty()) {
                            // AST_CASE identifies a selector, not a branch. Its
                            // AST_COND children distinguish then/else or case
                            // items; use that identity so opposite arms cannot
                            // silently become the same guard.
                            int branch_id = -1;
                            for (const int ancestor : index.Ancestors(node_id)) {
                                const auto* candidate = index.Node(ancestor);
                                if (candidate && AstKind(*candidate) == "AST_COND") {
                                    branch_id = ancestor;
                                    break;
                                }
                            }
                            record.condition_id = branch_id < 0
                                ? "case-" + std::to_string(case_stack.back()) + "/unknown-arm"
                                : "case-" + std::to_string(case_stack.back()) + "/arm-" +
                                      std::to_string(branch_id);
                            record.priority = static_cast<int>(case_stack.size());
                        }
                        const auto target_children = index.children.find(target_id);
                        if (target_children != index.children.end()) {
                            for (const int child : target_children->second) {
                                const nlohmann::json* range = index.Node(child);
                                if (range == nullptr || AstKind(*range) != "AST_RANGE") continue;
                                std::vector<std::string> names;
                                CollectIdentifiers(index, child, &names);
                                if (!names.empty()) record.address_id = names.front();
                                break;
                            }
                        }
                        if (!record.object_id.empty()) process.assignments.push_back(record);
                    }
                }
            }
            const auto nested = index.children.find(node_id);
            if (nested != index.children.end()) {
                for (const int child : nested->second) visit(child);
            }
            if (is_case) case_stack.pop_back();
        };
        visit(always_id);

        if (process.assignments.empty()) return;
        process.kind = initialization
                           ? ProcessKind::initialization
                           : (process.sensitivity.empty() ? ProcessKind::combinational
                                                          : ProcessKind::clocked);
        if (process.kind == ProcessKind::clocked) {
            for (const auto& item : process.sensitivity) {
                if (item.edge == EdgeKind::none) continue;
                process.clock_id = item.object_id;
                process.clock_edge = item.edge;
                break;
            }
        } else if (!initialization && process.sensitivity.empty()) {
            // `@*` publishes no explicit list: its sensitivity is every signal the
            // body reads. That is derived here from the AST identifiers, never
            // invented, and it is what makes a latch or a combinational process
            // comparable with a named sensitivity list.
            std::set<std::string> written;
            for (const auto& assignment : process.assignments) written.insert(assignment.object_id);
            std::set<std::string> reads;
            const std::function<void(int)> collect_reads = [&](int node_id) {
                const nlohmann::json* node = index.Node(node_id);
                if (node == nullptr) return;
                const std::string kind = AstKind(*node);
                const bool is_assignment = kind == "AST_ASSIGN_EQ" || kind == "AST_ASSIGN" ||
                                           kind == "AST_ASSIGN_LE";
                const auto nested = index.children.find(node_id);
                if (nested == index.children.end()) return;
                bool first = true;
                for (const int child : nested->second) {
                    const bool target_slot = is_assignment && first;
                    const nlohmann::json* child_node = index.Node(child);
                    if (!target_slot && child_node != nullptr &&
                        AstKind(*child_node) == "AST_IDENTIFIER") {
                        const std::string name = child_node->value("name", std::string{});
                        if (!name.empty() && written.count(name) == 0) reads.insert(name);
                    }
                    collect_reads(child);
                    first = false;
                }
            };
            collect_reads(always_id);
            for (const auto& name : reads) {
                SensitivityItem item;
                item.object_id = name;
                process.sensitivity.push_back(std::move(item));
            }
        }

        if (process.kind == ProcessKind::clocked) {
            // An edge-triggered object that also appears as a case guard is the
            // asynchronous reset of this process.
            for (const auto& item : process.sensitivity) {
                if (item.object_id == process.clock_id) continue;
                bool mentions = false;
                for (const auto& [id, node] : index.by_id) {
                    if (AstKind(*node) != "AST_CASE") continue;
                    const auto ancestors = index.Ancestors(id);
                    if (std::find(ancestors.begin(), ancestors.end(), always_id) == ancestors.end())
                        continue;
                    const auto names = CaseGuardNames(index, id);
                    if (std::find(names.begin(), names.end(), item.object_id) != names.end()) {
                        mentions = true;
                        break;
                    }
                }
                if (!mentions) continue;
                process.reset_id = item.object_id;
                process.reset_edge = item.edge;
                process.reset_kind = ResetKind::asynchronous;
                break;
            }
            if (process.reset_id.empty()) {
                // Otherwise the guard of the outermost conditional is the enable.
                int outermost_case = -1;
                for (const auto& [id, node] : index.by_id) {
                    if (AstKind(*node) != "AST_CASE") continue;
                    const auto ancestors = index.Ancestors(id);
                    if (std::find(ancestors.begin(), ancestors.end(), always_id) ==
                        ancestors.end()) {
                        continue;
                    }
                    int case_depth = 0;
                    for (const int ancestor : ancestors) {
                        const nlohmann::json* parent = index.Node(ancestor);
                        if (parent != nullptr && AstKind(*parent) == "AST_CASE") ++case_depth;
                    }
                    if (outermost_case < 0 || case_depth < outermost_case) {
                        outermost_case = case_depth;
                        const auto names = CaseGuardNames(index, id);
                        for (const auto& name : names) {
                            if (name == process.clock_id) continue;
                            process.enable_id = name;
                            break;
                        }
                    }
                }
            }
        }

        if (process.kind == ProcessKind::combinational) {
            // A complete if/else or case/default can assign on every path even
            // when no individual assignment is unconditional. Recursively
            // prove coverage; absence of a default remains incomplete.
            std::function<bool(int, const std::string&)> definitely_writes;
            definitely_writes = [&](int id, const std::string& target) {
                const auto* node = index.Node(id);
                if (!node) return false;
                const auto kind = AstKind(*node);
                const auto it = index.children.find(id);
                if (it == index.children.end()) return false;
                if (kind == "AST_ASSIGN_EQ" || kind == "AST_ASSIGN_LE" || kind == "AST_ASSIGN") {
                    const auto* lhs = index.Node(it->second.front());
                    return lhs && lhs->value("name", std::string{}) == target;
                }
                if (kind == "AST_CASE") {
                    bool has_default = false;
                    bool has_branch = false;
                    for (const int child : it->second) {
                        const auto* arm = index.Node(child);
                        if (!arm || AstKind(*arm) != "AST_COND") continue;
                        has_branch = true;
                        const auto branch = index.children.find(child);
                        if (branch == index.children.end()) return false;
                        for (const int member : branch->second) {
                            const auto* value = index.Node(member);
                            if (value && AstKind(*value) == "AST_DEFAULT") has_default = true;
                        }
                        if (!definitely_writes(child, target)) return false;
                    }
                    return has_branch && has_default;
                }
                for (const int child : it->second)
                    if (definitely_writes(child, target)) return true;
                return false;
            };
            for (const auto& assignment : process.assignments) {
                if (definitely_writes(always_id, assignment.object_id)) continue;
                process.incomplete_assignment = true;
                break;
            }
            if (process.incomplete_assignment) process.kind = ProcessKind::latched;
        }

        processes[process.id] = std::move(process);
    };

    for (const auto& entry : index.by_id) {
        const std::string kind = AstKind(*entry.second);
        if (kind != "AST_ALWAYS" && kind != "AST_INITIAL") continue;
        build_process(entry.first);
    }

    for (auto& entry : processes) {
        std::string process_error;
        if (!ValidateProcessModel(entry.second, &process_error)) {
            result.error = "imported process '" + entry.first + "' is invalid: " + process_error;
            return result;
        }
        result.processes.push_back(entry.second);
    }

    for (const auto& process : result.processes) {
        for (const auto& assignment : process.assignments) {
            if (assignment.address_id.empty()) continue;
            const auto storage = storage_by_name.find(assignment.object_id);
            if (storage == storage_by_name.end()) continue;
            if (storage->second.address_object_id.empty()) {
                storage->second.address_object_id = assignment.address_id;
            }
        }
    }
    for (auto& entry : storage_by_name) {
        StorageModel& storage = entry.second;
        if (storage.kind == StorageModel::Kind::memory && storage.address_object_id.empty()) {
            result.diagnostics.push_back(
                {"memory-without-write", "memory '" + entry.first + "' has no modelled write",
                 entry.first});
        }
        std::string storage_error;
        if (!ValidateStorageModel(storage, &storage_error)) {
            result.diagnostics.push_back({"storage-invalid", storage_error, entry.first});
            continue;
        }
        result.storage.push_back(std::move(storage));
    }
    for (const auto& process : result.processes) {
        for (const auto& assignment : process.assignments) {
            if (storage_by_name.count(assignment.object_id) != 0) continue;
            result.diagnostics.push_back(
                {"undeclared-target",
                 "assignment target '" + assignment.object_id +
                     "' has no declaration in the AST",
                 assignment.object_id});
        }
    }

    result.ok = true;
    return result;
}

nlohmann::json BehaviorToJson(const std::vector<ProcessModel>& processes,
                              const std::vector<StorageModel>& storage) {
    nlohmann::json process_array = nlohmann::json::array();
    for (const auto& process : processes) process_array.push_back(ProcessToJson(process));
    nlohmann::json storage_array = nlohmann::json::array();
    for (const auto& item : storage) storage_array.push_back(StorageToJson(item));
    nlohmann::json document = nlohmann::json::object();
    document["schema"] = "sigflow.behavior/1";
    document["processes"] = std::move(process_array);
    document["storage"] = std::move(storage_array);
    return document;
}

bool BehaviorFromJson(const nlohmann::json& json, std::vector<ProcessModel>* processes,
                      std::vector<StorageModel>* storage, std::string* error) {
    if (!processes || !storage) return Fail(error, "no behavior output");
    if (!json.is_object()) return Fail(error, "behavior document must be a JSON object");
    if (json.value("schema", std::string{}) != "sigflow.behavior/1") {
        return Fail(error, "unsupported behavior schema");
    }
    std::vector<ProcessModel> parsed_processes;
    std::vector<StorageModel> parsed_storage;
    const auto process_array = json.find("processes");
    if (process_array != json.end()) {
        if (!process_array->is_array()) return Fail(error, "processes must be an array");
        for (const auto& entry : *process_array) {
            ProcessModel process;
            if (!ProcessFromJson(entry, &process, error)) return false;
            parsed_processes.push_back(std::move(process));
        }
    }
    const auto storage_array = json.find("storage");
    if (storage_array != json.end()) {
        if (!storage_array->is_array()) return Fail(error, "storage must be an array");
        for (const auto& entry : *storage_array) {
            StorageModel item;
            if (!StorageFromJson(entry, &item, error)) return false;
            parsed_storage.push_back(std::move(item));
        }
    }
    *processes = std::move(parsed_processes);
    *storage = std::move(parsed_storage);
    return true;
}

}  // namespace sigflow::graph_edit::u2
