// U6.4: rebasing a draft onto a new base.  An object is relocated only with evidence (the
// same id, or the same name with the same content); a name whose content changed is a
// conflict; history and layout travel with the operations.
#include <cstdio>
#include <string>

#include "graph_edit/u6_rebase.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanRebase;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Def(const std::string& id, const std::string& name) {
    return {{"id", id},          {"name", name}, {"ports", Json::array()},
            {"instances", Json::array({"i1", "i2"})}, {"cells", Json::array()},
            {"attrs", Json::object()},            {"file", "rtl/design.v"}};
}

// The module the draft instantiates has to exist, or add_instance is refused by name.
Json LeafDef() {
    return {{"id", "dleaf"}, {"name", "leaf"}, {"ports", Json::array()},
            {"instances", Json::array()}, {"cells", Json::array()},
            {"attrs", Json::object()}, {"file", "rtl/leaf.v"}};
}

Json Instance(const std::string& id, const std::string& name,
              const std::string& module) {
    return {{"id", id}, {"name", name}, {"parent", "d1"}, {"module_ref", module}};
}

Json Graph(const std::string& inst_id_1, const std::string& inst_name_1,
           const std::string& module_1) {
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "v1"},
            {"top", "d1"},
            {"defs", Json::array({Def("d1", "top"), LeafDef()})},
            {"ports", Json::array()},
            {"instances", Json::array({Instance(inst_id_1, inst_name_1, module_1),
                                       Instance("i2", "u2", "leaf")})},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()}};
}

Json Op(const std::string& id, const Json& intent) {
    return {{"op_id", id}, {"intent", intent}};
}

Json DeleteIntent(const std::string& instance) {
    return {{"kind", "delete_instance"}, {"args", {{"instance", instance}}}};
}

Json AddIntent(const std::string& name, const std::string& module) {
    return {{"kind", "add_instance"},
            {"args", {{"parent", "top"}, {"module", module}, {"name", name}}}};
}

}  // namespace

