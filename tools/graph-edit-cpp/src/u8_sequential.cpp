#include "graph_edit/u8_sequential.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kSequentialSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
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

// The edits that change what a state *means*, and therefore need a state mapping.
bool NeedsStateMapping(const std::string& edit_class) {
    return edit_class == "async_reset" || edit_class == "init_state" ||
           edit_class == "fsm_recoding" || edit_class == "memory";
}

}  // namespace

Json SequentialAssumptions(const Json& graph, const std::string& definition) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("sequential.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    std::set<std::string> clocks;
    std::set<std::string> resets;
    Json registers = Json::array();
    Json latches = Json::array();
    Json memories = Json::array();
    for (const auto& cell : graph.value("cells", Json::array())) {
        if (!cell.is_object()) continue;
        if (cell.value("parent", "") != def_id) continue;
        const std::string type = cell.value("cell_type", "");
        // `$adff`/`$sdff` do not start with `$d`, so a prefix test alone misses every
        // reset-bearing register.  Match the storage names instead.
        const bool is_flop = type.find("dff") != std::string::npos ||
                             type.find("dlatch") != std::string::npos ||
                             type.find("$sr") != std::string::npos;
        const bool sequential = is_flop;
        const bool memory = type.rfind("$mem", 0) == 0;
        if (!sequential && !memory) continue;
        if (memory) {
            memories.push_back({{"id", cell.value("id", "")}, {"type", type}});
        } else if (type.rfind("$dlatch", 0) == 0 || type.rfind("$sr", 0) == 0) {
            latches.push_back({{"id", cell.value("id", "")}, {"type", type}});
        } else {
            registers.push_back({{"id", cell.value("id", "")}, {"type", type}});
        }
        for (const auto& connection : graph.value("connections", Json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("owner", "") != cell.value("id", "")) continue;
            const std::string pin = connection.value("pin", "");
            const bool clock_pin = pin == "CLK" || pin == "C";
            const bool reset_pin = pin == "ARST" || pin == "SRST" || pin == "R";
            if (!clock_pin && !reset_pin) continue;
            for (const auto& net : NetsOf(connection)) {
                if (clock_pin) clocks.insert(NetName(graph, Text(net)));
                else resets.insert(NetName(graph, Text(net)));
            }
        }
    }
    Json clock_list = Json::array();
    for (const auto& clock : clocks) clock_list.push_back(clock);
    Json reset_list = Json::array();
    for (const auto& reset : resets) reset_list.push_back(reset);

    const bool multi_clock = clocks.size() > 1;
    Json assumptions = Json::array();
    assumptions.push_back({{"kind", "clock"},
                           {"values", clock_list},
                           {"note", multi_clock
                                        ? "more than one clock: the proof must state the CDC "
                                          "assumptions, and no state may cross domains "
                                          "without a synchroniser"
                                        : "a single clock domain"}});
    if (!reset_list.empty()) {
        assumptions.push_back({{"kind", "reset"},
                               {"values", reset_list},
                               {"note", "asynchronous resets change the initial state, so a "
                                        "state mapping is required for any edit that touches "
                                        "them"}});
    }
    if (!latches.empty()) {
        assumptions.push_back({{"kind", "latch"},
                               {"count", static_cast<int>(latches.size())},
                               {"note", "level-sensitive storage: its behaviour is not "
                                        "modelled here, so an edit inside it cannot be "
                                        "proved"}});
    }
    if (!memories.empty()) {
        assumptions.push_back({{"kind", "memory"},
                               {"count", static_cast<int>(memories.size())},
                               {"note", "a memory read/write schedule is state behaviour: "
                                        "changing it needs a state mapping"}});
    }
    assumptions.push_back({{"kind", "fairness"},
                           {"declared", false},
                           {"note", "no fairness assumption is claimed; a liveness property "
                                    "would need one, stated explicitly"}});
    if (multi_clock) {
        assumptions.push_back({{"kind", "cdc"},
                               {"declared", false},
                               {"note", "the CDC assumptions are not declared yet"}});
    }
    return {{"schema", kSequentialSchema},
            {"ok", true},
            {"definition", def->value("name", "")},
            {"clocks", clock_list},
            {"resets", reset_list},
            {"registers", registers},
            {"latches", latches},
            {"memories", memories},
            {"multi_clock", multi_clock},
            {"assumptions", assumptions},
            {"counts", {{"clocks", clock_list.size()},
                        {"resets", reset_list.size()},
                        {"registers", registers.size()},
                        {"latches", latches.size()},
                        {"memories", memories.size()}}},
            {"note", "these are the assumptions a sequential proof has to name; they are "
                     "read off the design, not asserted"}};
}

Json CheckSequentialProof(const Json& request) {
    if (!request.is_object()) {
        return Refusal("sequential.bad_request", "the request must be an object");
    }
    const std::string edit_class = request.value("edit_class", "");
    static const std::set<std::string> known = {"single_clock", "async_reset", "init_state",
                                                "fsm_recoding", "memory", "multi_clock"};
    if (!known.count(edit_class)) {
        return Refusal("sequential.unknown_class",
                       "'" + edit_class + "' is not a declared sequential edit class");
    }
    const Json proof = request.value("proof", Json::object());
    const std::string status = proof.value("status", "Unknown");
    Json reasons = Json::array();
    const auto reason = [&reasons](const std::string& code, const std::string& text) {
        reasons.push_back({{"code", code}, {"message", text}});
    };

    // The proof has to be a proof, not a sample (U8.1 decides what counts).
    if (status != "Proved") {
        reason("sequential.proof_incomplete",
               "the proof status is " + status + ", not Proved; a sample or an unfinished "
               "induction cannot authorise a sequential write");
    }

    if (NeedsStateMapping(edit_class)) {
        const Json mapping = proof.value("state_mapping", Json::object());
        if (!mapping.value("present", false)) {
            reason("sequential.no_state_mapping",
                   edit_class + " changes which state means what, and no state mapping was "
                                "established");
        } else if (!mapping.value("checked", false)) {
            reason("sequential.state_mapping_unchecked",
                   "a state mapping was recorded but not checked against the design");
        }
    }
    if (edit_class == "multi_clock") {
        const Json cdc = proof.value("cdc", Json::object());
        if (!cdc.value("declared", false)) {
            reason("sequential.no_cdc_assumptions",
                   "a multi-clock edit needs the CDC assumptions stated explicitly");
        }
    }
    // A liveness claim without fairness is not a proof of liveness.
    if (proof.value("claims_liveness", false) &&
        !proof.value("fairness", Json::object()).value("declared", false)) {
        reason("sequential.no_fairness",
               "a liveness claim needs a fairness assumption; without one the proof only "
               "covers safety");
    }

    const bool commit_allowed = reasons.empty();
    Json plan = {{"schema", kSequentialSchema},
                 {"ok", true},
                 {"edit_class", edit_class},
                 {"proof_status", status},
                 {"decision", commit_allowed ? "commit" : "preview_only"},
                 {"commit_allowed", commit_allowed},
                 {"reasons", reasons},
                 {"assumptions", proof.value("assumptions", Json::array())},
                 {"note", commit_allowed
                              ? "the proof establishes what this edit class needs, so the edit "
                                "may be committed"
                              : "the edit stays a preview: it may be inspected and discarded, "
                                "but it must not reach the write path"}};
    if (!commit_allowed) {
        plan["refusal"] = {{"code", "sequential.preview_only"},
                           {"message", "the sequential proof is insufficient; the edit is a "
                                       "preview and cannot be committed"},
                           {"reasons", reasons}};
    }
    return plan;
}

}  // namespace sigflow::graph_edit
