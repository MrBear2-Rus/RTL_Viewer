// U7.4: structural write-back.  A definition brings its file, deleting one refuses while it
// is instantiated, a clone isolates the change to one instance, a port in use needs a
// repair, and a parameter the configuration does not cover is reported.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u7_structure.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanStructureChange;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Instance(const std::string& id, const std::string& name,
              const std::string& module) {
    return {{"id", id}, {"name", name}, {"parent", "dtop"}, {"module_ref", module}};
}

Json Def(const std::string& id, const std::string& name, const std::string& file) {
    return {{"id", id},          {"name", name}, {"ports", Json::array()},
            {"instances", Json::array()},        {"cells", Json::array()},
            {"attrs", Json::object()},           {"file", file}};
}

// top instantiates leaf twice (u1, u2); leaf declares ports a and y; spare is unused.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"},
                  {"version", "v1"},
                  {"top", "dtop"},
                  {"defs", Json::array({Def("dtop", "top", "rtl/top.v"),
                                        Def("dleaf", "leaf", "rtl/leaf.v"),
                                        Def("dspare", "spare", "rtl/spare.v")})},
                  {"ports", Json::array()},
                  {"instances", Json::array({Instance("i1", "u1", "leaf"),
                                             Instance("i2", "u2", "leaf")})},
                  {"cells", Json::array()},
                  {"nets", Json::array()},
                  {"connections", Json::array()}};
    graph["connections"] = Json::array(
        {{{"id", "c1"}, {"parent", "dtop"}, {"owner", "i1"}, {"pin", "a"},
          {"direction", "input"}, {"net_ids", Json::array({"n1"})}},
         {{"id", "c2"}, {"parent", "dtop"}, {"owner", "i2"}, {"pin", "a"},
          {"direction", "input"}, {"net_ids", Json::array()}}});
    return graph;
}

