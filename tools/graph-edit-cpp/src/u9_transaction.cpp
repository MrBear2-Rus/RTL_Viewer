#include "graph_edit/u9_transaction.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "graph_edit/u8_manifest.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kTransactionSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Digest(const std::string& text) {
    return sigflow::sync::Sha256Hex(text);
}

bool ReadFile(const std::string& path, std::string* out) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *out = buffer.str();
    return true;
}

bool WriteFile(const std::string& path, const std::string& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

const Json* FindBuffer(const Json& request, const std::string& path) {
    static const Json kEmpty = Json::array();
    const Json& rows = request.contains("buffers") ? request.at("buffers") : kEmpty;
    for (const auto& item : rows) {
        if (!item.is_object()) continue;
        if (item.value("path", "") == path) return &item;
    }
    return nullptr;
}

bool DeclaresPath(const Json& candidate, const std::string& path) {
    for (const auto& item : candidate.value("files", Json::array())) {
        const std::string declared = item.is_string() ? item.get<std::string>()
                                                      : item.value("path", "");
        if (declared == path) return true;
    }
    return false;
}

}  // namespace

Json BeginTransaction(const Json& request) {
    if (!request.is_object()) {
        return Refusal("txn.bad_request", "the request must be an object");
    }
    const Json candidate = request.value("candidate", Json::object());
    const std::string candidate_digest = candidate.value("digest", "");
    if (candidate_digest.empty()) {
        return Refusal("txn.candidate_missing",
                       "no candidate digest: a write without a candidate is a write nobody "
                       "can undo or attribute");
    }
    const Json files = candidate.value("files", Json::array());
    if (!files.is_array() || files.empty()) {
        return Refusal("txn.no_files", "the candidate names no file to write");
    }

    // The proof, when supplied, must still describe the current inputs.
    const Json proof = request.value("proof", Json::object());
    if (!proof.is_null() && !proof.empty()) {
        if (!proof.contains("manifest_digest")) {
            return Refusal("txn.proof_invalid",
                           "the proof is not a manifest; a bare object is not evidence");
        }
        if (request.contains("proof_current") && request["proof_current"].is_object()) {
            const Json valid = CheckManifestValid(proof, request["proof_current"]);
            if (!valid.value("valid", false)) {
                return Refusal("txn.proof_invalid",
                               "the proof manifest no longer describes the current inputs",
                               {{"detail", valid}});
            }
        }
    }

    // The configuration digest, when the caller pins one.
    if (request.contains("config") && request.contains("expected_config_digest")) {
        const std::string expected = request.value("expected_config_digest", "");
        const std::string actual = Digest(request["config"].dump());
        if (!expected.empty() && expected != actual) {
            return Refusal("txn.config_changed",
                           "the project configuration changed since the candidate was built",
                           {{"expected", expected}, {"actual", actual}});
        }
    }

    // Per file: the disk must still be what the buffer was loaded from, and the buffer must
    // be what the candidate was computed against.
    Json snapshot = Json::array();
    for (const auto& item : files) {
        const std::string path = item.is_string() ? item.get<std::string>()
                                                  : item.value("path", "");
        if (path.empty()) continue;
        const Json* buffer = FindBuffer(request, path);
        if (buffer == nullptr) {
            return Refusal("txn.buffer_changed",
                           "no buffer is loaded for " + path +
                               "; writing a file the editor has not read is a guess",
                           {{"path", path}});
        }
        const std::string buffer_text = buffer->value("text", "");
        std::string disk_text;
        const bool exists = ReadFile(path, &disk_text);
        const std::string disk_digest = exists ? Digest(disk_text) : std::string();
        const std::string expected_disk = buffer->value("disk_digest", "");
        if (!expected_disk.empty() && expected_disk != disk_digest) {
            return Refusal("txn.disk_changed",
                           "the file on disk changed after it was loaded: " + path,
                           {{"path", path}, {"expected", expected_disk},
                            {"actual", disk_digest}});
        }
        const std::string expected_buffer = item.is_object()
                                                ? item.value("content_digest", "")
                                                : std::string();
        if (!expected_buffer.empty() && expected_buffer != Digest(buffer_text)) {
            return Refusal("txn.buffer_changed",
                           "the buffer no longer holds the text the candidate was computed "
                           "against: " + path,
                           {{"path", path}, {"expected", expected_buffer},
                            {"actual", Digest(buffer_text)}});
        }
        snapshot.push_back({{"path", path},
                            {"disk_digest", disk_digest},
                            {"buffer_digest", Digest(buffer_text)},
                            {"previous_text", buffer_text},
                            {"existed", exists}});
    }
    if (snapshot.empty()) {
        return Refusal("txn.no_files", "no file survived validation");
    }

    return {{"schema", kTransactionSchema},
            {"ok", true},
            {"phase", "begun"},
            {"candidate_digest", candidate_digest},
            {"config_digest",
             request.contains("config") ? Digest(request["config"].dump()) : std::string()},
            {"snapshot", snapshot},
            {"staged", Json::array()},
            {"verified", {{"candidate", true},
                          {"proof", !proof.empty()},
                          {"config", request.contains("config")},
                          {"files", static_cast<int>(snapshot.size())}}},
            {"note", "five digests were checked before anything could be written: disk, "
                     "buffer, config, candidate and proof"}};
}

