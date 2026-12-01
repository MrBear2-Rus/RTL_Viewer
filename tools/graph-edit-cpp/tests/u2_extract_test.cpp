// U5.11: extracting a selection into a component.  The preview is a document (a refusal
// included), it records which mode it was taken in, and a combinational loop inside the
// selection stops it instead of being copied.
#include <cstdio>
#include <string>

#include "graph_edit/u2_extract.h"
#include "graph_edit/u2_template.h"

using sigflow::graph_edit::CombinationalLoops;
using sigflow::graph_edit::ExtractionModes;
using sigflow::graph_edit::IsExtractionMode;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PreviewExtraction;
using sigflow::graph_edit::SaveExtraction;
using sigflow::graph_edit::ValidateFragment;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Net(const std::string& id, const std::string& name, int width = 1) {
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", width},
            {"bits", Json::array({0})}};
}

Json Conn(const std::string& owner, const std::string& pin, const std::string& direction,
          std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

Json Instance(const std::string& id, const std::string& name) {
    return {{"id", id}, {"name", name}, {"parent", "dtop"}, {"module_ref", "leaf"}};
}

// top: a -> u1 -> mid -> u2 -> y, plus a combinational loop node pair for the loop case.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
                  {"snapshot_id", "snap-1"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "py"})}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"}},
                                         {{"id", "py"}, {"name", "y"},
                                          {"parent", "dtop"}, {"direction", "output"}}})},
                  {"instances", Json::array({Instance("i1", "u1"),
                                             Instance("i2", "u2")})},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("na", "a"), Net("nmid", "mid"),
                                        Net("ny", "y")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "d", "input", {"na"}));
    graph["connections"].push_back(Conn("i1", "q", "output", {"nmid"}));
    graph["connections"].push_back(Conn("i2", "d", "input", {"nmid"}));
    graph["connections"].push_back(Conn("i2", "q", "output", {"ny"}));
    graph["connections"].push_back(Conn("py", "y", "output", {"ny"}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) the modes are declared.
        {
            const Json modes = ExtractionModes();
            Check(modes.size() == 2, "u5.11/extract: two modes", modes.dump());
            Check(IsExtractionMode("frozen-config") &&
                      IsExtractionMode("reference-definition"),
                  "u5.11/extract: both modes are accepted");
            Check(!IsExtractionMode("guess"), "u5.11/extract: an undeclared mode is not");
        }
        // (b) a two-instance selection previews with ports, nets and objects.
        {
            const Json graph = Graph();
            const Json preview = PreviewExtraction(graph, "top", {"u1", "u2"},
                                                   "frozen-config", "adder_pair");
            Check(preview.value("status", "") == "preview",
                  "u5.11/extract: the preview is produced", preview.dump().substr(0, 200));
            Check(preview["ports"].size() == 2,
                  "u5.11/extract: one input and one output port",
                  preview["ports"].dump());
            Check(preview["internal_nets"].size() == 1,
                  "u5.11/extract: the internal net is recorded",
                  preview["internal_nets"].dump());
            Check(preview["objects"].size() == 2,
                  "u5.11/extract: both members are objects",
                  preview["objects"].dump());
            Check(preview["source"].value("mode", "") == "frozen-config",
                  "u5.11/extract: the mode is recorded in the source block");
            Check(preview.value("preview_only", false),
                  "u5.11/extract: the document says it is a preview");
            bool span_note = false;
            for (const auto& item : preview["diagnostics"]) {
                if (item.value("code", "") == "extract.no_source_spans") span_note = true;
            }
            Check(span_note,
                  "u5.11/extract: the diagnostics say no source span is recorded",
                  preview["diagnostics"].dump().substr(0, 200));
            // The preview must satisfy the library's own validator.
            const Json validation = ValidateFragment(preview);
            Check(validation.value("ok", false),
                  "u5.11/extract: the preview passes the library validator",
                  validation["problems"].dump().substr(0, 240));
        }
        // (c) saving the preview produces a template entry with extracted provenance.
        {
            const Json graph = Graph();
            const Json preview = PreviewExtraction(graph, "top", {"u1", "u2"},
                                                   "reference-definition", "pair");
            const Json saved = SaveExtraction(preview, "pair", 1);
            Check(saved.value("ok", false), "u5.11/extract: the preview saves",
                  saved.dump().substr(0, 200));
            const Json entry = saved["entry"];
            Check(entry.value("kind", "") == "extracted-fragment",
                  "u5.11/extract: the entry is an extracted fragment");
            Check(entry["provenance"].value("kind", "") == "extracted" ||
                      entry["provenance"].value("source_mode", "") ==
                          "reference-definition",
                  "u5.11/extract: the provenance records the mode",
                  entry["provenance"].dump().substr(0, 200));
            Check(entry["provenance"].value("source_mode", "") == "reference-definition",
                  "u5.11/extract: the mode reaches the provenance");
            Check(entry["established"].size() == 1 &&
                      entry["established"][0].get<std::string>() == "library_persistence",
                  "u5.11/extract: saving establishes persistence only");
        }
        // (d) an undeclared mode is a refused document, not an exception.
        {
            const Json preview = PreviewExtraction(Graph(), "top", {"u1"}, "guess", "x");
            Check(preview.value("status", "") == "refused",
                  "u5.11/extract: an undeclared mode is refused");
            Check(preview["refusal"].value("code", "") == "extract.unknown_mode",
                  "u5.11/extract: the refusal names the mode",
                  preview["refusal"].dump());
            Check(!SaveExtraction(preview, "x").value("ok", true),
                  "u5.11/extract: a refused document cannot be saved");
        }
        // (e) a cell selection is a refused document with its reason.
        {
            Json graph = Graph();
            graph["cells"].push_back({{"id", "k1"}, {"name", "$and"}, {"parent", "dtop"},
                                      {"cell_type", "$and"}, {"pins", Json::array()}});
            const Json preview = PreviewExtraction(graph, "top", {"u1", "$and"},
                                                   "frozen-config", "bad");
            Check(preview.value("status", "") == "refused",
                  "u5.11/extract: a cell selection is refused");
            Check(preview["refusal"].value("code", "") == "fragment.cell_unsupported",
                  "u5.11/extract: the reason is the cell boundary rule",
                  preview["refusal"].dump());
            Check(preview["diagnostics"].size() >= 1,
                  "u5.11/extract: the refusal is also a diagnostic");
        }
        // (f) a combinational loop inside the selection stops the extraction.
        {
            Json graph = Graph();
            graph["cells"].push_back({{"id", "k1"}, {"name", "$and1"}, {"parent", "dtop"},
                                      {"cell_type", "$and"}, {"pins", Json::array()}});
            graph["instances"].push_back({{"id", "i3"}, {"name", "u3"},
                                          {"parent", "dtop"}, {"module_ref", "leaf"}});
            // u3 -> loopnet -> u1 (both selected) forms a loop with the internal mid.
            graph["nets"].push_back(Net("nloop", "loop"));
            graph["connections"].push_back(Conn("u3", "q", "output", {"nloop"}));
            graph["connections"].push_back(Conn("u1", "e", "input", {"nloop"}));
            graph["connections"].push_back(Conn("u3", "d", "input", {"nmid"}));
            const Json loops = CombinationalLoops(graph, "top", {"u1", "u3"});
            Check(loops.value("ok", false), "u5.11/extract: the loop check runs",
                  loops.dump().substr(0, 200));
            Check(loops["cycles"].size() >= 1,
                  "u5.11/extract: the cycle is found", loops["cycles"].dump());
            const Json preview = PreviewExtraction(graph, "top", {"u1", "u3"},
                                                   "frozen-config", "loopy");
            Check(preview.value("status", "") == "refused" &&
                      preview["refusal"].value("code", "") ==
                          "extract.combinational_loop",
                  "u5.11/extract: a looping selection is refused",
                  preview["refusal"].dump());
        }
        // (g) a selection that is fine has an empty loop check.
        {
            const Json preview = PreviewExtraction(Graph(), "top", {"u1", "u2"},
                                                   "frozen-config", "clean");
            Check(preview["loop_check"]["cycles"].size() == 0,
                  "u5.11/extract: a clean selection has no cycle",
                  preview["loop_check"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_extract_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_extract_test passed\n");
    return 0;
}
