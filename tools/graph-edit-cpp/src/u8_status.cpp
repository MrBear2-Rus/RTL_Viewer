#include "graph_edit/u8_status.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kStatusSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

// Worst-to-best.  A fold takes the minimum of this order, so a weak member can never be
// hidden by a strong one.
int Rank(const std::string& status) {
    static const std::map<std::string, int> ranks = {
        {"Error", 0},    {"Unsupported", 1}, {"Timeout", 2},
        {"Unknown", 3},  {"Sampled", 4},     {"Refuted", 5},
        {"Proved", 6}};
    const auto found = ranks.find(status);
    return found == ranks.end() ? -1 : found->second;
}

bool HasText(const Json& object, const char* key) {
    if (!object.is_object() || !object.contains(key)) return false;
    const Json& value = object[key];
    if (value.is_string()) return !value.get<std::string>().empty();
    return !value.is_null();
}

}  // namespace

Json VerificationStatuses() {
    return Json::array({"Error", "Unsupported", "Timeout", "Unknown", "Sampled",
                        "Refuted", "Proved"});
}

Json CheckStatusContract(const Json& result) {
    if (!result.is_object()) {
        return Refusal("status.bad_result", "a verification result must be an object");
    }
    const std::string status = result.value("status", "");
    if (Rank(status) < 0) {
        return Refusal("status.unknown",
                       "'" + status + "' is not one of the seven verification statuses");
    }
    // Refuted needs a witness. Inductive non-convergence and "no proof found" are not
    // counterexamples, and calling them Refuted would send the user hunting a bug that was
    // never demonstrated.
    if (status == "Refuted") {
        if (!result.contains("counterexample") || result["counterexample"].is_null()) {
            return Refusal("status.refuted_without_counterexample",
                           "Refuted requires a concrete counterexample; a failed proof "
                           "attempt is Unknown");
        }
    }
    // Proved needs an unbounded argument. Bounded model checking that found nothing is
    // Sampled (or Unknown) - it is not a proof, and the two must not be conflated.
    if (status == "Proved") {
        if (!result.value("unbounded", false)) {
            return Refusal("status.proved_bounded",
                           "Proved requires `unbounded: true`; a bounded or sampled "
                           "exploration is Sampled (or Unknown), never Proved");
        }
        if (!HasText(result, "method")) {
            return Refusal("status.missing_reason",
                           "Proved requires the method that establishes it");
        }
    }
    if (status == "Sampled") {
        if (!result.value("bounded", false)) {
            return Refusal("status.missing_budget",
                           "Sampled requires `bounded: true` and the sample size; a sample "
                           "is a budget, not a proof");
        }
        if (!result.contains("samples") || !result["samples"].is_number()) {
            return Refusal("status.missing_budget",
                           "Sampled requires the number of samples taken");
        }
        if (!HasText(result, "note")) {
            return Refusal("status.missing_reason",
                           "Sampled requires a note saying what was explored");
        }
    }
    if (status == "Timeout" && !HasText(result, "budget")) {
        return Refusal("status.missing_budget",
                       "Timeout requires the budget that ran out");
    }
    if (status == "Unsupported" && !HasText(result, "reason")) {
        return Refusal("status.missing_reason",
                       "Unsupported requires the reason it does not apply");
    }
    if (status == "Error" && !HasText(result, "message")) {
        return Refusal("status.missing_reason", "Error requires its message");
    }
    return {{"schema", kStatusSchema},
            {"ok", true},
            {"status", status},
            {"proves", status == "Proved"},
            {"refutes", status == "Refuted"},
            {"note", status == "Sampled"
                         ? "a sample that found no counterexample: evidence, not a proof"
                         : status == "Proved" ? "an unbounded argument - it proves the property"
                                              : "no proof claim is made"}};
}

Json FoldStatuses(const Json& results) {
    if (!results.is_array() || results.empty()) {
        return Refusal("status.nothing_to_fold", "there is no result to fold");
    }
    std::string worst;
    std::string deciding;
    int worst_rank = 1000;
    for (const auto& result : results) {
        if (!result.is_object()) continue;
        const std::string status = result.value("status", "");
        const int rank = Rank(status);
        if (rank < 0) continue;
        if (rank < worst_rank) {
            worst_rank = rank;
            worst = status;
            deciding = result.value("name", result.value("check", ""));
        }
    }
    if (worst.empty()) {
        return Refusal("status.unknown",
                       "none of the results carries a status from the seven");
    }
    int proved = 0;
    int sampled = 0;
    for (const auto& result : results) {
        if (!result.is_object()) continue;
        const std::string status = result.value("status", "");
        if (status == "Proved") ++proved;
        if (status == "Sampled") ++sampled;
    }
    return {{"schema", kStatusSchema},
            {"ok", true},
            {"status", worst},
            {"decided_by", deciding},
            {"counts", {{"results", results.size()},
                        {"proved", proved},
                        {"sampled", sampled}}},
            {"note", worst == "Proved"
                         ? "every member is Proved"
                         : "the weakest member decides: a folded answer is never stronger "
                           "than its weakest status"}};
}

}  // namespace sigflow::graph_edit
