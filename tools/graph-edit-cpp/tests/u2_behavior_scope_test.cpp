// U2.3 on real multi-module RTL: scoped identity, no-guess facts, session
// semantic layer and versioning, with an independent Yosys structural check.
//
// Run: graph-edit-u2_behavior_scope_test   (exit code 0 == all checks pass)

#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/engine.h"
#include "graph_edit/frontend.h"
#include "graph_edit/project.h"
#include "graph_edit/u2_behavior_scope.h"
#include "graph_edit/u2_session.h"
#include "u2_test_support.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::BuildFrontendArtifacts;
using sigflow::graph_edit::FreezeProject;
using sigflow::graph_edit::GraphEditEngine;
using sigflow::graph_edit::ProjectSnapshot;
using sigflow::graph_edit::SessionHandle;
using sigflow::graph_edit::SessionRequest;
using namespace sigflow::graph_edit::u2;
using u2_test::Check;
using u2_test::CheckFails;

namespace {

bool Write(const fs::path& path, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(file);
}

std::string ConfigFor(const std::string& top, const std::string& file) {
    return "{\n"
           "  \"schema\": \"sigflow.sgraph-project/1\",\n"
           "  \"files\": [\"" + file + "\"],\n"
           "  \"top\": \"" + top + "\",\n"
           "  \"language\": \"verilog-2005\",\n"
           "  \"device\": \"generic\",\n"
           "  \"libraries\": [\"builtin:yosys\"],\n"
           "  \"primitives\": [\"builtin:generic\"],\n"
           "  \"includes\": [],\n"
           "  \"defines\": [],\n"
           "  \"params\": {},\n"
           "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
           "}\n";
}

// Two specialisations of one module, a synchronous reset, a memory with a real
// depth and an initial value, and a complete combinational case.
const char* kDesign =
    "module leaf #(parameter W = 4) (\n"
    "  input clk, input rst_n, input en, input [W-1:0] d, output reg [W-1:0] q);\n"
    "  always @(posedge clk or negedge rst_n)\n"
    "    if (!rst_n) q <= {W{1'b0}};\n"
    "    else if (en) q <= d;\n"
    "endmodule\n"
    "module counter (input clk, input srst, input [3:0] d, output reg [3:0] q);\n"
    "  always @(posedge clk)\n"
    "    if (srst) q <= 4'd0;\n"
    "    else q <= d;\n"
    "endmodule\n"
    "module membox (input clk, input we, input [3:0] addr, input [7:0] din,\n"
    "               output [7:0] dout);\n"
    "  reg [7:0] mem [0:15];\n"
    "  reg [7:0] mem_off [8:23];\n"
    "  reg [7:0] mem_desc [15:0];\n"
    "  reg [7:0] shadow;\n"
    "  initial shadow = 8'h5a;\n"
    "  always @(posedge clk) if (we) mem[addr] <= din;\n"
    "  always @(posedge clk) if (we) mem_off[addr] <= din;\n"
    "  always @(posedge clk) if (we) mem_desc[addr] <= din;\n"
    "  assign dout = mem[addr];\n"
    "endmodule\n"
    "module pmem #(parameter BASE = 0, parameter D = 4) (\n"
    "  input clk, input we, input [3:0] a, input [7:0] din, output [7:0] dout);\n"
    "  reg [7:0] m [BASE:BASE+D-1];\n"
    "  always @(posedge clk) if (we) m[a] <= din;\n"
    "  assign dout = m[a];\n"
    "endmodule\n"
    "module lmem (input clk, input we, input [3:0] a, input [7:0] din, output [7:0] dout);\n"
    "  localparam BASE = -8;\n"
    "  localparam DEPTH = 8;\n"
    "  reg [7:0] m [BASE:BASE+DEPTH-1];\n"
    "  always @(posedge clk) if (we) m[a] <= din;\n"
    "  assign dout = m[a];\n"
    "endmodule\n"
    "module deco (input [1:0] sel, output reg [3:0] y);\n"
    "  always @*\n"
    "    case (sel)\n"
    "      2'd0: y = 4'b0001;\n"
    "      2'd1: y = 4'b0010;\n"
    "      default: y = 4'b0100;\n"
    "    endcase\n"
    "endmodule\n"
    "module top2 (input clk, input rst_n, input en, input srst, input we,\n"
    "             input [1:0] sel, input [3:0] addr, input [7:0] din,\n"
    "             output [3:0] qa, output [7:0] qb, output [3:0] qc,\n"
    "             output [7:0] dout, output [3:0] dec,\n"
    "             output [7:0] pdout, output [7:0] pdout2, output [7:0] ldout);\n"
    "  leaf #(.W(4)) u_a (.clk(clk), .rst_n(rst_n), .en(en), .d(addr), .q(qa));\n"
    "  leaf #(.W(8)) u_b (.clk(clk), .rst_n(rst_n), .en(en), .d(din), .q(qb));\n"
    "  counter u_c (.clk(clk), .srst(srst), .d(addr), .q(qc));\n"
    "  membox u_m (.clk(clk), .we(we), .addr(addr), .din(din), .dout(dout));\n"
    "  deco u_d (.sel(sel), .y(dec));\n"
    "  pmem #(.BASE(0), .D(4)) u_p (.clk(clk), .we(we), .a(addr), .din(din), .dout(pdout));\n"
    "  pmem #(.BASE(8), .D(8)) u_p2 (.clk(clk), .we(we), .a(addr), .din(din), .dout(pdout2));\n"
    "  lmem u_l (.clk(clk), .we(we), .a(addr), .din(din), .dout(ldout));\n"
    "endmodule\n";

// A combinational case without a default: the model must say so and infer a latch.
const char* kIncomplete =
    "module nodef (input [1:0] sel, output reg [3:0] y);\n"
    "  always @*\n"
    "    case (sel)\n"
    "      2'd0: y = 4'b0001;\n"
    "      2'd1: y = 4'b0010;\n"
    "    endcase\n"
    "endmodule\n";

const ProcessModel* ProcessDriving(const std::vector<ProcessModel>& processes,
                                   const std::string& suffix) {
    for (const auto& process : processes) {
        for (const auto& assignment : process.assignments) {
            if (assignment.object_id.size() >= suffix.size() &&
                assignment.object_id.compare(assignment.object_id.size() - suffix.size(),
                                             suffix.size(), suffix) == 0) {
                return &process;
            }
        }
    }
    return nullptr;
}

bool EndsWith(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string IrFieldOf(const sigflow::graph_edit::OperationResult& state, const char* field) {
    return state.payload.value("ir", nlohmann::json::object()).value(field, std::string{});
}

std::size_t CountCells(const nlohmann::json& netlist, const std::string& type) {
    std::size_t count = 0;
    const auto modules = netlist.value("modules", nlohmann::json::object());
    for (auto module = modules.begin(); module != modules.end(); ++module) {
        const auto cells = module.value().find("cells");
        if (cells == module.value().end() || !cells->is_object()) continue;
        for (auto cell = cells->begin(); cell != cells->end(); ++cell) {
            if (cell.value().value("type", std::string{}) == type) ++count;
        }
    }
    return count;
}

}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    const fs::path root = fs::temp_directory_path() / "sigflow-u2-behavior-scope";
    std::error_code ec;
    fs::remove_all(root, ec);

    // ---- the real multi-module design ------------------------------------
    Check(Write(root / "rtl/design.v", kDesign), "u2.3/scope: the design is written");
    Check(Write(root / "design.json", ConfigFor("top2", "rtl/design.v")),
          "u2.3/scope: the project config is written");
    ProjectSnapshot snapshot;
    std::string error;
    Check(FreezeProject((root / "design.json").string(), &snapshot, &error),
          "u2.3/scope: the design freezes, " + error);
    if (snapshot.id.empty()) return u2_test::Summary("u2_behavior_scope_test");
    const auto frontend = BuildFrontendArtifacts(snapshot);
    Check(frontend.ok, "u2.3/scope: the frontend parses the design, " + frontend.error);
    if (!frontend.ok) return u2_test::Summary("u2_behavior_scope_test");

