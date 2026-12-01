#include "graph_edit/session_store.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include "source_map.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace sigflow::graph_edit {
namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace {
fs::path SessionPath(const std::string& work) {
    return fs::path(work) / "cpp-engine" / "session.json";
}
}  // namespace

nlohmann::json StoredSession::ToJson() const {
    return {{"schema", schema}, {"config_path", config_path}, {"snapshot_id", snapshot_id},
            {"base_version", base_version}, {"draft_id", draft_id},
            {"layout_version", layout_version}, {"ir_revision_id", ir_revision_id},
            {"component_library_id", component_library_id},
            {"component_library_version", component_library_version},
            {"component_library_digest", component_library_digest},
            {"revision", revision}, {"op_seq", op_seq},
            {"ops", ops}, {"redo", redo}, {"conflicts", conflicts},
            {"last_commit", last_commit}, {"layout", layout}};
}

bool StoredSession::FromJson(const nlohmann::json& document, StoredSession* session,
                             std::string* error) {
    if (!document.is_object() || document.value("schema", "") != kStoredSessionSchema) {
        if (error) *error = "unsupported stored session schema " +
                            document.value("schema", std::string("<missing>"));
        return false;
    }
    session->schema = kStoredSessionSchema;
    session->config_path = document.value("config_path", std::string{});
    session->snapshot_id = document.value("snapshot_id", std::string{});
    session->base_version = document.value("base_version", std::string{});
    session->draft_id = document.value("draft_id", std::string{});
    session->layout_version = document.value("layout_version", std::string{});
    session->ir_revision_id = document.value("ir_revision_id", std::string{});
    session->component_library_id = document.value("component_library_id", std::string{});
    session->component_library_version = document.value("component_library_version", std::string{});
    session->component_library_digest = document.value("component_library_digest", std::string{});
    session->revision = document.value("revision", std::uint64_t{0});
    session->op_seq = document.value("op_seq", std::uint64_t{0});
    session->ops = document.value("ops", Json::array());
    session->redo = document.value("redo", Json::array());
    session->conflicts = document.value("conflicts", Json::array());
    session->last_commit = document.value("last_commit", Json::object());
    session->layout = document.value("layout", Json::object());
    if (!session->ops.is_array() || !session->redo.is_array()) {
        if (error) *error = "stored session ops must be arrays";
        return false;
    }
    return true;
}

bool LoadSessionRevision(const std::string& work_directory, const std::string& digest,
                         Json* revision, std::string* error) {
    if (digest.size() != 64 || !std::all_of(digest.begin(), digest.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) {
        if (error) *error = "invalid revision digest";
        return false;
    }
    const auto path = fs::path(work_directory) / "cpp-engine" / "revisions" / (digest + ".json");
    std::ifstream input(path, std::ios::binary);
    if (!input) { if (error) *error = "cannot read revision " + digest; return false; }
    std::ostringstream buffer; buffer << input.rdbuf();
    const auto text = buffer.str();
    if (sigflow::sync::Sha256Hex(text) != digest) {
        if (error) *error = "revision digest mismatch: " + digest;
        return false;
    }
    try {
        auto parsed = Json::parse(text);
        if (!parsed.is_object() || parsed.value("schema", std::string{}) != "sigflow.sgraph-revision/1")
            throw std::invalid_argument("unsupported revision schema");
        if (revision) *revision = std::move(parsed);
    } catch (const std::exception& e) {
        if (error) *error = std::string("invalid revision: ") + e.what();
        return false;
    }
    if (error) error->clear();
    return true;
}

bool StoreSessionRevision(const std::string& work_directory, const StoredSession& session,
                          std::string* digest, std::string* error) {
    Json revision = {{"schema", "sigflow.sgraph-revision/1"},
        {"snapshot_id", session.snapshot_id}, {"base_version", session.base_version},
        {"draft_id", session.draft_id}, {"ir_revision_id", session.ir_revision_id},
        {"component_library_id", session.component_library_id},
        {"component_library_version", session.component_library_version},
        {"component_library_digest", session.component_library_digest},
        {"revision", session.revision},
        {"op_seq", session.op_seq}, {"ops", session.ops}, {"redo", session.redo}};
    const auto text = revision.dump();
    const auto hash = sigflow::sync::Sha256Hex(text);
    const auto dir = fs::path(work_directory) / "cpp-engine" / "revisions";
    const auto path = dir / (hash + ".json");
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) { if (error) *error = "cannot create revision directory: " + ec.message(); return false; }
    static std::atomic_uint64_t sequence{0};
    const auto nonce = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                       "-" + std::to_string(sequence.fetch_add(1));
    const auto staging = dir / ("staging-" + nonce + ".tmp");
    {
        std::ofstream out(staging, std::ios::binary | std::ios::trunc);
        if (!out) { if (error) *error = "cannot write staged revision"; return false; }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
        if (!out) { if (error) *error = "cannot finish staged revision"; return false; }
    }
    // Hard-link publication is create-if-absent: never replace a corrupt or
    // concurrently published immutable object. Both paths share one directory.
    fs::create_hard_link(staging, path, ec);
    std::error_code cleanup_error;
    fs::remove(staging, cleanup_error);
    if (ec && !fs::exists(path)) {
        if (error) *error = "cannot publish immutable revision: " + ec.message();
        return false;
    }
    Json existing;
    if (!LoadSessionRevision(work_directory, hash, &existing, error) || existing != revision) return false;
    if (digest) *digest = hash;
    return true;
}

