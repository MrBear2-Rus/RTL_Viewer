#include "graph_edit/u9_faults.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "graph_edit/u9_recovery.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

namespace fs = std::filesystem;

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kFaultSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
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

bool LoadJournal(const Json& wal, Json* journal, std::string* error) {
    if (!wal.is_object()) {
        if (error) *error = "the argument is not a journal reference";
        return false;
    }
    const fs::path path = fs::path(wal.value("journal_dir", "")) / "wal.json";
    std::string text;
    if (!ReadFile(path.string(), &text)) {
        if (error) *error = "no journal at " + path.string();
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

Json FaultPoints() {
    Json points = Json::array();
    points.push_back({{"id", "before_journal"},
                      {"injected_by", "no writes have happened"},
                      {"expected", "sources untouched; nothing to recover"}});
    points.push_back({{"id", "after_backup"},
                      {"injected_by", "kill after the backup, before the replace"},
                      {"expected", "journal present; recovery rolls back (backup restores)"}});
    points.push_back({{"id", "during_write"},
                      {"injected_by", "kill between two file writes"},
                      {"expected", "half applied; recovery rolls back; both files listed"}});
    points.push_back({{"id", "after_write"},
                      {"injected_by", "kill after the last write, before the journal closes"},
                      {"expected", "all applied; recovery decides completed"}});
    points.push_back({{"id", "candidate_tampering"},
                      {"injected_by", "editing the candidate after the journal was written"},
                      {"expected", "the commit refuses; the tampered text is not written"}});
    points.push_back({{"id", "external_replacement"},
                      {"injected_by", "another editor rewrites a file"},
                      {"expected", "recovery refuses to overwrite it (third_party)"}});
    points.push_back({{"id", "unwritable_target"},
                      {"injected_by", "no space, a lock, or a directory in the way"},
                      {"expected", "the write fails, the journal stays, the state is decidable"}});
    return {{"schema", kFaultSchema},
            {"ok", true},
            {"points", points},
            {"counts", {{"points", points.size()}}},
            {"not_tested", Json::array({"physical power loss"})},
            {"note", "power loss is not injected here: it cannot be simulated honestly in "
                     "this environment, and pretending to test it would be worse than "
                     "saying so"}};
}

Json CheckCandidateIntegrity(const Json& wal) {
    Json journal;
    std::string error;
    if (!LoadJournal(wal, &journal, &error)) return Refusal("fault.no_journal", error);
    Json tampered = Json::array();
    for (const auto& entry : journal.value("entries", Json::array())) {
        if (!entry.is_object()) continue;
        if (entry.value("action", "") == "delete") continue;
        const std::string text = entry.value("new_text", "");
        const std::string recorded = entry.value("new_digest", "");
        if (recorded.empty()) continue;
        if (Digest(text) != recorded) {
            tampered.push_back({{"path", entry.value("path", "")},
                               {"recorded", recorded},
                               {"actual", Digest(text)}});
        }
    }
    if (!tampered.empty()) {
        return {{"schema", kFaultSchema},
                {"ok", false},
                {"intact", false},
                {"tampered", tampered},
                {"refusal", {{"code", "fault.candidate_tampered"},
                             {"message", std::to_string(tampered.size()) +
                                             " candidate entr(ies) do not match the digest "
                                             "the journal recorded; writing them would "
                                             "write something that was never reviewed"},
                             {"tampered", tampered}}}};
    }
    return {{"schema", kFaultSchema},
            {"ok", true},
            {"intact", true},
            {"note", "every candidate entry still matches the digest the journal recorded"}};
}

Json FaultVerdict(const Json& wal) {
    const Json classified = ClassifyRecovery(wal);
    if (!classified.value("ok", false)) {
        return {{"schema", kFaultSchema},
                {"ok", true},
                {"verdict", "undecided"},
                {"detail", classified.value("refusal", Json::object())},
                {"note", "the journal could not be read, which is itself the verdict: the "
                         "state is unknown and a human has to look"}};
    }
    const Json plan = PlanRecovery(wal);
    const std::string decision = plan.value("decision", "needs_attention");
    return {{"schema", kFaultSchema},
            {"ok", true},
            {"verdict", "decided"},
            {"decision", decision},
            {"counts", classified.value("counts", Json::object())},
            {"journal_kept", classified.value("journal", Json::object()).value("kept", false)},
            {"note", "the post-fault state is decidable: " + decision}};
}

}  // namespace sigflow::graph_edit
