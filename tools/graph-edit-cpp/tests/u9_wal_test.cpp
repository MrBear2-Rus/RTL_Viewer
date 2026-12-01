// U9.2: the write-ahead log.  Backup before touching, order recorded, phases appended, and a
// partial application can be rolled back - while never claiming physical atomicity.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u9_wal.h"

using sigflow::graph_edit::BeginWal;
using sigflow::graph_edit::CommitWal;
using sigflow::graph_edit::InspectWal;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::RecoverWal;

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

Json Entry(const fs::path& path, const std::string& action, const std::string& text) {
    Json entry = Json::object();
    entry["path"] = path.string();
    entry["action"] = action;
    if (action != "delete") entry["new_text"] = text;
    return entry;
}

Json Request(const fs::path& journal, Json files) {
    Json request = Json::object();
    request["journal_dir"] = journal.string();
    request["files"] = files;
    return request;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        const fs::path root = fs::temp_directory_path() / "sigflow-u9-wal";
        std::error_code ec;
        fs::remove_all(root, ec);
        const fs::path a = root / "rtl" / "a.v";
        const fs::path b = root / "rtl" / "b.v";
        const fs::path added = root / "rtl" / "new.v";
        const fs::path journal = root / "journal";
        Check(Write(a, "module a;\nendmodule\n") && Write(b, "module b;\nendmodule\n"),
              "u9.2/wal: the files are written");

        // (a) the journal is written before anything is replaced, and says what it is.
        {
            Json files = Json::array();
            files.push_back(Entry(a, "replace", "module a;\n  wire x;\nendmodule\n"));
            files.push_back(Entry(b, "replace", "module b;\n  wire y;\nendmodule\n"));
            const Json wal = BeginWal(Request(journal, files));
            Check(wal.value("ok", false), "u9.2/wal: the journal begins",
                  wal.dump().substr(0, 200));
            Check(wal.value("phase", "") == "begun", "u9.2/wal: the phase is `begun`");
            Check(wal.value("guarantee", "") == "recoverable",
                  "u9.2/wal: the guarantee is recoverability");
            Check(wal.value("atomicity", "") == "not physical",
                  "u9.2/wal: and it says the write is not physically atomic",
                  wal.value("atomicity", ""));
            Check(wal["order"].size() == 2, "u9.2/wal: the file order is recorded",
                  wal["order"].dump());
            Check(fs::exists(journal / "wal.json"),
                  "u9.2/wal: the journal file exists on disk");
            Check(Read(a).find("wire x") == std::string::npos,
                  "u9.2/wal: beginning a journal writes nothing");
        }
        // (b) committing applies both files and leaves a completed journal.
        {
            Json files = Json::array();
            files.push_back(Entry(a, "replace", "module a;\n  wire x;\nendmodule\n"));
            files.push_back(Entry(b, "replace", "module b;\n  wire y;\nendmodule\n"));
            const Json wal = BeginWal(Request(journal, files));
            const Json committed = CommitWal(wal);
            Check(committed.value("ok", false), "u9.2/wal: the journal commits",
                  committed.dump().substr(0, 200));
            Check(Read(a).find("wire x") != std::string::npos,
                  "u9.2/wal: the first file was replaced");
            Check(Read(b).find("wire y") != std::string::npos,
                  "u9.2/wal: the second file was replaced");
            Check(committed.value("phase", "") == "committed",
                  "u9.2/wal: the phase is `committed`");
            const Json inspected = InspectWal(committed);
            Check(inspected.value("counts", Json::object()).value("applied", 0) == 2,
                  "u9.2/wal: the journal records both applications",
                  inspected["counts"].dump());
            Check(inspected.value("atomicity", "") == "not physical",
                  "u9.2/wal: the inspection repeats the honest guarantee");
            const Json recovered = RecoverWal(committed);
            Check(recovered.value("decision", "") == "completed",
                  "u9.2/wal: recovery decides `completed`",
                  recovered.dump().substr(0, 160));
            // The backups are on disk.
            Check(fs::exists(journal / "backup-0") && fs::exists(journal / "backup-1"),
                  "u9.2/wal: both backups exist");
            Check(Read(journal / "backup-0").find("wire x") == std::string::npos,
                  "u9.2/wal: the backup holds the previous bytes");
        }
        // (c) add and delete are supported.
        {
            Check(Write(a, "module a;\nendmodule\n") && Write(b, "module b;\nendmodule\n"),
                  "u9.2/wal: the files are reset");
            fs::remove(added, ec);
            Json files = Json::array();
            files.push_back(Entry(added, "add", "module new;\nendmodule\n"));
            files.push_back(Entry(b, "delete", ""));
            const Json wal = BeginWal(Request(journal, files));
            Check(wal.value("ok", false), "u9.2/wal: add and delete journal",
                  wal.dump().substr(0, 160));
            const Json committed = CommitWal(wal);
            Check(committed.value("ok", false), "u9.2/wal: add and delete commit",
                  committed.dump().substr(0, 160));
            Check(fs::exists(added), "u9.2/wal: the file was added");
            Check(!fs::exists(b), "u9.2/wal: the file was deleted");
        }
        // (d) a partial application is rolled back from the backups.
        {
            // Prepare a journal whose second entry is not applied, by hand: that is exactly
            // the state a crash leaves behind.
            Check(Write(a, "module a;\n  wire x;\nendmodule\n"),
                  "u9.2/wal: the first file is in its applied state");
            Check(Write(b, "module b;\nendmodule\n"),
                  "u9.2/wal: the second file is still in its old state");
            Json files = Json::array();
            files.push_back(Entry(a, "replace", "module a;\n  wire x;\nendmodule\n"));
            files.push_back(Entry(b, "replace", "module b;\n  wire y;\nendmodule\n"));
            Json wal = BeginWal(Request(journal, files));
            // Apply only the first entry: back it up, then write it, then stop.
            wal["entries"][0]["backup"] = (journal / "backup-0").string();
            Check(Write(journal / "backup-0", "module a;\nendmodule\n"),
                  "u9.2/wal: a crash-state backup is prepared");
            wal["entries"][0]["backed_up"] = true;
            wal["entries"][0]["applied"] = true;
            wal["phase"] = "applying";
            Check(Write(journal / "wal.json", wal.dump(2)),
                  "u9.2/wal: the crash-state journal is written");
            const Json recovered = RecoverWal(wal);
            Check(recovered.value("decision", "") == "rollback",
                  "u9.2/wal: recovery decides `rollback` for a partial application",
                  recovered.dump().substr(0, 220));
            Check(recovered["restored"].size() == 1,
                  "u9.2/wal: the applied file is listed as restored",
                  recovered["restored"].dump());
            Check(Read(a).find("wire x") == std::string::npos,
                  "u9.2/wal: the first file is back to its previous bytes");
        }
        // (e) a journal that was never applied needs nothing.
        {
            Check(Write(a, "module a;\nendmodule\n"), "u9.2/wal: a is reset");
            Json files = Json::array();
            files.push_back(Entry(a, "replace", "module a;\n  wire x;\nendmodule\n"));
            const Json wal = BeginWal(Request(journal, files));
            const Json recovered = RecoverWal(wal);
            Check(recovered.value("decision", "") == "nothing_to_do",
                  "u9.2/wal: an unapplied journal needs nothing",
                  recovered.dump().substr(0, 160));
        }
        // (f) refusals.
        {
            Json files = Json::array();
            files.push_back(Entry(root / "ghost.v", "replace", "x"));
            Check(BeginWal(Request(journal, files))["refusal"].value("code", "") ==
                      "wal.missing_file",
                  "u9.2/wal: replacing a missing file is refused");
            Json bad_action = Json::array();
            bad_action.push_back(Entry(a, "rewrite", "x"));
            Check(BeginWal(Request(journal, bad_action))["refusal"].value("code", "") ==
                      "wal.bad_action",
                  "u9.2/wal: an unknown action is refused");
            Json existing_add = Json::array();
            existing_add.push_back(Entry(a, "add", "x"));
            Check(BeginWal(Request(journal, existing_add))["refusal"].value("code", "") ==
                      "wal.file_exists",
                  "u9.2/wal: adding an existing file is refused");
            Check(!BeginWal(Request(journal, Json::array()))["refusal"].value("code", "")
                       .empty(),
                  "u9.2/wal: an empty journal is refused");
            Check(!InspectWal({{"journal_dir", (root / "nope").string()}})
                       .value("ok", true),
                  "u9.2/wal: inspecting a missing journal is refused");
            Check(!RecoverWal({{"journal_dir", (root / "nope").string()}})
                       .value("ok", true),
                  "u9.2/wal: recovering from a missing journal is refused");
        }
        // (g) the journal is never described as atomic.
        {
            Json files = Json::array();
            files.push_back(Entry(a, "replace", "module a;\n  wire x;\nendmodule\n"));
            const Json wal = BeginWal(Request(journal, files));
            bool honest = true;
            for (const auto& item : wal.items()) {
                if (!item.value().is_string()) continue;
                const std::string value = item.value().get<std::string>();
                if (value.find("atomic") != std::string::npos &&
                    value.find("not physical") == std::string::npos &&
                    value.find("not atomic") == std::string::npos) {
                    honest = false;
                }
            }
            Check(honest, "u9.2/wal: no field claims physical atomicity",
                  wal.value("note", ""));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u9_wal_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u9_wal_test passed\n");
    return 0;
}
