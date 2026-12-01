// Fragment boundary derivation: internal nets, boundary ports, and the refusals
// (cells, unknown objects) that keep a fragment from being a guess.
#include <cstdio>
#include <string>

#include "graph_edit/u2_fragment.h"

using sigflow::graph_edit::ExtractFragmentBoundary;
using sigflow::graph_edit::FragmentDigest;
using sigflow::graph_edit::Json;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", 1}};
}

Json Conn(const std::string& owner, const std::string& pin, const std::string& direction,
          std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

Json Instance(const std::string& id, const std::string& name,
              const std::string& module) {
    return {{"id", id}, {"name", name}, {"parent", "dtop"},
            {"module_ref", module}};
}

// top: a -> u1 -> mid -> u2 -> y  (u1 and u2 are the natural selection)
Json Project() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "py"})}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"direction", "input"}},
                                         {{"id", "py"}, {"name", "y"},
                                          {"direction", "output"}}})},
                  {"instances", Json::array({Instance("i1", "u1", "leaf"),
                                             Instance("i2", "u2", "leaf")})},
                  {"cells", Json::array({{{"id", "c1"}, {"name", "$and"},
                                          {"parent", "dtop"},
                                          {"cell_type", "$and"},
                                          {"pins", Json::array()}}})},
                  {"nets", Json::array({Net("na", "a"), Net("nmid", "mid"),
                                        Net("ny", "y"), Net("ndead", "dead")})},
                  {"connections", Json::array()},
                  {"version", "v1"}};
    graph["connections"].push_back(Conn("pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "d", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "q", "output", {"nmid"}));
    graph["connections"].push_back(Conn("i2", "d", "input", {"nmid"}));
    graph["connections"].push_back(Conn("i2", "q", "output", {"ny"}));
    graph["connections"].push_back(Conn("py", "y", "output", {"ny"}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) a two-instance selection derives one internal net and two boundaries.
        {
            const Json graph = Project();
            const Json fragment = ExtractFragmentBoundary(graph, "top", {"u1", "u2"});
            Check(fragment.value("ok", false), "u5.11/fragment: the selection derives",
                  fragment.dump().substr(0, 200));
            Check(fragment["counts"].value("members", 0) == 2,
                  "u5.11/fragment: both members are recorded");
            Check(fragment["counts"].value("internal", 0) == 1,
                  "u5.11/fragment: the shared net is internal",
                  fragment["internal"].dump());
            Check(fragment["internal"][0].value("net", "") == "mid",
                  "u5.11/fragment: the internal net is named");
            Check(fragment["counts"].value("inputs", 0) == 1 &&
                      fragment["boundary_inputs"][0].value("net", "") == "a",
                  "u5.11/fragment: the input boundary is derived",
                  fragment["boundary_inputs"].dump());
            Check(fragment["counts"].value("outputs", 0) == 1 &&
                      fragment["boundary_outputs"][0].value("net", "") == "y",
                  "u5.11/fragment: the output boundary is derived",
                  fragment["boundary_outputs"].dump());
            Check(fragment["ports"].size() == 2,
                  "u5.11/fragment: the fragment gets one port per boundary");
        }
        // (b) a single-instance selection makes its output a boundary, not internal.
        {
            const Json graph = Project();
            const Json fragment = ExtractFragmentBoundary(graph, "top", {"u1"});
            Check(fragment["counts"].value("internal", 0) == 0,
                  "u5.11/fragment: nothing is internal for one instance",
                  fragment["internal"].dump());
            Check(fragment["counts"].value("outputs", 0) == 1 &&
                      fragment["boundary_outputs"][0].value("net", "") == "mid",
                  "u5.11/fragment: the unused output becomes a boundary",
                  fragment["boundary_outputs"].dump());
        }
        // (c) cells are refused: a synthesized cell has no statement to copy.
        {
            const Json graph = Project();
            const Json fragment = ExtractFragmentBoundary(graph, "top", {"u1", "$and"});
            Check(!fragment.value("ok", true) &&
                      fragment["refusal"].value("code", "") ==
                          "fragment.cell_unsupported",
                  "u5.11/fragment: a cell selection is refused",
                  fragment["refusal"].dump());
        }
        // (d) unknown objects and empty selections are refused with codes.
        {
            const Json graph = Project();
            const Json unknown = ExtractFragmentBoundary(graph, "top", {"u1", "ghost"});
            Check(unknown["refusal"].value("code", "") == "fragment.unknown_object",
                  "u5.11/fragment: an unknown object is refused",
                  unknown["refusal"].dump());
            const Json empty = ExtractFragmentBoundary(graph, "top", {});
            Check(empty["refusal"].value("code", "") == "fragment.empty_selection",
                  "u5.11/fragment: an empty selection is refused");
            const Json nodef = ExtractFragmentBoundary(graph, "ghost", {"u1"});
            Check(nodef["refusal"].value("code", "") == "fragment.unknown_definition",
                  "u5.11/fragment: an unknown definition is refused");
        }
        // (e) an undriven net inside the selection is reported, not dropped.
        {
            Json graph = Project();
            graph["connections"].push_back(Conn("i2", "e", "input", {"ndead"}));
            const Json fragment = ExtractFragmentBoundary(graph, "top", {"u1", "u2"});
            Check(fragment["counts"].value("undriven", 0) == 1,
                  "u5.11/fragment: an undriven input net is reported",
                  fragment["undriven"].dump());
        }
        // (f) the digest is stable and selection dependent.
        {
            const Json graph = Project();
            const Json both = ExtractFragmentBoundary(graph, "top", {"u1", "u2"});
            const Json again = ExtractFragmentBoundary(graph, "top", {"u2", "u1"});
            Check(FragmentDigest(both) == FragmentDigest(again),
                  "u5.11/fragment: the digest does not depend on selection order");
            const Json single = ExtractFragmentBoundary(graph, "top", {"u1"});
            Check(FragmentDigest(both) != FragmentDigest(single),
                  "u5.11/fragment: a different selection has a different digest");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_fragment_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_fragment_test passed\n");
    return 0;
}
