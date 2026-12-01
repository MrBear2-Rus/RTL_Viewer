#include "graph_edit/u7_reparse.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kReparseSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json NetsOf(const Json& connection) {
    Json nets = Json::array();
    if (!connection.is_object()) return nets;
    for (const char* key : {"net_ids", "bits"}) {
        const auto found = connection.find(key);
        if (found == connection.end() || !found->is_array()) continue;
        for (const auto& item : *found) nets.push_back(item);
        if (!nets.empty()) break;
    }
    return nets;
}

const Json* FindByTable(const Json& graph, const char* table, const std::string& key) {
    // Iterate the stored array by reference: `value()` returns a temporary and a pointer
    // into it dangles.  (This is the eighth time this family bit; the comment stays.)
    static const Json kEmpty = Json::array();
    const Json& rows = graph.contains(table) ? graph.at(table) : kEmpty;
    for (const auto& item : rows) {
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

std::string NetIdByName(const Json& graph, const std::string& name) {
    for (const auto& net : graph.value("nets", Json::array())) {
        if (!net.is_object()) continue;
        if (net.value("name", "") == name) return net.value("id", "");
    }
    return {};
}

// Which cell type drives a net - the semantic fact, independent of the cell's name or id.
std::string OperatorDriving(const Json& graph, const std::string& net_id) {
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("direction", "") != "output") continue;
        bool feeds = false;
        for (const auto& net : NetsOf(connection)) {
            if (Text(net) == net_id) feeds = true;
        }
        if (!feeds) continue;
        if (const Json* cell = FindByTable(graph, "cells", connection.value("owner", ""))) {
            return cell->value("cell_type", "");
        }
    }
    return {};
}

// The net feeding (instance, pin): again the fact, not the wiring object.
std::string DriverNetOfPin(const Json& graph, const std::string& instance,
                           const std::string& pin) {
    const Json* target = FindByTable(graph, "instances", instance);
    if (target == nullptr) return {};
    const std::string id = target->value("id", "");
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("owner", "") != id) continue;
        if (connection.value("pin", "") != pin) continue;
        const Json nets = NetsOf(connection);
        return nets.empty() ? std::string() : NetName(graph, Text(nets[0]));
    }
    return {};
}

bool HasProvenance(const Json& object) {
    if (!object.is_object()) return false;
    if (object.value("source_unknown", false)) return false;
    const Json origins = object.value("origins", Json::array());
    if (origins.empty()) return false;
    for (const auto& origin : origins) {
        if (!origin.is_object()) continue;
        if (!origin.value("file", "").empty()) return true;
    }
    return false;
}

}  // namespace

Json SemanticProjection(const Json& graph, const Json& intent) {
    const std::string kind = intent.value("kind", "");
    const Json args = intent.value("args", intent);
    Json projection = {{"schema", kReparseSchema}, {"kind", kind}};
    if (kind == "replace_operator") {
        const std::string target = args.value("target", args.value("cell", ""));
        const std::string net_id = NetIdByName(graph, target);
        projection["signal"] = target;
        projection["operator"] = net_id.empty() ? std::string()
                                                : OperatorDriving(graph, net_id);
    } else if (kind == "delete_instance") {
        const std::string name = args.value("instance", "");
        projection["instance"] = name;
        projection["present"] = FindByTable(graph, "instances", name) != nullptr;
    } else if (kind == "connect" || kind == "bind_port") {
        const std::string instance = args.value("owner", args.value("port", ""));
        const std::string pin = args.value("pin", args.value("port", ""));
        projection["instance"] = instance;
        projection["pin"] = pin;
        projection["driver"] = DriverNetOfPin(graph, instance, pin);
    } else if (kind == "set_constant") {
        const std::string instance = args.value("owner", "");
        const std::string pin = args.value("pin", "");
        projection["instance"] = instance;
        projection["pin"] = pin;
        projection["driver"] = DriverNetOfPin(graph, instance, pin);
        projection["value"] = args.value("value", "");
    } else {
        projection["note"] = "no semantic projection is defined for this intent";
    }
    // Form is reported for information only.
    projection["form"] = {{"cells", graph.value("cells", Json::array()).size()},
                          {"instances", graph.value("instances", Json::array()).size()},
                          {"nets", graph.value("nets", Json::array()).size()},
                          {"connections", graph.value("connections", Json::array()).size()}};
    return projection;
}