bool SaveStoredSession(const std::string& work_directory, const StoredSession& session,
                       std::string* error) {
    // Test-only fault injection, the same convention the transaction layer uses
    // (SGRAPH_TXN_FAULT): "before" fails before anything is written, "publish"
    // fails after the staged document exists but before it replaces the live one.
    const char* injected = std::getenv("SGRAPH_SESSION_FAULT");
    const std::string fault = (injected && *injected) ? injected : std::string{};
    if (fault == "before") {
        if (error) *error = "injected session save fault (before)";
        return false;
    }
    StoredSession previous;
    bool previous_present = false;
    if (!LoadStoredSession(work_directory, &previous, &previous_present, error)) return false;
    std::string revision_digest;
    if (!StoreSessionRevision(work_directory, session, &revision_digest, error)) return false;
    const auto path = SessionPath(work_directory);
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        if (error) *error = "cannot create the session directory: " + ec.message();
        return false;
    }
    auto staging = path;
    staging += ".tmp";
    {
        std::ofstream output(staging, std::ios::binary | std::ios::trunc);
        if (!output) {
            if (error) *error = "cannot write " + staging.generic_string();
            return false;
        }
        auto document = session.ToJson();
        document["revision_digest"] = revision_digest;
        const std::string text = document.dump(2);
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.flush();
        if (!output) {
            if (error) *error = "failed writing " + staging.generic_string();
            return false;
        }
    }
#if defined(_WIN32)
    if (fault == "publish") {
        if (error) *error = "injected session save fault (publish)";
        return false;
    }
    if (!::MoveFileExW(staging.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (error) *error = "cannot publish " + path.generic_string();
        return false;
    }
#else
    if (fault == "publish") {
        if (error) *error = "injected session save fault (publish)";
        return false;
    }
    if (std::rename(staging.c_str(), path.c_str()) != 0) {
        if (error) *error = "cannot publish " + path.generic_string();
        return false;
    }
#endif
    return true;
}

bool LoadStoredSession(const std::string& work_directory, StoredSession* session,
                       bool* present, std::string* error) {
    if (present) *present = false;
    const auto path = SessionPath(work_directory);
    std::error_code ec;
    if (!fs::exists(path, ec)) return true;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (error) *error = "cannot read " + path.generic_string();
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    Json document;
    try {
        document = Json::parse(buffer.str());
    } catch (const std::exception& exception) {
        if (error) *error = std::string("stored session is not valid JSON: ") + exception.what();
        return false;
    }
    if (!StoredSession::FromJson(document, session, error)) return false;
    if (document.contains("revision_digest")) {
        if (!document.at("revision_digest").is_string()) {
            if (error) *error = "stored session revision digest is not a string";
            return false;
        }
        Json revision;
        if (!LoadSessionRevision(work_directory, document.at("revision_digest").get<std::string>(),
                                 &revision, error)) return false;
        const Json expected = {{"schema", "sigflow.sgraph-revision/1"},
            {"snapshot_id", session->snapshot_id}, {"base_version", session->base_version},
            {"draft_id", session->draft_id},
            {"ir_revision_id", session->ir_revision_id},
            {"component_library_id", session->component_library_id},
            {"component_library_version", session->component_library_version},
            {"component_library_digest", session->component_library_digest},
            {"revision", session->revision},
            {"op_seq", session->op_seq}, {"ops", session->ops}, {"redo", session->redo}};
        if (revision != expected) {
            if (error) *error = "stored session does not match its immutable revision";
            return false;
        }
    }
    if (present) *present = true;
    return true;
}

std::string DescribeForeignSession(const nlohmann::json& document) {
    if (!document.is_object()) return "the session document is not a JSON object";
    const std::string schema = document.value("schema", std::string{});
    if (schema == "sigflow.sgraph-session/1")
        return {};  // the Python single-graph session: importable read-only
    if (schema == kStoredSessionSchema) return {};
    if (schema.empty()) return "the session document has no schema field";
    return "unsupported session schema: " + schema;
}


namespace {

bool ReadText(const fs::path& path, std::string* text) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *text = buffer.str();
    return true;
}

}  // namespace

