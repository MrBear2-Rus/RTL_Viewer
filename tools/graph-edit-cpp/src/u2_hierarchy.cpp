#include "graph_edit/u2_hierarchy.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/project.h"
#include "graph_edit/u2_pipeline.h"
#include "graph_edit/u2_provenance.h"
#include "graph_edit/u2_reference.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kHierarchySchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

// The generic RTL cells this product knows how to reason about.
const std::set<std::string>& EditableCells() {
    static const std::set<std::string> cells = {
        "$and",    "$or",     "$not",    "$xor",   "$xnor",  "$mux",   "$pmux",
        "$dff",    "$dffe",   "$adff",   "$adffe", "$sdff",  "$sdffe", "$dlatch",
        "$sr",     "$logic_and", "$logic_or", "$logic_not", "$eq", "$ne", "$lt",
        "$le",     "$gt",     "$ge",     "$add",   "$sub",   "$mul",   "$div",
        "$mod",    "$shl",    "$shr",    "$sshl",  "$sshr",  "$pos",   "$neg",
        "$reduce_and", "$reduce_or", "$reduce_xor", "$reduce_bool",
        "$concat", "$slice",  "$tribuf", "$buf"};
    return cells;
}

// Generic cells whose lowering is allowed but which are not edited bit by bit.
const std::set<std::string>& GenericCells() {
    static const std::set<std::string> cells = {
        "$logic_*", "$memrd", "$memwr_v2", "$mem_v2", "$meminit_v2", "$mem",
        "$scopeinfo", "$print", "$assert", "$assume", "$cover", "$check"};
    return cells;
}

}  // namespace

std::string ClassOf(const std::string& cell_type) {
    if (EditableCells().count(cell_type)) return "editable";
    // A `$`-prefixed cell is an abstract RTL cell: known to the tool, not to us.
    if (!cell_type.empty() && cell_type.front() == '$') {
        if (GenericCells().count(cell_type)) return "generic";
        if (cell_type.rfind("$mem", 0) == 0) return "generic";
        if (cell_type.rfind("$_", 0) == 0) return "opaque";   // techmap primitives
        return "opaque";
    }
    // Anything without the `$` prefix is a library cell or a primitive: no semantic
    // model here, so it is opaque by definition.
    return "opaque";
}

Json HierarchyState(const Json& graph) {
    Json definitions = Json::array();
    int instances_total = 0;
    int modules = 0;
    for (const auto& def : graph.value("defs", Json::array())) {
        if (!def.is_object()) continue;
        ++modules;
        const std::string id = def.value("id", "");
        int instances = 0;
        std::set<std::string> modules_used;
        for (const auto& instance : graph.value("instances", Json::array())) {
            if (!instance.is_object()) continue;
            if (instance.value("parent", "") != id) continue;
            ++instances;
            modules_used.insert(instance.value("module_ref", ""));
        }
        instances_total += instances;
        Json used = Json::array();
        for (const auto& name : modules_used) used.push_back(name);
        definitions.push_back({{"id", id},
                               {"name", def.value("name", "")},
                               {"instances", instances},
                               {"modules_used", used},
                               {"preserved", instances > 0}});
    }
    return {{"schema", kHierarchySchema},
            {"ok", true},
            {"definitions", definitions},
            {"counts", {{"definitions", modules}, {"instances", instances_total}}},
            {"state", instances_total > 0 ? "preserved" : "flattened"},
            {"note", instances_total > 0
                         ? "the frozen pass list keeps the instance hierarchy, so an "
                           "edit can name an instance and a definition"
                         : "this graph has no instance left: it is already flattened, "
                           "so a definition-level edit has nowhere to attach"}};
}

Json RunFlatten(const std::string& config_path) {
    // `flatten` without a top flattens every module, including the one being
    // flattened into, and the design comes back empty.  The top has to be named.
    ProjectSnapshot snapshot;
    std::string error;
    if (!FreezeProject(config_path, &snapshot, &error)) {
        return Refusal("hierarchy.freeze_failed",
                       "the project could not be frozen: " + error);
    }
    // `flatten` in this Yosys takes a *selection*, not `-top`, and without
    // `-noscopeinfo` it inserts `$scopeinfo` cells the projection does not model.
    const std::string pass =
        snapshot.top.empty() ? std::string("flatten -noscopeinfo")
                             : "flatten -noscopeinfo " + snapshot.top + "/*";
    const Json report = RunExtraPasses(config_path, {pass}, "flatten");
    if (!report.value("ok", false)) return report;
    Json result = report;
    result["label"] = "flatten";
    result["hierarchy_after"] = HierarchyState(report.value("graph", Json::object()));
    result["notes"] = "flatten merges every instance into its parent: after it the graph "
                      "has no instance to attach a definition-level edit to, and the "
                      "product must say so instead of offering one";
    return result;
}

Json CheckEditable(const Json& graph, const std::string& cell_id) {
    for (const auto& cell : graph.value("cells", Json::array())) {
        if (!cell.is_object()) continue;
        if (cell.value("id", "") != cell_id) continue;
        const std::string type = cell.value("cell_type", "");
        const std::string cell_class = ClassOf(type);
        if (cell_class == "opaque") {
            return Refusal("hierarchy.opaque_cell",
                           "cell " + cell.value("name", cell_id) + " is " + type +
                               ", a cell with no semantic model here: it can be shown, "
                               "moved and counted, but not edited internally. A "
                               "precise edit inside it would be a fiction");
        }
        return {{"schema", kHierarchySchema},
                {"ok", true},
                {"cell", cell_id},
                {"type", type},
                {"class", cell_class},
                {"editable", true}};
    }
    return Refusal("hierarchy.unknown_cell", "no cell with id " + cell_id);
}

Json ClassifyCells(const Json& graph) {
    Json cells = Json::array();
    Json counts = {{"editable", 0}, {"generic", 0}, {"opaque", 0}};
    for (const auto& cell : graph.value("cells", Json::array())) {
        if (!cell.is_object()) continue;
        const std::string type = cell.value("cell_type", "");
        const std::string cell_class = ClassOf(type);
        counts[cell_class] = counts.value(cell_class, 0) + 1;
        cells.push_back({{"id", cell.value("id", "")},
                         {"name", cell.value("name", "")},
                         {"type", type},
                         {"class", cell_class}});
    }
    return {{"schema", kHierarchySchema},
            {"ok", true},
            {"cells", cells},
            {"counts", counts},
            {"techmap_support", ClassifyPass("techmap").support},
            {"note", "techmap-derived and unknown primitives stay opaque; the product "
                     "does not claim precise internal editing for them"}};
}

}  // namespace sigflow::graph_edit
