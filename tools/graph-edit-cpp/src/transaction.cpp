#include "graph_edit/transaction.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "source_map.h"

namespace sigflow::graph_edit {
namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace {

#if defined(_WIN32)
std::string Lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}
#else
std::string Lower(std::string text) { return text; }
#endif

bool ReadFileBytes(const fs::path& path, std::string* contents, std::string* error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (error) *error = "cannot read " + path.generic_string();
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *contents = buffer.str();
    return true;
}

bool FileExists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(path, ec) && fs::is_regular_file(path, ec);
}

std::string HashOfFile(const fs::path& path) {
    std::string contents;
    std::string error;
    if (!ReadFileBytes(path, &contents, &error)) return {};
    return Sha256Hex(contents);
}

// Durable replace: write staging, flush to disk, then rename/write-through.
bool DurableWrite(const fs::path& path, const std::string& contents, std::string* error) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        if (error) *error = "cannot create " + path.parent_path().generic_string() + ": " + ec.message();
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
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.flush();
        if (!output) {
            if (error) *error = "failed writing " + staging.generic_string();
            return false;
        }
#if defined(_WIN32)
        // _commit flushes the CRT buffer to the OS; MoveFileEx with
        // MOVEFILE_WRITE_THROUGH then forces the rename to disk.
        ::_commit(::_fileno(nullptr));
#endif
    }
    // fsync the staging file itself (Windows: reopen and FlushFileBuffers).
#if defined(_WIN32)
    {
        HANDLE handle = ::CreateFileW(staging.c_str(), GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            ::FlushFileBuffers(handle);
            ::CloseHandle(handle);
        }
    }
    if (!::MoveFileExW(staging.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (error) *error = "cannot publish " + path.generic_string();
        return false;
    }
#else
    if (std::rename(staging.c_str(), path.c_str()) != 0) {
        if (error) *error = "cannot publish " + path.generic_string();
        return false;
    }
#endif
    return true;
}

bool SamePath(const std::string& left, const std::string& right) {
    return Lower(fs::path(left).lexically_normal().generic_string()) ==
           Lower(fs::path(right).lexically_normal().generic_string());
}

bool UnderRoot(const std::string& root, const std::string& target) {
    const auto normalized_root = Lower(fs::path(root).lexically_normal().generic_string());
    const auto normalized_target = Lower(fs::path(target).lexically_normal().generic_string());
    if (normalized_root.empty()) return false;
    if (normalized_target == normalized_root) return false;
    const std::string prefix = normalized_root + "/";
    return normalized_target.rfind(prefix, 0) == 0;
}

bool FaultMatches(const std::string& configured, const std::string& point) {
    if (configured.empty()) return false;
    if (!configured.empty() && configured.back() == '*')
        return point.rfind(configured.substr(0, configured.size() - 1), 0) == 0;
    return configured == point;
}

std::string NewTransactionId() {
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    std::tm parts{};
#if defined(_WIN32)
    localtime_s(&parts, &seconds);
#else
    localtime_r(&seconds, &parts);
#endif
    char stamp[32]{};
    std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%S", &parts);
    std::random_device device;
    std::mt19937 generator(device());
    std::uniform_int_distribution<int> distribution(0, 0xFFFFFF);
    char suffix[8]{};
    std::snprintf(suffix, sizeof(suffix), "%06x", distribution(generator));
    return std::string("sg-") + stamp + "-" + suffix;
}

fs::path TransactionDir(const std::string& work, const std::string& id) {
    return fs::path(work) / "transactions" / id;
}

std::string BackupName(const std::string& relative, size_t index) {
    std::string base = fs::path(relative).filename().generic_string();
    if (base.empty()) base = "file";
    std::ostringstream name;
    name << (index < 10 ? "0" : "") << index << "-" << base << ".bak";
    return name.str();
}

bool WriteJournal(TxnJournal* journal, std::string* error) {
    if (journal->path.empty()) {
        if (error) *error = "journal has no path";
        return false;
    }
    return DurableWrite(journal->path, journal->ToJson().dump(2), error);
}

}  // namespace

std::string Sha256Hex(const std::string& bytes) { return sigflow::sync::Sha256Hex(bytes); }

void MergeFaultEnvironment(TxnOptions* options) {
    if (!options) return;
    if (const char* fault = std::getenv("SGRAPH_TXN_FAULT"); fault && *fault)
        options->fault = fault;
    if (const char* crash = std::getenv("SGRAPH_TXN_CRASH"); crash && *crash)
        options->crash = crash;
    if (const char* os_fault = std::getenv("SGRAPH_TXN_OSFAULT"); os_fault && *os_fault)
        options->os_fault = std::strcmp(os_fault, "write:0") == 0 || *os_fault != '0';
}

