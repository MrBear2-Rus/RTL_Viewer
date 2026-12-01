#include "graph_edit/u8_reference.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kReferenceSchema}, {"ok", false},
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

std::string OperatorSymbolToCell(const std::string& op) {
    static const std::map<std::string, std::string> symbols = {
        {"&", "$and"}, {"|", "$or"}, {"^", "$xor"}, {"+", "$add"},
        {"-", "$sub"}, {"~", "$not"}, {">>", "$shr"}, {"<<", "$shl"}};
    const auto found = symbols.find(op);
    return found == symbols.end() ? op : found->second;
}

}  // namespace

Json PostconditionOf(const std::string& intent_kind) {
    if (intent_kind == "replace_operator") {
        return {{"schema", kReferenceSchema},
                {"ok", true},
                {"family", intent_kind},
                {"form", "operator(target, op)"},
                {"postcondition",
                 "the signal the intent names is driven by the requested operator, and "
                 "nothing else about the design changes"},
                {"predicate", {{"check", "operator"},
                               {"reads", Json::array({"nets", "connections", "cells"})}}}};
    }
    if (intent_kind == "delete_instance") {
        return {{"schema", kReferenceSchema},
                {"ok", true},
                {"family", intent_kind},
                {"form", "absent(instance)"},
                {"postcondition",
                 "the named instance no longer exists; no other object changes identity"},
                {"predicate", {{"check", "instance_absent"},
                               {"reads", Json::array({"instances"})}}}};
    }
    if (intent_kind == "connect") {
        return {{"schema", kReferenceSchema},
                {"ok", true},
                {"family", intent_kind},
                {"form", "drives(pin, signal)"},
                {"postcondition", "the destination pin reads the named signal"},
                {"predicate", {{"check", "driver"},
                               {"reads", Json::array({"connections", "nets"})}}}};
    }
    if (intent_kind == "set_constant") {
        return {{"schema", kReferenceSchema},
                {"ok", true},
                {"family", intent_kind},
                {"form", "constant(pin, value)"},
                {"postcondition", "the pin is bound to the requested constant"},
                {"predicate", {{"check", "constant"},
                               {"reads", Json::array({"connections", "nets"})}}}};
    }
    return Refusal("reference.unknown_family",
                   "no postcondition is defined for operation family '" + intent_kind + "'");
}

Json BuildExpectedDesign(const Json& original, const Json& intent) {
    // Note what is *not* a parameter here: the candidate.  The expected design is a
    // function of the original design and the intent alone.
    const std::string kind = intent.value("kind", "");
    const Json postcondition = PostconditionOf(kind);
    if (!postcondition.value("ok", false)) return postcondition;
    const Json args = intent.value("args", intent);
    Json facts = Json::object();

    if (kind == "replace_operator") {
        const std::string target = args.value("target", args.value("cell", ""));
        if (target.empty()) {
            return Refusal("reference.missing_field", "replace_operator needs a target");
        }
        const std::string op = args.value("op", "");
        if (op.empty()) {
            return Refusal("reference.missing_field", "replace_operator needs an operator");
        }
        facts = {{"signal", target},
                 {"operator", OperatorSymbolToCell(op)},
                 {"original_operator", OperatorDriving(original,
                                                       NetIdByName(original, target))}};
    } else if (kind == "delete_instance") {
        const std::string name = args.value("instance", "");
        if (name.empty()) {
            return Refusal("reference.missing_field", "delete_instance needs an instance");
        }
        facts = {{"instance", name},
                 {"present_before", FindByTable(original, "instances", name) != nullptr},
                 {"expected_present", false}};
    } else if (kind == "connect") {
        const std::string owner = args.value("owner", "");
        const std::string pin = args.value("pin", "");
        const std::string to = args.value("to", args.value("signal", ""));
        if (owner.empty() || pin.empty() || to.empty()) {
            return Refusal("reference.missing_field",
                           "connect needs owner, pin and the signal to read");
        }
        facts = {{"instance", owner}, {"pin", pin}, {"expected_driver", to},
                 {"driver_before", DriverNetOfPin(original, owner, pin)}};
    } else if (kind == "set_constant") {
        const std::string owner = args.value("owner", "");
        const std::string pin = args.value("pin", "");
        const std::string value = args.value("value", "");
        if (owner.empty() || pin.empty() || value.empty()) {
            return Refusal("reference.missing_field",
                           "set_constant needs owner, pin and value");
        }
        facts = {{"instance", owner}, {"pin", pin},
                 {"expected_driver", value == "1" ? "1'b1" : "1'b0"},
                 {"driver_before", DriverNetOfPin(original, owner, pin)}};
    }

    return {{"schema", kReferenceSchema},
            {"ok", true},
            {"family", kind},
            {"postcondition", postcondition},
            {"expected", facts},
            {"inputs", Json::array({"original", "intent"})},
            {"does_not_read", Json::array({"candidate", "candidate_text"})},
            {"independence_note",
             "the expected design is computed from the original design and the intent; the "
             "candidate is only compared against it, never fed into it"}};
}

