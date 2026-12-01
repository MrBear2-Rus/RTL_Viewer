// The intended-change proof: the candidate is the frozen design plus exactly the
// declaration.  Structural, and it says so.
#include <cstdio>
#include <string>

#include "graph_edit/u2_intended.h"

using sigflow::graph_edit::ConnectionSignature;
using sigflow::graph_edit::DriverSignature;
using sigflow::graph_edit::InstanceBindings;
using sigflow::graph_edit::IntendedDeclaration;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::VerifyIntendedChange;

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

// top(a -> y) with u_existing driving y, and a free net `spare` for the placement.
Json Base() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"}, {"version", "v1"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "py"})}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"},
                                          {"width", 1}},
                                         {{"id", "py"}, {"name", "y"},
                                          {"parent", "dtop"}, {"direction", "output"},
                                          {"width", 1}}})},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u_existing"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}}})},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("na", "a"), Net("ny", "y"),
                                        Net("nspare", "spare")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "a", "input", {"nspare"}));
    graph["connections"].push_back(Conn("i1", "y", "output", {"ny"}));
    graph["connections"].push_back(Conn("py", "y", "output", {"ny"}));
    return graph;
}

IntendedDeclaration Declaration() {
    IntendedDeclaration declaration;
    declaration.instance = "u_new";
    declaration.module = "inv";
    // A placement must not add a second driver to an existing net, so the declared
    // output goes to its own net.
    declaration.bindings = Json::object({{"a", "spare"}, {"y", "out2"}});
    declaration.added_modules = Json::array({"inv"});
    return declaration;
}

