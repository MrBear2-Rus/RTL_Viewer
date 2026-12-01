#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

inline constexpr std::uint32_t kApiVersion = 1;
inline constexpr const char* kSessionSchema = "sigflow.sgraph-cpp-session/1";
inline constexpr const char* kRevisionSchema = "sigflow.sgraph-cpp-revision/1";
inline constexpr const char* kResultSchema = "sigflow.sgraph-cpp-result/1";
inline constexpr const char* kStateSchema = "sigflow.sgraph-cpp-state/1";
inline constexpr const char* kRequestSchema = "sigflow.sgraph-cpp-request/1";

enum class ErrorCode {
    none,
    invalid_request,
    incompatible_api,
    stale_revision,
    conflict,
    unsupported,
    not_implemented,
    io_error,
    internal_error,
};

struct EngineError {
    ErrorCode code = ErrorCode::none;
    std::string message;
    std::string object_id;
    nlohmann::json details = nlohmann::json::object();
};

struct SessionRequest {
    std::string schema = kRequestSchema;
    std::uint32_t api_version = kApiVersion;
    std::string project_config_path;
    std::string work_directory;
};

struct SessionHandle {
    std::string id;
    std::string project_config_path;
    std::string work_directory;
    std::uint32_t api_version = kApiVersion;
};

struct RevisionToken {
    std::string snapshot_id;
    std::uint64_t draft_revision = 0;
    std::string candidate_hash;
};

// Cancellation is cooperative. A worker checks it between expensive stages;
// cancellation must never publish a result for a stale revision.
class CancellationToken {
public:
    void Cancel() noexcept { cancelled_.store(true, std::memory_order_relaxed); }
    bool IsCancelled() const noexcept {
        return cancelled_.load(std::memory_order_relaxed);
    }
private:
    std::atomic_bool cancelled_{false};
};

struct OperationResult {
    bool ok = false;
    std::uint32_t api_version = kApiVersion;
    std::string operation_id;
    RevisionToken revision;
    nlohmann::json payload = nlohmann::json::object();
    EngineError error;
};

struct EngineState {
    std::string schema = kStateSchema;
    std::uint32_t api_version = kApiVersion;
    std::string session_id;
    RevisionToken revision;
    nlohmann::json payload = nlohmann::json::object();
};

enum class LogLevel { debug, info, warning, error };
using LogSink = std::function<void(LogLevel, std::string_view)>;

// M1 lifecycle and API boundary. Domain behavior is intentionally introduced
// in later migration stages; unimplemented methods fail explicitly.
class GraphEditEngine final {
public:
    GraphEditEngine();
    explicit GraphEditEngine(LogSink log_sink);
    ~GraphEditEngine();
    GraphEditEngine(GraphEditEngine&&) noexcept;
    GraphEditEngine& operator=(GraphEditEngine&&) noexcept;
    GraphEditEngine(const GraphEditEngine&) = delete;
    GraphEditEngine& operator=(const GraphEditEngine&) = delete;

    void SetLogSink(LogSink log_sink);

