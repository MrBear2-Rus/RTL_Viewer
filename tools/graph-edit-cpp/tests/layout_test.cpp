// Layout hot path: column rank, edge derivation and previous-layout reuse.
//
// The rank is the least fixed point of
//     depth[o] = max over nets n loaded by o, over drivers d of n: depth[d] + 1
// and it is what decides the drawing's columns. Two properties are pinned here:
// an acyclic definition keeps the exact longest-path values, and a combinational
// cycle is collapsed into one shared column instead of being unrolled to an
// iteration cap (which used to produce canvases millions of pixels wide).
#include <cmath>
#include <cstdio>
#include <string>

#include "graph_edit/layout.h"

using sigflow::graph_edit::ComputeLayout;
using sigflow::graph_edit::MoveLayoutNode;
using Json = nlohmann::json;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Cell(const std::string& id, const std::string& name, const std::string& parent,
          int pins = 2) {
    Json cell = {{"id", id}, {"name", name}, {"parent", parent}, {"cell_type", "$_BUF_"},
                 {"pins", Json::array()}, {"params", Json::object()}};
    for (int index = 0; index < pins; ++index) {
        cell["pins"].push_back({{"pin", index == 0 ? "a" : "y"},
                                {"width", 1},
                                {"direction", index == 0 ? "input" : "output"}});
    }
    return cell;
}

Json Connection(const std::string& id, const std::string& parent, const std::string& owner,
                const std::string& pin, const std::string& direction,
                const Json& net_ids) {
    return {{"id", id},         {"parent", parent},   {"owner", owner},
            {"pin", pin},       {"direction", direction}, {"net_ids", net_ids},
            {"bits", Json::array()}};
}

Json Net(const std::string& id, const std::string& parent, const std::string& name,
         int width) {
    Json bits = Json::array();
    for (int bit = 0; bit < width; ++bit) bits.push_back(bit);
    return {{"id", id}, {"parent", parent}, {"name", name}, {"width", width}, {"bits", bits}};
}

// A three stage chain: input port -> c0 -> c1 -> c2 -> output port.
Json ChainGraph() {
    Json graph = {{"version", "layout-chain"}, {"top", "top"},
                  {"defs", Json::array()}, {"ports", Json::array()},
                  {"instances", Json::array()}, {"cells", Json::array()},
                  {"nets", Json::array()}, {"connections", Json::array()},
                  {"usesites", Json::array()}, {"relations", Json::array()}};
    graph["defs"].push_back({{"id", "d0"}, {"name", "top"}, {"ports", Json::array({"@in", "@out"})},
                              {"instances", Json::array()},
                              {"cells", Json::array({"@c0", "@c1", "@c2"})}});
    graph["ports"].push_back({{"id", "@in"}, {"name", "a"}, {"direction", "input"}, {"width", 1}});
    graph["ports"].push_back({{"id", "@out"}, {"name", "y"}, {"direction", "output"}, {"width", 1}});
    for (int index = 0; index < 3; ++index)
        graph["cells"].push_back(Cell("@c" + std::to_string(index),
                                      "g" + std::to_string(index), "d0"));
    // n0 is driven by the input port, n1..n2 by the chain, n3 loaded by the output.
    for (int index = 0; index < 4; ++index)
        graph["nets"].push_back(Net("@n" + std::to_string(index), "d0",
                                    "n" + std::to_string(index), 1));
    graph["connections"].push_back(Connection("@x0", "d0", "@in", "a", "input", Json::array({"@n0"})));
    for (int index = 0; index < 3; ++index) {
        const std::string cell = "@c" + std::to_string(index);
        graph["connections"].push_back(Connection("@x" + std::to_string(index * 2 + 1), "d0",
                                                  cell, "a", "input",
                                                  Json::array({"@n" + std::to_string(index)})));
        graph["connections"].push_back(Connection("@x" + std::to_string(index * 2 + 2), "d0",
                                                  cell, "y", "output",
                                                  Json::array({"@n" + std::to_string(index + 1)})));
    }
    graph["connections"].push_back(
        Connection("@x9", "d0", "@out", "y", "output", Json::array({"@n3"})));
    return graph;
}

// Two cells that drive each other: a combinational cycle with no longest path.
Json CycleGraph() {
    Json graph = ChainGraph();
    graph["connections"] = Json::array();
    graph["connections"].push_back(Connection("@x0", "d0", "@c0", "a", "input", Json::array({"@n2"})));
    graph["connections"].push_back(Connection("@x1", "d0", "@c0", "y", "output", Json::array({"@n1"})));
    graph["connections"].push_back(Connection("@x2", "d0", "@c1", "a", "input", Json::array({"@n1"})));
    graph["connections"].push_back(Connection("@x3", "d0", "@c1", "y", "output", Json::array({"@n2"})));
    return graph;
}

double NodeX(const Json& layout, const std::string& node) {
    return layout["defs"]["d0"]["nodes"][node].value("x", -1.0);
}

double NodeY(const Json& layout, const std::string& node) {
    return layout["defs"]["d0"]["nodes"][node].value("y", -1.0);
}

}  // namespace

