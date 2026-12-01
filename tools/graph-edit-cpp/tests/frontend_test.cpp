#include "graph_edit/engine.h"
#include "graph_edit/frontend.h"
#include "graph_edit/identity.h"
#include "graph_edit/project.h"
#include "graph_edit/session_store.h"
#include "source_map.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <chrono>

namespace fs = std::filesystem;
using sigflow::graph_edit::BuildFrontendArtifacts;
using sigflow::graph_edit::FreezeProject;
using sigflow::graph_edit::GraphEditEngine;
using sigflow::graph_edit::ProjectSnapshot;
using sigflow::graph_edit::SessionRequest;

namespace {
int failures = 0;
int passes = 0;
void Check(bool condition, const std::string& name, const std::string& detail = {}) {
    std::cout << (condition ? "[PASS] " : "[FAIL] ") << name;
    if (!condition && !detail.empty()) std::cout << ": " << detail;
    std::cout << '\n';
    if (!condition) ++failures;
    else ++passes;
}

bool Write(const fs::path& path, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(file);
}

std::string Read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

fs::path MakeProject(const fs::path& root, bool with_bom = true) {
    std::string top = "// 源码注释，需无损保留\r\n"
        "module top(input [3:0] a, input signed [3:0] fx, output [3:0] y);\r\n"
        "  leaf #(.W(4)) u_leaf (.a(a), .fx(fx), .y(y));\r\n"
        "endmodule\r\n";
    if (with_bom) top.insert(0, "\xef\xbb\xbf");
    const std::string leaf =
        "`include \"defs.vh\"\n"
        "module leaf #(parameter W = (`WIDTH / 2)) (input signed [W-1:0] a, input signed [3:0] fx, output reg [W-1:0] y);\n"
        "  function integer passthrough; input integer value; begin passthrough = value; end endfunction\n"
        "  localparam integer FUNCTION_VALUE = passthrough(W);\n"
        "  wire [W-1:0] copy; wire [5:0] widened; wire [W-1:0] sum;\n"
        "  wire [2*W-1:0] doubled; genvar i;\n"
        "  assign widened = fx;\n"
        "  assign sum = a + 1'b1;\n"
        "  assign doubled = {a, a};\n"
        "  generate for (i = 0; i < W; i = i + 1) begin : gen_copy\n"
        "    assign copy[i] = a[i];\n"
        "  end endgenerate\n"
        "  always_comb begin\n"
        "    y = a;\n"
        "  end\n"
        "endmodule\n";
    if (!Write(root / "rtl/top.v", top) || !Write(root / "rtl/leaf.sv", leaf) ||
        !Write(root / "inc/defs.vh", "`define WIDTH 4\n")) return {};
    const auto config = root / "project.json";
    const auto body = std::string("{\n") +
        "  \"schema\": \"sigflow.sgraph-project/1\",\n" +
        "  \"files\": [\"rtl/top.v\", \"rtl/leaf.sv\"],\n" +
        "  \"top\": \"top\",\n" +
        "  \"language\": \"systemverilog\",\n" +
        "  \"device\": \"generic\",\n" +
        "  \"libraries\": [\"builtin:yosys\"],\n" +
        "  \"primitives\": [\"builtin:generic\"],\n" +
        "  \"includes\": [\"inc\"],\n" +
        "  \"defines\": [\"BUILD_FLAG=1\"],\n" +
        "  \"params\": {},\n" +
        "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n" +
        "}\n";
    return Write(config, body) ? config : fs::path{};
}

bool HasDiagnostic(const nlohmann::json& diagnostics, const std::string& code) {
    for (const auto& item : diagnostics)
        if (item.value("code", std::string{}) == code) return true;
    return false;
}

bool HasAstKind(const nlohmann::json& nodes, const std::string& kind) {
    for (const auto& item : nodes)
        if (item.value("kind", std::string{}) == kind) return true;
    return false;
}
}  // namespace