    OperationResult CreateSession(const SessionRequest& request);
    OperationResult CloseSession(const SessionHandle& session);
    OperationResult Open(const SessionHandle& session, CancellationToken* cancel = nullptr);
    OperationResult OpenWithTimeout(const SessionHandle& session, std::chrono::milliseconds timeout,
                                    CancellationToken* cancel = nullptr);
    // `include_projection` adds the graph projection (`graph_view`) to the payload.
    // It is off by default: the projection is a derived view that no caller in this tree
    // reads, and carrying it costs a multi-megabyte copy per state call. A caller that
    // wants it asks for it; the payload then says `"projection_included": true`.
    OperationResult State(const SessionHandle& session, bool include_projection = false) const;
    // Issue a revision-bound reference to an instance in the definition view.
    OperationResult ReferenceInstance(const SessionHandle& session,
                                      const std::string& instance_id,
                                      const RevisionToken& expected) const;
    // Query graph connectivity within the currently published session revision.
    // This does not prove or authorize RTL source edits.
    OperationResult QueryGraphUseSites(const SessionHandle& session,
                                       const nlohmann::json& query,
                                       const RevisionToken& expected) const;
    OperationResult QuerySourceLocations(const SessionHandle& session,
                                         const std::string& definition_id,
                                         const std::string& object_id,
                                         const RevisionToken& expected) const;
    OperationResult Apply(const SessionHandle& session,
                          const nlohmann::json& edit_request,
                          const RevisionToken& expected,
                          CancellationToken* cancel = nullptr);
    OperationResult Undo(const SessionHandle& session, const RevisionToken& expected);
    OperationResult Redo(const SessionHandle& session, const RevisionToken& expected);
    OperationResult Discard(const SessionHandle& session, const RevisionToken& expected);
    OperationResult MoveNode(const SessionHandle& session,
                             const std::string& definition_id,
                             const std::string& node_id, double x, double y,
                             const RevisionToken& expected);
    OperationResult BuildCandidate(const SessionHandle& session,
                                   const nlohmann::json& options,
                                   const RevisionToken& expected,
                                   CancellationToken* cancel = nullptr);
    OperationResult Verify(const SessionHandle& session,
                           const RevisionToken& expected,
                           CancellationToken* cancel = nullptr);
    // The port write-back's own verification: re-elaborates the staged candidate and compares
    // the resulting graph with the graph the edit meant. Kept apart from `Verify`, which serves
    // the selection/equivalence fa?ade.
    OperationResult VerifyWriteback(const SessionHandle& session,
                                    const RevisionToken& expected,
                                    CancellationToken* cancel = nullptr);
    // Re-derives everything from the sources as they are on disk, in this session. A commit makes
    // the session's graph stale (it wrote the sources); this is the entry that brings it back in
    // step without tearing the session down, which is what a panel does after every commit.
    OperationResult Reload(const SessionHandle& session, CancellationToken* cancel = nullptr);
    // Undo the last commit by restoring the backups it took, then re-elaborating. A port edit is a
    // write to the sources, so the draft-level undo/redo does not cover it; this is the way back.
    // It refuses when a backup is missing or when the file has been edited since the commit, so it
    // can never silently discard someone else's work.
    OperationResult RevertLastCommit(const SessionHandle& session, CancellationToken* cancel = nullptr);

    // One port edit, end to end: read the revision, plan, verify, commit, reload -- with the same
    // refusals at the same points. The panel calls this and the suites call this, so what a suite
    // proves is what the panel actually runs (before round 28 the sequence lived only in the panel,
    // which meant the one path a person clicks was the one path nothing tested).
    //
    // `steps` receives one line per step that ran, for a report.
    OperationResult ApplyPortIntent(const SessionHandle& session, const nlohmann::json& options,
                                    nlohmann::json* steps = nullptr);
    OperationResult Commit(const SessionHandle& session,
                           const nlohmann::json& selection,
                           const RevisionToken& expected,
                           CancellationToken* cancel = nullptr);
    OperationResult Recover(const SessionHandle& session);

private:
    struct Impl;
    OperationResult OpenImpl(const SessionHandle& session, CancellationToken* cancel,
                             std::chrono::milliseconds timeout);
    std::unique_ptr<Impl> impl_;
};

// Stable JSON codecs are part of the API boundary. They always emit every
// versioned field and reject unknown schema versions while decoding.
void to_json(nlohmann::json& json, const SessionRequest& value);
void from_json(const nlohmann::json& json, SessionRequest& value);
void to_json(nlohmann::json& json, const SessionHandle& value);
void from_json(const nlohmann::json& json, SessionHandle& value);
void to_json(nlohmann::json& json, const RevisionToken& value);
void from_json(const nlohmann::json& json, RevisionToken& value);
void to_json(nlohmann::json& json, const EngineError& value);
void from_json(const nlohmann::json& json, EngineError& value);
void to_json(nlohmann::json& json, const OperationResult& value);
void from_json(const nlohmann::json& json, OperationResult& value);
void to_json(nlohmann::json& json, const EngineState& value);
void from_json(const nlohmann::json& json, EngineState& value);

struct TaskStamp {
    std::string session_id;
    RevisionToken revision;
};

// Workers may publish results only while their originating session/revision
// is still current and cancellation has not been requested.
bool IsCurrentTask(const TaskStamp& completed, const TaskStamp& current,
                   const CancellationToken* cancellation = nullptr) noexcept;

const char* ToString(ErrorCode code) noexcept;
const char* ToString(LogLevel level) noexcept;

}  // namespace sigflow::graph_edit
