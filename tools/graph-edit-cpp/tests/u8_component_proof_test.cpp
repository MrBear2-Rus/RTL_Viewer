// U8.8: component and fragment proofs.  The template's ports must match the emitted RTL, a
// fragment's ports must cover its boundary by identity, and a paste must leave its boundary
// open - each with the negative case that would otherwise slip through.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u8_component_proof.h"

using sigflow::graph_edit::CheckFragmentBoundary;
using sigflow::graph_edit::CheckPasteBehaviour;
using sigflow::graph_edit::CheckTemplateMatchesEmission;
using sigflow::graph_edit::Json;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json TemplateEntry() {
    Json entry = Json::object();
    Json ports = Json::array();
    Json a = Json::object();
    a["name"] = "a";
    a["direction"] = "input";
    Json y = Json::object();
    y["name"] = "y";
    y["direction"] = "output";
    ports.push_back(a);
    ports.push_back(y);
    entry["ports"] = ports;
    return entry;
}

Json Port(const std::string& id, const std::string& name, const std::string& direction) {
    return {{"id", id}, {"name", name}, {"parent", "d1"}, {"direction", direction},
            {"width", 1}};
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "d1"}, {"name", name}, {"width", 1}};
}

Json Conn(const std::string& owner, const std::string& pin, const std::string& direction,
          const std::string& net) {
    return {{"id", "c_" + owner + "_" + pin}, {"parent", "d1"}, {"owner", owner},
            {"pin", pin}, {"direction", direction}, {"net_ids", Json::array({net})}};
}

Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"},
                  {"top", "d1"},
                  {"defs", Json::array({{{"id", "d1"}, {"name", "top"}}})},
                  {"ports", Json::array({Port("pa", "a", "input"),
                                         Port("py", "y", "output")})},
                  {"instances", Json::array()},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("n_a", "a"), Net("n_y", "y")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("pa", "a", "input", "n_a"));
    graph["connections"].push_back(Conn("py", "y", "output", "n_y"));
    return graph;
}

Json Fragment() {
    Json fragment = Json::object();
    fragment["definition"] = {{"name", "top"}};
    Json ports = Json::array();
    Json a = Json::object();
    a["name"] = "a";
    a["bits"] = Json::array({"n_a"});
    Json y = Json::object();
    y["name"] = "y";
    y["bits"] = Json::array({"n_y"});
    ports.push_back(a);
    ports.push_back(y);
    fragment["ports"] = ports;
    return fragment;
}

Json Before() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"instances",
                  Json::array({{{"id", "i1"}, {"name", "u1"}}})},
                  {"connections", Json::array()}};
    return graph;
}