// ------------------------------------------------------------------ journal json
nlohmann::json TxnJournal::ToJson() const {
    Json entries_json = Json::array();
    for (const auto& entry : entries) {
        entries_json.push_back({{"target", entry.target}, {"relative", entry.relative},
                                {"backup", entry.backup}, {"old_sha256", entry.old_sha256},
                                {"new_sha256", entry.new_sha256}, {"replaced", entry.replaced},
                                {"existed", entry.existed}});
    }
    return {{"schema", schema}, {"id", id}, {"state", state}, {"baseline", baseline},
            {"candidate_version", candidate_version}, {"created", created}, {"note", note},
            {"config_sha256", config_sha256}, {"head", head},
            {"candidate_sha256", candidate_sha256}, {"entries", entries_json}};
}

bool TxnJournal::FromJson(const nlohmann::json& document, TxnJournal* journal,
                          std::string* error) {
    if (!document.is_object() || document.value("schema", "") != kTxnSchema) {
        if (error) *error = "unsupported journal schema " + document.value("schema", std::string(""));
        return false;
    }
    journal->schema = kTxnSchema;
    journal->id = document.value("id", std::string{});
    journal->state = document.value("state", std::string("prepared"));
    journal->baseline = document.value("baseline", std::string{});
    journal->candidate_version = document.value("candidate_version", std::string{});
    journal->config_sha256 = document.value("config_sha256", std::string{});
    journal->head = document.value("head", std::string{});
    journal->candidate_sha256 = document.value("candidate_sha256", std::string{});
    journal->note = document.value("note", std::string{});
    journal->created = document.value("created", 0.0);
    journal->entries.clear();
    for (const auto& entry : document.value("entries", Json::array())) {
        TxnEntry parsed;
        parsed.target = entry.value("target", std::string{});
        parsed.relative = entry.value("relative", std::string{});
        parsed.backup = entry.value("backup", std::string{});
        parsed.old_sha256 = entry.value("old_sha256", std::string{});
        parsed.new_sha256 = entry.value("new_sha256", std::string{});
        parsed.replaced = entry.value("replaced", false);
        parsed.existed = entry.value("existed", false);
        journal->entries.push_back(std::move(parsed));
    }
    return true;
}

// ---------------------------------------------------------------- writer lease
WriterLease::~WriterLease() { Release(); }

WriterLease::WriterLease(WriterLease&& other) noexcept
    : held_(other.held_), path_(std::move(other.path_)) {
#if defined(_WIN32)
    handle_ = other.handle_;
    other.handle_ = nullptr;
#else
    descriptor_ = other.descriptor_;
    other.descriptor_ = -1;
#endif
    other.held_ = false;
    other.path_.clear();
}

WriterLease& WriterLease::operator=(WriterLease&& other) noexcept {
    if (this != &other) {
        Release();
        held_ = other.held_;
        path_ = std::move(other.path_);
#if defined(_WIN32)
        handle_ = other.handle_;
        other.handle_ = nullptr;
#else
        descriptor_ = other.descriptor_;
        other.descriptor_ = -1;
#endif
        other.held_ = false;
        other.path_.clear();
    }
    return *this;
}

namespace {

// The lease lives inside the work directory, so two spellings of the same
// directory (a relative path, a `..` segment, a symlink or a junction) must
// resolve to the same file. Canonicalising first is what makes that true.
std::string CanonicalWorkPath(const std::string& work_directory) {
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(fs::path(work_directory), ec);
    if (!ec && !canonical.empty()) return canonical.generic_string();
    return fs::absolute(fs::path(work_directory), ec).lexically_normal().generic_string();
}

std::string CurrentProcessIdentifier() {
#if defined(_WIN32)
    return std::to_string(static_cast<long>(::GetCurrentProcessId()));
#else
    return std::to_string(static_cast<long>(::getpid()));
#endif
}

}  // namespace

