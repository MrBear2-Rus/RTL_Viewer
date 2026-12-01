// M6 acceptance: transaction journal, backups, conditional replacement, rollback,
// recovery classification and idempotency.
//
// Every case runs against a private temporary project root, so nothing under the
// repository is written. The fault points are the ones the Python gate uses
// (SGRAPH_TXN_FAULT / SGRAPH_TXN_CRASH / SGRAPH_TXN_OSFAULT) and are injected
// through TxnOptions, plus one environment-driven case.
//
// Run: build-local/graph-edit-transaction-test.exe   (exit 0 == all checks pass)

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "graph_edit/transaction.h"

namespace fs = std::filesystem;
using namespace sigflow::graph_edit;
using Json = nlohmann::json;

namespace {

// Same rule as u2_test::TempRoot: the system temp directory unless the machine
// cannot create directories there for a freshly built executable, in which case
// SIGFLOW_TEST_TMP pins a writable root.
std::filesystem::path TempRoot() {
    const char* configured = std::getenv("SIGFLOW_TEST_TMP");
    std::filesystem::path root =
        (configured != nullptr && *configured != '\0') ? std::filesystem::path(configured)
                                                       : std::filesystem::temp_directory_path();
    std::error_code ignored;
    std::filesystem::create_directories(root, ignored);
    return root;
}


int failures = 0;
int skipped = 0;

// Bounded accessor: a missing journal must fail a check, never read out of bounds.
Json At(const Json& document, const char* key, size_t index) {
    if (!document.contains(key) || !document.at(key).is_array()) return Json();
    const auto& array = document.at(key);
    if (index >= array.size()) return Json();
    return array[index];
}

void Check(bool condition, const std::string& name, const std::string& detail = {}) {
    if (condition) {
        std::cout << "PASS " << name << "\n" << std::flush;
        return;
    }
    ++failures;
    std::cout << "FAIL " << name;
    if (!detail.empty()) std::cout << "  [" << detail << "]";
    std::cout << "\n" << std::flush;
}

void Skip(const std::string& name, const std::string& reason) {
    ++skipped;
    std::cout << "SKIP " << name << "  [" << reason << "]\n" << std::flush;
}

std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

void Write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
}

struct Scratch {
    fs::path root;
    fs::path work;
    Scratch() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = TempRoot() / ("sgraph-txn-" + std::to_string(stamp));
        work = root / "work";
        fs::create_directories(root);
        fs::create_directories(work);
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Json Recovery() const { return RecoverTransactions(work.generic_string(), root.generic_string()); }
    std::vector<TxnFile> Files(const std::string& a, const std::string& b) const {
        return {{"a.v", a}, {"b.v", b}};
    }
};

TxnOptions NoFaults() { return TxnOptions{}; }

}  // namespace

