// U3.4: hierarchy and technology mapping.  The hierarchy is preserved by the frozen
// list, `flatten` is explicit, and a mapped cell is opaque rather than "precisely
// editable".
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_hierarchy.h"

using sigflow::graph_edit::CheckEditable;
using sigflow::graph_edit::ClassifyCells;
using sigflow::graph_edit::ClassOf;
using sigflow::graph_edit::HierarchyState;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::RunFlatten;

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

bool Write(const fs::path& path, const std::string& text) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << text;
    return static_cast<bool>(output);
}

// A design with a real hierarchy: top instantiates two leaves, each with a gate.
const char* kDesign = R"verilog(module leaf(input a, input b, output y);
  assign y = a & b;
endmodule

module top(input a, input b, output y0, output y1);
  leaf u0 (.a(a), .b(b), .y(y0));
  leaf u1 (.a(a), .b(b), .y(y1));
endmodule
)verilog";

const char* kConfig = R"json({
  "schema": "sigflow.sgraph-project/1",
  "files": ["rtl/design.v"],
  "top": "top",
  "language": "verilog-2005",
  "device": "generic",
  "libraries": ["builtin:yosys"],
  "primitives": ["builtin:generic"],
  "includes": [],
  "defines": [],
  "params": {},
  "synth": {"id": "hier-proc-optclean"}
})json";

Json Cell(const std::string& id, const std::string& name, const std::string& type) {
    return {{"id", id}, {"name", name}, {"parent", "dtop"}, {"cell_type", type}};
}

Json GraphWith(const Json& cells) {
    return {{"schema", "sigflow.sgraph/1"},
            {"top", "dtop"},
            {"defs", Json::array({{{"id", "dtop"}, {"name", "top"}}})},
            {"instances", Json::array()},
            {"cells", cells},
            {"nets", Json::array()},
            {"connections", Json::array()}};
}

}  // namespace

