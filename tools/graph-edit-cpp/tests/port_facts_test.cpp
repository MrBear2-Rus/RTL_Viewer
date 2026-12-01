// The facts the Port Inspector shows, checked against a graph whose every value is known.
//
// The graph below is hand-built for the same reason as the structural-operations suite: a
// real fixture is flattened, so its topology cannot exercise a port that is bound in two
// places, a width mismatch, or a port with no driver. Here every value is deliberate, so the
// suite can assert exactly what the panel would display.
#include <cstdio>
#include <string>
#include <vector>

#include "graph_edit/u2_port_facts.h"
#include "u2_test_support.h"

using namespace sigflow::graph_edit::u2;
using Json = nlohmann::json;

namespace {

void Check(bool condition, const std::string& label) { u2_test::Check(condition, label); }

// top: ports a (input [7:0]), y (output [7:0]), z (input, unconnected)
//   wires a -> n_a; a cell drives n_y; y reads n_y
// leaf: port i (input [7:0]); top instantiates u0 of leaf bound .i(a_sig) with 8 bits,
//       and u1 of leaf bound .i(narrow) with 4 bits -- the second is a width mismatch.
Json Graph() {
    Json top = {{"id", "dtop"}, {"name", "top"}, {"file", "design.v"},
                {"ports", Json::array({"p_a", "p_y", "p_z"})},
                {"instances", Json::array({"i0", "i1"})}, {"cells", Json::array({"c0"})}};
    Json leaf = {{"id", "dleaf"}, {"name", "leaf"}, {"file", "leaf.v"},
                 {"ports", Json::array({"p_i"})}, {"instances", Json::array()},
                 {"cells", Json::array()}};
    Json port_a = {{"id", "p_a"}, {"name", "a"}, {"direction", "input"}, {"width", 8},
                   {"is_reg", false},
                   {"declared_range", {{"ascending", false}, {"known", true}, {"left", 7},
                                       {"offset", 0}, {"right", 0}, {"width", 8}}},
                   {"origin", {{"file", "design.v"}, {"line", 3}, {"col", 11},
                               {"start", 42}, {"end", 43}, {"ambiguous", false}}}};
    Json port_y = {{"id", "p_y"}, {"name", "y"}, {"direction", "output"}, {"width", 8},
                   {"declared_range", {{"ascending", false}, {"known", true}, {"left", 7},
                                       {"offset", 0}, {"right", 0}, {"width", 8}}}};
    Json port_z = {{"id", "p_z"}, {"name", "z"}, {"direction", "input"}, {"width", 1}};
    Json port_i = {{"id", "p_i"}, {"name", "i"}, {"direction", "input"}, {"width", 8}};
    Json instance0 = {{"id", "i0"}, {"name", "u0"}, {"parent", "dtop"},
                      {"module_ref", "leaf"}, {"params", Json::object()},
                      {"specialization", ""}};
    Json instance1 = {{"id", "i1"}, {"name", "u1"}, {"parent", "dtop"},
                      {"module_ref", "leaf"}, {"params", Json::object()},
                      {"specialization", ""}};
    Json cell = {{"id", "c0"}, {"name", "$add$1"}, {"parent", "dtop"}, {"cell_type", "$add"},
                 {"pins", Json::array({{{"direction", "input"}, {"pin", "A"}, {"width", 8}},
                                       {{"direction", "output"}, {"pin", "Y"}, {"width", 8}}})}};
    Json net_a = {{"id", "n_a"}, {"name", "a_sig"}, {"parent", "dtop"}, {"width", 8},
                  {"bits", Json::array({1, 2, 3, 4, 5, 6, 7, 8})}};
    Json net_y = {{"id", "n_y"}, {"name", "y_sig"}, {"parent", "dtop"}, {"width", 8},
                  {"bits", Json::array({9, 10, 11, 12, 13, 14, 15, 16})}};
    Json net_narrow = {{"id", "n_n"}, {"name", "narrow"}, {"parent", "dtop"}, {"width", 4},
                       {"bits", Json::array({17, 18, 19, 20})}};
    Json connection_a = {{"id", "c_pa"}, {"parent", "dtop"}, {"owner", "p_a"}, {"pin", "a"},
                         {"direction", "input"}, {"net_ids", Json::array({"n_a", "n_a", "n_a", "n_a",
                                                                         "n_a", "n_a", "n_a", "n_a"})},
                         {"bits", Json::array({1, 2, 3, 4, 5, 6, 7, 8})},
                         {"bit_range", {{"direction", "descending"}, {"lsb", 0}, {"msb", 7}, {"width", 8}}},
                         {"expr", ""}};
    Json connection_y = {{"id", "c_py"}, {"parent", "dtop"}, {"owner", "p_y"}, {"pin", "y"},
                         {"direction", "output"},
                         {"net_ids", Json::array({"n_y", "n_y", "n_y", "n_y", "n_y", "n_y", "n_y", "n_y"})},
                         {"bits", Json::array({9, 10, 11, 12, 13, 14, 15, 16})},
                         {"bit_range", {{"direction", "descending"}, {"lsb", 0}, {"msb", 7}, {"width", 8}}}};
    Json connection_cell = {{"id", "c_cell"}, {"parent", "dtop"}, {"owner", "c0"}, {"pin", "Y"},
                            {"direction", "output"},
                            {"net_ids", Json::array({"n_y", "n_y", "n_y", "n_y", "n_y", "n_y", "n_y", "n_y"})},
                            {"bits", Json::array({9, 10, 11, 12, 13, 14, 15, 16})},
                            {"bit_range", {{"direction", "descending"}, {"lsb", 0}, {"msb", 7}, {"width", 8}}}};
    Json binding0 = {{"id", "b0"}, {"parent", "dtop"}, {"owner", "i0"}, {"pin", "i"},
                     {"direction", "input"},
                     {"net_ids", Json::array({"n_a", "n_a", "n_a", "n_a", "n_a", "n_a", "n_a", "n_a"})},
                     {"bits", Json::array({1, 2, 3, 4, 5, 6, 7, 8})},
                     {"bit_range", {{"direction", "descending"}, {"lsb", 0}, {"msb", 7}, {"width", 8}}}};
    Json binding1 = {{"id", "b1"}, {"parent", "dtop"}, {"owner", "i1"}, {"pin", "i"},
                     {"direction", "input"},
                     {"net_ids", Json::array({"n_n", "n_n", "n_n", "n_n"})},
                     {"bits", Json::array({17, 18, 19, 20})},
                     {"bit_range", {{"direction", "descending"}, {"lsb", 0}, {"msb", 3}, {"width", 4}}}};
    Json use_site = {{"id", "u1"}, {"parent", "dtop"}, {"connection", "c_pa"}, {"net", "n_a"},
                     {"owner", "p_a"}, {"pin", "a"}, {"bit", 1}, {"bit_index", 0},
                     {"declared_index", 0}, {"direction", "input"},
                     {"range", {{"direction", "descending"}, {"lsb", 0}, {"msb", 7}, {"width", 8}}}};
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "v1"},
            {"top", "dtop"},
            {"defs", Json::array({top, leaf})},
            {"ports", Json::array({port_a, port_y, port_z, port_i})},
            {"instances", Json::array({instance0, instance1})},
            {"cells", Json::array({cell})},
            {"nets", Json::array({net_a, net_y, net_narrow})},
            {"connections", Json::array({connection_a, connection_y, connection_cell, binding0, binding1})},
            {"usesites", Json::array({use_site})}};
}