int main() {
    // ------------------------------------------------------- happy path commit
    {
        Scratch scratch;
        Write(scratch.root / "a.v", "module a; endmodule\n");
        Write(scratch.root / "b.v", "module b; endmodule\n");
        const auto files = scratch.Files("module a2; endmodule\n", "module b2; endmodule\n");
        TxnJournal journal;
        TxnResult prepared;
        Check(PrepareTransaction(scratch.work.generic_string(), scratch.root.generic_string(), files,
                                 "base-version", "candidate-version", "config-sha", "head-sha",
                                 "", NoFaults(), &journal, &prepared),
              "prepare succeeds", prepared.error);
        Check(journal.state == "prepared", "prepare writes state prepared", journal.state);
        Check(journal.entries.size() == 2, "prepare records both files");
        Check(fs::exists(journal.entries[0].backup), "prepare writes a backup per existing file");
        Check(Read(journal.entries[0].backup) == "module a; endmodule\n",
              "the backup holds the old bytes");
        Check(Read(scratch.root / "a.v") == "module a; endmodule\n",
              "prepare never touches a source file");
        Check(!journal.config_sha256.empty() && !journal.head.empty() &&
                  !journal.candidate_sha256.empty(),
              "the journal is bound to config, HEAD and candidate hashes");

        TxnResult applied;
        Check(ApplyTransaction(journal, files, NoFaults(), &applied), "apply succeeds",
              applied.error);
        Check(applied.payload.value("state", "") == "committed",
              "the receipt reports the committed state");
        Check(Read(scratch.root / "a.v") == "module a2; endmodule\n", "a.v holds the new bytes");
        Check(Read(scratch.root / "b.v") == "module b2; endmodule\n", "b.v holds the new bytes");
        Check(applied.payload.value("files", Json::object()).size() == 2,
              "the receipt lists the written hashes");

        TxnJournal stored;
        const auto document = Json::parse(Read(scratch.work / "transactions" / journal.id /
                                              "journal.json"));
        Check(TxnJournal::FromJson(document, &stored, nullptr),
              "the journal round trips through JSON");
        Check(stored.state == "committed", "the durable journal records the commit");
        Check(stored.entries[1].replaced, "the durable journal records each replacement");

        std::string archive_error;
        Check(ArchiveTransaction(scratch.work.generic_string(), journal, &archive_error),
              "the transaction can be archived", archive_error);
        Check(fs::exists(scratch.work / "transactions" / "archive" / journal.id / "journal.json"),
              "the archive keeps the journal");

        const auto recovery = scratch.Recovery();
        Check(recovery.value("ok", false) && recovery["journals"].size() == 1 &&
                  At(recovery, "journals", 0).value("action", "") == "none",
              "recovery leaves a committed journal alone");
        Check(recovery["orphans"].empty(),
              "the archive directory is not reported as an orphan");

        Json older = document;
        older["schema"] = "sigflow.sgraph-txn/0";
        TxnJournal rejected;
        std::string rejection;
        Check(!TxnJournal::FromJson(older, &rejected, &rejection),
              "an older journal schema is rejected");
    }

    // ----------------------------------------------- conditional replacement
    {
        Scratch scratch;
        Write(scratch.root / "a.v", "module a; endmodule\n");
        Write(scratch.root / "b.v", "third party\n");
        const auto files = scratch.Files("module a2; endmodule\n", "module b2; endmodule\n");
        TxnJournal journal;
        TxnResult prepared;
        Check(PrepareTransaction(scratch.work.generic_string(), scratch.root.generic_string(), files,
                                 "base", "candidate", "config", "head", "", NoFaults(),
                                 &journal, &prepared),
              "prepare succeeds before the external edit");
        Write(scratch.root / "b.v", "edited by the user\n");
        TxnResult applied;
        const bool ok = ApplyTransaction(journal, files, NoFaults(), &applied);
        Check(!ok, "a file changed after prepare aborts the commit");
        Check(applied.error.find("changed since the candidate was prepared") != std::string::npos,
              "the abort names the changed file", applied.error);
        Check(Read(scratch.root / "b.v") == "edited by the user\n",
              "the third-party bytes are kept");
        Check(Read(scratch.root / "a.v") == "module a; endmodule\n",
              "the already-replaced file is rolled back");
        const auto recovery = scratch.Recovery();
        Check(recovery["journals"].size() == 1, "the aborted journal is still readable");
    }

    // ------------------------------------------------------- injected rollback
    {
        Scratch scratch;
        Write(scratch.root / "a.v", "module a; endmodule\n");
        Write(scratch.root / "b.v", "module b; endmodule\n");
        const auto files = scratch.Files("module a2; endmodule\n", "module b2; endmodule\n");
        TxnJournal journal;
        TxnResult prepared;
        PrepareTransaction(scratch.work.generic_string(), scratch.root.generic_string(), files,
                           "base", "candidate", "config", "head", "", NoFaults(), &journal,
                           &prepared);
        TxnOptions faults;
        faults.fault = "replace:0";
        TxnResult applied;
        Check(!ApplyTransaction(journal, files, faults, &applied),
              "an injected fault at replace:0 fails the commit");
        Check(Read(scratch.root / "a.v") == "module a; endmodule\n",
              "the replaced file is restored on failure");
        Check(applied.payload.value("state", "") == "rolledback",
              "the receipt reports the rolled-back state", applied.payload.dump());
        TxnJournal stored;
        TxnJournal::FromJson(Json::parse(Read(scratch.work / "transactions" / journal.id /
                                              "journal.json")), &stored, nullptr);
        Check(stored.state == "rolledback", "the durable journal records the rollback");
        const auto recovery = scratch.Recovery();
        Check(At(recovery, "journals", 0).value("action", "") == "none",
              "recovery does not re-touch a rolled-back journal");
    }

    // ----------------------------------------------------------- crash + recover
    {
        Scratch scratch;
        Write(scratch.root / "a.v", "module a; endmodule\n");
        Write(scratch.root / "b.v", "module b; endmodule\n");
        const auto files = scratch.Files("module a2; endmodule\n", "module b2; endmodule\n");
        TxnJournal journal;
        TxnResult prepared;
        PrepareTransaction(scratch.work.generic_string(), scratch.root.generic_string(), files,
                           "base", "candidate", "config", "head", "", NoFaults(), &journal,
                           &prepared);
        TxnOptions crash;
        crash.crash = "replace:0";
        TxnResult applied;
        Check(!ApplyTransaction(journal, files, crash, &applied),
              "a crash after the first replacement stops the commit");
        Check(applied.code == "injected_crash", "the crash is reported as injected_crash",
              applied.code);
        Check(Read(scratch.root / "a.v") == "module a2; endmodule\n",
              "a crash does not roll back: the replaced bytes stay");
        Check(Read(scratch.root / "b.v") == "module b; endmodule\n",
              "the not-yet-replaced file keeps its bytes");

        const auto recovery = scratch.Recovery();
        Check(recovery.value("ok", false), "recovery succeeds for an interrupted transaction",
              recovery.dump());
        Check(At(recovery, "journals", 0).value("action", "") == "rolled_back",
              "the interrupted transaction is rolled back");
        Check(Read(scratch.root / "a.v") == "module a; endmodule\n",
              "recovery restores the replaced file");
        Check(Read(scratch.root / "b.v") == "module b; endmodule\n",
              "recovery leaves the untouched file alone");

        const auto second = scratch.Recovery();
        Check(At(second, "journals", 0).value("action", "") == "none" &&
                  second["conflicts"].empty(),
              "recovery is idempotent");
    }

    // ------------------------------------------ third party during a transaction
    {
        Scratch scratch;
        Write(scratch.root / "a.v", "module a; endmodule\n");
        const std::vector<TxnFile> files = {{"a.v", "module a2; endmodule\n"}};
        TxnJournal journal;
        TxnResult prepared;
        PrepareTransaction(scratch.work.generic_string(), scratch.root.generic_string(), files,
                           "base", "candidate", "config", "head", "", NoFaults(), &journal,
                           &prepared);
        TxnOptions crash;
        crash.crash = "before-replace:0";
        TxnResult applied;
        ApplyTransaction(journal, files, crash, &applied);
        Write(scratch.root / "a.v", "user edit after the crash\n");
        const auto recovery = scratch.Recovery();
        Check(!recovery.value("ok", true), "recovery reports the conflict as not ok");
        Check(At(recovery, "journals", 0).value("action", "") == "conflict",
              "recovery reports the action as conflict");
        Check(Read(scratch.root / "a.v") == "user edit after the crash\n",
              "recovery never overwrites third-party content");
        Check(At(recovery, "conflicts", 0).value("reason", "").find("outside the transaction") !=
                  std::string::npos,
              "the conflict names the external change");
    }

    // -------------------------------------------------- new file + crash/recover
    {
        Scratch scratch;
        const std::vector<TxnFile> files = {{"new.v", "module new; endmodule\n"}};
        TxnJournal journal;
        TxnResult prepared;
        PrepareTransaction(scratch.work.generic_string(), scratch.root.generic_string(), files,
                           "base", "candidate", "config", "head", "", NoFaults(), &journal,
                           &prepared);
        Check(!journal.entries[0].existed && journal.entries[0].backup.empty(),
              "a new file has no backup and is marked as absent");
        TxnOptions crash;
        crash.crash = "replace:0";
        TxnResult applied;
        ApplyTransaction(journal, files, crash, &applied);
        Check(fs::exists(scratch.root / "new.v"), "the crash happened after the file was created");
        const auto recovery = scratch.Recovery();
        Check(!fs::exists(scratch.root / "new.v"),
              "recovery removes a file the transaction created");
        Check(At(recovery, "journals", 0).value("action", "") == "rolled_back",
              "the new-file rollback is reported");
    }

    // ------------------------------------------------------- refusal conditions
    {
        Scratch scratch;
        Write(scratch.root / "a.v", "module a; endmodule\n");
        std::error_code ec;
        fs::create_symlink(scratch.root / "a.v", scratch.root / "link.v", ec);
        if (ec) {
            Skip("a symbolic link target is refused",
                 "creating a symbolic link needs a privilege this account lacks");
        } else {
            TxnJournal journal;
            TxnResult prepared;
            const bool ok = PrepareTransaction(scratch.root.generic_string(),
                                               scratch.root.generic_string(),
                                               {{"link.v", "x"}}, "base", "candidate", "config",
                                               "head", "", NoFaults(), &journal, &prepared);
            Check(!ok && prepared.error.find("symbolic link") != std::string::npos,
                  "a symbolic link target is refused", prepared.error);
        }
        TxnJournal journal;
        TxnResult prepared;
        const bool outside = PrepareTransaction(scratch.work.generic_string(),
                                                scratch.root.generic_string(),
                                                {{"../escape.v", "x"}}, "base", "candidate",
                                                "config", "head", "", NoFaults(), &journal,
                                                &prepared);
        Check(!outside, "a path outside the project root is refused", prepared.error);
        const bool empty = PrepareTransaction(scratch.work.generic_string(),
                                              scratch.root.generic_string(), {}, "base",
                                              "candidate", "config", "head", "", NoFaults(),
                                              &journal, &prepared);
        Check(!empty, "a transaction without files is refused");
    }

    // ------------------------------------------------------------ writer lease
    {
        Scratch scratch;
        WriterLease first;
        std::string error;
        Check(first.Acquire(scratch.work.generic_string(), &error),
              "the first writer takes the lease", error);
        WriterLease second;
        Check(!second.Acquire(scratch.work.generic_string(), &error),
              "a second writer is refused");
        Check(error.find("another writer") != std::string::npos,
              "the refusal explains the conflict", error);
        first.Release();
        Check(second.Acquire(scratch.work.generic_string(), &error),
              "the lease can be taken again after release", error);
    }

    // --------------------------------------------------------- simulated ENOSPC
    {
        Scratch scratch;
        Write(scratch.root / "a.v", "module a; endmodule\n");
        const std::vector<TxnFile> files = {{"a.v", "module a2; endmodule\n"}};
        TxnJournal journal;
        TxnResult prepared;
        PrepareTransaction(scratch.work.generic_string(), scratch.root.generic_string(), files,
                           "base", "candidate", "config", "head", "", NoFaults(), &journal,
                           &prepared);
        TxnOptions options;
        options.os_fault = true;
        TxnResult applied;
        Check(!ApplyTransaction(journal, files, options, &applied),
              "a simulated write failure aborts the commit");
        Check(Read(scratch.root / "a.v") == "module a; endmodule\n",
              "the simulated failure leaves the source untouched");
        Check(applied.payload.value("state", "") == "rolledback",
              "the simulated failure is recorded as rolledback");
    }

    // ------------------------------------------------------- orphan detection
    {
        Scratch scratch;
        fs::create_directories(scratch.work / "transactions" / "half-written" / "backups");
        const auto recovery = scratch.Recovery();
        Check(recovery["orphans"].size() == 1,
              "a transaction directory without a journal is reported as an orphan",
              recovery.dump());
        Check(recovery.value("ok", false),
              "an orphan does not make the work directory unusable");
        Write(scratch.work / "transactions" / "broken" / "journal.json", "{not json");
        const auto second = scratch.Recovery();
        Check(second["errors"].size() == 1, "an unreadable journal is reported as an error");
        Check(!second.value("ok", true), "an unreadable journal makes recovery report not ok");
    }

    // ---------------------------------------------- environment fault injection
    {
        Scratch scratch;
        Write(scratch.root / "a.v", "module a; endmodule\n");
        const std::vector<TxnFile> files = {{"a.v", "module a2; endmodule\n"}};
        TxnJournal journal;
        TxnResult prepared;
        PrepareTransaction(scratch.work.generic_string(), scratch.root.generic_string(), files,
                           "base", "candidate", "config", "head", "", NoFaults(), &journal,
                           &prepared);
        _putenv_s("SGRAPH_TXN_FAULT", "replace:0");
        TxnOptions options;
        MergeFaultEnvironment(&options);
        _putenv_s("SGRAPH_TXN_FAULT", "");
        Check(options.fault == "replace:0", "the fault environment is honoured");
        TxnResult applied;
        Check(!ApplyTransaction(journal, files, options, &applied),
              "the environment fault aborts the commit");
        Check(Read(scratch.root / "a.v") == "module a; endmodule\n",
              "the environment fault is rolled back");
    }

    if (failures == 0) {
        std::cout << "SUMMARY transaction_test passed (skipped=" << skipped << ")\n";
        return 0;
    }
    std::cout << "SUMMARY transaction_test failed=" << failures << " skipped=" << skipped << "\n";
    return 1;
}
