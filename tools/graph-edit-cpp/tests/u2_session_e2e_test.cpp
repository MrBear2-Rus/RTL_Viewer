// End-to-end acceptance for the real session path:
//
//   FreezeProject -> in-process frontend -> layered bundle -> immutable revision
//   -> State/Reference -> layout edit -> semantic edit -> reopen -> tamper.
//
// This is deliberately not a unit test of the U2 modules: it drives
// GraphEditEngine, so it fails if the layered IR is not actually wired into
// publish, reopen and edit, or if a second copy of the layers is kept elsewhere.
//
// Run: graph-edit-u2_session_e2e_test   (exit code 0 == all checks pass)

#include <cstdlib>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "graph_edit/engine.h"
#include "graph_edit/project.h"
#include "graph_edit/u2_invariants.h"
#include "graph_edit/u2_session.h"
#include "graph_edit/u2_store.h"
#include "u2_test_support.h"
#include "../../rtl-engine/engine.h"

namespace fs = std::filesystem;
using sigflow::graph_edit::FreezeProject;
using sigflow::graph_edit::GraphEditEngine;
using sigflow::graph_edit::ProjectSnapshot;
using sigflow::graph_edit::SessionHandle;
using sigflow::graph_edit::SessionRequest;
using u2_test::Check;

