// Provenance classification: what the product instruments, what it refuses to claim,
// and the metrics it quotes.
#include <cstdio>
#include <string>

#include "graph_edit/u2_provenance.h"

using sigflow::graph_edit::ClassifyPass;
using sigflow::graph_edit::InstrumentedPassFamilies;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PassFamily;
using sigflow::graph_edit::ProvenanceMetrics;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

}  // namespace

int main() {
    try {
        // (a) the family is the first identifier of the command.
        {
            Check(PassFamily("opt_clean -purge") == "opt_clean",
                  "u4.2/prov: the family is the first identifier",
                  PassFamily("opt_clean -purge"));
            Check(PassFamily("  hierarchy -check -top m") == "hierarchy",
                  "u4.2/prov: leading spaces and flags are skipped");
            Check(PassFamily("") == "", "u4.2/prov: an empty command has no family");
            Check(PassFamily("-flatten") == "flatten",
                  "u4.2/prov: a dash is skipped before the identifier");
        }
        // (b) instrumented families carry their declared event.
        {
            const auto proc = ClassifyPass("proc");
            Check(proc.support == "instrumented" && proc.event == "lowered",
                  "u4.2/prov: proc is instrumented and lowers",
                  proc.support + "/" + proc.event);
            const auto clean = ClassifyPass("opt_clean");
            Check(clean.support == "instrumented" && clean.event == "eliminate",
                  "u4.2/prov: opt_clean is instrumented and eliminates");
            const auto merge = ClassifyPass("opt_merge");
            Check(merge.event == "merged", "u4.2/prov: opt_merge merges");
            const auto opt = ClassifyPass("opt -fast");
            Check(opt.family == "opt" && opt.event == "merged",
                  "u4.2/prov: the opt family merges");
        }
        // (c) families outside the declared matrix are unsupported, not unknown.
        {
            const auto flatten = ClassifyPass("flatten");
            Check(flatten.support == "unsupported" && flatten.event == "unknown",
                  "u4.2/prov: flatten is unsupported with a reason",
                  flatten.note);
            Check(flatten.note.find("hierarchy") != std::string::npos,
                  "u4.2/prov: the flatten reason names the hierarchy requirement");
            const auto techmap = ClassifyPass("techmap -map x.v");
            Check(techmap.support == "unsupported",
                  "u4.2/prov: techmap is unsupported");
        }
        // (d) an unknown family is unknown and says so, never promoted to an event.
        {
            const auto abc = ClassifyPass("abc -g AND");
            Check(abc.support == "unknown" && abc.event == "unknown",
                  "u4.2/prov: an unknown family stays unknown",
                  abc.support + "/" + abc.event);
            Check(abc.note.find("never guessed") != std::string::npos,
                  "u4.2/prov: the unknown note says why it is not guessed",
                  abc.note);
            Check(abc.family == "abc", "u4.2/prov: the unknown family is named");
        }
        // (e) the instrumented list is the declared one.
        {
            const Json families = InstrumentedPassFamilies();
            Check(families.size() == 6, "u4.2/prov: six families are instrumented",
                  families.dump());
            bool has_proc = false;
            for (const auto& item : families) {
                if (item.get<std::string>() == "proc") has_proc = true;
            }
            Check(has_proc, "u4.2/prov: proc is in the instrumented list");
        }
        // (f) metrics count kinds, grades and span coverage.
        {
            Json objects = Json::array();
            objects.push_back({{"kind", "def"}, {"grade", "declared"}, {"span_count", 1}});
            objects.push_back({{"kind", "port"}, {"grade", "declared"}, {"span_count", 1}});
            objects.push_back({{"kind", "cell"}, {"grade", "located"}, {"span_count", 2}});
            objects.push_back({{"kind", "cell"}, {"grade", "unknown"}, {"span_count", 0}});
            const Json metrics = ProvenanceMetrics(objects);
            Check(metrics["objects"].value("cell", 0) == 2,
                  "u4.2/prov: cells are counted by kind", metrics["objects"].dump());
            Check(metrics["object_grades"].value("declared", 0) == 2,
                  "u4.2/prov: grades are counted", metrics["object_grades"].dump());
            Check(metrics["cells"].value("total", 0) == 4 &&
                      metrics["cells"].value("with_span", 0) == 3 &&
                      metrics["cells"].value("single_site", 0) == 2 &&
                      metrics["cells"].value("multi_site", 0) == 1,
                  "u4.2/prov: span coverage is counted", metrics["cells"].dump());
            Check(metrics["declarations"].value("total", 0) == 2 &&
                      metrics["declarations"].value("declared", 0) == 2,
                  "u4.2/prov: declarations are counted", metrics["declarations"].dump());
            const double coverage = metrics["cells"].value("span_coverage", 0.0);
            Check(coverage > 0.74 && coverage < 0.76,
                  "u4.2/prov: the coverage ratio is reported",
                  std::to_string(coverage));
        }
        // (g) an empty document reports zeros, not a division error.
        {
            const Json metrics = ProvenanceMetrics(Json::array());
            Check(metrics["cells"].value("total", -1) == 0 &&
                      metrics["cells"].value("span_coverage", -1.0) == 0.0,
                  "u4.2/prov: an empty document reports zero, not NaN",
                  metrics["cells"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_provenance_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_provenance_test passed\n");
    return 0;
}