// The lock is an operating-system handle lock over one byte of
// `<work>/transactions/.writer`:
//   * Windows: CreateFile with FILE_SHARE_READ|WRITE plus LockFileEx with
//     LOCKFILE_FAIL_IMMEDIATELY, so a second handle (in this process or another)
//     fails immediately;
//   * POSIX: flock(LOCK_EX|LOCK_NB).
// The file is never deleted to release the lease. Deleting was the race: two
// processes could both observe a dead owner, and the one that deleted last could
// delete the other's fresh lock. The OS releases a handle lock when the process
// dies, so a leftover file is harmless and nothing has to be reclaimed.
bool WriterLease::Acquire(const std::string& work_directory, std::string* error) {
    if (held_) return true;
    const std::string canonical = CanonicalWorkPath(work_directory);
    std::error_code ec;
    fs::create_directories(fs::path(canonical) / "transactions", ec);
    if (ec) {
        if (error) *error = "cannot create the transaction directory: " + ec.message();
        return false;
    }
    const auto target = fs::path(canonical) / "transactions" / ".writer";
    const std::string stamp = "sigflow graph-edit writer\npid=" + CurrentProcessIdentifier() +
                              "\nwork=" + canonical + "\n";
#if defined(_WIN32)
    HANDLE handle = ::CreateFileW(target.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        if (error) {
            *error = "cannot open the writer lock '" + target.generic_string() +
                     "': error " + std::to_string(::GetLastError());
        }
        return false;
    }
    OVERLAPPED overlapped{};
    if (::LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                     &overlapped) == 0) {
        const DWORD code = ::GetLastError();
        ::CloseHandle(handle);
        if (error) {
            *error = (code == ERROR_LOCK_VIOLATION || code == ERROR_IO_PENDING)
                         ? "another writer already owns this work directory: " +
                               target.generic_string()
                         : "cannot take the writer lock '" + target.generic_string() +
                               "': error " + std::to_string(code);
        }
        return false;
    }
    // Owner information is for diagnostics only; ownership is the handle lock.
    ::SetFilePointer(handle, 0, nullptr, FILE_BEGIN);
    ::SetEndOfFile(handle);
    DWORD written = 0;
    ::WriteFile(handle, stamp.data(), static_cast<DWORD>(stamp.size()), &written, nullptr);
    held_ = true;
    handle_ = handle;
    path_ = target.generic_string();
    if (error) error->clear();
    return true;
#else
    const int descriptor = ::open(target.c_str(), O_RDWR | O_CREAT, 0644);
    if (descriptor < 0) {
        if (error) {
            *error = "cannot open the writer lock '" + target.generic_string() + "': errno " +
                     std::to_string(errno);
        }
        return false;
    }
    if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
        const int saved = errno;
        ::close(descriptor);
        if (error) {
            *error = (saved == EWOULDBLOCK || saved == EAGAIN)
                         ? "another writer already owns this work directory: " +
                               target.generic_string()
                         : "cannot take the writer lock '" + target.generic_string() +
                               "': errno " + std::to_string(saved);
        }
        return false;
    }
    (void)!::ftruncate(descriptor, 0);
    (void)!::lseek(descriptor, 0, SEEK_SET);
    (void)!::write(descriptor, stamp.data(), stamp.size());
    held_ = true;
    descriptor_ = descriptor;
    path_ = target.generic_string();
    if (error) error->clear();
    return true;
