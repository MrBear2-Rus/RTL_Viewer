// U8.1: the status contract.  Refuted needs a counterexample, Proved needs an unbounded
// argument, Sampled is evidence and never a proof, and a fold can only weaken.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u8_status.h"

using sigflow::graph_edit::CheckStatusContract;
using sigflow::graph_edit::FoldStatuses;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::VerificationStatuses;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Result(const std::string& status, Json extra = Json::object()) {
    Json result = {{"status", status}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the seven statuses.
        {
            const Json statuses = VerificationStatuses();
            Check(statuses.size() == 7, "u8.1/status: there are seven statuses",
                  statuses.dump());
            bool has_sampled = false;
            for (const auto& status : statuses) {
                if (status.get<std::string>() == "Sampled") has_sampled = true;
            }
            Check(has_sampled, "u8.1/status: Sampled is one of them");
        }
        // (b) Refuted without a counterexample is refused.
        {
            const Json refused = CheckStatusContract(Result("Refuted"));
            Check(!refused.value("ok", true), "u8.1/status: Refuted without a witness fails");
            Check(refused["refusal"].value("code", "") ==
                      "status.refuted_without_counterexample",
                  "u8.1/status: the refusal says a witness is missing",
                  refused["refusal"].dump());
            const Json ok = CheckStatusContract(
                Result("Refuted", {{"counterexample", {{"inputs", {{"a", 1}}}}}}));
            Check(ok.value("ok", false) && ok.value("refutes", false),
                  "u8.1/status: Refuted with a witness is accepted");
        }
        // (c) Proved requires an unbounded argument and a method.
        {
            const Json bounded = CheckStatusContract(Result("Proved"));
            Check(!bounded.value("ok", true),
                  "u8.1/status: Proved without `unbounded` fails");
            Check(bounded["refusal"].value("code", "") == "status.proved_bounded",
                  "u8.1/status: the refusal says a bounded result is not a proof",
                  bounded["refusal"].dump());
            const Json no_method = CheckStatusContract(
                Result("Proved", {{"unbounded", true}}));
            Check(!no_method.value("ok", true),
                  "u8.1/status: Proved without a method fails");
            const Json ok = CheckStatusContract(
                Result("Proved", {{"unbounded", true}, {"method", "induction"}}));
            Check(ok.value("ok", false) && ok.value("proves", false),
                  "u8.1/status: a proper proof is accepted");
        }
        // (d) Sampled carries its budget and never claims to prove.
        {
            const Json missing = CheckStatusContract(Result("Sampled"));
            Check(!missing.value("ok", true),
                  "u8.1/status: Sampled without its budget fails");
            Check(missing["refusal"].value("code", "") == "status.missing_budget",
                  "u8.1/status: the refusal asks for the sample size",
                  missing["refusal"].dump());
            const Json ok = CheckStatusContract(
                Result("Sampled", {{"bounded", true}, {"samples", 1024},
                                   {"note", "1024 random input vectors"}}));
            Check(ok.value("ok", false), "u8.1/status: a sampled result is accepted");
            Check(!ok.value("proves", true) && !ok.value("refutes", true),
                  "u8.1/status: Sampled proves nothing and refutes nothing");
            Check(ok.value("note", "").find("not a proof") != std::string::npos ||
                      ok.value("note", "").find("evidence") != std::string::npos,
                  "u8.1/status: the note says it is evidence, not proof",
                  ok.value("note", ""));
        }
        // (e) the weaker statuses need their reason.
        {
            Check(!CheckStatusContract(Result("Timeout")).value("ok", true),
                  "u8.1/status: Timeout without a budget fails");
            Check(CheckStatusContract(Result("Timeout", {{"budget", "600s"}}))
                      .value("ok", false),
                  "u8.1/status: Timeout with its budget is accepted");
            Check(!CheckStatusContract(Result("Unsupported")).value("ok", true),
                  "u8.1/status: Unsupported without a reason fails");
            Check(!CheckStatusContract(Result("Error")).value("ok", true),
                  "u8.1/status: Error without a message fails");
            Check(CheckStatusContract(Result("Unknown")).value("ok", false),
                  "u8.1/status: Unknown needs nothing: it is the honest default");
        }
        // (f) an invented status is refused.
        {
            const Json refused = CheckStatusContract(Result("Probably"));
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") == "status.unknown",
                  "u8.1/status: an invented status is refused",
                  refused["refusal"].dump());
        }
        // (g) a fold takes the weakest member.
        {
            Json results = Json::array();
            results.push_back({{"name", "a"}, {"status", "Proved"}, {"unbounded", true},
                               {"method", "induction"}});
            results.push_back({{"name", "b"}, {"status", "Sampled"}, {"bounded", true},
                               {"samples", 64}, {"note", "64 vectors"}});
            const Json folded = FoldStatuses(results);
            Check(folded.value("ok", false), "u8.1/status: the fold runs",
                  folded.dump().substr(0, 200));
            Check(folded.value("status", "") == "Sampled",
                  "u8.1/status: a sampled member weakens the fold",
                  folded.value("status", ""));
            Check(folded.value("decided_by", "") == "b",
                  "u8.1/status: the deciding member is named");
            Check(folded.value("note", "").find("weakest") != std::string::npos,
                  "u8.1/status: the note explains the rule");
        }
        // (h) a fold of all-Proved is Proved, and a single Error dominates.
        {
            Json results = Json::array();
            results.push_back({{"name", "a"}, {"status", "Proved"}});
            results.push_back({{"name", "b"}, {"status", "Proved"}});
            Check(FoldStatuses(results).value("status", "") == "Proved",
                  "u8.1/status: all-Proved folds to Proved");
            results.push_back({{"name", "c"}, {"status", "Error"}, {"message", "solver crash"}});
            Check(FoldStatuses(results).value("status", "") == "Error",
                  "u8.1/status: an error dominates everything");
        }
        // (i) a fold with nothing foldable is refused.
        {
            Check(!FoldStatuses(Json::array()).value("ok", true),
                  "u8.1/status: folding nothing is refused");
            Json junk = Json::array();
            junk.push_back({{"status", "Probably"}});
            Check(!FoldStatuses(junk).value("ok", true),
                  "u8.1/status: folding only invented statuses is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u8_status_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u8_status_test passed\n");
    return 0;
}