bool ImportLegacySession(const std::string& legacy_work, const std::string& target_work,
                         LegacyImport* result) {
    LegacyImport local;
    LegacyImport* out = result ? result : &local;
    *out = LegacyImport{};
    const fs::path legacy(legacy_work);
    std::error_code ec;
    if (!fs::is_directory(legacy, ec)) {
        out->reason = "the legacy work directory does not exist";
        return false;
    }
    const auto session_path = legacy / "session.json";
    std::string session_text;
    if (!ReadText(session_path, &session_text)) {
        out->reason = "the legacy work directory has no session.json";
        return false;
    }
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(session_text);
    } catch (const std::exception& exception) {
        out->reason = std::string("the legacy session is not valid JSON: ") + exception.what();
        return false;
    }
    const std::string foreign = DescribeForeignSession(document);
    if (!foreign.empty()) {
        out->reason = foreign;
        return false;
    }

    const auto stamp = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto directory = fs::path(target_work) / "cpp-engine" / "legacy-import" / ("py-" + stamp);
    fs::create_directories(directory / "files", ec);
    if (ec) {
        out->reason = "cannot create the import directory: " + ec.message();
        return false;
    }

    std::vector<fs::path> candidates{session_path, legacy / "draft.json", legacy / "layout.json",
                                     legacy / "candidate.json", legacy / "verify.json"};
    if (fs::is_symlink(legacy / "transactions", ec)) {
        out->reason = "legacy transactions directory is a symlink";
        return false;
    }
    if (fs::is_directory(legacy / "transactions", ec)) {
        for (const auto& item : fs::directory_iterator(legacy / "transactions", ec)) {
            if (ec) break;
            if (item.is_symlink()) {
                out->reason = "legacy transaction directory is a symlink: " + item.path().generic_string();
                return false;
            }
            if (!item.is_directory()) continue;
            const auto journal = item.path() / "journal.json";
            if (fs::exists(journal, ec)) candidates.push_back(journal);
        }
        if (ec) {
            out->reason = "cannot enumerate legacy transactions: " + ec.message();
            return false;
        }
    }
    std::sort(candidates.begin(), candidates.end());

    nlohmann::json copied = nlohmann::json::array();
    for (const auto& path : candidates) {
        std::string text;
        if (!fs::exists(path, ec)) continue;
        if (fs::is_symlink(path, ec) || !ReadText(path, &text)) {
            out->reason = "cannot safely read legacy file: " + path.generic_string();
            return false;
        }
        const auto relative_path = path.lexically_relative(legacy);
        if (relative_path.empty() || relative_path.is_absolute() ||
            std::any_of(relative_path.begin(), relative_path.end(), [](const fs::path& part) {
                return part == "..";
            })) {
            out->reason = "legacy file is outside the import root";
            return false;
        }
        const auto relative = relative_path.generic_string();
        const auto destination = directory / "files" / relative_path;
        fs::create_directories(destination.parent_path(), ec);
        if (ec) {
            out->reason = "cannot create import directory for " + relative + ": " + ec.message();
            return false;
        }
        std::ofstream output(destination, std::ios::binary | std::ios::trunc);
        if (!output) {
            out->reason = "cannot copy " + relative + " into the import directory";
            return false;
        }
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.close();
        std::string copied_text;
        if (!output || !ReadText(destination, &copied_text) || copied_text != text) {
            out->reason = "failed to verify copied legacy file: " + relative;
            return false;
        }
        copied.push_back({{"source", relative},
                          {"copy", destination.generic_string()},
                          {"sha256", ::sigflow::sync::Sha256Hex(text)},
                          {"bytes", text.size()}});
    }

    nlohmann::json draft_ops = nlohmann::json::array();
    if (fs::exists(legacy / "draft.json", ec)) {
        std::string draft_text;
        if (ReadText(legacy / "draft.json", &draft_text)) {
            try {
                const auto draft = nlohmann::json::parse(draft_text);
                draft_ops = draft.value("ops", nlohmann::json::array());
            } catch (const std::exception&) {
                out->reason = "the legacy draft is not valid JSON; it was copied but not read";
            }
        }
    }

    nlohmann::json report = {
        {"schema", "sigflow.sgraph-legacy-import/1"},
        {"source", legacy.generic_string()},
        {"directory", directory.generic_string()},
        {"session_schema", document.value("schema", std::string{})},
        {"config_path", document.value("config_path", std::string{})},
        {"snapshot", document.value("snapshot", nlohmann::json::object())},
        {"draft_ops", draft_ops.size()},
        {"draft_backup", (directory / "files" / "draft.json").generic_string()},
        {"copied", copied},
        // A read-only import on purpose: adopting Python draft intents without
        // re-verifying them would move unverified operations into a new writer.
        {"adopted", false},
        {"adoptable", false},
        {"reason",
         "read-only import: the legacy session, draft, layout, candidate, verification and "
         "journals were copied with hashes so the work can be inspected and re-applied after "
         "opening the project; the C++ engine does not adopt unverified legacy draft intents"}};
    out->report = report;
    const auto record = directory / "import.json";
    {
        std::ofstream output(record, std::ios::binary | std::ios::trunc);
        if (!output) {
            out->reason = "cannot write the import record";
            return false;
        }
        const std::string text = report.dump(2);
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    out->ok = true;
    out->importable = true;
    out->record_path = record.generic_string();
    return true;
}

}  // namespace sigflow::graph_edit