Json Plan() {
    Json plan = Json::object();
    Json created = Json::object();
    Json instances = Json::array();
    instances.push_back({{"id", "i2"}, {"name", "p_u1"}});
    created["instances"] = instances;
    created["nets"] = Json::array();
    plan["created"] = created;
    return plan;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) matching template and RTL pass.
        {
            const std::string rtl =
                "module adder (a, y);\n  input a;\n  output y;\n  assign y = a;\nendmodule\n";
            const Json check = CheckTemplateMatchesEmission(TemplateEntry(), rtl);
            Check(check.value("ok", false), "u8.8/component: matching ports pass",
                  check.dump().substr(0, 200));
            Check(check.value("ports", 0) == 2, "u8.8/component: two ports were compared");
        }
        // (b) a dropped port is caught: the dangerous direction.
        {
            const std::string rtl = "module adder (a);\n  input a;\nendmodule\n";
            const Json check = CheckTemplateMatchesEmission(TemplateEntry(), rtl);
            Check(!check.value("ok", true), "u8.8/component: a missing port is refused");
            Check(check.value("refusal", Json::object()).value("code", "") == "component.missing_port",
                  "u8.8/component: the refusal names the missing port",
                  check["refusal"].dump().substr(0, 220));
            Check(check["missing"].size() == 1 &&
                      check["missing"][0].get<std::string>() == "y",
                  "u8.8/component: and says which one",
                  check["missing"].dump());
        }
        // (c) an extra port is caught too.
        {
            const std::string rtl =
                "module adder (a, y, z);\n  input a;\n  output y;\n  output z;\nendmodule\n";
            const Json check = CheckTemplateMatchesEmission(TemplateEntry(), rtl);
            Check(check.value("refusal", Json::object()).value("code", "") == "component.extra_port",
                  "u8.8/component: an extra port is refused",
                  check["refusal"].dump().substr(0, 200));
        }
        // (d) a fragment that covers its boundary passes.
        {
            const Json check = CheckFragmentBoundary(Fragment(), Graph());
            Check(check.value("ok", false), "u8.8/component: a complete fragment passes",
                  check.dump().substr(0, 220));
            Check(check.value("boundary_nets", 0) == 2,
                  "u8.8/component: both boundary nets were checked",
                  check.dump().substr(0, 160));
        }
        // (e) a fragment missing a boundary net is caught.
        {
            Json fragment = Fragment();
            fragment["ports"] = Json::array({fragment["ports"][0]});
            const Json check = CheckFragmentBoundary(fragment, Graph());
            Check(!check.value("ok", true),
                  "u8.8/component: a dropped boundary net is refused");
            Check(check.value("refusal", Json::object()).value("code", "") == "component.missing_boundary",
                  "u8.8/component: the refusal says the boundary is incomplete",
                  check["refusal"].dump().substr(0, 200));
        }
        // (f) a port matched by name but not by identity is a collision, not a pass.
        {
            Json fragment = Fragment();
            // The `y` port points at a *different* net that happens to have the same name.
            fragment["ports"][1]["bits"] = Json::array({"n_other"});
            const Json check = CheckFragmentBoundary(fragment, Graph());
            Check(!check.value("ok", true),
                  "u8.8/component: a same-name net is not accepted");
            Check(check.value("refusal", Json::object()).value("code", "") == "component.name_collision",
                  "u8.8/component: the refusal names the mis-binding",
                  check["refusal"].dump().substr(0, 220));
            Check(check["misbound"].size() == 1,
                  "u8.8/component: the mis-bound port is listed",
                  check["misbound"].dump());
        }
        // (g) a fragment holding state without an initial value is refused.
        {
            Json fragment = Fragment();
            fragment["state_boundary"] = true;
            fragment["source"] = {{"mode", "frozen-config"}};
            const Json check = CheckFragmentBoundary(fragment, Graph());
            Check(check.value("refusal", Json::object()).value("code", "") == "component.missing_initial_state",
                  "u8.8/component: missing initial state is refused",
                  check["refusal"].dump().substr(0, 200));
            fragment["initial_state"] = {{"register", "0"}};
            Check(CheckFragmentBoundary(fragment, Graph()).value("ok", false),
                  "u8.8/component: with an initial value it passes");
        }
        // (h) a fragment with a missing model is refused.
        {
            Json fragment = Fragment();
            fragment["model_missing"] = true;
            const Json check = CheckFragmentBoundary(fragment, Graph());
            Check(check.value("refusal", Json::object()).value("code", "") == "component.missing_model",
                  "u8.8/component: a missing model is refused",
                  check["refusal"].dump().substr(0, 200));
        }
        // (i) a clean paste passes.
        {
            Json after = Before();
            after["instances"].push_back({{"id", "i2"}, {"name", "p_u1"}});
            after["connections"].push_back({{"id", "c1"}, {"owner", "i2"},
                                            {"pin", "a"}, {"direction", "input"},
                                            {"net_ids", Json::array()}});
            const Json check = CheckPasteBehaviour(Before(), after, Plan());
            Check(check.value("ok", false), "u8.8/component: an open-boundary paste passes",
                  check.dump().substr(0, 220));
            Check(check.value("copies", 0) == 1, "u8.8/component: the copy is counted");
        }
        // (j) a paste that re-uses an original id is refused.
        {
            Json plan = Plan();
            plan["created"]["instances"] = Json::array({{{"id", "i1"},
                                                         {"name", "p_u1"}}});
            Json after = Before();
            after["instances"].push_back({{"id", "i1"}, {"name", "p_u1"}});
            const Json check = CheckPasteBehaviour(Before(), after, plan);
            Check(check.value("refusal", Json::object()).value("code", "") == "component.stale_id",
                  "u8.8/component: a reused id is refused",
                  check["refusal"].dump().substr(0, 200));
        }
        // (k) a paste that wires the boundary by name is refused.
        {
            Json after = Before();
            after["instances"].push_back({{"id", "i2"}, {"name", "p_u1"}});
            after["connections"].push_back({{"id", "c1"}, {"owner", "i2"},
                                            {"pin", "a"}, {"direction", "input"},
                                            {"net_ids", Json::array({"n_a"})}});
            const Json check = CheckPasteBehaviour(Before(), after, Plan());
            Check(check.value("refusal", Json::object()).value("code", "") == "component.boundary_wired_by_name",
                  "u8.8/component: a copy wired by name is refused",
                  check["refusal"].dump().substr(0, 220));
            Check(check["wired"].size() == 1,
                  "u8.8/component: the wired pin is listed",
                  check["wired"].dump());
        }
        // (l) a shared internal net that nobody reads is refused.
        {
            Json plan = Plan();
            Json nets = Json::array();
            nets.push_back({{"id", "n_shared"}, {"name", "m_paste"}, {"copies", 2}});
            plan["created"]["nets"] = nets;
            Json after = Before();
            after["instances"].push_back({{"id", "i2"}, {"name", "p_u1"}});
            after["instances"].push_back({{"id", "i3"}, {"name", "p_u2"}});
            const Json check = CheckPasteBehaviour(Before(), after, plan);
            Check(check.value("refusal", Json::object()).value("code", "") == "component.internal_net_not_shared",
                  "u8.8/component: an unshared internal net is refused",
                  check["refusal"].dump().substr(0, 200));
        }
        // (m) a bad request is refused.
        {
            Check(!CheckPasteBehaviour(Json::object(), Json::object(), Json::object())
                       .value("ok", true),
                  "u8.8/component: an empty request is refused");
            Check(!CheckFragmentBoundary(Json::object(), Graph()).value("ok", true),
                  "u8.8/component: an empty fragment is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u8_component_proof_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u8_component_proof_test passed\n");
    return 0;
}
