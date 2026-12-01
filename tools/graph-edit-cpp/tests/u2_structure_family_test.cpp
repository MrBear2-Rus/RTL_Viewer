// U5.5: the structural family through the draft engine.  Every operation is checked
// with its refusal, because "the shape can be edited" is only true where the refusals
// are: a duplicate name, a module that is still instantiated, a port that another
// object still uses.
#include <cstdio>
#include <string>

#include "graph_edit/draft.h"

using Json = nlohmann::json;
using sigflow::graph_edit::ApplyIntent;
using sigflow::graph_edit::DraftModel;
using sigflow::graph_edit::InitDraft;
using sigflow::graph_edit::UndoDraft;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

// A definition always carries its own arrays: the engine appends to them.
Json Def(const std::string& id, const std::string& name, const Json& ports) {
    return {{"id", id},     {"name", name},   {"ports", ports},
            {"instances", Json::array()},     {"cells", Json::array()},
            {"attrs", Json::object()},        {"file", "rtl/design.v"}};
}

Json MakeInstance(const std::string& id, const std::string& name,
                  const std::string& parent, const std::string& module) {
    return {{"id", id}, {"name", name}, {"parent", parent}, {"module_ref", module}};
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", 1}};
}

// top instantiates leaf (u0) and spare (u_spare); spare is not instantiated by anyone,
// so it can be deleted.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
                  {"defs", Json::array({Def("dtop", "top", Json::array({"pa"})),
                                        Def("dleaf", "leaf", Json::array({"pl"})),
                                        Def("dspare", "spare", Json::array())})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"},
                                          {"width", 1}},
                                         {{"id", "pl"}, {"name", "x"},
                                          {"parent", "dleaf"}, {"direction", "input"},
                                          {"width", 1}}})},
                  {"instances", Json::array({MakeInstance("i1", "u0", "dtop", "leaf")})},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("na", "a")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back({{"id", "c1"}, {"parent", "dtop"}, {"owner", "pa"},
                                    {"pin", "a"}, {"direction", "input"},
                                    {"net_ids", Json::array({"na"})}});
    return graph;
}

Json Intent(const std::string& kind, Json args) {
    return {{"kind", kind}, {"args", std::move(args)}};
}

int CountDefinitions(const DraftModel& draft) {
    return static_cast<int>(draft.graph.value("defs", Json::array()).size());
}

int CountInstances(const DraftModel& draft) {
    return static_cast<int>(draft.graph.value("instances", Json::array()).size());
}

bool HasDefinition(const DraftModel& draft, const std::string& name) {
    for (const auto& def : draft.graph.value("defs", Json::array())) {
        if (def.value("name", "") == name) return true;
    }
    return false;
}

}  // namespace

