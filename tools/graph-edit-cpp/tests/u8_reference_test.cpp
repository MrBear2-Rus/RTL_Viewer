// U8.2: the independent reference.  The expected design comes from (original, intent) only;
// the candidate is compared against it and never fed into it; shared components are declared
// with the risk they carry.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u8_reference.h"

using sigflow::graph_edit::BuildExpectedDesign;
using sigflow::graph_edit::CheckAgainstReference;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PostconditionOf;
using sigflow::graph_edit::SharedComponentReport;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Cell(const std::string& id, const std::string& type) {
    return {{"id", id}, {"name", "$" + type}, {"parent", "d1"}, {"cell_type", type}};
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "d1"}, {"name", name}, {"width", 1}};
}

Json Graph(const std::string& type) {
    Json graph = {{"schema", "sigflow.sgraph/1"},
                  {"version", "v1"},
                  {"top", "d1"},
                  {"defs", Json::array({{{"id", "d1"}, {"name", "top"},
                                         {"ports", Json::array()},
                                         {"instances", Json::array({"i1"})},
                                         {"cells", Json::array({"k1"})}}})},
                  {"ports", Json::array()},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u1"},
                                              {"parent", "d1"},
                                              {"module_ref", "leaf"}}})},
                  {"cells", Json::array({Cell("k1", type)})},
                  {"nets", Json::array({Net("n_y", "y"), Net("n_a", "a"),
                                        Net("n_b", "b")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back({{"id", "c1"}, {"parent", "d1"}, {"owner", "k1"},
                                    {"pin", "Y"}, {"direction", "output"},
                                    {"net_ids", Json::array({"n_y"})}});
    graph["connections"].push_back({{"id", "c2"}, {"parent", "d1"}, {"owner", "i1"},
                                    {"pin", "a"}, {"direction", "input"},
                                    {"net_ids", Json::array({"n_a"})}});
    return graph;
}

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

Json DeleteIntent() {
    Json args = Json::object();
    args["instance"] = "u1";
    Json intent = Json::object();
    intent["kind"] = "delete_instance";
    intent["args"] = args;
    return intent;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) every family has a postcondition in words.
        {
            for (const char* family : {"replace_operator", "delete_instance", "connect",
                                       "set_constant"}) {
                const Json postcondition = PostconditionOf(family);
                Check(postcondition.value("ok", false) &&
                          !postcondition.value("postcondition", "").empty(),
                      std::string("u8.2/ref: ") + family + " states its postcondition",
                      postcondition.dump().substr(0, 160));
            }
            Check(!PostconditionOf("mystery").value("ok", true),
                  "u8.2/ref: an unknown family has no postcondition");
        }
        // (b) the expected design is a function of (original, intent) only.
        {
            const Json original = Graph("$and");
            const Json first = BuildExpectedDesign(original, OperatorIntent());
            const Json second = BuildExpectedDesign(original, OperatorIntent());
            Check(first.value("ok", false), "u8.2/ref: the expected design is built",
                  first.dump().substr(0, 200));
            Check(first["expected"].dump() == second["expected"].dump(),
                  "u8.2/ref: two builds agree");
            Check(first.value("expected", Json::object()).value("operator", "") == "$or",
                  "u8.2/ref: the expectation is the requested operator, not the current one",
                  first["expected"].dump());
            Check(first.value("expected", Json::object()).value("original_operator", "") ==
                      "$and",
                  "u8.2/ref: the original operator is recorded separately");
            bool declares = false;
            for (const auto& item : first["inputs"]) {
                if (item.get<std::string>() == "original") declares = true;
            }
            Check(declares, "u8.2/ref: the inputs are declared");
            bool never_reads = false;
            for (const auto& item : first["does_not_read"]) {
                if (item.get<std::string>() == "candidate") never_reads = true;
            }
            Check(never_reads,
                  "u8.2/ref: the expected design declares that it never reads the candidate");
        }
        // (c) a good candidate matches, a bad one does not.
        {
            const Json original = Graph("$and");
            const Json expected = BuildExpectedDesign(original, OperatorIntent());
            const Json good = CheckAgainstReference(Graph("$or"), expected, OperatorIntent());
            Check(good.value("matches_reference", false),
                  "u8.2/ref: the correct candidate matches",
                  good.dump().substr(0, 200));
            const Json bad = CheckAgainstReference(Graph("$and"), expected, OperatorIntent());
            Check(!bad.value("matches_reference", true),
                  "u8.2/ref: the unchanged candidate does not match");
            bool named = false;
            for (const auto& item : bad["checks"]) {
                if (item.value("what", "") == "operator" &&
                    item.value("expected", "") == "$or" &&
                    item.value("actual", "") == "$and") {
                    named = true;
                }
            }
            Check(named, "u8.2/ref: the mismatch names both sides");
        }
        // (d) deletion and connection families work the same way.
        {
            const Json original = Graph("$and");
            const Json expected = BuildExpectedDesign(original, DeleteIntent());
            Check(expected.value("expected", Json::object()).value("present_before", false),
                  "u8.2/ref: the deletion reference records that it was there");
            Json without = Graph("$and");
            without["instances"] = Json::array();
            Check(CheckAgainstReference(without, expected, DeleteIntent())
                      .value("matches_reference", false),
                  "u8.2/ref: a candidate without the instance matches");
            Check(!CheckAgainstReference(Graph("$and"), expected, DeleteIntent())
                       .value("matches_reference", true),
                  "u8.2/ref: a candidate still holding it does not");

            const Json connectExpected = BuildExpectedDesign(original, ConnectIntent());
            Json rewired = Graph("$and");
            rewired["connections"][1]["net_ids"] = Json::array({"n_b"});
            Check(CheckAgainstReference(rewired, connectExpected, ConnectIntent())
                      .value("matches_reference", false),
                  "u8.2/ref: the rewired pin matches the reference");
        }
        // (e) a refusal when the intent lacks a field.
        {
            Json broken = Json::object();
            broken["kind"] = "replace_operator";
            Json args = Json::object();
            args["target"] = "y";          // no operator
            broken["args"] = args;
            const Json refused = BuildExpectedDesign(Graph("$and"), broken);
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") == "reference.missing_field",
                  "u8.2/ref: a missing field is refused",
                  refused["refusal"].dump());
        }
        // (f) shared components must be declared, and the risk is stated.
        {
            const Json missing = SharedComponentReport(Json::object());
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") ==
                          "reference.shared_not_declared",
                  "u8.2/ref: an undeclared shared list is refused",
                  missing["refusal"].dump());
            Json options = Json::object();
            options["shared"] = Json::array({"yosys", "elaborator"});
            const Json report = SharedComponentReport(options);
            Check(report.value("ok", false), "u8.2/ref: the report is produced",
                  report.dump().substr(0, 200));
            Check(report.value("same_elaborator", false) &&
                      report.value("same_solver", false),
                  "u8.2/ref: both shared components are recognised",
                  report.dump().substr(0, 200));
            Check(report.value("risk", "").find("share") != std::string::npos,
                  "u8.2/ref: the risk is stated", report.value("risk", ""));
            Check(report["mitigations"].size() >= 2,
                  "u8.2/ref: the mitigations are listed",
                  report["mitigations"].dump());
        }
        // (g) an empty shared list is allowed, and then nothing is claimed.
        {
            Json options = Json::object();
            options["shared"] = Json::array();
            const Json report = SharedComponentReport(options);
            Check(report.value("ok", false),
                  "u8.2/ref: an explicitly empty shared list is allowed");
            Check(!report.value("same_elaborator", true) &&
                      !report.value("same_solver", true),
                  "u8.2/ref: no component is claimed as shared");
            Check(report.value("risk", "").find("no shared component") != std::string::npos,
                  "u8.2/ref: the risk says the comparison can see either side");
        }
        // (h) the comparison refuses a non-verdict as its reference.
        {
            Check(!CheckAgainstReference(Graph("$and"), Json::object(), OperatorIntent())
                       .value("ok", true),
                  "u8.2/ref: a reference that is not a verdict is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u8_reference_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u8_reference_test passed\n");
    return 0;
}
