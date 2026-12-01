// Structural identity of a candidate: order independence, telemetry exclusion and
// actionable differences.  These are the properties the verification path relies on.
#include <cstdio>
#include <string>

#include "graph_edit/u2_candidate.h"

using sigflow::graph_edit::ChangeGroups;
using sigflow::graph_edit::CompareCandidateIr;
using sigflow::graph_edit::SelectedOps;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::StructuralDigest;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Graph() {
    return {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
            {"defs", Json::array({{{"id", "dtop"}, {"name", "top"}},
                                  {{"id", "dand"}, {"name", "and2"}}})},
            {"ports", Json::array({{{"id", "pa"}, {"name", "a"}, {"direction", "input"}},
                                   {{"id", "py"}, {"name", "y"}, {"direction", "output"}}})},
            {"instances", Json::array({{{"id", "i1"}, {"name", "u_and"},
                                        {"parent", "dtop"}, {"module_ref", "and2"}}})},
            {"cells", Json::array({{{"id", "c1"}, {"name", "$and"}, {"parent", "dand"},
                                    {"cell_type", "$and"}}})},
            {"nets", Json::array({{{"id", "n1"}, {"name", "a"}, {"parent", "dtop"}},
                                  {{"id", "n2"}, {"name", "y"}, {"parent", "dtop"}}})},
            {"connections", Json::array({{{"id", "x1"}, {"owner", "i1"}, {"pin", "a"},
                                          {"parent", "dtop"}, {"net_ids", Json::array({"n1"})}}})},
            {"pass_observations", Json::array({{{"pass", 1}, {"status", "current"}}})},
            {"transformation_events", Json::array()}};
}

}  // namespace

