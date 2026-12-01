#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// M6 transaction layer: the only writer of user source files.
//
// It is a C++ implementation of the frozen `sigflow.sgraph-txn/1` /
// `sigflow.sgraph-recovery/1` contracts (docs/single-graph/M0_CPP_ENGINE_CONTRACT.md):
// backups, journal state machine, conditional per-file replacement, idempotent
// recovery that never overwrites third-party bytes, and a single-writer lock.
// The fault-injection environment variables are the same ones the Python gate
// uses (SGRAPH_TXN_FAULT / SGRAPH_TXN_CRASH / SGRAPH_TXN_OSFAULT) so the same
// negative corpora can be replayed against this implementation.

inline constexpr const char* kTxnSchema = "sigflow.sgraph-txn/1";
inline constexpr const char* kRecoverySchema = "sigflow.sgraph-recovery/1";

struct TxnFile {
    std::string relative;  // project-relative path, forward slashes
    std::string contents;  // candidate bytes for that file
};

struct TxnEntry {
    std::string relative;
    std::string target;      // absolute resolved path
    std::string backup;      // absolute backup path, empty for a new file
    std::string old_sha256;  // empty means "did not exist"
    std::string new_sha256;
    bool existed = false;
    bool replaced = false;
};

struct TxnJournal {
    std::string schema = kTxnSchema;
    std::string id;
    std::string state = "prepared";
    std::string baseline;
    std::string candidate_version;
    std::string config_sha256;
    std::string head;
    std::string candidate_sha256;
    std::string note;
    std::string path;
    double created = 0.0;
    std::vector<TxnEntry> entries;

    nlohmann::json ToJson() const;
    static bool FromJson(const nlohmann::json& document, TxnJournal* journal,
                         std::string* error);
};

struct TxnOptions {
    // Explicit fault points; an empty string means "no injection". The
    // environment variables above are merged in by the callers that want them.
    std::string fault;
    std::string crash;      // same vocabulary as `fault`, but no rollback happens
    bool os_fault = false;  // simulate ENOSPC when writing a target
};

struct TxnResult {
    bool ok = false;
    std::string error;
    std::string code;  // "", "conflict", "injected_crash", "rolled_back"
    nlohmann::json payload = nlohmann::json::object();
};

// Single-writer ownership of one work directory. RAII; the second owner in the
// same directory (same process or another one) fails to acquire it.
class WriterLease {
public:
    WriterLease() = default;
    ~WriterLease();
    WriterLease(const WriterLease&) = delete;
    WriterLease& operator=(const WriterLease&) = delete;
    WriterLease(WriterLease&& other) noexcept;
    WriterLease& operator=(WriterLease&& other) noexcept;

    bool Acquire(const std::string& work_directory, std::string* error);
    bool IsHeld() const { return held_; }
    const std::string& Path() const { return path_; }
    void Release();

private:
    bool held_ = false;
    std::string path_;
    // The lock is owned by an operating-system handle, not by the existence of a
    // file: the OS drops it when the process dies, so there is nothing to reclaim
    // and no window in which two writers can both believe they own the directory.
#if defined(_WIN32)
    void* handle_ = nullptr;
#else
    int descriptor_ = -1;
#endif
};

// Reads the fault-injection environment into `options` (test/acceptance only).
void MergeFaultEnvironment(TxnOptions* options);

// Creates backups and writes the journal (state "prepared"). Never touches a
// project source file.
bool PrepareTransaction(const std::string& work_directory, const std::string& root,
                        const std::vector<TxnFile>& files,
                        const std::string& baseline, const std::string& candidate_version,
                        const std::string& config_sha256, const std::string& head,
                        const std::string& candidate_sha256, const TxnOptions& options,
                        TxnJournal* journal, TxnResult* result);

// Replaces every file, re-checking each recorded old hash immediately before the
// replacement. On failure the files already replaced are restored.
bool ApplyTransaction(const TxnJournal& journal, const std::vector<TxnFile>& files,
                      const TxnOptions& options, TxnResult* result);

// Copies a committed transaction directory into transactions/archive/<id>.
bool ArchiveTransaction(const std::string& work_directory, const TxnJournal& journal,
                        std::string* error);

// Restores the files a rolled-back/failed journal reports. Idempotent: journals
// in state committed/rolledback are never touched again.
bool RollbackJournal(TxnJournal* journal, const std::string& reason);

// Classifies and repairs every journal under <work>/transactions.
// Schema "sigflow.sgraph-recovery/1": journals[], conflicts[], errors[], orphans[].
nlohmann::json RecoverTransactions(const std::string& work_directory,
                                   const std::string& root = {});

std::string Sha256Hex(const std::string& bytes);

}  // namespace sigflow::graph_edit
