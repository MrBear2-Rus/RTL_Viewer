// The additive-edit proof: pre-existing definitions unchanged, the new module
// declared once, and the instance present when the intent says it is.
#include <cstdio>
#include <string>

#include "graph_edit/u2_delta.h"

using sigflow::graph_edit::DefinitionPayload;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ModuleDeclarations;
using sigflow::graph_edit::VerifyAdditiveProof;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Graph(const Json& defs, const Json& instances = Json::array()) {
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "v1"},
            {"top", "top"},
            {"defs", defs},
            {"ports", Json::array()},
            {"instances", instances},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()}};
}

Json Def(const std::string& name, const std::string& file) {
    return {{"id", "d-" + name}, {"name", name}, {"file", file},
            {"ports", Json::array({"p" + name})}};
}

const char* kText =
    "module top(input a, output y);\n  and2 u1 (.a(a), .y(y));\nendmodule\n"
    "// a comment that says module fake is not a declaration\n"
    "module and2(input a, output y);\n  assign y = a;\nendmodule\n";

bool CheckById(const Json& proof, const std::string& id) {
    for (const auto& check : proof["checks"]) {
        if (check.value("id", "") == id) return check.value("ok", false);
    }
    return false;
}

}  // namespace

int main() {
    try {
        // (a) declarations come from real text, not from comments.
        {
            const Json names = ModuleDeclarations(kText);
            Check(names.size() == 2, "u4.6/delta: two modules are declared",
                  names.dump());
            Check(names[0].get<std::string>() == "top" &&
                      names[1].get<std::string>() == "and2",
                  "u4.6/delta: declarations keep their order");
            const Json commented =
                ModuleDeclarations("// module ghost(a);\n/* module ghost2(a); */\n"
                                   "module real(a);\nendmodule\n");
            Check(commented.size() == 1 &&
                      commented[0].get<std::string>() == "real",
                  "u4.6/delta: a module word in a comment is not a declaration",
                  commented.dump());
            const Json duplicated =
                ModuleDeclarations("module a(x);\nendmodule\nmodule a(x);\nendmodule\n");
            Check(duplicated.size() == 2,
                  "u4.6/delta: a duplicate declaration is counted, not hidden",
                  duplicated.dump());
        }
        // (b) telemetry is not design content.
        {
            Json definition = {{"id", "d1"}, {"name", "top"},
                               {"pass_observations", Json::array({{{"pass", 1}}})},
                               {"transformation_events", Json::array()}};
            const Json payload = DefinitionPayload(definition);
            Check(!payload.contains("pass_observations") &&
                      !payload.contains("transformation_events"),
                  "u4.6/delta: telemetry is excluded from the payload",
                  payload.dump());
        }
        // (c) a pure addition proves: everything preserved, module present once.
        {
            const Json base = Graph(Json::array({Def("top", "top.v")}));
            const Json candidate =
                Graph(Json::array({Def("top", "top.v"), Def("added", "added.v")}));
            const Json proof = VerifyAdditiveProof(
                base, candidate,
                std::string(kText) +
                    "module added(input a, output y);\n  assign y = a;\nendmodule\n",
                "added", false);
            Check(proof.value("ok", false), "u4.6/delta: a clean addition proves",
                  proof.dump().substr(0, 200));
            Check(CheckById(proof, "delta.preserved") &&
                      CheckById(proof, "delta.present") &&
                      CheckById(proof, "delta.declared_once"),
                  "u4.6/delta: the three text-level checks pass",
                  proof["checks"].dump());
            Check(proof["refusal"].is_null(),
                  "u4.6/delta: a proved addition has no refusal");
        }
        // (d) a changed pre-existing definition refutes, and is named.
        {
            const Json base = Graph(Json::array({Def("top", "top.v"), Def("and2", "and2.v")}));
            const Json candidate =
                Graph(Json::array({Def("top", "top.v"), Def("and2", "and2_changed.v")}));
            const Json proof = VerifyAdditiveProof(
                base, candidate,
                std::string(kText) +
                    "module added(input a, output y);\n  assign y = a;\nendmodule\n",
                "added", false);
            Check(!proof.value("ok", true), "u4.6/delta: a changed definition refutes");
            Check(!CheckById(proof, "delta.preserved"),
                  "u4.6/delta: the preserved check fails");
            Check(proof["refusal"].value("code", "") == "delta.preserved",
                  "u4.6/delta: the refusal names the failing check",
                  proof["refusal"].dump());
            const Json changed =
                proof["refusal"]["details"].value("changed_definitions", Json::array());
            Check(changed.size() == 1 &&
                      changed[0].get<std::string>() == "and2",
                  "u4.6/delta: the changed definition is named", changed.dump());
        }
        // (e) a missing or duplicated declaration refutes.
        {
            const Json base = Graph(Json::array({Def("top", "top.v")}));
            const Json candidate = Graph(Json::array({Def("top", "top.v")}));
            const Json missing = VerifyAdditiveProof(base, candidate, kText, "ghost",
                                                     false);
            Check(!missing.value("ok", true) &&
                      !CheckById(missing, "delta.present"),
                  "u4.6/delta: a module that is not in the text refutes",
                  missing["refusal"].dump());
            const std::string duplicated =
                std::string(kText) +
                "module added(a);\nendmodule\nmodule added(a);\nendmodule\n";
            const Json twice = VerifyAdditiveProof(base, candidate, duplicated,
                                                   "added", false);
            Check(!twice.value("ok", true) &&
                      !CheckById(twice, "delta.declared_once"),
                  "u4.6/delta: a duplicate declaration refutes",
                  twice["refusal"].dump());
        }
        // (f) "instantiated" is only demanded when the intent says so.
        {
            const Json base = Graph(Json::array({Def("top", "top.v")}));
            const Json candidate = Graph(Json::array({Def("top", "top.v")}));
            const std::string text =
                std::string(kText) + "module added(a);\nendmodule\n";
            const Json plain = VerifyAdditiveProof(base, candidate, text, "added",
                                                   false);
            Check(plain.value("ok", false),
                  "u4.6/delta: a plain addition needs no instance",
                  plain["refusal"].dump());
            const Json wanted = VerifyAdditiveProof(base, candidate, text, "added",
                                                    true);
            Check(!wanted.value("ok", true) &&
                      !CheckById(wanted, "delta.instantiated"),
                  "u4.6/delta: an instantiated addition demands the instance",
                  wanted["refusal"].dump());
            const Json with_instance = Graph(
                Json::array({Def("top", "top.v")}),
                Json::array({{{"id", "i1"}, {"name", "u_added"},
                              {"parent", "d-top"}, {"module_ref", "added"}}}));
            const Json satisfied = VerifyAdditiveProof(base, with_instance, text,
                                                       "added", true);
            Check(satisfied.value("ok", false),
                  "u4.6/delta: the instance satisfies the check",
                  satisfied["refusal"].dump());
        }
        // (g) telemetry-only differences do not refute.
        {
            Json base_def = Def("top", "top.v");
            base_def["pass_observations"] = Json::array({{{"pass", 1}}});
            Json candidate_def = Def("top", "top.v");
            candidate_def["pass_observations"] =
                Json::array({{{"pass", 2}, {"status", "stale"}}});
            const Json base = Graph(Json::array({base_def}));
            const Json candidate = Graph(Json::array({candidate_def}));
            const Json proof = VerifyAdditiveProof(
                base, candidate,
                std::string(kText) + "module added(a);\nendmodule\n", "added", false);
            Check(proof.value("ok", false),
                  "u4.6/delta: stale telemetry does not refute an addition",
                  proof["refusal"].dump());
        }
        // (h) an empty module name is refused outright.
        {
            const Json proof = VerifyAdditiveProof(Graph(Json::array({Def("top", "top.v")})),
                                                   Graph(Json::array({Def("top", "top.v")})),
                                                   kText, "", false);
            Check(!proof.value("ok", true) &&
                      proof["refusal"].value("code", "") == "delta.no_module",
                  "u4.6/delta: the proof needs a module name",
                  proof["refusal"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_delta_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_delta_test passed\n");
    return 0;
}
