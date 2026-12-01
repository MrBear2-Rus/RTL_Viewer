// U8.3: the preserve domain.  The candidate may change what was authorised and what depends
// on it; anything else must be identical to the old design, proved by exhausting the input
// domain.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u8_preserve.h"

using sigflow::graph_edit::CheckPreserveDomain;
using sigflow::graph_edit::EnumerateFunction;
using sigflow::graph_edit::Json;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Port(const std::string& id, const std::string& name, const std::string& direction) {
    return {{"id", id}, {"name", name}, {"parent", "d1"}, {"direction", direction},
            {"width", 1}};
}

Json Cell(const std::string& id, const std::string& type) {
    return {{"id", id}, {"name", "$" + type + "$" + id}, {"parent", "d1"},
            {"cell_type", type}};
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "d1"}, {"name", name}, {"width", 1}};
}

Json Conn(const std::string& owner, const std::string& pin, const std::string& direction,
          std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"id", "c_" + owner + "_" + pin}, {"parent", "d1"}, {"owner", owner},
            {"pin", pin}, {"direction", direction}, {"net_ids", ids}};
}

// y = a & b, plus a second independent output z = a & b through its own cell.
Json Graph(const std::string& first_type, const std::string& second_type) {
    Json graph = {{"schema", "sigflow.sgraph/1"},
                  {"version", "v1"},
                  {"top", "d1"},
                  {"defs", Json::array({{{"id", "d1"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "pb", "py", "pz"})},
                                         {"instances", Json::array()},
                                         {"cells", Json::array({"k1", "k2"})}}})},
                  {"ports", Json::array({Port("pa", "a", "input"),
                                         Port("pb", "b", "input"),
                                         Port("py", "y", "output"),
                                         Port("pz", "z", "output")})},
                  {"instances", Json::array()},
                  {"cells", Json::array({Cell("k1", first_type), Cell("k2", second_type)})},
                  {"nets", Json::array({Net("n_a", "a"), Net("n_b", "b"),
                                        Net("n_y", "y"), Net("n_z", "z"),
                                        Net("n_my", "my"), Net("n_mz", "mz")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("pa", "a", "input", {"n_a"}));
    graph["connections"].push_back(Conn("pb", "b", "input", {"n_b"}));
    graph["connections"].push_back(Conn("k1", "A", "input", {"n_a"}));
    graph["connections"].push_back(Conn("k1", "B", "input", {"n_b"}));
    graph["connections"].push_back(Conn("k1", "Y", "output", {"n_my"}));
    graph["connections"].push_back(Conn("k2", "A", "input", {"n_a"}));
    graph["connections"].push_back(Conn("k2", "B", "input", {"n_b"}));
    graph["connections"].push_back(Conn("k2", "Y", "output", {"n_mz"}));
    graph["connections"].push_back(Conn("py", "y", "output", {"n_my"}));
    graph["connections"].push_back(Conn("pz", "z", "output", {"n_mz"}));
    return graph;
}

Json Authorized(const std::string& output, const std::string& cell) {
    Json authorized = Json::object();
    authorized["outputs"] = Json::array({output});
    authorized["cells"] = Json::array({cell});
    return authorized;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) enumeration is exhaustive, not sampled.
        {
            const Json table = EnumerateFunction(Graph("$and", "$and"), "top");
            Check(table.value("ok", false), "u8.3/preserve: the function is enumerated",
                  table.dump().substr(0, 200));
            Check(table.value("assignments", 0) == 4,
                  "u8.3/preserve: two inputs give four assignments",
                  std::to_string(table.value("assignments", -1)));
            Check(table["rows"].size() == 4, "u8.3/preserve: one row per assignment");
        }
        // (b) an identical candidate preserves everything.
        {
            const Json report = CheckPreserveDomain(Graph("$and", "$and"),
                                                    Graph("$and", "$and"),
                                                    Authorized("y", "k1"), "top");
            Check(report.value("preserved", false), "u8.3/preserve: an identical design passes",
                  report.dump().substr(0, 200));
            Check(report["counts"].value("intended", -1) == 0,
                  "u8.3/preserve: nothing changed, so nothing is reported");
        }
        // (c) the authorised output may change.
        {
            const Json report = CheckPreserveDomain(Graph("$and", "$and"),
                                                    Graph("$or", "$and"),
                                                    Authorized("y", "k1"), "top");
            Check(report.value("preserved", false),
                  "u8.3/preserve: an authorised change is allowed",
                  report.dump().substr(0, 240));
            Check(report["counts"].value("intended", 0) == 1 &&
                      report["intended_changes"][0].get<std::string>() == "y",
                  "u8.3/preserve: the intended change is listed as intended",
                  report["intended_changes"].dump());
            Check(report["counts"].value("violations", -1) == 0,
                  "u8.3/preserve: and it is not a violation");
        }
        // (d) an unauthorised output that changes is collateral damage.
        {
            const Json report = CheckPreserveDomain(Graph("$and", "$and"),
                                                    Graph("$and", "$or"),
                                                    Authorized("y", "k1"), "top");
            Check(!report.value("preserved", true),
                  "u8.3/preserve: an unauthorised change is a violation",
                  report.dump().substr(0, 260));
            Check(report["counts"].value("violations", 0) == 1 &&
                      report["violations"][0].get<std::string>() == "z",
                  "u8.3/preserve: the violating output is named",
                  report["violations"].dump());
            Check(report.value("note", "").find("collateral") != std::string::npos,
                  "u8.3/preserve: the note calls it what it is");
            // The example shows an assignment where the two differ.
            Check(!report["examples"].empty(),
                  "u8.3/preserve: an example assignment is given",
                  report["examples"].dump().substr(0, 200));
        }
        // (e) a downstream change is a legal propagation, not a violation.
        {
            // The authorised change is on k1, and `y` reads k1's net: the change propagates
            // to `y`, which is authorised.  `z` is independent and untouched.
            const Json report = CheckPreserveDomain(Graph("$and", "$and"),
                                                    Graph("$or", "$and"),
                                                    Authorized("y", "k1"), "top");
            Check(report["counts"].value("violations", -1) == 0,
                  "u8.3/preserve: propagation through the cone is not a violation");
            Check(report["counts"].value("propagated", -1) == 0,
                  "u8.3/preserve: nothing needed to be counted as propagation here");
        }
        // (f) a change that reaches an output only through the cone is propagation.
        {
            // Authorise only the cell, not the output: then `y` changes because k1's net
            // feeds it, which is the legal propagation case.
            Json authorized = Json::object();
            authorized["outputs"] = Json::array();
            authorized["cells"] = Json::array({"k1"});
            const Json report = CheckPreserveDomain(Graph("$and", "$and"),
                                                    Graph("$or", "$and"),
                                                    authorized, "top");
            Check(report.value("preserved", false),
                  "u8.3/preserve: a cell-level authorisation propagates legally",
                  report.dump().substr(0, 240));
            Check(report["counts"].value("propagated", 0) == 1 &&
                      report["propagated_changes"][0].get<std::string>() == "y",
                  "u8.3/preserve: the propagated output is listed as propagated",
                  report["propagated_changes"].dump());
            // And `z`, which is not in the cone, is still untouched.
            Check(report["counts"].value("violations", -1) == 0,
                  "u8.3/preserve: the independent output stays clean");
        }
        // (g) an unsupported cell maps to a refusal, not to a pass.
        {
            const Json table = EnumerateFunction(Graph("$and", "$mul"), "top");
            Check(!table.value("ok", true),
                  "u8.3/preserve: an unsupported cell is refused");
            Check(table["refusal"].value("code", "") == "preserve.unsupported_cell",
                  "u8.3/preserve: the refusal says the subset does not cover it",
                  table["refusal"].dump());
        }
        // (h) too many inputs is refused instead of silently truncated.
        {
            Json graph = Graph("$and", "$and");
            for (int index = 0; index < 9; ++index) {
                const std::string id = "px" + std::to_string(index);
                graph["ports"].push_back(Port(id, "x" + std::to_string(index), "input"));
                graph["defs"][0]["ports"].push_back(id);
            }
            const Json table = EnumerateFunction(graph, "top");
            Check(!table.value("ok", true) &&
                      table["refusal"].value("code", "") == "preserve.too_many_inputs",
                  "u8.3/preserve: more than eight inputs is refused",
                  table["refusal"].dump());
        }
        // (i) an unknown definition is refused.
        {
            Check(!EnumerateFunction(Graph("$and", "$and"), "ghost").value("ok", true),
                  "u8.3/preserve: an unknown definition is refused");
        }
        // (j) the answer is deterministic.
        {
            const Json a = CheckPreserveDomain(Graph("$and", "$and"),
                                               Graph("$or", "$and"),
                                               Authorized("y", "k1"), "top");
            const Json b = CheckPreserveDomain(Graph("$and", "$and"),
                                               Graph("$or", "$and"),
                                               Authorized("y", "k1"), "top");
            Check(a.dump() == b.dump(), "u8.3/preserve: two checks agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u8_preserve_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u8_preserve_test passed\n");
    return 0;
}
