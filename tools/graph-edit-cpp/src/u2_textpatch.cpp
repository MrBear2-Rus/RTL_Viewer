#include "graph_edit/u2_textpatch.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_source.h"

namespace sigflow::graph_edit {
namespace {

const Json* FindByIdOrName(const Json& table, const std::string& key) {
    if (!table.is_array()) return nullptr;
    for (const auto& item : table) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"ok", false}, {"refusal", {{"code", code}, {"message", message}}}};
}

}  // namespace

Json VisibleNetExpression(const Json& graph, const std::string& owner,
                          const std::string& pin) {
    const Json instances = graph.value("instances", Json::array());
    const Json ports = graph.value("ports", Json::array());
    const Json* holder = FindByIdOrName(instances, owner);
    if (holder == nullptr) holder = FindByIdOrName(ports, owner);
    if (holder == nullptr) {
        return Refusal("patch.unknown_owner",
                       "no instance or port is named " + owner);
    }
    const std::string holder_id = holder->value("id", "");
    const Json nets = graph.value("nets", Json::array());
    std::set<std::string> net_ids;
    for (const auto& conn : graph.value("connections", Json::array())) {
        if (!conn.is_object()) continue;
        if (conn.value("owner", "") != holder_id) continue;
        if (conn.value("pin", "") != pin) continue;
        for (const auto& net_id : conn.value("net_ids", Json::array())) {
            net_ids.insert(net_id.is_string() ? net_id.get<std::string>()
                                              : net_id.dump());
        }
    }
    if (net_ids.empty()) {
        return Refusal("patch.pin_unconnected",
                       owner + "." + pin + " is not connected in the graph");
    }
    if (net_ids.size() != 1) {
        return Refusal("patch.bits_have_no_single_name",
                       owner + "." + pin + " spans several nets, so no single net "
                       "name expresses it");
    }
    const std::string net_id = *net_ids.begin();
    for (const auto& net : nets) {
        if (!net.is_object()) continue;
        if (net.value("id", "") != net_id) continue;
        const std::string name = net.value("name", "");
        if (name.empty()) break;
        return {{"ok", true},
                {"expression", name},
                {"net", net_id},
                {"width", net.value("width", 1)},
                {"visible_name", net.value("hide_name", false) == false}};
    }
    return Refusal("patch.bits_have_no_visible_name",
                   owner + "." + pin + " resolves to a net without a visible name; a "
                   "hierarchical reference is not elaborated by the frozen "
                   "configuration, so no expression is invented");
}

Json PlanPinExpression(const std::string& text, const std::string& module,
                       const std::string& instance, const std::string& pin,
                       const std::string& expression) {
    SourceModuleSpan span;
    try {
        span = ScanModule(text, module);
    } catch (const std::exception& error) {
        return Refusal("patch.unknown_module",
                       std::string("cannot scan ") + module + ": " + error.what());
    }
    const SourceInstance* found = span.Instance(instance);
    if (found == nullptr) {
        return Refusal("patch.unknown_instance",
                       "no instance named " + instance + " in " + module);
    }
    const SourceBinding* binding = found->Binding(pin);
    Json patches = Json::array();
    if (binding != nullptr) {
        TextPatch patch;
        patch.start = binding->start;
        patch.end = binding->end;
        patch.old_text = text.substr(binding->start, binding->end - binding->start);
        patch.new_text = " ." + pin + "(" + expression + ")";
        patch.note = "replace pin expression " + pin;
        patches.push_back({{"start", patch.start},
                           {"end", patch.end},
                           {"old", patch.old_text},
                           {"new", patch.new_text},
                           {"note", patch.note}});
        return {{"ok", true}, {"patches", patches}};
    }
    // An absent binding is inserted before the closing parenthesis of the statement.
    const size_t close = found->end > 0 ? found->end - 1 : found->end;
    if (close >= text.size() || text[close] != ')') {
        return Refusal("patch.statement_not_found",
                       "the instance statement has no closing parenthesis");
    }
    // Keep a legal comma: append after the last binding, or as the only one.
    bool has_bindings = !found->bindings.empty();
    std::string insertion = has_bindings ? ", ." + pin + "(" + expression + ")"
                                         : "." + pin + "(" + expression + ")";
    // If the last binding is followed by whitespace, insert after it.
    patches.push_back({{"start", close},
                       {"end", close},
                       {"old", ""},
                       {"new", insertion},
                       {"note", "insert pin binding " + pin}});
    return {{"ok", true}, {"patches", patches}};
}

std::string ApplyPatches(const std::string& text,
                         const std::vector<TextPatch>& patches) {
    std::vector<TextPatch> ordered = patches;
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const TextPatch& left, const TextPatch& right) {
                         return left.start > right.start;
                     });
    std::string out = text;
    for (const auto& patch : ordered) {
        if (patch.start > patch.end || patch.end > out.size()) continue;
        out = out.substr(0, patch.start) + patch.new_text + out.substr(patch.end);
    }
    return out;
}

}  // namespace sigflow::graph_edit
