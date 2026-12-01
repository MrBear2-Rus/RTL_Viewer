// graph-edit-cli: JSON command driver for the in-process C++ GraphEditEngine.
//
// This binary exists for migration acceptance only (M0/M1/M2-M4 differential
// runs and the M5/M6 negative corpora). It is not part of the product runtime:
// the viewer links graph-edit-core directly and never spawns a process.
//
// Two modes:
//   graph-edit-cli support
//   graph-edit-cli --script FILE        (batch: one engine, one session)
//   graph-edit-cli --steps -            (same, script read from stdin)
//
// The script is one JSON object:
//   {"schema": "sigflow.sgraph-cpp-script/1", "keep_going": true,
//    "steps": [{"cmd": "open", "config": "...", "work": "..."}, ...]}
//
// Every step produces one result object with the step index, the command, the
// ok flag and either the operation payload or the structured engine error.

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "graph_edit/analysis_cli.h"
#include "graph_edit/engine.h"
#include "graph_edit/u2_session.h"
#include "graph_edit/session_store.h"
#include "graph_edit/support.h"

namespace {

using Json = nlohmann::json;

struct Driver {
    sigflow::graph_edit::GraphEditEngine engine;
    sigflow::graph_edit::SessionHandle session;
    sigflow::graph_edit::RevisionToken revision;
    bool has_session = false;

