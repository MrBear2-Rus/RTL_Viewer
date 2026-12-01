// U5.12: pasting across projects.  The module and everything it instantiates travels with
// the selection; an identical definition is reused, a conflicting one is renamed and every
// reference is remapped, and a missing dependency makes the paste impossible.
#include <cstdio>
#include <set>
#include <string>

#include "graph_edit/draft.h"
#include "graph_edit/u2_cross_project.h"

using sigflow::graph_edit::ApplyCrossProjectPaste;
using sigflow::graph_edit::ApplyIntent;
using sigflow::graph_edit::DraftModel;
using sigflow::graph_edit::InitDraft;
using sigflow::graph_edit::UndoDraft;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PlanCrossProjectPaste;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Def(const std::string& id, const std::string& name, const Json& ports,
         const Json& instances) {
    return {{"id", id},       {"name", name},  {"ports", ports},
            {"instances", instances},          {"cells", Json::array()},
            {"attrs", Json::object()},         {"file", "rtl/design.v"}};
}

Json Port(const std::string& id, const std::string& parent, const std::string& name,
          const std::string& direction) {
    return {{"id", id}, {"name", name}, {"parent", parent}, {"direction", direction},
            {"width", 1}};
}

Json Instance(const std::string& id, const std::string& name, const std::string& parent,
              const std::string& module) {
    return {{"id", id}, {"name", name}, {"parent", parent}, {"module_ref", module}};
}

// A source project: top -> adder -> leaf (two levels of dependency).
Json Source() {
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "src-v1"},
            {"top", "stop"},
            {"defs", Json::array({Def("stop", "s_top", Json::array({"sp0"}),
                                      Json::array({"si0"})),
                                  Def("sadd", "adder", Json::array({"sp1", "sp2"}),
                                      Json::array({"si1"})),
                                  Def("sleaf", "leaf", Json::array({"sp3"}),
                                      Json::array())})},
            {"ports", Json::array({Port("sp0", "stop", "o", "output"),
                                   Port("sp1", "sadd", "a", "input"),
                                   Port("sp2", "sadd", "y", "output"),
                                   Port("sp3", "sleaf", "d", "input")})},
            {"instances", Json::array({Instance("si0", "u_add", "stop", "adder"),
                                       Instance("si1", "u_leaf", "sadd", "leaf")})},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()}};
}

// A target project with its own top, and optionally a conflicting `adder`.
Json Target(bool with_conflicting_adder) {
    Json defs = Json::array({Def("ttop", "t_top", Json::array(), Json::array())});
    if (with_conflicting_adder) {
        defs.push_back(Def("tadd", "adder", Json::array({"tp1"}), Json::array()));
    }
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "tgt-v1"},
            {"top", "ttop"},
            {"defs", defs},
            {"ports", Json::array({{{"id", "tp1"}, {"name", "x"},
                                    {"parent", "tadd"}, {"direction", "input"},
                                    {"width", 1}}})},
            {"instances", Json::array()},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()}};
}

}  // namespace

