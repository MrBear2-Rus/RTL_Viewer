// U2.3 acceptance on real RTL: the frozen frontend parses the fixture, the AST
// importer derives the process/storage model, and the model is checked by the
// U2.3 rules. Nothing in this test is hand-written model data.
//
// Run: graph-edit-u2_behavior_ast_test   (exit code 0 == all checks pass)

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "graph_edit/frontend.h"
#include "graph_edit/project.h"
#include "graph_edit/u2_behavior.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::BuildFrontendArtifacts;
using sigflow::graph_edit::FreezeProject;
using sigflow::graph_edit::ProjectSnapshot;
using namespace sigflow::graph_edit::u2;
using u2_test::Check;

namespace {

bool Write(const fs::path& path, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(file);
}

const char* kRtl =
    "module dut (\n"
    "  input clk, input clk2, input rst_n, input en, input en2, input g,\n"
    "  input [7:0] d, input [3:0] addr, input we,\n"
    "  output reg [7:0] q, output reg [7:0] r, output reg [7:0] comb, output reg [7:0] both,\n"
    "  output reg [3:0] lq, output reg [3:0] x, output reg [3:0] y,\n"
    "  output reg [3:0] init_reg\n"
    ");\n"
    "  reg [7:0] mem [0:15];\n"
    "  always @(posedge clk or negedge rst_n)\n"
    "    if (!rst_n) q <= 8'h00;\n"
    "    else if (en) q <= d;\n"
    "  always @(posedge clk2)\n"
    "    if (en2) r <= d;\n"
    "  always @* begin comb = d + 8'h01; end\n"
    "  always @* begin if (g) both = d; else both = 8'h00; end\n"
    "  always @* begin if (g) lq = d[3:0]; end\n"
    "  always @(posedge clk) begin x = d[3:0]; y = x; end\n"
    "  always @(posedge clk) if (we) mem[addr] <= d;\n"
    "  initial begin init_reg = 4'd3; end\n"
    "endmodule\n";

const ProcessModel* FindProcess(const std::vector<ProcessModel>& processes,
                                const std::string& object) {
    for (const auto& process : processes) {
        for (const auto& assignment : process.assignments) {
            if (assignment.object_id == object) return &process;
        }
    }
    return nullptr;
}

const AssignmentRecord* FindAssignment(const ProcessModel& process, const std::string& object,
                                       std::size_t ordinal) {
    std::size_t seen = 0;
    for (const auto& assignment : process.assignments) {
        if (assignment.object_id != object) continue;
        if (seen++ == ordinal) return &assignment;
    }
    return nullptr;
}

const StorageModel* FindStorage(const std::vector<StorageModel>& storage,
                                const std::string& id) {
    for (const auto& item : storage) {
        if (item.id == id) return &item;
    }
    return nullptr;
}

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    const fs::path root = fs::temp_directory_path() / "sigflow-u2-behavior-ast";
    std::error_code ec;
    fs::remove_all(root, ec);
    Check(Write(root / "rtl/dut.v", kRtl), "u2.3/ast: the RTL fixture is written");
    Check(Write(root / "project.json",
                "{\n"
                "  \"schema\": \"sigflow.sgraph-project/1\",\n"
                "  \"files\": [\"rtl/dut.v\"],\n"
                "  \"top\": \"dut\",\n"
                "  \"language\": \"verilog-2005\",\n"
                "  \"device\": \"generic\",\n"
                "  \"libraries\": [\"builtin:yosys\"],\n"
                "  \"primitives\": [\"builtin:generic\"],\n"
                "  \"includes\": [],\n"
                "  \"defines\": [],\n"
                "  \"params\": {},\n"
                "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
                "}\n"),
          "u2.3/ast: the project fixture is written");

    ProjectSnapshot snapshot;
    std::string error;
    Check(FreezeProject((root / "project.json").string(), &snapshot, &error),
          "u2.3/ast: the project freezes, " + error);
    if (snapshot.id.empty()) return u2_test::Summary("u2_behavior_ast_test");

    const auto frontend = BuildFrontendArtifacts(snapshot);
    Check(frontend.ok, "u2.3/ast: the frontend parses the fixture, " + frontend.error);
    if (!frontend.ok) return u2_test::Summary("u2_behavior_ast_test");

