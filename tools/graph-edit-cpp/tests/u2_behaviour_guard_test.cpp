// U2.3: the behaviour guard.  An edit that reaches a lowered process, a latch, a second
// clock domain or a memory cell is refused with the rule it would break.
#include <cstdio>
#include <string>

#include "graph_edit/u2_behaviour_guard.h"

using sigflow::graph_edit::BehaviourFacts;
using sigflow::graph_edit::CheckEditAllowed;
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

Json Cell(const std::string& id, const std::string& name, const std::string& type) {
    return {{"id", id}, {"name", name}, {"parent", "dtop"}, {"cell_type", type}};
}

Json Conn(const std::string& id, const std::string& owner, const std::string& pin,
          std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"id", id}, {"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", "input"}, {"net_ids", ids}};
}

Json Graph(const Json& cells, const Json& nets, const Json& connections) {
    Json defs = Json::array();
    defs.push_back({{"id", "dtop"}, {"name", "top"}});
    return {{"schema", "sigflow.sgraph/1"},
            {"top", "dtop"},
            {"defs", defs},
            {"ports", Json::array()},
            {"instances", Json::array()},
            {"cells", cells},
            {"nets", nets},
            {"connections", connections}};
}

// A combinational cone: and1 -> m -> y.
Json Combinational() {
    return Graph(
        Json::array({Cell("c1", "$and$1", "$and"), Cell("c2", "$and$2", "$and")}),
        Json::array({Net("n1", "a"), Net("n2", "b"), Net("nm", "m"), Net("ny", "y")}),
        Json::array({Conn("e1", "c1", "A", {"n1"}), Conn("e2", "c1", "B", {"n2"}),
                     Conn("e3", "c1", "Y", {"nm"}), Conn("e4", "c2", "A", {"nm"}),
                     Conn("e5", "c2", "Y", {"ny"})}));
}

// A clocked cone: mux -> dff, so the mux is inside a sequential cone.
Json Clocked() {
    return Graph(
        Json::array({Cell("m1", "$mux$1", "$mux"), Cell("d1", "$dff$1", "$dff")}),
        Json::array({Net("na", "a"), Net("nb", "b"), Net("nd", "d"), Net("nq", "q"),
                     Net("nc", "clk")}),
        Json::array({Conn("f1", "m1", "A", {"na"}), Conn("f2", "m1", "B", {"nb"}),
                     Conn("f3", "m1", "S", {"nb"}), Conn("f4", "m1", "Y", {"nd"}),
                     Conn("f5", "d1", "D", {"nd"}), Conn("f6", "d1", "Q", {"nq"}),
                     Conn("f7", "d1", "CLK", {"nc"})}));
}

}  // namespace