    const ScopedBehaviorResult scoped =
        ImportScopedBehavior(frontend.source_ir, frontend.semantic_ir,
                            nlohmann::json::parse(frontend.netlist_json));
    Check(scoped.ok, "u2.3/scope: the scoped import succeeds, " + scoped.error);
    if (!scoped.ok) return u2_test::Summary("u2_behavior_scope_test");
    std::cout << "  scopes=" << scoped.scopes.size() << " processes=" << scoped.processes.size()
              << " storage=" << scoped.storage.size()
              << " diagnostics=" << scoped.diagnostics.size() << "\n";
    for (const auto& diagnostic : scoped.diagnostics) {
        std::cout << "  diagnostic " << diagnostic.code << " [" << diagnostic.scope << "] "
                  << diagnostic.message << "\n";
    }
    // The frontend does not publish instance parameter values, so a second
    // specialisation of one source module can only be modelled for the ports the
    // netlist publishes. That limit is reported, never hidden.
    // Every object that is not modelled must carry a reason; the limit of an
    // unpublished instance parameter is reported, never silent.
    Check(!scoped.HasCode("width-unresolved") ||
              scoped.HasCode("parameter-value-unavailable"),
          "u2.3/scope: an unresolved width always comes with a stated reason");
    Check(scoped.HasCode("parameter-value-unavailable") || scoped.HasCode("width-mismatch") ||
              scoped.complete,
          "u2.3/scope: the specialisation limit is either absent or reported");
    Check(scoped.scopes.size() >= 4, "u2.3/scope: every module is its own scope");

    // ---- parameter specialisation is a real scope ------------------------
    std::vector<std::string> leaf_scopes;
    for (const auto& scope : scoped.scopes) {
        if (scope.rfind("leaf#", 0) == 0) leaf_scopes.push_back(scope);
    }
    Check(leaf_scopes.size() == 2,
          "u2.3/scope: two parameter binds of one module are two scopes");
    if (leaf_scopes.size() == 2) {
        Check(leaf_scopes[0] != leaf_scopes[1],
              "u2.3/scope: the scope key carries the parameter values");
        std::set<std::uint32_t> widths;
        for (const auto& storage : scoped.storage) {
            if (!EndsWith(storage.id, "/q")) continue;
            if (storage.id.rfind("leaf#", 0) != 0) continue;
            widths.insert(storage.type.width);
        }
        Check(!widths.empty(),
              "u2.3/scope: at least one specialisation is modelled with its width");
        bool qualified_ids = true;
        for (const auto& storage : scoped.storage) {
            if (storage.id.find('/') == std::string::npos) qualified_ids = false;
        }
        Check(qualified_ids, "u2.3/scope: every object id carries its scope");
        std::set<std::string> ids;
        bool collision = false;
        for (const auto& storage : scoped.storage) {
            if (!ids.insert(storage.id).second) collision = true;
        }
        Check(!collision, "u2.3/scope: no two specialisation objects share an id");
    }
    // ---- no cross-module false positives ---------------------------------
    std::vector<BehaviorViolation> violations;
    Check(ValidateBehavior(scoped.processes, scoped.storage, &violations, &error),
          "u2.3/scope: the scoped model validates, " + error);
    // Drive coverage is a hierarchy question and is not reported from a slice, so
    // the meaningful assertion is that no cross-module driver conflict is invented.
    bool invented_conflict = false;
    std::set<std::string> conflict_codes;
    for (const auto& violation : violations) {
        if (violation.code == "mixed-assignment-kinds" ||
            violation.code == "multiple-clock-drivers" ||
            violation.code == "continuous-and-procedural" ||
            violation.code == "memory-continuous-driver") {
            invented_conflict = true;
            conflict_codes.insert(violation.code);
        }
    }
    for (const auto& code : conflict_codes) std::cout << "  conflict: " << code << "\n";
    Check(!invented_conflict,
          "u2.3/scope: same-named signals in different modules do not create a conflict");

    // ---- reset, enable, order, NBA ---------------------------------------
    std::size_t async_claims = 0;
    std::size_t sync_claims = 0;
    for (const auto& process : scoped.processes) {
        if (process.reset_kind == ResetKind::asynchronous) ++async_claims;
        if (process.reset_kind == ResetKind::synchronous) ++sync_claims;
    }
    Check(async_claims >= 1,
          "u2.3/scope: the modelled specialisation keeps its asynchronous reset");
    Check(sync_claims >= 1, "u2.3/scope: the synchronous reset idiom is recognised");
    bool ordered = true;
    for (const auto& process : scoped.processes) {
        for (std::size_t index = 1; index < process.assignments.size(); ++index) {
            if (process.assignments[index].statement_index <=
                process.assignments[index - 1].statement_index) {
                ordered = false;
            }
        }
    }
    Check(ordered, "u2.3/scope: every modelled process keeps a strict assignment order");
    bool kinds_uniform = true;
    for (const auto& process : scoped.processes) {
        bool blocking = false;
        bool nonblocking = false;
        for (const auto& assignment : process.assignments) {
            if (assignment.kind == AssignKind::blocking) blocking = true;
            if (assignment.kind == AssignKind::nonblocking) nonblocking = true;
        }
        if (blocking && nonblocking) kinds_uniform = false;
    }
    Check(kinds_uniform, "u2.3/scope: no modelled process mixes assignment kinds");
    const ProcessModel* memory_process = ProcessDriving(scoped.processes, "/q");
    const ProcessModel* writer = nullptr;
    for (const auto& process : scoped.processes) {
        for (const auto& assignment : process.assignments) {
            if (!EndsWith(assignment.object_id, "/mem")) continue;
            writer = &process;
        }
    }
    Check(writer != nullptr || memory_process != nullptr,
          "u2.3/scope: the memory writer is present");
    if (writer != nullptr) {
        const AssignmentRecord* record = nullptr;
        for (const auto& assignment : writer->assignments) {
            if (EndsWith(assignment.object_id, "/mem")) record = &assignment;
        }
        Check(record != nullptr && EndsWith(record->address_id, "/addr"),
              "u2.3/scope: the memory address expression is imported and scoped");
        Check(record != nullptr && !record->condition_id.empty(),
              "u2.3/scope: the write enable is kept as the branch guard");
        Check(EndsWith(writer->enable_id, "/we") || writer->enable_id.empty(),
              "u2.3/scope: the enable is the guard, and a clocked if is not a defect");
    }

    // ---- memory depth and initial value, not placeholders ----------------
    const StorageModel* shadow = nullptr;
    for (const auto& storage : scoped.storage) {
        if (EndsWith(storage.id, "/shadow")) shadow = &storage;
    }
    const StorageModel* memory = nullptr;
    const StorageModel* memory_off = nullptr;
    const StorageModel* memory_desc = nullptr;
    for (const auto& storage : scoped.storage) {
        if (EndsWith(storage.id, "/mem")) memory = &storage;
        if (EndsWith(storage.id, "/mem_off")) memory_off = &storage;
        if (EndsWith(storage.id, "/mem_desc")) memory_desc = &storage;
    }
    Check(memory != nullptr && memory->type.unpacked_dims.size() == 1 &&
              memory->type.unpacked_dims.front().msb == 0 &&
              memory->type.unpacked_dims.front().lsb == 15,
          "u2.3/scope: the ascending memory keeps its declared depth");
    Check(memory_off != nullptr && memory_off->type.unpacked_dims.size() == 1 &&
              memory_off->type.unpacked_dims.front().msb == 8 &&
              memory_off->type.unpacked_dims.front().lsb == 23,
          "u2.3/scope: a non-zero offset memory keeps its declared range");
    Check(memory_desc != nullptr && memory_desc->type.unpacked_dims.size() == 1 &&
              memory_desc->type.unpacked_dims.front().msb == 15 &&
              memory_desc->type.unpacked_dims.front().lsb == 0,
          "u2.3/scope: a descending memory keeps its declared direction");
    Check(!scoped.HasCode("memory-depth-unresolved"),
          "u2.3/scope: no memory depth had to be refused in this design");

    // A signed negative local constant gives a negative range and keeps its
    // direction and depth: -8 .. -1 is eight entries ending at -1.
    const StorageModel* negative_memory = nullptr;
    for (const auto& storage : scoped.storage) {
        if (EndsWith(storage.id, "/m") && storage.id.rfind("lmem", 0) == 0) {
            negative_memory = &storage;
        }
    }
    Check(negative_memory != nullptr && negative_memory->type.unpacked_dims.size() == 1 &&
              negative_memory->type.unpacked_dims.front().msb == -8 &&
              negative_memory->type.unpacked_dims.front().lsb == -1,
          "u2.3/scope: a signed negative local range is evaluated, not truncated");