int main() {
    try {
        // ---- acyclic: column rank is the longest driver -> load path ----------
        {
            const Json layout = ComputeLayout(ChainGraph());
            const double input_x = NodeX(layout, "@in");
            const double c0 = NodeX(layout, "@c0");
            const double c1 = NodeX(layout, "@c1");
            const double c2 = NodeX(layout, "@c2");
            const double output_x = NodeX(layout, "@out");
            Check(input_x < c0 && c0 < c1 && c1 < c2 && c2 < output_x,
                  "layout: an acyclic chain is drawn in driver order",
                  std::to_string(input_x) + " < " + std::to_string(c0) + " < " +
                      std::to_string(c1) + " < " + std::to_string(c2) + " < " +
                      std::to_string(output_x));
            // One node per column, so every stage starts at the top margin.
            Check(NodeY(layout, "@c0") == NodeY(layout, "@c1") &&
                      NodeY(layout, "@c2") == NodeY(layout, "@c0"),
                  "layout: one node per column shares the top row");
            Check(layout["defs"]["d0"].value("width", 0.0) > 0.0 &&
                      layout["defs"]["d0"].value("height", 0.0) > 0.0,
                  "layout: the canvas covers the placed nodes");
            Check(layout["placed"].size() == 5 && layout["preserved"].empty(),
                  "layout: a fresh pass places every node",
                  layout["placed"].dump());
        }

        // ---- cycle: one shared rank, no runaway column -----------------------
        {
            const Json layout = ComputeLayout(CycleGraph());
            Check(std::fabs(NodeX(layout, "@c0") - NodeX(layout, "@c1")) < 0.5,
                  "layout: a combinational cycle shares one column",
                  std::to_string(NodeX(layout, "@c0")) + " vs " +
                      std::to_string(NodeX(layout, "@c1")));
            // The two members must not overlap: same column means stacked rows.
            Check(std::fabs(NodeY(layout, "@c0") - NodeY(layout, "@c1")) >= 64.0,
                  "layout: cycle members stack instead of overlapping",
                  std::to_string(NodeY(layout, "@c0")) + " vs " +
                      std::to_string(NodeY(layout, "@c1")));
            Check(layout["defs"]["d0"].value("width", 1e9) < 4000.0,
                  "layout: a cycle does not widen the canvas without bound",
                  std::to_string(layout["defs"]["d0"].value("width", 0.0)));
        }

        // ---- edges: bits decide the edge width, duplicates collapse ----------
        {
            Json graph = ChainGraph();
            // Widen the c0 -> c1 link to three bits the way a bus connection does:
            // one net id and one bit per wire, with a repeated net id.
            graph["nets"].push_back(Net("@n1b", "d0", "n1b", 1));
            graph["connections"][3]["net_ids"] = Json::array({"@n1", "@n1b", "@n1b"});
            graph["connections"][3]["bits"] = Json::array({0, 1, 2});
            const Json layout = ComputeLayout(graph);
            const Json& edges = layout["defs"]["d0"]["edges"];
            bool found = false;
            for (const auto& edge : edges) {
                if (edge["from"].value("owner", "") == "@c0" &&
                    edge["to"].value("owner", "") == "@c1") {
                    found = true;
                    Check(edge.value("width", 0) == 3,
                          "layout: the edge width is the connection bit count",
                          edge.dump());
                    Check(edge.value("net", "").empty() || edge.value("net", "") == "n1" ||
                              edge.value("net", "") == "n1b",
                          "layout: the edge names the net it was derived from",
                          edge.dump());
                }
            }
            Check(found, "layout: the driver -> load edge exists");
            Check(edges.size() >= 3, "layout: every chain stage is drawn once",
                  std::to_string(edges.size()));
        }

        // ---- previous layout: a moved node keeps its position ----------------
        {
            Json first = ComputeLayout(ChainGraph());
            std::string error;
            Check(MoveLayoutNode(&first, "d0", "@c1", 611.0, 622.0, &error),
                  "layout: a node can be moved", error);
            const Json second = ComputeLayout(ChainGraph(), first);
            Check(std::fabs(NodeX(second, "@c1") - 611.0) < 0.5 &&
                      std::fabs(NodeY(second, "@c1") - 622.0) < 0.5,
                  "layout: a rerun keeps a moved node where the user put it",
                  std::to_string(NodeX(second, "@c1")) + "," +
                      std::to_string(NodeY(second, "@c1")));
            Check(second["preserved"].size() == 5 && second["placed"].empty(),
                  "layout: a rerun preserves nodes whose pins did not change",
                  second["preserved"].dump());
        }

        // ---- damaged previous layout: rebuild instead of failing -------------
        {
            const Json previous = {{"defs", {{"d0", {{"nodes", Json::array({"broken"})}}}}}};
            const Json layout = ComputeLayout(ChainGraph(), previous);
            Check(layout["placed"].size() == 5,
                  "layout: a damaged previous layout falls back to a full placement",
                  layout["placed"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY layout_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY layout_test passed\n");
    return 0;
}
