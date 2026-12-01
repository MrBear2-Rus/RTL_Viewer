#include "graph_edit/u9_recovery.h"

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
    Json result = {{"schema", kRecoverySchema}, {"ok", false},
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

bool LoadJournal(const Json& wal, Json* journal, std::string* error) {
    if (!wal.is_object()) {
        if (error) *error = "the argument is not a journal reference";
        return false;
    }
    const std::string dir = wal.value("journal_dir", "");
    const fs::path path = fs::path(dir) / "wal.json";
    std::string text;
    if (!ReadFile(path.string(), &text)) {
        if (error) *error = "no journal in " + dir;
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

// The classification of one file: what the disk holds now, against what the journal says.
struct State {
    std::string path;
    std::string action;
    std::string kind;          // old | new | third_party | missing
    std::string current;
    bool journal_applied = false;
};

std::vector<State> Classify(const Json& journal) {
    std::vector<State> states;
    for (const auto& entry : journal.value("entries", Json::array())) {
        if (!entry.is_object()) continue;
        State state;
        state.path = entry.value("path", "");
        state.action = entry.value("action", "replace");
        state.journal_applied = entry.value("applied", false);
        if (state.path.empty()) continue;
        std::string current;
        if (!ReadFile(state.path, &current)) {
            state.kind = "missing";
        } else {
            const std::string digest = Digest(current);
            state.current = current;
            if (digest == entry.value("new_digest", "") && !digest.empty()) {
                state.kind = "new";
            } else if (digest == entry.value("old_digest", "") && !digest.empty()) {
                state.kind = "old";
            } else {
                state.kind = "third_party";
            }
        }
        states.push_back(state);
    }
    return states;
}

}  // namespace

Json ClassifyRecovery(const Json& wal) {
    Json journal;
    std::string error;
    if (!LoadJournal(wal, &journal, &error)) return Refusal("recovery.no_journal", error);
    const std::vector<State> states = Classify(journal);
    Json files = Json::array();
    int old_count = 0, new_count = 0, third = 0, missing = 0;
    for (const auto& state : states) {
        if (state.kind == "old") ++old_count;
        if (state.kind == "new") ++new_count;
        if (state.kind == "third_party") ++third;
        if (state.kind == "missing") ++missing;
        files.push_back({{"path", state.path},
                         {"action", state.action},
                         {"kind", state.kind},
                         {"journal_applied", state.journal_applied}});
    }
    const fs::path journal_dir = journal.value("journal_dir", "");
    Json backups = Json::array();
    for (const auto& entry : journal.value("entries", Json::array())) {
        const std::string backup = entry.value("backup", "");
        if (backup.empty()) continue;
        backups.push_back({{"path", backup}, {"exists", fs::exists(backup)}});
    }
    return {{"schema", kRecoverySchema},
            {"ok", true},
            {"files", files},
            {"journal", {{"phase", journal.value("phase", "")},
                         {"path", (journal_dir / "wal.json").string()},
                         {"kept", fs::exists(journal_dir / "wal.json")}}},
            {"backups", backups},
            {"counts", {{"files", files.size()},
                        {"old", old_count},
                        {"new", new_count},
                        {"third_party", third},
                        {"missing", missing}}}};
}

Json PlanRecovery(const Json& wal) {
    Json journal;
    std::string error;
    if (!LoadJournal(wal, &journal, &error)) return Refusal("recovery.no_journal", error);
    const std::vector<State> states = Classify(journal);
    if (states.empty()) {
        return Refusal("recovery.no_journal", "the journal lists no file");
    }
    Json third_party = Json::array();
    bool any_old = false;
    bool any_new = false;
    for (const auto& state : states) {
        if (state.kind == "third_party") third_party.push_back(state.path);
        if (state.kind == "old") any_old = true;
        if (state.kind == "new") any_new = true;
    }
    if (!third_party.empty()) {
        // Nothing is decided while a file holds someone else's work: the plan stops and
        // names the files so a human can look.
        return {{"schema", kRecoverySchema},
                {"ok", false},
                {"decision", "needs_attention"},
                {"third_party", third_party},
                {"refusal",
                 {{"code", "recovery.third_party"},
                  {"message", std::to_string(third_party.size()) +
                                  " file(s) were edited after the crash; recovering would "
                                  "overwrite work that is not part of this transaction"},
                  {"files", third_party}}}};
    }
    if (!any_old) {
        // Everything is already new: nothing to do, and doing it twice changes nothing.
        return {{"schema", kRecoverySchema},
                {"ok", true},
                {"decision", "no_changes"},
                {"note", "every file already holds the new content, so recovery has nothing "
                         "to do and is safe to repeat"}};
    }
    if (any_new) {
        return {{"schema", kRecoverySchema},
                {"ok", true},
                {"decision", "rollback"},
                {"note", "the transaction is half applied; the backups put it back"}};
    }
    return {{"schema", kRecoverySchema},
            {"ok", true},
            {"decision", "nothing_to_do"},
            {"note", "no file was touched yet, so the sources are as they were"}};
}

Json ApplyRecovery(const Json& wal) {
    Json journal;
    std::string error;
    if (!LoadJournal(wal, &journal, &error)) return Refusal("recovery.no_journal", error);
    Json plan = PlanRecovery(wal);
    if (plan.value("decision", "") == "needs_attention") {
        // Always answer whether anything was written: a caller must not have to infer it.
        plan["applied"] = false;
        return plan;
    }
    if (plan.value("decision", "") == "no_changes" ||
        plan.value("decision", "") == "nothing_to_do") {
        Json result = plan;
        result["applied"] = false;
        result["note"] = "no file was touched; the journal and its backups are kept";
        return result;
    }

    // Roll back: restore the backups of the files that are in their `new` state.
    const std::vector<State> states = Classify(journal);
    Json restored = Json::array();
    Json skipped = Json::array();
    Json failed = Json::array();
    for (const auto& state : states) {
        if (state.kind == "third_party") {
            skipped.push_back({{"path", state.path}, {"reason", "third party content"}});
            continue;
        }
        if (state.kind != "new") continue;
        if (state.action == "add") {
            std::error_code ec;
            fs::remove(state.path, ec);
            restored.push_back({{"path", state.path}, {"action", "removed_add"}});
            continue;
        }
        std::string backup_path;
        for (const auto& entry : journal.value("entries", Json::array())) {
            if (entry.value("path", "") == state.path) backup_path = entry.value("backup", "");
        }
        std::string bytes;
        if (backup_path.empty() || !ReadFile(backup_path, &bytes)) {
            failed.push_back({{"path", state.path}, {"reason", "no backup"}});
            continue;
        }
        if (!WriteFile(state.path, bytes)) {
            failed.push_back({{"path", state.path}, {"reason", "cannot restore"}});
            continue;
        }
        restored.push_back({{"path", state.path}, {"action", "restored"}});
    }
    const fs::path journal_dir = journal.value("journal_dir", "");
    return {{"schema", kRecoverySchema},
            {"ok", failed.empty()},
            {"decision", "rolled_back"},
            {"applied", true},
            {"restored", restored},
            {"skipped", skipped},
            {"failed", failed},
            {"journal", {{"path", (journal_dir / "wal.json").string()},
                         {"kept", fs::exists(journal_dir / "wal.json")}}},
            {"note", failed.empty()
                         ? "the half-applied transaction was rolled back; the journal and "
                           "its backups are kept for audit, and running recovery again now "
                           "reports no_changes"
                         : "some files could not be restored and are listed; the journal is "
                           "kept so the failure stays visible"}};
}

}  // namespace sigflow::graph_edit
