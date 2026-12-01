#include "graph_edit/u2_extract.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_fragment.h"
#include "graph_edit/u2_template.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Diagnostic(const std::string& code, const std::string& message,
                const std::string& severity = "info") {
    return {{"code", code}, {"message", message}, {"severity", severity}};
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

std::string NetName(const Json& graph, const std::string& net_id) {
    for (const auto& net : graph.value("nets", Json::array())) {
        if (!net.is_object()) continue;
        if (net.value("id", "") == net_id) return net.value("name", net_id);
    }
    return net_id;
}

int NetWidth(const Json& graph, const std::string& net_id) {
    for (const auto& net : graph.value("nets", Json::array())) {
        if (!net.is_object()) continue;
        if (net.value("id", "") == net_id) return net.value("width", 1);
    }
    return 1;
}

std::vector<std::string> NetsOf(const Json& connection) {
    std::vector<std::string> nets;
    if (!connection.is_object()) return nets;
    for (const char* key : {"net_ids", "bits"}) {
        const auto found = connection.find(key);
        if (found == connection.end() || !found->is_array()) continue;
        for (const auto& item : *found) nets.push_back(Text(item));
        if (!nets.empty()) break;
    }
    return nets;
}

}  // namespace

Json ExtractionModes() { return Json::array({"frozen-config", "reference-definition"}); }

bool IsExtractionMode(const std::string& mode) {
    return mode == "frozen-config" || mode == "reference-definition";
}

Json CombinationalLoops(const Json& graph, const std::string& definition,
                        const std::vector<std::string>& selection) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return {{"ok", false},
                {"refusal", {{"code", "extract.unknown_definition"},
                             {"message", "no definition named " + definition}}}};
    }
    const std::string def_id = def->value("id", "");
    std::set<std::string> selected;
    for (const auto& name : selection) {
        for (const char* table : {"instances", "cells"}) {
            for (const auto& item : graph.value(table, Json::array())) {
                if (!item.is_object()) continue;
                if (item.value("parent", "") != def_id) continue;
                if (item.value("name", "") != name && item.value("id", "") != name) continue;
                selected.insert(item.value("id", ""));
            }
        }
    }
    // Edges between selected owners, derived from shared nets: a driver inside the
    // selection feeding a loader inside the selection is an internal edge.
    // Owners are named by id in the document, but a caller may pass names; both resolve.
    std::map<std::string, std::string> id_of;
    for (const char* table : {"instances", "cells"}) {
        for (const auto& item : graph.value(table, Json::array())) {
            if (!item.is_object()) continue;
            if (item.value("parent", "") != def_id) continue;
            const std::string id = item.value("id", "");
            id_of[id] = id;
            if (!item.value("name", "").empty()) id_of[item.value("name", "")] = id;
        }
    }
    std::map<std::string, std::vector<std::string>> outgoing;   // owner -> owners
    std::map<std::string, std::vector<std::string>> drivers;    // net -> owners
    std::map<std::string, std::vector<std::string>> loaders;    // net -> owners
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (!conn.is_object()) continue;
        if (conn.value("parent", "") != def_id) continue;
        const auto resolved = id_of.find(conn.value("owner", ""));
        if (resolved == id_of.end()) continue;
        const std::string owner = resolved->second;
        if (!selected.count(owner)) continue;
        for (const auto& net : NetsOf(conn)) {
            if (conn.value("direction", "") == "output") drivers[net].push_back(owner);
            else loaders[net].push_back(owner);
        }
    }
    for (const auto& entry : drivers) {
        const auto found = loaders.find(entry.first);
        if (found == loaders.end()) continue;
        for (const auto& source : entry.second) {
            for (const auto& target : found->second) {
                if (source == target) continue;
                outgoing[source].push_back(target);
            }
        }
    }
    // A cycle among the internal edges is a combinational loop.
    std::vector<Json> cycles;
    std::set<std::string> done;
    std::set<std::string> stack;
    std::function<void(const std::string&, std::vector<std::string>&)> walk =
        [&](const std::string& node, std::vector<std::string>& path) {
            if (stack.count(node)) {
                const auto at = std::find(path.begin(), path.end(), node);
                Json cycle = Json::array();
                for (auto it = at; it != path.end(); ++it) cycle.push_back(*it);
                cycles.push_back({{"owners", cycle}});
                return;
            }
            if (done.count(node)) return;
            stack.insert(node);
            path.push_back(node);
            const auto next = outgoing.find(node);
            if (next != outgoing.end()) {
                for (const auto& target : next->second) walk(target, path);
            }
            path.pop_back();
            stack.erase(node);
            done.insert(node);
        };
    for (const auto& node : selected) {
        std::vector<std::string> path;
        walk(node, path);
    }
    return {{"ok", true}, {"cycles", cycles},
            {"counts", {{"cycles", cycles.size()}}}};
}

