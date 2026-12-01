// split_definition: the one destructive structural operation with no coverage at all.
//
// It renames a leaf definition and re-points its instance (or clones the definition when more
// than one instance uses it). Nothing tested it, and it is exactly the kind of operation that
// quietly breaks: it edits a definition in place and rewrites a reference. The test is a unit
// test with a hand-built graph, because the operation's precondition -- a leaf that is neither
// specialized nor holds cells -- no longer holds once a real design has been flattened.
#include <cstdio>
#include <string>
#include <vector>

#include "graph_edit/draft.h"
#include "u2_test_support.h"

using namespace sigflow::graph_edit;
using Json = nlohmann::json;

namespace {

void Check(bool condition, const std::string& label) { u2_test::Check(condition, label); }

Json Def(const std::string& id, const std::string& name, const Json& ports, bool leaf) {
    Json definition = {{"id", id},         {"name", name},
                       {"ports", ports},   {"instances", Json::array()},
                       {"cells", Json::array()}, {"attrs", Json::object()},
                       {"file", "rtl/design.v"}, {"kind", "def"}};
    if (!leaf) definition["cells"] = Json::array({Json{{"id", "dc1"}}});
    return definition;
}

Json Port(const std::string& id, const std::string& name, const std::string& parent,
          const std::string& direction, int width) {
    return {{"id", id}, {"name", name},  {"parent", parent},
            {"direction", direction}, {"width", width}};
}

// top instantiates leaf once; leaf is empty, so it can be split.
Json Graph() {
    Json instance = {{"id", "di1"},
                     {"name", "u_leaf"},
                     {"parent", "dtop"},
                     {"module_ref", "leaf"},
                     {"specialization", ""},
                     {"params", Json::object()}};
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "v1"},
            {"top", "dtop"},
            {"defs", Json::array({Def("dtop", "top", Json::array({"dpa"}), false),
                                  Def("dleaf", "leaf", Json::array({"dla"}), true)})},
            {"ports", Json::array({Port("dpa", "a", "dtop", "input", 1),
                                   Port("dla", "la", "dleaf", "input", 1)})},
            {"instances", Json::array({instance})},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()}};
}

Json Intent(const std::string& kind, Json args) {
    return {{"kind", kind}, {"args", std::move(args)}};
}

std::string DefinitionName(const DraftModel& draft, const std::string& id) {
    if (!draft.graph.contains("defs")) return {};
    for (const auto& definition : draft.graph.at("defs"))
        if (definition.value("id", std::string{}) == id) return definition.value("name", std::string{});
    return {};
}

std::string InstanceModule(const DraftModel& draft, const std::string& id) {
    if (!draft.graph.contains("instances")) return {};
    for (const auto& instance : draft.graph.at("instances"))
        if (instance.value("id", std::string{}) == id) return instance.value("module_ref", std::string{});
    return {};
}

int CountDefinitions(const DraftModel& draft) {
    if (!draft.graph.contains("defs") || !draft.graph.at("defs").is_array()) return 0;
    return static_cast<int>(draft.graph.at("defs").size());
}

}  // namespace

int main() {
    // ---- a split renames the leaf and re-points its instance -------------------
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        Check(DefinitionName(draft, "dleaf") == "leaf", "u5.10: the leaf starts named leaf");
        Check(InstanceModule(draft, "di1") == "leaf", "u5.10: the instance starts pointing at leaf");

        std::string error;
        const bool applied = ApplyIntent(
            &draft, Intent("split_definition", {{"instance", "di1"}, {"new_name", "leaf_2"}}), &error);
        Check(applied, "u5.10: split_definition applies, " + error);
        if (applied) {
            Check(DefinitionName(draft, "dleaf") == "leaf_2",
                  "u5.10: the definition was renamed in place");
            Check(InstanceModule(draft, "di1") == "leaf_2",
                  "u5.10: the instance points at the new name");
            Check(CountDefinitions(draft) == 2, "u5.10: a single user means no clone appeared");
            Check(draft.history.size() == 1, "u5.10: the split is one recorded operation");
            Check(draft.ops.size() == 1, "u5.10: the split is one persisted operation");

            // Undo has to put the old name and the old reference back.
            Check(UndoDraft(&draft, &error), "u5.10: undo succeeds, " + error);
            Check(DefinitionName(draft, "dleaf") == "leaf", "u5.10: undo restores the old name");
            Check(InstanceModule(draft, "di1") == "leaf",
                  "u5.10: undo restores the instance reference");

            Check(RedoDraft(&draft, &error), "u5.10: redo succeeds, " + error);
            Check(DefinitionName(draft, "dleaf") == "leaf_2", "u5.10: redo renames it again");
            Check(InstanceModule(draft, "di1") == "leaf_2",
                  "u5.10: redo re-points the instance again");
        }
    }

    // ---- a definition with cells cannot be split ------------------------------
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool applied = ApplyIntent(
            &draft, Intent("split_definition", {{"instance", "di1"}, {"new_name", "top_2"}}), &error);
        // di1 points at leaf, so this reports the leaf's own eligibility; a definition that
        // holds cells is refused by switching the instance to point at top first.
        Check(applied, "u5.10: splitting still applies when the target is a leaf, " + error);
        DraftModel second;
        Json graph = Graph();
        for (auto& definition : graph["defs"])
            if (definition.value("name", std::string{}) == "leaf") definition["cells"] = Json::array({Json{{"id", "dc9"}}});
        InitDraft(&second, graph);
        std::string second_error;
        const bool refused = !ApplyIntent(
            &second, Intent("split_definition", {{"instance", "di1"}, {"new_name", "leaf_3"}}), &second_error);
        Check(refused, "u5.10: a definition holding cells is refused");
        Check(second_error.find("leaf definitions") != std::string::npos,
              "u5.10: the refusal says why, got '" + second_error + "'");
    }

    // ---- a name that already exists is refused --------------------------------
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool refused = !ApplyIntent(
            &draft, Intent("split_definition", {{"instance", "di1"}, {"new_name", "top"}}), &error);
        Check(refused, "u5.10: an existing name is refused");
        Check(error.find("already exists") != std::string::npos,
              "u5.10: the refusal names the clash, got '" + error + "'");
    }

    // ---- an instance that does not exist is refused ---------------------------
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool refused = !ApplyIntent(
            &draft, Intent("split_definition", {{"instance", "nope"}, {"new_name", "leaf_9"}}), &error);
        Check(refused, "u5.10: an unknown instance is refused");
        // The name is resolved before the operation runs, so the refusal comes from that
        // step -- and it names the missing object, which is what matters.
        Check(error.find("no instance, cell or port named") != std::string::npos,
              "u5.10: the refusal names the missing instance, got '" + error + "'");
    }

    return u2_test::Summary("split_definition_test");
}
