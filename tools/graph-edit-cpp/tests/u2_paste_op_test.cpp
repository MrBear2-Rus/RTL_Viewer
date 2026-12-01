// U5.10: paste as a draft operation.  It goes through the same intent/transaction path
// as every other edit, so a paste is one undo step and its unconnected boundary pins are
// reported as issues rather than silently wired by name.
#include <cstdio>
#include <string>

#include "graph_edit/draft.h"

using Json = nlohmann::json;

using sigflow::graph_edit::ApplyIntent;
using sigflow::graph_edit::DraftModel;
using sigflow::graph_edit::DraftState;
using sigflow::graph_edit::InitDraft;

using sigflow::graph_edit::RedoDraft;
using sigflow::graph_edit::UndoDraft;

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

Json MakeInstance(const std::string& id, const std::string& name,
                  const std::string& module) {
    return {{"id", id}, {"name", name}, {"parent", "dtop"}, {"module_ref", module}};
}

Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa"})}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"},
                                          {"width", 1}}})},
                  {"instances", Json::array({MakeInstance("i1", "u_add", "add8"),
                                             MakeInstance("i2", "u_reg", "reg8")})},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("na", "a"), Net("nsum", "sum")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("c1", "pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("c2", "i1", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("c3", "i1", "y", "output", {"nsum"}));
    graph["connections"].push_back(Conn("c4", "i2", "d", "input", {"nsum"}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) a paste is a draft operation, and it changes the draft graph.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            const Json before = draft.graph;
            Json intent = {{"kind", "paste_selection"},
                           {"args", {{"parent", "top"},
                                     {"selection", Json::array({"u_add", "u_reg"})},
                                     {"prefix", "p_"}}}};
            std::string error;
            const bool applied = ApplyIntent(&draft, intent, &error);
            Check(applied, "u5.10/paste-op: the paste applies through the draft",
                  error);
            Check(draft.graph.value("instances", Json::array()).size() ==
                      before.value("instances", Json::array()).size() + 2,
                  "u5.10/paste-op: two instances were added",
                  std::to_string(draft.graph.value("instances", Json::array()).size()));
            Check(draft.ops.size() == 1, "u5.10/paste-op: one operation was recorded",
                  std::to_string(draft.ops.size()));
            // A definition lists its own instances; a copy that is only in the global
            // table exists in the graph and nowhere on the canvas.
            bool listed = false;
            const std::string parent = draft.graph.value("top", "");
            for (const auto& def : draft.graph.value("defs", Json::array())) {
                if (def.value("id", "") != parent) continue;
                for (const auto& id : def.value("instances", Json::array())) {
                    for (const auto& instance : draft.graph.value("instances", Json::array())) {
                        if (instance.value("name", "") != "p_u_add") continue;
                        if (instance.value("id", "") == id.get<std::string>()) listed = true;
                    }
                }
            }
            Check(listed, "u5.10/paste-op: the definition lists the copy");
            const Json effect = draft.ops[0].value("effect", Json::object());
            Check(effect.value("counts", Json::object()).value("instances", 0) == 2,
                  "u5.10/paste-op: the effect reports what it created",
                  effect.dump().substr(0, 200));
            Check(effect.value("counts", Json::object()).value("shared_nets", 0) == 1,
                  "u5.10/paste-op: the shared internal net is reported");
            // The boundary pins are reported as issues, not silently connected.
            bool open_reported = false;
            for (const auto& issue : draft.issues) {
                if (issue.value("code", "") == "PASTE_BOUNDARY_OPEN") open_reported = true;
            }
            Check(open_reported,
                  "u5.10/paste-op: the unconnected boundary is an issue",
                  draft.issues.dump().substr(0, 240));
        }
        // (b) one undo takes the whole paste back.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            const std::string original = draft.graph.dump();
            Json intent = {{"kind", "paste_selection"},
                           {"args", {{"parent", "top"},
                                     {"selection", Json::array({"u_add", "u_reg"})}}}};
            std::string error;
            Check(ApplyIntent(&draft, intent, &error), "u5.10/paste-op: the paste applies",
                  error);
            Check(UndoDraft(&draft, &error), "u5.10/paste-op: undo succeeds", error);
            Check(draft.graph.dump() == original,
                  "u5.10/paste-op: one undo restores the whole graph");
            Check(RedoDraft(&draft, &error), "u5.10/paste-op: redo succeeds", error);
            Check(draft.graph.value("instances", Json::array()).size() == 4,
                  "u5.10/paste-op: redo re-applies the paste");
        }
        // (c) refusals: no selection, unknown parent.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            Json empty = {{"kind", "paste_selection"}, {"args", {{"parent", "top"}}}};
            Check(!ApplyIntent(&draft, empty, &error),
                  "u5.10/paste-op: an empty selection is refused");
            Json ghost = {{"kind", "paste_selection"},
                          {"args", {{"parent", "ghost"},
                                    {"selection", Json::array({"u_add"})}}}};
            error.clear();
            Check(!ApplyIntent(&draft, ghost, &error),
                  "u5.10/paste-op: an unknown parent is refused");
            Check(draft.ops.empty(),
                  "u5.10/paste-op: a refused paste records no operation");
        }
        // (d) the draft state reports the operation, so the save page can list it.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            Json intent = {{"kind", "paste_selection"},
                           {"args", {{"parent", "top"},
                                     {"selection", Json::array({"u_add"})}}}};
            std::string error;
            Check(ApplyIntent(&draft, intent, &error), "u5.10/paste-op: a single paste applies",
                  error);
            const Json state = DraftState(draft);
            Check(state["ops"].size() == 1 &&
                      state["ops"][0]["intent"].value("kind", "") == "paste_selection",
                  "u5.10/paste-op: the draft state lists the paste operation",
                  state["ops"].dump().substr(0, 200));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_paste_op_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_paste_op_test passed\n");
    return 0;
}