    auto ambiguous_ir = frontend.source_ir;
    for (const auto& node : frontend.source_ir.at("syntax_nodes")) {
        if (node.value("kind", std::string{}) != "AST_WIRE" ||
            node.value("name", std::string{}) != "q") continue;
        auto duplicate = node;
        duplicate["id"] = 9000000;
        duplicate["module"] = "other_module";
        ambiguous_ir["syntax_nodes"].push_back(duplicate);
        break;
    }
    const auto ambiguous = ImportBehaviorFromAst(ambiguous_ir, frontend.semantic_ir);
    Check(!ambiguous.ok && ambiguous.error.find("across modules") != std::string::npos,
          "u2.3/ast: same signal name in different definitions is not silently merged");
    auto parameterized_ir = frontend.source_ir;
    for (auto& node : parameterized_ir["syntax_nodes"]) {
        if (node.value("kind", std::string{}) != "AST_WIRE" ||
            node.value("name", std::string{}) != "q") continue;
        node["range_status"] = "parameterized_unresolved";
        node.erase("width");
        break;
    }
    const auto parameterized = ImportBehaviorFromAst(parameterized_ir, frontend.semantic_ir);
    Check(!parameterized.ok && parameterized.error.find("parameterized width") != std::string::npos,
          "u2.3/ast: unresolved parameter width is not guessed as one bit");

    const BehaviorImportResult imported =
        ImportBehaviorFromAst(frontend.source_ir, frontend.semantic_ir);
    Check(imported.ok, "u2.3/ast: the AST import succeeds, " + imported.error);
    if (!imported.ok) return u2_test::Summary("u2_behavior_ast_test");
    std::cout << "  processes=" << imported.processes.size()
              << " storage=" << imported.storage.size()
              << " diagnostics=" << imported.diagnostics.size() << "\n";
    Check(imported.processes.size() >= 5, "u2.3/ast: every always block becomes a process");
    const ProcessModel* both_process = FindProcess(imported.processes, "both");
    if (both_process) {
        const auto* then_arm = FindAssignment(*both_process, "both", 0);
        const auto* else_arm = FindAssignment(*both_process, "both", 1);
        Check(then_arm && else_arm && !then_arm->condition_id.empty() &&
              then_arm->condition_id != else_arm->condition_id,
              "u2.3/ast: then and else retain distinct branch identities");
        Check(both_process->kind == ProcessKind::combinational &&
              !both_process->incomplete_assignment,
              "u2.3/ast: complete if-else does not infer a latch");
    } else Check(false, "u2.3/ast: then and else retain distinct branch identities");

    // ---- clocked process with asynchronous reset and a nested enable ------
    const ProcessModel* clocked = FindProcess(imported.processes, "q");
    Check(clocked != nullptr, "u2.3/ast: the reset process drives q");
    if (clocked) {
        Check(clocked->kind == ProcessKind::clocked, "u2.3/ast: the q process is clocked");
        Check(clocked->clock_id == "clk" && clocked->clock_edge == EdgeKind::posedge,
              "u2.3/ast: the clock and its edge come from the sensitivity list");
        Check(clocked->reset_id == "rst_n" && clocked->reset_edge == EdgeKind::negedge &&
                  clocked->reset_kind == ResetKind::asynchronous,
              "u2.3/ast: the asynchronous reset is recognised");
        const AssignmentRecord* reset_assignment = FindAssignment(*clocked, "q", 0);
        const AssignmentRecord* data_assignment = FindAssignment(*clocked, "q", 1);
        Check(reset_assignment != nullptr && reset_assignment->kind == AssignKind::nonblocking,
              "u2.3/ast: the reset branch uses a non-blocking assignment");
        Check(reset_assignment != nullptr && !reset_assignment->condition_id.empty() &&
                  reset_assignment->priority == 1,
              "u2.3/ast: the reset assignment carries its branch guard and priority");
        Check(data_assignment != nullptr && data_assignment->priority == 2,
              "u2.3/ast: the nested enable raises the priority");
        Check(reset_assignment != nullptr && data_assignment != nullptr &&
                  reset_assignment->statement_index < data_assignment->statement_index,
              "u2.3/ast: assignment order follows the statement order");
    }

    // ---- clocked process whose only guard is an enable --------------------
    const ProcessModel* enabled = FindProcess(imported.processes, "r");
    Check(enabled != nullptr, "u2.3/ast: the enable process drives r");
    if (enabled) {
        Check(enabled->kind == ProcessKind::clocked && enabled->clock_id == "clk2",
              "u2.3/ast: the second clocked process keeps its own clock");
        Check(enabled->reset_kind == ResetKind::none,
              "u2.3/ast: a process without a reset edge reports no reset");
        Check(enabled->enable_id == "en2", "u2.3/ast: the guard is recognised as the enable");
    }

    // ---- combinational and latch -----------------------------------------
    const ProcessModel* combinational = FindProcess(imported.processes, "comb");
    Check(combinational != nullptr &&
              combinational->kind == ProcessKind::combinational &&
              !combinational->incomplete_assignment,
          "u2.3/ast: an unconditional always @* is combinational");
    if (combinational) {
        const AssignmentRecord* record = FindAssignment(*combinational, "comb", 0);
        Check(record != nullptr && record->kind == AssignKind::blocking,
              "u2.3/ast: the combinational assignment is blocking");
        Check(record != nullptr && record->condition_id.empty(),
              "u2.3/ast: an unconditional assignment carries no guard");
    }