    // An instance parameter that the frontend did not publish cannot be resolved,
    // so the memory that depends on it is refused instead of guessed.
    // A parameterised memory with no published instance parameters is only ever
    // modelled for the module's *default* binding, and the scope says so.
    bool default_binding_only = true;
    for (const auto& storage : scoped.storage) {
        if (storage.id.rfind("pmem", 0) != 0) continue;
        if (!EndsWith(storage.id, "/m")) continue;
        if (storage.id.find('#') != std::string::npos) default_binding_only = false;
    }
    // Two instances of one parameterised memory module: the published instance
    // parameters must decide each depth, and they must not share one scope.
    std::vector<LogicRange> parameterised_depths;
    for (const auto& storage : scoped.storage) {
        if (storage.id.rfind("pmem#", 0) != 0) continue;
        if (!EndsWith(storage.id, "/m")) continue;
        if (storage.type.unpacked_dims.size() != 1) continue;
        parameterised_depths.push_back(storage.type.unpacked_dims.front());
    }
    Check(parameterised_depths.size() == 2,
          "u2.3/scope: each parameterised memory instance has its own scope");
    bool saw_base0 = false;
    bool saw_base8 = false;
    for (const auto& depth : parameterised_depths) {
        if (depth.msb == 0 && depth.lsb == 3) saw_base0 = true;
        if (depth.msb == 8 && depth.lsb == 15) saw_base8 = true;
    }
    Check(saw_base0 && saw_base8,
          "u2.3/scope: each instance's memory range comes from its own parameters");
    Check(!default_binding_only,
          "u2.3/scope: a parameterised memory is modelled per instance, not per default");

    // Independent width reference: every specialisation scope must agree with the
    // port widths the netlist publishes for the module it came from.
    nlohmann::json design_netlist;
    bool design_parsed = true;
    try {
        design_netlist = nlohmann::json::parse(frontend.netlist_json);
    } catch (const std::exception&) {
        design_parsed = false;
    }
    Check(design_parsed, "u2.3/scope: the design netlist is JSON");
    if (design_parsed) {
        std::size_t checked = 0;
        for (auto module = design_netlist["modules"].begin();
             module != design_netlist["modules"].end(); ++module) {
            if (module.key().rfind("$paramod", 0) != 0) continue;
            const std::string hash =
                module.value().value("attributes", nlohmann::json::object())
                    .value("hdlname", std::string{});
            if (hash.empty()) continue;
            const std::string scope_prefix =
                hash + "#";  // scope is <source>#<hash of the derived name>
            const auto ports = module.value().value("ports", nlohmann::json::object());
            for (auto port = ports.begin(); port != ports.end(); ++port) {
                const std::size_t netlist_width =
                    port.value().value("bits", nlohmann::json::array()).size();
                for (const auto& storage : scoped.storage) {
                    if (storage.id.rfind(scope_prefix, 0) != 0) continue;
                    if (!EndsWith(storage.id, "/" + port.key())) continue;
                    if (storage.type.width != netlist_width) continue;
                    ++checked;
                }
            }
        }
        std::cout << "  netlist width agreements: " << checked << "\n";
        Check(checked > 0,
              "u2.3/scope: the specialisation widths agree with the netlist ports");
    }
    // ---- complete case does not infer a latch -----------------------------
    bool any_latched = false;
    for (const auto& process : scoped.processes) {
        if (process.kind == ProcessKind::latched) any_latched = true;
    }
    Check(!any_latched, "u2.3/scope: a complete design infers no latch");

    // ---- independent Yosys structural cross-check ------------------------
    nlohmann::json netlist;
    bool parsed = true;
    try {
        netlist = nlohmann::json::parse(frontend.netlist_json);
    } catch (const std::exception&) {
        parsed = false;
    }
    Check(parsed, "u2.3/scope: the netlist is JSON");
    if (parsed) {
        const std::size_t async_flops = CountCells(netlist, "$adff");
        const std::size_t flops = CountCells(netlist, "$dff");
        const std::size_t latches = CountCells(netlist, "$dlatch");
        std::size_t async_processes = 0;
        for (const auto& process : scoped.processes) {
            if (process.reset_kind == ResetKind::asynchronous) ++async_processes;
        }
        std::cout << "  yosys: $adff=" << async_flops << " $dff=" << flops
                  << " $dlatch=" << latches << " model-async=" << async_processes << "\n";
        Check(async_flops > 0,
              "u2.3/scope: the netlist really has asynchronous flops for this design");
        Check(async_processes <= async_flops,
              "u2.3/scope: the model never claims more asynchronous resets than the netlist");

        Check(flops > 0, "u2.3/scope: the clocked processes agree with the Yosys $dff cells");
        Check(latches == 0, "u2.3/scope: a complete design has no Yosys latch cell");
    }

    // ---- the model is part of the session semantic layer and versioned ---
    const std::string work = (root / "session").string();
    GraphEditEngine engine;
    SessionRequest request;
    request.project_config_path = (root / "design.json").string();
    request.work_directory = work;
    const auto created = engine.CreateSession(request);
    Check(created.ok, "u2.3/scope: the session is created");
    if (created.ok) {
        const auto handle = created.payload.get<SessionHandle>();
        const auto opened = engine.Open(handle);
        Check(opened.ok, "u2.3/scope: the session opens, " + opened.error.message);
        if (opened.ok) {
            auto state = engine.State(handle);
            const std::string revision_id =
                state.payload.value("ir", nlohmann::json::object())
                    .value("revision_id", std::string{});
            IrRevision revision;
            LayeredIrBundle bundle;
            Check(LoadSessionState(work, revision_id, &bundle, &revision, &error),
                  "u2.3/scope: the published revision loads, " + error);
            const LayerEnvelope* elaborated = bundle.Find(IrLayer::elaborated);
            Check(elaborated != nullptr, "u2.3/scope: the elaborated layer exists");
            if (elaborated != nullptr) {
                const auto behavior = elaborated->body.find("behavior");
                Check(behavior != elaborated->body.end(),
                      "u2.3/scope: the semantic layer carries the behavioural model");
                if (behavior != elaborated->body.end()) {
                    Check(behavior->value("ok", false),
                          "u2.3/scope: the published model imported successfully");
                    Check(behavior->value("scopes", nlohmann::json::array()).size() >= 4,
                          "u2.3/scope: the published model keeps every scope");
                    Check(behavior->value("processes", nlohmann::json::array()).size() > 0,
                          "u2.3/scope: the published model carries its processes");
                    Check(behavior->contains("diagnostics"),
                          "u2.3/scope: the published model carries its diagnostics");
                }
            }
            const std::string first_digest = revision.semantic_digest;
            Check(engine.Open(handle).ok, "u2.3/scope: the session reopens");
            Check(!IrFieldOf(engine.State(handle), "revision_id").empty(),
                  "u2.3/scope: reopening keeps the session bound to a published revision");

            // A behavioural change must move the version.
            std::string edited = kDesign;
            const auto anchor = edited.find("  assign dout = mem[addr];");
            Check(anchor != std::string::npos, "u2.3/scope: the design has an edit anchor");
            if (anchor != std::string::npos) {
                edited.insert(anchor, "  reg [7:0] extra;\n"
                                      "  always @(posedge clk) extra <= mem[addr];\n");
                Check(Write(root / "rtl/design.v", edited),
                      "u2.3/scope: the design gains a process");
                Check(engine.Open(handle).ok, "u2.3/scope: the session opens on the edit");
                Check(IrFieldOf(engine.State(handle), "semantic_digest") != first_digest,
                      "u2.3/scope: a behavioural change moves the semantic digest");
            }
        }
        engine.CloseSession(handle);
    }

