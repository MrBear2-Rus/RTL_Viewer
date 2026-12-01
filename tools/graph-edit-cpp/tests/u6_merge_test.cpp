// U6.3: three-way merge by object identity.  Two edits that touch different pins of one
// cell merge automatically even though they sit on the same line of text; two edits to the
// same use site conflict even though they are far apart.
#include <cstdio>
#include <string>

#include "graph_edit/u6_merge.h"

using sigflow::graph_edit::ApplyMerge;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanMerge;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Def(const std::string& id, const std::string& name) {
    return {{"id", id},          {"name", name}, {"ports", Json::array()},
            {"instances", Json::array()},         {"cells", Json::array({"k1"})},
            {"attrs", Json::object()}};
}

Json Cell(const std::string& id, const std::string& type) {
    return {{"id", id}, {"name", "$cell"}, {"parent", "d1"}, {"cell_type", type}};
}

Json Conn(const std::string& id, const std::string& pin, const std::string& net) {
    return {{"id", id}, {"parent", "d1"}, {"owner", "k1"}, {"pin", pin},
            {"direction", "input"}, {"net_ids", Json::array({net})}};
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "d1"}, {"name", name}, {"width", 1}};
}

// base: cell k1 with A <- n_a, B <- n_b.
Json Base() {
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "v1"},
            {"top", "d1"},
            {"defs", Json::array({Def("d1", "top")})},
            {"ports", Json::array()},
            {"instances", Json::array()},
            {"cells", Json::array({Cell("k1", "$and")})},
            {"nets", Json::array({Net("n_a", "a"), Net("n_b", "b"),
                                  Net("n_c", "c")})},
            {"connections", Json::array({Conn("c_a", "A", "n_a"),
                                         Conn("c_b", "B", "n_b")})}};
}

Json WithPinA(Json graph, const std::string& net) {
    for (auto& connection : graph["connections"]) {
        if (connection.value("pin", "") == "A")
            connection["net_ids"] = Json::array({net});
    }
    return graph;
}

Json WithPinB(Json graph, const std::string& net) {
    for (auto& connection : graph["connections"]) {
        if (connection.value("pin", "") == "B")
            connection["net_ids"] = Json::array({net});
    }
    return graph;
}