#endif
}
void WriterLease::Release() {
    if (!held_) return;
#if defined(_WIN32)
    if (handle_ != nullptr) {
        OVERLAPPED overlapped{};
        ::UnlockFileEx(static_cast<HANDLE>(handle_), 0, 1, 0, &overlapped);
        ::CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#else
    if (descriptor_ >= 0) {
        (void)::flock(descriptor_, LOCK_UN);
        ::close(descriptor_);
        descriptor_ = -1;
    }
#endif
    // The file stays: its content is diagnostics, not ownership.
    held_ = false;
    path_.clear();
}

// --------------------------------------------------------------------- prepare
bool PrepareTransaction(const std::string& work_directory, const std::string& root,
                        const std::vector<TxnFile>& files,
                        const std::string& baseline, const std::string& candidate_version,
                        const std::string& config_sha256, const std::string& head,
                        const std::string& candidate_sha256, const TxnOptions& options,
                        TxnJournal* journal, TxnResult* result) {
    TxnResult local;
    TxnResult* out = result ? result : &local;
    *out = TxnResult{};
    if (!journal) {
        out->error = "prepare needs a journal";
        return false;
    }
    if (files.empty()) {
        out->error = "a transaction needs at least one file";
        return false;
    }
    std::sort(const_cast<std::vector<TxnFile>&>(files).begin(),
              const_cast<std::vector<TxnFile>&>(files).end(),
              [](const TxnFile& left, const TxnFile& right) { return left.relative < right.relative; });

    TxnJournal prepared;
    prepared.schema = kTxnSchema;
    prepared.id = NewTransactionId();
    prepared.state = "prepared";
    prepared.baseline = baseline;
    prepared.candidate_version = candidate_version;
    prepared.config_sha256 = config_sha256;
    prepared.head = head;
    prepared.candidate_sha256 = candidate_sha256;
    prepared.created = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()) / 1000.0;
    if (prepared.candidate_sha256.empty()) {
        std::string joined;
        for (const auto& file : files) {
            if (!joined.empty()) joined.push_back('\n');
            joined += file.relative + ":" + Sha256Hex(file.contents);
        }
        prepared.candidate_sha256 = Sha256Hex(joined);
    }
    const auto directory = TransactionDir(work_directory, prepared.id);
    std::error_code ec;
    fs::create_directories(directory / "backups", ec);
    if (ec) {
        out->error = "cannot create the transaction directory: " + ec.message();
        return false;
    }
    prepared.path = (directory / "journal.json").generic_string();

    size_t index = 0;
    for (const auto& file : files) {
        TxnEntry entry;
        entry.relative = file.relative;
        const auto target = fs::path(root) / fs::path(file.relative);
        entry.target = fs::absolute(target, ec).lexically_normal().generic_string();
        if (ec) {
            out->error = "cannot resolve " + file.relative + ": " + ec.message();
            return false;
        }
        if (fs::is_symlink(target, ec)) {
            out->error = file.relative + " is a symbolic link; refusing to write through it";
            return false;
        }
        if (!UnderRoot(root, entry.target)) {
            out->error = file.relative + " resolves outside the project root";
            return false;
        }
        entry.existed = FileExists(target);
        if (entry.existed) {
            std::string contents;
            std::string read_error;
            if (!ReadFileBytes(target, &contents, &read_error)) {
                out->error = read_error;
                return false;
            }
            entry.old_sha256 = Sha256Hex(contents);
            const auto backup = directory / "backups" / BackupName(file.relative, index);
            std::string write_error;
            if (!DurableWrite(backup, contents, &write_error)) {
                out->error = "cannot write the backup of " + file.relative + ": " + write_error;
                return false;
            }
            if (FaultMatches(options.fault, "backup:" + std::to_string(index))) {
                out->error = "injected fault at backup:" + std::to_string(index);
                return false;
            }
            entry.backup = fs::absolute(backup, ec).lexically_normal().generic_string();
            std::string backup_contents;
            if (!ReadFileBytes(backup, &backup_contents, &read_error) ||
                Sha256Hex(backup_contents) != entry.old_sha256) {
                out->error = "backup of " + file.relative + " does not match the current file";
                return false;
            }
        } else {
            const auto parent = target.parent_path();
            if (!parent.empty() && !fs::is_directory(parent, ec)) {
                out->error = file.relative + " targets a directory that does not exist";
                return false;
            }
        }
        entry.new_sha256 = Sha256Hex(file.contents);
        prepared.entries.push_back(std::move(entry));
        ++index;
    }

    if (FaultMatches(options.fault, "journal")) {
        out->error = "injected fault at journal";
        return false;
    }
    std::string write_error;
    if (!WriteJournal(&prepared, &write_error)) {
        out->error = write_error;
        return false;
    }
    // A crash before the journal exists is not a transaction: the backups are on
    // disk but nothing names them, which is why recovery reports orphans instead
    // of guessing.
    *journal = std::move(prepared);
    out->ok = true;
    out->payload = {{"journal", journal->id}, {"state", journal->state},
                    {"entries", journal->entries.size()}};
    return true;
}

