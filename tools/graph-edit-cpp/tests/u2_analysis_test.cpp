// U2.3 / U3.5 analyses over the graph document, ported from the Python path.
//
// The fixtures are hand-built `sigflow.sgraph/1` documents, so the driver needs no
// synthesiser: it pins exactly the traversal semantics (transitive cone, port
// directions, memory parameters, clock domains).
#include <cstdio>
#include <string>

#include "graph_edit/u2_analysis.h"

using sigflow::graph_edit::ClassifyAddition;
using sigflow::graph_edit::CrossModuleDrivers;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::MemoryRecords;
using sigflow::graph_edit::SequentialSummary;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Net(const std::string& id, const std::string& parent, const std::string& name) {
    return {{"id", id}, {"parent", parent}, {"name", name}, {"width", 1},
            {"bits", Json::array({id})}};
}

Json Conn(const std::string& parent, const std::string& owner, const std::string& pin,
          const std::string& direction, std::initializer_list<std::string> nets) {
    Json net_ids = Json::array();
    for (const auto& net : nets) net_ids.push_back(net);
    return {{"parent", parent}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", net_ids}};
}

Json Port(const std::string& id, const std::string& name, const std::string& direction) {
    return {{"id", id}, {"name", name}, {"direction", direction}, {"width", 1}};
}

Json Def(const std::string& id, const std::string& name,
         std::initializer_list<std::string> ports,
         std::initializer_list<std::string> instances,
         std::initializer_list<std::string> cells) {
    Json port_ids = Json::array();
    for (const auto& item : ports) port_ids.push_back(item);
    Json instance_ids = Json::array();
    for (const auto& item : instances) instance_ids.push_back(item);
    Json cell_ids = Json::array();
    for (const auto& item : cells) cell_ids.push_back(item);
    return {{"id", id}, {"name", name}, {"ports", port_ids},
            {"instances", instance_ids}, {"cells", cell_ids}};
}

Json Pin(const std::string& name, int width, const std::string& direction) {
    return {{"pin", name}, {"width", width}, {"direction", direction}};
}

Json Cell(const std::string& id, const std::string& name, const std::string& parent,
          const std::string& type, std::initializer_list<Json> pins,
          Json params = Json::object()) {
    Json pin_list = Json::array();
    for (const auto& pin : pins) pin_list.push_back(pin);
    return {{"id", id}, {"name", name}, {"parent", parent}, {"cell_type", type},
            {"pins", pin_list}, {"params", params}, {"origins", Json::array()}};
}

Json Base(const std::string& top) {
    return {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", top},
            {"defs", Json::array()}, {"ports", Json::array()},
            {"instances", Json::array()}, {"cells", Json::array()},
            {"nets", Json::array()}, {"connections", Json::array()}};
}

// top(a,b -> y) with `and2 u_and(.a(a), .b(b), .y(<target>))`.
Json TwoModuleProject(const std::string& target_net) {
    Json graph = Base("dtop");
    graph["defs"].push_back(Def("dtop", "top", {"pa", "pb", "py"}, {"iand"}, {}));
    graph["defs"].push_back(Def("dand", "and2", {"pa2", "pb2", "py2"}, {}, {"cand"}));
    graph["ports"].push_back(Port("pa", "a", "input"));
    graph["ports"].push_back(Port("pb", "b", "input"));
    graph["ports"].push_back(Port("py", "y", "output"));
    graph["ports"].push_back(Port("pa2", "a", "input"));
    graph["ports"].push_back(Port("pb2", "b", "input"));
    graph["ports"].push_back(Port("py2", "y", "output"));
    graph["instances"].push_back({{"id", "iand"}, {"name", "u_and"},
                                  {"parent", "dtop"}, {"module_ref", "and2"}});
    graph["cells"].push_back(Cell("cand", "$and", "dand", "$and",
                                  {Pin("A", 1, "input"), Pin("B", 1, "input"),
                                   Pin("Y", 1, "output")}));
    graph["nets"].push_back(Net("na", "dtop", "a"));
    graph["nets"].push_back(Net("nb", "dtop", "b"));
    graph["nets"].push_back(Net("ny", "dtop", "y"));
    graph["nets"].push_back(Net("nw", "dtop", "w"));
    graph["nets"].push_back(Net("nc", "dand", "y"));
    graph["connections"].push_back(Conn("dtop", "pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("dtop", "pb", "b", "input", {"nb"}));
    graph["connections"].push_back(Conn("dtop", "py", "y", "output", {"ny"}));
    graph["connections"].push_back(Conn("dtop", "iand", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("dtop", "iand", "b", "input", {"nb"}));
    graph["connections"].push_back(Conn("dtop", "iand", "y", "output", {target_net}));
    return graph;
}

Json MemoryProject(bool with_write, const std::string& width_param = "00001000") {
    Json graph = Base("dtop");
    graph["defs"].push_back(Def("dtop", "top", {}, {}, {"cr", "cd"}));
    graph["nets"].push_back(Net("nclk", "dtop", "clk"));
    graph["nets"].push_back(Net("naddr", "dtop", "addr"));
    graph["nets"].push_back(Net("ndata", "dtop", "din"));
    graph["nets"].push_back(Net("nen", "dtop", "en"));
    graph["nets"].push_back(Net("nq", "dtop", "dout"));
    if (with_write) {
        graph["cells"].push_back(Cell("cw", "$memwr$1", "dtop", "$memwr_v2",
                                      {Pin("ADDR", 3, "input"), Pin("CLK", 1, "input"),
                                       Pin("DATA", 8, "input"), Pin("EN", 8, "input")},
                                      {{"MEMID", "\\mem"}, {"WIDTH", width_param},
                                       {"ABITS", "00000011"}}));
    }
    graph["cells"].push_back(Cell("cr", "$memrd$1", "dtop", "$memrd",
                                  {Pin("ADDR", 3, "input"), Pin("CLK", 1, "input"),
                                   Pin("DATA", 8, "output"), Pin("EN", 1, "input")},
                                  {{"MEMID", "\\mem"}, {"WIDTH", width_param},
                                   {"ABITS", "00000011"}, {"TRANSPARENT", "0"}}));
    graph["cells"].push_back(Cell("cd", "$procdff$1", "dtop", "$dff",
                                  {Pin("CLK", 1, "input"), Pin("D", 8, "input"),
                                   Pin("Q", 8, "output")}));
    if (with_write) {
        graph["connections"].push_back(Conn("dtop", "cw", "ADDR", "input", {"naddr"}));
        graph["connections"].push_back(Conn("dtop", "cw", "CLK", "input", {"nclk"}));
        graph["connections"].push_back(Conn("dtop", "cw", "DATA", "input", {"ndata"}));
        graph["connections"].push_back(Conn("dtop", "cw", "EN", "input", {"nen"}));
    }
    graph["connections"].push_back(Conn("dtop", "cr", "ADDR", "input", {"naddr"}));
    graph["connections"].push_back(Conn("dtop", "cr", "CLK", "input", {"nclk"}));
    graph["connections"].push_back(Conn("dtop", "cr", "DATA", "output", {"nq"}));
    graph["connections"].push_back(Conn("dtop", "cd", "CLK", "input", {"nclk"}));
    graph["connections"].push_back(Conn("dtop", "cd", "D", "input", {"nq"}));
    graph["connections"].push_back(Conn("dtop", "cd", "Q", "output", {"ndata"}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) the instance drives the top output: not passive, and the port is named.
        {
            const Json graph = TwoModuleProject("ny");
            const Json verdict = ClassifyAddition(graph, "u_and");
            Check(verdict.value("ok", false), "u2.3/analysis: classify succeeds");
            Check(!verdict.value("passive", true),
                  "u2.3/analysis: an instance driving the top output is not passive");
            const Json reached = verdict.value("reached_outputs", Json::array());
            Check(reached.size() == 1 && reached[0].value("port", "") == "y",
                  "u2.3/analysis: the reached output port is named", reached.dump());
        }
        // (b) the instance drives an internal net that reaches nothing: passive.
        {
            const Json graph = TwoModuleProject("nw");
            const Json verdict = ClassifyAddition(graph, "u_and");
            Check(verdict.value("ok", false), "u2.3/analysis: classify succeeds on w");
            Check(verdict.value("passive", false),
                  "u2.3/analysis: an instance whose output reaches no port is passive");
            Check(verdict.value("reached_outputs", Json::array()).empty(),
                  "u2.3/analysis: no output port is reached");
        }
        // (c) an unknown instance is refused with a code, and the hint names opt_clean.
        {
            const Json graph = TwoModuleProject("ny");
            const Json verdict = ClassifyAddition(graph, "ghost");
            Check(!verdict.value("ok", true),
                  "u2.3/analysis: unknown instance is refused");
            Check(verdict["refusal"].value("code", "") == "passive.unknown_instance",
                  "u2.3/analysis: the refusal carries its code");
            Check(verdict["refusal"].value("hint", "").find("opt_clean") !=
                      std::string::npos,
                  "u2.3/analysis: the refusal explains the pruning");
        }
        // (d) transitive reachability: w loads a cell whose output drives the port.
        {
            Json graph = TwoModuleProject("nw");
            graph["cells"].push_back(Cell("cbuf", "$not", "dtop", "$not",
                                          {Pin("A", 1, "input"), Pin("Y", 1, "output")}));
            graph["connections"].push_back(Conn("dtop", "cbuf", "A", "input", {"nw"}));
            graph["connections"].push_back(Conn("dtop", "cbuf", "Y", "output", {"ny"}));
            const Json verdict = ClassifyAddition(graph, "u_and");
            Check(!verdict.value("passive", true),
                  "u2.3/analysis: reachability is transitive through a cell");
        }
        // (e) cross-module drivers: the child's output port drives one net.
        {
            const Json graph = TwoModuleProject("ny");
            const Json report = CrossModuleDrivers(graph);
            Check(report.value("ok", false), "u2.3/analysis: cross-driver report is ok");
            Check(report["counts"].value("cross_drivers", 0) == 1,
                  "u2.3/analysis: exactly one cross-module driver",
                  report["counts"].dump());
            Check(report["counts"].value("hazards", -1) == 0,
                  "u2.3/analysis: a port driving the net is not a hazard",
                  report["counts"].dump());
            const Json record = report["definitions"][0]["cross_drivers"][0];
            Check(record.value("instance", "") == "u_and" &&
                      record.value("port", "") == "y" &&
                      record.value("direction", "") == "output",
                  "u2.3/analysis: the record names instance, port and direction",
                  record.dump());
        }
        // (f) a local cell driving the same net as the instance is a hazard.
        {
            Json graph = TwoModuleProject("ny");
            graph["cells"].push_back(Cell("clocal", "$or", "dtop", "$or",
                                          {Pin("A", 1, "input"), Pin("Y", 1, "output")}));
            graph["connections"].push_back(Conn("dtop", "clocal", "Y", "output", {"ny"}));
            const Json report = CrossModuleDrivers(graph);
            Check(report["counts"].value("hazards", 0) == 1,
                  "u2.3/analysis: a local cell plus a submodule output is a hazard",
                  report["counts"].dump());
            const Json hazard = report["definitions"][0]["hazards"][0];
            Check(hazard.value("net", "") == "y" &&
                      hazard.value("detail", "").find("multi-driver") !=
                          std::string::npos,
                  "u2.3/analysis: the hazard names the net and the reason",
                  hazard.dump());
        }
        // (g) an instance of a module missing from the graph is refused, not guessed.
        {
            Json graph = TwoModuleProject("ny");
            graph["instances"][0]["module_ref"] = "ghost_module";
            const Json report = CrossModuleDrivers(graph);
            Check(!report.value("ok", true),
                  "u2.3/analysis: a missing child definition makes the report not ok");
            Check(report["counts"].value("refused_instances", 0) == 1,
                  "u2.3/analysis: the refused instance is counted");
            Check(report["refused"][0].value("code", "") ==
                      "drivers.unknown_definition",
                  "u2.3/analysis: the refusal carries its code");
        }
        // (h) a definition filter restricts the report.
        {
            const Json graph = TwoModuleProject("ny");
            const Json report = CrossModuleDrivers(graph, "and2");
            Check(report["definitions"].size() == 1 &&
                      report["definitions"][0].value("definition", "") == "and2",
                  "u2.3/analysis: the definition filter selects one definition");
        }
        // (i) storage: one ram with a masked write, a read and its capture register.
        {
            const Json graph = MemoryProject(true);
            const Json records = MemoryRecords(graph);
            Check(records.value("ok", false), "u3.5/analysis: memory records succeed");
            Check(records["counts"].value("memories", 0) == 1,
                  "u3.5/analysis: one memory is recorded",
                  records["counts"].dump());
            const Json memory = records["memories"][0];
            Check(memory.value("id", "") == "mem" && memory.value("kind", "") == "ram",
                  "u3.5/analysis: the memory id and kind are right", memory.dump());
            Check(memory.value("element_width", 0) == 8 &&
                      memory.value("address_bits", 0) == 3 &&
                      memory.value("capacity", 0) == 8,
                  "u3.5/analysis: width, address bits and capacity are decoded",
                  memory.dump());
            bool masked = false;
            bool latency_named = false;
            for (const auto& port : memory["ports"]) {
                if (port.value("kind", "") == "write")
                    masked = port.value("mode", "") == "masked";
                if (port.value("kind", "") == "read")
                    latency_named =
                        port.value("registered_through", Json(nullptr)).is_string();
            }
            Check(masked, "u3.5/analysis: the write port is masked");
            Check(latency_named,
                  "u3.5/analysis: the read port names the register that captures it");
            Check(!memory["unproven"].empty() &&
                      memory["unproven"].back().value("code", "") ==
                          "memory.address-text-unavailable",
                  "u3.5/analysis: the address text is reported as unavailable");
        }
        // (j) a read-only memory is a rom with no write port.
        {
            const Json graph = MemoryProject(false);
            const Json records = MemoryRecords(graph);
            const Json memory = records["memories"][0];
            Check(memory.value("kind", "") == "rom",
                  "u3.5/analysis: a memory with no write port is a rom", memory.dump());
            Check(records["counts"].value("write_ports", -1) == 0,
                  "u3.5/analysis: no write ports are counted");
        }
        // (k) a missing WIDTH is reported, never guessed.
        {
            const Json graph = MemoryProject(true, "");
            const Json records = MemoryRecords(graph);
            bool width_unproven = false;
            for (const auto& item : records["memories"][0]["unproven"]) {
                if (item.value("code", "") == "memory.width-unproven") width_unproven = true;
            }
            Check(width_unproven,
                  "u3.5/analysis: a missing WIDTH is reported as unproven");
        }
        // (l) sequential summary: two clocks, one crossing, no synchroniser claim.
        {
            Json graph = Base("dtop");
            graph["defs"].push_back(Def("dtop", "top", {}, {}, {"c1", "c2"}));
            graph["nets"].push_back(Net("nca", "dtop", "clk_a"));
            graph["nets"].push_back(Net("ncb", "dtop", "clk_b"));
            graph["nets"].push_back(Net("nq", "dtop", "q_a"));
            graph["nets"].push_back(Net("nd", "dtop", "din_b"));
            graph["nets"].push_back(Net("nin", "dtop", "din_a"));
            graph["cells"].push_back(Cell("c1", "reg_a", "dtop", "$dff",
                                          {Pin("CLK", 1, "input"), Pin("D", 1, "input"),
                                           Pin("Q", 1, "output")}));
            graph["cells"].push_back(Cell("c2", "reg_b", "dtop", "$dff",
                                          {Pin("CLK", 1, "input"), Pin("D", 1, "input"),
                                           Pin("Q", 1, "output")}));
            graph["connections"].push_back(Conn("dtop", "c1", "CLK", "input", {"nca"}));
            graph["connections"].push_back(Conn("dtop", "c1", "D", "input", {"nin"}));
            graph["connections"].push_back(Conn("dtop", "c1", "Q", "output", {"nq"}));
            graph["connections"].push_back(Conn("dtop", "c2", "CLK", "input", {"ncb"}));
            graph["connections"].push_back(Conn("dtop", "c2", "D", "input", {"nq"}));
            graph["connections"].push_back(Conn("dtop", "c2", "Q", "output", {"nd"}));
            const Json summary = SequentialSummary(graph);
            Check(summary.value("ok", false),
                  "u3.5/analysis: sequential summary succeeds");
            Check(summary["domains"].size() == 2,
                  "u3.5/analysis: two clock domains are reported",
                  summary["domains"].dump());
            Check(summary["crossings"].size() == 1,
                  "u3.5/analysis: the crossing is reported",
                  summary["crossings"].dump());
            const Json crossing = summary["crossings"][0];
            Check(crossing.value("from_clock", "") == "clk_a" &&
                      crossing.value("to_clock", "") == "clk_b" &&
                      crossing.value("synchronised", "") == "unknown",
                  "u3.5/analysis: the crossing names both clocks and claims no "
                  "synchroniser",
                  crossing.dump());
        }
        // (m) a single-clock design reports no crossing and no multi-clock limit.
        {
            Json graph = Base("dtop");
            graph["defs"].push_back(Def("dtop", "top", {}, {}, {"c1"}));
            graph["nets"].push_back(Net("nclk", "dtop", "clk"));
            graph["nets"].push_back(Net("nq", "dtop", "q"));
            graph["cells"].push_back(Cell("c1", "reg", "dtop", "$dff",
                                          {Pin("CLK", 1, "input"), Pin("D", 1, "input"),
                                           Pin("Q", 1, "output")}));
            graph["connections"].push_back(Conn("dtop", "c1", "CLK", "input", {"nclk"}));
            graph["connections"].push_back(Conn("dtop", "c1", "D", "input", {"nq"}));
            graph["connections"].push_back(Conn("dtop", "c1", "Q", "output", {"nq"}));
            const Json summary = SequentialSummary(graph);
            Check(summary["crossings"].empty() && summary["limits"].empty(),
                  "u3.5/analysis: a single-clock design has no crossing and no limit",
                  summary["limits"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_analysis_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_analysis_test passed\n");
    return 0;
}