Json WithType(Json graph, const std::string& type) {
    for (auto& cell : graph["cells"]) {
        if (cell.value("id", "") == "k1") cell["cell_type"] = type;
    }
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) a change on one side only is auto-merged.
        {
            const Json plan = PlanMerge(Base(), WithPinA(Base(), "n_c"), Base());
            Check(plan.value("ok", false), "u6.3/merge: the merge runs",
                  plan.dump().substr(0, 200));
            Check(plan.value("clean", false), "u6.3/merge: one-sided change is clean");
            Check(plan["counts"].value("auto_merged", 0) >= 1,
                  "u6.3/merge: it is reported as auto-merged");
            bool applied = false;
            for (const auto& row : plan["merged"]["connections"]) {
                if (row.value("id", "") != "c_a") continue;
                if (row["net_ids"][0].get<std::string>() == "n_c") applied = true;
            }
            Check(applied, "u6.3/merge: the change is in the merged graph");
        }
        // (b) different pins of one cell are independent, even though the text overlaps.
        {
            Json ours = WithPinA(Base(), "n_c");
            Json theirs = WithPinB(Base(), "n_c");
            const Json plan = PlanMerge(Base(), ours, theirs);
            Check(plan.value("clean", false),
                  "u6.3/merge: two different pins of one cell merge without a conflict",
                  plan["conflicts"].dump().substr(0, 240));
            bool pinA = false, pinB = false;
            for (const auto& row : plan["merged"]["connections"]) {
                if (row["net_ids"].empty()) continue;
                if (row.value("pin", "") == "A" &&
                    row["net_ids"][0].get<std::string>() == "n_c") {
                    pinA = true;
                }
                if (row.value("pin", "") == "B" &&
                    row["net_ids"][0].get<std::string>() == "n_c") {
                    pinB = true;
                }
            }
            Check(pinA && pinB,
                  "u6.3/merge: both independent changes survive");
        }
        // (c) the same use site changed differently is a conflict, even far apart in text.
        {
            Json ours = WithPinA(Base(), "n_c");
            Json theirs = WithPinA(Base(), "n_b");
            const Json plan = PlanMerge(Base(), ours, theirs);
            Check(!plan.value("clean", true),
                  "u6.3/merge: the same use site twice is a conflict");
            Check(plan["conflicts"].size() == 1,
                  "u6.3/merge: exactly one conflict is reported",
                  plan["conflicts"].dump().substr(0, 240));
            const Json& conflict = plan["conflicts"][0];
            Check(conflict.value("kind", "") == "modify/modify" &&
                      conflict.value("id", "") == "c_a",
                  "u6.3/merge: the conflicting object is named uniquely",
                  conflict.dump().substr(0, 200));
            Check(conflict.value("use_site", "") == "k1.A",
                  "u6.3/merge: the conflict names the use site",
                  conflict.value("use_site", ""));
            Check(!conflict["ours"].is_null() && !conflict["theirs"].is_null(),
                  "u6.3/merge: both sides are kept for a choice");
        }
        // (d) the same change on both sides is not a conflict.
        {
            const Json plan = PlanMerge(Base(), WithPinA(Base(), "n_c"),
                                        WithPinA(Base(), "n_c"));
            Check(plan.value("clean", false),
                  "u6.3/merge: an identical change on both sides merges cleanly");
            Check(plan["counts"].value("conflicts", -1) == 0,
                  "u6.3/merge: no conflict is reported");
        }
        // (e) additions on different ids both survive.
        {
            Json ours = Base();
            ours["nets"].push_back(Net("n_ours", "ours"));
            Json theirs = Base();
            theirs["nets"].push_back(Net("n_theirs", "theirs"));
            const Json plan = PlanMerge(Base(), ours, theirs);
            Check(plan.value("clean", false), "u6.3/merge: independent additions merge");
            bool has_ours = false, has_theirs = false;
            for (const auto& row : plan["merged"]["nets"]) {
                if (row.value("id", "") == "n_ours") has_ours = true;
                if (row.value("id", "") == "n_theirs") has_theirs = true;
            }
            Check(has_ours && has_theirs,
                  "u6.3/merge: both additions are in the merged graph");
        }
        // (f) delete on one side, modify on the other is a conflict.
        {
            Json ours = Base();
            Json kept = Json::array();
            for (const auto& row : ours["connections"]) {
                if (row.value("id", "") != "c_a") kept.push_back(row);
            }
            ours["connections"] = kept;
            const Json theirs = WithPinA(Base(), "n_b");
            const Json plan = PlanMerge(Base(), ours, theirs);
            Check(!plan.value("clean", true),
                  "u6.3/merge: delete against modify is a conflict");
            bool named = false;
            for (const auto& conflict : plan["conflicts"]) {
                if (conflict.value("id", "") == "c_a" &&
                    conflict.value("kind", "") == "delete/ours-modified") {
                    named = true;
                }
            }
            Check(named, "u6.3/merge: the delete/modify conflict is named",
                  plan["conflicts"].dump().substr(0, 240));
        }
        // (g) delete on both sides disappears, and no conflict is raised.
        {
            Json ours = Base();
            Json theirs = Base();
            for (Json* graph : {&ours, &theirs}) {
                Json kept = Json::array();
                for (const auto& row : (*graph)["connections"]) {
                    if (row.value("id", "") != "c_b") kept.push_back(row);
                }
                (*graph)["connections"] = kept;
            }
            const Json plan = PlanMerge(Base(), ours, theirs);
            Check(plan.value("clean", false),
                  "u6.3/merge: an agreed deletion is not a conflict");
            for (const auto& row : plan["merged"]["connections"]) {
                if (row.value("id", "") == "c_b") {
                    Check(false, "u6.3/merge: the deleted object is gone");
                }
            }
            Check(true, "u6.3/merge: the deleted object is gone");
        }
        // (h) applying a merge needs a choice for every conflict.
        {
            const Json plan = PlanMerge(Base(), WithPinA(Base(), "n_c"),
                                        WithPinA(Base(), "n_b"));
            const Json blocked = ApplyMerge(plan, Json::object());
            Check(!blocked.value("ok", true),
                  "u6.3/merge: unresolved conflicts block the apply");
            Check(blocked["refusal"].value("code", "") == "merge.unresolved_conflicts",
                  "u6.3/merge: the refusal names the reason",
                  blocked["refusal"].dump());
            Json choices = Json::object();
            choices["c_a"] = "theirs";
            const Json applied = ApplyMerge(plan, choices);
            Check(applied.value("ok", false), "u6.3/merge: a choice applies the merge",
                  applied.dump().substr(0, 200));
            bool theirs_won = false;
            for (const auto& row : applied["merged"]["connections"]) {
                if (row.value("id", "") != "c_a") continue;
                if (row["net_ids"][0].get<std::string>() == "n_b") theirs_won = true;
            }
            Check(theirs_won, "u6.3/merge: the chosen side is the one in the result");
        }
        // (i) a document that is not a graph is refused.
        {
            Check(PlanMerge(Json::object(), Base(), Base())["refusal"].value("code", "") ==
                      "merge.bad_graph",
                  "u6.3/merge: a document without definitions is refused");
        }
        // (j) the plan is deterministic.
        {
            const Json a = PlanMerge(Base(), WithPinA(Base(), "n_c"), WithPinB(Base(), "n_c"));
            const Json b = PlanMerge(Base(), WithPinA(Base(), "n_c"), WithPinB(Base(), "n_c"));
            Check(a.dump() == b.dump(), "u6.3/merge: two runs agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u6_merge_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u6_merge_test passed\n");
    return 0;
}
