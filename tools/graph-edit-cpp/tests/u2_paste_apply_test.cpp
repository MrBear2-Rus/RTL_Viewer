// U5.10: applying a paste.  New identities, one shared internal net, boundary pins left
// for the user, and the original untouched.
#include <cstdio>
#include <set>
#include <string>

#include "graph_edit/u2_paste.h"
#include "graph_edit/u2_paste_apply.h"

using sigflow::graph_edit::ApplyPaste;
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

Json Conn(const std::string& id, const std::string& owner, const std::string& pin,
          const std::string& direction, std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"id", id}, {"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

Json Instance(const std::string& id, const std::string& name,
              const std::string& module) {
    return {{"id", id}, {"name", name}, {"parent", "dtop"}, {"module_ref", module}};
}

// u_add -> sum -> u_reg, with `a` entering from a port.
Json Graph() {
    // add8 and reg8 exist as definitions with ports, because a pin is created from the
    // instantiated module's ports.
    Json defs = Json::array();
    defs.push_back({{"id", "dtop"}, {"name", "top"}, {"ports", Json::array({"pa"})},
                    {"instances", Json::array({"i1", "i2"})}, {"cells", Json::array()}});
    defs.push_back({{"id", "dadd"}, {"name", "add8"},
                    {"ports", Json::array({"m_a", "m_y"})},
                    {"instances", Json::array()}, {"cells", Json::array()}});
    defs.push_back({{"id", "dreg"}, {"name", "reg8"},
                    {"ports", Json::array({"m_d", "m_q"})},
                    {"instances", Json::array()}, {"cells", Json::array()}});
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"},
                  {"defs", defs},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"}},
                                         {{"id", "m_a"}, {"name", "a"},
                                          {"parent", "dadd"}, {"direction", "input"}},
                                         {{"id", "m_y"}, {"name", "y"},
                                          {"parent", "dadd"}, {"direction", "output"}},
                                         {{"id", "m_d"}, {"name", "d"},
                                          {"parent", "dreg"}, {"direction", "input"}},
                                         {{"id", "m_q"}, {"name", "q"},
                                          {"parent", "dreg"}, {"direction", "output"}}})},
                  {"instances", Json::array({Instance("i1", "u_add", "add8"),
                                             Instance("i2", "u_reg", "reg8")})},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("na", "a"), Net("nsum", "sum"),
                                        Net("ny", "y")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("c1", "pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("c2", "i1", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("c3", "i1", "y", "output", {"nsum"}));
    graph["connections"].push_back(Conn("c4", "i2", "d", "input", {"nsum"}));
    graph["connections"].push_back(Conn("c5", "i2", "q", "output", {"ny"}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) a two-instance paste creates new identities and one shared net.
        {
            const Json graph = Graph();
            const Json plan = PlanPaste(graph, "top", {"u_add", "u_reg"});
            Check(plan.value("ok", false), "u5.10/apply: the plan is produced",
                  plan.dump().substr(0, 160));
            const Json applied = ApplyPaste(graph, plan);
            Check(applied.value("ok", false), "u5.10/apply: the plan applies",
                  applied.dump().substr(0, 200));
            Check(applied["counts"].value("instances", 0) == 2,
                  "u5.10/apply: two instances are created",
                  applied["counts"].dump());
            Check(applied["counts"].value("shared_nets", 0) == 1,
                  "u5.10/apply: the internal net is shared, not duplicated",
                  applied["counts"].dump());
            Check(applied.value("undo_steps", 0) == 1,
                  "u5.10/apply: the whole paste is one undo step");
            // The new graph really contains the copies.
            const Json next = applied["graph"];
            Check(next.value("instances", Json::array()).size() == 4,
                  "u5.10/apply: the graph now holds four instances",
                  std::to_string(next.value("instances", Json::array()).size()));
            // The originals keep their ids; it is the *created* instances that must not
            // reuse one.
            bool id_is_new = true;
            std::set<std::string> seen_ids;
            for (const auto& instance : applied["created"]["instances"]) {
                const std::string id = instance.value("id", "");
                if (id.empty() || id == "i1" || id == "i2") id_is_new = false;
                if (!seen_ids.insert(id).second) id_is_new = false;
            }
            Check(id_is_new, "u5.10/apply: the copies carry new, distinct ids");
            bool copy_linked = false;
            for (const auto& instance : next["instances"]) {
                if (instance.value("copied_from", "") == "u_add") copy_linked = true;
            }
            Check(copy_linked, "u5.10/apply: a copy records what it came from");
            // A pin exists only as a connection document: without one the copy has no
            // pins to wire, which is what "cannot connect the pasted module" looked like.
            int pins = 0;
            for (const auto& connection : next.value("connections", Json::array())) {
                for (const auto& created : applied["created"]["instances"]) {
                    if (connection.value("owner", "") ==
                        created.value("id", "")) {
                        ++pins;
                    }
                }
            }
            Check(pins >= 2, "u5.10/apply: the copy carries its pins",
                  std::to_string(pins));
        }
        // (b) boundary pins are NOT reconnected by name, and that is reported.
        {
            const Json graph = Graph();
            const Json plan = PlanPaste(graph, "top", {"u_add", "u_reg"});
            const Json applied = ApplyPaste(graph, plan);
            Check(applied.value("unconnected", Json::array()).size() >= 1,
                  "u5.10/apply: the unconnected boundary pins are listed",
                  applied["unconnected"].dump().substr(0, 240));
            bool named_reason = false;
            for (const auto& item : applied["unconnected"]) {
                if (item.value("reason", "").find("not reconnected by name") !=
                    std::string::npos) {
                    named_reason = true;
                }
            }
            Check(named_reason,
                  "u5.10/apply: the reason says the name is not reused",
                  applied["unconnected"].dump().substr(0, 200));
            // The paste does add connections - one per port of every copy - but all of
            // them are unconnected: a pin exists, a wire does not.
            const Json next = applied["graph"];
            int wired = 0;
            int pins = 0;
            for (const auto& connection : next.value("connections", Json::array())) {
                bool from_copy = false;
                for (const auto& created : applied["created"]["instances"]) {
                    if (connection.value("owner", "") == created.value("id", ""))
                        from_copy = true;
                }
                if (!from_copy) continue;
                ++pins;
                if (!connection.value("net_ids", Json::array()).empty()) ++wired;
            }
            Check(pins > 0 && wired == 0,
                  "u5.10/apply: the copy's pins exist and none of them is wired",
                  "pins=" + std::to_string(pins) + " wired=" + std::to_string(wired));
        }
        // (c) the original graph is untouched.
        {
            const Json graph = Graph();
            const std::string before = graph.dump();
            const Json plan = PlanPaste(graph, "top", {"u_add", "u_reg"});
            (void)ApplyPaste(graph, plan);
            Check(graph.dump() == before,
                  "u5.10/apply: applying a plan does not mutate the input graph");
        }
        // (d) the same plan applied to two graphs yields the same ids (deterministic),
        //     and applying it twice to the same result is refused.
        {
            const Json graph = Graph();
            const Json plan = PlanPaste(graph, "top", {"u_add", "u_reg"});
            const Json first = ApplyPaste(graph, plan);
            const Json second = ApplyPaste(graph, plan);
            Check(first["created"].dump() == second["created"].dump(),
                  "u5.10/apply: the created objects are deterministic");
            const Json again = ApplyPaste(first["graph"], plan);
            Check(!again.value("ok", true) &&
                      again["refusal"].value("code", "") ==
                          "paste.duplicate_identity",
                  "u5.10/apply: pasting the same plan twice is refused",
                  again["refusal"].dump());
        }
        // (e) refusals: a failed plan, an empty plan, an unknown definition.
        {
            const Json graph = Graph();
            const Json failed = {{"ok", false}};
            Check(ApplyPaste(graph, failed)["refusal"].value("code", "") ==
                      "paste.plan_invalid",
                  "u5.10/apply: a failed plan is refused");
            const Json empty = {{"ok", true}, {"definition", "top"},
                                {"copies", Json::array()},
                                {"nets", {{"shared", Json::array()},
                                          {"boundary", Json::array()}}}};
            Check(ApplyPaste(graph, empty)["refusal"].value("code", "") ==
                      "paste.plan_invalid",
                  "u5.10/apply: a plan that copies nothing is refused");
            Json ghost = empty;
            ghost["definition"] = "ghost";
            Check(ApplyPaste(graph, ghost)["refusal"].value("code", "") ==
                      "paste.unknown_definition",
                  "u5.10/apply: an unknown definition is refused");
        }
        // (f) a single-instance paste creates one instance and no shared net.
        {
            const Json graph = Graph();
            const Json plan = PlanPaste(graph, "top", {"u_add"});
            const Json applied = ApplyPaste(graph, plan);
            Check(applied["counts"].value("instances", 0) == 1 &&
                      applied["counts"].value("shared_nets", 0) == 0,
                  "u5.10/apply: one copy has no shared net",
                  applied["counts"].dump());
        }
        // (g) the layout offset is carried through, not invented here.
        {
            const Json graph = Graph();
            const Json plan = PlanPaste(graph, "top", {"u_add"}, "p_", 40.0, 40.0);
            const Json applied = ApplyPaste(graph, plan);
            Check(applied["offset"].value("x", 0.0) == 40.0 &&
                      applied["offset"].value("y", 0.0) == 40.0,
                  "u5.10/apply: the relative offset is carried to the caller",
                  applied["offset"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_paste_apply_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_paste_apply_test passed\n");
    return 0;
}