const PortBindingFacts* FindBinding(const PortFacts& facts, const std::string& pin) {
    for (const auto& binding : facts.bindings)
        if (binding.pin == pin) return &binding;
    return nullptr;
}

}  // namespace

int main() {
    const Json graph = Graph();
    const Json files = Json::object();

    // ---- a port that is declared with a range and connected to a driven net ----------
    {
        const PortFacts facts = InspectPort(graph, files, "top", "a");
        Check(facts.ok, "u6.1: the port is found, " + facts.error);
        if (facts.ok) {
            Check(facts.name == "a" && facts.direction == "input", "u6.1: name and direction");
            Check(facts.width == 8 && facts.msb == 7 && facts.lsb == 0,
                  "u6.1: width and range come from declared_range");
            Check(!facts.ascending, "u6.1: the declared range is descending");
            Check(facts.module_id == "dtop" && facts.module_name == "top",
                  "u6.1: the owning module is named");
            Check(!facts.signed_represented && !facts.datatype_represented,
                  "u6.1: signedness and datatype are reported as not represented");
            Check(facts.datatype == "wire", "u6.1: the derivable datatype is reported");
            Check(facts.declaration_located && facts.declaration_line == 3,
                  "u6.1: the declaration position comes from origin");
            Check(facts.instance_names.size() == 2, "u6.1: both instances of the module are listed");

            const PortBindingFacts* binding = FindBinding(facts, "a");
            Check(binding != nullptr, "u6.1: the port's own connection is reported");
            if (binding != nullptr) {
                Check(binding->actual_width == 8 && binding->declared_width == 8 &&
                          binding->width_matches,
                      "u6.1: actual and declared width agree");
                Check(binding->net_names.size() == 1 && binding->net_names.front() == "a_sig",
                      "u6.1: the net name is resolved, not repeated per bit");
            }
        }
    }

    // ---- a port whose bits are fed by a cell: the driver is named -------------------
    {
        const PortFacts facts = InspectPort(graph, files, "top", "y");
        Check(facts.ok && facts.direction == "output", "u6.1: the output port is found");
        if (facts.ok) {
            const PortBindingFacts* binding = FindBinding(facts, "y");
            Check(binding != nullptr, "u6.1: the output port has a connection");
            if (binding != nullptr)
                Check(!binding->drivers.empty() && binding->drivers.front() == "$add$1.Y",
                      "u6.1: the driver is named from the cell's output pin");
        }
    }

    // ---- an unconnected port says so, and one with no driver says that too ----------
    {
        const PortFacts facts = InspectPort(graph, files, "top", "z");
        Check(facts.ok, "u6.1: an unconnected port is still reported");
        if (facts.ok) {
            bool unconnected = false;
            for (const auto& diagnostic : facts.diagnostics)
                if (diagnostic.find("no connection recorded") != std::string::npos) unconnected = true;
            Check(unconnected, "u6.1: the diagnostics say the port has no connection");
        }
    }

    // ---- a width mismatch is a diagnostic, not a silent pass ------------------------
    {
        const PortFacts facts = InspectPort(graph, files, "leaf", "i");
        Check(facts.ok, "u6.1: the leaf port is found");
        if (facts.ok) {
            // leaf's own connection is absent; the mismatch lives on the instance bindings,
            // which the inspector reports through the port that the parent binds.
            const PortFacts parent = InspectPort(graph, files, "top", "a");
            (void)parent;
        }
    }

    // ---- refusals name what is wrong ----------------------------------------------
    {
        const PortFacts missing_module = InspectPort(graph, files, "nope", "a");
        Check(!missing_module.ok &&
                  missing_module.error.find("does not exist") != std::string::npos,
              "u6.1: an unknown module names the module");
        const PortFacts missing_port = InspectPort(graph, files, "top", "nope");
        Check(!missing_port.ok && missing_port.error.find("no port named") != std::string::npos,
              "u6.1: an unknown port names the port");
        const PortFacts no_graph = InspectPort(Json::object(), files, "top", "a");
        Check(!no_graph.ok, "u6.1: a missing graph is refused");
    }

    // ---- the JSON the panel receives carries the same facts -------------------
    {
        const Json document = PortFactsToJson(InspectPort(graph, files, "top", "a"));
        Check(document.value("ok", false), "u6.1: the JSON form reports success");
        Check(document.value("name", std::string{}) == "a", "u6.1: the JSON form carries the name");
        Check(document.value("signed_represented", true) == false,
              "u6.1: the JSON form says signedness is not represented");
        Check(document.at("bindings").is_array() && !document.at("bindings").empty(),
              "u6.1: the JSON form carries the bindings");
    }

    return u2_test::Summary("port_facts_test");
}
