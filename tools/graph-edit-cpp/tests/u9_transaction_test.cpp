// U9.1: the one write path.  Five digests are checked before anything is written, staging is
// separate from committing, abort writes nothing, and the commit carries an undo record.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u9_transaction.h"
#include "source_map.h"

using sigflow::graph_edit::AbortTransaction;
using sigflow::graph_edit::BeginTransaction;
using sigflow::graph_edit::CommitTransaction;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::StageChange;
using sigflow::graph_edit::UndoTransaction;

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

Json Request(const fs::path& file, const std::string& text) {
    Json request = Json::object();
    request["candidate"] = {{"digest", "sha256:cand"},
                            {"files", Json::array({{{"path", file.string()},
                                                    {"content_digest", Digest(text)}}})}};
    Json buffers = Json::array();
    buffers.push_back({{"path", file.string()},
                       {"text", text},
                       {"disk_digest", Digest(text)}});
    request["buffers"] = buffers;
    request["config"] = {{"top", "top"}};
    return request;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        const fs::path root = fs::temp_directory_path() / "sigflow-u9-txn";
        std::error_code ec;
        fs::remove_all(root, ec);
        const fs::path file = root / "rtl" / "top.v";
        const std::string original = "module top;\nendmodule\n";
        const std::string edited = "module top;\n  wire w;\nendmodule\n";
        Check(Write(file, original), "u9.1/txn: the file is written");

        // (a) a clean transaction commits and can be undone.
        {
            const Json begun = BeginTransaction(Request(file, original));
            Check(begun.value("ok", false), "u9.1/txn: the transaction begins",
                  begun.dump().substr(0, 200));
            Check(begun.value("phase", "") == "begun", "u9.1/txn: it is in the staging phase");
            Check(begun["verified"].value("candidate", false) &&
                      begun["verified"].value("files", 0) == 1,
                  "u9.1/txn: the five digests are recorded as verified",
                  begun["verified"].dump());
            const Json staged = StageChange(begun, file.string(), edited);
            Check(staged.value("ok", false), "u9.1/txn: the change is staged",
                  staged.dump().substr(0, 160));
            Check(Read(file) == original,
                  "u9.1/txn: staging does not touch the file");
            const Json committed = CommitTransaction(staged);
            Check(committed.value("ok", false), "u9.1/txn: the change commits",
                  committed.dump().substr(0, 200));
            Check(committed.value("wrote", false), "u9.1/txn: the commit reports the write");
            Check(Read(file) == edited, "u9.1/txn: the file now holds the new text");
            const Json undone = UndoTransaction(committed["undo"]);
            Check(undone.value("ok", false), "u9.1/txn: the commit can be undone",
                  undone.dump().substr(0, 160));
            Check(Read(file) == original, "u9.1/txn: undo restores the previous bytes");
        }
        // (b) a disk that changed under the editor refuses the transaction.
        {
            Json request = Request(file, original);
            Check(Write(file, original + "// touched\n"), "u9.1/txn: the file changes outside");
            const Json refused = BeginTransaction(request);
            Check(!refused.value("ok", true),
                  "u9.1/txn: a changed disk refuses the transaction");
            Check(refused["refusal"].value("code", "") == "txn.disk_changed",
                  "u9.1/txn: the refusal names the disk",
                  refused["refusal"].dump());
            Check(Write(file, original), "u9.1/txn: the file is restored");
        }
        // (c) a buffer that no longer matches the candidate refuses it.
        {
            Json request = Request(file, original);
            request["buffers"][0]["text"] = original + "// edited in the buffer\n";
            const Json refused = BeginTransaction(request);
            Check(!refused.value("ok", true),
                  "u9.1/txn: a changed buffer refuses the transaction");
            Check(refused["refusal"].value("code", "") == "txn.buffer_changed",
                  "u9.1/txn: the refusal names the buffer",
                  refused["refusal"].dump());
        }
        // (d) a missing candidate and a missing buffer are refused.
        {
            Json no_candidate = Request(file, original);
            no_candidate["candidate"]["digest"] = "";
            Check(BeginTransaction(no_candidate)["refusal"].value("code", "") ==
                      "txn.candidate_missing",
                  "u9.1/txn: a write without a candidate is refused");
            Json no_buffer = Request(file, original);
            no_buffer["buffers"] = Json::array();
            Check(BeginTransaction(no_buffer)["refusal"].value("code", "") ==
                      "txn.buffer_changed",
                  "u9.1/txn: a file with no buffer is refused");
        }
        // (e) a config mismatch is refused.
        {
            Json request = Request(file, original);
            request["expected_config_digest"] = Digest("{\"top\":\"other\"}");
            const Json refused = BeginTransaction(request);
            Check(refused["refusal"].value("code", "") == "txn.config_changed",
                  "u9.1/txn: a changed configuration is refused",
                  refused["refusal"].dump());
        }
        // (f) an invalid proof is refused.
        {
            Json request = Request(file, original);
            request["proof"] = {{"status", "Proved"}};      // not a manifest
            Check(BeginTransaction(request)["refusal"].value("code", "") ==
                      "txn.proof_invalid",
                  "u9.1/txn: a bare object is not a proof");
        }
        // (g) staging a path the candidate never declared is refused.
        {
            const Json begun = BeginTransaction(Request(file, original));
            const Json refused = StageChange(begun, "/elsewhere/other.v", edited);
            Check(refused["refusal"].value("code", "") == "txn.path_not_in_candidate",
                  "u9.1/txn: an undeclared path cannot be staged",
                  refused["refusal"].dump());
            Check(StageChange(begun, file.string(), "")["refusal"].value("code", "") ==
                      "txn.empty_change",
                  "u9.1/txn: an empty write is refused");
            const Json once = StageChange(begun, file.string(), edited);
            Check(StageChange(once, file.string(), edited)["refusal"].value("code", "") ==
                      "txn.already_staged",
                  "u9.1/txn: the same file cannot be staged twice");
        }
        // (h) abort writes nothing.
        {
            const Json begun = BeginTransaction(Request(file, original));
            const Json staged = StageChange(begun, file.string(), edited);
            const Json aborted = AbortTransaction(staged);
            Check(aborted.value("ok", false) && !aborted.value("wrote", true),
                  "u9.1/txn: abort writes nothing", aborted.dump().substr(0, 160));
            Check(Read(file) == original, "u9.1/txn: the file is untouched after abort");
            Check(aborted.value("note", "").find("no file was written") != std::string::npos,
                  "u9.1/txn: the abort says so explicitly");
        }
        // (i) committing a transaction with nothing staged is refused.
        {
            const Json begun = BeginTransaction(Request(file, original));
            Check(CommitTransaction(begun)["refusal"].value("code", "") ==
                      "txn.nothing_staged",
                  "u9.1/txn: an empty commit is refused");
        }
        // (j) a file edited between staging and commit refuses the commit.
        {
            const Json begun = BeginTransaction(Request(file, original));
            const Json staged = StageChange(begun, file.string(), edited);
            Check(Write(file, original + "// raced\n"), "u9.1/txn: a race is introduced");
            const Json refused = CommitTransaction(staged);
            Check(!refused.value("ok", true),
                  "u9.1/txn: a race refuses the commit");
            Check(refused["refusal"].value("code", "") == "txn.disk_changed",
                  "u9.1/txn: the refusal is the disk check, again",
                  refused["refusal"].dump());
            Check(Write(file, original), "u9.1/txn: the race is undone");
        }
        // (k) undo over a file that changed since the commit is refused.
        {
            const Json begun = BeginTransaction(Request(file, original));
            const Json staged = StageChange(begun, file.string(), edited);
            const Json committed = CommitTransaction(staged);
            Check(Write(file, edited + "// later edit\n"), "u9.1/txn: a later edit lands");
            const Json refused = UndoTransaction(committed["undo"]);
            Check(refused["refusal"].value("code", "") == "txn.undo_conflict",
                  "u9.1/txn: undo refuses to overwrite a later edit",
                  refused["refusal"].dump());
            Check(Write(file, original), "u9.1/txn: the file is restored for the next case");
        }
        // (l) an undo record that is not one is refused.
        {
            Check(!UndoTransaction(Json::object()).value("ok", true),
                  "u9.1/txn: an empty undo record is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u9_transaction_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u9_transaction_test passed\n");
    return 0;
}
