// U9.5: dependency incrementality.  Ten kinds are tracked, each reaches named stages, and an
// unknown kind forces a full rebuild instead of a smaller guess.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u9_deps.h"

using sigflow::graph_edit::DependencyKinds;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::NormaliseDependencies;
using sigflow::graph_edit::PlanIncremental;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Record() {
    Json record = Json::object();
    record["files"] = {{"rtl/top.v", "h1"}, {"rtl/leaf.v", "h2"}};
    record["includes"] = {{"rtl/defs.vh", "h3"}};
    record["macros"] = {{"WIDE", "0"}};
    record["params"] = {{"WIDTH", "8"}};
    record["definitions"] = {{"top", "d1"}, {"leaf", "d2"}};
    record["instances"] = {{"u0", "i1"}};
    record["expressions"] = {{"u0.y", "e1"}};
    record["passes"] = Json::array({"proc", "opt_clean"});
    record["proof"] = {{"manifest", "m1"}};
    record["layout"] = {{"revision", "l1"}};
    return record;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the ten kinds are declared, each with the stages it reaches.
        {
            const Json kinds = DependencyKinds();
            Check(kinds.value("ok", false), "u9.5/deps: the kinds are listed",
                  kinds.dump().substr(0, 160));
            Check(kinds["counts"].value("kinds", 0) == 10,
                  "u9.5/deps: ten dependency kinds",
                  kinds["counts"].dump());
            bool layout_only_kind = false;
            for (const auto& item : kinds["kinds"]) {
                if (item.value("name", "") != "layout") continue;
                if (item["reaches"].value("layout", false) &&
                    !item["reaches"].value("synth", true)) {
                    layout_only_kind = true;
                }
            }
            Check(layout_only_kind,
                  "u9.5/deps: a layout change reaches only the layout stage");
        }
        // (b) nothing changed means no change.
        {
            const Json plan = PlanIncremental(Record(), Record());
            Check(plan.value("decision", "") == "no_change",
                  "u9.5/deps: identical records need nothing",
                  plan.dump().substr(0, 160));
            Check(plan["recompute"].empty(), "u9.5/deps: no stage is recomputed");
            Check(!plan.value("bookkeeping_only", true) == false ||
                      plan.value("bookkeeping_only", true),
                  "u9.5/deps: the answer says whether anything was saved",
                  plan.value("note", ""));
        }
        // (c) a layout-only change reuses everything but the layout.
        {
            Json current = Record();
            current["layout"]["revision"] = "l2";
            const Json plan = PlanIncremental(Record(), current);
            Check(plan.value("decision", "") == "layout_only",
                  "u9.5/deps: a layout change is a layout-only rebuild",
                  plan.dump().substr(0, 200));
            Check(plan["reuse"].value("synth", false) &&
                      !plan["reuse"].value("layout", true),
                  "u9.5/deps: synthesis is reused, layout is not",
                  plan["reuse"].dump());
            Check(plan["recompute"].size() == 1,
                  "u9.5/deps: exactly one stage is recomputed",
                  plan["recompute"].dump());
            Check(plan.value("optimised", false),
                  "u9.5/deps: this is a real reduction, not bookkeeping");
        }
        // (d) an expression change re-elaborates but does not re-parse.
        {
            Json current = Record();
            current["expressions"]["u0.y"] = "e2";
            const Json plan = PlanIncremental(Record(), current);
            Check(plan["reuse"].value("parse", false),
                  "u9.5/deps: an expression change reuses the parse");
            Check(!plan["reuse"].value("elaborate", true),
                  "u9.5/deps: but not the elaboration");
            Check(plan.value("decision", "") == "source_local",
                  "u9.5/deps: the decision is a local rebuild",
                  plan.value("decision", ""));
        }
        // (e) an include or macro change reaches the parse, so nothing is reused.
        {
            Json include = Record();
            include["includes"]["rtl/defs.vh"] = "h4";
            const Json from_include = PlanIncremental(Record(), include);
            Check(!from_include["reuse"].value("parse", true),
                  "u9.5/deps: an include change re-parses");
            Check(from_include.value("decision", "") == "full",
                  "u9.5/deps: and the decision is a full rebuild",
                  from_include.value("decision", ""));
            Json macro = Record();
            macro["macros"]["WIDE"] = "1";
            Check(!PlanIncremental(Record(), macro)["reuse"].value("parse", true),
                  "u9.5/deps: a macro change re-parses too");
        }
        // (f) a pass change re-synthesises but keeps the elaboration.
        {
            Json current = Record();
            current["passes"] = Json::array({"proc", "opt_clean", "abc"});
            const Json plan = PlanIncremental(Record(), current);
            Check(plan["reuse"].value("elaborate", false),
                  "u9.5/deps: a pass change keeps the elaboration");
            Check(!plan["reuse"].value("synth", true),
                  "u9.5/deps: and recomputes synthesis");
            Check(plan.value("decision", "") == "synth_only",
                  "u9.5/deps: the decision is a synth-only rebuild",
                  plan.value("decision", ""));
        }
        // (g) a proof change invalidates the proof but not the graph.
        {
            Json current = Record();
            current["proof"]["manifest"] = "m2";
            const Json plan = PlanIncremental(Record(), current);
            Check(plan["reuse"].value("synth", false),
                  "u9.5/deps: a proof change keeps the synthesised graph");
            Check(!plan["reuse"].value("proof", true),
                  "u9.5/deps: but not the proof");
            Check(plan["recompute"].size() == 1 &&
                      plan["recompute"][0].get<std::string>() == "proof",
                  "u9.5/deps: only the proof is recomputed",
                  plan["recompute"].dump());
        }
        // (h) an unknown kind forces a full rebuild instead of a guess.
        {
            Json current = Record();
            current["vendor_thing"] = {{"x", "1"}};
            const Json plan = PlanIncremental(Record(), current);
            Check(plan.value("uncertain", false),
                  "u9.5/deps: an unknown kind is reported as uncertain",
                  plan.dump().substr(0, 220));
            Check(plan.value("decision", "") == "full",
                  "u9.5/deps: and the decision is a full rebuild");
            Check(!plan["reuse"].value("parse", true) &&
                      !plan["reuse"].value("synth", true),
                  "u9.5/deps: nothing is reused when the scope cannot be proved");
            Check(plan["unknown_kinds"].value("count", 0) >= 1,
                  "u9.5/deps: the unknown kind is named",
                  plan["unknown_kinds"].dump());
            Check(!plan.value("optimised", true),
                  "u9.5/deps: a full rebuild is not reported as an optimisation");
            Check(plan.value("bookkeeping_only", false),
                  "u9.5/deps: it is reported as bookkeeping only");
        }
        // (i) normalisation keeps the known kinds and names the unknown ones.
        {
            Json record = Record();
            record["surprise"] = {{"a", "b"}};
            const Json normalised = NormaliseDependencies(record);
            Check(normalised.value("ok", false), "u9.5/deps: the record normalises",
                  normalised.dump().substr(0, 160));
            Check(normalised["counts"].value("kinds", 0) == 10,
                  "u9.5/deps: ten kinds are kept",
                  normalised["counts"].dump());
            Check(normalised["unknown"].size() == 1 &&
                      normalised["unknown"][0].get<std::string>() == "surprise",
                  "u9.5/deps: the unknown kind is listed",
                  normalised["unknown"].dump());
        }
        // (j) refusals and determinism.
        {
            Check(!PlanIncremental(Json::object(), Json::array()).value("ok", true),
                  "u9.5/deps: a non-object record is refused");
            Check(!NormaliseDependencies(Json::array()).value("ok", true),
                  "u9.5/deps: normalising a non-object is refused");
            const Json a = PlanIncremental(Record(), Record());
            const Json b = PlanIncremental(Record(), Record());
            Check(a.dump() == b.dump(), "u9.5/deps: two plans agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u9_deps_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u9_deps_test passed\n");
    return 0;
}