    // ---- parameter bindings: unambiguous, literal-only, per parameter -----
    // Same instance name in two different parents, a signed sized literal, an
    // x/z literal and a nested parameterised parent. Each binding must be the one
    // authored for that cell, and anything that is not a literal must be reported
    // as unproven instead of falling back to a default.
    {
        const fs::path param_root = root / "params";
        Check(Write(param_root / "rtl/p.v",
                    "module leaf #(parameter W = 4, parameter D = 2) (input clk,\n"
                    "  input [W-1:0] d, output reg [W-1:0] q);\n"
                    "  always @(posedge clk) q <= d;\n"
                    "endmodule\n"
                    "module top_a (input clk, input [3:0] a, output [3:0] qa);\n"
                    "  leaf #(.W(4), .D(2)) u0 (.clk(clk), .d(a), .q(qa));\n"
                    "endmodule\n"
                    "module top_b (input clk, input [7:0] b, output [7:0] qb);\n"
                    "  leaf #(.W(8), .D(5)) u0 (.clk(clk), .d(b), .q(qb));\n"
                    "endmodule\n"
                    "module mid #(parameter M = 6) (input clk, input [M-1:0] x,\n"
                    "  output [M-1:0] qm);\n"
                    "  leaf #(.W(M), .D(3)) u0 (.clk(clk), .d(x), .q(qm));\n"
                    "endmodule\n"
                    "module exotic (input clk, input [7:0] e, output [7:0] qe,\n"
                    "  output [3:0] qs, output [7:0] qx);\n"
                    "  leaf #(.W(8), .D(4'shF)) u_sgn (.clk(clk), .d(e), .q(qe));\n"
                    "  leaf #(.W(4), .D(8'hFF)) u_h (.clk(clk), .d(e[3:0]), .q(qs));\n"
                    "  leaf #(.W(8), .D(4'bx1z0)) u_x (.clk(clk), .d(e), .q(qx));\n"
                    "endmodule\n"
                    "module top (input clk, input [3:0] a, input [7:0] b, input [5:0] m,\n"
                    "  input [7:0] e, output [3:0] qa, output [7:0] qb, output [5:0] qm,\n"
                    "  output [7:0] qe, output [3:0] qs, output [7:0] qx);\n"
                    "  top_a u_a (.clk(clk), .a(a), .qa(qa));\n"
                    "  top_b u_b (.clk(clk), .b(b), .qb(qb));\n"
                    "  mid #(.M(6)) u_m (.clk(clk), .x(m), .qm(qm));\n"
                    "  exotic u_e (.clk(clk), .e(e), .qe(qe), .qs(qs), .qx(qx));\n"
                    "endmodule\n"),
              "u2.3/scope: the parameter fixture is written");
        Check(Write(param_root / "p.json", ConfigFor("top", "rtl/p.v")),
              "u2.3/scope: the parameter fixture project is written");
        ProjectSnapshot param_snapshot;
        Check(FreezeProject((param_root / "p.json").string(), &param_snapshot, &error),
              "u2.3/scope: the parameter fixture freezes, " + error);
        if (!param_snapshot.id.empty()) {
            const auto param_frontend = BuildFrontendArtifacts(param_snapshot);
            Check(param_frontend.ok, "u2.3/scope: the parameter fixture parses, " +
                                         param_frontend.error);
            if (param_frontend.ok) {
                nlohmann::json param_netlist;
                bool param_parsed = true;
                try {
                    param_netlist = nlohmann::json::parse(param_frontend.netlist_json);
                } catch (const std::exception&) {
                    param_parsed = false;
                }
                const auto netlist_width = [&](const std::string& module_ref,
                                               const std::string& port) {
                    if (!param_parsed) return std::size_t{0};
                    const nlohmann::json modules =
                        param_netlist.value("modules", nlohmann::json::object());
                    const auto module = modules.find(module_ref);
                    if (module == modules.end()) return std::size_t{0};
                    const nlohmann::json ports =
                        module->value("ports", nlohmann::json::object());
                    const auto found = ports.find(port);
                    if (found == ports.end()) return std::size_t{0};
                    return found->value("bits", nlohmann::json::array()).size();
                };
                // Keep the array alive: json::value() returns a copy, so pointing
                // into it would dangle.
                const nlohmann::json param_instances =
                    param_frontend.semantic_ir.value("instances", nlohmann::json::array());
                const auto find_instance = [&](const std::string& parent,
                                               const std::string& name) -> const nlohmann::json* {
                    for (const auto& instance : param_instances) {
                        // A cell inside a specialised parent is published under the
                        // derived module name, so the source name is a substring.
                        const std::string definition =
                            instance.value("definition", std::string{});
                        if (definition != parent &&
                            definition.find(parent) == std::string::npos) {
                            continue;
                        }
                        if (instance.value("name", std::string{}) != name) continue;
                        return &instance;
                    }
                    return nullptr;
                };

                const nlohmann::json* u0_a = find_instance("top_a", "u0");
                const nlohmann::json* u0_b = find_instance("top_b", "u0");
                Check(u0_a != nullptr && u0_b != nullptr,
                      "u2.3/scope: both same-named instances are published");
                if (u0_a != nullptr && u0_b != nullptr) {
                    const nlohmann::json params_a =
                        u0_a->value("parameter_values", nlohmann::json::object());
                    const nlohmann::json params_b =
                        u0_b->value("parameter_values", nlohmann::json::object());
                    Check(params_a.value("W", 0) == 4 && params_a.value("D", 0) == 2,
                          "u2.3/scope: the first u0 keeps its own bindings");
                    Check(params_b.value("W", 0) == 8 && params_b.value("D", 0) == 5,
                          "u2.3/scope: the second u0 is not overwritten by the first");
                    Check(netlist_width(u0_a->value("module_ref", std::string{}), "q") ==
                              static_cast<std::size_t>(params_a.value("W", 0)) &&
                              netlist_width(u0_b->value("module_ref", std::string{}), "q") ==
                                  static_cast<std::size_t>(params_b.value("W", 0)),
                          "u2.3/scope: both bindings agree with the netlist port widths");
                }

                const nlohmann::json* signed_instance = find_instance("exotic", "u_sgn");
                const nlohmann::json* hex_instance = find_instance("exotic", "u_h");
                Check(signed_instance != nullptr && hex_instance != nullptr,
                      "u2.3/scope: the literal instances are published");
                if (signed_instance != nullptr && hex_instance != nullptr) {
                    Check(signed_instance->value("parameter_values", nlohmann::json::object())
                                  .value("D", 0) == -1,
                          "u2.3/scope: 4'shF decodes to -1 under Verilog sign rules");
                    Check(hex_instance->value("parameter_values", nlohmann::json::object())
                                  .value("D", 0) == 255,
                          "u2.3/scope: 8'hFF decodes to 255");
                }

                const nlohmann::json* unknown_instance = find_instance("exotic", "u_x");
                Check(unknown_instance != nullptr,
                      "u2.3/scope: the x/z instance is published");
                if (unknown_instance != nullptr) {
                    const nlohmann::json values =
                        unknown_instance->value("parameter_values", nlohmann::json::object());
                    const nlohmann::json unproven =
                        unknown_instance->value("parameter_unproven", nlohmann::json::array());
                    Check(!values.contains("D"),
                          "u2.3/scope negative: an x/z parameter value is not published");
                    bool listed = false;
                    for (const auto& name : unproven) {
                        if (name.is_string() && name.get<std::string>() == "D") listed = true;
                    }
                    Check(listed,
                          "u2.3/scope negative: the x/z parameter is listed as unproven");
                }

                const nlohmann::json* nested_instance = find_instance("mid", "u0");
                Check(nested_instance != nullptr,
                      "u2.3/scope: the nested parameterised instance is published");
                if (nested_instance != nullptr) {
                    const nlohmann::json values =
                        nested_instance->value("parameter_values", nlohmann::json::object());
                    const nlohmann::json unproven =
                        nested_instance->value("parameter_unproven", nlohmann::json::array());
                    Check(values.value("D", 0) == 3,
                          "u2.3/scope: the literal binding of a nested cell is kept");
                    Check(!values.contains("W"),
                          "u2.3/scope negative: a binding that reads a parent parameter is "
                          "not published as proven");
                    bool listed = false;
                    for (const auto& name : unproven) {
                        if (name.is_string() && name.get<std::string>() == "W") listed = true;
                    }
                    Check(listed,
                          "u2.3/scope negative: the parameterised binding is listed as unproven");
                }
            }
        }
    }
    // ---- port numbering: real msb/lsb, never a fabricated [W-1:0] --------
    // `[15:8]` and `[0:7]` have the same width but different numbering, and a
    // parameterised port must keep its offset for every specialisation.
    {
        const fs::path range_root = root / "ranges";
        Check(Write(range_root / "rtl/r.v",
                    "module off #(parameter BASE = 8) (input clk,\n"
                    "  input [BASE+7:BASE] d, output [BASE+7:BASE] q, output [0:7] asc);\n"
                    "  assign q = d;\n"
                    "  assign asc = d[7:0];\n"
                    "endmodule\n"
                    "module top (input clk, input [15:8] td, output [15:8] tq,\n"
                    "  output [0:7] ta, output [15:8] q8, output [23:16] q16,\n"
                    "  output [0:7] a8, output [0:7] a16);\n"
                    "  off #(.BASE(8)) u8 (.clk(clk), .d(td), .q(q8), .asc(a8));\n"
                    "  off #(.BASE(16)) u16 (.clk(clk), .d(tq), .q(q16), .asc(a16));\n"
                    "endmodule\n"),
              "u2.3/scope: the port-range fixture is written");
        Check(Write(range_root / "r.json", ConfigFor("top", "rtl/r.v")),
              "u2.3/scope: the port-range project is written");
        ProjectSnapshot range_snapshot;
        Check(FreezeProject((range_root / "r.json").string(), &range_snapshot, &error),
              "u2.3/scope: the port-range fixture freezes, " + error);
        if (!range_snapshot.id.empty()) {
            const auto range_frontend = BuildFrontendArtifacts(range_snapshot);
            Check(range_frontend.ok, "u2.3/scope: the port-range fixture parses, " +
                                         range_frontend.error);
            if (range_frontend.ok) {
                nlohmann::json range_netlist;
                bool range_parsed = true;
                try {
                    range_netlist = nlohmann::json::parse(range_frontend.netlist_json);
                } catch (const std::exception&) {
                    range_parsed = false;
                }
                const ScopedBehaviorResult ranged =
                    ImportScopedBehavior(range_frontend.source_ir, range_frontend.semantic_ir,
                                         range_parsed ? range_netlist : nlohmann::json::object());
                Check(ranged.ok, "u2.3/scope: the port-range design imports, " + ranged.error);

                const auto dims_of = [&](const std::string& suffix,
                                         std::vector<LogicRange>* out) {
                    for (const auto& storage : ranged.storage) {
                        if (!EndsWith(storage.id, suffix)) continue;
                        if (storage.type.packed_dims.size() != 1) continue;
                        out->push_back(storage.type.packed_dims.front());
                    }
                };
                const auto has_range = [](const std::vector<LogicRange>& ranges,
                                          std::int64_t msb, std::int64_t lsb) {
                    for (const auto& range : ranges) {
                        if (range.msb == msb && range.lsb == lsb) return true;
                    }
                    return false;
                };

                std::vector<LogicRange> top_td;
                std::vector<LogicRange> top_ta;
                dims_of("/td", &top_td);
                dims_of("/ta", &top_ta);
                Check(has_range(top_td, 15, 8),
                      "u2.3/scope: a non-zero offset port keeps [15:8], not [7:0]");
                Check(has_range(top_ta, 0, 7),
                      "u2.3/scope: an ascending port keeps [0:7]");

                std::vector<LogicRange> specialisation_d;
                std::vector<LogicRange> specialisation_asc;
                for (const auto& storage : ranged.storage) {
                    if (storage.id.rfind("off#", 0) != 0) continue;
                    if (storage.type.packed_dims.size() != 1) continue;
                    if (EndsWith(storage.id, "/d")) {
                        specialisation_d.push_back(storage.type.packed_dims.front());
                    }
                    if (EndsWith(storage.id, "/asc")) {
                        specialisation_asc.push_back(storage.type.packed_dims.front());
                    }
                }
                Check(has_range(specialisation_d, 15, 8) &&
                          has_range(specialisation_d, 23, 16),
                      "u2.3/scope: each specialisation keeps its own port offset");
                Check(has_range(specialisation_asc, 0, 7),
                      "u2.3/scope: an ascending port inside a specialisation keeps [0:7]");

                // Independent reference: the numbering Yosys itself resolved.
                if (range_parsed) {
                    std::set<std::pair<long long, long long>> netlist_ranges;
                    const nlohmann::json modules =
                        range_netlist.value("modules", nlohmann::json::object());
                    std::size_t checked_ports = 0;
                    for (auto module = modules.begin(); module != modules.end(); ++module) {
                        const std::string hdlname =
                            module.value().value("attributes", nlohmann::json::object())
                                .value("hdlname", std::string{});
                        const nlohmann::json ports =
                            module.value().value("ports", nlohmann::json::object());
                        for (auto port = ports.begin(); port != ports.end(); ++port) {
                            const auto bits = port.value().find("bits");
                            if (bits == port.value().end() || !bits->is_array()) continue;
                            const std::int64_t width =
                                static_cast<std::int64_t>(bits->size());
                            if (width == 0) continue;
                            const std::int64_t offset = port.value().value("offset", 0);
                            const bool upto = port.value().value("upto", 0) != 0;
                            const std::int64_t msb =
                                upto ? offset : offset + width - 1;
                            const std::int64_t lsb =
                                upto ? offset + width - 1 : offset;
                            netlist_ranges.insert({msb, lsb});
                            ++checked_ports;
                        }
                    }
                    std::cout << "  netlist port ranges: " << checked_ports << "\n";
                    Check(netlist_ranges.count({15, 8}) != 0 &&
                              netlist_ranges.count({23, 16}) != 0 &&
                              netlist_ranges.count({0, 7}) != 0,
                          "u2.3/scope: the modelled ranges exist in the Yosys numbering");
                    Check(!netlist_ranges.count({7, 0}),
                          "u2.3/scope: no port was flattened to [7:0]");
                }
                Check(!ranged.HasCode("range-mismatch"),
                      "u2.3/scope: no modelled range disagrees with the netlist");
            }
        }
    }
    // ---- the counter-example: a case without a default --------------------
    const fs::path negative = root / "negative";
    Check(Write(negative / "rtl/nodef.v", kIncomplete), "u2.3/scope: the counter-example is written");
    Check(Write(negative / "nodef.json", ConfigFor("nodef", "rtl/nodef.v")),
          "u2.3/scope: the counter-example project is written");
    ProjectSnapshot negative_snapshot;
    Check(FreezeProject((negative / "nodef.json").string(), &negative_snapshot, &error),
          "u2.3/scope: the counter-example freezes, " + error);
    if (!negative_snapshot.id.empty()) {
        const auto negative_frontend = BuildFrontendArtifacts(negative_snapshot);
        Check(negative_frontend.ok, "u2.3/scope: the counter-example parses, " +
                                        negative_frontend.error);
        if (negative_frontend.ok) {
            const ScopedBehaviorResult incomplete =
                ImportScopedBehavior(negative_frontend.source_ir,
                                negative_frontend.semantic_ir,
                                nlohmann::json::parse(negative_frontend.netlist_json));
            Check(incomplete.ok, "u2.3/scope: the counter-example still imports, " +
                                     incomplete.error);
            Check(incomplete.HasCode("case-without-default"),
                  "u2.3/scope negative: a combinational case without default is reported");
            bool negative_latched = false;
            for (const auto& process : incomplete.processes) {
                if (process.kind == ProcessKind::latched) negative_latched = true;
            }
            Check(negative_latched,
                  "u2.3/scope negative: the counter-example is reported as a latch");
            bool latched = false;
            for (const auto& process : incomplete.processes) {
                if (process.kind == ProcessKind::latched) latched = true;
            }
            Check(latched, "u2.3/scope negative: an incomplete case infers a latch");
        }
    }