int main() {
    try {
        // (a) the closure travels: the selected instance plus both of its dependencies.
        {
            const Json plan = PlanCrossProjectPaste(Source(), "s_top", {"u_add"}, Target(false));
            Check(plan.value("importable", false), "u5.12/cross: the plan is importable",
                  plan.dump().substr(0, 200));
            Check(plan["definitions"].size() == 2,
                  "u5.12/cross: both dependencies are in the closure",
                  plan["definitions"].dump());
            Check(plan["counts"].value("copied", 0) == 2,
                  "u5.12/cross: both are copies into an empty target",
                  plan["counts"].dump());
            Check(plan["instances"].size() == 1,
                  "u5.12/cross: only the selection becomes an instance");
        }
        // (b) the instance's module reference is remapped to the target name.
        {
            const Json plan = PlanCrossProjectPaste(Source(), "s_top", {"u_add"}, Target(true));
            Check(plan.value("importable", false),
                  "u5.12/cross: a conflicting target still imports", plan.dump().substr(0, 260));
            Check(plan["counts"].value("renamed", 0) >= 1,
                  "u5.12/cross: the conflicting definition is renamed",
                  plan["counts"].dump());
            const std::string mapped =
                plan["instances"][0].value("module_ref", std::string{});
            Check(mapped != "adder" && mapped.find("adder") != std::string::npos,
                  "u5.12/cross: the instance points at the renamed module", mapped);
            Check(plan["remap"].contains("adder") &&
                      plan["remap"]["adder"].get<std::string>() == mapped,
                  "u5.12/cross: the remap table agrees with the instance",
                  plan["remap"].dump());
            // The renamed module keeps its own dependency pointing at the reused/renamed
            // leaf, not at the source project's name.
            bool leaf_remapped = false;
            for (const auto& item : plan["definitions"]) {
                if (item.value("from", "") != "leaf") continue;
                leaf_remapped = plan["remap"].contains("leaf");
            }
            Check(leaf_remapped, "u5.12/cross: the nested dependency is remapped too");
        }
        // (c) an identical definition is reused, not copied twice.
        {
            Json target = Target(false);
            // Give the target a definition identical in content to the source `leaf`.
            Json leaf_copy = Def("tleaf", "leaf", Json::array({"tp9"}), Json::array());
            target["defs"].push_back(leaf_copy);
            target["ports"].push_back(Port("tp9", "tleaf", "d", "input"));
            const Json plan = PlanCrossProjectPaste(Source(), "s_top", {"u_add"}, target);
            int reused = 0;
            for (const auto& item : plan["definitions"]) {
                if (item.value("action", "") == "reuse") ++reused;
            }
            Check(reused == 1, "u5.12/cross: the identical definition is reused",
                  plan["definitions"].dump());
            Check(plan["counts"].value("reused", 0) == 1,
                  "u5.12/cross: the counts report the reuse", plan["counts"].dump());
        }
        // (d) a missing dependency makes the plan not importable, and says which one.
        {
            Json source = Source();
            // Drop `leaf`, so `adder` instantiates something undefined.
            Json defs = Json::array();
            for (const auto& item : source["defs"]) {
                if (item.value("name", "") == "leaf") continue;
                defs.push_back(item);
            }
            source["defs"] = defs;
            const Json plan = PlanCrossProjectPaste(source, "s_top", {"u_add"}, Target(false));
            Check(!plan.value("importable", true),
                  "u5.12/cross: a missing dependency stops the paste");
            Check(plan["missing"].size() == 1 &&
                      plan["missing"][0].get<std::string>() == "leaf",
                  "u5.12/cross: the missing module is named",
                  plan["missing"].dump());
            Check(plan["refusal"].value("code", "") == "paste.missing_dependency",
                  "u5.12/cross: the refusal carries its code",
                  plan["refusal"].dump());
            // Applying a non-importable plan is refused.
            Check(!ApplyCrossProjectPaste(Target(false), plan).value("ok", true),
                  "u5.12/cross: a non-importable plan cannot be applied");
        }
        // (e) applying the plan really adds the definitions and the instance.
        {
            const Json target = Target(false);
            const Json plan = PlanCrossProjectPaste(Source(), "s_top", {"u_add"}, target);
            const Json applied = ApplyCrossProjectPaste(target, plan);
            Check(applied.value("ok", false), "u5.12/cross: the plan applies",
                  applied.dump().substr(0, 200));
            const Json next = applied["graph"];
            Check(next["defs"].size() == target["defs"].size() + 2,
                  "u5.12/cross: both definitions were added",
                  std::to_string(next["defs"].size()));
            Check(next["instances"].size() == 1,
                  "u5.12/cross: the instance was added");
            const std::string module = next["instances"][0].value("module_ref", std::string{});
            bool defined = false;
            for (const auto& item : next["defs"]) {
                if (item.value("name", "") == module) defined = true;
            }
            Check(defined, "u5.12/cross: the pasted instance's module exists in the target",
                  module);
            Check(next["instances"][0].value("imported", false),
                  "u5.12/cross: the pasted instance is marked as imported");
        }
        // (f) refusals for a bad selection or an unknown definition.
        {
            Check(!PlanCrossProjectPaste(Source(), "s_top", {}, Target(false))
                       .value("importable", true),
                  "u5.12/cross: an empty selection is refused");
            Check(!PlanCrossProjectPaste(Source(), "s_top", {"ghost"}, Target(false))
                       .value("importable", true),
                  "u5.12/cross: an unknown instance is refused");
            Check(!PlanCrossProjectPaste(Source(), "ghost", {"u_add"}, Target(false))
                       .value("importable", true),
                  "u5.12/cross: an unknown definition is refused");
        }
        // (g) two projects never share a definition id.
        {
            const Json target = Target(false);
            const Json plan = PlanCrossProjectPaste(Source(), "s_top", {"u_add"}, target);
            const Json next = ApplyCrossProjectPaste(target, plan)["graph"];
            std::set<std::string> ids;
            bool unique = true;
            for (const auto& item : next["defs"]) {
                if (!ids.insert(item.value("id", "")).second) unique = false;
            }
            Check(unique, "u5.12/cross: the definition ids stay unique");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
        // (h) the same paste as one draft operation, undone in a single step.
        {
            DraftModel draft;
            InitDraft(&draft, Target(false));
            const std::string before = draft.graph.dump();
            std::string error;
            const Json intent = {{"kind", "cross_paste"},
                                 {"args", {{"source_graph", Source()},
                                           {"source_definition", "s_top"},
                                           {"selection", Json::array({"u_add"})},
                                           {"parent", "t_top"},
                                           {"suffix", "_imported"}}}};
            Check(ApplyIntent(&draft, intent, &error),
                  "u5.12/cross-op: the paste applies as one draft operation", error);
            Check(draft.graph["defs"].size() == 3,
                  "u5.12/cross-op: both definitions arrived with the closure",
                  std::to_string(draft.graph["defs"].size()));
            Check(draft.graph["instances"].size() == 1,
                  "u5.12/cross-op: one instance was pasted");
            // The imported definition kept its ports.
            int ports = 0;
            for (const auto& item : draft.graph["defs"]) {
                if (item.value("name", "") == "adder") {
                    ports = static_cast<int>(item.value("ports", Json::array()).size());
                }
            }
            Check(ports == 2, "u5.12/cross-op: the imported definition kept its ports",
                  std::to_string(ports));
            const Json effect = draft.ops.empty() ? Json::object()
                                                  : draft.ops[0].value("effect", Json::object());
            Check(effect.value("imported", "") == "1",
                  "u5.12/cross-op: the effect marks the paste as an import");
            Check(UndoDraft(&draft, &error), "u5.12/cross-op: the paste is undoable", error);
            Check(draft.graph.dump() == before,
                  "u5.12/cross-op: one undo removes the whole closure");
        }
        // (i) a missing dependency refuses the draft operation and records nothing.
        {
            Json source = Source();
            Json defs = Json::array();
            for (const auto& item : source["defs"]) {
                if (item.value("name", "") == "leaf") continue;
                defs.push_back(item);
            }
            source["defs"] = defs;
            DraftModel draft;
            InitDraft(&draft, Target(false));
            std::string error;
            const Json intent = {{"kind", "cross_paste"},
                                 {"args", {{"source_graph", source},
                                           {"source_definition", "s_top"},
                                           {"selection", Json::array({"u_add"})}}}};
            Check(!ApplyIntent(&draft, intent, &error),
                  "u5.12/cross-op: a missing dependency refuses the paste");
            Check(error.find("paste.missing_dependency") != std::string::npos,
                  "u5.12/cross-op: the refusal names the missing dependency: " + error);
            Check(draft.ops.empty(), "u5.12/cross-op: a refused paste records nothing");
        }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_cross_project_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_cross_project_test passed\n");
    return 0;
}