// The candidate: the same design plus u_new (a <- spare, y -> y).
Json Candidate(const Json& base) {
    Json graph = base;
    graph["instances"].push_back({{"id", "i2"}, {"name", "u_new"},
                                  {"parent", "dtop"}, {"module_ref", "inv"}});
    // The existing driver of `y` now feeds `spare` instead, and u_new drives `y`.
    graph["connections"] = Json::array();
    graph["connections"].push_back(Conn("pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "a", "input", {"nspare"}));
    graph["connections"].push_back(Conn("i1", "y", "output", {"ny"}));
    graph["connections"].push_back(Conn("py", "y", "output", {"ny"}));
    return graph;
}

bool CheckById(const Json& proof, const std::string& id) {
    for (const auto& check : proof["checks"]) {
        if (check.value("id", "") == id) return check.value("ok", false);
    }
    return false;
}

}  // namespace

int main() {
    try {
        // (a) the signatures describe one definition in names, not ids.
        {
            const Json base = Base();
            const Json connections = ConnectionSignature(base, "top");
            Check(connections.contains("u_existing.y") &&
                      connections["u_existing.y"].size() == 1 &&
                      connections["u_existing.y"][0].get<std::string>() == "y",
                  "u5.10/intended: the connection signature uses net names",
                  connections.dump());
            const Json drivers = DriverSignature(base, "top");
            Check(drivers.contains("y") && drivers["y"].size() == 1 &&
                      drivers["y"][0].get<std::string>() == "u_existing",
                  "u5.10/intended: the driver signature names the driver",
                  drivers.dump());
            const Json bindings = InstanceBindings(base, "u_existing");
            Check(bindings.size() == 2 && bindings["y"][0].get<std::string>() == "y",
                  "u5.10/intended: instance bindings are listed by pin",
                  bindings.dump());
        }
        // (b) a placement that only adds the declared instance proves.
        {
            const Json base = Base();
            Json candidate = base;
            candidate["instances"].push_back({{"id", "i2"}, {"name", "u_new"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}});
            candidate["nets"].push_back(Net("nout2", "out2"));
            candidate["connections"].push_back(Conn("i2", "a", "input", {"nspare"}));
            candidate["connections"].push_back(Conn("i2", "y", "output", {"nout2"}));
            const Json proof = VerifyIntendedChange(base, candidate, Declaration());
            Check(proof.value("ok", false), "u5.10/intended: a clean placement proves",
                  proof.dump().substr(0, 240));
            Check(CheckById(proof, "declared-instance") &&
                      CheckById(proof, "existing-connections-unchanged") &&
                      CheckById(proof, "no-net-gained-a-driver") &&
                      CheckById(proof, "new-connections-belong-to-instance"),
                  "u5.10/intended: all four checks pass", proof["checks"].dump());
            Check(proof.value("note", "").find("structural") != std::string::npos,
                  "u5.10/intended: the proof labels itself structural, not behavioural");
            Check(proof["refusal"].is_null(), "u5.10/intended: a proof carries no refusal");
        }
        // (c) a wrong binding is caught, with what was declared and what was found.
        {
            const Json base = Base();
            Json candidate = base;
            candidate["instances"].push_back({{"id", "i2"}, {"name", "u_new"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}});
            candidate["connections"].push_back(Conn("i2", "a", "input", {"na"}));
            candidate["connections"].push_back(Conn("i2", "y", "output", {"ny"}));
            const Json proof = VerifyIntendedChange(base, candidate, Declaration());
            Check(!proof.value("ok", true) && !CheckById(proof, "declared-instance"),
                  "u5.10/intended: a binding to the wrong net is caught",
                  proof["checks"][0].dump().substr(0, 240));
            const Json mismatch = proof["checks"][0]["mismatch"];
            Check(mismatch.contains("a"),
                  "u5.10/intended: the mismatch names the port", mismatch.dump());
            Check(proof["refusal"].value("code", "") == "intended.checks_failed",
                  "u5.10/intended: the refusal lists the failed checks",
                  proof["refusal"].dump());
        }
        // (d) rewiring an existing connection is caught.
        {
            const Json base = Base();
            Json candidate = base;
            candidate["instances"].push_back({{"id", "i2"}, {"name", "u_new"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}});
            candidate["nets"].push_back(Net("nout2", "out2"));
            candidate["connections"].push_back(Conn("i2", "a", "input", {"nspare"}));
            candidate["connections"].push_back(Conn("i2", "y", "output", {"nout2"}));
            // Rewire the pre-existing instance: its input now reads `a`.
            candidate["connections"][1] = Conn("i1", "a", "input", {"na"});
            const Json proof = VerifyIntendedChange(base, candidate, Declaration());
            Check(!proof.value("ok", true) &&
                      !CheckById(proof, "existing-connections-unchanged"),
                  "u5.10/intended: a rewired pre-existing connection is caught",
                  proof["refusal"].dump());
            const Json rewired = proof["checks"][1]["rewired"];
            Check(rewired.contains("u_existing.a"),
                  "u5.10/intended: the rewired connection is named", rewired.dump());
        }
        // (e) a second driver on a pre-existing net is caught.
        {
            const Json base = Base();
            Json candidate = base;
            candidate["instances"].push_back({{"id", "i2"}, {"name", "u_new"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}});
            candidate["nets"].push_back(Net("nout2", "out2"));
            candidate["connections"].push_back(Conn("i2", "a", "input", {"nspare"}));
            candidate["connections"].push_back(Conn("i2", "y", "output", {"nout2"}));
            // A second driver on an existing net: an extra instance also drives `y`.
            candidate["instances"].push_back({{"id", "i9"}, {"name", "u_dupe"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}});
            candidate["connections"].push_back(Conn("i9", "y", "output", {"ny"}));
            const Json proof = VerifyIntendedChange(base, candidate, Declaration());
            // `y` already had one driver; the extra instance gives it a second one.
            Check(!CheckById(proof, "no-net-gained-a-driver"),
                  "u5.10/intended: a second driver on an existing net is caught",
                  proof["checks"][2].dump().substr(0, 200));
            const Json gained = proof["checks"][2]["gained"];
            Check(gained.contains("y"),
                  "u5.10/intended: the net that gained a driver is named",
                  gained.dump());
        }
        // (f) a new connection that is not the declared instance is caught.
        {
            const Json base = Base();
            Json candidate = base;
            candidate["instances"].push_back({{"id", "i2"}, {"name", "u_new"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}});
            candidate["instances"].push_back({{"id", "i3"}, {"name", "u_sneaky"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}});
            candidate["connections"].push_back(Conn("i2", "a", "input", {"nspare"}));
            candidate["connections"].push_back(Conn("i2", "y", "output", {"ny"}));
            candidate["connections"].push_back(Conn("i3", "a", "input", {"na"}));
            const Json proof = VerifyIntendedChange(base, candidate, Declaration());
            Check(!CheckById(proof, "new-connections-belong-to-instance"),
                  "u5.10/intended: a foreign new connection is caught",
                  proof["checks"][3].dump());
            const Json foreign = proof["checks"][3]["foreign"];
            Check(foreign.size() == 1 &&
                      foreign[0].get<std::string>() == "u_sneaky.a",
                  "u5.10/intended: the foreign connection is named", foreign.dump());
        }
        // (g) incomplete declarations and a missing parent are refusals.
        {
            const Json base = Base();
            IntendedDeclaration empty;
            const Json incomplete = VerifyIntendedChange(base, base, empty);
            Check(!incomplete.value("ok", true) &&
                      incomplete["refusal"].value("code", "") ==
                          "intended.incomplete_declaration",
                  "u5.10/intended: an incomplete declaration is refused",
                  incomplete["refusal"].dump());
            const Json missing = VerifyIntendedChange(base, base, Declaration(),
                                                      "ghost");
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") == "intended.parent_missing",
                  "u5.10/intended: a missing parent is refused",
                  missing["refusal"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_intended_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_intended_test passed\n");
    return 0;
}