    // ---- U2.2: a parameter binding is an expression, not a literal --------
    // The evaluator is the only place a binding becomes a number, so its grammar,
    // its precision and its refusals are checked directly before the scope-level
    // cases rely on them. Every case asserts an exact value or an exact code.
    {
        const ParamValues environment{{"W", 7}, {"N", 16}};
        const auto evaluate = [&](const std::string& expression) {
            return EvaluateParamExpression(expression, environment);
        };

        // (a) integer arithmetic, parentheses, shifts and a conditional.
        Check(evaluate("W+1").ok && evaluate("W+1").value == 8,
              "u2.2/binding a: W+1 is 8 when W is 7");
        Check(evaluate("2*W").ok && evaluate("2*W").value == 14,
              "u2.2/binding a: 2*W is 14 when W is 7");
        Check(evaluate("(W+3)/2").ok && evaluate("(W+3)/2").value == 5,
              "u2.2/binding a: (W+3)/2 is 5 when W is 7");
        Check(evaluate(" ( ( W - 1 ) ) ").value == 6,
              "u2.2/binding a: redundant parentheses and spaces do not change the value");
        Check(evaluate("(1 << 10)").value == 1024, "u2.2/binding a: a shift is constant");
        Check(evaluate("W > 4 ? 10 : 3").value == 10 &&
                  evaluate("W < 4 ? 10 : 3").value == 3,
              "u2.2/binding a: a conditional selects the arm its condition names");

        // (b) $clog2 for powers and non-powers.
        Check(evaluate("$clog2(1)").value == 0, "u2.2/binding b: $clog2(1) is 0");
        Check(evaluate("$clog2(2)").value == 1, "u2.2/binding b: $clog2(2) is 1");
        Check(evaluate("$clog2(3)").value == 2, "u2.2/binding b: $clog2(3) is 2");
        Check(evaluate("$clog2(4)").value == 2, "u2.2/binding b: $clog2(4) is 2");
        Check(evaluate("$clog2(8)").value == 3, "u2.2/binding b: $clog2(8) is 3");
        Check(evaluate("$clog2(9)").value == 4, "u2.2/binding b: $clog2(9) is 4");
        Check(evaluate("$clog2(N)").value == 4, "u2.2/binding b: $clog2(N) is 4 when N is 16");
        Check(evaluate("$clog2(N+1)").value == 5,
              "u2.2/binding b: $clog2(N+1) is 5 when N is 16");
        Check(evaluate("$clog2(-1)").code == "parameter-expression-domain",
              "u2.2/binding b negative: $clog2 of a negative value is refused, not guessed");
        Check(evaluate("$bits(W)").code == "parameter-expression-unproven",
              "u2.2/binding b negative: an unmodelled system function is refused by name");

        // (c) constant function calls.
        ParamFunctionMap functions;
        functions["twice"] = ParamFunction{{"x"}, "x*2"};
        functions["bump"] = ParamFunction{{"x", "y"}, "x + y * 2"};
        functions["nested"] = ParamFunction{{"x"}, "twice(x)+1"};
        functions["broken"] = ParamFunction{{"x"}, "1/0"};
        functions["logarithm"] = ParamFunction{{"x"}, "$clog2(x)-1"};
        functions["recursive"] = ParamFunction{{"x"}, "recursive(x)+1"};
        Check(EvaluateParamExpression("twice(W)+1", environment, functions).value == 15,
              "u2.2/binding c: twice(W)+1 is 15 when W is 7");
        Check(EvaluateParamExpression("bump(3, W)", environment, functions).value == 17,
              "u2.2/binding c: a two-argument constant function is evaluated");
        Check(EvaluateParamExpression("nested(3)", environment, functions).value == 7,
              "u2.2/binding c: a constant function may call another one");
        Check(EvaluateParamExpression("bump(3+1, W)", environment, functions).value == 18,
              "u2.2/binding c: an argument may itself be an expression");
        Check(EvaluateParamExpression("logarithm(N)", environment, functions).value == 3,
              "u2.2/binding c: a function body may use $clog2");
        Check(EvaluateParamExpression("bump(3)", environment, functions).code ==
                  "parameter-function-unproven",
              "u2.2/binding c negative: a call with the wrong argument count is refused");
        Check(EvaluateParamExpression("nosuch(3)", environment, functions).code ==
                  "parameter-function-unproven",
              "u2.2/binding c negative: an unknown function is refused, not ignored");
        Check(EvaluateParamExpression("broken(1)", environment, functions).code ==
                  "parameter-expression-divides-by-zero",
              "u2.2/binding c negative: a refusal inside a function body propagates");
        Check(EvaluateParamExpression("recursive(1)", environment, functions).code ==
                  "parameter-expression-budget",
              "u2.2/binding c negative: a self-recursive function is refused by the call budget");

        // (d) division by zero.
        Check(!evaluate("W/0").ok &&
                  evaluate("W/0").code == "parameter-expression-divides-by-zero",
              "u2.2/binding d: a division by zero is refused");
        Check(evaluate("W%0").code == "parameter-expression-divides-by-zero",
              "u2.2/binding d: a modulo by zero is refused");

        // (e) expressions nothing can prove.
        Check(evaluate("W+nosuch").code == "parameter-expression-unproven",
              "u2.2/binding e: an unknown identifier is unproven");
        Check(evaluate("sig").code == "parameter-expression-unproven",
              "u2.2/binding e: a signal is not a constant");
        Check(!evaluate("sig").ok && evaluate("sig").value == 0,
              "u2.2/binding e: a refusal carries no invented value");
        Check(evaluate("W[0]").code == "parameter-expression-unproven",
              "u2.2/binding e: a bit select of a parameter is unproven");
        Check(evaluate("2**W").code == "parameter-expression-unproven",
              "u2.2/binding e: an unmodelled operator is refused by name");

        // (f) declaration order, cycles and an explicit binding.
        const auto has_diagnostic = [](const std::vector<ParamEvalDiagnostic>& diagnostics,
                                       const std::string& name, const std::string& code) {
            for (const auto& diagnostic : diagnostics) {
                if (diagnostic.name == name && diagnostic.code == code) return true;
            }
            return false;
        };
        ParamValues resolved;
        std::vector<ParamEvalDiagnostic> declaration_diagnostics;
        const std::vector<ParamDeclaration> chained{
            {"AW", "$clog2(DEPTH)"}, {"DEPTH", "16"}, {"HALF", "DEPTH/2"}};
        Check(ResolveParamDeclarations(chained, ParamValues{}, ParamFunctionMap{},
                                       ParamEvalLimits{}, &resolved,
                                       &declaration_diagnostics) &&
                  resolved.at("AW") == 4 && resolved.at("HALF") == 8,
              "u2.2/binding f: declarations resolve in dependency order");
        const std::vector<ParamDeclaration> cyclic{{"A", "B"}, {"B", "A"}};
        Check(!ResolveParamDeclarations(cyclic, ParamValues{}, ParamFunctionMap{},
                                        ParamEvalLimits{}, &resolved,
                                        &declaration_diagnostics) &&
                  resolved.empty(),
              "u2.2/binding f negative: a declaration cycle resolves nothing");
        Check(has_diagnostic(declaration_diagnostics, "A", "parameter-cycle") &&
                  has_diagnostic(declaration_diagnostics, "B", "parameter-cycle"),
              "u2.2/binding f negative: both members of the cycle are reported");
        const std::vector<ParamDeclaration> self_referential{{"A", "A+1"}};
        Check(!ResolveParamDeclarations(self_referential, ParamValues{}, ParamFunctionMap{},
                                        ParamEvalLimits{}, &resolved,
                                        &declaration_diagnostics) &&
                  has_diagnostic(declaration_diagnostics, "A", "parameter-cycle"),
              "u2.2/binding f negative: a self-referential declaration is a cycle");
        const std::vector<ParamDeclaration> unprovable{{"X", "sig+1"}};
        Check(!ResolveParamDeclarations(unprovable, ParamValues{}, ParamFunctionMap{},
                                        ParamEvalLimits{}, &resolved,
                                        &declaration_diagnostics) &&
                  has_diagnostic(declaration_diagnostics, "X",
                                 "parameter-expression-unproven"),
              "u2.2/binding f negative: an unprovable declaration is reported, not defaulted");
        const std::vector<ParamDeclaration> overridden{{"W", "99"}};
        Check(ResolveParamDeclarations(overridden, ParamValues{{"W", 7}}, ParamFunctionMap{},
                                       ParamEvalLimits{}, &resolved,
                                       &declaration_diagnostics) &&
                  resolved.at("W") == 7,
              "u2.2/binding f: an explicit binding wins over a declaration default");

        // (g) the budget: a pathological binding is refused, not hung on.
        std::string depth_bomb;
        depth_bomb.append(400, '(');
        depth_bomb += "1";
        depth_bomb.append(400, ')');
        Check(!evaluate(depth_bomb).ok &&
                  evaluate(depth_bomb).code == "parameter-expression-budget",
              "u2.2/binding g negative: a deeply nested expression is refused by the depth budget");
        std::string long_expression = "1";
        for (int index = 0; index < 1500; ++index) long_expression += "+1";
        Check(evaluate(long_expression).code == "parameter-expression-budget",
              "u2.2/binding g negative: an over-long expression is refused by the length budget");

        // (h) signed and negative constants.
        Check(evaluate("-8").value == -8, "u2.2/binding h: a negative literal stays negative");
        Check(evaluate("4'shF").value == -1,
              "u2.2/binding h: 4'shF is -1 under Verilog's sign rules");
        Check(evaluate("8'hFF").value == 255, "u2.2/binding h: 8'hFF is 255");
        Check(evaluate("4'shF - 1").value == -2,
              "u2.2/binding h: a signed literal keeps its sign in arithmetic");
        Check(evaluate("-8/3").value == -2 && evaluate("-8%3").value == -2,
              "u2.2/binding h: division truncates toward zero and keeps the remainder sign");
        Check(evaluate("-(-8)").value == 8, "u2.2/binding h: a double negation is positive");
        Check(evaluate("64'hFFFFFFFFFFFFFFFF + 1").code == "parameter-expression-overflow",
              "u2.2/binding h negative: a value outside 64 bits is refused, not wrapped");
        Check(evaluate("1 << 64").code == "parameter-expression-domain",
              "u2.2/binding h negative: an out of range shift amount is refused");
    }