Json Config() { return {{"params", {{"WIDTH", 8}}}, {"files", Json::array()}}; }

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) adding a definition brings its file as one group.
        {
            const Json plan = PlanStructureChange(
                Graph(), Config(), {{"kind", "add_definition"}, {"name", "adder"},
                                    {"file", "rtl/adder.v"}});
            Check(plan.value("ok", false), "u7.4/structure: a definition can be added",
                  plan.dump().substr(0, 200));
            Check(plan["files_added"].size() == 1 &&
                      plan["files_added"][0].get<std::string>() == "rtl/adder.v",
                  "u7.4/structure: its file is part of the change",
                  plan["files_added"].dump());
            Check(plan["definitions_added"].size() == 1,
                  "u7.4/structure: the definition is listed");
            Check(!plan.value("confirmation_required", true),
                  "u7.4/structure: an addition needs no confirmation");
            Check(!PlanStructureChange(Graph(), Config(),
                                       {{"kind", "add_definition"}, {"name", "leaf"}})
                       .value("ok", true),
                  "u7.4/structure: a duplicate name is refused");
        }
        // (b) deleting an instantiated definition is refused and names its users.
        {
            const Json refused = PlanStructureChange(
                Graph(), Config(), {{"kind", "delete_definition"}, {"name", "leaf"}});
            Check(!refused.value("ok", true), "u7.4/structure: a used definition cannot go");
            Check(refused["refusal"].value("code", "") == "structure.definition_in_use",
                  "u7.4/structure: the refusal says it is in use",
                  refused["refusal"].dump());
            Check(refused["users"].size() == 2,
                  "u7.4/structure: both users are named",
                  refused["users"].dump());
        }
        // (c) deleting an unused definition removes it and its file.
        {
            const Json plan = PlanStructureChange(
                Graph(), Config(), {{"kind", "delete_definition"}, {"name", "spare"}});
            Check(plan.value("ok", false), "u7.4/structure: an unused definition can go",
                  plan.dump().substr(0, 200));
            Check(plan["definitions_removed"].size() == 1 &&
                      plan["files_removed"].size() == 1,
                  "u7.4/structure: its file goes with it",
                  plan["files_removed"].dump());
            Check(plan.value("confirmation_required", false),
                  "u7.4/structure: a deletion asks for one confirmation");
        }
        // (d) an instance clone leaves the siblings on the shared definition.
        {
            const Json plan = PlanStructureChange(
                Graph(), Config(), {{"kind", "clone_for_instance"}, {"instance", "u1"}});
            Check(plan.value("ok", false), "u7.4/structure: the instance can be cloned",
                  plan.dump().substr(0, 240));
            Check(plan["definitions_cloned"].size() == 1 &&
                      plan["definitions_cloned"][0].value("to", "") == "leaf_u1",
                  "u7.4/structure: the clone is named after the instance",
                  plan["definitions_cloned"].dump());
            Check(plan["instances_affected"].size() == 1 &&
                      plan["instances_affected"][0].get<std::string>() == "u1",
                  "u7.4/structure: only that instance is affected");
            Check(plan.contains("siblings_unchanged") &&
                      plan["siblings_unchanged"].size() == 1,
                  "u7.4/structure: the sibling is explicitly left alone",
                  plan.value("siblings_unchanged", Json::array()).dump());
            Check(!plan.value("confirmation_required", true),
                  "u7.4/structure: one instance needs no confirmation");
        }
        // (e) removing a bound port without a repair is refused, with the bindings named.
        {
            const Json refused = PlanStructureChange(
                Graph(), Config(), {{"kind", "remove_port"}, {"name", "leaf"},
                                    {"port", "a"}});
            Check(!refused.value("ok", true), "u7.4/structure: a bound port cannot be removed "
                                              "silently");
            Check(refused["refusal"].value("code", "") == "structure.port_in_use",
                  "u7.4/structure: the refusal names the port in use",
                  refused["refusal"].dump());
            Check(refused["bindings"].size() == 2,
                  "u7.4/structure: both bindings are listed",
                  refused["bindings"].dump());
            bool one_connected = false;
            for (const auto& binding : refused["bindings"]) {
                if (binding.value("connected", false)) one_connected = true;
            }
            Check(one_connected,
                  "u7.4/structure: the plan says which bindings were actually wired");
        }
        // (f) with a repair, every binding is covered.
        {
            const Json plan = PlanStructureChange(
                Graph(), Config(), {{"kind", "remove_port"}, {"name", "leaf"},
                                    {"port", "a"}, {"repair", "disconnect"}});
            Check(plan.value("ok", false), "u7.4/structure: a repair makes it possible",
                  plan.dump().substr(0, 200));
            Check(plan["ports_repaired"].size() == 2,
                  "u7.4/structure: every binding gets a repair entry",
                  plan["ports_repaired"].dump());
            Check(plan.value("confirmation_required", true),
                  "u7.4/structure: touching two instances asks for confirmation");
        }
        // (g) a parameter change on a shared module clones first.
        {
            const Json plan = PlanStructureChange(
                Graph(), Config(), {{"kind", "set_parameter"}, {"instance", "u1"},
                                    {"parameter", "WIDTH"}, {"value", 16}});
            Check(plan.value("ok", false), "u7.4/structure: the parameter change is planned",
                  plan.dump().substr(0, 240));
            Check(plan["definitions_cloned"].size() == 1,
                  "u7.4/structure: a shared module is cloned first",
                  plan["definitions_cloned"].dump());
            Check(plan["parameters_reexpanded"].size() == 1,
                  "u7.4/structure: the re-expansion is recorded");
            // WIDTH is in the configuration but with another value: that disagreement is
            // reported rather than silently overridden.
            Check(plan["config_uncovered"].size() == 1,
                  "u7.4/structure: the config disagreement is reported",
                  plan["config_uncovered"].dump());
            Check(plan["config_uncovered"][0].value("why", "").find("disagrees") !=
                      std::string::npos,
                  "u7.4/structure: it says what the configuration holds");
        }
        // (h) a parameter the configuration does not set at all is also reported.
        {
            const Json plan = PlanStructureChange(
                Graph(), Config(), {{"kind", "set_parameter"}, {"instance", "u1"},
                                    {"parameter", "DEPTH"}, {"value", 4}});
            Check(plan["config_uncovered"].size() == 1 &&
                      plan["config_uncovered"][0].value("parameter", "") == "DEPTH",
                  "u7.4/structure: an uncovered parameter is named",
                  plan["config_uncovered"].dump());
            Check(plan["config_uncovered"][0].value("why", "").find("does not set") !=
                      std::string::npos,
                  "u7.4/structure: it says the configuration does not set it");
        }
        // (i) refusals.
        {
            Check(!PlanStructureChange(Graph(), Config(), {{"kind", "nope"}})
                       .value("ok", true),
                  "u7.4/structure: an unknown kind is refused");
            Check(!PlanStructureChange(Graph(), Config(),
                                       {{"kind", "delete_definition"}, {"name", "ghost"}})
                       .value("ok", true),
                  "u7.4/structure: an unknown definition is refused");
            Check(!PlanStructureChange(Graph(), Config(),
                                       {{"kind", "clone_for_instance"},
                                        {"instance", "ghost"}})
                       .value("ok", true),
                  "u7.4/structure: an unknown instance is refused");
            Check(!PlanStructureChange(Graph(), Config(),
                                       {{"kind", "remove_port"}, {"name", "leaf"},
                                        {"port", "a"}, {"repair", "whatever"}})
                       .value("ok", true),
                  "u7.4/structure: an unknown repair is refused");
        }
        // (j) the plan is deterministic.
        {
            const Json a = PlanStructureChange(Graph(), Config(),
                                               {{"kind", "clone_for_instance"},
                                                {"instance", "u1"}});
            const Json b = PlanStructureChange(Graph(), Config(),
                                               {{"kind", "clone_for_instance"},
                                                {"instance", "u1"}});
            Check(a.dump() == b.dump(), "u7.4/structure: two plans agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u7_structure_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u7_structure_test passed\n");
    return 0;
}
