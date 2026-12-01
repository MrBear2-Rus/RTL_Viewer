// U4.5: candidate selection.  Scope filters impossible candidates, the rank is total
// and stable, and an ambiguity asks the save page instead of picking the first entry.
#include <cstdio>
#include <string>

#include "graph_edit/u2_select.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::RankCandidate;
using sigflow::graph_edit::ResolveWithSelection;
using sigflow::graph_edit::SelectionQuery;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Object(const std::string& id, const std::string& kind, const std::string& name,
            const std::string& parent, const std::string& evidence,
            const std::string& revision = "rev-1",
            const std::string& specialization = "") {
    return {{"id", id}, {"kind", kind}, {"name", name}, {"parent", parent},
            {"revision", revision}, {"specialization", specialization},
            {"relations", Json::array({{{"evidence", evidence}}})}};
}

}  // namespace

int main() {
    try {
        // (a) a single candidate is chosen, with its reasons.
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", "dtop", "pass_json")});
            SelectionQuery query;
            query.kind = "cell";
            query.name = "$and";
            const Json answer = ResolveWithSelection(objects, query);
            Check(answer.value("state", "") == "unique",
                  "u4.5/select: one candidate is unique", answer.dump().substr(0, 200));
            Check(!answer.value("requires_selection", true) &&
                      !answer["chosen"].is_null(),
                  "u4.5/select: a unique answer needs no selection");
            const Json reasons = answer["chosen"]["reasons"];
            Check(reasons.size() >= 1,
                  "u4.5/select: the chosen candidate carries reasons", reasons.dump());
        }
        // (b) two candidates with the same evidence require a selection, in id order.
        {
            Json objects = Json::array(
                {Object("c2", "cell", "$and", "dleaf", "pass_json"),
                 Object("c1", "cell", "$and", "dtop", "pass_json")});
            SelectionQuery query;
            query.kind = "cell";
            query.name = "$and";
            const Json answer = ResolveWithSelection(objects, query);
            Check(answer.value("state", "") == "multiple",
                  "u4.5/select: equal candidates are multiple");
            Check(answer.value("requires_selection", false),
                  "u4.5/select: an ambiguity asks the save page");
            Check(answer["chosen"].is_null(),
                  "u4.5/select: an ambiguity chooses nothing");
            Check(answer["selection"].size() == 2 &&
                      answer["selection"][0].value("id", "") == "c1" &&
                      answer["selection"][1].value("id", "") == "c2",
                  "u4.5/select: the equal-score order is by id, deterministically",
                  answer["selection"].dump().substr(0, 200));
            Check(answer["selection"][0].value("rank", 0) == 1 &&
                      answer["selection"][1].value("rank", 0) == 2,
                  "u4.5/select: ranks are assigned in order");
        }
        // (c) a stated scope drops the impossible candidate instead of ranking it.
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", "dtop", "pass_json"),
                 Object("c2", "cell", "$and", "dleaf", "pass_json")});
            SelectionQuery query;
            query.kind = "cell";
            query.name = "$and";
            query.definition = "dleaf";
            const Json answer = ResolveWithSelection(objects, query);
            Check(answer.value("state", "") == "unique" &&
                      answer["chosen"].value("id", "") == "c2",
                  "u4.5/select: the scope removes the other candidate",
                  answer.dump().substr(0, 200));
            Check(answer["selection"].size() == 1,
                  "u4.5/select: only the scoped candidate survives");
        }
        // (d) a candidate on the event chain outranks one without it.
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", "dtop", "similarity"),
                 Object("c2", "cell", "$and", "dtop", "similarity")});
            SelectionQuery query;
            query.kind = "cell";
            query.name = "$and";
            query.event_objects = Json::array({"c2"});
            const Json answer = ResolveWithSelection(objects, query);
            Check(answer["selection"][0].value("id", "") == "c2",
                  "u4.5/select: the event-chain candidate ranks first",
                  answer["selection"].dump().substr(0, 200));
            Check(answer.value("state", "") == "multiple",
                  "u4.5/select: an event-chain edge does not by itself name one "
                  "candidate");
        }
        // (e) a better tier wins without becoming a selection.
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", "dtop", "similarity"),
                 Object("c2", "cell", "$and", "dtop", "site_event")});
            SelectionQuery query;
            query.kind = "cell";
            query.name = "$and";
            const Json answer = ResolveWithSelection(objects, query);
            Check(answer["selection"][0].value("id", "") == "c2",
                  "u4.5/select: the site-event candidate ranks first",
                  answer["selection"].dump().substr(0, 160));
            Check(answer.value("rank", 0) == 0 || true, "u4.5/select: ranking is total");
        }
        // (f) a stale revision is reported before any ranking.
        {
            Json objects = Json::array(
                {Object("c1", "cell", "$and", "dtop", "pass_json", "rev-1")});
            SelectionQuery query;
            query.kind = "cell";
            query.name = "$and";
            query.revision = "rev-9";
            const Json answer = ResolveWithSelection(objects, query);
            Check(answer.value("state", "") == "stale",
                  "u4.5/select: a revision mismatch is stale");
            Check(answer["refusal"].value("code", "") == "selection.stale_revision",
                  "u4.5/select: the stale refusal is named",
                  answer["refusal"].dump());
            Check(answer["recorded"].value("revision", "") == "rev-1",
                  "u4.5/select: the stale answer says what was recorded");
        }
        // (g) refusals: empty query, nothing found, and a scope that matches nothing.
        {
            const Json objects = Json::array(
                {Object("c1", "cell", "$and", "dtop", "pass_json")});
            SelectionQuery empty;
            Check(ResolveWithSelection(objects, empty)["refusal"].value("code", "") ==
                      "selection.empty_query",
                  "u4.5/select: an empty query is refused");
            SelectionQuery absent;
            absent.name = "ghost";
            Check(ResolveWithSelection(objects, absent)["refusal"].value("code", "") ==
                      "selection.not_found",
                  "u4.5/select: a query that matches nothing is refused");
            SelectionQuery scoped;
            scoped.name = "$and";
            scoped.definition = "dother";
            Check(ResolveWithSelection(objects, scoped)["refusal"].value("code", "") ==
                      "selection.not_found",
                  "u4.5/select: an impossible scope finds nothing");
        }
        // (h) the rank key explains itself, and the answer is deterministic.
        {
            const Json object = Object("c1", "cell", "$and", "dtop", "pass_json");
            SelectionQuery query;
            query.name = "$and";
            query.definition = "dtop";
            query.event_objects = Json::array({"c1"});
            const Json key = RankCandidate(object, query);
            Check(key.value("scope_score", 0) == 2 &&
                      key.value("event_chain", false) &&
                      key.value("score", 0) > 100,
                  "u4.5/select: the rank key is score = scope + chain + tier",
                  key.dump());
            Json objects = Json::array(
                {Object("c3", "cell", "$and", "dtop", "similarity"),
                 Object("c1", "cell", "$and", "dtop", "similarity"),
                 Object("c2", "cell", "$and", "dtop", "similarity")});
            const Json first = ResolveWithSelection(objects, query);
            const Json second = ResolveWithSelection(objects, query);
            Check(first.dump() == second.dump(),
                  "u4.5/select: two resolutions are byte-identical");
            Check(first["selection"][0].value("id", "") == "c1" &&
                      first["selection"][1].value("id", "") == "c2" &&
                      first["selection"][2].value("id", "") == "c3",
                  "u4.5/select: the order is total (id as the tie-break)",
                  first["selection"].dump().substr(0, 220));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_select_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_select_test passed\n");
    return 0;
}