int main() {
    try {
        // (a) the class table: known RTL cells are editable, mapped cells are opaque.
        {
            Check(ClassOf("$and") == "editable", "u3.4/hier: $and is editable");
            Check(ClassOf("$mux") == "editable", "u3.4/hier: $mux is editable");
            Check(ClassOf("$dffe") == "editable", "u3.4/hier: $dffe is editable");
            Check(ClassOf("$memrd") == "generic",
                  "u3.4/hier: a memory port cell is generic, not opaque");
            Check(ClassOf("$_AND_") == "opaque",
                  "u3.4/hier: a techmap primitive is opaque");
            Check(ClassOf("AND2X1") == "opaque",
                  "u3.4/hier: a library cell is opaque");
            Check(ClassOf("$sprocket") == "opaque",
                  "u3.4/hier: an unknown $cell is opaque, not assumed editable");
        }
        // (b) editing inside an opaque cell is refused with the reason.
        {
            const Json graph = GraphWith(Json::array({Cell("c1", "$and$1", "$and"),
                                                   Cell("c2", "$_AND_", "$_AND_")}));
            const Json ok = CheckEditable(graph, "c1");
            Check(ok.value("ok", false) && ok.value("editable", false),
                  "u3.4/hier: an editable cell may be edited", ok.dump());
            const Json refused = CheckEditable(graph, "c2");
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", "") == "hierarchy.opaque_cell",
                  "u3.4/hier: an opaque cell refuses internal editing",
                  refused["refusal"].dump());
            Check(refused["refusal"].value("message", "").find("fiction") !=
                      std::string::npos,
                  "u3.4/hier: the refusal says a precise edit would be a fiction",
                  refused["refusal"].value("message", ""));
            Check(!CheckEditable(graph, "ghost").value("ok", true),
                  "u3.4/hier: an unknown cell id is refused");
        }
        // (c) the classification counts and the techmap support are reported together.
        {
            Json graph = GraphWith(Json::array({Cell("c1", "$and$1", "$and"),
                                                 Cell("c2", "$_AND_", "$_AND_"),
                                                 Cell("c3", "AND2X1", "AND2X1"),
                                                 Cell("c4", "$dff$1", "$dff")}));
            const Json classified = ClassifyCells(graph);
            Check(classified.value("ok", false), "u3.4/hier: classification runs");
            Check(classified["counts"].value("editable", 0) == 2 &&
                      classified["counts"].value("opaque", 0) == 2,
                  "u3.4/hier: two editable and two opaque cells",
                  classified["counts"].dump());
            Check(classified.value("techmap_support", "") == "unsupported",
                  "u3.4/hier: techmap is reported unsupported, matching the opaque rule",
                  classified.value("techmap_support", ""));
            Check(classified.value("note", "").find("opaque") != std::string::npos,
                  "u3.4/hier: the note says the product does not claim those edits");
        }
        // (d) a real design keeps its hierarchy, and the state says so.
        {
            const fs::path root = fs::temp_directory_path() / "sigflow-u2-hierarchy";
            std::error_code ec;
            fs::remove_all(root, ec);
            Check(Write(root / "rtl/design.v", kDesign) &&
                      Write(root / "design.json", kConfig),
                  "u3.4/hier: the hierarchical project is written");
            const std::string config = (root / "design.json").string();
            // The frozen elaboration is what the editor holds.
            const Json flattened = RunFlatten(config);
            Check(flattened.value("ok", false), "u3.4/hier: flatten runs",
                  flattened.value("refusal", Json::object()).dump());
            Check(flattened.value("label", "") == "flatten",
                  "u3.4/hier: the report names the transform");
            const Json after = flattened.value("hierarchy_after", Json::object());
            Check(after.value("state", "") == "flattened",
                  "u3.4/hier: after flatten the graph has no instance",
                  after.dump().substr(0, 200));
            Check(after["counts"].value("instances", -1) == 0,
                  "u3.4/hier: the instance count is zero after flatten",
                  after["counts"].dump());
            Check(flattened.value("notes", "").find("no instance") != std::string::npos,
                  "u3.4/hier: the report says a definition edit has nowhere to attach");
            // The gates survive: flatten merges modules, it does not delete logic.
            const Json graph = flattened.value("graph", Json::object());
            const Json classified = ClassifyCells(graph);
            // Report what the graph actually holds, so a wrong expectation is visible
            // instead of hidden in a bare count.
            const std::string shape =
                "cells=" + std::to_string(graph.value("cells", Json::array()).size()) +
                " instances=" +
                std::to_string(graph.value("instances", Json::array()).size()) +
                " defs=" + std::to_string(graph.value("defs", Json::array()).size()) +
                " classes=" + classified["counts"].dump();
            Check(classified["counts"].value("editable", 0) +
                      classified["counts"].value("generic", 0) +
                      classified["counts"].value("opaque", 0) >=
                  1,
                  "u3.4/hier: the flattened graph still holds logic (" + shape + ")");
        }
        // (e) the hierarchy state of a graph without instances is "flattened".
        {
            const Json graph = GraphWith(Json::array({Cell("c1", "$and$1", "$and")}));
            const Json state = HierarchyState(graph);
            Check(state.value("state", "") == "flattened",
                  "u3.4/hier: a graph without instances is flattened");
            Json with_instance = graph;
            with_instance["instances"].push_back({{"id", "i1"}, {"name", "u0"},
                                                  {"parent", "dtop"},
                                                  {"module_ref", "leaf"}});
            with_instance["defs"].push_back({{"id", "dleaf"}, {"name", "leaf"}});
            const Json preserved = HierarchyState(with_instance);
            Check(preserved.value("state", "") == "preserved" &&
                      preserved["counts"].value("instances", 0) == 1,
                  "u3.4/hier: one instance means the hierarchy is preserved",
                  preserved.dump().substr(0, 200));
            Check(preserved["definitions"][0].value("modules_used", Json::array())
                      .size() == 1,
                  "u3.4/hier: the definition reports which modules it uses");
        }
        // (f) a missing project is refused.
        {
            const fs::path root = fs::temp_directory_path() / "sigflow-u2-hierarchy";
            const Json report = RunFlatten((root / "absent.json").string());
            Check(!report.value("ok", true),
                  "u3.4/hier: a missing project is refused",
                  report.value("refusal", Json::object()).dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_hierarchy_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_hierarchy_test passed\n");
    return 0;
}