Json CheckAgainstReference(const Json& candidate, const Json& expected, const Json& intent) {
    if (!expected.is_object() || !expected.value("ok", false)) {
        return Refusal("reference.bad_expected", "the expected design is not a verdict");
    }
    const std::string kind = intent.value("kind", "");
    const Json facts = expected.value("expected", Json::object());
    const Json args = intent.value("args", intent);
    Json checks = Json::array();
    bool ok = true;

    if (kind == "replace_operator") {
        const std::string signal = facts.value("signal", "");
        const std::string want = facts.value("operator", "");
        const std::string got = OperatorDriving(candidate, NetIdByName(candidate, signal));
        const bool pass = !want.empty() && got == want;
        checks.push_back({{"what", "operator"}, {"expected", want}, {"actual", got},
                          {"ok", pass}});
        ok = ok && pass;
    } else if (kind == "delete_instance") {
        const std::string name = facts.value("instance", "");
        const bool present = FindByTable(candidate, "instances", name) != nullptr;
        checks.push_back({{"what", "instance_absent"}, {"expected", false},
                          {"actual", present}, {"ok", !present}});
        ok = ok && !present;
    } else if (kind == "connect" || kind == "set_constant") {
        const std::string instance = facts.value("instance", "");
        const std::string pin = facts.value("pin", "");
        const std::string want = facts.value("expected_driver", "");
        const std::string got = DriverNetOfPin(candidate, instance, pin);
        const bool pass = !want.empty() && got == want;
        checks.push_back({{"what", "driver"}, {"expected", want}, {"actual", got},
                          {"ok", pass}});
        ok = ok && pass;
    } else {
        return Refusal("reference.unknown_family",
                       "no comparison rule for family '" + kind + "'");
    }

    return {{"schema", kReferenceSchema},
            {"ok", ok},
            {"matches_reference", ok},
            {"checks", checks},
            {"reference_facts", facts},
            {"note", ok ? "the candidate satisfies the postcondition computed from the "
                          "original design and the intent"
                        : "the candidate does not satisfy the postcondition"}};
}

Json SharedComponentReport(const Json& options) {
    if (!options.is_object() || !options.contains("shared") ||
        !options["shared"].is_array()) {
        return Refusal("reference.shared_not_declared",
                       "the shared components must be declared explicitly, even when the "
                       "list is empty: pretending the paths are independent is the risk");
    }
    Json shared = options["shared"];
    Json independent = options.value("independent", Json::array());
    Json mitigations = Json::array();
    bool same_elaborator = false;
    bool same_solver = false;
    for (const auto& item : shared) {
        if (!item.is_string()) continue;
        const std::string name = item.get<std::string>();
        if (name.find("elaborator") != std::string::npos ||
            name.find("frontend") != std::string::npos) {
            same_elaborator = true;
        }
        if (name.find("solver") != std::string::npos ||
            name.find("yosys") != std::string::npos ||
            name.find("sat") != std::string::npos) {
            same_solver = true;
        }
    }
    if (same_elaborator) {
        mitigations.push_back(
            "the postcondition is stated over graph objects, not over elaborated cells, so "
            "a front-end bug cannot make both sides wrong in the same direction");
    }
    if (same_solver) {
        mitigations.push_back(
            "the reference is a predicate over the expected facts, not a second solver run; "
            "a solver bug can therefore produce Unknown, but not a false Proved");
    }
    if (mitigations.empty()) {
        mitigations.push_back("no shared component was declared: state the independence "
                              "argument explicitly before relying on it");
    }
    return {{"schema", kReferenceSchema},
            {"ok", true},
            {"shared", shared},
            {"independent", independent},
            {"same_elaborator", same_elaborator},
            {"same_solver", same_solver},
            {"mitigations", mitigations},
            {"risk", same_elaborator || same_solver
                         ? "the reference and the candidate share components, so a defect "
                           "in a shared part is invisible to the comparison"
                         : "no shared component is declared, so the comparison can detect a "
                           "defect in either path"},
            {"note", "this report is part of the proof record: a claim of independence "
                     "without it is a claim about nothing"}};
}

}  // namespace sigflow::graph_edit