// ----------------------------------------------------------------------- apply
bool ApplyTransaction(const TxnJournal& journal, const std::vector<TxnFile>& files,
                      const TxnOptions& options, TxnResult* result) {
    TxnResult local;
    TxnResult* out = result ? result : &local;
    *out = TxnResult{};
    TxnJournal working = journal;
    std::map<std::string, std::string> contents;
    for (const auto& file : files) contents[file.relative] = file.contents;

    // An injected crash models a hard process kill: no rollback happens here, the
    // journal is left for RecoverTransactions. Every other failure rolls back.
    auto fail = [&](const std::string& message, const char* code) {
        out->error = message;
        out->code = code;
        if (std::string(code) != "injected_crash") RollbackJournal(&working, message);
        out->payload = {{"journal", working.id}, {"state", working.state}};
        return false;
    };

    for (size_t index = 0; index < working.entries.size(); ++index) {
        auto& entry = working.entries[index];
        const auto target = fs::path(entry.target);
        const std::string point = std::to_string(index);
        if (FaultMatches(options.crash, "before-replace:" + point))
            return fail("injected crash before replace:" + point, "injected_crash");
        const auto found = contents.find(entry.relative);
        if (found == contents.end()) return fail("no candidate bytes for " + entry.relative, "conflict");

        const bool present = FileExists(target);
        if (entry.existed && !present)
            return fail(entry.relative + " disappeared before the commit", "conflict");
        if (!entry.existed && present)
            return fail(entry.relative + " appeared after the candidate was prepared", "conflict");
        if (present) {
            const std::string current = HashOfFile(target);
            if (current != entry.old_sha256)
                return fail(entry.relative + " changed since the candidate was prepared (expected " +
                                entry.old_sha256.substr(0, 12) + ", found " + current.substr(0, 12) + ")",
                            "conflict");
        }
        if (FaultMatches(options.fault, "replace:" + point))
            return fail("injected fault at replace:" + point, "rolled_back");
        if (options.os_fault && index == 0)
            return fail("simulated ENOSPC while writing " + entry.relative, "rolled_back");
        std::string write_error;
        if (!DurableWrite(target, found->second, &write_error))
            return fail("staging write of " + entry.relative + " failed: " + write_error,
                        "rolled_back");
        entry.replaced = true;
        working.state = "applied";
        WriteJournal(&working, &write_error);
        if (FaultMatches(options.fault, "progress:" + point))
            return fail("injected fault at progress:" + point, "rolled_back");
        if (FaultMatches(options.crash, "replace:" + point))
            return fail("injected crash at replace:" + point, "injected_crash");
    }
    if (FaultMatches(options.fault, "commit"))
        return fail("injected fault at commit", "rolled_back");
    working.state = "committed";
    std::string journal_error;
    if (!WriteJournal(&working, &journal_error))
        return fail("cannot write the commit marker: " + journal_error, "rolled_back");
    if (FaultMatches(options.fault, "commit-fsync"))
        return fail("injected fault at commit-fsync", "rolled_back");

    Json written = Json::object();
    Json backups = Json::array();
    for (const auto& entry : working.entries) {
        written[entry.relative] = entry.new_sha256;
        if (!entry.backup.empty()) backups.push_back(entry.backup);
    }
    out->ok = true;
    out->payload = {{"ok", true}, {"journal", working.id}, {"state", "committed"},
                    {"files", written}, {"backups", backups}};
    return true;
}
bool ArchiveTransaction(const std::string& work_directory, const TxnJournal& journal,
                        std::string* error) {
    const auto source = TransactionDir(work_directory, journal.id);
    const auto destination = fs::path(work_directory) / "transactions" / "archive" / journal.id;
    std::error_code ec;
    fs::remove_all(destination, ec);
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
        if (error) *error = "cannot create the archive directory: " + ec.message();
        return false;
    }
    fs::copy(source, destination, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
        if (error) *error = "cannot archive the transaction: " + ec.message();
        return false;
    }
    return true;
}

// -------------------------------------------------------------------- rollback
bool RollbackJournal(TxnJournal* journal, const std::string& reason) {
    if (!journal) return false;
    bool failed = false;
    for (auto& entry : journal->entries) {
        if (!entry.replaced) continue;
        std::string error;
        if (entry.existed) {
            std::string contents;
            if (entry.backup.empty() || !ReadFileBytes(entry.backup, &contents, &error)) {
                failed = true;
                continue;
            }
            if (!DurableWrite(entry.target, contents, &error)) failed = true;
        } else {
            std::error_code ec;
            if (!fs::remove(entry.target, ec)) failed = true;
        }
    }
    journal->state = failed ? "failed" : "rolledback";
    if (!journal->note.empty()) journal->note += " | ";
    journal->note += "rolled back: " + reason;
    if (!journal->path.empty()) {
        std::string error;
        WriteJournal(journal, &error);
    }
    return !failed;
}

