// U7.7: the re-parse check.  What decides is the semantic projection and provenance, not
// whether the graph still looks the same.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u7_reparse.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::CheckReparse;
using sigflow::graph_edit::SemanticProjection;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Origin() {
    return Json::array({{{"file", "rtl/top.v"}, {"start", 10}, {"end", 20}}});
}

Json Cell(const std::string& id, const std::string& name, const std::string& type,
          bool with_origin = true) {
    Json cell = {{"id", id}, {"name", name}, {"parent", "d1"}, {"cell_type", type},
                 {"source_unknown", !with_origin}};
    if (with_origin) cell["origins"] = Origin();
    return cell;
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "d1"}, {"name", name}, {"width", 1}};
}

// y is driven by `type`; a second cell exists so the counts can change.
Json Graph(const std::string& type, const std::string& cell_id = "k1",
           const std::string& cell_name = "$and$1", bool with_origin = true,
           bool extra_cell = false) {
    Json cells = Json::array();
    cells.push_back(Cell(cell_id, cell_name, type, with_origin));
    if (extra_cell) cells.push_back(Cell("kx", "$dummy", "$not"));
    Json graph = {{"schema", "sigflow.sgraph/1"},
                  {"version", "v1"},
                  {"top", "d1"},
                  {"defs", Json::array({{{"id", "d1"}, {"name", "top"},
                                         {"ports", Json::array()},
                                         {"instances", Json::array({"i1"})},
                                         {"cells", Json::array()}}})},
                  {"ports", Json::array()},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u1"},
                                              {"parent", "d1"},
                                              {"module_ref", "leaf"},
                                              {"origins", Origin()}}})},
                  {"cells", cells},
                  {"nets", Json::array({Net("n_y", "y"), Net("n_a", "a"),
                                        Net("n_b", "b"), Net("n_c", "c")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back({{"id", "c1"}, {"parent", "d1"}, {"owner", cell_id},
                                    {"pin", "Y"}, {"direction", "output"},
                                    {"net_ids", Json::array({"n_y"})}});
    graph["connections"].push_back({{"id", "c2"}, {"parent", "d1"}, {"owner", "i1"},
                                    {"pin", "a"}, {"direction", "input"},
                                    {"net_ids", Json::array({"n_a"})}});
    return graph;
}

// Built explicitly: a nested brace list here would become an array of arrays, and every
// `value()` on it would then throw instead of reading the argument.
Json OperatorIntent() {
    Json args = Json::object();
    args["target"] = "y";
    args["op"] = "|";
    Json intent = Json::object();
    intent["kind"] = "replace_operator";
    intent["args"] = args;
    return intent;
}

Json ConnectIntent() {
    Json args = Json::object();
    args["owner"] = "u1";
    args["pin"] = "a";
    args["to"] = "b";
    Json intent = Json::object();
    intent["kind"] = "connect";
    intent["args"] = args;
    return intent;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the operator is verified even though the cell was renamed and reshaped.
        {

            const Json before = Graph("$and");





            // After the write-back the optimiser produced a differently named cell, and an
            // extra one appeared: form changed, semantics are the requested $or.
            const Json after = Graph("$or", "k99", "$or$7", true, true);
            const Json check = CheckReparse(before, after, OperatorIntent());
            Check(check.value("ok", false), "u7.7/reparse: the operator change verifies",
                  check.dump().substr(0, 240));
            Check(check.value("semantics_ok", false), "u7.7/reparse: semantics match");
            Check(check["form"].value("changed", false),
                  "u7.7/reparse: the form did change (and that is fine)");
            Check(check.value("provenance_ok", false), "u7.7/reparse: provenance is intact");
        }
        // (b) the wrong operator fails, with expected and actual.
        {
            const Json check = CheckReparse(Graph("$and"), Graph("$and"), OperatorIntent());
            Check(!check.value("ok", true), "u7.7/reparse: a wrong operator fails");
            Check(!check.value("semantics_ok", true),
                  "u7.7/reparse: the semantic check reports the mismatch");
            bool named = false;
            for (const auto& item : check["checks"]) {
                if (item.value("what", "") == "operator" &&
                    item.value("expected", "") == "$or" &&
                    item.value("actual", "") == "$and") {
                    named = true;
                }
            }
            Check(named, "u7.7/reparse: both sides are named",
                  check["checks"].dump().substr(0, 200));
        }
        // (c) a deleted instance is verified as absent.
        {
            Json delete_args = Json::object();
            delete_args["instance"] = "u1";
            Json intent = Json::object();
            intent["kind"] = "delete_instance";
            intent["args"] = delete_args;
            Json after = Graph("$and");
            after["instances"] = Json::array();
            const Json check = CheckReparse(Graph("$and"), after, intent);
            Check(check.value("ok", false), "u7.7/reparse: the deletion verifies",
                  check.dump().substr(0, 200));
            const Json still_there = CheckReparse(Graph("$and"), Graph("$and"), intent);
            Check(!still_there.value("ok", true),
                  "u7.7/reparse: a still-present instance fails the check");
        }
        // (d) a connection is verified by the net that feeds the pin.
        {
            const Json intent = ConnectIntent();
            Json after = Graph("$and");
            // Re-point the pin to `b`.
            after["connections"][1]["net_ids"] = Json::array({"n_b"});
            const Json check = CheckReparse(Graph("$and"), after, intent);
            Check(check.value("ok", false), "u7.7/reparse: the connection verifies",
                  check.dump().substr(0, 200));
            Check(check["projection"]["after"].value("driver", "") == "b",
                  "u7.7/reparse: the projection names the driving net",
                  check["projection"]["after"].dump().substr(0, 160));
            const Json wrong = CheckReparse(Graph("$and"), Graph("$and"), intent);
            Check(!wrong.value("ok", true),
                  "u7.7/reparse: a pin still on the old net fails");
        }
        // (e) provenance: an object without a source location fails the check.
        {
            const Json before = Graph("$and");
            const Json after = Graph("$or", "k1", "$or$1", false);
            const Json check = CheckReparse(before, after, OperatorIntent());
            Check(check.value("semantics_ok", false),
                  "u7.7/reparse: the semantics are still right");
            Check(!check.value("provenance_ok", true),
                  "u7.7/reparse: missing provenance is reported");
            Check(!check.value("ok", true),
                  "u7.7/reparse: and it fails the overall answer");
            Check(check["missing_provenance"].size() == 1,
                  "u7.7/reparse: the object without provenance is listed",
                  check["missing_provenance"].dump());
            // The same candidate passes when provenance is not required.
            const Json lenient = CheckReparse(before, after, OperatorIntent(), false);
            Check(lenient.value("ok", false),
                  "u7.7/reparse: provenance can be waived explicitly",
                  lenient.dump().substr(0, 160));
        }
        // (f) form metrics are reported but never gate.
        {
            const Json before = Graph("$or");
            const Json after = Graph("$or", "k1", "$or$1", true, true);
            const Json check = CheckReparse(before, after, OperatorIntent());
            Check(check.value("ok", false),
                  "u7.7/reparse: a pure form change passes");
            Check(check["form"]["before"].value("cells", 0) !=
                      check["form"]["after"].value("cells", 0),
                  "u7.7/reparse: the cell count difference is reported",
                  check["form"].dump());
        }
        // (g) an unknown intent is refused instead of guessed.
        {
            Json mystery = Json::object();
            mystery["kind"] = "mystery";
            const Json check = CheckReparse(Graph("$and"), Graph("$and"), mystery);
            Check(!check.value("ok", true) &&
                      check["refusal"].value("code", "") == "reparse.unknown_intent",
                  "u7.7/reparse: an unknown intent is refused",
                  check["refusal"].dump());
        }
        // (h) the projection can be inspected on its own.
        {
            const Json projection = SemanticProjection(Graph("$or"), OperatorIntent());
            Check(projection.value("operator", "") == "$or",
                  "u7.7/reparse: the projection reads the operator",
                  projection.dump().substr(0, 160));
            Check(projection["form"].value("cells", 0) == 1,
                  "u7.7/reparse: the projection carries the form counts");
            Check(projection.value("kind", "") == "replace_operator",
                  "u7.7/reparse: the projection names its intent");
        }
        // (i) the check is deterministic.
        {
            const Json a = CheckReparse(Graph("$and"), Graph("$or"), OperatorIntent());
            const Json b = CheckReparse(Graph("$and"), Graph("$or"), OperatorIntent());
            Check(a.dump() == b.dump(), "u7.7/reparse: two checks agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u7_reparse_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u7_reparse_test passed\n");
    return 0;
}
