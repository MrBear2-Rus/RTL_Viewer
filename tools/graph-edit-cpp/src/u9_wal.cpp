#include "graph_edit/u9_wal.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

namespace fs = std::filesystem;

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kWalSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

std::string Digest(const std::string& text) { return sigflow::sync::Sha256Hex(text); }

bool ReadFile(const std::string& path, std::string* out) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *out = buffer.str();
    return true;
}

bool WriteFile(const std::string& path, const std::string& bytes) {
    std::error_code ec;
    const fs::path parent = fs::path(path).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

// The journal path for a directory.
fs::path JournalPath(const std::string& journal_dir) {
    return fs::path(journal_dir) / "wal.json";
}

bool Persist(const std::string& journal_dir, const Json& journal, std::string* error) {
    const fs::path path = JournalPath(journal_dir);
    if (!WriteFile(path.string(), journal.dump(2))) {
        if (error) *error = "cannot write " + path.string();
        return false;
    }
    return true;
}

bool LoadJournal(const std::string& journal_dir, Json* journal, std::string* error) {
    std::string text;
    if (!ReadFile(JournalPath(journal_dir).string(), &text)) {
        if (error) *error = "no journal in " + journal_dir;
        return false;
    }
    Json parsed = Json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        if (error) *error = "the journal is not readable";
        return false;
    }
    *journal = parsed;
    return true;
}

}  // namespace

Json BeginWal(const Json& request) {
    if (!request.is_object()) {
        return Refusal("wal.no_files", "the request must be an object");
    }
    const std::string journal_dir = request.value("journal_dir", "");
    if (journal_dir.empty()) {
        return Refusal("wal.journal_unwritable", "a journal directory is required");
    }
    const Json files = request.value("files", Json::array());
    if (!files.is_array() || files.empty()) {
        return Refusal("wal.no_files", "there is nothing to journal");
    }
    std::error_code ec;
    fs::create_directories(journal_dir, ec);
    if (!fs::exists(journal_dir)) {
        return Refusal("wal.journal_unwritable",
                       "cannot create the journal directory " + journal_dir);
    }

    Json entries = Json::array();
    std::vector<std::string> order;
    for (const auto& item : files) {
        if (!item.is_object()) continue;
        const std::string path = item.value("path", "");
        const std::string action = item.value("action", "replace");
        if (path.empty()) continue;
        if (action != "replace" && action != "add" && action != "delete") {
            return Refusal("wal.bad_action", "'" + action + "' is not a file action");
        }
        std::string current;
        const bool exists = ReadFile(path, &current);
        if (action != "add" && !exists) {
            return Refusal("wal.missing_file",
                           "the journal cannot " + action + " a file that is not there: " +
                               path);
        }
        if (action == "add" && exists) {
            return Refusal("wal.file_exists",
                           "the journal would add " + path + ", but it already exists");
        }
        const std::string new_text = item.value("new_text", "");
        entries.push_back({{"path", path},
                           {"action", action},
                           {"old_digest", exists ? Digest(current) : std::string()},
                           {"new_digest", action == "delete" ? std::string()
                                                             : Digest(new_text)},
                           {"new_text", new_text},
                           {"backup", std::string()},
                           {"backed_up", false},
                           {"applied", false},
                           {"index", static_cast<int>(entries.size())}});
        order.push_back(path);
    }
    if (entries.empty()) {
        return Refusal("wal.no_files", "no file survived validation");
    }

    Json order_list = Json::array();
    for (const auto& path : order) order_list.push_back(path);
    Json journal = {{"schema", kWalSchema},
                    {"ok", true},
                    {"phase", "begun"},
                    {"journal_dir", journal_dir},
                    {"entries", entries},
                    {"order", order_list},
                    {"guarantee", "recoverable"},
                    {"atomicity", "not physical"},
                    {"note", "a multi-file change on a filesystem is recoverable, not "
                             "atomic: the journal makes the outcome knowable, it does not "
                             "make it instant"}};
    std::string error;
    if (!Persist(journal_dir, journal, &error)) {
        return Refusal("wal.journal_unwritable", error);
    }
    journal["journal"] = JournalPath(journal_dir).string();
    return journal;
}

