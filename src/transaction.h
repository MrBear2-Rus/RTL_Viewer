#pragma once
// Transaction journal for source edits: a single-file commit is journaled
// before replacement, finalized after a successful rebuild, and recovered on
// the next launch if the process died in between.  Multi-file entries are
// logged in one journal; the filesystem still commits each file separately.
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "source_map.h"
#include "atomic_replace.h"
#include "nlohmann/json.hpp"

namespace sf_txn {

namespace fs = std::filesystem;
using json = nlohmann::json;

struct Entry {
    std::string target;
    std::string backup;
    std::string new_sha256;
};

struct Journal {
    std::string id;
    std::string state;   // prepared | applied | committed | rolledback | failed
    std::string candidate_sha256;
    std::string baseline;
    std::vector<Entry> entries;
};

inline fs::path DefaultDir() {
    if (const char* env = std::getenv("SIGFLOW_TXN_DIR"); env && *env)
        return fs::u8path(env);
#ifdef _WIN32
    if (const wchar_t* local = _wgetenv(L"LOCALAPPDATA"); local && *local)
        return fs::path(local) / "SigFlow" / "RTLViewer" / "transactions";
#endif
    return fs::temp_directory_path() / "sigflow-transactions";
}

inline std::string ReadFile(const fs::path& path, bool* ok = nullptr) {
    std::ifstream in(path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (ok) *ok = static_cast<bool>(in);
    return bytes;
}

inline bool WriteFile(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) return false;
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const bool ok = FlushFileBuffers(file) != 0;
    CloseHandle(file);
    return ok;
#else
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    const bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
#endif
}

inline json ToJson(const Journal& journal) {
    json doc{{"id", journal.id}, {"state", journal.state},
             {"candidate_sha256", journal.candidate_sha256},
             {"baseline", journal.baseline}, {"entries", json::array()}};
    for (const auto& entry : journal.entries)
        doc["entries"].push_back({{"target", entry.target}, {"backup", entry.backup},
                                  {"new_sha256", entry.new_sha256}});
    return doc;
}

inline Journal FromJson(const json& doc) {
    Journal journal;
    journal.id = doc.value("id", std::string());
    journal.state = doc.value("state", std::string());
    journal.candidate_sha256 = doc.value("candidate_sha256", std::string());
    journal.baseline = doc.value("baseline", std::string());
    for (const auto& item : doc.value("entries", json::array())) {
        journal.entries.push_back({item.value("target", std::string()),
                                   item.value("backup", std::string()),
                                   item.value("new_sha256", std::string())});
    }
    return journal;
}

inline bool Write(const Journal& journal, const fs::path& dir, fs::path* file,
                  std::string* error) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        if (error) *error = "cannot create transaction dir: " + ec.message();
        return false;
    }
    const fs::path path = dir / (journal.id + ".json");
    const fs::path temp = dir / (journal.id + ".json.tmp");
    if (!WriteFile(temp, ToJson(journal).dump(2))) {
        if (error) *error = "cannot write transaction journal";
        return false;
    }
    fs::rename(temp, path, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(temp, ignored);
        if (error) *error = "cannot publish transaction journal: " + ec.message();
        return false;
    }
    if (file) *file = path;
    return true;
}

inline bool Remove(const fs::path& file) {
    std::error_code ec;
    fs::remove(file, ec);
    return !ec;
}

/// Restore backups of interrupted (prepared/applied) journals.
/// A target whose bytes no longer match the journaled new_sha256 was changed
/// externally; it is reported and left untouched.
inline bool Recover(const fs::path& dir, std::vector<std::string>* log,
                    std::string* error) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return true;
    for (const auto& item : fs::directory_iterator(dir, ec)) {
        if (!item.is_regular_file() || item.path().extension() != ".json") continue;
        bool ok = false;
        const std::string text = ReadFile(item.path(), &ok);
        if (!ok) continue;
        json doc = json::parse(text, nullptr, false);
        if (doc.is_discarded()) continue;
        Journal journal = FromJson(doc);
        if (journal.state != "prepared" && journal.state != "applied") continue;

        bool conflict = false;
        for (const auto& entry : journal.entries) {
            if (entry.backup.empty()) {
                conflict = true;
                if (log) log->push_back("uncommitted entry kept for " + journal.id);
                continue;
            }
            const fs::path target = fs::u8path(entry.target);
            if (!fs::exists(target, ec) || !fs::exists(entry.backup, ec)) {
                conflict = true;
                if (log) log->push_back("missing file for " + journal.id);
                continue;
            }
            const std::string current = ReadFile(target);
            bool backupReadOk = false;
            const std::string original = ReadFile(entry.backup, &backupReadOk);
            if (backupReadOk && current == original) {
                if (log) log->push_back("already restored " + entry.target);
                continue;
            }
            if (!entry.new_sha256.empty() &&
                sigflow::sync::Sha256Hex(current) != entry.new_sha256) {
                conflict = true;
                if (log) log->push_back("external change kept for " + journal.id + ": " +
                                        entry.target);
                continue;
            }
            bool backupOk = false;
            const std::string previous = ReadFile(entry.backup, &backupOk);
            fs::path recoveryBackup;
            std::string replaceError;
            const std::string expected = sigflow::sync::Sha256Hex(current);
            const auto unchanged = [&]() {
                bool readOk = false;
                const auto bytes = ReadFile(target, &readOk);
                return readOk && sigflow::sync::Sha256Hex(bytes) == expected;
            };
            if (!backupOk || !AtomicReplace(target, previous, unchanged,
                                             &recoveryBackup, &replaceError)) {
                conflict = true;
                if (log) log->push_back("restore failed for " + journal.id + ": " +
                                        entry.target);
            } else if (log) {
                log->push_back("restored " + entry.target + " from " + journal.id);
            }
        }
        if (!conflict) Remove(item.path());
        else if (error) *error = "some transactions need manual recovery";
    }
    return true;
}

