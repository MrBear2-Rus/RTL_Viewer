// Observation points and preserve domains: the outputs a verification must hold.
#include <cstdio>
#include <string>

#include "graph_edit/u2_verify.h"

using sigflow::graph_edit::DownstreamNets;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ObservationPoints;
using sigflow::graph_edit::PreserveAfterEdit;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Net(const std::string& id, const std::string& parent, const std::string& name) {
    return {{"id", id}, {"parent", parent}, {"name", name}, {"width", 1}};
}

Json Conn(const std::string& id, const std::string& parent, const std::string& owner,
          const std::string& pin, const std::string& direction,
          std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"id", id}, {"parent", parent}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

Json Pin(const std::string& name, const std::string& direction, int width = 1) {
    return {{"pin", name}, {"direction", direction}, {"width", width}};
}

Json Cell(const std::string& id, const std::string& name, const std::string& parent,
          std::initializer_list<Json> pins) {
    Json list = Json::array();
    for (const auto& pin : pins) list.push_back(pin);
    return {{"id", id}, {"name", name}, {"parent", parent}, {"cell_type", "$and"},
            {"pins", list}};
}

// top(a, b -> y, q): y comes from cell c1, q from cell c2.
Json Project() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"py", "pq", "pa"})}}})},
                  {"ports", Json::array({{{"id", "py"}, {"name", "y"},
                                          {"direction", "output"}},
                                         {{"id", "pq"}, {"name", "q"},
                                          {"direction", "output"}},
                                         {{"id", "pa"}, {"name", "a"},
                                          {"direction", "input"}}})},
                  {"instances", Json::array()},
                  {"cells", Json::array({Cell("c1", "$and1", "dtop",
                                              {Pin("A", "input"), Pin("Y", "output")}),
                                         Cell("c2", "$and2", "dtop",
                                              {Pin("A", "input"), Pin("Y", "output")})})},
                  {"nets", Json::array({Net("ny", "dtop", "y"),
                                        Net("nq", "dtop", "q"),
                                        Net("na", "dtop", "a")})},
                  {"connections", Json::array()},
                  {"version", "v1"}};
    graph["connections"].push_back(Conn("x1", "dtop", "c1", "Y", "output", {"ny"}));
    graph["connections"].push_back(Conn("x2", "dtop", "c2", "Y", "output", {"nq"}));
    graph["connections"].push_back(Conn("x3", "dtop", "c1", "A", "input", {"na"}));
    graph["connections"].push_back(Conn("x4", "dtop", "pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("x5", "dtop", "py", "y", "output", {"ny"}));
    graph["connections"].push_back(Conn("x6", "dtop", "pq", "q", "output", {"nq"}));
    return graph;
}

}  // namespace

int main() {
    try {
        std::printf("stage-start\n");
        std::printf("stage-a\n");  // (a) every output port and every non-port driver is an observation point.
        {
            const Json graph = Project();
            const Json points = ObservationPoints(graph, "top");
            Check(points.value("ok", false), "u4.4/verify: observation points succeed",
                  points.dump());
            const Json list = points["points"];
            Check(list.size() == 4,
                  "u4.4/verify: two output ports and two cell drivers are observed",
                  list.dump());
            auto has = [&list](const std::string& wanted) {
                for (const auto& item : list) {
                    if (item.get<std::string>() == wanted) return true;
                }
                return false;
            };
            Check(has("port:y") && has("port:q"),
                  "u4.4/verify: output ports are observed by name");
            Check(has("conn:x1") && has("conn:x2"),
                  "u4.4/verify: cell drivers are observed as connections");
            Check(!has("conn:x4"), "u4.4/verify: a port's own connection is not "
                                    "duplicated as an observation");
        }
        std::printf("stage-b\n");  // (b) editing one cell preserves the other branch.
        {
            const Json graph = Project();
            const Json preserve = PreserveAfterEdit(graph, "top", "$and1");
            Check(preserve.value("ok", false), "u4.4/verify: preserve succeeds",
                  preserve.dump());
            const Json kept = preserve["points"];
            auto has = [&kept](const std::string& wanted) {
                for (const auto& item : kept) {
                    if (item.get<std::string>() == wanted) return true;
                }
                return false;
            };
            Check(!has("port:y") && !has("conn:x1"),
                  "u4.4/verify: the edited branch is excluded from the preserve domain",
                  kept.dump());
            Check(has("port:q") && has("conn:x2"),
                  "u4.4/verify: the untouched branch stays in the preserve domain");
            Check(preserve.value("cone", 0) > 0,
                  "u4.4/verify: the downstream cone is not empty");
        }
        std::printf("stage-c\n");  // (c) an empty edited owner keeps every point.
        {
            const Json graph = Project();
            const Json preserve = PreserveAfterEdit(graph, "top", "");
            Check(preserve["points"].size() ==
                      ObservationPoints(graph, "top")["points"].size(),
                  "u4.4/verify: without an edited owner every point is preserved",
                  preserve.dump());
        }
        std::printf("stage-d\n");  // (d) the downstream walk is transitive through a cell.
        {
            Json graph = Project();
            graph["nets"].push_back(Net("nmid", "dtop", "mid"));
            graph["connections"].push_back(Conn("x7", "dtop", "c1", "A", "input", {"nmid"}));
            graph["connections"].push_back(Conn("x8", "dtop", "c2", "A", "input", {"ny"}));
            const Json cone = DownstreamNets(graph, "top", "$and1");
            Check(cone.value("ok", false), "u4.4/verify: the cone walk succeeds");
            Check(cone.value("count", 0) >= 1, "u4.4/verify: the cone is non-empty",
                  cone.dump());
        }
        std::printf("stage-e\n");  // (e) an unknown definition is refused.
        {
            const Json graph = Project();
            const Json points = ObservationPoints(graph, "ghost");
            Check(!points.value("ok", true) &&
                      points["refusal"].value("code", "") ==
                          "verify.unknown_definition",
                  "u4.4/verify: an unknown definition is refused");
            const Json cone = DownstreamNets(graph, "ghost", "c1");
            Check(!cone.value("ok", true),
                  "u4.4/verify: the cone walk refuses an unknown definition");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_verify_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_verify_test passed\n");
    return 0;
}