    const ProcessModel* latched = FindProcess(imported.processes, "lq");
    Check(latched != nullptr && latched->kind == ProcessKind::latched,
          "u2.3/ast: a conditionally assigned output infers a latch");
    Check(latched != nullptr && latched->incomplete_assignment,
          "u2.3/ast: the inferred latch is marked as an incomplete assignment");

    // ---- blocking writes inside a clocked process ------------------------
    const ProcessModel* blocking = FindProcess(imported.processes, "x");
    Check(blocking != nullptr && blocking->kind == ProcessKind::clocked,
          "u2.3/ast: the blocking chain lives in a clocked process");
    if (blocking) {
        const AssignmentRecord* first = FindAssignment(*blocking, "x", 0);
        const AssignmentRecord* second = FindAssignment(*blocking, "y", 0);
        Check(first != nullptr && first->kind == AssignKind::blocking &&
                  second != nullptr && second->kind == AssignKind::blocking,
              "u2.3/ast: AST_ASSIGN_EQ imports as blocking");
        Check(first != nullptr && second != nullptr &&
                  first->statement_index < second->statement_index,
              "u2.3/ast: the blocking chain keeps its order");
    }

    // ---- memory write address --------------------------------------------
    const ProcessModel* memory_writer = FindProcess(imported.processes, "mem");
    Check(memory_writer != nullptr && memory_writer->kind == ProcessKind::clocked,
          "u2.3/ast: the memory writer is clocked");
    if (memory_writer) {
        const AssignmentRecord* record = FindAssignment(*memory_writer, "mem", 0);
        Check(record != nullptr && record->kind == AssignKind::nonblocking,
              "u2.3/ast: the memory write is non-blocking");
        Check(record != nullptr && record->address_id == "addr",
              "u2.3/ast: the memory address expression is imported");
        Check(record != nullptr && !record->condition_id.empty(),
              "u2.3/ast: the write enable is kept as the branch guard");
    }

    // ---- initialization ---------------------------------------------------
    bool found_initialization = false;
    for (const auto& process : imported.processes) {
        if (process.kind != ProcessKind::initialization) continue;
        found_initialization = true;
        bool has_initializer = false;
        for (const auto& assignment : process.assignments) {
            if (assignment.kind == AssignKind::initialization) has_initializer = true;
        }
        Check(has_initializer, "u2.3/ast: the initial block imports an initialization assignment");
    }
    Check(found_initialization, "u2.3/ast: the initial block becomes an initialization process");

    // ---- storage ----------------------------------------------------------
    const StorageModel* memory = FindStorage(imported.storage, "mem");
    Check(memory != nullptr && memory->kind == StorageModel::Kind::memory,
          "u2.3/ast: the memory declaration imports as storage");
    Check(memory != nullptr && memory->address_object_id == "addr",
          "u2.3/ast: the memory storage records its address object");
    const StorageModel* q_storage = FindStorage(imported.storage, "q");
    Check(q_storage != nullptr && q_storage->type.width == 8,
          "u2.3/ast: the register width comes from the declaration");

    // ---- the model feeds the U2.3 rules ----------------------------------
    std::vector<BehaviorViolation> violations;
    Check(ValidateBehavior(imported.processes, imported.storage, &violations, &error),
          "u2.3/ast: the imported model can be validated, " + error);
    bool reported_blocking = false;
    for (const auto& violation : violations) {
        if (violation.code == "blocking-write-in-clocked-process") reported_blocking = true;
    }
    Check(reported_blocking,
          "u2.3/ast: the imported blocking chain is reported by the U2.3 rule");
    bool reported_multi_driver = false;
    for (const auto& violation : violations) {
        if (violation.code == "mixed-assignment-kinds") reported_multi_driver = true;
    }
    Check(!reported_multi_driver,
          "u2.3/ast: distinct objects do not trigger a spurious mixed-kind conflict");

    // ---- the imported model round trips as behaviour JSON ----------------
    std::vector<ProcessModel> decoded_processes;
    std::vector<StorageModel> decoded_storage;
    const nlohmann::json document = BehaviorToJson(imported.processes, imported.storage);
    Check(BehaviorFromJson(document, &decoded_processes, &decoded_storage, &error),
          "u2.3/ast: the imported model round trips, " + error);
    Check(decoded_processes.size() == imported.processes.size(),
          "u2.3/ast: the round trip keeps every process");

    fs::remove_all(root, ec);
    return u2_test::Summary("u2_behavior_ast_test");
}