inline bool SelfTest(const fs::path& dir, std::string* error) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path target = dir / "target.v";
    const fs::path backup = dir / "target.v.bak";
    const std::string original = "module m; endmodule\n";
    const std::string edited = "module m(input a); endmodule\n";
    WriteFile(target, edited);
    WriteFile(backup, original);

    Journal journal;
    journal.id = "txn-selftest-applied";
    journal.state = "applied";
    journal.entries.push_back({target.string(), backup.string(),
                               sigflow::sync::Sha256Hex(edited)});
    fs::path file;
    if (!Write(journal, dir, &file, error)) return false;
    std::vector<std::string> log;
    if (!Recover(dir, &log, error)) return false;
    if (ReadFile(target) != original) {
        if (error) *error = "recovery did not restore the backup";
        return false;
    }
    if (fs::exists(file, ec)) {
        if (error) *error = "recovered journal was not removed";
        return false;
    }

    // Crash after publishing the prepared journal but before replacement.
    journal.id = "txn-selftest-prepared";
    journal.state = "prepared";
    if (!Write(journal, dir, &file, error)) return false;
    log.clear();
    if (!Recover(dir, &log, error) || ReadFile(target) != original || fs::exists(file)) {
        if (error) *error = "prepared transaction was not safely reconciled";
        return false;
    }
    // Crash after replacement but before the applied journal update.
    WriteFile(target, edited);
    journal.id = "txn-selftest-replace-window";
    if (!Write(journal, dir, &file, error)) return false;
    if (!Recover(dir, &log, error) || ReadFile(target) != original || fs::exists(file)) {
        if (error) *error = "prepared journal did not recover replaced source";
        return false;
    }

    // External modification must be kept and reported, not overwritten.
    WriteFile(target, "external change\n");
    WriteFile(backup, original);
    journal.id = "txn-selftest-conflict";
    if (!Write(journal, dir, &file, error)) return false;
    log.clear();
    std::string conflict;
    Recover(dir, &log, &conflict);
    if (ReadFile(target) != "external change\n") {
        if (error) *error = "external change was overwritten";
        return false;
    }
    if (conflict.empty() || log.empty()) {
        if (error) *error = "conflict was not reported";
        return false;
    }
    Remove(file);
    return true;
}

/// Apply a multi-file edit as one journaled transaction. Files commit one by
/// one (the filesystem has no multi-file atomic replace); on a later failure
/// every already-replaced file is restored from its backup and the journal is
/// marked rolledback.
inline bool Apply(const std::string& id,
                  const std::vector<std::pair<fs::path, std::string>>& files,
                  const std::function<bool()>& baselineCurrent,
                  Journal* result, std::string* error) {
    if (files.empty()) {
        if (error) *error = "empty transaction";
        return false;
    }
    Journal journal;
    journal.id = id;
    journal.state = "prepared";
    for (const auto& [target, bytes] : files)
        journal.entries.push_back({target.string(), "", sigflow::sync::Sha256Hex(bytes)});
    fs::path file;
    if (!Write(journal, DefaultDir(), &file, error)) return false;

    std::vector<std::pair<fs::path, fs::path>> applied;
    for (size_t i = 0; i < files.size(); ++i) {
        fs::path backup;
        if (!AtomicReplace(files[i].first, files[i].second, baselineCurrent, &backup, error)) {
            journal.state = "failed";
            Write(journal, DefaultDir(), nullptr, nullptr);
            for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
                const std::string previous = ReadFile(it->second);
                WriteFile(it->first, previous);
            }
            journal.state = "rolledback";
            Write(journal, DefaultDir(), nullptr, nullptr);
            Remove(file);
            return false;
        }
        journal.entries[i].backup = backup.string();
        journal.state = "applied";
        Write(journal, DefaultDir(), nullptr, nullptr);
        applied.emplace_back(files[i].first, backup);
    }
    if (result) *result = journal;
    return true;
}