Json PreviewExtraction(const Json& graph, const std::string& definition,
                       const std::vector<std::string>& selection,
                       const std::string& mode, const std::string& name) {
    Json diagnostics = Json::array();
    if (!IsExtractionMode(mode)) {
        return {{"schema", kExtractSchema},
                {"name", name},
                {"status", "refused"},
                {"refusal", {{"code", "extract.unknown_mode"},
                             {"message", "'" + mode + "' is not a declared mode; use "
                                         "one of frozen-config, reference-definition"}}},
                {"diagnostics", Json::array({Diagnostic("extract.unknown_mode",
                                                        "the mode was not declared",
                                                        "error")})},
                {"preview_only", true}};
    }
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return {{"schema", kExtractSchema},
                {"name", name},
                {"status", "refused"},
                {"refusal", {{"code", "extract.unknown_definition"},
                             {"message", "no definition named " + definition}}},
                {"diagnostics", Json::array({Diagnostic("extract.unknown_definition",
                                                        "the definition is missing",
                                                        "error")})},
                {"preview_only", true}};
    }
    // The boundary first: a refusal there is the refusal of the whole extraction.
    const Json boundary = ExtractFragmentBoundary(graph, definition, selection);
    if (!boundary.value("ok", false)) {
        Json refusal = boundary.value("refusal", Json::object());
        return {{"schema", kExtractSchema},
                {"name", name},
                {"status", "refused"},
                {"source", {{"schema", "sigflow.ir/fragment-source/1"},
                            {"mode", mode},
                            {"snapshot_id", graph.value("snapshot_id", "")},
                            {"graph_version", graph.value("version", "")},
                            {"definition_name", def->value("name", "")}}},
                {"refusal", refusal},
                {"diagnostics", Json::array({Diagnostic(refusal.value("code", ""),
                                                        refusal.value("message", ""),
                                                        "error")})},
                {"preview_only", true}};
    }
    // A combinational loop inside the selection refuses the extraction: copying it
    // would copy an invalid design and call it a component.
    const Json loops = CombinationalLoops(graph, definition, selection);
    const Json cycles = loops.value("cycles", Json::array());
    if (!cycles.empty()) {
        return {{"schema", kExtractSchema},
                {"name", name},
                {"status", "refused"},
                {"source", {{"schema", "sigflow.ir/fragment-source/1"},
                            {"mode", mode},
                            {"graph_version", graph.value("version", "")},
                            {"definition_name", def->value("name", "")}}},
                {"loop_check", {{"cycles", cycles}}},
                {"refusal", {{"code", "extract.combinational_loop"},
                             {"message", "the selection contains a combinational loop, "
                                         "so it cannot become a component"}}},
                {"diagnostics", Json::array({Diagnostic(
                     "extract.combinational_loop",
                     std::to_string(cycles.size()) +
                         " combinational cycle(s) inside the selection",
                     "error")})},
                {"preview_only", true}};
    }

    // Ports: one per boundary net, with its width.
    Json ports = Json::array();
    for (const auto& item : boundary["boundary_inputs"]) {
        ports.push_back({{"schema", "sigflow.ir/fragment-port/1"},
                         {"name", item.value("net", "")},
                         {"direction", "input"},
                         {"width", NetWidth(graph, item.value("id", ""))},
                         {"bits", Json::array({item.value("id", "")})}});
    }
    for (const auto& item : boundary["boundary_outputs"]) {
        ports.push_back({{"schema", "sigflow.ir/fragment-port/1"},
                         {"name", item.value("net", "")},
                         {"direction", "output"},
                         {"width", NetWidth(graph, item.value("id", ""))},
                         {"bits", Json::array({item.value("id", "")})}});
    }
    Json nets = Json::array();
    Json internal_nets = Json::array();
    for (const auto& item : boundary["internal"]) {
        const std::string name = item.value("net", "");
        nets.push_back({{"name", name},
                        {"width", NetWidth(graph, item.value("id", ""))},
                        {"bits", Json::array({item.value("id", "")})}});
        internal_nets.push_back(name);
    }
    Json objects = Json::array();
    for (const auto& member : boundary["members"]) {
        objects.push_back({{"kind", member.value("kind", "")},
                           {"name", member.value("name", "")},
                           {"type", member.value("type", "")},
                           {"id", member.value("id", "")}});
    }
    if (!boundary["undriven"].empty()) {
        diagnostics.push_back(Diagnostic(
            "extract.undriven_boundary",
            std::to_string(boundary["undriven"].size()) +
                " boundary net(s) have no driver: the template records them as inputs "
                "without a source",
            "warning"));
    }
    if (!boundary["unknown"].empty()) {
        diagnostics.push_back(Diagnostic(
            "extract.unclassified_net",
            std::to_string(boundary["unknown"].size()) +
                " net(s) could not be classified; the preview keeps them out of the "
                "port list instead of guessing a direction",
            "warning"));
    }
    diagnostics.push_back(Diagnostic(
        "extract.no_source_spans",
        "objects come from the optimized graph: the template records no source span "
        "for them, because extraction is not a source mapping",
        "info"));

    return {{"schema", kExtractSchema},
            {"name", name},
            {"status", "preview"},
            {"refusal", nullptr},
            {"source", {{"schema", "sigflow.ir/fragment-source/1"},
                        {"mode", mode},
                        {"snapshot_id", graph.value("snapshot_id", "")},
                        {"graph_version", graph.value("version", "")},
                        {"definition_id", def->value("id", "")},
                        {"definition_name", def->value("name", "")},
                        {"definition_source_grade", "declared"}}},
            {"definition", {{"id", def->value("id", "")},
                            {"name", def->value("name", "")}}},
            {"selection", boundary["members"]},
            {"ports", ports},
            {"nets", nets},
            {"internal_nets", internal_nets},
            {"constants", Json::array()},
            {"objects", objects},
            {"loop_check", {{"cycles", Json::array()}}},
            {"diagnostics", diagnostics},
            {"capabilities", {{"library_persistence", true},
                              {"semantics", false},
                              {"emission", false},
                              {"proof", false}}},
            {"limits", Json::array({"the boundary is derived from the optimized graph, "
                                    "not from source text",
                                    "no source spans are recorded for extracted objects",
                                    "saving this preview establishes persistence only"})},
            {"preview_only", true},
            {"counts", boundary["counts"]},
            {"mode", mode}};
}

Json SaveExtraction(const Json& preview, const std::string& name, int version) {
    if (!preview.is_object()) {
        return {{"ok", false},
                {"refusal", {{"code", "extract.invalid_preview"},
                             {"message", "the preview is not an object"}}}};
    }
    if (preview.value("status", "") != "preview") {
        return {{"ok", false},
                {"refusal", {{"code", "extract.refused_preview"},
                             {"message", "only a preview with status 'preview' can be "
                                         "saved; a refused extraction is not a component"}}}};
    }
    // The library validates the document itself; a preview that does not pass is not
    // saved with a warning, it is refused.
    const Json validation = ValidateFragment(preview);
    if (!validation.value("ok", false)) {
        return {{"ok", false},
                {"refusal", {{"code", "extract.invalid_preview"},
                             {"message", "the preview does not validate"},
                             {"problems", validation["problems"]}}}};
    }
    return BuildEntry(preview, name, version);
}

}  // namespace sigflow::graph_edit
