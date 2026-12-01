// U9.3: idempotent recovery.  old / new / third-party / missing are told apart, a third-party
// file is never overwritten, and running recovery twice is the same as running it once.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u9_recovery.h"
#include "source_map.h"

using sigflow::graph_edit::ApplyRecovery;
using sigflow::graph_edit::ClassifyRecovery;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanRecovery;

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

std::string Digest(const std::string& text) { return sigflow::sync::Sha256Hex(text); }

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

// Builds a journal plus the on-disk state a crash would leave: entries already "applied"
// according to the journal, files holding whatever `state` says.
struct Fixture {
    fs::path root;
    fs::path journal_dir;
    fs::path file_a;
    fs::path file_b;
    Json journal;

    Json reference() const {
        Json ref = Json::object();
        ref["journal_dir"] = journal_dir.string();
        return ref;
    }
    void persist() const { Write(journal_dir / "wal.json", journal.dump(2)); }
};

// `a_kind` / `b_kind` are "old" or "new"; the journal is written to match.
Fixture Prepare(const std::string& name, const std::string& a_kind,
                const std::string& b_kind, int applied_entries) {
    Fixture fixture;
    fixture.root = fs::temp_directory_path() / ("sigflow-u9-rec-" + name);
    std::error_code ec;
    fs::remove_all(fixture.root, ec);
    fixture.journal_dir = fixture.root / "journal";
    fixture.file_a = fixture.root / "rtl" / "a.v";
    fixture.file_b = fixture.root / "rtl" / "b.v";
    const std::string old_a = "module a;\nendmodule\n";
    const std::string new_a = "module a;\n  wire x;\nendmodule\n";
    const std::string old_b = "module b;\nendmodule\n";
    const std::string new_b = "module b;\n  wire y;\nendmodule\n";
    Write(fixture.journal_dir / "backup-0", old_a);
    Write(fixture.journal_dir / "backup-1", old_b);
    Write(fixture.file_a, a_kind == "new" ? new_a : old_a);
    Write(fixture.file_b, b_kind == "new" ? new_b : old_b);
    Json entries = Json::array();
    entries.push_back({{"path", fixture.file_a.string()}, {"action", "replace"},
                       {"old_digest", Digest(old_a)}, {"new_digest", Digest(new_a)},
                       {"new_text", new_a},
                       {"backup", (fixture.journal_dir / "backup-0").string()},
                       {"backed_up", true}, {"applied", applied_entries > 0}});
    entries.push_back({{"path", fixture.file_b.string()}, {"action", "replace"},
                       {"old_digest", Digest(old_b)}, {"new_digest", Digest(new_b)},
                       {"new_text", new_b},
                       {"backup", (fixture.journal_dir / "backup-1").string()},
                       {"backed_up", true}, {"applied", applied_entries > 1}});
    fixture.journal = {{"schema", "sigflow.ir/wal/1"}, {"ok", true},
                       {"phase", applied_entries > 0 ? "applying" : "begun"},
                       {"journal_dir", fixture.journal_dir.string()},
                       {"entries", entries},
                       {"guarantee", "recoverable"}, {"atomicity", "not physical"}};
    fixture.persist();
    return fixture;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) classification: old, new and third-party are told apart.
        {
            const Fixture fixture = Prepare("classify", "new", "old", 1);
            const Json classified = ClassifyRecovery(fixture.reference());
            Check(classified.value("ok", false), "u9.3/recovery: the state is classified",
                  classified.dump().substr(0, 200));
            Check(classified["counts"].value("new", 0) == 1,
                  "u9.3/recovery: one file holds the new content",
                  classified["counts"].dump());
            Check(classified["counts"].value("old", 0) == 1,
                  "u9.3/recovery: one still holds the old content");
            Check(classified["journal"].value("kept", false),
                  "u9.3/recovery: the journal is reported as kept");
        }
        // (b) a third-party edit is recognised and blocks the plan.
        {
            Fixture fixture = Prepare("third", "new", "old", 1);
            Check(Write(fixture.file_b, "module b;\n  // edited after the crash\nendmodule\n"),
                  "u9.3/recovery: the second file is edited by someone else");
            const Json classified = ClassifyRecovery(fixture.reference());
            Check(classified["counts"].value("third_party", 0) == 1,
                  "u9.3/recovery: the third-party file is classified as such",
                  classified["counts"].dump());
            const Json plan = PlanRecovery(fixture.reference());
            Check(!plan.value("ok", true), "u9.3/recovery: the plan refuses to decide");
            Check(plan.value("decision", "") == "needs_attention",
                  "u9.3/recovery: the decision is `needs_attention`",
                  plan.value("decision", ""));
            Check(plan["third_party"].size() == 1,
                  "u9.3/recovery: the third-party file is named",
                  plan["third_party"].dump());
            const Json applied = ApplyRecovery(fixture.reference());
            Check(applied.value("decision", "") == "needs_attention" &&
                      !applied.value("applied", true),
                  "u9.3/recovery: nothing is applied while a third-party file exists");
            Check(Read(fixture.file_b).find("edited after the crash") != std::string::npos,
                  "u9.3/recovery: the third-party content is untouched");
        }
        // (c) all-new means nothing to do, and that is idempotent.
        {
            const Fixture fixture = Prepare("done", "new", "new", 2);
            const Json plan = PlanRecovery(fixture.reference());
            Check(plan.value("decision", "") == "no_changes",
                  "u9.3/recovery: a completed transaction has nothing to do",
                  plan.dump().substr(0, 160));
            const Json applied = ApplyRecovery(fixture.reference());
            Check(!applied.value("applied", true),
                  "u9.3/recovery: nothing was written");
            Check(Read(fixture.file_a).find("wire x") != std::string::npos,
                  "u9.3/recovery: the new content is still there");
        }
        // (d) an untouched journal means nothing to do either.
        {
            const Fixture fixture = Prepare("untouched", "old", "old", 0);
            const Json plan = PlanRecovery(fixture.reference());
            Check(plan.value("decision", "") == "nothing_to_do",
                  "u9.3/recovery: an untouched transaction needs nothing",
                  plan.dump().substr(0, 160));
        }
        // (e) a half-applied transaction rolls back, and a second recovery is a no-op.
        {
            const Fixture fixture = Prepare("half", "new", "old", 1);
            const Json plan = PlanRecovery(fixture.reference());
            Check(plan.value("decision", "") == "rollback",
                  "u9.3/recovery: a half-applied transaction is rolled back",
                  plan.dump().substr(0, 160));
            const Json applied = ApplyRecovery(fixture.reference());
            Check(applied.value("ok", false) && applied.value("applied", false),
                  "u9.3/recovery: the rollback is applied",
                  applied.dump().substr(0, 240));
            Check(Read(fixture.file_a).find("wire x") == std::string::npos,
                  "u9.3/recovery: the applied file is back to its old bytes");
            Check(applied["journal"].value("kept", false),
                  "u9.3/recovery: the journal is kept after the rollback");
            // Idempotence: the same call again changes nothing.
            const Json again = ApplyRecovery(fixture.reference());
            Check(again.value("decision", "") == "nothing_to_do" ||
                      again.value("decision", "") == "no_changes",
                  "u9.3/recovery: a second recovery is a no-op",
                  again.value("decision", ""));
            Check(!again.value("applied", true),
                  "u9.3/recovery: and it writes nothing");
            Check(Read(fixture.file_a).find("wire x") == std::string::npos,
                  "u9.3/recovery: the file stays rolled back");
        }
        // (f) the answer is deterministic for the same state.
        {
            const Fixture fixture = Prepare("det", "new", "old", 1);
            const Json first = PlanRecovery(fixture.reference());
            const Json second = PlanRecovery(fixture.reference());
            Check(first.dump() == second.dump(),
                  "u9.3/recovery: two plans of the same state agree");
        }
        // (g) a missing journal is refused.
        {
            Json ref = Json::object();
            ref["journal_dir"] = (fs::temp_directory_path() / "sigflow-u9-rec-nope").string();
            Check(ClassifyRecovery(ref)["refusal"].value("code", "") ==
                      "recovery.no_journal",
                  "u9.3/recovery: classifying without a journal is refused");
            Check(PlanRecovery(ref)["refusal"].value("code", "") == "recovery.no_journal",
                  "u9.3/recovery: planning without a journal is refused");
            Check(ApplyRecovery(ref)["refusal"].value("code", "") == "recovery.no_journal",
                  "u9.3/recovery: applying without a journal is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u9_recovery_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u9_recovery_test passed\n");
    return 0;
}