int main() {
    try {
        // (a) an operation whose object still exists replays.
        {
            const Json plan = PlanRebase(Graph("i1", "u1", "leaf"),
                                         Graph("i1", "u1", "leaf"),
                                         Json::array({Op("op1", DeleteIntent("i1"))}));
            Check(plan.value("ok", false), "u6.4/rebase: the rebase runs",
                  plan.dump().substr(0, 200));
            Check(plan.value("clean", false), "u6.4/rebase: nothing conflicts");
            Check(plan["counts"].value("replayed", 0) == 1,
                  "u6.4/rebase: the operation is replayed",
                  plan["counts"].dump());
            bool deleted = true;
            for (const auto& instance : plan["graph"]["instances"]) {
                if (instance.value("id", "") == "i1") deleted = false;
            }
            Check(deleted, "u6.4/rebase: the replayed delete took effect");
        }
        // (b) an id that changed but kept its name and content is relocated, with evidence.
        {
            const Json plan = PlanRebase(Graph("i1", "u1", "leaf"),
                                         Graph("x9f", "u1", "leaf"),
                                         Json::array({Op("op1", DeleteIntent("i1"))}));
            Check(plan.value("clean", false), "u6.4/rebase: the relocation is accepted",
                  plan["conflicts"].dump().substr(0, 240));
            Check(plan["counts"].value("relocated", 0) == 1,
                  "u6.4/rebase: the relocation is counted",
                  plan["counts"].dump());
            Check(plan["relocations"].size() == 1 &&
                      plan["relocations"][0].value("evidence", "") == "name+content",
                  "u6.4/rebase: the evidence is name+content",
                  plan["relocations"].dump());
            bool deleted_new = true;
            for (const auto& instance : plan["graph"]["instances"]) {
                if (instance.value("id", "") == "x9f") deleted_new = false;
            }
            Check(deleted_new,
                  "u6.4/rebase: the operation ran against the relocated object");
        }
        // (c) a name whose content changed is a conflict, not a move.
        {
            const Json plan = PlanRebase(Graph("i1", "u1", "leaf"),
                                         Graph("x9f", "u1", "other_module"),
                                         Json::array({Op("op1", DeleteIntent("i1"))}));
            Check(!plan.value("clean", true),
                  "u6.4/rebase: a changed object is a conflict");
            Check(plan["conflicts"].size() == 1 &&
                      plan["conflicts"][0].value("code", "") ==
                          "rebase.object_changed",
                  "u6.4/rebase: the conflict says the content changed",
                  plan["conflicts"].dump().substr(0, 240));
            Check(plan["counts"].value("relocated", -1) == 0,
                  "u6.4/rebase: nothing was relocated on a guess");
        }
        // (d) an object that is simply gone is a conflict too.
        {
            Json new_base = Graph("i1", "u1", "leaf");
            new_base["instances"] = Json::array({Instance("i2", "u2", "leaf")});
            const Json plan = PlanRebase(Graph("i1", "u1", "leaf"), new_base,
                                         Json::array({Op("op1", DeleteIntent("i1"))}));
            Check(!plan.value("clean", true),
                  "u6.4/rebase: a missing object is a conflict");
            Check(plan["conflicts"][0].value("code", "") == "rebase.missing_object",
                  "u6.4/rebase: the conflict names the missing object",
                  plan["conflicts"].dump().substr(0, 240));
        }
        // (e) a later operation still replays when an earlier one conflicts.
        {
            Json ops = Json::array();
            ops.push_back(Op("op1", DeleteIntent("ghost")));
            ops.push_back(Op("op2", AddIntent("u_new", "leaf")));
            const Json plan = PlanRebase(Graph("i1", "u1", "leaf"),
                                         Graph("i1", "u1", "leaf"), ops);
            Check(plan["counts"].value("conflicts", 0) == 1,
                  "u6.4/rebase: the bad operation is reported",
                  plan["counts"].dump());
            Check(plan["counts"].value("replayed", 0) == 1,
                  "u6.4/rebase: the good operation still replays",
                  plan["counts"].dump());
            bool added = false;
            for (const auto& instance : plan["graph"]["instances"]) {
                if (instance.value("name", "") == "u_new") added = true;
            }
            Check(added, "u6.4/rebase: the replayed add took effect");
        }
        // (f) an operation the draft itself would refuse is refused here too.
        {
            // `connect` into an output pin is refused by the engine.
            const Json intent = {{"kind", "connect"},
                                 {"args", {{"owner", "i1"}, {"pin", "y"},
                                           {"src_owner", "i1"}, {"src_pin", "d"}}}};
            const Json plan = PlanRebase(Graph("i1", "u1", "leaf"),
                                         Graph("i1", "u1", "leaf"),
                                         Json::array({Op("op1", intent)}));
            Check(plan["counts"].value("refused_or_conflicted", 0) >= 1,
                  "u6.4/rebase: a refused replay is reported",
                  plan["counts"].dump());
            Check(plan["conflicts"][0].value("code", "") == "rebase.replay_refused",
                  "u6.4/rebase: the code says the replay was refused",
                  plan["conflicts"].dump().substr(0, 240));
        }
        // (g) history keeps every operation, in order, with its status.
        {
            Json ops = Json::array();
            ops.push_back(Op("op1", DeleteIntent("i1")));
            ops.push_back(Op("op2", AddIntent("u_new", "leaf")));
            const Json plan = PlanRebase(Graph("i1", "u1", "leaf"),
                                         Graph("i1", "u1", "leaf"), ops);
            Check(plan["history"].size() == 2,
                  "u6.4/rebase: the history keeps both operations",
                  std::to_string(plan["history"].size()));
            Check(plan["history"][0].value("op_id", "") == "op1" &&
                      plan["history"][1].value("op_id", "") == "op2",
                  "u6.4/rebase: the history keeps the order");
            Check(plan["results"].size() == 2,
                  "u6.4/rebase: every operation has a result");
        }
        // (h) layout travels: a relocated node keeps its position under the new id.
        {
            const Json layout = {{"defs", {{"d1", {{"nodes", {{"i1",
                                {{"x", 120.0}, {"y", 40.0}, {"w", 120.0}, {"h", 60.0}}}}}}}}}};
            const Json plan = PlanRebase(Graph("i1", "u1", "leaf"),
                                         Graph("x9f", "u1", "leaf"),
                                         Json::array({Op("op1", AddIntent("u3", "leaf"))}),
                                         layout);
            const Json nodes = plan["layout"]["defs"]["d1"]["nodes"];
            Check(nodes.contains("x9f"), "u6.4/rebase: the layout followed the object",
                  nodes.dump().substr(0, 200));
            Check(nodes["x9f"].value("x", 0.0) == 120.0,
                  "u6.4/rebase: its position is unchanged");
        }
        // (i) the plan is deterministic.
        {
            const Json a = PlanRebase(Graph("i1", "u1", "leaf"),
                                      Graph("i1", "u1", "leaf"),
                                      Json::array({Op("op1", DeleteIntent("i1"))}));
            const Json b = PlanRebase(Graph("i1", "u1", "leaf"),
                                      Graph("i1", "u1", "leaf"),
                                      Json::array({Op("op1", DeleteIntent("i1"))}));
            Check(a["graph"].dump() == b["graph"].dump(),
                  "u6.4/rebase: two runs agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u6_rebase_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u6_rebase_test passed\n");
    return 0;
}