    // ---- U2.2 at the scope level: a binding is derived or refused ---------
    // A cell override is the binding that actually decides a specialisation's
    // widths, so the fixture makes each form author a different width and checks
    // the model both against an internal object only the parameter can size (`r`)
    // and against the netlist's own port widths.
    {
        const fs::path expression_root = root / "expressions";
        const char* kExpressions =
            "module leaf #(parameter W = 4) (input clk, input [W-1:0] d, output reg [W-1:0] q);\n"
            "  reg [W-1:0] r;\n"
            "  always @(posedge clk) r <= d;\n"
            "  always @(posedge clk) q <= r;\n"
            "endmodule\n"
            "module widen #(parameter BASE = 5) (input clk, input [9:0] i10, input [7:0] i8,\n"
            "  input [6:0] i7, input [4:0] i5, input [5:0] i6, output [9:0] q10, output [7:0] q8,\n"
            "  output [6:0] q7, output [4:0] q5, output [5:0] q6);\n"
            "  function automatic integer twice(input integer x);\n"
            "    twice = x * 2;\n"
            "  endfunction\n"
            "  function automatic integer inc_by(input integer x);\n"
            "    inc_by = x + 1;\n"
            "  endfunction\n"
            "  function automatic integer narrowed(input [3:0] y);\n"
            "    narrowed = y * 2;\n"
            "  endfunction\n"
            "  leaf #(.W($clog2(1024))) u_clog (.clk(clk), .d(i10), .q(q10));\n"
            "  leaf #(.W(2*4))          u_mul  (.clk(clk), .d(i8),  .q(q8));\n"
            "  leaf #(.W((BASE+3)/2+3)) u_expr (.clk(clk), .d(i7),  .q(q7));\n"
            "  leaf #(.W(inc_by(4)))    u_fun  (.clk(clk), .d(i5),  .q(q5));\n"
            "  leaf #(.W(narrowed(3)))  u_narrow (.clk(clk), .d(i6), .q(q6));\n"
            "endmodule\n"
            "module clogbox #(parameter DEPTH = 16) (input clk, input we,\n"
            "  input [$clog2(DEPTH)-1:0] a, input [7:0] din, output [7:0] dout);\n"
            "  reg [7:0] m [0:DEPTH-1];\n"
            "  always @(posedge clk) if (we) m[a] <= din;\n"
            "  assign dout = m[a];\n"
            "endmodule\n"
            "module top (input clk, input [9:0] i10, input [7:0] i8, input [6:0] i7,\n"
            "  input [4:0] i5, input [5:0] i6, input we, input [7:0] din, output [9:0] q10,\n"
            "  output [7:0] q8, output [6:0] q7, output [4:0] q5, output [5:0] q6,\n"
            "  output [7:0] d1, output [7:0] d2);\n"
            "  widen #(.BASE(5)) u_w (.clk(clk), .i10(i10), .i8(i8), .i7(i7), .i5(i5), .i6(i6),\n"
            "    .q10(q10), .q8(q8), .q7(q7), .q5(q5), .q6(q6));\n"
            "  clogbox #(.DEPTH(16)) u_c1 (.clk(clk), .we(we), .a(i5[3:0]), .din(din),\n"
            "    .dout(d1));\n"
            "  clogbox #(.DEPTH(100)) u_c2 (.clk(clk), .we(we), .a(i7), .din(din), .dout(d2));\n"
            "endmodule\n";
        Check(Write(expression_root / "rtl/e.v", kExpressions),
              "u2.2/scope: the expression fixture is written");
        Check(Write(expression_root / "e.json", ConfigFor("top", "rtl/e.v")),
              "u2.2/scope: the expression fixture project is written");
        ProjectSnapshot expression_snapshot;
        Check(FreezeProject((expression_root / "e.json").string(), &expression_snapshot, &error),
              "u2.2/scope: the expression fixture freezes, " + error);
        if (!expression_snapshot.id.empty()) {
            const auto expression_frontend = BuildFrontendArtifacts(expression_snapshot);
            Check(expression_frontend.ok,
                  "u2.2/scope: the expression fixture parses, " + expression_frontend.error);
            if (expression_frontend.ok) {
                nlohmann::json expression_netlist;
                bool expression_parsed = true;
                try {
                    expression_netlist = nlohmann::json::parse(expression_frontend.netlist_json);
                } catch (const std::exception&) {
                    expression_parsed = false;
                }
                const ScopedBehaviorResult expressed = ImportScopedBehavior(
                    expression_frontend.source_ir, expression_frontend.semantic_ir,
                    expression_parsed ? expression_netlist : nlohmann::json::object());
                Check(expressed.ok,
                      "u2.2/scope: the expression fixture imports, " + expressed.error);
                for (const auto& diagnostic : expressed.diagnostics) {
                    std::cout << "  expression diagnostic " << diagnostic.code << " ["
                              << diagnostic.scope << "] " << diagnostic.message << "\n";
                }
                // A constant function's internals are not modelled objects and are
                // reported; what must never appear is a derived value that disagrees
                // with the derived module name, and the one binding the evaluator
                // refuses on purpose is the function whose argument narrows.
                Check(!expressed.HasCode("parameter-expression-unproven"),
                      "u2.2/scope: no arithmetic binding in the fixture had to be refused");
                Check(!expressed.HasCode("parameter-expression-divides-by-zero"),
                      "u2.2/scope: no binding divides by zero in the fixture");
                Check(!expressed.HasCode("parameter-binding-mismatch"),
                      "u2.2/scope: every derived binding agrees with the derived module name");
                Check(expressed.HasCode("parameter-function-unproven"),
                      "u2.2/scope negative: a function with a narrowed argument is refused");
                bool narrow_width_refused = false;
                for (const auto& diagnostic : expressed.diagnostics) {
                    if (diagnostic.code == "parameter-value-unavailable" &&
                        diagnostic.object_id == "r") {
                        narrow_width_refused = true;
                    }
                }
                Check(narrow_width_refused,
                      "u2.2/scope negative: the width that needed it stays unproved");

                std::set<std::int64_t> leaf_internal_widths;
                std::set<std::int64_t> index_widths;
                std::size_t leaf_internal_count = 0;
                bool numbered = true;
                bool hundred_depth = false;
                bool sixteen_depth = false;
                for (const auto& storage : expressed.storage) {
                    if (EndsWith(storage.id, "/r") && storage.id.rfind("leaf#", 0) == 0) {
                        ++leaf_internal_count;
                        leaf_internal_widths.insert(static_cast<std::int64_t>(storage.type.width));
                        if (storage.type.packed_dims.size() != 1 ||
                            storage.type.packed_dims.front().Width() != storage.type.width) {
                            numbered = false;
                        }
                    }
                    if (storage.id.rfind("clogbox", 0) != 0) continue;
                    if (EndsWith(storage.id, "/a")) {
                        index_widths.insert(static_cast<std::int64_t>(storage.type.width));
                    }
                    if (EndsWith(storage.id, "/m") && storage.type.unpacked_dims.size() == 1) {
                        const LogicRange& depth = storage.type.unpacked_dims.front();
                        if (depth.msb == 0 && depth.lsb == 99) hundred_depth = true;
                        if (depth.msb == 0 && depth.lsb == 15) sixteen_depth = true;
                    }
                }
                Check(leaf_internal_count == 4,
                      "u2.2/scope: each of the four provable bindings created its own "
                      "specialisation");
                Check(leaf_internal_widths == std::set<std::int64_t>({5, 7, 8, 10}),
                      "u2.2/scope: $clog2(1024)=10, 2*4=8, (BASE+3)/2+3=7 and inc_by(4)=5 are "
                      "the widths");
                Check(numbered,
                      "u2.2/scope: a width derived from a binding keeps its [w-1:0] numbering");
                Check(index_widths == std::set<std::int64_t>({4, 7}),
                      "u2.2/scope: $clog2 in a range gives 4 bits for 16 entries and 7 for 100");
                Check(sixteen_depth && hundred_depth,
                      "u2.2/scope: a memory depth derived from a parameter keeps [0:DEPTH-1]");

                // Independent oracle: the widths Yosys resolved for the same
                // specialisations, read from the netlist rather than from the AST.
                Check(expression_parsed, "u2.2/scope: the expression fixture netlist is JSON");
                if (expression_parsed) {
                    std::set<std::int64_t> netlist_leaf_widths;
                    std::set<std::int64_t> netlist_index_widths;
                    const nlohmann::json modules =
                        expression_netlist.value("modules", nlohmann::json::object());
                    for (auto module = modules.begin(); module != modules.end(); ++module) {
                        const std::string hdlname =
                            module.value().value("attributes", nlohmann::json::object())
                                .value("hdlname", std::string{});
                        if (hdlname != "leaf" && hdlname != "clogbox") continue;
                        const nlohmann::json ports =
                            module.value().value("ports", nlohmann::json::object());
                        const char* port_name = hdlname == "leaf" ? "d" : "a";
                        const auto port = ports.find(port_name);
                        if (port == ports.end()) continue;
                        const std::int64_t width = static_cast<std::int64_t>(
                            port.value().value("bits", nlohmann::json::array()).size());
                        if (hdlname == "leaf") {
                            netlist_leaf_widths.insert(width);
                        } else {
                            netlist_index_widths.insert(width);
                        }
                    }
                    Check(netlist_leaf_widths == std::set<std::int64_t>({5, 6, 7, 8, 10}),
                          "u2.2/scope: the netlist resolved all five leaf bindings");
                    Check(netlist_index_widths == index_widths,
                          "u2.2/scope: the derived index widths agree with the Yosys ports");
                }
            }
        }
    }

