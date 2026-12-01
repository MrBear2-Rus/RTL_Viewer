#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Persisted C++ session document. It is written next to the frozen snapshot in
// <work>/cpp-engine/session.json and never in the Python work directory, so the
// two engines cannot overwrite each other's state during the migration.
inline constexpr const char* kStoredSessionSchema = "sigflow.sgraph-cpp-session-store/1";

struct StoredSession {
    std::string schema = kStoredSessionSchema;
    std::string config_path;
    std::string snapshot_id;
    std::string base_version;
    std::string draft_id;
    std::string layout_version;
    // The authoritative layered IR of this state lives in an immutable revision
    // under <work>/cpp-engine/ir-revisions; the session only points at it.
    std::string ir_revision_id;
    // The kept component library this session is locked to (id, version,
    // content digest). Empty when the project does not provide one.
    std::string component_library_id;
    std::string component_library_version;
    std::string component_library_digest;
    std::uint64_t revision = 0;
    std::uint64_t op_seq = 0;
    nlohmann::json ops = nlohmann::json::array();
    nlohmann::json redo = nlohmann::json::array();
    nlohmann::json conflicts = nlohmann::json::array();
    nlohmann::json last_commit = nlohmann::json::object();
    nlohmann::json layout = nlohmann::json::object();

    nlohmann::json ToJson() const;
    static bool FromJson(const nlohmann::json& document, StoredSession* session,
                         std::string* error);
};

// Writes the document durably (staging + flush + replace). Returns false and fills
// `error` on failure; the caller keeps its in-memory state either way.
bool SaveStoredSession(const std::string& work_directory, const StoredSession& session,
                       std::string* error);

// Reads the document. `present` is false (and the call succeeds) when no session
// has been stored yet; a malformed or unsupported document is reported as an
// error so a caller can decide between "start fresh" and "refuse".
bool LoadStoredSession(const std::string& work_directory, StoredSession* session,
                       bool* present, std::string* error);

// Immutable content-addressed session revisions. Layout is intentionally kept
// out of the semantic digest, and belongs to the separate session layout.
bool StoreSessionRevision(const std::string& work_directory, const StoredSession& session,
                          std::string* digest, std::string* error);
bool LoadSessionRevision(const std::string& work_directory, const std::string& digest,
                         nlohmann::json* revision, std::string* error);

// Schema of an older/foreign session document (for M8 import). Returns a reason
// when the document cannot be imported read-only, empty when it can.
std::string DescribeForeignSession(const nlohmann::json& document);

// M8: read-only import of a Python single-graph work directory.
//
// The legacy directory is only ever read. The files that carry user work
// (session.json, draft.json, layout.json, candidate.json, verify.json and every
// transactions/*/journal.json) are copied with their SHA-256 into
// <target_work>/cpp-engine/legacy-import/<id>/ and summarised in import.json, so
// the migration is reversible by construction: the import adds a copy and never
// rewrites the old session.
struct LegacyImport {
    bool ok = false;
    bool importable = false;
    std::string reason;
    nlohmann::json report = nlohmann::json::object();
    std::string record_path;
};

bool ImportLegacySession(const std::string& legacy_work, const std::string& target_work,
                         LegacyImport* result);

}  // namespace sigflow::graph_edit
