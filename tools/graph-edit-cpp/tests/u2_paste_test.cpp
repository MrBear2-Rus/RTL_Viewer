// Paste planning: deterministic new identities, one shared internal net, reused
// boundaries, and the refusals that stop a cell or an unknown object.
#include <cstdio>
#include <string>

#include "graph_edit/u2_paste.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanPaste;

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
    return {{"id", id}, {"name", name}, {"parent", "dtop"}, {"module_ref", module}};
}

// top: a -> u1 -> sum -> u2 -> y, plus an unrelated instance.
Json Project() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "py"})}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"direction", "input"}},
                                         {{"id", "py"}, {"name", "y"},
                                          {"direction", "output"}}})},
                  {"instances", Json::array({Instance("i1", "u_add", "add8"),
                                             Instance("i2", "u_reg", "reg8"),
                                             Instance("i3", "u_other", "leaf")})},
                  {"cells", Json::array({{{"id", "c1"}, {"name", "$and"},
                                          {"parent", "dtop"},
                                          {"cell_type", "$and"},
                                          {"pins", Json::array()}}})},
                  {"nets", Json::array({Net("na", "a"), Net("nsum", "sum"),
                                        Net("ny", "y"), Net("nz", "z")})},
                  {"connections", Json::array()},
                  {"version", "v1"}};
    graph["connections"].push_back(Conn("pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "y", "output", {"nsum"}));
    graph["connections"].push_back(Conn("i2", "d", "input", {"nsum"}));
    graph["connections"].push_back(Conn("i2", "q", "output", {"ny"}));
    graph["connections"].push_back(Conn("py", "y", "output", {"ny"}));
    graph["connections"].push_back(Conn("i3", "a", "input", {"nz"}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) two instances: new identities, one shared net, reused boundary.
        {
            const Json graph = Project();
            const Json plan = PlanPaste(graph, "top", {"u_add", "u_reg"});
            Check(plan.value("ok", false), "u5.10/paste: the plan is produced",
                  plan.dump().substr(0, 200));
            Check(plan["counts"].value("copies", 0) == 2,
                  "u5.10/paste: both objects are copied");
            const Json copies = plan["copies"];
            Check(copies[0].value("to", "") != "u_add" &&
                      copies[1].value("to", "") != "u_reg",
                  "u5.10/paste: taken names get a new identity", copies.dump());
            Check(copies[0].value("to", "").rfind("p_u_", 0) == 0,
                  "u5.10/paste: the prefix is applied to a taken name",
                  copies[0].value("to", ""));
            Check(plan["nets"]["shared"].size() == 1 &&
                      plan["nets"]["shared"][0].value("net", "") == "sum",
                  "u5.10/paste: the internal net is shared, not duplicated",
                  plan["nets"]["shared"].dump());
            Check(plan["nets"]["shared"][0].value("shared_by_copies", false),
                  "u5.10/paste: the shared flag is set for a two-copy selection");
            bool reused_input = false;
            bool new_output = false;
            for (const auto& item : plan["nets"]["boundary"]) {
                if (item.value("net", "") == "a" &&
                    item.value("direction", "") == "input") reused_input = true;
                if (item.value("net", "") == "y" &&
                    item.value("direction", "") == "output" &&
                    item.value("new", false)) new_output = true;
            }
            Check(reused_input, "u5.10/paste: a boundary input is reused",
                  plan["nets"]["boundary"].dump());
            Check(new_output, "u5.10/paste: a boundary output is new");
            Check(plan.value("undo_steps", 0) == 1,
                  "u5.10/paste: the whole paste is one undo step");
        }
        // (b) a copied name must not collide with the original or with the copies.
        {
            const Json graph = Project();
            const Json plan = PlanPaste(graph, "top", {"u_add", "u_reg"});
            const Json copies = plan["copies"];
            const std::string first = copies[0].value("to", "");
            const std::string second = copies[1].value("to", "");
            Check(first != "u_add" && second != "u_reg" && first != second,
                  "u5.10/paste: the copies get distinct, non-original names",
                  copies.dump());
            Check(first.rfind("p_", 0) == 0 && second.rfind("p_", 0) == 0,
                  "u5.10/paste: copying a taken name prefixes it",
                  first + " / " + second);
        }
        // (c) a single instance produces no shared net.
        {
            const Json graph = Project();
            const Json plan = PlanPaste(graph, "top", {"u_add"});
            Check(plan["nets"]["shared"].empty(),
                  "u5.10/paste: one copy has nothing internal",
                  plan["nets"]["shared"].dump());
        }
        // (d) refusals: cell, unknown object, empty selection, unknown definition.
        {
            const Json graph = Project();
            const Json cell = PlanPaste(graph, "top", {"u_add", "$and"});
            Check(cell["refusal"].value("code", "") == "paste.cell_unsupported",
                  "u5.10/paste: a cell selection is refused", cell["refusal"].dump());
            const Json unknown = PlanPaste(graph, "top", {"ghost"});
            Check(unknown["refusal"].value("code", "") == "paste.unknown_object",
                  "u5.10/paste: an unknown object is refused");
            const Json empty = PlanPaste(graph, "top", {});
            Check(empty["refusal"].value("code", "") == "paste.empty_selection",
                  "u5.10/paste: an empty selection is refused");
            const Json nodef = PlanPaste(graph, "ghost", {"u_add"});
            Check(nodef["refusal"].value("code", "") == "paste.unknown_definition",
                  "u5.10/paste: an unknown definition is refused");
        }
        // (e) the plan is deterministic and order independent.
        {
            const Json graph = Project();
            const Json first = PlanPaste(graph, "top", {"u_add", "u_reg"});
            const Json second = PlanPaste(graph, "top", {"u_reg", "u_add"});
            Check(first.dump() == second.dump(),
                  "u5.10/paste: the plan does not depend on selection order");
            const Json again = PlanPaste(graph, "top", {"u_add", "u_reg"});
            Check(first.dump() == again.dump(),
                  "u5.10/paste: two plans are byte-identical");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_paste_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_paste_test passed\n");
    return 0;
}