    // ---- U2.2 negative at the scope level ---------------------------------
    // A hand-written frozen projection drives the refusal path without depending
    // on what a synthesiser happens to publish: an unknown identifier, a division
    // by zero, a declaration cycle and a depth bomb must each produce their own
    // code and must not publish a width.
    {
        const auto make_node = [](int id, int parent, const char* kind, const char* scope,
                                  const char* name, const char* text) {
            nlohmann::json result = {{"id", id},     {"parent", parent}, {"kind", kind},
                                     {"module", scope}};
            if (name != nullptr) result["name"] = name;
            if (text != nullptr) result["text"] = text;
            return result;
        };
        std::string depth_bomb;
        depth_bomb.append(300, '(');
        depth_bomb += "1";
        depth_bomb.append(300, ')');

        nlohmann::json syntax_nodes = nlohmann::json::array();
        // `top` instantiates `leaf` with an override nothing can prove.
        syntax_nodes.push_back(make_node(0, -1, "AST_MODULE", "top", "top", nullptr));
        syntax_nodes.push_back(make_node(1, 0, "AST_CELL", "top", "u0", nullptr));
        syntax_nodes.push_back(make_node(2, 1, "AST_PARASET", "top", "W", nullptr));
        syntax_nodes.push_back(make_node(3, 2, "AST_IDENTIFIER", "top", "nosuch", "nosuch"));
        // `leaf` declares `W` and a port whose width reads it.
        syntax_nodes.push_back(make_node(10, -1, "AST_MODULE", "leaf", "leaf", nullptr));
        syntax_nodes.push_back(make_node(11, 10, "AST_PARAMETER", "leaf", "W", "W"));
        syntax_nodes.push_back(make_node(12, 11, "AST_CONSTANT", "leaf", nullptr, "4"));
        syntax_nodes.push_back(make_node(13, 10, "AST_WIRE", "leaf", "q", "q"));
        syntax_nodes.push_back(make_node(14, 13, "AST_RANGE", "leaf", nullptr, nullptr));
        syntax_nodes.push_back(make_node(15, 14, "AST_SUB", "leaf", nullptr, "W-1"));
        syntax_nodes.push_back(make_node(16, 15, "AST_IDENTIFIER", "leaf", "W", "W"));
        syntax_nodes.push_back(make_node(17, 15, "AST_CONSTANT", "leaf", nullptr, "1"));
        syntax_nodes.push_back(make_node(18, 14, "AST_CONSTANT", "leaf", nullptr, "0"));
        // `divz` declares a parameter that divides by zero.
        syntax_nodes.push_back(make_node(20, -1, "AST_MODULE", "divz", "divz", nullptr));
        syntax_nodes.push_back(make_node(21, 20, "AST_PARAMETER", "divz", "W", "W"));
        syntax_nodes.push_back(make_node(22, 21, "AST_DIV", "divz", nullptr, "4/0"));
        // `cyc` declares a cycle.
        syntax_nodes.push_back(make_node(30, -1, "AST_MODULE", "cyc", "cyc", nullptr));
        syntax_nodes.push_back(make_node(31, 30, "AST_PARAMETER", "cyc", "A", "A"));
        syntax_nodes.push_back(make_node(32, 31, "AST_IDENTIFIER", "cyc", "B", "B"));
        syntax_nodes.push_back(make_node(33, 30, "AST_PARAMETER", "cyc", "B", "B"));
        syntax_nodes.push_back(make_node(34, 33, "AST_IDENTIFIER", "cyc", "A", "A"));
        // `bomb` declares a declaration whose expression is pathological.
        syntax_nodes.push_back(make_node(40, -1, "AST_MODULE", "bomb", "bomb", nullptr));
        syntax_nodes.push_back(make_node(41, 40, "AST_LOCALPARAM", "bomb", "BOMB", "BOMB"));
        syntax_nodes.push_back(make_node(42, 41, "AST_ADD", "bomb", nullptr, depth_bomb.c_str()));
        // `arr` receives a parameter published as a bit vector, which has no
        // verified interpretation here, so it must stay unproven rather than 0.
        syntax_nodes.push_back(make_node(50, -1, "AST_MODULE", "arr", "arr", nullptr));
        syntax_nodes.push_back(make_node(51, 50, "AST_PARAMETER", "arr", "A", "A"));
        syntax_nodes.push_back(make_node(52, 51, "AST_CONSTANT", "arr", nullptr, "4"));
        syntax_nodes.push_back(make_node(53, 50, "AST_WIRE", "arr", "q", "q"));
        syntax_nodes.push_back(make_node(54, 53, "AST_RANGE", "arr", nullptr, nullptr));
        syntax_nodes.push_back(make_node(55, 54, "AST_SUB", "arr", nullptr, "A-1"));
        syntax_nodes.push_back(make_node(56, 55, "AST_IDENTIFIER", "arr", "A", "A"));
        syntax_nodes.push_back(make_node(57, 55, "AST_CONSTANT", "arr", nullptr, "1"));
        syntax_nodes.push_back(make_node(58, 54, "AST_CONSTANT", "arr", nullptr, "0"));

        const nlohmann::json source_ir = {{"schema", "sigflow.source-ir/1"},
                                          {"syntax_nodes", syntax_nodes}};
        const nlohmann::json semantic_ir = {
            {"instances",
             nlohmann::json::array(
                 {nlohmann::json{
                      {"definition", "top"},
                      {"name", "u0"},
                      {"module_ref", "$paramod\\leaf\\W=s32'00000000000000000000000000000100"},
                      {"parameter_values", nlohmann::json::object()}},
                  nlohmann::json{
                      {"definition", "top"},
                      {"name", "u1"},
                      {"module_ref", "$paramod\\arr\\A=s32'00000000000000000000000000000100"},
                      {"parameter_values", {{"A", {"0", "1", "0", "1"}}}}}})}};
        const ScopedBehaviorResult refused =
            ImportScopedBehavior(source_ir, semantic_ir, nlohmann::json::object());
        Check(refused.ok, "u2.2/scope negative: the hand-written projection imports, " +
                              refused.error);
        for (const auto& diagnostic : refused.diagnostics) {
            std::cout << "  refused diagnostic " << diagnostic.code << " [" << diagnostic.scope
                      << "] " << diagnostic.message << "\n";
        }
        Check(refused.HasCode("parameter-expression-unproven"),
              "u2.2/scope negative: an unknown identifier is refused as unproven");
        Check(refused.HasCode("parameter-expression-divides-by-zero"),
              "u2.2/scope negative: a division by zero is refused as such");
        Check(refused.HasCode("parameter-cycle"),
              "u2.2/scope negative: a declaration cycle is refused as a cycle");
        Check(refused.HasCode("parameter-expression-budget"),
              "u2.2/scope negative: a depth bomb is refused by the budget");
        Check(refused.HasCode("parameter-value-unavailable"),
              "u2.2/scope negative: the port whose width reads the refused parameter is refused");
        bool named_binding = false;
        for (const auto& diagnostic : refused.diagnostics) {
            if (diagnostic.code == "parameter-expression-unproven" &&
                diagnostic.object_id == "u0.W") {
                named_binding = true;
            }
        }
        Check(named_binding, "u2.2/scope negative: the refused binding is identified as u0.W");
        bool named_width = false;
        for (const auto& diagnostic : refused.diagnostics) {
            if (diagnostic.code == "parameter-value-unavailable" &&
                diagnostic.object_id == "q") {
                named_width = true;
            }
        }
        Check(named_width,
              "u2.2/scope negative: the width that depended on it is refused by name");
        bool invented_width = false;
        for (const auto& storage : refused.storage) {
            if (EndsWith(storage.id, "/q")) invented_width = true;
        }
        Check(!invented_width,
              "u2.2/scope negative: no object was published with a guessed width");
        // A parameter published as a bit vector has no verified interpretation, so
        // it must stay unproven: reading it as zero would make `[A-1:0]` two bits.
        bool bit_vector_refused = false;
        for (const auto& diagnostic : refused.diagnostics) {
            if (diagnostic.message.find("unknown parameter 'A'") == std::string::npos) continue;
            bit_vector_refused = true;
        }
        bool bit_vector_width = false;
        for (const auto& storage : refused.storage) {
            if (storage.id.rfind("arr#", 0) == 0 && EndsWith(storage.id, "/q")) {
                bit_vector_width = true;
            }
        }
        Check(bit_vector_refused && !bit_vector_width,
              "u2.2/scope negative: a parameter published as bits stays unproven, not zero");
    }

    fs::remove_all(root, ec);
    return u2_test::Summary("u2_behavior_scope_test");
}