Json CheckReparse(const Json& before, const Json& after, const Json& intent,
                  bool require_provenance) {
    static const std::set<std::string> known = {"replace_operator", "delete_instance",
                                                "connect", "bind_port", "set_constant"};
    const std::string kind = intent.value("kind", "");
    if (!known.count(kind)) {
        return Refusal("reparse.unknown_intent",
                       "no re-parse rule for intent '" + kind + "'");
    }
    const Json expected = SemanticProjection(after, intent);
    Json checks = Json::array();
    bool semantics_ok = true;

    if (kind == "replace_operator") {
        const std::string wanted = intent.value("args", intent).value("op", "");
        // The requested operator is given as a symbol in an intent; map the few symbols
        // this check understands, and compare cell types.
        static const std::map<std::string, std::string> symbols = {
            {"&", "$and"}, {"|", "$or"}, {"^", "$xor"}, {"+", "$add"}, {"-", "$sub"}};
        const auto mapped = symbols.find(wanted);
        const std::string expected_type =
            mapped == symbols.end() ? wanted : mapped->second;
        const std::string actual = expected.value("operator", "");
        const bool ok = !expected_type.empty() && actual == expected_type;
        checks.push_back({{"what", "operator"},
                          {"expected", expected_type},
                          {"actual", actual},
                          {"ok", ok}});
        semantics_ok = semantics_ok && ok;
    } else if (kind == "delete_instance") {
        const bool present = expected.value("present", true);
        checks.push_back({{"what", "instance_absent"},
                          {"expected", false},
                          {"actual", present},
                          {"ok", !present}});
        semantics_ok = semantics_ok && !present;
    } else {
        const std::string wanted = intent.value("args", intent).value("to", "");
        const std::string actual = expected.value("driver", "");
        const bool ok = !wanted.empty() && actual == wanted;
        checks.push_back({{"what", "driver"},
                          {"expected", wanted},
                          {"actual", actual},
                          {"ok", ok}});
        semantics_ok = semantics_ok && ok;
        if (kind == "set_constant") {
            const std::string value = intent.value("args", intent).value("value", "");
            const std::string constant = value == "1" ? "1'b1" : "1'b0";
            const bool value_ok = actual == constant;
            checks.push_back({{"what", "constant"}, {"expected", constant},
                              {"actual", actual}, {"ok", value_ok}});
            semantics_ok = semantics_ok && value_ok;
        }
    }

    // Provenance: every object the candidate produced must still name its source.
    Json missing_provenance = Json::array();
    for (const char* table : {"instances", "cells"}) {
        for (const auto& item : after.value(table, Json::array())) {
            if (!item.is_object()) continue;
            if (HasProvenance(item)) continue;
            missing_provenance.push_back(
                {{"table", table}, {"id", item.value("id", "")},
                 {"name", item.value("name", "")}});
        }
    }
    const bool provenance_ok = missing_provenance.empty();

    // Form: did anything visibly change?  Reported, never used to decide.
    const Json before_projection = SemanticProjection(before, intent);
    const Json before_form =
        before_projection.contains("form") ? before_projection["form"] : Json::object();
    const Json after_form = expected.contains("form") ? expected["form"] : Json::object();
    const bool form_changed = before_form.dump() != after_form.dump();

    const bool ok = semantics_ok && (!require_provenance || provenance_ok);
    return {{"schema", kReparseSchema},
            {"ok", ok},
            {"semantics_ok", semantics_ok},
            {"provenance_ok", provenance_ok},
            {"provenance_required", require_provenance},
            {"missing_provenance", missing_provenance},
            {"checks", checks},
            {"projection", {{"before", before_projection}, {"after", expected}}},
            {"form", {{"before", before_form},
                      {"after", after_form},
                      {"changed", form_changed}}},
            {"note", "the answer is decided by the semantic projection and by provenance; "
                     "a changed cell count or a renamed cell is reported as form, not as a "
                     "failure"}};
}

}  // namespace sigflow::graph_edit