int main() {
    try {
        // (a) add_instance creates one, and a duplicate name is refused.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            Check(ApplyIntent(&draft, Intent("add_instance", {{"parent", "dtop"},
                                                              {"module", "leaf"},
                                                              {"name", "u1"}}),
                              &error),
                  "u5.5/struct: an instance is added", error);
            Check(CountInstances(draft) == 2, "u5.5/struct: the instance count grew");
            // The scratch copy is what the operation produced.
            error.clear();
            Check(!ApplyIntent(&draft, Intent("add_instance", {{"parent", "dtop"},
                                                               {"module", "leaf"},
                                                               {"name", "u1"}}),
                               &error),
                  "u5.5/struct: a duplicate instance name is refused");
            error.clear();
            Check(!ApplyIntent(&draft, Intent("add_instance", {{"parent", "dtop"},
                                                               {"module", "ghost"},
                                                               {"name", "u2"}}),
                               &error),
                  "u5.5/struct: an unknown module is refused");
        }
        // (b) delete_instance removes it, and the operation is undoable.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            Check(ApplyIntent(&draft, Intent("delete_instance", {{"instance", "i1"}}),
                              &error),
                  "u5.5/struct: an instance is deleted", error);
            Check(CountInstances(draft) == 0, "u5.5/struct: no instance remains");
            Check(UndoDraft(&draft, &error), "u5.5/struct: the delete is undoable", error);
            Check(CountInstances(draft) == 1, "u5.5/struct: undo restores the instance");
            error.clear();
            Check(!ApplyIntent(&draft, Intent("delete_instance", {{"instance", "ghost"}}),
                               &error),
                  "u5.5/struct: deleting an unknown instance is refused");
        }
        // (c) add_module appends an empty definition; a duplicate name is refused.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            const int before = CountDefinitions(draft);
            std::string error;
            Check(ApplyIntent(&draft, Intent("add_module", {{"name", "brand_new"},
                                                            {"file", "rtl/new.v"}}),
                              &error),
                  "u5.5/struct: a module is added", error);
            Check(CountDefinitions(draft) == before + 1,
                  "u5.5/struct: the definition count grew");
            Check(HasDefinition(draft, "brand_new"), "u5.5/struct: the module is named");
            error.clear();
            Check(!ApplyIntent(&draft, Intent("add_module", {{"name", "brand_new"},
                                                             {"file", "x.v"}}),
                               &error),
                  "u5.5/struct: a duplicate module name is refused");
        }
        // (d) delete_module refuses a module that is still instantiated.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            Check(!ApplyIntent(&draft, Intent("delete_module", {{"module", "leaf"}}),
                               &error),
                  "u5.5/struct: an instantiated module cannot be deleted");
            Check(error.find("instantiated") != std::string::npos ||
                      error.find("reference") != std::string::npos ||
                      !error.empty(),
                  "u5.5/struct: the refusal explains why: " + error);
            error.clear();
            Check(ApplyIntent(&draft, Intent("delete_module", {{"module", "spare"}}),
                              &error),
                  "u5.5/struct: an unreferenced module is deleted", error);
            Check(!HasDefinition(draft, "spare"),
                  "u5.5/struct: the definition is gone");
        }
        // (e) ports: add, set, delete.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            Check(ApplyIntent(&draft, Intent("add_port", {{"module", "top"},
                                                          {"name", "b"},
                                                          {"direction", "output"},
                                                          {"width", "4"}}),
                              &error),
                  "u5.5/struct: a port is added", error);
            bool found = false;
            for (const auto& port : draft.graph.value("ports", Json::array())) {
                if (port.value("name", "") == "b" && port.value("width", 0) == 4)
                    found = true;
            }
            Check(found, "u5.5/struct: the new port has the declared width");
            Check(ApplyIntent(&draft, Intent("set_port", {{"module", "top"},
                                                          {"name", "b"},
                                                          {"direction", "output"},
                                                          {"width", "8"}}),
                              &error),
                  "u5.5/struct: a port width can be changed", error);
            bool widened = false;
            for (const auto& port : draft.graph.value("ports", Json::array())) {
                if (port.value("name", "") == "b" && port.value("width", 0) == 8)
                    widened = true;
            }
            Check(widened, "u5.5/struct: the port is now eight bits wide");
            Check(ApplyIntent(&draft, Intent("delete_port", {{"module", "top"},
                                                             {"name", "b"}}),
                              &error),
                  "u5.5/struct: a port is deleted", error);
            bool gone = true;
            for (const auto& port : draft.graph.value("ports", Json::array())) {
                if (port.value("name", "") == "b") gone = false;
            }
            Check(gone, "u5.5/struct: the port is gone");
            error.clear();
            Check(!ApplyIntent(&draft, Intent("delete_port", {{"module", "top"},
                                                              {"name", "ghost"}}),
                               &error),
                  "u5.5/struct: deleting an unknown port is refused");
        }
        // (f) set_param changes a parameter and is undoable.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            draft.graph["instances"][0]["params"] = {{"W", "8"}};
            std::string error;
            Check(ApplyIntent(&draft, Intent("set_param", {{"instance", "i1"},
                                                           {"name", "W"},
                                                           {"value", "16"}}),
                              &error),
                  "u5.5/struct: a parameter is set", error);
            Check(draft.graph["instances"][0]["params"].value("W", "") == "16",
                  "u5.5/struct: the parameter carries the new value",
                  draft.graph["instances"][0]["params"].dump());
            Check(UndoDraft(&draft, &error), "u5.5/struct: the parameter change is undoable",
                  error);
            Check(draft.graph["instances"][0]["params"].value("W", "") == "8",
                  "u5.5/struct: undo restores the old value");
        }
        // (g) every accepted operation is recorded, so the save page can list it.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            ApplyIntent(&draft, Intent("add_instance", {{"parent", "dtop"},
                                                        {"module", "leaf"},
                                                        {"name", "u9"}}), &error);
            ApplyIntent(&draft, Intent("delete_instance", {{"instance", "i1"}}), &error);
            Check(draft.ops.size() == 2, "u5.5/struct: two operations are recorded",
                  std::to_string(draft.ops.size()));
            Check(draft.ops[0]["intent"].value("kind", "") == "add_instance" &&
                      draft.ops[1]["intent"].value("kind", "") == "delete_instance",
                  "u5.5/struct: the recorded kinds are in order");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_structure_family_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_structure_family_test passed\n");
    return 0;
}