inline bool SelfTestMulti(const fs::path& dir, std::string* error) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path a = dir / "a.v";
    const fs::path b = dir / "b.v";
    const std::string a0 = "module a; endmodule\n";
    const std::string b0 = "module b; endmodule\n";
    const std::string a1 = "module a(input x); endmodule\n";
    const std::string b1 = "module b(input x); endmodule\n";
    WriteFile(a, a0);
    WriteFile(b, b0);
    const fs::path oldDir = DefaultDir();
    // Apply normally, then emulate a crash after the first file by leaving the
    // journal applied with a=new, b=old; Recover must restore a and keep b.
    Journal journal;
    journal.id = "txn-selftest-multi";
    journal.state = "applied";
    journal.entries.push_back({a.string(), "", sigflow::sync::Sha256Hex(a1)});
    journal.entries.push_back({b.string(), "", sigflow::sync::Sha256Hex(b1)});
    const fs::path backupA = dir / "a.v.bak";
    WriteFile(backupA, a0);
    journal.entries[0].backup = backupA.string();
    WriteFile(a, a1);   // first file committed
    fs::path file;
    if (!Write(journal, dir, &file, error)) return false;
    std::vector<std::string> log;
    std::string conflict;
    Recover(dir, &log, &conflict);
    if (ReadFile(a) != a0) {
        if (error) *error = "multi-file recovery did not restore the first file";
        return false;
    }
    if (ReadFile(b) != b0) {
        if (error) *error = "multi-file recovery touched an uncommitted file";
        return false;
    }
    if (conflict.empty()) {
        if (error) *error = "multi-file partial commit was not reported";
        return false;
    }
    Remove(file);
    return true;
}

inline bool SelfTestFailure(const fs::path& dir, std::string* error) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path target = dir / "locked.v";
    const std::string original = "module locked; endmodule\n";
    WriteFile(target, original);
#ifdef _WIN32
    HANDLE lock = CreateFileW(target.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot lock the test file";
        return false;
    }
    fs::path backup;
    std::string message;
    const bool replaced = AtomicReplace(target, "module changed; endmodule\n",
                                        [] { return true; }, &backup, &message);
    CloseHandle(lock);
    if (replaced) {
        if (error) *error = "locked file was replaced";
        return false;
    }
    if (ReadFile(target) != original) {
        if (error) *error = "locked file content changed";
        return false;
    }
#else
    fs::permissions(target, fs::perms::owner_read | fs::perms::group_read |
                                fs::perms::others_read, fs::perm_options::replace, ec);
    fs::path backup;
    std::string message;
    const bool replaced = AtomicReplace(target, "module changed; endmodule\n",
                                        [] { return true; }, &backup, &message);
    fs::permissions(target, fs::perms::owner_all, fs::perm_options::replace, ec);
    if (replaced || ReadFile(target) != original) {
        if (error) *error = "read-only file was replaced";
        return false;
    }
#endif
    return true;
}

inline bool CandidateMatches(const std::string& bytes, const std::string& expectedSha256) {
    return !expectedSha256.empty() && sigflow::sync::Sha256Hex(bytes) == expectedSha256;
}

inline bool SelfTestCandidate(const fs::path& dir, std::string* error) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path file = dir / "candidate.v";
    const std::string validated = "module m; endmodule\n";
    const std::string tampered = "module m(input x); endmodule\n";
    WriteFile(file, tampered);
    const std::string expected = sigflow::sync::Sha256Hex(validated);
    if (CandidateMatches(ReadFile(file), expected)) {
        if (error) *error = "tampered candidate was accepted";
        return false;
    }
    WriteFile(file, validated);
    if (!CandidateMatches(ReadFile(file), expected)) {
        if (error) *error = "valid candidate was rejected";
        return false;
    }
    return true;
}

/// Keep the pre-edit bytes as a versioned backup; backup files next to the
/// source are temporary staging artifacts and are moved here after commit.
inline bool ArchiveBackup(const fs::path& backup, const std::string& id,
                          fs::path* archived = nullptr) {
    if (backup.empty()) return false;
    std::error_code ec;
    const fs::path dir = DefaultDir() / "backups";
    fs::create_directories(dir, ec);
    if (ec) return false;
    const fs::path destination = dir / (id + ".bak");
    fs::rename(backup, destination, ec);
    if (ec) {
        fs::copy_file(backup, destination, fs::copy_options::overwrite_existing, ec);
        if (ec) return false;
        fs::remove(backup, ec);
    }
    if (archived) *archived = destination;
    return true;
}

}  // namespace sf_txn