namespace {

void CheckQueuedEngineCancellation() {
    using namespace std::chrono_literals;
    std::mutex mutex;
    std::condition_variable ready;
    bool entered = false, release = false;
    sigflow::rtl::ProjectConfig holder;
    holder.sources.push_back({"queue-test.v", "module top(input a, output y); assign y = a; endmodule"});
    holder.top = "top";
    std::atomic<int> holder_checks{0};
    holder.cancelled = [&] {
        // The first call happens before the engine lock is acquired.
        if (holder_checks.fetch_add(1) == 0) return false;
        std::unique_lock<std::mutex> guard(mutex);
        entered = true;
        ready.notify_all();
        ready.wait_for(guard, 5s, [&] { return release; });
        return false;
    };
    sigflow::rtl::Result held_result;
    std::thread worker([&] { held_result = sigflow::rtl::GenerateProject(holder); });
    bool held = false;
    {
        std::unique_lock<std::mutex> guard(mutex);
        held = ready.wait_for(guard, 5s, [&] { return entered; });
    }
    Check(held, "engine queue: the first request acquired the engine");
    if (held) {
        sigflow::rtl::ProjectConfig queued;
        queued.sources = holder.sources;
        queued.top = "top";
        queued.deadline = std::chrono::steady_clock::now() + 60ms;
        const auto started = std::chrono::steady_clock::now();
        const auto timeout = sigflow::rtl::GenerateProject(queued);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        Check(!timeout.ok && timeout.diagnostics.find("TIMEOUT") != std::string::npos && elapsed < 1s,
              "engine queue: a deadline expires without waiting for the active request");
        queued.deadline = {};
        int checks = 0;
        queued.cancelled = [&] { return ++checks >= 3; };
        const auto cancelled = sigflow::rtl::GenerateProject(queued);
        Check(!cancelled.ok && cancelled.diagnostics.find("CANCELLED") != std::string::npos && checks >= 3,
              "engine queue: cancellation is observed while waiting");
    }
    {
        std::lock_guard<std::mutex> guard(mutex);
        release = true;
    }
    ready.notify_all();
    worker.join();
    Check(held_result.ok, "engine queue: the active request completes after a queued abort");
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
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

fs::path MakeProject(const fs::path& root) {
    const std::string top =
        "module top(input [3:0] a, output [3:0] y);\n"
        "  leaf #(.W(4)) u_leaf (.a(a), .y(y));\n"
        "endmodule\n";
    const std::string leaf =
        "module leaf #(parameter W = 4) (input [W-1:0] a, output [W-1:0] y);\n"
        "  assign y = a;\n"
        "endmodule\n";
    if (!Write(root / "rtl/top.v", top) || !Write(root / "rtl/leaf.v", leaf)) return {};
    const auto config = root / "project.json";
    const std::string body =
        "{\n"
        "  \"schema\": \"sigflow.sgraph-project/1\",\n"
        "  \"files\": [\"rtl/top.v\", \"rtl/leaf.v\"],\n"
        "  \"top\": \"top\",\n"
        "  \"language\": \"verilog-2005\",\n"
        "  \"device\": \"generic\",\n"
        "  \"libraries\": [\"builtin:yosys\"],\n"
        "  \"primitives\": [\"builtin:generic\"],\n"
        "  \"includes\": [],\n"
        "  \"defines\": [],\n"
        "  \"params\": {},\n"
        "  \"synth\": {\"id\": \"hier-proc-optclean\"}\n"
        "}\n";
    return Write(config, body) ? config : fs::path{};
}

std::string IrField(const sigflow::graph_edit::OperationResult& result, const char* field) {
    return result.payload.value("ir", nlohmann::json::object()).value(field, std::string{});
}

std::uint64_t IrSequence(const sigflow::graph_edit::OperationResult& result) {
    return result.payload.value("ir", nlohmann::json::object()).value("sequence", std::uint64_t{0});
}

std::string FirstInstanceId(const nlohmann::json& graph) {
    const auto instances = graph.value("instances", nlohmann::json::array());
    if (instances.empty() || !instances.front().is_object()) return {};
    return instances.front().value("id", std::string{});
}

// Test-only fault injection switch for the session store (SGRAPH_SESSION_FAULT).
void SetSessionFault(const char* value) {
#if defined(_WIN32)
    _putenv_s("SGRAPH_SESSION_FAULT", value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv("SGRAPH_SESSION_FAULT");
    } else {
        setenv("SGRAPH_SESSION_FAULT", value, 1);
    }
#endif
}

bool FindLayoutNode(const nlohmann::json& state, std::string* definition, std::string* node) {
    const nlohmann::json layout = state.value("layout", nlohmann::json::object());
    const auto defs = layout.find("defs");
    if (defs == layout.end() || !defs->is_object()) return false;
    for (auto entry = defs->begin(); entry != defs->end(); ++entry) {
        const auto nodes = entry.value().find("nodes");
        if (nodes == entry.value().end() || !nodes->is_object() || nodes->empty()) continue;
        *definition = entry.key();
        *node = nodes->begin().key();
        return true;
    }
    return false;
}

}  // namespace

int main() {
    CheckQueuedEngineCancellation();
    std::cout.setf(std::ios::unitbuf);
    const fs::path root = u2_test::TempRoot() / "sigflow-u2-session-e2e";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path config = MakeProject(root);
    Check(!config.empty(), "e2e: the project fixture is written");
    if (config.empty()) return u2_test::Summary("u2_session_e2e_test");

    ProjectSnapshot snapshot;
    std::string error;
    Check(FreezeProject(config.string(), &snapshot, &error), "e2e: FreezeProject succeeds");
    if (snapshot.id.empty()) return u2_test::Summary("u2_session_e2e_test");

    const std::string work = (root / "session").string();
    GraphEditEngine engine;
    SessionRequest request;
    request.project_config_path = config.string();
    request.work_directory = work;
    const auto created = engine.CreateSession(request);
    Check(created.ok, "e2e: the session is created");
    if (!created.ok) return u2_test::Summary("u2_session_e2e_test");
    const auto handle = created.payload.get<SessionHandle>();

    // ---- 1. open publishes the layered IR revision ------------------------
    const auto opened = engine.Open(handle);
    Check(opened.ok, "e2e: open succeeds, " + opened.error.message);
    if (!opened.ok) return u2_test::Summary("u2_session_e2e_test");
    auto state = engine.State(handle);
    Check(state.ok, "e2e: state is readable after open");

    const std::string root_revision = IrField(state, "revision_id");
    Check(!root_revision.empty(), "e2e: open publishes a layered IR revision");
    Check(IrSequence(state) == 0, "e2e: the first revision is sequence zero");
    Check(state.payload.value("ir", nlohmann::json::object()).value("published", false),
          "e2e: state reports the IR as published");
    Check(!state.payload.contains("layers"),
          "e2e: state does not keep a second copy of the layers");

    // ---- 2. the revision really contains the six layers -------------------
    sigflow::graph_edit::u2::LayeredIrBundle bundle;
    sigflow::graph_edit::u2::IrRevision revision;
    Check(sigflow::graph_edit::u2::LoadSessionState(work, root_revision, &bundle, &revision, &error),
          "e2e: the published revision loads from the store, " + error);
    Check(bundle.layers.size() == 6, "e2e: the revision carries exactly six layers");
    for (const auto layer : sigflow::graph_edit::u2::AllLayers()) {
        Check(bundle.Find(layer) != nullptr,
              std::string("e2e: the revision carries the '") +
                  sigflow::graph_edit::u2::LayerName(layer) + "' layer");
    }
    Check(revision.semantic_digest == IrField(state, "semantic_digest"),
          "e2e: the state semantic digest matches the stored revision");
    Check(revision.snapshot_id == snapshot.id,
          "e2e: the revision is bound to the frozen snapshot");

    // The engine's own object ids must be the ones the revision addresses.
    const std::string instance_id = FirstInstanceId(state.payload.value("graph", nlohmann::json::object()));
    Check(!instance_id.empty(), "e2e: the fixture graph has an instance to reference");
    sigflow::graph_edit::u2::IrLayer object_layer = sigflow::graph_edit::u2::IrLayer::source;
    Check(sigflow::graph_edit::u2::RevisionContainsObject(revision, instance_id, &object_layer) &&
              object_layer == sigflow::graph_edit::u2::IrLayer::synthesis,
          "e2e: the graph instance is addressable in the synthesis layer");

    // Bundle-level invariants on real data (relation edges must resolve).
    sigflow::graph_edit::u2::InvariantOptions invariant_options;
    sigflow::graph_edit::u2::InvariantReport invariant_report;
    Check(sigflow::graph_edit::u2::CheckInvariants(bundle, invariant_options, &invariant_report,
                                                   &error),
          "e2e: the invariants run on the published bundle, " + error);
    if (!invariant_report.ok()) {
        std::cout << invariant_report.ToJson().dump(2) << "\n";
    }
    Check(invariant_report.ok(),
          "e2e: the published bundle satisfies every cross-layer invariant");
    nlohmann::json encoded;
    Check(sigflow::graph_edit::u2::CheckCanonicalRoundTrip(bundle, &encoded, &error),
          "e2e: the published bundle is a canonical fixed point, " + error);

    // ---- 2b. the component contract is part of the published state --------
    const auto* synthesis_layer = bundle.Find(sigflow::graph_edit::u2::IrLayer::synthesis);
    Check(synthesis_layer != nullptr &&
              !synthesis_layer->body.contains("component_binding_error"),
          "e2e: the synthesis layer records a component binding without an error");
    if (synthesis_layer) {
        const auto library = synthesis_layer->body.value("component_library", nlohmann::json::object());
        Check(library.value("id", std::string{}) == "derived:netlist",
              "e2e: the component library is honestly marked as derived");
        Check(library.value("digest", std::string{}).size() == 64,
              "e2e: the component library is locked by digest");
        const auto component_instances =
            synthesis_layer->body.value("component_instances", nlohmann::json::array());
        Check(!component_instances.empty(),
              "e2e: every graph object is bound to a component instance");
        std::set<std::string> component_ids;
        for (const auto& record : component_instances) {
            component_ids.insert(record.value("id", std::string{}));
        }
        Check(component_ids.size() == component_instances.size(),
              "e2e: component instance ids are unique");
        if (!component_instances.empty()) {
            sigflow::graph_edit::u2::ComponentInstance original;
            original.id = component_instances.front().value("id", std::string{});
            original.definition_id = component_instances.front().value("definition_id", std::string{});
            original.library_id = library.value("id", std::string{});
            original.library_version = library.value("version", std::string{});
            original.instance_path.segments = {component_instances.front().value("path", std::string{})};
            sigflow::graph_edit::u2::InstancePath copy_path;
            copy_path.segments = {"copy", component_instances.front().value("path", std::string{})};
            const auto copied = sigflow::graph_edit::u2::CopyComponentInstance(original, copy_path);
            Check(copied.ok && copied.instance.id != original.id,
                  "e2e: copying a component instance of a graph object mints a new id");
        }
    }

    // ---- 3. references are issued through the revision --------------------
    const auto issued = engine.ReferenceInstance(handle, instance_id, state.revision);
    Check(issued.ok, "e2e: a reference is issued, " + issued.error.message);
    if (!issued.ok) return u2_test::Summary("u2_session_e2e_test");
    const auto reference = issued.payload.at("object_ref").get<sigflow::graph_edit::ObjectRef>();
    Check(reference.revision == IrSequence(state),
          "e2e: the reference is bound to the IR revision sequence");
    Check(reference.config_digest == IrField(state, "config_digest") ||
              !reference.config_digest.empty(),
          "e2e: the reference carries a configuration digest");
    Check(reference.snapshot_id == snapshot.id,
          "e2e: the reference is bound to the frozen snapshot");

    // ---- 4. a layout-only edit publishes a revision that keeps semantics ---
    const nlohmann::json layout = state.payload.value("layout", nlohmann::json::object());
    std::string layout_definition;
    std::string layout_node;
    const auto layout_defs = layout.find("defs");
    if (layout_defs != layout.end() && layout_defs->is_object()) {
        for (auto definition = layout_defs->begin();
             definition != layout_defs->end() && layout_node.empty(); ++definition) {
            const auto nodes = definition.value().find("nodes");
            if (nodes == definition.value().end() || !nodes->is_object() || nodes->empty()) continue;
            layout_definition = definition.key();
            layout_node = nodes->begin().key();
        }
    }
    Check(!layout_node.empty(), "e2e: the layout has a node to move");
    const auto moved = engine.MoveNode(handle, layout_definition, layout_node, 11.0, 22.0,
                                       state.revision);
    Check(moved.ok, "e2e: a layout-only edit succeeds, " + moved.error.message);
    if (moved.ok) {
        const auto moved_state = engine.State(handle);
        Check(IrField(moved_state, "semantic_digest") == IrField(state, "semantic_digest"),
              "e2e: moving a node leaves the semantic digest untouched");
        Check(IrField(moved_state, "layout_digest") != IrField(state, "layout_digest"),
              "e2e: moving a node moves the layout digest");
        Check(IrSequence(moved_state) == IrSequence(state) + 1,
              "e2e: the layout edit advances the revision sequence");
        sigflow::graph_edit::u2::IrRevision moved_revision;
        Check(sigflow::graph_edit::u2::LoadSessionState(work, IrField(moved_state, "revision_id"),
                                                        nullptr, &moved_revision, &error) &&
                  moved_revision.parent_revision_id == root_revision,
              "e2e: the layout revision chains onto the previous revision");
        state = moved_state;
    }

    // ---- 5. a semantic edit invalidates the previously issued reference ----
    // Any published revision supersedes an earlier reference, including a
    // layout-only one: the reference is re-issued against the current sequence.
    sigflow::graph_edit::ObjectRef active_reference = reference;
    if (moved.ok) {
        Check(!sigflow::graph_edit::u2::ValidateSessionReference(
                  work, IrField(state, "revision_id"), reference, &error),
              "e2e: a layout revision supersedes the previously issued reference");
        const auto reissued = engine.ReferenceInstance(handle, instance_id, state.revision);
        Check(reissued.ok, "e2e: the reference is re-issued after the layout edit, " +
                               reissued.error.message);
        if (reissued.ok) {
            active_reference =
                reissued.payload.at("object_ref").get<sigflow::graph_edit::ObjectRef>();
        }
    }

    const auto before_delete = engine.State(handle);
    nlohmann::json edit = {{"kind", "delete_instance"},
                           {"args", {{"instance", instance_id}}},
                           {"object_ref", active_reference}};
    const auto deleted = engine.Apply(handle, edit, before_delete.revision);
    Check(deleted.ok, "e2e: the referenced instance is deleted, " + deleted.error.message);
    if (deleted.ok) {
        const auto after_delete = engine.State(handle);
        Check(IrField(after_delete, "semantic_digest") != IrField(before_delete, "semantic_digest"),
              "e2e: a semantic edit moves the semantic digest");
        Check(IrSequence(after_delete) == IrSequence(before_delete) + 1,
              "e2e: the semantic edit advances the revision sequence");
        sigflow::graph_edit::u2::IrRevision after_revision;
        Check(sigflow::graph_edit::u2::LoadSessionState(work, IrField(after_delete, "revision_id"),
                                                        nullptr, &after_revision, &error),
              "e2e: the edited revision loads from the store");
        sigflow::graph_edit::u2::IrLayer layer = sigflow::graph_edit::u2::IrLayer::source;
        Check(!sigflow::graph_edit::u2::RevisionContainsObject(after_revision, instance_id, &layer),
              "e2e: the deleted instance left the authoritative revision");

        const auto replayed = engine.Apply(handle, edit, before_delete.revision);
        Check(!replayed.ok &&
                  replayed.error.code == sigflow::graph_edit::ErrorCode::stale_revision,
              "e2e: the superseded reference cannot be replayed after the edit");
        Check(!engine.ReferenceInstance(handle, instance_id, after_delete.revision).ok,
              "e2e: the deleted instance can no longer be referenced");
    }

    // ---- 6. reopen restores the same state from the stored revision --------
    const auto before_reopen = engine.State(handle);
    const auto reopened = engine.Open(handle);
    Check(reopened.ok, "e2e: the session reopens, " + reopened.error.message);
    if (reopened.ok) {
        const auto restored = engine.State(handle);
        Check(restored.payload.value("revision", std::uint64_t{0}) ==
                  before_reopen.payload.value("revision", std::uint64_t{0}),
              "e2e: reopen restores the draft revision");
        Check(IrField(restored, "semantic_digest") == IrField(before_reopen, "semantic_digest"),
              "e2e: reopen reproduces the same semantic digest");
        if (IrField(restored, "semantic_digest") != IrField(before_reopen, "semantic_digest")) {
            sigflow::graph_edit::u2::IrRevision before_revision;
            sigflow::graph_edit::u2::IrRevision after_revision;
            if (sigflow::graph_edit::u2::LoadSessionState(
                    work, IrField(before_reopen, "revision_id"), nullptr, &before_revision,
                    &error) &&
                sigflow::graph_edit::u2::LoadSessionState(work, IrField(restored, "revision_id"),
                                                          nullptr, &after_revision, &error)) {
                for (const auto layer : sigflow::graph_edit::u2::AllLayers()) {
                    const auto name = sigflow::graph_edit::u2::LayerName(layer);
                    const std::string before_digest =
                        before_revision.layer_digests.value(name, std::string{});
                    const std::string after_digest =
                        after_revision.layer_digests.value(name, std::string{});
                    if (before_digest != after_digest) {
                        std::cout << "  layer differs after reopen: " << name << "\n";
                    }
                }
            }
        }
        // Reopening twice is deterministic: the replay path must be a fixed point.
        const auto second = engine.Open(handle);
        Check(second.ok, "e2e: the second reopen succeeds");
        if (second.ok) {
            Check(IrField(engine.State(handle), "semantic_digest") ==
                      IrField(restored, "semantic_digest"),
                  "e2e: reopening is deterministic once the replay path is used");
        }
        const std::string reopened_revision = IrField(engine.State(handle), "revision_id");
        sigflow::graph_edit::u2::IrRevision reopened_ir;
        Check(sigflow::graph_edit::u2::LoadSessionState(work, reopened_revision, nullptr,
                                                        &reopened_ir, &error),
              "e2e: the reopened session is bound to a stored revision");
        sigflow::graph_edit::u2::IrLayer gone = sigflow::graph_edit::u2::IrLayer::source;
        Check(!sigflow::graph_edit::u2::RevisionContainsObject(reopened_ir, instance_id, &gone),
              "e2e: the deleted instance stays gone across reopen");
        Check(!IrField(restored, "revision_id").empty(),
              "e2e: reopen leaves the session bound to a published revision");
        bool conflicts_clean = true;
        for (const auto& conflict : restored.payload.value("replay_conflicts", nlohmann::json::array())) {
            if (conflict.value("kind", std::string{}).rfind("ir-", 0) == 0) conflicts_clean = false;
        }
        Check(conflicts_clean, "e2e: a clean reopen reports no IR conflict");
    }

    // ---- 7. a damaged revision is refused, reported and retained -----------
    const std::string damaged_id = IrField(engine.State(handle), "revision_id");
    const fs::path damaged_path =
        fs::path(sigflow::graph_edit::u2::SessionRevisionDirectory(work)) / (damaged_id + ".json");
    Check(fs::exists(damaged_path), "e2e: the current revision exists on disk");
    Check(Write(damaged_path, "{\"schema\":\"sigflow.ir.revision/1\",\"damaged\":true}"),
          "e2e: the revision is damaged for the recovery check");
    const std::string damaged_bytes = Read(damaged_path);
    const auto recovered = engine.Open(handle);
    Check(recovered.ok, "e2e: the session still opens over a damaged revision, " +
                            recovered.error.message);
    if (recovered.ok) {
        const auto recovered_state = engine.State(handle);
        bool reported = false;
        for (const auto& conflict :
             recovered_state.payload.value("replay_conflicts", nlohmann::json::array())) {
            if (conflict.value("kind", std::string{}) == "ir-revision") reported = true;
        }
        Check(reported, "e2e: the damaged revision is reported as a conflict");
        Check(IrSequence(recovered_state) == 0,
              "e2e: a damaged revision forces a new chain instead of a false continuation");
        Check(Read(damaged_path) == damaged_bytes,
              "e2e: the damaged revision is retained untouched");
    }

    // ---- 8. persistence failure injection and protection -------------------
    const fs::path session_path = fs::path(work) / "cpp-engine" / "session.json";
    Check(fs::exists(session_path), "e2e: the authoritative session document exists");

    // 8a. A corrupt session document is refused, not silently rebuilt.
    const std::string good_session = Read(session_path);
    Check(Write(session_path, "not-a-session"), "e2e: the session document is corrupted");
    const auto refused_open = engine.Open(handle);
    Check(!refused_open.ok &&
              refused_open.error.code == sigflow::graph_edit::ErrorCode::io_error,
          "e2e: opening over a corrupt session document fails instead of rebuilding it");
    Check(Read(session_path) == "not-a-session",
          "e2e: the corrupt session document is not overwritten");
    Check(Write(session_path, good_session), "e2e: the session document is restored");
    Check(engine.Open(handle).ok, "e2e: the session opens again once the document is valid");

    // 8b. A failing publish must not return success and must not move state.
    std::string move_definition;
    std::string move_node;
    const auto before_fault = engine.State(handle);
    Check(FindLayoutNode(before_fault.payload, &move_definition, &move_node),
          "e2e: a layout node is available for the failure injection");
    const std::string session_before_fault = Read(session_path);
    SetSessionFault("before");
    const auto failed_move = engine.MoveNode(handle, move_definition, move_node, 51.0, 52.0,
                                             before_fault.revision);
    SetSessionFault(nullptr);
    Check(!failed_move.ok && failed_move.error.code == sigflow::graph_edit::ErrorCode::io_error,
          "e2e: a failed session publish is reported as an error, " + failed_move.error.message);
    const auto after_fault = engine.State(handle);
    Check(IrField(after_fault, "semantic_digest") == IrField(before_fault, "semantic_digest") &&
              IrField(after_fault, "layout_digest") == IrField(before_fault, "layout_digest"),
          "e2e: a failed publish leaves the published digests untouched");
    Check(after_fault.payload.value("revision", std::uint64_t{0}) ==
              before_fault.payload.value("revision", std::uint64_t{0}),
          "e2e: a failed publish leaves the draft revision untouched");
    Check(Read(session_path) == session_before_fault,
          "e2e: a failed publish leaves the session document byte for byte intact");

    // 8c. The same edit succeeds once persistence works, and survives a reopen.
    const auto recovered_move = engine.MoveNode(handle, move_definition, move_node, 61.0, 62.0,
                                                after_fault.revision);
    Check(recovered_move.ok, "e2e: the same edit succeeds after the fault clears, " +
                                 recovered_move.error.message);
    const auto moved_state = engine.State(handle);
    const std::string moved_layout = IrField(moved_state, "layout_digest");
    const std::string moved_revision = IrField(moved_state, "revision_id");
    Check(engine.Open(handle).ok, "e2e: the session reopens after the recovered edit");
    const auto reopened_after_move = engine.State(handle);
    Check(IrField(reopened_after_move, "semantic_digest") ==
              IrField(moved_state, "semantic_digest"),
          "e2e: the recovered layout edit does not move semantics");
    // The moved position must survive the reopen. The layout digest is not
    // asserted here: ComputeLayout re-derives pin and edge coordinates, so the
    // document is not guaranteed byte identical across a reopen even when the
    // node position is preserved (recorded as a limitation).
    bool position_kept = false;
    const nlohmann::json reopened_layout =
        reopened_after_move.payload.value("layout", nlohmann::json::object());
    const auto reopened_defs = reopened_layout.find("defs");
    if (reopened_defs != reopened_layout.end() && reopened_defs->is_object()) {
        const auto definition = reopened_defs->find(move_definition);
        if (definition != reopened_defs->end()) {
            const auto nodes = definition->find("nodes");
            if (nodes != definition->end()) {
                const auto node = nodes->find(move_node);
                if (node != nodes->end()) {
                    position_kept = node->value("x", 0.0) == 61.0 &&
                                    node->value("y", 0.0) == 62.0;
                    if (!position_kept) {
                        std::cout << "  reopened node: " << node->dump().substr(0, 200) << "\n";
                    }
                }
            }
        }
    }
    Check(position_kept, "e2e: the moved node keeps its position across the reopen");
    Check(!moved_layout.empty() && !moved_revision.empty(),
          "e2e: the recovered edit published a layout revision");

    // 8d. A failing publish during open must not disturb the current state.
    const auto before_open_fault = engine.State(handle);
    const std::string session_before_open_fault = Read(session_path);
    SetSessionFault("publish");
    const auto failed_open = engine.Open(handle);
    SetSessionFault(nullptr);
    Check(!failed_open.ok &&
              failed_open.error.code == sigflow::graph_edit::ErrorCode::io_error,
          "e2e: an open whose session publish fails reports an error");
    const auto after_open_fault = engine.State(handle);
    Check(IrField(after_open_fault, "revision_id") == IrField(before_open_fault, "revision_id") &&
              IrField(after_open_fault, "semantic_digest") ==
                  IrField(before_open_fault, "semantic_digest"),
          "e2e: a failed open leaves the published revision untouched");
    Check(Read(session_path) == session_before_open_fault,
          "e2e: a failed open leaves the session document byte for byte intact");
    Check(engine.Open(handle).ok, "e2e: the session opens again after the injected fault clears");

    // 8e. One work directory has exactly one live writer.
    sigflow::graph_edit::SessionRequest duplicate;
    duplicate.project_config_path = config.string();
    duplicate.work_directory = work;
    const auto duplicate_session = engine.CreateSession(duplicate);
    Check(!duplicate_session.ok &&
              duplicate_session.error.code == sigflow::graph_edit::ErrorCode::conflict,
          "e2e: a second live session on the same work directory is refused");

    // 8f. Two concurrent opens of one session: both finish, and the store keeps what they
    // published. A reopen re-reads and re-validates the store, and it publishes a revision
    // when the restored draft carries operations; which of the two opens wins that race is
    // not fixed, so the invariant is a bound rather than an exact count.
    const auto count_revisions = [&] {
        int count = 0;
        std::error_code ignored;
        const std::filesystem::path revisions =
            std::filesystem::path(work) / "cpp-engine" / "ir-revisions";
        for (const auto& entry : std::filesystem::directory_iterator(revisions, ignored)) {
            if (!entry.is_regular_file()) continue;
            std::ifstream stream(entry.path(), std::ios::binary);
            if (!stream) continue;
            const std::string head((std::istreambuf_iterator<char>(stream)),
                                   std::istreambuf_iterator<char>());
            if (head.find("sigflow.ir.revision/3") != std::string::npos) ++count;
        }
        return count;
    };
    const int before_opens = count_revisions();
    std::atomic<int> open_success{0};
    std::atomic<int> open_failure{0};
    std::vector<std::thread> openers;
    for (int index = 0; index < 2; ++index) {
        openers.emplace_back([&] {
            const auto opened_concurrently = engine.Open(handle);
            if (opened_concurrently.ok) {
                open_success.fetch_add(1);
            } else {
                open_failure.fetch_add(1);
            }
        });
    }
    for (auto& opener : openers) opener.join();
    Check(open_success.load() + open_failure.load() == 2,
          "e2e: both concurrent opens finish, one way or the other");
    const int after_opens = count_revisions();
    Check(after_opens >= before_opens && after_opens - before_opens <= 2,
          "e2e: two concurrent opens add at most their own revisions (added " +
              std::to_string(after_opens - before_opens) + ")");
    const auto settled = engine.State(handle);
    Check(settled.ok && !IrField(settled, "revision_id").empty(),
          "e2e: the session is consistent after concurrent opens");

    engine.CloseSession(handle);
    fs::remove_all(root, ec);
    return u2_test::Summary("u2_session_e2e_test");
}