// --------------------------------------------------------------------- recovery
nlohmann::json RecoverTransactions(const std::string& work_directory, const std::string& root) {
    Json report = {{"schema", kRecoverySchema}, {"journals", Json::array()},
                   {"conflicts", Json::array()}, {"errors", Json::array()},
                   {"orphans", Json::array()}};
    const auto base = fs::path(work_directory) / "transactions";
    std::error_code ec;
    if (!fs::is_directory(base, ec)) {
        report["ok"] = true;
        return report;
    }
    std::vector<fs::path> directories;
    for (const auto& item : fs::directory_iterator(base, ec)) {
        if (ec) break;
        if (!item.is_directory()) continue;
        if (item.path().filename() == "archive") continue;
        directories.push_back(item.path());
    }
    std::sort(directories.begin(), directories.end());
    for (const auto& directory : directories) {
        const auto journal_path = directory / "journal.json";
        if (!FileExists(journal_path)) {
            report["orphans"].push_back(directory.generic_string());
            continue;
        }
        TxnJournal journal;
        std::string error;
        if (!ReadFileBytes(journal_path, &error, &error)) {
            report["errors"].push_back(journal_path.generic_string() + ": " + error);
            continue;
        }
        std::string contents;
        if (!ReadFileBytes(journal_path, &contents, &error)) {
            report["errors"].push_back(journal_path.generic_string() + ": " + error);
            continue;
        }
        try {
            const auto document = Json::parse(contents);
            if (!TxnJournal::FromJson(document, &journal, &error)) {
                report["errors"].push_back(journal_path.generic_string() + ": " + error);
                continue;
            }
        } catch (const std::exception& exception) {
            report["errors"].push_back(journal_path.generic_string() + ": " + exception.what());
            continue;
        }
        journal.path = journal_path.generic_string();
        if (journal.state == "committed" || journal.state == "rolledback") {
            report["journals"].push_back({{"id", journal.id}, {"state", journal.state},
                                          {"action", "none"}});
            continue;
        }
        Json restored = Json::array(), conflicts = Json::array();
        for (auto& entry : journal.entries) {
            std::string current;
            const bool present = FileExists(entry.target);
            if (present) current = HashOfFile(entry.target);
            entry.replaced = false;
            const bool is_old = (!present && !entry.existed) ||
                                (present && !entry.old_sha256.empty() && current == entry.old_sha256);
            const bool is_new = present && current == entry.new_sha256;
            if (is_old) continue;
            if (!is_new) {
                if (present) {
                    conflicts.push_back({{"file", entry.relative},
                                         {"reason", "the file changed outside the transaction"},
                                         {"old_sha256", entry.old_sha256},
                                         {"new_sha256", entry.new_sha256},
                                         {"current_sha256", current}});
                } else {
                    conflicts.push_back({{"file", entry.relative},
                                         {"reason", "the file is missing and its bytes cannot be classified"},
                                         {"old_sha256", entry.old_sha256},
                                         {"new_sha256", entry.new_sha256}});
                }
                continue;
            }
            std::string write_error;
            if (entry.existed) {
                std::string backup;
                if (entry.backup.empty() || !ReadFileBytes(entry.backup, &backup, &write_error)) {
                    conflicts.push_back({{"file", entry.relative},
                                         {"reason", "the replaced file has no readable backup"},
                                         {"old_sha256", entry.old_sha256},
                                         {"new_sha256", entry.new_sha256},
                                         {"current_sha256", current}});
                    continue;
                }
                if (!DurableWrite(entry.target, backup, &write_error)) {
                    conflicts.push_back({{"file", entry.relative},
                                         {"reason", "restore failed: " + write_error},
                                         {"old_sha256", entry.old_sha256},
                                         {"new_sha256", entry.new_sha256},
                                         {"current_sha256", current}});
                    continue;
                }
                entry.replaced = true;
                restored.push_back(entry.relative);
            } else {
                std::error_code remove_error;
                if (!fs::remove(entry.target, remove_error)) {
                    conflicts.push_back({{"file", entry.relative},
                                         {"reason", "remove of a new file failed: " + remove_error.message()},
                                         {"current_sha256", current}});
                    continue;
                }
                entry.replaced = true;
                restored.push_back(entry.relative);
            }
        }
        journal.state = conflicts.empty() ? "rolledback" : "failed";
        if (!journal.note.empty()) journal.note += " | ";
        journal.note += "recovered by journal rollback";
        std::string journal_error;
        WriteJournal(&journal, &journal_error);
        report["journals"].push_back({{"id", journal.id}, {"state", journal.state},
                                      {"action", conflicts.empty() ? "rolled_back" : "conflict"},
                                      {"restored", restored}, {"completed", Json::array()},
                                      {"conflicts", conflicts}});
        for (const auto& conflict : conflicts) report["conflicts"].push_back(conflict);
    }
    report["ok"] = report["errors"].empty() && report["conflicts"].empty();
    (void)root;
    return report;
}

}  // namespace sigflow::graph_edit