    Json Step(const Json& step, bool keep_going);
    Json Result(const sigflow::graph_edit::OperationResult& result);
};

Json Driver::Result(const sigflow::graph_edit::OperationResult& result) {
    Json out = {{"ok", result.ok}, {"operation_id", result.operation_id}};
    if (result.ok) {
        out["payload"] = result.payload;
        out["revision"] = {{"snapshot_id", result.revision.snapshot_id},
                           {"draft_revision", result.revision.draft_revision},
                           {"candidate_hash", result.revision.candidate_hash}};
    } else {
        out["error"] = {{"code", sigflow::graph_edit::ToString(result.error.code)},
                        {"message", result.error.message},
                        {"object_id", result.error.object_id},
                        {"details", result.error.details}};
    }
    return out;
}

Json Driver::Step(const Json& step, bool keep_going) {
    const std::string cmd = step.value("cmd", "");
    Json out = {{"cmd", cmd}};
    if (cmd == "open") {
        sigflow::graph_edit::SessionRequest request;
        request.project_config_path = step.value("config", "");
        request.work_directory = step.value("work", "");
        auto created = engine.CreateSession(request);
        if (!created.ok) return Result(created);
        session = created.payload.get<sigflow::graph_edit::SessionHandle>();
        has_session = true;
        auto opened = engine.Open(session);
        out.update(Result(opened));
        if (opened.ok) revision = opened.revision;
        out["session_id"] = session.id;
        return out;
    }
    if (cmd == "import-legacy" || cmd == "legacy-import") {
        sigflow::graph_edit::LegacyImport imported;
        const bool ok = sigflow::graph_edit::ImportLegacySession(
            step.value("from", ""), step.value("to", ""), &imported);
        out["ok"] = ok && imported.importable;
        out["payload"] = imported.report;
        if (!ok || !imported.importable)
            out["error"] = {{"code", "unsupported"},
                            {"message", imported.reason},
                            {"object_id", ""},
                            {"details", imported.report}};
        return out;
    }
    // Analysis commands answer from a graph/text document and need no session.
    // Note: session-level `verify` (without `graph` or `kind`) must fall through to engine.Verify.
    if (cmd != "verify" || step.contains("graph") || step.contains("kind")) {
        Json analysis;
        if (sigflow::graph_edit::RunAnalysisStep(step, &analysis)) return analysis;
    }
    if (cmd == "prune") {
        // Deleting history is the person's decision, so a prune reports what it would
        // remove and only acts when the step says so. The work directory comes from the
        // step itself: pruning does not need a session.
        const std::string work = step.value("work", "");
        const int keep = step.value("keep", 1);
        // Orphans (revisions the current chain does not name) are an abandoned line of
        // history. They are always reported; removing them is an explicit choice.
        const bool orphans = step.value("orphans", false);
        const bool apply = step.value("apply", false);
        sigflow::graph_edit::u2::PrunePlan plan;
        std::string error;
        if (!sigflow::graph_edit::u2::PlanPrune(work, keep, orphans, &plan, &error)) {
            return {{"cmd", cmd}, {"ok", false},
                    {"error", {{"code", "invalid_request"}, {"message", error}}}};
        }
        nlohmann::json removed = nlohmann::json::array();
        for (const auto& entry : plan.remove)
            removed.push_back({{"revision", entry.revision}, {"bytes", entry.bytes}});
        nlohmann::json orphan_list = nlohmann::json::array();
        for (const auto& entry : plan.orphans)
            orphan_list.push_back({{"revision", entry.revision}, {"bytes", entry.bytes}});
        nlohmann::json payload = {{"head", plan.head},
                                  {"keep", keep},
                                  {"kept", plan.kept},
                                  {"remove", removed},
                                  {"orphans", orphan_list},
                                  {"orphan_bytes", plan.orphan_bytes},
                                  {"orphans_included", orphans},
                                  {"blobs", plan.blobs},
                                  {"revision_bytes", plan.revision_bytes},
                                  {"blob_bytes", plan.blob_bytes},
                                  {"reclaimable_bytes", plan.total_bytes()},
                                  {"applied", false}};
        if (apply) {
            if (!sigflow::graph_edit::u2::ApplyPrune(work, plan, &error)) {
                return {{"cmd", cmd}, {"ok", false},
                        {"error", {{"code", "internal_error"}, {"message", error}}}};
            }
            payload["applied"] = true;
        }
        return {{"cmd", cmd}, {"ok", true}, {"payload", payload}};
    }
    if (!has_session)
        return Json{{"cmd", cmd}, {"ok", false},
                    {"error", {{"code", "invalid_request"},
                               {"message", "no session: the first step must be open"}}}};

    if (cmd == "close") {
        auto closed = engine.CloseSession(session);
        out.update(Result(closed));
        has_session = false;
        return out;
    }
    if (cmd == "state") {
        // The projection is off unless the script asks for it.
        out.update(Result(engine.State(session, step.value("view", false))));
        return out;
    }
    if (cmd == "reference") {
        out.update(Result(engine.ReferenceInstance(session, step.value("instance", ""), revision)));
        return out;
    }
    if (cmd == "query-use-sites") {
        out.update(Result(engine.QueryGraphUseSites(session, step.value("query", Json::object()), revision)));
        return out;
    }
    if (cmd == "query-source-locations") {
        out.update(Result(engine.QuerySourceLocations(session, step.value("definition_id", ""),
                                                      step.value("object_id", ""), revision)));
        return out;
    }
    if (cmd == "apply") {
        auto applied = engine.Apply(session, step.value("op", Json::object()), revision);
        out.update(Result(applied));
        if (applied.ok) revision = applied.revision;
        return out;
    }
    if (cmd == "undo") {
        auto value = engine.Undo(session, revision);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "redo") {
        auto value = engine.Redo(session, revision);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "discard") {
        auto value = engine.Discard(session, revision);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "move-layout") {
        auto value = engine.MoveNode(session, step.value("def", ""), step.value("node", ""),
                                     step.value("x", 0.0), step.value("y", 0.0), revision);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "candidate") {
        auto value = engine.BuildCandidate(session, step.value("options", Json::object()),
                                           revision);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    // `verify-writeback` is the port write-back's own step: it re-elaborates the staged
    // candidate and compares it with the graph. It is separate from `verify` because that name
    // is already taken by the selection/equivalence fa?ade, and two features sharing one verb is
    // how a caller ends up asking the wrong one.
    if (cmd == "revert") {
        auto value = engine.RevertLastCommit(session);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "reload") {
        auto value = engine.Reload(session);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "verify-writeback") {
        auto value = engine.VerifyWriteback(session, revision);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "verify") {
        auto value = engine.Verify(session, revision);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "commit") {
        auto value = engine.Commit(session, step.value("selection", Json::object()), revision);
        out.update(Result(value));
        if (value.ok) revision = value.revision;
        return out;
    }
    if (cmd == "recover") {
        out.update(Result(engine.Recover(session)));
        return out;
    }
    if (cmd == "import-legacy" || cmd == "legacy-import") {
        // M8 read-only import needs no session: it copies a Python work directory
        // and writes an import record without touching the source directory.
        sigflow::graph_edit::LegacyImport imported;
        const bool ok = sigflow::graph_edit::ImportLegacySession(
            step.value("from", ""), step.value("to", ""), &imported);
        out["ok"] = ok && imported.importable;
        out["payload"] = imported.report;
        if (!ok || !imported.importable)
            out["error"] = {{"code", "unsupported"},
                            {"message", imported.reason},
                            {"object_id", ""},
                            {"details", imported.report}};
        return out;
    }
    if (cmd == "support") {
        out["ok"] = true;
        out["payload"] = sigflow::graph_edit::SupportResponse();
        return out;
    }
    (void)keep_going;
    return Json{{"cmd", cmd}, {"ok", false},
                {"error", {{"code", "invalid_request"},
                           {"message", "unknown script command: " + cmd}}}};
}

std::string ReadAll(const std::string& path) {
    if (path == "-" || path.empty()) {
        std::ostringstream buffer;
        buffer << std::cin.rdbuf();
        return buffer.str();
    }
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

}  // namespace

int main(int argc, char** argv) {
    std::string script_path;
    std::string output_path;
    // A tool that only needs the identity of each step (a release check, a CI job)
    // should not have to parse the full payload: a real design makes that document
    // tens of megabytes. This prints the identity fields alone.
    bool summary_only = false;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "support") {
            std::cout << sigflow::graph_edit::SupportResponse().dump(2) << std::endl;
            return 0;
        }
        if ((argument == "--script" || argument == "--steps") && index + 1 < argc)
            script_path = argv[++index];
        else if (argument == "--out" && index + 1 < argc)
            output_path = argv[++index];
        else if (argument == "--summary")
            summary_only = true;
        else {
            std::cerr << "usage: graph-edit-cli support | --script FILE [--out FILE] [--summary]"
                      << std::endl;
            return 64;
        }
    }
    if (script_path.empty()) {
        std::cerr << "usage: graph-edit-cli support | --script FILE [--out FILE]" << std::endl;
        return 64;
    }
    Json script;
    try {
        script = Json::parse(ReadAll(script_path));
    } catch (const std::exception& exception) {
        std::cerr << "cannot parse script: " << exception.what() << std::endl;
        return 65;
    }
    if (!script.is_object() || script.value("schema", "") != "sigflow.sgraph-cpp-script/1") {
        std::cerr << "unsupported script schema" << std::endl;
        return 65;
    }
    const bool keep_going = script.value("keep_going", false);
    Driver driver;
    Json results = Json::array();
    bool failed = false;
    for (const auto& step : script.value("steps", Json::array())) {
        Json result;
        try {
            result = driver.Step(step, keep_going);
        } catch (const std::exception& exception) {
            result = {{"cmd", step.value("cmd", "")}, {"ok", false},
                      {"error", {{"code", "internal_error"},
                                 {"message", exception.what()}}}};
        }
        results.push_back(result);
        if (!result.value("ok", false)) {
            failed = true;
            if (!keep_going) break;
        }
    }
    Json document = {{"schema", "sigflow.sgraph-cpp-script-result/1"}, {"results", results}};
    if (summary_only) {
        Json summary = Json::array();
        for (const auto& result : results) {
            // Iterators belong to the container they came from: resolve each part to a
            // pointer first instead of comparing iterators across documents.
            const Json* payload = nullptr;
            if (const auto found = result.find("payload");
                found != result.end() && found->is_object())
                payload = &*found;
            const Json* ir = nullptr;
            if (payload != nullptr)
                if (const auto found = payload->find("ir");
                    found != payload->end() && found->is_object())
                    ir = &*found;
            const Json* error = nullptr;
            if (const auto found = result.find("error");
                found != result.end() && found->is_object())
                error = &*found;
            const Json* snapshot = nullptr;
            if (payload != nullptr)
                if (const auto found = payload->find("snapshot");
                    found != payload->end() && found->is_object())
                    snapshot = &*found;
            summary.push_back(
                {{"cmd", result.value("cmd", std::string{})},
                 {"ok", result.value("ok", false)},
                 {"revision_id", ir != nullptr ? ir->value("revision_id", std::string{})
                                               : std::string{}},
                 {"sequence", ir != nullptr ? ir->value("sequence", std::uint64_t{0})
                                            : std::uint64_t{0}},
                 {"draft_revision", payload != nullptr
                                        ? payload->value("revision", std::uint64_t{0})
                                        : std::uint64_t{0}},
                 {"snapshot_id", snapshot != nullptr
                                     ? snapshot->value("id", std::string{})
                                     : std::string{}},
                 {"error", error != nullptr ? error->value("message", std::string{})
                                            : std::string{}}});
        }
        document = {{"schema", "sigflow.sgraph-cpp-script-summary/1"}, {"results", summary}};
    }
    const std::string text = document.dump(2);
    if (!output_path.empty()) {
        std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
        if (!output) {
            std::cerr << "cannot write " << output_path << std::endl;
            return 73;
        }
        output << text;
    } else {
        std::cout << text << std::endl;
    }
    return failed ? 1 : 0;
}
