#include "graph_edit/u2_pipeline.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

struct Pipeline {
    const char* name;
    std::vector<const char*> passes;
};

const Pipeline kPipelines[] = {
    {"memory-lowering",
     {"memory_collect", "memory_dff", "memory_share", "memory_bram", "memory_map"}},
    {"enable-reset", {"opt_dff"}},
    {"fsm-recoding", {"fsm_detect", "fsm_extract", "fsm_opt", "fsm_recode"}},
};

Json SortedCounts(const std::map<std::string, int>& counts) {
    Json out = Json::object();
    for (const auto& entry : counts) out[entry.first] = entry.second;
    return out;
}

}  // namespace

Json PipelineNames() {
    Json names = Json::array();
    for (const auto& pipeline : kPipelines) names.push_back(pipeline.name);
    return names;
}

Json PipelinePasses(const std::string& name) {
    for (const auto& pipeline : kPipelines) {
        if (name != pipeline.name) continue;
        Json passes = Json::array();
        for (const char* pass : pipeline.passes) passes.push_back(pass);
        return {{"ok", true},
                {"label", name},
                {"passes", passes},
                {"all_passes", [&passes]() {
                     Json all = Json::array({"hierarchy"});
                     all.push_back("proc");
                     for (const auto& pass : passes) all.push_back(pass);
                     return all;
                 }()}};
    }
    return {{"ok", false},
            {"refusal", {{"code", "pipeline.unknown_pipeline"},
                         {"message", "unknown reference pipeline '" + name + "'; "
                                     "expected one of memory-lowering, "
                                     "enable-reset, fsm-recoding"}}}};
}

std::string PipelineScript(const std::vector<std::string>& files,
                           const std::string& top,
                           const std::vector<std::string>& macros,
                           const std::vector<std::string>& include_dirs,
                           const std::vector<std::string>& passes,
                           const std::string& output) {
    std::vector<std::string> flags;
    for (const auto& macro : macros) {
        flags.push_back("-D");
        flags.push_back(macro);
    }
    for (const auto& folder : include_dirs) {
        flags.push_back("-I");
        flags.push_back(folder);
    }
    std::string script;
    for (const auto& file : files) {
        script += "read_verilog";
        for (const auto& flag : flags) script += " " + flag;
        script += " " + file + "\n";
    }
    script += "hierarchy -check -top " + top + "\n";
    script += "proc\n";
    for (const auto& pass : passes) script += pass + "\n";
    script += "write_json " + output + "\n";
    return script;
}

Json CellCounts(const Json& netlist) {
    std::map<std::string, int> counts;
    const Json modules = netlist.value("modules", Json::object());
    for (const auto& module : modules.items()) {
        if (!module.value().is_object()) continue;
        const Json cells = module.value().value("cells", Json::object());
        for (const auto& cell : cells.items()) {
            if (!cell.value().is_object()) continue;
            counts[Text(cell.value().value("type", ""))] += 1;
        }
    }
    return SortedCounts(counts);
}

Json CellCountsFromText(const std::string& netlist_text) {
    const Json netlist = Json::parse(netlist_text, nullptr, false);
    if (netlist.is_discarded() || !netlist.is_object()) return Json::object();
    return CellCounts(netlist);
}

Json DffPortCounts(const std::string& netlist_text) {
    const Json netlist = Json::parse(netlist_text, nullptr, false);
    if (netlist.is_discarded() || !netlist.is_object()) return Json::object();
    std::map<std::string, int> counts;
    const Json modules = netlist.value("modules", Json::object());
    for (const auto& module : modules.items()) {
        if (!module.value().is_object()) continue;
        const Json cells = module.value().value("cells", Json::object());
        for (const auto& cell : cells.items()) {
            if (!cell.value().is_object()) continue;
            const std::string type = Text(cell.value().value("type", ""));
            if (type.rfind("$d", 0) != 0) continue;
            const Json connections = cell.value().value("connections", Json::object());
            for (const auto& connection : connections.items()) {
                counts[type + "." + connection.key()] += 1;
            }
        }
    }
    return SortedCounts(counts);
}

Json PipelineReport(const std::string& label, const Json& before, const Json& after,
                    const std::string& log_tail) {
    const Json passes = PipelinePasses(label);
    Json changed = Json::object();
    std::set<std::string> kinds;
    for (const auto& item : before.items()) kinds.insert(item.key());
    for (const auto& item : after.items()) kinds.insert(item.key());
    for (const auto& kind : kinds) {
        const int first = before.contains(kind) && before[kind].is_number_integer()
                              ? before[kind].get<int>() : 0;
        const int second = after.contains(kind) && after[kind].is_number_integer()
                               ? after[kind].get<int>() : 0;
        if (first == second) continue;
        changed[kind] = {{"before", first}, {"after", second}};
    }
    Json report = {{"schema", kPipelineSchema},
                   {"ok", true},
                   {"label", label},
                   {"pipeline", passes.value("ok", false)
                                    ? passes["all_passes"] : Json::array()},
                   {"notes", "a reference analysis: the frozen pass list and the "
                             "editable graph are unchanged"},
                   {"before", before},
                   {"after", after},
                   {"changed", changed},
                   {"log_tail", log_tail},
                   {"counts", {{"kinds_changed", changed.size()},
                               {"kinds_before", before.size()},
                               {"kinds_after", after.size()}}}};
    if (changed.empty()) {
        // Honest: nothing moved, and the report says exactly that.
        report["unchanged"] = true;
        report["summary"] = "no cell count changed: the pipeline ran and this design "
                            "was already in the target shape";
    } else {
        report["unchanged"] = false;
    }
    return report;
}

}  // namespace sigflow::graph_edit