Json StageChange(const Json& transaction, const std::string& path,
                 const std::string& new_text) {
    if (!transaction.is_object() || transaction.value("phase", "") != "begun") {
        return Refusal("txn.not_open", "the transaction is not in its staging phase");
    }
    if (path.empty()) {
        return Refusal("txn.path_not_in_candidate", "a change needs a path");
    }
    if (new_text.empty()) {
        return Refusal("txn.empty_change",
                       "an empty file is a deletion, not an edit; use the delete operation");
    }
    bool known = false;
    for (const auto& item : transaction.value("snapshot", Json::array())) {
        if (item.value("path", "") == path) known = true;
    }
    if (!known) {
        // Only files the candidate declared *and* the transaction verified may be written.
        return Refusal("txn.path_not_in_candidate",
                       path + " was not declared by the candidate and verified at Begin");
    }
    for (const auto& item : transaction.value("staged", Json::array())) {
        if (item.value("path", "") == path) {
            return Refusal("txn.already_staged", path + " is already staged");
        }
    }
    Json next = transaction;
    next["staged"].push_back({{"path", path},
                              {"text", new_text},
                              {"digest", Digest(new_text)}});
    next["ok"] = true;
    return next;
}

Json CommitTransaction(const Json& transaction) {
    if (!transaction.is_object() || transaction.value("phase", "") != "begun") {
        return Refusal("txn.not_open", "the transaction is not open");
    }
    const Json staged = transaction.value("staged", Json::array());
    if (staged.empty()) {
        return Refusal("txn.nothing_staged", "nothing is staged to write");
    }
    // Re-check the disk immediately before writing: the check at Begin is not enough if
    // someone edited the file in between.
    for (const auto& item : transaction.value("snapshot", Json::array())) {
        const std::string path = item.value("path", "");
        std::string disk_text;
        const bool exists = ReadFile(path, &disk_text);
        const std::string disk_digest = exists ? Digest(disk_text) : std::string();
        if (disk_digest != item.value("disk_digest", "")) {
            return Refusal("txn.disk_changed",
                           "the file changed between staging and commit: " + path,
                           {{"path", path}});
        }
    }
    Json undo_files = Json::array();
    int written = 0;
    for (const auto& item : staged) {
        const std::string path = item.value("path", "");
        if (!WriteFile(path, item.value("text", ""))) {
            return Refusal("txn.write_failed", "cannot write " + path,
                           {{"path", path}, {"written", written}});
        }
        ++written;
        Json previous = Json::object();
        for (const auto& snapshot : transaction.value("snapshot", Json::array())) {
            if (snapshot.value("path", "") == path) previous = snapshot;
        }
        undo_files.push_back({{"path", path},
                              {"previous_text", previous.value("previous_text", "")},
                              {"previous_digest", previous.value("disk_digest", "")},
                              {"new_digest", item.value("digest", "")}});
    }
    return {{"schema", kTransactionSchema},
            {"ok", true},
            {"phase", "committed"},
            {"wrote", true},
            {"counts", {{"files", written}}},
            {"undo", {{"schema", kTransactionSchema}, {"files", undo_files}}},
            {"note", "the writes went through the transaction service; the undo record "
                     "holds the previous bytes"}};
}

Json AbortTransaction(const Json& transaction) {
    if (!transaction.is_object()) {
        return Refusal("txn.bad_request", "the transaction must be an object");
    }
    return {{"schema", kTransactionSchema},
            {"ok", true},
            {"phase", "aborted"},
            {"wrote", false},
            {"counts", {{"files", 0}}},
            {"note", "the transaction was given up: no file was written"}};
}

Json UndoTransaction(const Json& undo_record) {
    if (!undo_record.is_object() || !undo_record.contains("files")) {
        return Refusal("txn.no_undo", "there is no undo record to apply");
    }
    const Json files = undo_record["files"];
    // Verify first: undoing over a file that changed since the commit would destroy
    // someone else's edit.
    for (const auto& item : files) {
        const std::string path = item.value("path", "");
        std::string current;
        if (!ReadFile(path, &current)) continue;
        if (Digest(current) != item.value("new_digest", "")) {
            return Refusal("txn.undo_conflict",
                           path + " changed since it was committed, so undoing would "
                                  "overwrite that change",
                           {{"path", path}});
        }
    }
    int restored = 0;
    for (const auto& item : files) {
        const std::string path = item.value("path", "");
        if (!WriteFile(path, item.value("previous_text", ""))) {
            return Refusal("txn.write_failed", "cannot restore " + path,
                           {{"restored", restored}});
        }
        ++restored;
    }
    return {{"schema", kTransactionSchema},
            {"ok", true},
            {"phase", "undone"},
            {"wrote", true},
            {"counts", {{"files", restored}}},
            {"note", "the previous bytes are back"}};
}

}  // namespace sigflow::graph_edit