int main() {
    try {
        std::printf("stage-a\n");  // (a) identical graphs match and share a digest.
        {
            const Json graph = Graph();
            const auto comparison = CompareCandidateIr(graph, graph);
            Check(comparison.value("status", "") == "match",
                  "u4.5/candidate: identical graphs match", comparison.dump());
            Check(comparison.value("expected_digest", "") ==
                      comparison.value("actual_digest", ""),
                  "u4.5/candidate: the digests agree on a match");
            Check(comparison.value("expected_digest", "").size() == 64,
                  "u4.5/candidate: the digest is a SHA-256 hex string");
        }
        std::printf("stage-b\n");  // (b) table order does not matter.
        {
            Json first = Graph();
            Json second = Graph();
            std::swap(second["defs"][0], second["defs"][1]);
            std::swap(second["nets"][0], second["nets"][1]);
            Check(StructuralDigest(first) == StructuralDigest(second),
                  "u4.5/candidate: a permuted table yields the same digest");
            Check(CompareCandidateIr(second, first).value("status", "") == "match",
                  "u4.5/candidate: a permuted candidate still matches");
        }
        std::printf("stage-c\n");  // (c) telemetry changes are not design changes.
        {
            Json edited = Graph();
            edited["pass_observations"] = Json::array(
                {{{"pass", 1}, {"status", "stale"}}});
            edited["transformation_events"] = Json::array({{{"kind", "merged"}}});
            Check(StructuralDigest(edited) == StructuralDigest(Graph()),
                  "u4.5/candidate: telemetry is excluded from the digest");
            Check(CompareCandidateIr(edited, Graph()).value("status", "") == "match",
                  "u4.5/candidate: stale telemetry does not fail the comparison");
        }
        std::printf("stage-d\n");  // (d) a changed object is a mismatch with an actionable difference.
        {
            Json edited = Graph();
            edited["nets"][1]["name"] = "y_renamed";
            const auto comparison = CompareCandidateIr(edited, Graph());
            Check(comparison.value("status", "") == "mismatch",
                  "u4.5/candidate: a renamed net is a mismatch");
            const Json differences = comparison.value("differences", Json::array());
            bool named = false;
            for (const auto& item : differences) {
                if (item.value("table", "") == "nets" &&
                    item.value("kind", "") == "changed" &&
                    item.value("id", "") == "n2") {
                    named = true;
                }
            }
            Check(named,
                  "u4.5/candidate: the difference names the table, the id and the kind",
                  differences.dump());
            Check(comparison.value("reason", "").find("differs") != std::string::npos,
                  "u4.5/candidate: a mismatch carries a reason");
        }
        std::printf("stage-e\n");  // (e) a missing and an extra object are reported separately.
        {
            Json edited = Graph();
            edited["cells"] = Json::array();                       // removed c1
            edited["instances"].push_back({{"id", "i2"}, {"name", "u_extra"},
                                           {"parent", "dtop"},
                                           {"module_ref", "and2"}});
            const Json differences = CompareCandidateIr(edited, Graph())
                                         .value("differences", Json::array());
            bool missing = false;
            bool extra = false;
            for (const auto& item : differences) {
                if (item.value("id", "") == "c1" &&
                    item.value("kind", "") == "missing_in_candidate") missing = true;
                if (item.value("id", "") == "i2" &&
                    item.value("kind", "") == "extra_in_candidate") extra = true;
            }
            Check(missing && extra,
                  "u4.5/candidate: a removal and an addition are both reported",
                  differences.dump());
        }
        std::printf("stage-f\n");  // (f) a graph without the tables is still comparable (empty tables).
        {
            Json bare = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"}};
            const auto comparison = CompareCandidateIr(bare, bare);
            Check(comparison.value("status", "") == "match",
                  "u4.5/candidate: a graph without tables compares to itself");
            Json with_tables = Graph();
            Check(CompareCandidateIr(with_tables, bare).value("status", "") ==
                      "mismatch",
                  "u4.5/candidate: a missing table is a real difference");
        }

        // (g) change groups: one per operation, with a connect depending on the group
        // that created the object it references.
        {
            Json draft = {{"schema", "sigflow.sgraph-draft/1"}, {"ops", Json::array()}};
            draft["ops"].push_back({{"op_id", "op1"}, {"revision", 1},
                                    {"intent", {{"kind", "add_instance"}, {"group", "add_instance:u1"}}},
                                    {"effect", {{"instance", "i1"}, {"name", "u1"},
                                                {"module_ref", "and2"}}}});
            draft["ops"].push_back({{"op_id", "op2"}, {"revision", 2},
                                    {"intent", {{"kind", "connect"},
                                                {"group", "connect:u1.d"},
                                                {"args", {{"owner", "i1"}, {"src_owner", "i2"}}}}},
                                    {"effect", {{"owner_name", "u1"}, {"pin", "d"},
                                                {"src_name", "u2"}, {"src_pin", "y"}}}});
            draft["ops"].push_back({{"op_id", "op3"}, {"revision", 3},
                                    {"intent", {{"kind", "delete_instance"},
                                                {"group", "delete_instance:u3"}}},
                                    {"effect", {{"name", "u3"}}}});
            const Json groups = ChangeGroups(draft);
            Check(groups.size() == 3, "u5.7/candidate: one group per operation",
                  std::to_string(groups.size()));
            const Json& connect = groups[1];
            Check(connect.value("id", "") == "connect:u1.d",
                  "u5.7/candidate: the group id comes from the intent",
                  connect.dump());
            Check(connect["depends_on"].size() == 1 &&
                      connect["depends_on"][0].get<std::string>() == "add_instance:u1",
                  "u5.7/candidate: a connect depends on the group that created the owner",
                  connect["depends_on"].dump());
            Check(connect.value("title", "").find("u2.y") != std::string::npos,
                  "u5.7/candidate: the title names both pins",
                  connect.value("title", ""));
            Check(groups[0].value("title", "").find("place instance u1") !=
                      std::string::npos,
                  "u5.7/candidate: an instance title names the instance and module",
                  groups[0].value("title", ""));
            Check(groups[2]["affects"].size() == 1 &&
                      groups[2]["affects"][0].get<std::string>() == "u3",
                  "u5.7/candidate: deleting an instance affects that instance",
                  groups[2]["affects"].dump());
            const Json selected = SelectedOps(draft, {"connect:u1.d"});
            Check(selected.size() == 1 &&
                      selected[0].value("op_id", "") == "op2",
                  "u5.7/candidate: selecting a group selects exactly its operations",
                  selected.dump());
            const Json everything = SelectedOps(draft, {});
            Check(everything.size() == 3,
                  "u5.7/candidate: an empty selection means every operation",
                  std::to_string(everything.size()));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_candidate_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_candidate_test passed\n");
    return 0;
}