int main() {
    std::cout.setf(std::ios::unitbuf);
    const auto root = fs::temp_directory_path() / "sigflow-u1-frontend-test";
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto config = MakeProject(root);
    Check(!config.empty(), "fixture-created");
    if (config.empty()) return 1;

    const auto legacy = root / "legacy";
    Check(Write(legacy / "session.json", "{\"schema\":\"sigflow.sgraph-session/1\"}") &&
          Write(legacy / "transactions/first/journal.json", "first-journal") &&
          Write(legacy / "transactions/second/journal.json", "second-journal"),
          "legacy-transaction-fixture-created");
    sigflow::graph_edit::LegacyImport imported;
    const bool import_ok = sigflow::graph_edit::ImportLegacySession(
        legacy.string(), (root / "import-target").string(), &imported);
    const auto import_root = fs::path(imported.record_path).parent_path() / "files" / "transactions";
    Check(import_ok && Read(import_root / "first/journal.json") == "first-journal" &&
          Read(import_root / "second/journal.json") == "second-journal" &&
          Read(legacy / "transactions/first/journal.json") == "first-journal",
          "legacy-import-retains-distinct-transaction-journals", imported.reason);
    sigflow::graph_edit::StoredSession revision_fixture;
    revision_fixture.snapshot_id = "snapshot";
    revision_fixture.base_version = "base";
    revision_fixture.draft_id = "draft";
    revision_fixture.ops = nlohmann::json::array({{{"kind", "example"}}});
    const auto revision_work = (root / "revision-store").string();
    std::string revision_error, revision_hash, layout_hash;
    const bool revision_saved = sigflow::graph_edit::StoreSessionRevision(
        revision_work, revision_fixture, &revision_hash, &revision_error);
    revision_fixture.layout = {{"x", 19}, {"y", 42}};
    const bool layout_saved = sigflow::graph_edit::StoreSessionRevision(
        revision_work, revision_fixture, &layout_hash, &revision_error);
    Check(revision_saved && layout_saved && revision_hash == layout_hash,
          "revision-hash-excludes-layout", revision_error);
    nlohmann::json loaded_revision;
    Check(sigflow::graph_edit::LoadSessionRevision(revision_work, revision_hash,
                                                   &loaded_revision, &revision_error) &&
          loaded_revision.value("snapshot_id", std::string{}) == "snapshot",
          "immutable-revision-round-trip", revision_error);
    Check(sigflow::graph_edit::SaveStoredSession(revision_work, revision_fixture, &revision_error),
          "session-publishes-bound-immutable-revision", revision_error);
    const auto revision_path = fs::path(revision_work) / "cpp-engine/revisions" / (revision_hash + ".json");
    Check(Write(revision_path, "corrupted"), "immutable-revision-tamper-fixture");
    sigflow::graph_edit::StoredSession corrupt_session;
    bool present = false;
    Check(!sigflow::graph_edit::LoadStoredSession(revision_work, &corrupt_session, &present, &revision_error) &&
          !sigflow::graph_edit::StoreSessionRevision(revision_work, revision_fixture, nullptr, &revision_error) &&
          Read(revision_path) == "corrupted", "corrupt-revision-rejected-and-preserved");
    const auto current_session_path = fs::path(revision_work) / "cpp-engine/session.json";
    const auto corrupt_current = Read(current_session_path);
    auto altered_session = revision_fixture;
    altered_session.revision++;
    Check(!sigflow::graph_edit::SaveStoredSession(revision_work, altered_session, &revision_error) &&
          Read(current_session_path) == corrupt_current && Read(revision_path) == "corrupted",
          "corrupt-current-session-cannot-be-overwritten");

    ProjectSnapshot snapshot;
    std::string error;
    Check(FreezeProject(config.string(), &snapshot, &error), "project-freeze", error);
    if (snapshot.id.empty()) return 1;
    const auto original_id = snapshot.id;
    Check(snapshot.files_order == std::vector<std::string>({"rtl/top.v", "rtl/leaf.sv"}),
          "source-order-frozen");
    Check(snapshot.includes.size() == 1 && snapshot.include_map.size() == 1,
          "include-content-and-resolution-frozen");
    Check(snapshot.libraries == std::vector<std::string>({"builtin:yosys"}) &&
          snapshot.primitives == std::vector<std::string>({"builtin:generic"}) &&
          snapshot.tool_versions.count("yosys_source") == 1,
          "library-primitive-and-tool-versions-frozen");

    auto frontend = BuildFrontendArtifacts(snapshot);
    Check(frontend.ok, "embedded-project-frontend", frontend.error);
    if (!frontend.ok) {
        std::cout << frontend.diagnostics.dump(2) << '\n';
        return failures ? 1 : 1;
    }
    Check(frontend.source_ir.value("schema", std::string{}) == "sigflow.source-ir/1" &&
          frontend.semantic_ir.value("schema", std::string{}) == "sigflow.semantic-ir/1",
          "versioned-source-and-semantic-ir");
    Check(frontend.source_ir.value("files", nlohmann::json::array()).size() == 2 &&
          frontend.source_ir.value("includes", nlohmann::json::array()).size() == 1,
          "all-source-and-include-buffers-imported");
    const auto files = frontend.source_ir.value("files", nlohmann::json::array());
    bool bom_roundtrip = false, crlf_recorded = false, comments_retained = false, full_token_coverage = true;
    for (const auto& file : files) {
        if (file.value("path", std::string{}) == "rtl/top.v") {
            bom_roundtrip = file.value("bom_bytes", 0) == 3 &&
                            file.value("encoding", std::string{}) == "utf-8";
            crlf_recorded = file.value("newline", std::string{}) == "crlf";
            for (const auto& token : file.value("tokens", nlohmann::json::array()))
                comments_retained = comments_retained || token.value("kind", "") == "line_comment";
        }
        full_token_coverage = full_token_coverage && file.value("lossless", false);
    }
    Check(bom_roundtrip && crlf_recorded && comments_retained && full_token_coverage,
          "source-ir-preserves-bom-eol-comments-and-byte-coverage");
    Check(frontend.source_ir.value("include_edges", nlohmann::json::array()).size() == 1,
          "include-origin-edge-present");
    bool macro_bound = false;
    for (const auto& item : frontend.source_ir.value("macro_expansions", nlohmann::json::array()))
        if (item.value("name", std::string{}) == "WIDTH" &&
            item.value("resolution", std::string{}).find("candidate_unique") == 0 &&
            !item.value("definition_candidates", nlohmann::json::array()).empty()) macro_bound = true;
    Check(macro_bound, "macro-spelling-expansion-origin-separated");

    const auto syntax_nodes = frontend.source_ir.value("syntax_nodes", nlohmann::json::array());
    Check(HasAstKind(syntax_nodes, "AST_MODULE") && HasAstKind(syntax_nodes, "AST_ALWAYS"),
          "source-project-ast-imports-modules-and-procedures");
    Check(HasAstKind(syntax_nodes, "AST_FUNCTION") && HasAstKind(syntax_nodes, "AST_GENFOR") &&
          frontend.semantic_ir.value("generate_constructs", nlohmann::json::array()).size() > 0,
          "constant-function-and-static-generate-are-preserved");
    Check(HasAstKind(syntax_nodes, "AST_ADD") && HasAstKind(syntax_nodes, "AST_CONCAT") &&
          (HasAstKind(syntax_nodes, "AST_PARTSELECT") || HasAstKind(syntax_nodes, "AST_RANGE")),
          "expression-operator-selection-and-concatenation-imported");
    bool typed_range = false;
    bool parameter_range_not_guessed = false;
    for (const auto& node : syntax_nodes)
    {
        typed_range = typed_range || (node.value("kind", std::string{}) == "AST_WIRE" &&
            node.contains("range") && node.contains("signed"));
        parameter_range_not_guessed = parameter_range_not_guessed ||
            (node.value("kind", std::string{}) == "AST_WIRE" &&
             node.value("name", std::string{}) == "a" &&
             node.value("range_status", std::string{}) == "parameterized_unresolved" &&
             !node.contains("width"));
    }
    Check(typed_range, "ast-import-carries-range-and-signedness");
    Check(parameter_range_not_guessed, "parameterized-range-is-not-falsely-assigned-one-bit-width");
    Check(frontend.semantic_ir.value("definitions", nlohmann::json::array()).size() >= 2 &&
          frontend.semantic_ir.value("instances", nlohmann::json::array()).size() >= 1 &&
          frontend.semantic_ir.value("hierarchy_paths", nlohmann::json::array()).size() >= 2,
          "definition-instance-specialization-and-hierarchy-imported");
    bool named_bindings = false;
    for (const auto& instance : frontend.semantic_ir.value("instances", nlohmann::json::array())) {
        const auto bindings = instance.value("port_bindings", nlohmann::json::object());
        if (instance.value("definition", std::string{}) == "top" &&
            instance.value("name", std::string{}) == "u_leaf" &&
            instance.value("module_ref", std::string{}) != "leaf" &&
            bindings.is_object() && bindings.contains("a") && bindings.contains("y"))
            named_bindings = true;
    }
    Check(named_bindings, "named-instance-port-bindings-preserved");
    bool sign_extension = false;
    for (const auto& conversion : frontend.semantic_ir.value("implicit_conversions", nlohmann::json::array()))
        sign_extension = sign_extension || (conversion.value("kind", std::string{}) == "sign_extend" &&
            conversion.value("from_width", 0) == 4 && conversion.value("to_width", 0) == 6);
    Check(sign_extension, "implicit-assignment-width-conversion-is-explicit",
          frontend.semantic_ir.value("implicit_conversions", nlohmann::json::array()).dump());
    bool top_port_contract = false;
    for (const auto& definition : frontend.semantic_ir.value("definitions", nlohmann::json::array())) {
        if (definition.value("name", std::string{}) != "top") continue;
        bool a_ok = false, y_ok = false;
        for (const auto& port : definition.value("ports", nlohmann::json::array())) {
            a_ok = a_ok || (port.value("name", std::string{}) == "a" &&
                port.value("direction", std::string{}) == "input" &&
                port.value("width", size_t{0}) == 4);
            y_ok = y_ok || (port.value("name", std::string{}) == "y" &&
                port.value("direction", std::string{}) == "output" &&
                port.value("width", size_t{0}) == 4);
        }
        top_port_contract = a_ok && y_ok;
    }
    Check(top_port_contract, "independent-top-port-width-and-direction-reference");

    // Configuration-only changes invalidate the immutable project snapshot.
    const auto changed_config = root / "project-changed.json";
    auto config_text = Read(config);
    const auto at = config_text.find("builtin:generic");
    config_text.replace(at, std::string("builtin:generic").size(), "builtin:yosys");
    Check(Write(changed_config, config_text), "changed-config-written");
    ProjectSnapshot changed_snapshot;
    error.clear();
    Check(FreezeProject(changed_config.string(), &changed_snapshot, &error) &&
          changed_snapshot.id != original_id, "library-profile-invalidates-snapshot", error);
    auto macro_config_text = Read(config);
    const auto macro_at = macro_config_text.find("BUILD_FLAG=1");
    if (macro_at != std::string::npos) macro_config_text.replace(macro_at, 12, "BUILD_FLAG=2");
    const auto changed_macro_config = root / "project-macro-changed.json";
    Check(Write(changed_macro_config, macro_config_text), "changed-macro-config-written");
    ProjectSnapshot changed_macro_snapshot;
    error.clear();
    Check(FreezeProject(changed_macro_config.string(), &changed_macro_snapshot, &error) &&
          changed_macro_snapshot.id != original_id, "macro-config-invalidates-snapshot", error);
    const auto include_path = root / "inc/defs.vh";
    const auto original_include = Read(include_path);
    Check(Write(include_path, "`define WIDTH 5\n"), "changed-include-written");
    ProjectSnapshot changed_include_snapshot;
    error.clear();
    Check(FreezeProject(config.string(), &changed_include_snapshot, &error) &&
          changed_include_snapshot.id != original_id, "include-content-invalidates-snapshot", error);
    Check(Write(include_path, original_include), "include-content-restored");
    const auto shadow_dir = root / "inc-shadow";
    Check(Write(shadow_dir / "defs.vh", "`define WIDTH 8\n"), "shadow-include-written");
    auto order_one_text = Read(config);
    const auto include_list_at = order_one_text.find("\"includes\": [\"inc\"]");
    if (include_list_at != std::string::npos)
        order_one_text.replace(include_list_at, std::string("\"includes\": [\"inc\"]").size(),
                               "\"includes\": [\"inc-shadow\", \"inc\"]");
    auto order_two_text = Read(config);
    const auto include_list_two_at = order_two_text.find("\"includes\": [\"inc\"]");
    if (include_list_two_at != std::string::npos)
        order_two_text.replace(include_list_two_at, std::string("\"includes\": [\"inc\"]").size(),
                               "\"includes\": [\"inc\", \"inc-shadow\"]");
    const auto order_one_config = root / "project-include-order-one.json";
    const auto order_two_config = root / "project-include-order-two.json";
    Check(Write(order_one_config, order_one_text) && Write(order_two_config, order_two_text),
          "include-order-configs-written");
    ProjectSnapshot order_one_snapshot, order_two_snapshot;
    error.clear();
    const bool order_one_frozen = FreezeProject(order_one_config.string(), &order_one_snapshot, &error);
    error.clear();
    const bool order_two_frozen = FreezeProject(order_two_config.string(), &order_two_snapshot, &error);
    Check(order_one_frozen && order_two_frozen && order_one_snapshot.id != order_two_snapshot.id &&
          order_one_snapshot.include_map.front().at(2) == "inc-shadow/defs.vh" &&
          order_two_snapshot.include_map.front().at(2) == "inc/defs.vh",
          "include-search-order-is-frozen-and-invalidates-snapshot");

    // Cancellation is reported as a structured diagnostic before parsing.
    auto cancelled = BuildFrontendArtifacts(snapshot, [] { return true; });
    Check(!cancelled.ok && HasDiagnostic(cancelled.diagnostics, "CANCELLED"),
          "cancellation-is-structured-and-does-not-publish");
    auto timed_out = BuildFrontendArtifacts(snapshot, [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        return false;
    }, std::chrono::milliseconds(1));
    Check(!timed_out.ok && HasDiagnostic(timed_out.diagnostics, "TIMEOUT"),
          "timeout-is-structured-and-does-not-publish");

    // A syntax failure must not alter frozen source bytes or be mistaken for a
    // clean/empty design.
    const auto bad_root = root / "bad";
    const auto bad_config = MakeProject(bad_root, false);
    auto bad_source = Read(bad_root / "rtl/top.v");
    const auto assign_at = bad_source.find("leaf #");
    bad_source.replace(assign_at, 4, "???");
    Check(Write(bad_root / "rtl/top.v", bad_source), "invalid-source-written");
    ProjectSnapshot bad_snapshot;
    error.clear();
    Check(FreezeProject(bad_config.string(), &bad_snapshot, &error), "invalid-project-freezes-bytes", error);
    const auto frozen_bad_bytes = bad_snapshot.files.front().contents;
    auto bad_result = BuildFrontendArtifacts(bad_snapshot);
    Check(!bad_result.ok && !bad_snapshot.files.front().contents.empty() &&
          bad_snapshot.files.front().contents == frozen_bad_bytes,
          "parse-error-keeps-exact-frozen-buffer",
          bad_result.error + " | diagnostics=" + bad_result.diagnostics.dump());
    bool syntax_location = false;
    for (const auto& item : bad_result.diagnostics)
        syntax_location = syntax_location || (item.value("code", std::string{}) == "RTL_SYNTAX_ERROR" &&
            item.value("file", std::string{}).find("rtl/top.v") != std::string::npos &&
            item.value("line", size_t{0}) == 3);
    Check(syntax_location, "syntax-diagnostic-has-file-and-line");

    const auto missing_include_root = root / "missing-include";
    const auto missing_include_config = MakeProject(missing_include_root, false);
    auto include_source = Read(missing_include_root / "rtl/leaf.sv");
    const auto include_at = include_source.find("defs.vh");
    if (include_at != std::string::npos)
        include_source.replace(include_at, std::string("defs.vh").size(), "absent.vh");
    Check(Write(missing_include_root / "rtl/leaf.sv", include_source), "missing-include-fixture-written");
    GraphEditEngine missing_include_engine;
    SessionRequest missing_include_request;
    missing_include_request.project_config_path = missing_include_config.string();
    missing_include_request.work_directory = (missing_include_root / "session").string();
    const auto missing_include_session = missing_include_engine.CreateSession(missing_include_request);
    const auto missing_include_result = missing_include_engine.Open(
        missing_include_session.payload.get<sigflow::graph_edit::SessionHandle>());
    Check(!missing_include_result.ok &&
          HasDiagnostic(missing_include_result.error.details.value("diagnostics", nlohmann::json::array()),
                        "RTL_INCLUDE_NOT_FOUND"),
          "missing-include-is-structured");

    const auto unknown_root = root / "unknown-module";
    const auto unknown_config = MakeProject(unknown_root, false);
    auto unknown_source = Read(unknown_root / "rtl/top.v");
    const auto leaf_type_at = unknown_source.find("leaf #(.W(4))");
    if (leaf_type_at != std::string::npos) unknown_source.replace(leaf_type_at, 4, "ghost");
    Check(Write(unknown_root / "rtl/top.v", unknown_source), "unknown-module-fixture-written");
    ProjectSnapshot unknown_snapshot;
    error.clear();
    const bool unknown_frozen = FreezeProject(unknown_config.string(), &unknown_snapshot, &error);
    auto unknown_result = unknown_frozen ? BuildFrontendArtifacts(unknown_snapshot) :
        sigflow::graph_edit::FrontendArtifacts{};
    Check(unknown_frozen && !unknown_result.ok &&
          HasDiagnostic(unknown_result.diagnostics, "RTL_MODULE_NOT_FOUND"),
          "unknown-module-is-structured", unknown_frozen ? unknown_result.error : error);

    const auto recursive_root = root / "recursive-hierarchy";
    const auto recursive_config = MakeProject(recursive_root, false);
    const std::string recursive_leaf =
        "module leaf #(parameter W = 4) (input [W-1:0] a, output [W-1:0] y);\n"
        "  top u_top (.a(a), .y(y));\n"
        "endmodule\n";
    Check(Write(recursive_root / "rtl/leaf.sv", recursive_leaf), "recursive-fixture-written");
    ProjectSnapshot recursive_snapshot;
    error.clear();
    const bool recursive_frozen = FreezeProject(recursive_config.string(), &recursive_snapshot, &error);
    auto recursive_result = recursive_frozen ? BuildFrontendArtifacts(recursive_snapshot) :
        sigflow::graph_edit::FrontendArtifacts{};
    Check(recursive_frozen && !recursive_result.ok &&
          HasDiagnostic(recursive_result.diagnostics, "RTL_RECURSIVE_HIERARCHY"),
          "recursive-hierarchy-is-structured", recursive_frozen ? recursive_result.error : error);

    // Reopening a live session on invalid source keeps its previously published
    // graph/revision intact (no stale/partial IR can replace it).
    GraphEditEngine engine;
    SessionRequest request;
    request.project_config_path = config.string();
    request.work_directory = (root / "session").string();
    const auto created = engine.CreateSession(request);
    Check(created.ok, "session-created", created.error.message);
    if (created.ok) {
        auto handle = created.payload.get<sigflow::graph_edit::SessionHandle>();
        const auto opened = engine.Open(handle);
        Check(opened.ok, "session-open-with-ir-artifacts", opened.error.message);
        if (opened.ok) {
            bool bom_origin_offset = false;
            std::string bom_origin_debug;
            const auto graph = opened.payload.value("graph", nlohmann::json::object());
            const auto source_with_bom = Read(root / "rtl/top.v");
            const auto expected_module_offset = source_with_bom.find("module top");
            for (const auto& definition : graph.value("defs", nlohmann::json::array())) {
                if (definition.value("name", std::string{}) != "top") continue;
                const auto origin = definition.value("origin", nlohmann::json::object());
                bom_origin_debug = origin.dump();
                bom_origin_offset = origin.value("file", std::string{}) == "rtl/top.v" &&
                    expected_module_offset != std::string::npos &&
                    origin.value("start", size_t{0}) == expected_module_offset;
            }
            Check(bom_origin_offset, "netlist-origin-offset-points-past-preserved-bom", bom_origin_debug);
            const auto timeout_open = engine.OpenWithTimeout(handle, std::chrono::milliseconds(1));
            const auto timeout_state = engine.State(handle);
            Check(!timeout_open.ok &&
                  HasDiagnostic(timeout_open.error.details.value("diagnostics", nlohmann::json::array()), "TIMEOUT") &&
                  timeout_state.ok && timeout_state.payload.value("graph_stale", false),
                  "session-timeout-is-structured-and-marks-old-graph-stale",
                  timeout_open.error.details.dump());
            sigflow::graph_edit::CancellationToken cancelled_open_token;
            cancelled_open_token.Cancel();
            const auto cancelled_open = engine.Open(handle, &cancelled_open_token);
            Check(!cancelled_open.ok &&
                  HasDiagnostic(cancelled_open.error.details.value("diagnostics", nlohmann::json::array()), "CANCELLED") &&
                  cancelled_open.error.details.value("graph_stale", false),
                  "session-cancellation-is-structured");
            const auto refreshed = engine.Open(handle);
            const auto refreshed_state = engine.State(handle);
            Check(refreshed.ok && refreshed_state.ok &&
                  !refreshed_state.payload.value("graph_stale", true),
                  "successful-reopen-clears-stale-marker");
            const auto initial_state = engine.State(handle);
            const auto original_snapshot = initial_state.payload.value("snapshot", nlohmann::json::object()).value("id", std::string{});
            const auto original_revision = initial_state.payload.value("revision", uint64_t{0});
            const auto valid_config_copy = root / "project-valid-copy.json";
            auto valid_text = Read(config);
            Check(Write(valid_config_copy, valid_text), "valid-config-copy-written");
            // The handle is pinned to a config path, so update that path after
            // the valid open; this simulates a broken editor buffer/config.
            Check(Write(config, valid_text), "config-restored-before-reopen");
            const auto top_path = root / "rtl/top.v";
            const auto valid_top = Read(top_path);
            auto invalid_top = valid_top;
            const auto syntax_at = invalid_top.find("leaf #");
            if (syntax_at != std::string::npos) invalid_top.replace(syntax_at, 4, "???");
            Check(Write(top_path, invalid_top), "invalid-session-buffer-written");
            const auto syntax_refused = engine.Open(handle);
            const auto after_syntax_state = engine.State(handle);
            Check(!syntax_refused.ok && after_syntax_state.ok &&
                  after_syntax_state.payload.value("snapshot", nlohmann::json::object()).value("id", std::string{}) == original_snapshot &&
                  after_syntax_state.payload.value("revision", uint64_t{0}) == original_revision &&
                  after_syntax_state.payload.value("graph_stale", false) &&
                  Read(top_path) == invalid_top,
                  "syntax-error-keeps-buffer-and-previous-graph");
            Check(HasDiagnostic(syntax_refused.error.details.value("diagnostics", nlohmann::json::array()),
                                "RTL_SYNTAX_ERROR") &&
                  syntax_refused.error.details.value("previous_revision_preserved", false) &&
                  syntax_refused.error.details.value("source_buffer_preserved", false) &&
                  syntax_refused.error.details.value("graph_stale", false),
                  "syntax-error-reopen-has-structured-diagnostic");
            Check(Write(top_path, valid_top), "valid-source-restored-after-syntax-test");
            auto invalid_text = valid_text;
            const auto pos = invalid_text.find("rtl/top.v");
            if (pos != std::string::npos) invalid_text.replace(pos, std::string("rtl/top.v").size(), "missing.v");
            Check(Write(config, invalid_text), "config-invalidated-for-reopen");
            const auto refused = engine.Open(handle);
            const auto after_state = engine.State(handle);
            Check(!refused.ok && after_state.ok &&
                  after_state.payload.value("snapshot", nlohmann::json::object()).value("id", std::string{}) == original_snapshot &&
                  after_state.payload.value("revision", uint64_t{0}) == original_revision,
                  "failed-reopen-preserves-current-graph-and-revision");
            Check(HasDiagnostic(refused.error.details.value("diagnostics", nlohmann::json::array()),
                                "PROJECT_SOURCE_NOT_FOUND") &&
                  refused.error.details.value("previous_revision_preserved", false),
                  "failed-reopen-reports-structured-source-error");
            Write(config, valid_text);
            Check(engine.Open(handle).ok, "refresh-before-instance-reference-edit");
            const auto before_delete = engine.State(handle);
            const auto graph_for_delete = before_delete.payload.value("graph", nlohmann::json::object());
            const auto graph_instances = graph_for_delete.value("instances", nlohmann::json::array());
            if (!graph_instances.empty()) {
                const auto instance = graph_instances.front();
                const auto issued = engine.ReferenceInstance(handle,
                    instance.value("id", std::string{}), before_delete.revision);
                Check(issued.ok, "instance-reference-issued-from-current-session", issued.error.message);
                const auto ref = issued.payload.at("object_ref").get<sigflow::graph_edit::ObjectRef>();
                auto old_revision = before_delete.revision;
                old_revision.snapshot_id = "other-snapshot";
                Check(!engine.ReferenceInstance(handle, ref.stable_id, old_revision).ok,
                      "instance-reference-issuance-rejects-stale-snapshot");
                nlohmann::json edit = {{"kind", "delete_instance"},
                    {"args", {{"instance", ref.stable_id}}}, {"object_ref", ref}};
                auto wrong = edit;
                wrong["object_ref"]["expected_old_value_digest"] = "wrong";
                const auto rejected = engine.Apply(handle, wrong, before_delete.revision);
                Check(!rejected.ok && rejected.error.code == sigflow::graph_edit::ErrorCode::stale_revision &&
                      engine.State(handle).revision.draft_revision == before_delete.revision.draft_revision,
                      "instance-reference-wrong-old-value-refused-without-mutation");
                const auto applied = engine.Apply(handle, edit, before_delete.revision);
                Check(applied.ok, "instance-reference-authorizes-matching-delete", applied.error.message);
                const auto replay = engine.Apply(handle, edit, applied.revision);
                Check(!replay.ok && replay.error.code == sigflow::graph_edit::ErrorCode::stale_revision,
                      "instance-reference-cannot-be-replayed-after-edit");
                Check(!engine.ReferenceInstance(handle, ref.stable_id, applied.revision).ok,
                      "deleted-instance-cannot-be-referenced");
                const auto state_before_failed_undo = engine.State(handle);
                const auto session_file = root / "session/cpp-engine/session.json";
                const auto valid_session = Read(session_file);
                Check(Write(session_file, "corrupt-session"), "session-corruption-fixture-written");
                const auto refused_undo = engine.Undo(handle, applied.revision);
                const auto state_after_failed_undo = engine.State(handle);
                Check(!refused_undo.ok &&
                      refused_undo.error.code == sigflow::graph_edit::ErrorCode::io_error &&
                      state_after_failed_undo.revision.draft_revision == state_before_failed_undo.revision.draft_revision &&
                      state_after_failed_undo.payload.at("graph") == state_before_failed_undo.payload.at("graph") &&
                      Read(session_file) == "corrupt-session",
                      "failed-persistence-keeps-draft-and-corrupt-session");
                Check(Write(session_file, valid_session), "session-restored-after-failure-test");
            } else Check(false, "instance-reference-fixture-has-instance");
        }
        engine.CloseSession(handle);
    }
    fs::remove_all(root, ec);
    std::cout << "fixture_snapshot_id: " << original_id << '\n';
    std::cout << "U1 frontend test: " << (failures == 0 ? "PASS" : "FAIL")
              << " (" << passes << " check(s), " << failures << " failure(s))\n";
    return failures == 0 ? 0 : 1;
}