int main() {
    try {
        // (a) purely combinational logic may be edited, and the guard says why.
        {
            const Json graph = Combinational();
            const Json allowed = CheckEditAllowed(graph, "top", "c1");
            Check(allowed.value("ok", false), "u2.3/guard: combinational logic is editable",
                  allowed.dump().substr(0, 220));
            Check(allowed.value("reason", "").find("combinational") != std::string::npos,
                  "u2.3/guard: the reason names the property that makes it safe",
                  allowed.value("reason", ""));
        }
        // (b) a cell inside a sequential cone is refused, with the register named.
        {
            const Json graph = Clocked();
            const Json refused = CheckEditAllowed(graph, "top", "m1");
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") ==
                          "behaviour.sequential_cone",
                  "u2.3/guard: a cell feeding a register is refused",
                  refused["refusal"].dump().substr(0, 260));
            Check(refused["refusal"].value("message", "").find("before or after") !=
                      std::string::npos,
                  "u2.3/guard: the refusal explains the ambiguity",
                  refused["refusal"].value("message", ""));
            Check(refused["refusal"].value("sequential", 0) >= 1,
                  "u2.3/guard: the number of registers found is reported",
                  refused["refusal"].dump().substr(0, 200));
        }
        // (c) a latch anywhere in the path is refused as unmodelled behaviour.
        {
            Json graph = Clocked();
            graph["cells"].push_back(Cell("l1", "$dlatch$1", "$dlatch"));
            graph["nets"].push_back(Net("nl", "lat"));
            graph["connections"].push_back(Conn("g1", "l1", "D", {"nd"}));
            graph["connections"].push_back(Conn("g2", "l1", "Q", {"nl"}));
            graph["connections"].push_back(Conn("g3", "l1", "E", {"nc"}));
            const Json refused = CheckEditAllowed(graph, "top", "m1");
            Check(refused["refusal"].value("code", "") == "behaviour.latch_in_path",
                  "u2.3/guard: a latch in the path is refused",
                  refused["refusal"].dump().substr(0, 240));
            const Json facts = BehaviourFacts(graph, "top");
            Check(facts["counts"].value("latches", 0) == 1,
                  "u2.3/guard: the facts count the latch");
            Check(facts.value("note", "").find("latch") != std::string::npos,
                  "u2.3/guard: the facts say latch behaviour is not modelled",
                  facts.value("note", ""));
        }
        // (d) two clock domains in one cone are refused.
        {
            Json graph = Clocked();
            graph["cells"].push_back(Cell("d2", "$dff$2", "$dff"));
            graph["nets"].push_back(Net("nc2", "clk2"));
            graph["nets"].push_back(Net("nq2", "q2"));
            graph["connections"].push_back(Conn("h1", "d2", "D", {"nq"}));
            graph["connections"].push_back(Conn("h2", "d2", "Q", {"nq2"}));
            graph["connections"].push_back(Conn("h3", "d2", "CLK", {"nc2"}));
            const Json refused = CheckEditAllowed(graph, "top", "m1");
            Check(refused["refusal"].value("code", "") == "behaviour.cross_domain",
                  "u2.3/guard: registers on two clocks are refused",
                  refused["refusal"].dump().substr(0, 240));
            Check(refused["refusal"]["clocks"].size() == 2,
                  "u2.3/guard: both clock names are reported",
                  refused["refusal"]["clocks"].dump());
        }
        // (e) a memory cell is refused and pointed at the lowering capability.
        {
            Json graph = Combinational();
            graph["cells"].push_back(Cell("r1", "$memrd$1", "$memrd"));
            const Json refused = CheckEditAllowed(graph, "top", "r1");
            Check(refused["refusal"].value("code", "") == "behaviour.memory_target",
                  "u2.3/guard: a memory cell is refused",
                  refused["refusal"].dump());
            Check(refused["refusal"].value("message", "").find("memory-lowering") !=
                      std::string::npos,
                  "u2.3/guard: the refusal names the capability to use first",
                  refused["refusal"].value("message", ""));
        }
        // (f) an unknown target or definition is refused by name.
        {
            const Json graph = Combinational();
            Check(CheckEditAllowed(graph, "top", "ghost")["refusal"].value("code", "") ==
                      "behaviour.unknown_target",
                  "u2.3/guard: an unknown target is refused");
            Check(CheckEditAllowed(graph, "ghost", "c1")["refusal"].value("code", "") ==
                      "behaviour.unknown_definition",
                  "u2.3/guard: an unknown definition is refused");
        }
        // (g) the facts of a clocked design name the register and the clock.
        {
            const Json facts = BehaviourFacts(Clocked(), "top");
            Check(facts.value("ok", false), "u2.3/guard: the facts build");
            Check(facts["counts"].value("sequential", 0) == 1 &&
                      facts["counts"].value("clocks", 0) == 1,
                  "u2.3/guard: one register on one clock",
                  facts["counts"].dump());
            Check(facts["clocks"][0].get<std::string>() == "clk",
                  "u2.3/guard: the clock net is named",
                  facts["clocks"].dump());
            Check(facts["sequential"][0].value("type", "") == "$dff",
                  "u2.3/guard: the register keeps its cell type");
        }
        // (h) the guard is deterministic.
        {
            const Json graph = Clocked();
            Check(CheckEditAllowed(graph, "top", "m1").dump() ==
                      CheckEditAllowed(graph, "top", "m1").dump(),
                  "u2.3/guard: two checks agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_behaviour_guard_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_behaviour_guard_test passed\n");
    return 0;
}