Json CommitWal(const Json& wal) {
    if (!wal.is_object() || wal.value("phase", "") != "begun") {
        return Refusal("wal.not_open", "the journal is not open");
    }
    Json journal = wal;
    const std::string journal_dir = journal.value("journal_dir", "");
    int applied = 0;
    for (auto& entry : journal["entries"]) {
        if (!entry.is_object()) continue;
        const std::string path = entry.value("path", "");
        const std::string action = entry.value("action", "replace");
        // 1. Back up before touching anything.
        if (action != "add") {
            const std::string backup =
                (fs::path(journal_dir) / ("backup-" + std::to_string(applied))).string();
            std::string current;
            if (!ReadFile(path, &current)) {
                return Refusal("wal.backup_failed", "cannot read " + path + " to back it up");
            }
            if (!WriteFile(backup, current)) {
                return Refusal("wal.backup_failed", "cannot write the backup for " + path);
            }
            entry["backup"] = backup;
        }
        entry["backed_up"] = true;
        journal["phase"] = "backed_up";
        std::string error;
        if (!Persist(journal_dir, journal, &error)) return Refusal("wal.journal_unwritable", error);

        // 2. Apply, in the recorded order.
        bool ok = true;
        if (action == "delete") {
            std::error_code ec;
            ok = fs::remove(path, ec) || !ec;
        } else {
            ok = WriteFile(path, entry.value("new_text", ""));
        }
        if (!ok) {
            return Refusal("wal.write_failed", "cannot apply the change to " + path,
                           {{"applied", applied}});
        }
        entry["applied"] = true;
        ++applied;
        journal["phase"] = "applying";
        if (!Persist(journal_dir, journal, &error)) {
            return Refusal("wal.journal_unwritable", error);
        }
    }
    journal["phase"] = "committed";
    journal["applied"] = applied;
    std::string error;
    if (!Persist(journal_dir, journal, &error)) return Refusal("wal.journal_unwritable", error);
    journal["ok"] = true;
    return journal;
}

Json InspectWal(const Json& wal) {
    const std::string journal_dir = wal.is_object() ? wal.value("journal_dir", "")
                                                    : std::string();
    Json journal;
    std::string error;
    if (!LoadJournal(journal_dir, &journal, &error)) {
        return Refusal("wal.no_journal", error);
    }
    Json entries = Json::array();
    int backed_up = 0;
    int applied = 0;
    for (const auto& entry : journal.value("entries", Json::array())) {
        if (!entry.is_object()) continue;
        const bool was_backed = entry.value("backed_up", false);
        const bool was_applied = entry.value("applied", false);
        if (was_backed) ++backed_up;
        if (was_applied) ++applied;
        entries.push_back({{"path", entry.value("path", "")},
                           {"action", entry.value("action", "")},
                           {"backed_up", was_backed},
                           {"applied", was_applied},
                           {"backup", entry.value("backup", "")}});
    }
    return {{"schema", kWalSchema},
            {"ok", true},
            {"phase", journal.value("phase", "")},
            {"entries", entries},
            {"counts", {{"entries", entries.size()},
                        {"backed_up", backed_up},
                        {"applied", applied}}},
            {"guarantee", journal.value("guarantee", "")},
            {"atomicity", journal.value("atomicity", "")}};
}

Json RecoverWal(const Json& wal) {
    const std::string journal_dir = wal.is_object() ? wal.value("journal_dir", "")
                                                    : std::string();
    Json journal;
    std::string error;
    if (!LoadJournal(journal_dir, &journal, &error)) {
        return Refusal("wal.no_journal", error);
    }
    const Json entries = journal.value("entries", Json::array());
    int total = 0;
    int applied = 0;
    for (const auto& entry : entries) {
        if (!entry.is_object()) continue;
        ++total;
        if (entry.value("applied", false)) ++applied;
    }
    if (applied == total) {
        return {{"schema", kWalSchema},
                {"ok", true},
                {"decision", "completed"},
                {"total", total},
                {"applied", applied},
                {"note", "every entry was applied; the journal is closed"}};
    }
    if (applied == 0) {
        return {{"schema", kWalSchema},
                {"ok", true},
                {"decision", "nothing_to_do"},
                {"total", total},
                {"applied", 0},
                {"note", "nothing was applied, so the sources are as they were"}};
    }
    // A partial application: put the backups back.  This is the case the journal exists for.
    Json restored = Json::array();
    Json failed = Json::array();
    for (const auto& entry : entries) {
        if (!entry.is_object()) continue;
        if (!entry.value("applied", false)) continue;
        const std::string path = entry.value("path", "");
        const std::string backup = entry.value("backup", "");
        const std::string action = entry.value("action", "");
        if (action == "add") {
            // The file did not exist before: remove it again.
            std::error_code ec;
            fs::remove(path, ec);
            restored.push_back({{"path", path}, {"action", "removed_add"}});
            continue;
        }
        std::string bytes;
        if (backup.empty() || !ReadFile(backup, &bytes)) {
            failed.push_back({{"path", path}, {"reason", "no backup"}});
            continue;
        }
        if (!WriteFile(path, bytes)) {
            failed.push_back({{"path", path}, {"reason", "cannot restore"}});
            continue;
        }
        restored.push_back({{"path", path}, {"action", "restored"}});
    }
    return {{"schema", kWalSchema},
            {"ok", failed.empty()},
            {"decision", "rollback"},
            {"total", total},
            {"applied", applied},
            {"restored", restored},
            {"failed", failed},
            {"note", failed.empty()
                         ? "a partial application was rolled back from the backups; the "
                           "sources are back to their previous bytes"
                         : "a partial application could not be fully rolled back, and the "
                           "failed files are listed rather than hidden"}};
}

}  // namespace sigflow::graph_edit
