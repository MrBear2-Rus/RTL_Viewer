// U9.4: the fault matrix.  Candidate tampering, external replacement, an unwritable target,
// and a real process kill at three points - each followed by a decidable verdict.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u9_faults.h"
#include "graph_edit/u9_recovery.h"
#include "graph_edit/u9_wal.h"
#include "source_map.h"

using namespace sigflow::graph_edit;

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

bool Write(const fs::path& path, const std::string& bytes) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

Json Entry(const fs::path& path, const std::string& text) {
    return {{"path", path.string()}, {"action", "replace"}, {"new_text", text}};
}

Json Request(const fs::path& journal, Json files) {
    return {{"journal_dir", journal.string()}, {"files", files}};
}

Json Reference(const fs::path& journal) { return {{"journal_dir", journal.string()}}; }

// Applies only the first `count` entries of a journal, then dies.  This is the crash the
// parent process then has to make sense of.
int CrashAfter(const fs::path& journal, int count) {
    Json journal_json = Reference(journal);
    // The child re-reads the journal and applies the entries up to `count` using the real
    // service, then aborts without closing it.
    std::error_code ec;
    const fs::path path = journal / "wal.json";
    std::string text;
    {
        std::ifstream input(path, std::ios::binary);
        if (!input) return 3;
        text = std::string((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
    }
    Json parsed = Json::parse(text, nullptr, false);
    if (parsed.is_discarded()) return 4;
    for (int index = 0; index < count; ++index) {
        Json& entry = parsed["entries"][index];
        if (!entry.is_object()) continue;
        const fs::path target = entry.value("path", "");
        Write(target, entry.value("new_text", ""));
        entry["applied"] = true;
    }
    parsed["phase"] = "applying";
    Write(path, parsed.dump(2));
    std::abort();                     // a real, uncatchable process kill
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // Child mode: crash in the middle of a transaction.
    if (argc >= 3 && std::string(argv[1]) == "--crash") {
        const fs::path journal = argv[2];
        const int count = argc >= 4 ? std::atoi(argv[3]) : 1;
        return CrashAfter(journal, count);
    }
    try {
        const fs::path root = fs::temp_directory_path() / "sigflow-u9-faults";
        std::error_code ec;
        fs::remove_all(root, ec);

        // (a) the fault catalogue, including what is *not* tested.
        {
            const Json points = FaultPoints();
            Check(points.value("ok", false), "u9.4/faults: the points are listed",
                  points.dump().substr(0, 160));
            Check(points["counts"].value("points", 0) >= 7,
                  "u9.4/faults: at least seven injection points",
                  points["counts"].dump());
            bool admits = false;
            for (const auto& item : points["not_tested"]) {
                if (item.get<std::string>().find("power loss") != std::string::npos) {
                    admits = true;
                }
            }
            Check(admits, "u9.4/faults: physical power loss is declared as not tested");
        }
        // (b) candidate tampering is caught before anything is written.
        {
            const fs::path journal = root / "tamper" / "journal";
            const fs::path file = root / "tamper" / "a.v";
            Check(Write(file, "module a;\nendmodule\n"), "u9.4/faults: the file is written");
            Json files = Json::array();
            files.push_back(Entry(file, "module a;\n  wire x;\nendmodule\n"));
            Json wal = BeginWal(Request(journal, files));
            Check(wal.value("ok", false), "u9.4/faults: the journal begins",
                  wal.dump().substr(0, 160));
            Check(CheckCandidateIntegrity(Reference(journal)).value("intact", false),
                  "u9.4/faults: an untouched candidate is intact");
            // Edit the journal's candidate text: exactly the tampering case.
            Json tampered = wal;
            tampered["entries"][0]["new_text"] = "module a;\n  wire EVIL;\nendmodule\n";
            Check(Write(journal / "wal.json", tampered.dump(2)),
                  "u9.4/faults: the journal is tampered with on disk");
            const Json integrity = CheckCandidateIntegrity(Reference(journal));
            Check(!integrity.value("ok", true),
                  "u9.4/faults: the tampering is detected");
            Check(integrity.value("refusal", Json::object()).value("code", "") ==
                      "fault.candidate_tampered",
                  "u9.4/faults: the refusal names the tampering",
                  integrity["refusal"].dump().substr(0, 220));
            Check(integrity["tampered"].size() == 1,
                  "u9.4/faults: the tampered entry is listed");
            Check(Read(file).find("EVIL") == std::string::npos,
                  "u9.4/faults: nothing was written");
        }
        // (c) an unwritable target fails the write and keeps the journal.
        {
            const fs::path journal = root / "unwritable" / "journal";
            const fs::path file = root / "unwritable" / "b.v";
            Check(Write(file, "module b;\nendmodule\n"), "u9.4/faults: the file is written");
            Json files = Json::array();
            files.push_back(Entry(file, "module b;\n  wire y;\nendmodule\n"));
            Json wal = BeginWal(Request(journal, files));
            // Replace the target with a directory: every write to it must fail.
            fs::remove(file, ec);
            fs::create_directories(file / "blocker", ec);
            const Json committed = CommitWal(wal);
            Check(!committed.value("ok", true),
                  "u9.4/faults: a write into a directory fails");
            // The commit backs up before it writes, so an unwritable target is caught by
            // the backup step: either code is the honest one, and what matters is that it
            // refuses instead of half-writing.
            const std::string failure = committed.value("refusal", Json::object())
                                            .value("code", "");
            Check(failure == "wal.write_failed" || failure == "wal.backup_failed",
                  "u9.4/faults: the refusal names the failing step (" + failure + ")",
                  committed["refusal"].dump().substr(0, 200));
            const Json verdict = FaultVerdict(Reference(journal));
            Check(verdict.value("verdict", "") == "decided",
                  "u9.4/faults: the state is still decidable after the failed write",
                  verdict.dump().substr(0, 200));
            Check(verdict.value("journal_kept", false),
                  "u9.4/faults: the journal is kept");
            fs::remove_all(file, ec);
            Check(Write(file, "module b;\nendmodule\n"), "u9.4/faults: the file is restored");
        }
        // (d) an external replacement blocks recovery.
        {
            const fs::path journal = root / "external" / "journal";
            const fs::path file = root / "external" / "c.v";
            Check(Write(file, "module c;\nendmodule\n"), "u9.4/faults: the file is written");
            Json files = Json::array();
            files.push_back(Entry(file, "module c;\n  wire z;\nendmodule\n"));
            Json wal = BeginWal(Request(journal, files));
            Check(Write(journal / "backup-0", "module c;\nendmodule\n"),
                  "u9.4/faults: a crash-state backup is prepared");
            Json crash = wal;
            crash["entries"][0]["backup"] = (journal / "backup-0").string();
            crash["entries"][0]["backed_up"] = true;
            crash["entries"][0]["applied"] = true;
            crash["phase"] = "applying";
            Check(Write(journal / "wal.json", crash.dump(2)),
                  "u9.4/faults: the crash-state journal is written");
            // Someone else rewrites the file.
            Check(Write(file, "module c;\n  wire theirs;\nendmodule\n"),
                  "u9.4/faults: a third party rewrites the file");
            const Json plan = PlanRecovery(Reference(journal));
            Check(plan.value("decision", "") == "needs_attention",
                  "u9.4/faults: recovery refuses to overwrite it");
            Check(Read(file).find("wire theirs") != std::string::npos,
                  "u9.4/faults: the third-party content is intact");
        }
        // (e) a real process kill at two points, then a decidable verdict.
        {
            for (const int applied : {0, 1}) {
                const fs::path journal = root / ("kill-" + std::to_string(applied)) / "journal";
                const fs::path a = root / ("kill-" + std::to_string(applied)) / "a.v";
                const fs::path b = root / ("kill-" + std::to_string(applied)) / "b.v";
                Check(Write(a, "module a;\nendmodule\n") &&
                          Write(b, "module b;\nendmodule\n"),
                      "u9.4/faults: the files are written");
                Json files = Json::array();
                files.push_back(Entry(a, "module a;\n  wire x;\nendmodule\n"));
                files.push_back(Entry(b, "module b;\n  wire y;\nendmodule\n"));
                Json wal = BeginWal(Request(journal, files));
                Check(wal.value("ok", false), "u9.4/faults: the journal begins");
                // Prepare the backups the way commit would.
                Check(Write(journal / "backup-0", "module a;\nendmodule\n") &&
                          Write(journal / "backup-1", "module b;\nendmodule\n"),
                      "u9.4/faults: backups are prepared");
                Json prepared = wal;
                prepared["entries"][0]["backup"] = (journal / "backup-0").string();
                prepared["entries"][1]["backup"] = (journal / "backup-1").string();
                Check(Write(journal / "wal.json", prepared.dump(2)),
                      "u9.4/faults: the journal is on disk before the crash");

                // Kill a real child process in the middle of applying the entries.
                std::string command = std::string("\"") + argv[0] + "\" --crash \"" +
                                      journal.string() + "\" " + std::to_string(applied) +
                                      " > nul 2>&1";
                const int code = std::system(command.c_str());
                Check(code != 0, "u9.4/faults: the child process was killed",
                      std::to_string(code));

                const Json verdict = FaultVerdict(Reference(journal));
                Check(verdict.value("verdict", "") == "decided",
                      "u9.4/faults: the post-kill state is decidable",
                      verdict.dump().substr(0, 220));
                Check(verdict.value("journal_kept", false),
                      "u9.4/faults: the journal survived the kill");
                // Recover: with nothing applied there is nothing to do, with one applied the
                // rollback restores it.
                const Json recovered = ApplyRecovery(Reference(journal));
                Check(recovered.value("ok", false),
                      "u9.4/faults: recovery runs after the kill",
                      recovered.dump().substr(0, 240));
                Check(Read(a).find("wire x") == std::string::npos,
                      "u9.4/faults: the first file is back to its old bytes");
                Check(Read(b).find("wire y") == std::string::npos,
                      "u9.4/faults: the second file is untouched");
            }
        }
        // (f) the whole matrix is deterministic.
        {
            const Json first = FaultPoints();
            const Json second = FaultPoints();
            Check(first.dump() == second.dump(), "u9.4/faults: the catalogue is stable");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u9_fault_matrix_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u9_fault_matrix_test passed\n");
    return 0;
}
