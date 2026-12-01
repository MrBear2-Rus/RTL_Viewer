#include "graph_edit/u2_verify_facade.h"

#include <string>
#include <vector>

#include "graph_edit/u2_candidate.h"
#include "graph_edit/u2_equiv.h"
#include "graph_edit/u2_post.h"
#include "graph_edit/u2_verify.h"

namespace sigflow::graph_edit {
namespace {

Json Check(const std::string& id, bool ok, const std::string& detail,
           const Json& extra = Json::object()) {
    Json check = {{"id", id}, {"ok", ok}, {"detail", detail}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) check[item.key()] = item.value();
    }
    return check;
}

}  // namespace

Json VerifyCandidate(const VerifyRequest& request) {
    Json checks = Json::array();
    Json skipped = Json::array();
    Json requested = Json::array();

    // 1. Structure: the re-elaborated candidate must match the edited IR.
    if (request.base_graph.is_object() && request.candidate_graph.is_object()) {
        requested.push_back("structure");
        const Json comparison =
            CompareCandidateIr(request.candidate_graph, request.base_graph);
        const bool ok = comparison.value("status", "") == "match";
        checks.push_back(Check("structure", ok,
                               ok ? "the candidate's structural digest matches the "
                                    "edited IR"
                                  : "the candidate differs from the edited IR",
                               {{"expected_digest",
                                 comparison.value("expected_digest", "")},
                                {"actual_digest", comparison.value("actual_digest", "")},
                                {"differences", comparison.value("differences",
                                                                 Json::array())}}));
    } else {
        skipped.push_back({{"id", "structure"},
                           {"reason", "no base graph and candidate graph were supplied"}});
    }

    // 2. Intent postcondition: a connect that landed.
    if (request.intent.is_object() && !request.intent.empty()) {
        requested.push_back("postcondition");
        const std::string owner = request.intent.value("owner", "");
        const std::string pin = request.intent.value("pin", "");
        const std::string src_owner = request.intent.value("src_owner", "");
        const std::string src_pin = request.intent.value("src_pin", "");
        if (owner.empty() || pin.empty() || src_owner.empty() || src_pin.empty()) {
            checks.push_back(Check("postcondition", false,
                                   "the declared connect is incomplete"));
        } else if (!request.candidate_graph.is_object()) {
            checks.push_back(Check("postcondition", false,
                                   "a postcondition needs the candidate graph"));
        } else {
            const Json result = CheckConnectApplied(request.candidate_graph, owner, pin,
                                                    src_owner, src_pin);
            checks.push_back(Check("postcondition", result.value("ok", false),
                                   result.value("detail", ""),
                                   {{"code", result.value("code", "")},
                                    {"bits", result.value("bits", Json::array())}}));
        }
    } else {
        skipped.push_back({{"id", "postcondition"},
                           {"reason", "no connect intent was declared"}});
    }

    // 3. Preserve domain: the observables the edit cannot touch.
    if (request.preserve_requested) {
        requested.push_back("preserve");
        if (request.preserve_definition.empty()) {
            checks.push_back(Check("preserve", false,
                                   "the preserve check needs a definition"));
        } else if (!request.candidate_graph.is_object()) {
            checks.push_back(Check("preserve", false,
                                   "a preserve check needs the candidate graph"));
        } else {
            const Json domain =
                PreserveAfterEdit(request.candidate_graph, request.preserve_definition,
                                  request.edited_owner);
            const bool ok = domain.value("ok", false) &&
                            !domain.value("points", Json::array()).empty();
            checks.push_back(Check(
                "preserve", ok,
                ok ? "the preserve domain is non-empty, so the edit is measurable"
                   : "the preserve domain is empty: everything observable depends on "
                     "the edit, so nothing is verified by preservation",
                {{"points", domain.value("points", Json::array())},
                 {"cone", domain.value("cone", 0)}}));
        }
    } else {
        skipped.push_back({{"id", "preserve"},
                           {"reason", "no preserve domain was requested"}});
    }

    // 4. Equivalence: miter + SAT over the real project.
    if (!request.equivalence_config.empty() && !request.candidate_sources.empty()) {
        requested.push_back("equivalence");
        std::vector<CandidateSource> sources;
        for (const auto& item : request.candidate_sources) {
            if (!item.is_object()) continue;
            CandidateSource source;
            source.name = item.value("name", "candidate.v");
            source.text = item.value("text", "");
            sources.push_back(source);
        }
        const Json proof = ProveEquivalent(request.equivalence_config, sources, "");
        const bool ok = proof.value("ok", false) && proof.value("equivalent", false);
        Json extra = {{"equivalent", proof.value("equivalent", false)},
                      {"method", proof.value("method", "")},
                      {"log_tail", proof.value("log_tail", "")}};
        if (!proof.value("ok", true)) extra["refusal"] = proof.value("refusal", Json());
        checks.push_back(Check("equivalence", ok,
                               ok ? "the candidate is proved equivalent to the base"
                                  : "equivalence was not proved",
                               extra));
    } else {
        skipped.push_back({{"id", "equivalence"},
                           {"reason", "no project and candidate sources were supplied"}});
    }

    if (requested.empty()) {
        return {{"schema", kVerificationSchema},
                {"ok", false},
                {"verdict", "refused"},
                {"requested", requested},
                {"checks", checks},
                {"skipped", skipped},
                {"refusal", {{"code", "verification.nothing_requested"},
                             {"message", "the request asks for no check at all, so it "
                                         "cannot be verified"}}}};
    }
    Json failed = Json::array();
    for (const auto& check : checks) {
        if (check.value("ok", false)) continue;
        failed.push_back(check.value("id", ""));
    }
    const bool proved = failed.empty();
    Json result = {{"schema", kVerificationSchema},
                   {"ok", proved},
                   {"verdict", proved ? "proved" : "failed"},
                   {"requested", requested},
                   {"checks", checks},
                   {"skipped", skipped},
                   {"counts", {{"requested", requested.size()},
                               {"checks", checks.size()},
                               {"failed", failed.size()},
                               {"skipped", skipped.size()}}}};
    if (!proved) {
        result["refusal"] = {{"code", "verification.checks_failed"},
                             {"message", "at least one requested check failed"},
                             {"failed", failed}};
    } else {
        result["refusal"] = nullptr;
        result["claim"] = "every requested check passed; checks listed in `skipped` "
                          "were not run and are not claimed";
    }
    return result;
}

}  // namespace sigflow::graph_edit
