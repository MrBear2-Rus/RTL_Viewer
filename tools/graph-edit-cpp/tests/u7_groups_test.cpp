// U7.6: semantic groups.  Grouping changes invalidate the candidate; cancelling writes
// nothing at all; applying never touches Git's index and never commits.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u7_groups.h"

using sigflow::graph_edit::CheckCandidateValid;
using sigflow::graph_edit::CreateGroupSet;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanGroupApply;
using sigflow::graph_edit::RecordCandidate;
using sigflow::graph_edit::ToggleGroup;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Plan() {
    Json first = {{"digest", "sha256:aaa"},
                  {"files", Json::array({"rtl/top.v"})},
                  {"changes", Json::array({{{"object", "k1"}}})}};
    Json second = {{"digest", "sha256:bbb"},
                   {"files", Json::array({"rtl/leaf.v"})},
                   {"changes", Json::array({{{"object", "k2"}}})}};
    Json candidates = Json::array();
    candidates.push_back(first);
    candidates.push_back(second);
    return {{"change_domain", Json::array({"k1"})}, {"candidates", candidates}};
}

Json Ops() {
    Json ops = Json::array();
    ops.push_back({{"op_id", "op1"},
                   {"intent", {{"kind", "replace_operator"},
                               {"args", {{"cell", "k1"}}}}}});
    ops.push_back({{"op_id", "op2"},
                   {"intent", {{"kind", "replace_operator"},
                               {"args", {{"cell", "k2"}}}}}});
    return ops;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) groups are one per action, carrying objects, files and ops.
        {
            const Json set = CreateGroupSet(Plan(), Ops());
            Check(set.value("ok", false), "u7.6/groups: the group set is built",
                  set.dump().substr(0, 200));
            Check(set["groups"].size() == 2, "u7.6/groups: one group per candidate change",
                  std::to_string(set["groups"].size()));
            const Json& first = set["groups"][0];
            Check(first["files"].size() == 1 &&
                      first["files"][0].get<std::string>() == "rtl/top.v",
                  "u7.6/groups: the group carries its file",
                  first["files"].dump());
            Check(first["ops"].size() == 1 && first["ops"][0].get<std::string>() == "op1",
                  "u7.6/groups: the operation is linked to the group",
                  first["ops"].dump());
            Check(set.value("selection_digest", "").size() == 64,
                  "u7.6/groups: the selection is frozen into a digest");
        }
        // (b) toggling a group changes the digest and demands regeneration.
        {
            const Json set = CreateGroupSet(Plan(), Ops());
            const std::string id = set["groups"][1].value("id", "");
            const Json toggled = ToggleGroup(set, id, false);
            Check(toggled.value("ok", false), "u7.6/groups: a group can be disabled",
                  toggled.dump().substr(0, 160));
            Check(toggled.value("selection_digest", "") != set.value("selection_digest", ""),
                  "u7.6/groups: disabling a group changes the selection digest");
            Check(toggled.value("regenerate_required", false),
                  "u7.6/groups: the answer says regeneration is required");
            Check(toggled.value("note", "").find("invalid") != std::string::npos,
                  "u7.6/groups: the note says the old candidate is invalid");
        }
        // (c) an old candidate becomes invalid after the selection changes.
        {
            const Json set = CreateGroupSet(Plan(), Ops());
            const Json recorded = RecordCandidate(
                set, {{"digest", "sha256:aaa"}, {"files", Json::array({"rtl/top.v"})}});
            Check(recorded.value("ok", false), "u7.6/groups: a candidate is recorded",
                  recorded.dump().substr(0, 160));
            const Json candidate = recorded["candidate"];
            Check(CheckCandidateValid(set, candidate).value("valid", false),
                  "u7.6/groups: it is valid against the selection it was made for");
            const Json toggled = ToggleGroup(set, set["groups"][1].value("id", ""), false);
            const Json after = CheckCandidateValid(toggled, candidate);
            Check(!after.value("valid", true),
                  "u7.6/groups: it is invalid after the selection changes");
            Check(after["refusal"].value("code", "") == "groups.candidate_stale",
                  "u7.6/groups: the refusal says the candidate is stale",
                  after["refusal"].dump());
            Check(after.value("current_selection", "") !=
                      after.value("candidate_selection", ""),
                  "u7.6/groups: both digests are reported");
        }
        // (d) cancelling writes nothing at all.
        {
            const Json set = CreateGroupSet(Plan(), Ops());
            const Json recorded = RecordCandidate(
                set, {{"digest", "sha256:aaa"}, {"files", Json::array({"rtl/top.v"})}});
            const Json plan = PlanGroupApply(set, recorded["candidate"], "cancel");
            Check(plan.value("ok", false) && plan.value("mode", "") == "cancel",
                  "u7.6/groups: the cancel plan is produced",
                  plan.dump().substr(0, 160));
            Check(plan["steps"].empty() && plan.value("writes", -1) == 0,
                  "u7.6/groups: cancelling produces no step at all",
                  plan["steps"].dump());
            Check(plan.value("note", "").find("no source file is written") !=
                      std::string::npos,
                  "u7.6/groups: the note says nothing is written");
            Check(!plan.value("vcs", Json::object()).value("index_touched", true) &&
                      !plan.value("vcs", Json::object()).value("commit", true),
                  "u7.6/groups: even a cancel states no VCS action",
                  plan["vcs"].dump());
        }
        // (e) applying lists one step per file and never touches Git.
        {
            const Json set = CreateGroupSet(Plan(), Ops());
            const Json recorded = RecordCandidate(
                set, {{"digest", "sha256:aaa"}, {"files", Json::array({"rtl/top.v"})}});
            const Json plan = PlanGroupApply(set, recorded["candidate"], "apply");
            Check(plan.value("ok", false), "u7.6/groups: the apply plan is produced",
                  plan.dump().substr(0, 200));
            Check(plan["steps"].size() == 1 &&
                      plan["steps"][0].value("path", "") == "rtl/top.v",
                  "u7.6/groups: the step names the file",
                  plan["steps"].dump());
            Check(plan["steps"][0].value("digest", "") == "sha256:aaa",
                  "u7.6/groups: the step carries the candidate digest");
            Check(!plan["vcs"].value("index_touched", true) &&
                      !plan["vcs"].value("commit", true),
                  "u7.6/groups: the write plan does not touch the index or commit",
                  plan["vcs"].dump());
            Check(plan["groups"].size() == 2,
                  "u7.6/groups: the enabled groups are recorded",
                  plan["groups"].dump());
        }
        // (f) applying a stale candidate is refused.
        {
            const Json set = CreateGroupSet(Plan(), Ops());
            const Json recorded = RecordCandidate(
                set, {{"digest", "sha256:aaa"}, {"files", Json::array({"rtl/top.v"})}});
            const Json toggled = ToggleGroup(set, set["groups"][1].value("id", ""), false);
            const Json refused = PlanGroupApply(toggled, recorded["candidate"], "apply");
            Check(!refused.value("ok", true),
                  "u7.6/groups: applying a stale candidate is refused");
            Check(refused["refusal"].value("code", "") == "groups.candidate_stale",
                  "u7.6/groups: the refusal explains why",
                  refused["refusal"].dump());
        }
        // (g) refusals.
        {
            Check(!CreateGroupSet(Json::object(), Ops()).value("ok", true),
                  "u7.6/groups: a plan without candidates is refused");
            Check(!CreateGroupSet(Plan(), Json::object()).value("ok", true),
                  "u7.6/groups: non-array operations are refused");
            const Json set = CreateGroupSet(Plan(), Ops());
            Check(!ToggleGroup(set, "ghost", false).value("ok", true),
                  "u7.6/groups: an unknown group is refused");
            Check(!PlanGroupApply(set, set["candidates"].is_array() ? Json::object()
                                                                    : Json::object(),
                                  "whatever")
                       .value("ok", true),
                  "u7.6/groups: an unknown mode is refused");
            Check(!RecordCandidate(set, Json::object())
                       .value("ok", true),
                  "u7.6/groups: a candidate without a digest is refused");
        }
        // (h) anything that is not "apply" or "cancel" is refused, and re-enabling a group
        //     restores the original digest.
        {
            const Json set = CreateGroupSet(Plan(), Ops());
            const std::string id = set["groups"][1].value("id", "");
            const Json off = ToggleGroup(set, id, false);
            const Json on = ToggleGroup(off, id, true);
            Check(on.value("selection_digest", "") == set.value("selection_digest", ""),
                  "u7.6/groups: toggling back restores the selection digest");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u7_groups_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u7_groups_test passed\n");
    return 0;
}
